// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850 (kaanapali / baldur) DisplayPort Alt Mode driver with legacy SM8750 port-state fallback.
// Gated behind boot-arg `baldur-dp=1..4` (0/absent preserves legacy behavior and exits cleanly under
// `baldur-skip-legacy=1` so default boot and USB OTG are never impacted).
//
// Bring-up ladder:
//   baldur-dp=1 : Read-only hardware survey (GCC, TCSR, DISPCC, QMP v8, MDSS/DPU13, clock-gated DP0, FSA4480)
//   baldur-dp=2 : FSA4480 SBU (USB2 retained) + QMP v8 DP AUX + DISPCC AUX + DP AUX DPCD/EDID probe
//   baldur-dp=3 : Full QMP v8 DP PLL (qmp_v6_n4_dp_serdes_tbl, PLL_IVCO=0x07) + LINK/PIXEL0 + link training
//                 + DP mainlink MSA/TU + optional DP P0 checkerboard TPG (`baldur-dp-tpg=1`)
//   baldur-dp=4 : Full Level 3 + DPU 13.0 INTF0/CTL1/LM2/DMA0 external scanout (isolated from panel CTL0/INTF1/2)
#include "Sm8750DpInternal.h"

using baldurdp::BaldurDpDisplayInfo;
using baldurdp::BaldurDpModeRequest;
using sm8750dp::PortEvent;
using sm8750dp::baldur::DisplaySubscription;
using sm8750dp::baldur::EngineLevel;
using sm8750dp::baldur::ScanoutConfig;

IOReturn Sm8750Dp::sleepWakeEntry(void *target, void *, UInt32 messageType, IOService *,
                                  void *messageArgument, vm_size_t)
{
  auto *self = static_cast<Sm8750Dp *>(target);
  if (!self || !self->baldurMode || !self->queueLock) return kIOReturnSuccess;
  auto *pmNote = static_cast<IOPowerStateChangeNotification *>(messageArgument);
  sm8750dp::baldur::DpPmCallbackAction act{};
  switch (messageType) {
    case kIOMessageSystemWillSleep:
      IOLockLock(self->queueLock);
      act = self->sleepPm.onWillSleep(pmNote ? pmNote->powerRef : nullptr, self->lastLinkActive);
      IOLockUnlock(self->queueLock);
      if (act.needAck && pmNote) pmNote->returnValue = sm8750dp::baldur::BaldurDpSleep::kSleepAckUs;
      break;
    case kIOMessageSystemWillNotSleep:
    case kIOMessageSystemHasPoweredOn:
      IOLockLock(self->queueLock);
      act = self->sleepPm.onWake();
      IOLockUnlock(self->queueLock);
      break;
    default:
      return kIOReturnSuccess;
  }
  if (act.staleRef) acknowledgeSleepWakeNotification(act.staleRef);
  if (act.kickWorker && self->workCall) thread_call_enter(self->workCall);
  return kIOReturnSuccess;
}

// Non-blocking callback invoked by BaldurPower (Sm8750AdspContract.h rule 2: never sleep/MMIO here).
void Sm8750Dp::event(void *ctx, const Sm8750PortEvent *raw)
{
  auto *self = static_cast<Sm8750Dp *>(ctx);
  if (!self || !raw) return;

  if (!self->baldurMode) {
    const PortEvent e = sm8750dp::decodePortEvent(raw->data, raw->length);
    if (!e.valid) return;
    auto &state = self->ports[e.port];
    sm8750dp::portStep(state, e);
    const auto plan = sm8750dp::plugPlan(state);
    self->setProperty("HPD", state.hpd ? kOSBooleanTrue : kOSBooleanFalse);
    self->setProperty("AltMode", state.dp ? kOSBooleanTrue : kOSBooleanFalse);
    self->setProperty("LaneCount", plan.lanes, 32);
    self->setProperty("Orientation", state.orientation, 32);
    const auto mux = sm8750dp::wcdPlan(state.dp, plan.usb3, state.orientation);
    self->setProperty("SBUPlanValid", (mux.valid && (!state.dp || plan.drive)) ? kOSBooleanTrue : kOSBooleanFalse);
    return;
  }

  if (raw->length > sm8750dp::kNotifyBytes) return;
  const PortEvent ev = sm8750dp::decodePortEvent(raw->data, raw->length);
  if (!ev.valid) return;
  IOLockLock(self->queueLock);
  const bool dispatchNow = self->sleepPm.notePortEvent(ev);
  bool pushed = false;
  if (dispatchNow) {
    pushed = self->portQueue.push(ev);
    self->totalEvents = self->portQueue.received;
    self->droppedEvents = self->portQueue.dropped;
  }
  IOLockUnlock(self->queueLock);

  if (pushed && self->workCall) thread_call_enter(self->workCall);
}

