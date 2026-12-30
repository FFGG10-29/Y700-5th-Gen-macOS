// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750DpInternal.h"

using sm8750dp::PortEvent;
using sm8750dp::baldur::EngineStatus;
using sm8750dp::baldur::PhyDumpSnapshot;
using sm8750dp::baldur::SurveySnapshot;

void Sm8750Dp::processPendingWork()
{
  if (!engineAttached || !workLock || !queueLock) return;

  for (;;) {
    bool doSleepTeardown = false;
    bool doResume = false;
    bool doSurvey = false;
    bool doCatchup = false;
    PortEvent ev{};
    PortEvent resumeEv{};
    bool reprobe = false;
    bool hasItem = false;

    IOLockLock(queueLock);
    if (sleepPm.takeTeardown()) {
      doSleepTeardown = true;
    } else if (sleepPm.sleeping) {
      // Parked asleep: defer normal port events until kIOMessageSystemHasPoweredOn.
    } else if (sleepPm.takeResume(resumeEv)) {
      doResume = true;
    } else if (initialSurveyPending) {
      doSurvey = true;
      initialSurveyPending = false;
    } else if (portQueue.pending()) {
      hasItem = true;
    } else if (displayCatchupPending) {
      doCatchup = true;
      displayCatchupPending = false;
    }
    IOLockUnlock(queueLock);

    if (!doSleepTeardown && !doResume && !doSurvey && !hasItem && !doCatchup) break;

    if (doSleepTeardown) {
      IOLockLock(workLock);
      IOLog("Sm8750Dp(baldur): system will sleep -> tearing down active DP link\n");
      engine.forceDisconnect();
      IOLockLock(queueLock);
      lastLinkActive = false;
      void *ackRef = sleepPm.finishTeardown();
      IOLockUnlock(queueLock);
      publishState();
      IOLockUnlock(workLock);
      notifyDisplayIfChanged(false);
      if (ackRef) acknowledgeSleepWakeNotification(ackRef);
      continue;
    }

    if (doResume) {
      IOLockLock(queueLock);
      const bool pushed = portQueue.push(resumeEv);
      if (pushed) {
        totalEvents = portQueue.received;
        droppedEvents = portQueue.dropped;
      }
      IOLockUnlock(queueLock);
      IOLog("Sm8750Dp(baldur): system woke -> scheduling DP link retrain (port=%u pin=%u orient=%u)\n",
            resumeEv.port, resumeEv.pin, resumeEv.orientation);
      continue;
    }

    if (doSurvey) {
      IOLockLock(workLock);
      const SurveySnapshot s = engine.survey();
      IOLog("Sm8750Dp(baldur): L%u survey mdss_gdsc=%u int2=%u ahb=%u mdp=%u(rcg=0x%x pll0=L:0x%x/u:0x%x/%ukHz) "
            "aux=%u link=%u pxl0=%u qmp_gdsc=%u qmp_aux=%u ref=%u mdss_rev=0x%x ctl0_intf=0x%x pp0=0x%x i1=cfg2:0x%x/mux:0x%x "
            "dp_ver=0x%x vig0_op=0x%x vig1_xy=0x%x lm1_op=0x%x vbif=0x%x/0x%x/m:0x%x/q:0x%x "
            "smmu=%u(smr%u:0x%x/s2:0x%x/cb%u/cbar:0x%x/sctlr:0x%x/fsr:0x%x/far:0x%llx) fsa=%u(id=0x%02x en=0x%02x sel=0x%02x)\n",
            baldurLevel,
            s.gates.mdssGdscOn(), s.gates.int2GdscOn(), s.gates.mdssAhbOn(), s.gates.mdssMdpOn(),
            s.mdpRcgCfg, s.pll0LVal, s.pll0UserCtl, s.mdpClkKhz,
            s.gates.dpAuxOn(), s.gates.dpLinkOn(), s.gates.dpPixel0On(),
            s.gates.usb3PhyGdscOn(), s.gates.usb3PhyAuxOn(), s.gates.usb3ClkrefOn(),
            s.mdssHwRev, s.ctl0IntfActive, s.pp0PpbFifo, s.intf1Cfg2, s.intf1Mux, s.dpHwVersion,
            s.vig0OpMode, s.vig1OutXy, s.lm1OpMode,
            s.vbifRdLim0, s.vbifRdLim1, s.vbifMem0, s.vbifQosRp0,
            s.smmu.valid, s.smmu.smrIdx, s.smmu.smr, s.smmu.s2cr, s.smmu.bank,
            s.smmu.cbar, s.smmu.sctlr, s.smmu.fsr, static_cast<unsigned long long>(s.smmu.far),
            s.fsa.ok, s.fsa.deviceId, s.fsa.enable, s.fsa.select);
      publishState();
      IOLockUnlock(workLock);
      continue;
    }

    if (hasItem) {
      IOLockLock(workLock);
      if (engine.busy()) {
        // Defer queued port events until Commit/Abort finishes the active mode transaction.
        IOLockUnlock(workLock);
        break;
      }
      IOLockLock(queueLock);
      const bool popped = portQueue.pop(ev, reprobe);
      IOLockUnlock(queueLock);
      if (!popped) {
        IOLockUnlock(workLock);
        continue;
      }
      if (reprobe) engine.forceDisconnect();
      const EngineStatus st = engine.handlePortEvent(ev);
      IOLockLock(queueLock);
      portQueue.processed();
      lastLinkActive = (st != EngineStatus::Idle && st != EngineStatus::SurveyOnly);
      IOLockUnlock(queueLock);
      const auto &caps = engine.receiverCaps();
      const auto &la = engine.lastActiveStream();
      const auto &td = engine.trainDiag();
      IOLog("Sm8750Dp(baldur): port=%u svid=0x%04x mux=%u orient=%u pin=%u hpd=%u irq=%u -> %s "
            "(gen=%u link=%ukHz x%u modes=%u hp=%u edid=%u phy=%u stm=%u caps=0x%02x/%ukHz/x%u dual_lm=%u wide=%u)\n",
            ev.port, ev.svid, ev.mux, ev.orientation, ev.pin, ev.hpd, ev.irq,
            sm8750dp::baldur::engineStatusName(st),
            engine.generation(), engine.activeLink().rateKhz, engine.activeLink().lanes,
            unsigned(engine.modes().count),
            unsigned(engine.lastHotplugStatus()), unsigned(engine.lastEdidStatus()),
            unsigned(engine.lastPhyStage()), unsigned(engine.lastStreamStage()),
            caps.revision, caps.maxRateKhz, caps.maxLanes,
            engine.dualLmActive(), engine.wideBusActive());
      if (st == EngineStatus::TrainFailed || (td.retries > 0 && (st == EngineStatus::StreamingDpu || st == EngineStatus::StreamingTpg))) {
        IOLog("Sm8750Dp(baldur): train d0=%u/%u(0x%02x->0x%02x) att=%u ret=%u fb=%u pat=%u tps1=%u cr=%u eq=%u "
              "sw=%u pe=%u r=%u->%ukHz/x%u aux_err=%u(%u) f=%02x%02x%02x%02x%02x%02x l=%02x%02x%02x%02x%02x%02x\n",
              td.d0Attempted, td.d0Ok, td.d0Before, td.d0After,
              td.attempts, td.retries, td.eqFallback, td.lastPattern, td.tps1Ready,
              td.crEverPassed, td.sawEq, td.lastSwing, td.lastPre,
              td.firstRateKhz, td.lastRateKhz, td.lastLanes,
              td.auxErrors, td.lastAuxStatus,
              td.firstStatus[0], td.firstStatus[1], td.firstStatus[2],
              td.firstStatus[3], td.firstStatus[4], td.firstStatus[5],
              td.lastStatus[0], td.lastStatus[1], td.lastStatus[2],
              td.lastStatus[3], td.lastStatus[4], td.lastStatus[5]);
      }
      const auto &pd = engine.phyDump();
      if (pd.valid && (st == EngineStatus::TrainFailed || st == EngineStatus::StreamingDpu || st == EngineStatus::StreamingTpg)) {
        char phyBuf[768];
        formatPhyDump(pd, phyBuf, sizeof(phyBuf));
        IOLog("Sm8750Dp(baldur): phy %s\n", phyBuf);
      }
      if (st == EngineStatus::StreamingDpu || st == EngineStatus::StreamingTpg) {
        IOLog("Sm8750Dp(baldur): stream %ux%u@%uHz fb=0x%x(%ux%u/%u) link=%ukHz/x%u dual_lm=%u wide=%u tpg=%u ml_rdy=%u "
              "ml=0x%x p0_10=0x%x tu=0x%x vb=0x%x vb2=0x%x pxl0=0x%x/%x/%x ldiv=0x%x dp_sel=0x%x "
              "pp=0x%x/0x%x i0=0x%x/mux:0x%x/st:0x%x/fc:%u(+%u/50ms)/lc:%u ur=%u(y=%u) vs=%u "
              "ctl1=fl:0x%x/m:0x%x dma=0x%x/0x%x smmu=cb%u/sctlr:0x%x/fsr:0x%x/far:0x%llx/rec:%u\n",
              la.modeW, la.modeH, la.modePixelHz, la.fbIova, la.fbW, la.fbH, la.fbStride,
              la.linkRateKhz, la.lanes, la.dualLm, la.wideBus, la.tpg, la.mainlinkReady,
              la.dpMainlinkCtrl, la.dpP0TimingEn, la.tuReg, la.vbReg, la.vb2Reg,
              la.pxl0Cfg, la.pxl0M, la.pxl0N, la.linkDiv, la.dpPhySel,
              la.pp2PpbFifo, la.pp3PpbFifo, la.intf0Cfg2, la.intf0Mux,
              la.intf0Status, la.intf0FrameCount, la.intf0FrameDelta, la.intf0LineCount,
              la.intf0Underrun, la.intf0UrLine, la.intf0Vsync, la.ctl1Flush, la.ctl1Master,
              la.dma0CurAddr, la.dma1CurAddr,
              la.smmu.bank, la.smmu.sctlr, la.smmu.fsr, static_cast<unsigned long long>(la.smmu.far),
              la.smmuRecovered);
      }
      publishState();
      IOLockUnlock(workLock);
      notifyDisplayIfChanged(false);
      continue;
    }

    if (doCatchup) {
      notifyDisplayIfChanged(true);
    }
  }
}

