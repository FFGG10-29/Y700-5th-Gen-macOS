// SPDX-License-Identifier: BSD-2-Clause-Patent
// Survey reporting, Iris SPI interrupt handling, and diagnostic snapshots for Sm8750Video.
#include "Sm8750VideoInternal.h"

namespace sm8750video_internal {

namespace {

const char *onOff(uint32_t cbcr) { return branchOn(cbcr) ? "on" : "off"; }

bool gTimeoutCaptured = false;
// Independent of the session lifetime. IOLog also reaches the event-window export.
struct SnapshotText {
  char text[32768] = {};
  unsigned used = 0;
  bool truncated = false;
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char line[960];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    sm8750video_internal::note("%s", line);
    if (used >= sizeof text - 1) { truncated = true; return; }
    const int n = snprintf(text + used, sizeof text - used, "Sm8750Video: %s\n", line);
    if (n < 0 || unsigned(n) >= sizeof text - used) { truncated = true; used = sizeof text - 1; }
    else used += unsigned(n);
  }
} gTimeoutText;
diagnostic::Hardware gTimeoutHardware;
session::Observation gTimeoutCurrent;

// Primary interrupt context (ArmCpu.cpp, before EOI): must not allocate, sleep or log.
// Mirrors Linux iris_vpu_clear_interrupt() and iris_vpu_watchdog() (iris_vpu_common.c).
void irisPrimaryIrq(void *)
{
  IrisIrq &q = gIrisIrq;
  __atomic_add_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
  if (!__atomic_load_n(&q.active, __ATOMIC_SEQ_CST) || !q.statusVa || !q.clearVa) {
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
    __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
    return;
  }
  const uint32_t status = rd32(q.statusVa);
  const uint32_t wd = status & kWrapperIntrA2hWd;
  if (wd) {
    // Mirror Linux iris_hfi_isr_handler / iris_vpu_watchdog: keep IRQ masked and
    // disabled once watchdog fires so the level-high SPI cannot re-trigger.
    __atomic_fetch_or(&q.watchdog, wd, __ATOMIC_RELEASE);
    __atomic_store_n(&q.active, 0u, __ATOMIC_SEQ_CST);
    wr32(q.maskVa, rd32(q.maskVa) | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
    wr32(q.clearVa, kClearXtensa2HostIntr);
    dsb();
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
    __atomic_fetch_add(&q.count, 1u, __ATOMIC_RELAXED);
    irisWake();
    __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
    return;
  }
  wr32(q.clearVa, kClearXtensa2HostIntr);
  dsb();
  // A message raised again right after the clear asserts the line anew: handled, not spurious.
  const bool handled = status & kWrapperIntrA2hCpu;
  if (handled) {
    __atomic_fetch_add(&q.count, 1u, __ATOMIC_RELAXED);
    irisWake();
  } else {
    __atomic_fetch_add(&q.spurious, 1u, __ATOMIC_RELAXED);
  }
  if (q.storm.note(handled, mach_absolute_time(), q.ticks100ms)) {
    q.stormStatus = status;
    __atomic_store_n(&q.stormed, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&q.active, 0u, __ATOMIC_SEQ_CST);
    wr32(q.maskVa, rd32(q.maskVa) | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
    dsb();
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
    irisWake();
  }
  __atomic_sub_fetch(&q.inFlight, 1u, __ATOMIC_SEQ_CST);
}

}  // namespace

IrisIrq gIrisIrq;
RuntimeStats gVideoStats;

// ------------------------------------------------------------------------------------------------------------- the report
void reportGcc(const Clocks &c)
{
  note("gcc: video ahb %08x (%s) xo %08x (%s) axi0 %08x (%s) axi1 %08x (%s)", c.gccAhb, onOff(c.gccAhb), c.gccXo, onOff(c.gccXo),
       c.gccAxi0, onOff(c.gccAxi0), c.gccAxi1, onOff(c.gccAxi1));
}

void reportVideoCc(const Clocks &c)
{
  if (c.soc == SocProfile::Sm8850) {
    const uint64_t pll0 = pllHz(c.pllL, c.pllAlpha), pll1 = pllHz(c.pll1L, c.pll1Alpha),
                   pll2 = pllHz(c.pll2L, c.pll2Alpha), pll3 = pllHz(c.pll3L, c.pll3Alpha);
    const uint64_t core = mvs0Hz(c), ctrl = mvs0cHz(c);
    const Rcg m = rcg(c.mvs0RcgCmd, c.mvs0RcgCfg), mc = rcg(c.mvs0cRcgCmd, c.mvs0cRcgCfg);
    const int opp = oppIndex(core, SocProfile::Sm8850);
    char oppText[32];
    if (opp >= 0) snprintf(oppText, sizeof oppText, "OPP %u MHz", sm8850::kOppMHz[opp]);
    else snprintf(oppText, sizeof oppText, "no OPP");
    note("videocc(sm8850): pll0 %08x (%s) %llu MHz (mvs0c %llu MHz, root %s); pll1 %08x (%s) %llu MHz (mvs0 %llu MHz, %s, root %s); "
         "pll2 %08x %llu MHz; pll3 %08x %llu MHz",
         c.pllMode, pllLocked(c.pllMode) ? "locked" : "unlocked", (unsigned long long)(pll0 / 1000000),
         (unsigned long long)(ctrl / 1000000), mc.rootOff ? "off" : "on",
         c.pll1Mode, pllLocked(c.pll1Mode) ? "locked" : "unlocked", (unsigned long long)(pll1 / 1000000),
         (unsigned long long)(core / 1000000), oppText, m.rootOff ? "off" : "on",
         c.pll2Mode, (unsigned long long)(pll2 / 1000000), c.pll3Mode, (unsigned long long)(pll3 / 1000000));
    note("videocc(sm8850): gdsc mvs0c %08x (%s) mvs0 %08x (%s) vpp0 %08x (%s) vpp1 %08x (%s) mvs0a %08x (%s); "
         "branches mvs0c %08x/%08x mvs0 %08x/%08x(mem %08x) mvs0b %08x vpp0 %08x vpp1 %08x mvs0a %08x ahb %08x xo %08x ts %08x sleep %08x",
         c.mvs0cGdsc, gdscState(c.mvs0cGdsc), c.mvs0Gdsc, gdscState(c.mvs0Gdsc), c.vpp0Gdsc, gdscState(c.vpp0Gdsc),
         c.vpp1Gdsc, gdscState(c.vpp1Gdsc), c.mvs0aGdsc, gdscState(c.mvs0aGdsc),
         c.mvs0c, c.mvs0cFreerun, c.mvs0, c.mvs0Freerun, c.mvs0FreerunMem, c.mvs0b, c.vpp0, c.vpp1, c.mvs0a,
         c.ahb, c.xo, c.tsXo, c.sleep);
    return;
  }
  const uint64_t pll = pllHz(c.pllL, c.pllAlpha), src = mvs0SourceHz(c), core = mvs0Hz(c);
  const Rcg m = rcg(c.mvs0RcgCmd, c.mvs0RcgCfg), a = rcg(c.ahbRcgCmd, c.ahbRcgCfg);
  const int opp = oppIndex(core);
  char oppText[32];
  if (opp >= 0) snprintf(oppText, sizeof oppText, "OPP %u MHz", kOppMHz[opp]);
  else snprintf(oppText, sizeof oppText, "no OPP");
  note("videocc: pll0 mode %08x (%s, %s) opmode %08x state %08x L %u alpha %04x -> %llu MHz%s; mvs0 rcg cmd %08x cfg %08x (root %s, "
       "source %s, divider %u.%u) div %08x -> source %llu MHz, mvs0 %llu MHz (%s); mvs0c div2 %08x; ahb rcg cmd %08x cfg %08x "
       "(root %s, source %u)",
       c.pllMode, pllLocked(c.pllMode) ? "locked" : "not locked", pllRunning(c) ? "running" : "not running", c.pllOpmode, c.pllState,
       c.pllL & 0xffffu, c.pllAlpha & 0xffffu, (unsigned long long)(pll / 1000000),
       (c.pllL & 0xffffu) == kPllConfigL && (c.pllAlpha & 0xffffu) == kPllConfigAlpha ? " (Linux's configuration)" : "",
       c.mvs0RcgCmd, c.mvs0RcgCfg, m.rootOff ? "off" : "on", m.source == 0 ? "xo" : m.source == 1 ? "pll0" : "other",
       m.halfDivider / 2, m.halfDivider & 1u ? 5 : 0, c.mvs0Div, (unsigned long long)(src / 1000000),
       (unsigned long long)(core / 1000000), oppText, c.mvs0cDiv2, c.ahbRcgCmd, c.ahbRcgCfg, a.rootOff ? "off" : "on", a.source);
  note("videocc: gdsc mvs0c %08x (%s) cfg %08x, mvs0 %08x (%s) cfg %08x; branches mvs0c %08x (%s) mvs0c-freerun %08x (%s) mvs0 %08x "
       "(%s) mvs0-freerun %08x (%s, mem %08x) ahb %08x (%s) xo %08x (%s) sleep %08x (%s) shift %08x/%08x",
       c.mvs0cGdsc, gdscState(c.mvs0cGdsc), c.mvs0cGdscCfg, c.mvs0Gdsc, gdscState(c.mvs0Gdsc), c.mvs0GdscCfg, c.mvs0c, onOff(c.mvs0c),
       c.mvs0cFreerun, onOff(c.mvs0cFreerun), c.mvs0, onOff(c.mvs0), c.mvs0Freerun, onOff(c.mvs0Freerun), c.mvs0FreerunMem, c.ahb,
       onOff(c.ahb), c.xo, onOff(c.xo), c.sleep, onOff(c.sleep), c.mvs0cShift, c.mvs0Shift);
}

void reportCore(const Clocks &c, const Core &r)
{
  if (!r.controllerRead) {
    note("core: not read (%s)", c.why);
    return;
  }
  const uint32_t v = r.hwVersion;
  note("core: wrapper version %08x (%u.%u.%u; %s); ctrl init %08x status %08x (init %s, error %u, pc-ready %u, "
       "idle %u); queue table info %08x addr %08x; sfr %08x; uc region %08x + %08x; scia arg3 %08x h2x-int-en %08x x2rpmh %08x "
       "bridge-reset %08x",
       v, (v >> 28) & 7u, (v >> 16) & 0xfffu, v & 0xffffu,
       c.soc == SocProfile::Sm8850 ? "iris vpu4.0" : "venus v6 layout, inferred",
       r.ctrlInit, r.ctrlStatus, (r.ctrlStatus & 1u) ? "done" : "not done",
       ctrlError(r.ctrlStatus), (r.ctrlStatus >> 8) & 1u, (r.ctrlStatus >> 30) & 1u, r.qtblInfo, r.qtblAddr, r.sfrAddr, r.ucAddr,
       r.ucSize, r.sciaArg3, r.h2xIntEn, r.x2rpmh, r.bridgeReset);
  if (c.soc == SocProfile::Sm8850)
    note("core: efuse-monitor %08x (vpp0 %u vpp1 %u apv %u)", r.efuseMonitor,
         unsigned(!(r.efuseMonitor & sm8850::kEfuseDisableVpp0)),
         unsigned(!(r.efuseMonitor & sm8850::kEfuseDisableVpp1)),
         unsigned(!(r.efuseMonitor & sm8850::kEfuseDisableApv)));
  note("core: wrapper intr status %08x mask %08x; lpi debug %08x/%08x cpu-noc %08x/%08x; spare0 %08x; power status %08x (codec %s) "
       "clock config %08x; tz cpu status %08x (%s) axi-clock %08x fifo-reset %08x; aon lpi %08x/%08x sw-reset %08x clk %08x spare "
       "%08x video-ctl lpi %08x/%08x",
       r.intrStatus, r.intrMask, r.dbgLpiCtl, r.dbgLpiStatus, r.cpuNocLpiCtl, r.cpuNocLpiStatus, r.spare0, r.powerStatus,
       (r.powerStatus >> 1) & 1u ? "powered" : "collapsed", r.clockConfig, r.tzCpuStatus, (r.tzCpuStatus & 1u) ? "WFI" : "running",
       r.tzAxiClock, r.tzFifoReset, r.aonLpiCtl, r.aonLpiStatus, r.aonSwReset, r.aonClkCtl, r.aonSpare, r.aonVideoLpiCtl,
       r.aonVideoLpiStatus);
  if (r.codecRead) {
    if (c.soc == SocProfile::Sm8850)
      note("codec: idle status %08x %08x (vpu4 mask 0x7103)", r.idle[0], r.idle[1]);
    else
      note("codec: idle status %08x %08x %08x %08x (bit 22: idle)", r.idle[0], r.idle[1], r.idle[2], r.idle[3]);
  } else {
    note("codec: not read (the codec domain MVS0 is off or unclocked)");
  }
}

void reportSmmu(const SmmuSurvey &m)
{
  note("SMMU scr0 %08x idr0 %08x idr1 %08x: %u stream-match groups (%u free), %u banks (%u in use by valid groups), %u pages, "
       "coherent table walks %s%s%s",
       m.scr0, m.idr0, m.idr1, m.groups, m.freeGroups, m.banks, m.banksReferenced, m.pages, coherentWalks(m) ? "yes" : "no",
       m.error ? ": " : "", m.error ? m.error : "");
  if (m.error) return;
  if (!m.count)
    note("SMMU streams %s: no stream-match entry",
         gArgs.soc == SocProfile::Sm8850 ? "0x1940-0x194f/0x1a20-0x1a21" : "0x1940-0x194f");
  for (unsigned i = 0; i < m.count; ++i) {
    const SmmuEntry &e = m.found[i];
    note("SMMU group %u smr %08x (id %#x mask %#x) s2cr %08x (%s, bank %u) cbar %08x (%s) cba2r %08x", e.group, e.smr, e.smr & 0x7fffu,
         (e.smr >> 16) & 0x7fffu, e.s2cr, s2crType(e.s2cr), e.s2cr & 0xffu, e.bank.cbar, cbarType(e.bank.cbar), e.bank.cba2r);
    if (!e.bank.read) continue;
    const SmmuBank &b = e.bank;
    note("SMMU bank %u: sctlr %08x (translation %s) tcr %08x tcr2 %08x ttbr0 %08x%08x mair0 %08x fsr %08x", e.s2cr & 0xffu, b.sctlr,
         (b.sctlr & 1u) ? "on" : "off", b.tcr, b.tcr2, b.ttbr0hi, b.ttbr0lo, b.mair0, b.fsr);
  }
  if (m.more) note("SMMU: %u more matching groups not listed", m.more);
  note("SMMU route: %s", routeVerdict(m, gArgs.soc));
}

void summarize(const Clocks &c, const Core &r, const SmmuSurvey &m, char *out, size_t size)
{
  const CoreState s = coreState(c, r);
  const uint64_t core = c.ccRead ? mvs0Hz(c) : 0;
  if (c.soc == SocProfile::Sm8850) {
    snprintf(out, size,
             "sm8850 gcc ahb %s axi0 %s axi1 %s; %s; mvs0c %s mvs0 %s; mvs0 %llu MHz; core %s; smmu 1940:%s 1943:%s 1944:%s 1a20:%s free %u",
             onOff(c.gccAhb), onOff(c.gccAxi0), onOff(c.gccAxi1), c.ccRead ? "videocc read" : "videocc not read",
             c.ccRead ? (gdscOn(c.mvs0cGdsc) ? "on" : "off") : "?", c.ccRead ? (gdscOn(c.mvs0Gdsc) ? "on" : "off") : "?",
             (unsigned long long)(core / 1000000), coreStateName(s),
             streamWord(m, sm8850::kStreams[0]), streamWord(m, sm8850::kStreams[1]),
             streamWord(m, sm8850::kStreams[2]), streamWord(m, sm8850::kStreams[3]), m.freeGroups);
    return;
  }
  snprintf(out, size, "gcc ahb %s axi0 %s axi1 %s; %s; mvs0c %s mvs0 %s; pll0 %s %llu MHz; core %s; smmu 0x1940 %s 0x1947 %s free %u",
           onOff(c.gccAhb), onOff(c.gccAxi0), onOff(c.gccAxi1), c.ccRead ? "videocc read" : "videocc not read",
           c.ccRead ? (gdscOn(c.mvs0cGdsc) ? "on" : "off") : "?", c.ccRead ? (gdscOn(c.mvs0Gdsc) ? "on" : "off") : "?",
           c.ccRead ? (pllRunning(c) ? "running" : "off") : "?", (unsigned long long)(core / 1000000), coreStateName(s),
           streamWord(m, kStreamFirst), streamWord(m, kStreamSecond), m.freeGroups);
}

// ------------------------------------------------------------------------------------------------------------- Iris IRQ
void irisWake()
{
  __atomic_add_fetch(&gIrisIrq.eventGen, 1u, __ATOMIC_SEQ_CST);
  thread_wakeup_prim((event_t)(uintptr_t)&gIrisIrq.eventGen, FALSE, THREAD_AWAKENED);
}

// Called in thread context once the level-6 core is powered and PAS 9 + HFI are up.
// Mirrors Linux iris_vpu_interrupt_init() (iris_vpu_common.c): unmask A2HCPU and A2HWD
// in WRAPPER_INTR_MASK after clearing any stale A2H status from cold bring-up.
void irisIrqEnable()
{
  IrisIrq &q = gIrisIrq;
  if (q.tried) {
    if (q.attached && q.maskVa && q.clearVa && !__atomic_load_n(&q.active, __ATOMIC_ACQUIRE)) {
      wr32(q.clearVa, kClearXtensa2HostIntr);
      q.storm = {};
      __atomic_store_n(&q.stormed, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&q.stormLogged, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&q.active, 1u, __ATOMIC_SEQ_CST);
      wr32(q.maskVa, rd32(q.maskVa) & ~(kWrapperIntrA2hCpu | kWrapperIntrA2hWd));
      dsb();
      armcpu_spi_set_enabled(kIrisIntid, true);
      dsb();
    }
    return;
  }
  q.tried = true;
  const uint64_t iris = irisBaseOf(gArgs.soc);
  const uintptr_t wrapPage = pageVa(iris + kWrapperIntrStatus);
  const uintptr_t cpuPage = pageVa(iris + kCpuCsA2hSoftIntClr);
  if (!wrapPage || !cpuPage) {
    note("irq: cannot map WRAPPER/CPU_CS pages; progress-timeout fallback only");
    return;
  }
  q.statusVa = wrapPage + uintptr_t((iris + kWrapperIntrStatus) & 0xfff);
  q.maskVa = wrapPage + uintptr_t((iris + kWrapperIntrMask) & 0xfff);
  q.clearVa = cpuPage + uintptr_t((iris + kCpuCsA2hSoftIntClr) & 0xfff);
  const uint32_t stale = rd32(q.statusVa);
  wr32(q.clearVa, kClearXtensa2HostIntr);
  const uint32_t maskBefore = rd32(q.maskVa);
  wr32(q.maskVa, maskBefore | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
  dsb();
  const IOReturn rc = armcpu_spi_attach(kIrisIntid, false, irisPrimaryIrq, nullptr, &q.readback, &q.router);
  // Group 1 (bit 0), enabled (bit 1), level-triggered (bit 2 == 0).
  if (rc != kIOReturnSuccess || (q.readback & 0x7u) != 0x3u) {
    if (rc == kIOReturnSuccess) armcpu_spi_set_enabled(kIrisIntid, false);
    note("irq: SPI %u (INTID %u, level) attach refused rc %#x readback %#x router %#llx; progress-timeout fallback only",
         kIrisSpi, kIrisIntid, unsigned(rc), q.readback, (unsigned long long)q.router);
    return;
  }
  q.attached = true;
  q.storm = {};
  nanoseconds_to_absolutetime(100000000ull, &q.ticks100ms);
  __atomic_store_n(&q.active, 1u, __ATOMIC_SEQ_CST);
  wr32(q.maskVa, maskBefore & ~(kWrapperIntrA2hCpu | kWrapperIntrA2hWd));
  dsb();
  note("irq: SPI %u (INTID %u, level) attached readback %#x router %#llx stale %08x mask %08x->%08x",
       kIrisSpi, kIrisIntid, q.readback, (unsigned long long)q.router, stale, maskBefore, rd32(q.maskVa));
}

// Quiesce SPI 174 before PAS shutdown / power-off (mirrors Linux iris_vpu_disable_irq).
void irisIrqDisable(const Bringup<KernelHw> &core)
{
  IrisIrq &q = gIrisIrq;
  __atomic_store_n(&q.active, 0u, __ATOMIC_SEQ_CST);
  if (q.attached) {
    armcpu_spi_set_enabled(kIrisIntid, false);
    dsb();
  }
  if (q.maskVa && core.power.controllerReadable() && !core.watchdogSeen && !core.quarantineReason) {
    wr32(q.maskVa, rd32(q.maskVa) | kWrapperIntrA2hCpu | kWrapperIntrA2hWd);
    dsb();
  }
  video_irq::quiesce(q.inFlight, [] { __asm__ volatile("yield"); });
}

// ------------------------------------------------------------------------------------------------------------- diagnostics
void exportVideoStats()
{
  if (!gVideoService) return;
  char s[256];
  snprintf(s, sizeof s,
           "dec=%u/%u frames=%llu enc=%u/%u enc-frames=%llu zc-hits=%llu last[sid=%08x rc=%d c=%u %ux%u N=%u dec=%u etype=%08x]",
           gVideoStats.decOk, gVideoStats.decErr, (unsigned long long)gVideoStats.decFrames,
           gVideoStats.encOk, gVideoStats.encErr, (unsigned long long)gVideoStats.encFrames,
           (unsigned long long)gVideoStats.zcHits, gVideoStats.lastSid, gVideoStats.lastRc,
           gVideoStats.lastCodec, gVideoStats.lastW, gVideoStats.lastH, gVideoStats.lastN,
           gVideoStats.lastDec, gVideoStats.lastErrType);
  gVideoService->setProperty("baldur-video-stats", s);
}

void formatBringupDiag(char *buf, size_t cap, const char *kind, uint32_t sid, int rc,
                       const Bringup<KernelHw> &core, bool resident, bool prepared, bool attempted)
{
  const rpmh::Resources &r = core.res;
  const PowerState &p = core.pst;
  const FwState &f = core.fst;
  const vsmmu::Plan &pl = core.plan;
  const Report &rep = core.rep;
  snprintf(buf, cap,
           "kind=%s sid=%08x rc=%d(%s) soc=%s res=%u prep=%u att=%u stage=%d q=%d hfi=%u "
           "rep[step=%d err=%d ctrl=%08x fsr=%08x ver=%.32s] "
           "db[mode=%u magic=%08x err=%d miss=%s fail=%#x/%u/%u mxc=%#x(%u) mmcx=%#x(%u) mm1=%#x] "
           "pwr[on=%u rails=%u bus=%u cc=%u efuse=%08x step=%d val=%08x err=%d req=%u] "
           "smmu[bank=%d free=%u n=%u err=%s] "
           "fw[load=%u sz=%llu span=%#llx segs=%u step=%d err=%d] "
           "dma[held=%u uc=%u arena=%u lay=%u c=%u %ux%u d=%u dpb=%u]",
           kind, sid, rc, errorName(rc), core.isSm8850() ? "sm8850" : "sm8750",
           unsigned(resident), unsigned(prepared), unsigned(attempted),
           int(sm8750_video_stage), core.quarantineReason, unsigned(core.firstHfi),
           rep.failedStep, rep.error, rep.ctrlStatus, rep.fsr, rep.version ? rep.versionText : "-",
           gHw.cmdDbMapMode, r.magic, r.error, r.missing ? r.missing : "-",
           r.failedEntry.addr, r.failedEntry.slave, r.failedEntry.auxLen,
           r.mxc.addr, r.mxc.count, r.mmcx.addr, r.mmcx.count, r.mm1,
           unsigned(p.on), unsigned(p.railsUp), unsigned(p.busOn), unsigned(p.ccConfigured),
           p.efuse, p.failedStep, p.failedValue, p.error, core.votes.requests,
           int(pl.bank), pl.freeGroups, pl.streamCount, pl.error ? pl.error : "-",
           unsigned(f.loaded), (unsigned long long)f.size, (unsigned long long)f.span, f.loadable, f.failedStep, f.error,
           unsigned(core.dmaHeld), unsigned(core.mem.uc != nullptr), core.dma.arenaBytes, core.layout.arenaBytes(),
           unsigned(core.codec), core.avcWidth, core.avcHeight, core.bitdepth, core.minDpb);
}

void exportBringupDiag(const char *kind, uint32_t sid, int rc, const Bringup<KernelHw> &core,
                       bool resident, bool prepared, bool attempted)
{
  char diag[768];
  formatBringupDiag(diag, sizeof diag, kind, sid, rc, core, resident, prepared, attempted);
  note("diag: %s", diag);
  if (gVideoService) {
    gVideoService->setProperty("baldur-video-diag", diag);
    if (core.rep.summary[0]) gVideoService->setProperty("sm8750-video-bringup", core.rep.summary);
  }
}

void nativeSnapshot(NativeOwner &owner, bool sampleMmio)
{
  if (gTimeoutCaptured) return;
  gTimeoutCaptured = true;
  // All sampling precedes formatting/logging and any worker error cleanup.
  gTimeoutCurrent = owner.tx.observation();
  gTimeoutHardware.capture(owner.core, sampleMmio);
  auto &s = gTimeoutText;
  s.note("V6f native owner prepared %u attempted %u phase %u serial %u previous-valid %u",
         unsigned(owner.prepared), unsigned(owner.attempted), unsigned(gNativeState.phase), gNativeState.serial, unsigned(gPreviousNative.sid != 0));
  char diag[768];
  formatBringupDiag(diag, sizeof diag, "dec", owner.tx.sessionId, owner.error, owner.core,
                    owner.core.firstHfi, owner.prepared, owner.attempted);
  s.note("V6f bringup %s", diag);
  if (owner.core.rep.summary[0]) s.note("V6f summary %s", owner.core.rep.summary);
  session::printTimeoutObservation(s, gTimeoutHardware, gPreviousNative, gTimeoutCurrent, owner.history);
  const bool exported = gVideoService && gVideoService->setProperty("sm8750-video-first-error", s.text);
  note("V6f snapshot exported IORegistry %u bytes %u truncated %u", unsigned(exported), s.used, unsigned(s.truncated));
}

void nativeTimeoutSnapshot(void *context, const session::SelfTest<Bringup<KernelHw>> &)
{
  nativeSnapshot(*static_cast<NativeOwner *>(context), true);
}

void nativeStartTrace(Bringup<KernelHw> &core, uint32_t sid, bool resident, int rc)
{
  if (rc || !core.power.ccReadable() || !core.power.controllerReadable()) {
    note("V9h session start %08x resident %u registers-unavailable rc %d", sid, unsigned(resident), rc);
    return;
  }
  const uint64_t iris = core.irisBase();
  const uint32_t memOff = core.isSm8850() ? sm8850::kCcMvs0FreerunMem : kCcMvs0FreerunMem;
  note("V9h session start %08x resident %u CTRL_STATUS %08x mem %08x AON-LPM mvp %08x/%08x video-ctl %08x/%08x",
       sid, unsigned(resident), core.ops.rd(iris + kCtrlStatus), core.ops.rd(core.videoCcBase() + memOff),
       core.ops.rd(iris + kAonNocLpiCtl), core.ops.rd(iris + kAonNocLpiStatus),
       core.ops.rd(iris + kAonVideoCtlNocLpiCtl), core.ops.rd(iris + kAonVideoCtlNocLpiStatus));
}

}  // namespace sm8750video_internal