void Sm8750Dp::workerEntry(thread_call_param_t p0, thread_call_param_t)
{
  auto *self = static_cast<Sm8750Dp *>(p0);
  if (self) self->processPendingWork();
}

void Sm8750Dp::deliverNotice(const DisplaySubscription::Notice &notice)
{
  if (!notice.callback) return;
  subscription.deliver(notice);
  IOLockLock(queueLock);
  if (subscription.drained()) IOLockWakeup(queueLock, &subscription, false);
  IOLockUnlock(queueLock);
}

void Sm8750Dp::waitSubscriptionDrained()
{
  IOLockLock(queueLock);
  while (!subscription.drained()) IOLockSleep(queueLock, &subscription, THREAD_UNINT);
  IOLockUnlock(queueLock);
}

void Sm8750Dp::notifyDisplayIfChanged(bool forceCatchup)
{
  DisplaySubscription::Notice notice{};
  IOLockLock(workLock);
  const uint32_t gen = engine.generation();
  const uint8_t state = engine.displayState();
  IOLockLock(queueLock);
  notice = subscription.capture(gen, state, forceCatchup && state != baldurdp::kDisconnected);
  IOLockUnlock(queueLock);
  IOLockUnlock(workLock);

  deliverNotice(notice);
}

bool Sm8750Dp::start(IOService *provider)
{
  uint32_t dpArg = 0;
  PE_parse_boot_argn("baldur-dp", &dpArg, sizeof(dpArg));
  if (dpArg == 0) {
    uint32_t baldurSkip = 0;
    if (PE_parse_boot_argn("baldur-skip-legacy", &baldurSkip, sizeof(baldurSkip)) && baldurSkip) return false;
    if (!IOService::start(provider)) return false;
    static const Sm8750PortClient legacyClient = {event};
    if (sm8750_port_events(&legacyClient, this) < 0) return false;
    retain(); // PortEvents has no unregister API; callback owner is resident.
    registerService();
    return true;
  }

  if (!IOService::start(provider)) return false;

  baldurMode = true;
  baldurLevel = dpArg > 4u ? 4u : dpArg;
  static uint32_t nextServiceId = 0;
  serviceId = __atomic_add_fetch(&nextServiceId, 1u, __ATOMIC_RELAXED);
  if (!serviceId) serviceId = __atomic_add_fetch(&nextServiceId, 1u, __ATOMIC_RELAXED);
  uint32_t tpgArg = 0, maxWArg = 0, rgb10Arg = 0;
  PE_parse_boot_argn("baldur-dp-tpg", &tpgArg, sizeof(tpgArg));
  PE_parse_boot_argn("baldur-dp-max-w", &maxWArg, sizeof(maxWArg));
  PE_parse_boot_argn("baldur-dp-rgb10", &rgb10Arg, sizeof(rgb10Arg));
  baldurTpg = (tpgArg != 0);
  baldurRgb10 = (rgb10Arg != 0);

  ScanoutConfig scanCfg{};
  uint32_t fbIova = 0, fbW = 0, fbH = 0, fbStride = 0;
  if (PE_parse_boot_argn("baldur-dp-fb", &fbIova, sizeof(fbIova)) && fbIova) scanCfg.fbIova = fbIova;
  if (PE_parse_boot_argn("baldur-dp-fb-w", &fbW, sizeof(fbW))) scanCfg.fbWidth = fbW;
  if (PE_parse_boot_argn("baldur-dp-fb-h", &fbH, sizeof(fbH))) scanCfg.fbHeight = fbH;
  if (PE_parse_boot_argn("baldur-dp-fb-stride", &fbStride, sizeof(fbStride))) scanCfg.fbStride = fbStride;

  if (!hal.init()) {
    IOLog("Sm8750Dp(baldur): failed to map SM8850 MMIO windows\n");
    hal.close();
    return false;
  }

  queueLock = IOLockAlloc();
  workLock = IOLockAlloc();
  workCall = thread_call_allocate(workerEntry, this);
  if (!queueLock || !workLock || !workCall) {
    IOLog("Sm8750Dp(baldur): failed to allocate worker resources\n");
    cleanupResources();
    return false;
  }

  engine.attach(hal);
  engineAttached = true;
  engine.setLevel(static_cast<EngineLevel>(baldurLevel));
  engine.setTpg(baldurTpg);
  engine.setRgb10(baldurRgb10);
  engine.setMaxWidth(maxWArg);
  engine.setScanoutConfig(scanCfg);
  initialSurveyPending = true;

  static const Sm8750PortClient baldurClient = {event};
  const int regRc = sm8750_port_events(&baldurClient, this);
  if (regRc < 0) {
    IOLog("Sm8750Dp(baldur): sm8750_port_events registration returned %d (continuing with survey only)\n", regRc);
  } else {
    retain(); // PortEvents has no unregister API; callback owner is resident.
  }

  sleepNotifier = registerSleepWakeInterest(&Sm8750Dp::sleepWakeEntry, this);
  IOLog("Sm8750Dp(baldur): S2idle sleep/wake handler %s\n", sleepNotifier ? "armed" : "unavailable");

  publishState();
  powerJoined = sm8750power::join(this);
  IOLog("Sm8750Dp(baldur): power-tree join=%u\n", powerJoined ? 1u : 0u);
  registerService();
  thread_call_enter(workCall);
  return true;
}