void Sm8750Dp::formatPhyDump(const PhyDumpSnapshot &pd, char *buf, size_t cap)
{
  if (!pd.valid) {
    snprintf(buf, cap,
             "boot=%u(m:%x/r:%x/pd:%x/tc:%x/ov:%x|c:%x/pd:%x/m:%x/st:%x|cmn:%x/cr:%x)",
             pd.bootValid, pd.bootComMode, pd.bootComSwReset, pd.bootComPd, pd.bootComTypec, pd.bootComOvrd,
             pd.bootPhyCfg, pd.bootPhyPd, pd.bootPhyMode, pd.bootPhySt, pd.bootSdCmn, pd.bootSdCReady);
    return;
  }
  snprintf(buf, cap,
           "boot=%u(%x/%x/%x/%x/%x|%x/%x/%x/%x|%x/%x) pre=%u(%x/%x/%x/%x/%x/%x) "
           "p#%u o=%u pin=%u %u/x%u tps1=%u pk=%u/%u "
           "com=%x/%x/%x/%x/%x/%x phy=%x/%x/%x/%x/%x/%x/%x sd=%x/%x/%x/%x "
           "txA=%x/%x/%x/%x/%x txB=%x/%x/%x/%x/%x "
           "cc=lr:%x/%x ld:%x lc:%x/%x pr:%x/%x ref:%x "
           "dp=ml:%x st:%x cfg:%x lm:%x rdy:%x phy:%x clk:%x/%x",
           pd.bootValid, pd.bootComMode, pd.bootComSwReset, pd.bootComPd, pd.bootComTypec, pd.bootComOvrd,
           pd.bootPhyCfg, pd.bootPhyPd, pd.bootPhyMode, pd.bootPhySt, pd.bootSdCmn, pd.bootSdCReady,
           pd.preValid, pd.preComMode, pd.preComPd, pd.preComOvrd, pd.prePhyPd, pd.preTxABias, pd.preTxBBias,
           pd.plugCount, pd.orientation, pd.pin, pd.rateKhz, pd.lanes, pd.tps1Ready,
           pd.linkRcgParkOk, pd.pixel0RcgParkOk,
           pd.comMode, pd.comSwReset, pd.comPd, pd.comSwi, pd.comTypec, pd.comOvrd,
           pd.phyCfg, pd.phyCfg1, pd.phyPd, pd.phyMode, pd.phyVcoDiv, pd.phySt, pd.phySpare0,
           pd.sdCmn, pd.sdCReady, pd.sdResetSm, pd.sdBiasEn,
           pd.txADrv, pd.txAEmp, pd.txABias, pd.txAHz, pd.txAPol,
           pd.txBDrv, pd.txBEmp, pd.txBBias, pd.txBHz, pd.txBPol,
           pd.ccLinkRcgCmd, pd.ccLinkRcgCfg, pd.ccLinkDiv, pd.ccLinkCbcr, pd.ccLinkIntfCbcr,
           pd.ccPxlRcgCmd, pd.ccPxlRcgCfg, pd.tcsrUsb3Ref,
           pd.dpMlCtrl, pd.dpStateCtrl, pd.dpCfgCtrl, pd.dpLaneMap, pd.dpMlReady,
           pd.dpAhbPhyCtrl, pd.dpAhbClkCtrl, pd.dpAhbClkActive);
}

void Sm8750Dp::setStrProperty(const char *key, const char *val)
{
  OSString *s = OSString::withCString(val);
  if (s) {
    setProperty(key, s);
    s->release();
  }
}

void Sm8750Dp::publishState()
{
  if (!engineAttached) return;
  const auto &st = engine.portState();
  const auto &s = engine.lastSurvey();
  const auto &f = engine.lastFsa();
  const auto link = engine.activeLink();
  const auto &mode = engine.activeMode();
  const auto plan = sm8750dp::baldur::fsa4480Plan(st.dp, st.pin, st.orientation);
  const auto pin = sm8750dp::pinInfo(st.pin);

  setProperty("BaldurDpLevel", baldurLevel, 32);
  setProperty("BaldurDpTpg", baldurTpg ? kOSBooleanTrue : kOSBooleanFalse);
  setProperty("BaldurDpRgb10", baldurRgb10 ? kOSBooleanTrue : kOSBooleanFalse);
  const uint32_t activeBpc = engine.activeFormat() == baldurdp::kRgb10 ? 10u
                           : engine.activeFormat() == baldurdp::kRgb8 ? 8u : 0u;
  setProperty("BaldurDpActiveBpc", activeBpc, 32);
  setStrProperty("BaldurDpState", sm8750dp::baldur::engineStatusName(engine.status()));
  setProperty("HPD", st.hpd ? kOSBooleanTrue : kOSBooleanFalse);
  setProperty("AltMode", st.dp ? kOSBooleanTrue : kOSBooleanFalse);
  setProperty("LaneCount", st.dp && pin.supported ? pin.lanes : 0u, 32);
  setProperty("Orientation", st.orientation, 32);
  setProperty("PinAssignment", st.pin, 32);
  setProperty("PortEvents", totalEvents, 32);
  setProperty("PortEventsDropped", droppedEvents, 32);
  setProperty("SBUPlanValid", plan.valid ? kOSBooleanTrue : kOSBooleanFalse);
  setProperty("BaldurDpModeCount", uint32_t(engine.modes().count), 32);
  setProperty("BaldurDpEdidBytes", engine.edidLength(), 32);
  setProperty("BaldurDpHwVersion", engine.dpHwVersion(), 32);
  setProperty("BaldurDpDpuActive", engine.dpuActive() ? kOSBooleanTrue : kOSBooleanFalse);
  setProperty("BaldurDpDualLm", engine.dualLmActive() ? kOSBooleanTrue : kOSBooleanFalse);
  setProperty("BaldurDpWideBus", engine.wideBusActive() ? kOSBooleanTrue : kOSBooleanFalse);
  setProperty("BaldurDpTpgActive", engine.tpgActive() ? kOSBooleanTrue : kOSBooleanFalse);
  {
    char pmBuf[128];
    IOLockLock(queueLock);
    snprintf(pmBuf, sizeof(pmBuf), "sleeping=%u sleeps=%u wakes=%u teardowns=%u resumes=%u",
             sleepPm.sleeping ? 1u : 0u, sleepPm.sleeps, sleepPm.wakes,
             sleepPm.teardowns, sleepPm.resumes);
    IOLockUnlock(queueLock);
    setStrProperty("BaldurDpPm", pmBuf);
  }

  char buf[768];
  const auto &caps = engine.receiverCaps();
  const auto &td = engine.trainDiag();
  if (td.valid || td.d0Attempted || td.auxErrors) {
    snprintf(buf, sizeof(buf),
             "gen=%u idx=%u hp=%u edid=%u phy=%u stm=%u caps=0x%02x/%ukHz/x%u enh=%u eq=%u ds=%u dual_lm=%u wide=%u "
             "d0=%u(0x%02x->0x%02x) tr=att:%u/ret:%u/fb:%u/pat:%u/tps1:%u/cr:%u/eq:%u/sw:%u/pe:%u/r:%u->%u/x%u/aux:%u(%u) "
             "f:%02x%02x%02x%02x%02x%02x l:%02x%02x%02x%02x%02x%02x",
             engine.generation(), engine.activeModeIndex(),
             unsigned(engine.lastHotplugStatus()), unsigned(engine.lastEdidStatus()),
             unsigned(engine.lastPhyStage()), unsigned(engine.lastStreamStage()),
             caps.revision, caps.maxRateKhz, caps.maxLanes,
             caps.enhancedFraming, unsigned(caps.eqPattern), unsigned(caps.downstream),
             engine.dualLmActive(), engine.wideBusActive(),
             td.d0Ok, td.d0Before, td.d0After,
             td.attempts, td.retries, td.eqFallback, td.lastPattern, td.tps1Ready,
             td.crEverPassed, td.sawEq, td.lastSwing, td.lastPre,
             td.firstRateKhz, td.lastRateKhz, td.lastLanes,
             td.auxErrors, td.lastAuxStatus,
             td.firstStatus[0], td.firstStatus[1], td.firstStatus[2],
             td.firstStatus[3], td.firstStatus[4], td.firstStatus[5],
             td.lastStatus[0], td.lastStatus[1], td.lastStatus[2],
             td.lastStatus[3], td.lastStatus[4], td.lastStatus[5]);
  } else {
    snprintf(buf, sizeof(buf),
             "gen=%u idx=%u hp=%u edid=%u phy=%u stm=%u caps=0x%02x/%ukHz/x%u enh=%u eq=%u ds=%u dual_lm=%u wide=%u",
             engine.generation(), engine.activeModeIndex(),
             unsigned(engine.lastHotplugStatus()), unsigned(engine.lastEdidStatus()),
             unsigned(engine.lastPhyStage()), unsigned(engine.lastStreamStage()),
             caps.revision, caps.maxRateKhz, caps.maxLanes,
             caps.enhancedFraming, unsigned(caps.eqPattern), unsigned(caps.downstream),
             engine.dualLmActive(), engine.wideBusActive());
  }
  setStrProperty("BaldurDpDetail", buf);

  const auto &pd = engine.phyDump();
  if (pd.bootValid || pd.valid) {
    formatPhyDump(pd, buf, sizeof(buf));
    setStrProperty("BaldurDpPhyDump", buf);
  }

  snprintf(buf, sizeof(buf),
           "mdss_gdsc=%u int2=%u ahb=%u mdp=%u(rcg=0x%x/L:0x%x/a:0x%x/u:0x%x/%ukHz) aux=%u link=%u pxl0=%u "
           "qmp_gdsc=%u qmp_aux=%u ref=%u mdss_rev=0x%x dp_sel=0x%x ctl0_intf=0x%x ctl1_intf=0x%x pp0=0x%x "
           "i1=0x%x/mux:0x%x dp_ver=0x%x vig0=0x%x/%u/0x%x/0x%x/op:0x%x vig1_xy=0x%x lm1_op=0x%x "
           "vbif=0x%x/0x%x/0x%x/0x%x smmu=%u(smr%u:0x%x/s2:0x%x/cb%u/cbar:0x%x/sctlr:0x%x/tcr:0x%x/tt:0x%llx/fsr:0x%x/far:0x%llx)",
           s.gates.mdssGdscOn(), s.gates.int2GdscOn(), s.gates.mdssAhbOn(), s.gates.mdssMdpOn(),
           s.mdpRcgCfg, s.pll0LVal, s.pll0AlphaVal, s.pll0UserCtl, s.mdpClkKhz,
           s.gates.dpAuxOn(), s.gates.dpLinkOn(), s.gates.dpPixel0On(),
           s.gates.usb3PhyGdscOn(), s.gates.usb3PhyAuxOn(), s.gates.usb3ClkrefOn(),
           s.mdssHwRev, s.mdpDpPhyIntfSel, s.ctl0IntfActive, s.ctl1IntfActive, s.pp0PpbFifo,
           s.intf1Cfg2, s.intf1Mux, s.dpHwVersion,
           s.vig0Addr, s.vig0Stride, s.vig0Format, s.vig0Unpack, s.vig0OpMode,
           s.vig1OutXy, s.lm1OpMode, s.vbifRdLim0, s.vbifRdLim1, s.vbifMem0, s.vbifQosRp0,
           s.smmu.valid, s.smmu.smrIdx, s.smmu.smr, s.smmu.s2cr, s.smmu.bank,
           s.smmu.cbar, s.smmu.sctlr, s.smmu.tcr, static_cast<unsigned long long>(s.smmu.ttbr0),
           s.smmu.fsr, static_cast<unsigned long long>(s.smmu.far));
  setStrProperty("BaldurDpSurvey", buf);

  const auto &la = engine.lastActiveStream();
  if (la.valid) {
    snprintf(buf, sizeof(buf),
             "%ux%u@%uHz fb=0x%x(%ux%u/%u) %ukHz/x%u dual=%u wide=%u tpg=%u ml=%u(0x%x) p0_10=0x%x tu=0x%x vb=0x%x vb2=0x%x "
             "pxl0=0x%x/%x/%x ldiv=0x%x sel=0x%x pp=0x%x/0x%x i0=0x%x/mux:0x%x/0x%x/%u(+%u)/%u ur=%u(y=%u) vs=%u "
             "ctl1=0x%x/m:0x%x dma=0x%x/0x%x smmu=cb%u/sctlr:0x%x/fsr:0x%x/far:0x%llx/rec:%u",
             la.modeW, la.modeH, la.modePixelHz, la.fbIova, la.fbW, la.fbH, la.fbStride,
             la.linkRateKhz, la.lanes, la.dualLm, la.wideBus, la.tpg, la.mainlinkReady, la.dpMainlinkCtrl, la.dpP0TimingEn,
             la.tuReg, la.vbReg, la.vb2Reg, la.pxl0Cfg, la.pxl0M, la.pxl0N, la.linkDiv, la.dpPhySel,
             la.pp2PpbFifo, la.pp3PpbFifo, la.intf0Cfg2, la.intf0Mux,
             la.intf0Status, la.intf0FrameCount, la.intf0FrameDelta, la.intf0LineCount,
             la.intf0Underrun, la.intf0UrLine, la.intf0Vsync, la.ctl1Flush, la.ctl1Master,
             la.dma0CurAddr, la.dma1CurAddr,
             la.smmu.bank, la.smmu.sctlr, la.smmu.fsr, static_cast<unsigned long long>(la.smmu.far),
             la.smmuRecovered);
    setStrProperty("BaldurDpLastActive", buf);
  }

  snprintf(buf, sizeof(buf), "ok=%u id=0x%02x en=0x%02x sel=0x%02x st=0x%02x",
           f.ok, f.deviceId, f.enable, f.select, f.status1);
  setStrProperty("BaldurDpFsa4480", buf);

  if (link.lanes) {
    snprintf(buf, sizeof(buf), "%ukHz x%u", link.rateKhz, link.lanes);
  } else {
    snprintf(buf, sizeof(buf), "none");
  }
  setStrProperty("BaldurDpLink", buf);

  if (mode.pixelHz) {
    snprintf(buf, sizeof(buf), "%ux%u@%u.%02uHz (%uHz)",
             mode.horizontal.active, mode.vertical.active,
             mode.refresh16_16 >> 16, ((mode.refresh16_16 & 0xffffu) * 100u) >> 16,
             mode.pixelHz);
  } else {
    snprintf(buf, sizeof(buf), "none");
  }
  setStrProperty("BaldurDpMode", buf);

  if (engine.edidLength() > 0) {
    OSData *edidData = OSData::withBytes(engine.edidRaw(), engine.edidLength());
    if (edidData) {
      setProperty("BaldurDpEdid", edidData);
      edidData->release();
    }
  } else {
    removeProperty("BaldurDpEdid");
  }
}