IOReturn Sm8750Dp::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                        void *param1, void *param2, void *param3, void *param4)
{
  // The beam's position on INTF param2, for NativeGopDisplay's copies: once per frame, so no workLock (a link training holds it
  // for long). MDSS is only read while its GDSC and AHB clock are up; the one write turns INTF_FRAME_COUNT / INTF_LINE_COUNT on.
  if (baldurMode && functionName && engineAttached && param1 && functionName->isEqualTo(gopbeam::kFnScanLine)) {
    using namespace sm8750dp::baldur;
    auto *out = static_cast<gopbeam::ScanLine *>(param1);
    *out = {};
    const uintptr_t which = reinterpret_cast<uintptr_t>(param2);
    if (which != gopbeam::kIntfDp && which != gopbeam::kIntfPanel) return kIOReturnBadArgument;
    ClockGates g{};
    g.dispMdssGdsc = hal.rdDispCc(kCcMdssGdsc);
    g.dispAhb = hal.rdDispCc(kCcAhb);
    if (!g.canAccessMdss()) return kIOReturnNotReady;
    const uint32_t intf = which == gopbeam::kIntfPanel ? kIntf1 : kIntf0;
    if (!(hal.rdMdss(intf + kIntfTimingEn) & 1u)) return kIOReturnNotReady;
    if (which == gopbeam::kIntfPanel && (hal.rdMdss(intf + kIntfCountEn) & 3u) != 3u) hal.wrMdss(intf + kIntfCountEn, 0x3u);
    const uint32_t hTotal = hal.rdMdss(intf + kIntfHsyncCtl) >> 16;
    if (!hTotal) return kIOReturnNotReady;
    const uint32_t end = hal.rdMdss(intf + kIntfDispVEndF0) + 1u;
    out->vTotal = hal.rdMdss(intf + kIntfVsyncPeriodF0) / hTotal;
    out->vStart = hal.rdMdss(intf + kIntfDispVStartF0) / hTotal;
    out->vActive = end / hTotal > out->vStart ? end / hTotal - out->vStart : 0u;
    for (unsigned i = 0; i < 4; ++i) {   // the pair from one frame
      out->frame = hal.rdMdss(intf + kIntfFrameCount);
      out->line = hal.rdMdss(intf + kIntfLineCount) & 0xffffu;
      if (hal.rdMdss(intf + kIntfFrameCount) == out->frame) {
        out->valid = 1;
        break;
      }
    }
    return out->valid ? kIOReturnSuccess : kIOReturnNotReady;
  }
  if (baldurMode && functionName && engineAttached && workLock) {
    if (functionName->isEqualTo("BaldurDpGetState") && param1) {
      IOLockLock(workLock);
      auto *out = static_cast<BaldurDpPublicState *>(param1);
      out->level = baldurLevel;
      out->status = static_cast<uint32_t>(engine.status());
      out->hpd = engine.portState().hpd ? 1u : 0u;
      out->altMode = engine.portState().dp ? 1u : 0u;
      out->lanes = engine.activeLink().lanes;
      out->rateKhz = engine.activeLink().rateKhz;
      out->modeWidth = engine.activeMode().horizontal.active;
      out->modeHeight = engine.activeMode().vertical.active;
      out->modePixelHz = engine.activeMode().pixelHz;
      out->modeCount = uint32_t(engine.modes().count);
      out->edidBytes = engine.edidLength();
      IOLockUnlock(workLock);
      return kIOReturnSuccess;
    }
    if (functionName->isEqualTo(baldurdp::kFnRegisterDisplay) && param1) {
      auto *reg = static_cast<baldurdp::Registration *>(param1);
      const uintptr_t length = reinterpret_cast<uintptr_t>(param2);
      if (reg->callback) {
        IOLockLock(workLock);
        uint32_t ownerId = ++nextOwnerId;
        if (!ownerId) ownerId = ++nextOwnerId;
        const bool ok = engine.registerDisplay(*reg, length, serviceId, ownerId);
        if (ok) {
          IOLockLock(queueLock);
          subscription.callback = reg->callback;
          subscription.context = reg->context;
          subscription.generation = 0;
          subscription.state = baldurdp::kDisconnected;
          displayCatchupPending = true;
          IOLockUnlock(queueLock);
        }
        IOLockUnlock(workLock);
        if (ok && workCall) thread_call_enter(workCall);
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
      }
      IOLockLock(workLock);
      const bool owns = engine.ownerMatches(reg->ownerId) && !engine.busy();
      if (owns) {
        IOLockLock(queueLock);
        subscription.detach();
        displayCatchupPending = false;
        IOLockUnlock(queueLock);
      }
      IOLockUnlock(workLock);
      if (!owns) return kIOReturnBadArgument;
      waitSubscriptionDrained();
      IOLockLock(workLock);
      const bool ok = engine.unregisterDisplay(*reg, length);
      if (ok) publishState();
      IOLockUnlock(workLock);
      return ok ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    if (functionName->isEqualTo(baldurdp::kFnGetDisplayInfo) && param1) {
      auto *info = static_cast<BaldurDpDisplayInfo *>(param1);
      const uintptr_t length = reinterpret_cast<uintptr_t>(param2);
      const uint32_t ownerId = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param3));
      auto *preferredOut = static_cast<uint32_t *>(param4);
      IOLockLock(workLock);
      IOLockLock(queueLock);
      const bool pending = portQueue.pending();
      IOLockUnlock(queueLock);
      if (engine.busy() || pending) {
        IOLockUnlock(workLock);
        return kIOReturnBusy;
      }
      const bool ok = engine.populateDisplayInfo(*info, length, ownerId);
      if (ok && preferredOut) *preferredOut = engine.preferredIndex();
      IOLockUnlock(workLock);
      return ok ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    if (functionName->isEqualTo(baldurdp::kFnSetMode) && param1 && param3) {
      const auto *req = static_cast<const BaldurDpModeRequest *>(param1);
      const uintptr_t reqLen = reinterpret_cast<uintptr_t>(param2);
      auto *ticket = static_cast<baldurdp::Transaction *>(param3);
      const uintptr_t ticketLen = reinterpret_cast<uintptr_t>(param4);
      IOLockLock(workLock);
      if (ticketLen == sizeof(*ticket) && ticket->eventSequence) {
        IOLockLock(queueLock);
        const bool checkIrq = portQueue.canCheckIrq(ticket->eventSequence);
        const uint32_t irqVer = portQueue.irqVersion();
        IOLockUnlock(queueLock);
        if (checkIrq) {
          const bool healthy = engine.healthyIrq();
          IOLockLock(queueLock);
          portQueue.checkedIrq(ticket->eventSequence, irqVer, healthy);
          IOLockUnlock(queueLock);
        }
      }
      const bool ok = engine.applyModeRequest(*req, reqLen, *ticket, ticketLen, portQueue);
      bool needDrain = false;
      if (!engine.busy()) {
        IOLockLock(queueLock);
        needDrain = portQueue.pending();
        IOLockUnlock(queueLock);
      }
      if (ok && (req->operation == baldurdp::kCommit || req->operation == baldurdp::kAbort ||
                 req->operation == baldurdp::kDiscard)) {
        const auto &la = engine.lastActiveStream();
        IOLog("Sm8750Dp(baldur): setMode op=%u idx=%u->%u fmt=%u fb=0x%x(%ux%u/%u) active=%ux%u@%uHz dual=%u wide=%u "
              "fc+%u ur=%u(y=%u) mux=0x%x pp=0x%x/0x%x dma=0x%x/0x%x smmu=cb%u/sctlr:0x%x/fsr:0x%x/far:0x%llx/rec:%u\n",
              req->operation, req->modeIndex, engine.activeModeIndex(), req->format,
              engine.scanoutConfig().fbIova, engine.scanoutConfig().fbWidth,
              engine.scanoutConfig().fbHeight, engine.scanoutConfig().fbStride,
              engine.activeMode().horizontal.active, engine.activeMode().vertical.active,
              engine.activeMode().pixelHz, engine.dualLmActive(), engine.wideBusActive(),
              la.intf0FrameDelta, la.intf0Underrun, la.intf0UrLine, la.intf0Mux,
              la.pp2PpbFifo, la.pp3PpbFifo, la.dma0CurAddr, la.dma1CurAddr,
              la.smmu.bank, la.smmu.sctlr, la.smmu.fsr, static_cast<unsigned long long>(la.smmu.far),
              la.smmuRecovered);
        publishState();
      }
      IOLockUnlock(workLock);
      if (needDrain && workCall) thread_call_enter(workCall);
      return ok ? kIOReturnSuccess : kIOReturnNotReady;
    }
    if (functionName->isEqualTo("BaldurDpResurvey")) {
      IOLockLock(queueLock);
      initialSurveyPending = true;
      IOLockUnlock(queueLock);
      if (workCall) thread_call_enter(workCall);
      return kIOReturnSuccess;
    }
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

IOReturn Sm8750Dp::setPowerState(unsigned long state, IOService *)
{
  if (!baldurMode || !engineAttached || !workLock || !queueLock) return sm8750power::kAckNow;
  if (state == sm8750power::kOff) {
    if (!powerOff) {
      powerOff = true;
      IOLockLock(workLock);
      engine.teardownHardware(true);
      IOLockUnlock(workLock);
      IOLog("Sm8750Dp(baldur): S2idle sleep -> external DP torn down\n");
    }
    return sm8750power::kAckNow;
  }
  if (!powerOff) return sm8750power::kAckNow; // initial kOn from sm8750power::join
  powerOff = false;
  IOLockLock(queueLock);
  initialSurveyPending = true;
  IOLockUnlock(queueLock);
  if (workCall) thread_call_enter(workCall);
  IOLog("Sm8750Dp(baldur): S2idle wake -> re-survey scheduled\n");
  return sm8750power::kAckNow;
}

void Sm8750Dp::stop(IOService *provider)
{
  if (baldurMode && engineAttached && workLock && queueLock) {
    IOLockLock(workLock);
    const uint32_t gen = engine.generation();
    IOLockLock(queueLock);
    const auto stopNotice = subscription.capture(gen, baldurdp::kStopped, true);
    subscription.detach();
    displayCatchupPending = false;
    IOLockUnlock(queueLock);
    IOLockUnlock(workLock);
    deliverNotice(stopNotice);
    waitSubscriptionDrained();
    IOLockLock(workLock);
    engine.teardownHardware(true);
    IOLockUnlock(workLock);
  }
  if (powerJoined) {
    PMstop();
    powerJoined = false;
  }
  IOService::stop(provider);
}

void Sm8750Dp::cleanupResources()
{
  if (sleepNotifier) {
    sleepNotifier->remove();
    sleepNotifier = nullptr;
  }
  if (workCall) {
    thread_call_cancel(workCall);
    thread_call_free(workCall);
    workCall = nullptr;
  }
  engineAttached = false;
  if (workLock) {
    IOLockFree(workLock);
    workLock = nullptr;
  }
  if (queueLock) {
    IOLockFree(queueLock);
    queueLock = nullptr;
  }
  hal.close();
}

OSDefineMetaClassAndStructors(Sm8750Dp, IOService)
