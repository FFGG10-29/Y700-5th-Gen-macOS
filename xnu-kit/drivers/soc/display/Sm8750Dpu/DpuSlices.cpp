// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Dpu's writing slices in the kernel: B1d Night Light (DpuPcc.h), B1e panel sleep (DpuPanel.h);
// docs/drivers/dpu.md §4.3-4.5 (design), §6 (arguments), §8 (test images and expected lines). Each slice is inert without its own
// argument, and all of them need sm8750-dpu >= 1: the read-only survey (Sm8750Dpu.cpp) runs first and is waited for, so every boot
// that writes also logs what it found. One thread (this file's worker) does every store, one sequence at a time; the platform
// functions below only record a request and wake it.
//   sm8750-dpu-pcc=1|2                    1: the PCC as found (the identity, normally) written once at the start, then macOS's colour
//                                        matrices (NativeGopDisplay forwards swap_set_color_matrix); 2: also its gamma tables, fitted
//   sm8750-dpu-pcc-encode=0               a diagonal as macOS sends it (default: from linear light to the encoded values)
//   sm8750-dpu-pcc-negative=1             negative coefficients as two's complement S3.15 (default: clamped to 0)
//   sm8750-dpu-pcc-test=R,G,B             a diagonal in thousandths written as the PCC's values after the start (e.g. 1000,1000,500)
//   native-gop-display-night-shift=1      the location-9 matrix and correction through DSPP0/1
//   sm8750-dpu-panel=1                    the panel's light sleep with display sleep (NativeGopDisplay calls Sm8750DpuPanel)
//   sm8750-dpu-panel-engines=0            DCS only: the timing engines keep running
//   sm8750-dpu-panel-hs=1                 DCS in high speed (default: low power, the panel's MIPI_DSI_MODE_LPM)
//   sm8750-dpu-panel-video-only=1         clear CMD_MODE_EN when restoring video after a successful stopped-host wake
//   sm8750-dpu-panel-test=N               standalone level-1 DCS test, 5 s asleep and 5 s awake each
//   sm8750-dpu-cold=0|1|2|3               system sleep with the internal display off powers the display off (DpuCold.h's depth: 1
//                                        the panel, 2 + the DSI link, 3 + MDSS, its clocks and PLLs, and MMCX let go in sleep) and
//                                        rebuilds it at wake; a failed step puts back what it took down (default 3; 0: the engines
//                                        stop and the panel keeps its power, MMCX is held)
// Platform functions (IOService::callPlatformFunction on the Sm8750Dpu service, registered when a slice is on; no link dependency):
//   "Sm8750DpuColorMatrix"   p1 = the 72 bytes of an IOMFBColorFixedMatrix (9 uint64_t), p2 = its IOMFBColorMatrixFunction, p3 = the
//                           call's third argument (logged)
//   "Sm8750DpuGammaTable"    p1 = the table's 32-bit words, p2 = how many (fitted when sm8750-dpu-pcc=2 and 771 words)
//   "Sm8750DpuPanel"         p1 = on (0 / 1): with sm8750-dpu-panel=1 synchronous, from NativeGopDisplay's copy thread (M5a: display
//                           sleep, then the PCC / Night Shift replay inside the wake); Night Shift alone: a notify (M4)
//   "Sm8750DpuNightShiftMatrix"     p1 = nine S31.32 matrix words copied synchronously
//   "Sm8750DpuNightShiftCorrection" p1 = the unsigned Q16.16 gain
//   "Sm8750DpuNightShiftModeSet"    replay the colour after a display mode change
// Display stores go through DpuSlices.h's guard.
// Nothing is mapped while interrupts are off.
#include "DpuSlicesInternal.h"

using namespace sm8750dpu;
using namespace sm8750dpu::slices;
using namespace dpu_slices_internal;

extern "C" {
volatile int32_t sm8750_dpu_slices_stage = 0;      // this file's breadcrumb: the step reached, negative when it failed there
}

// The interface Sm8750Dpu.cpp calls (declared there).
bool dpuSlicesWanted();
void dpuSlicesStart(IOService *dpu);
bool dpuSlicesPlatformFunction(const OSSymbol *name, void *p1, void *p2, void *p3, IOReturn *result);
void dpuSlicesSleepStatus(bool *started, bool *displayOff, bool *panelManaged, const char **panelState, bool *scanout);

namespace {

bool gArgsRead;

struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 40;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures, gRefused, gIrqOffMisses;
uint64_t gLoads, gStores;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (!ml_get_interrupts_enabled()) {   // never map with interrupts off (premap() made every page the slices touch)
    ++gIrqOffMisses;
    return 0;
  }
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

void readSliceArgs()
{
  if (gArgsRead) return;
  gA = readStartupArgs(PE_parse_boot_argn, PE_parse_boot_arg_str);
  // XN242 inherits the firmware video timing; KTZ8868 owns panel blanking.
  gA.panel = false;
  if (gA.level >= 2) gA.ahbVote = 1;
  gA.panelTrace = false;
  if (gA.panelTrace && !gPanelTrace) {   // zero-filled = an empty ring (total 0)
    gPanelTrace = static_cast<panel::TraceRing *>(IOMallocZero(sizeof(panel::TraceRing)));
    if (!gPanelTrace) {
      gA.panelTrace = false;
      IOLog("Sm8750Dpu: m5: the trace ring (%lu bytes) could not be allocated: tracing off\n", (unsigned long)sizeof(panel::TraceRing));
    }
  }
  gArgsRead = true;
}

// Every page the slices load from or store to, mapped once before anything is written.
bool premap()
{
  const uint64_t at[] = {kGcc + kGccDispAhb, kDispCc + kCcMdssGdsc, kDispCc + kCcAhb, kDispCc + kCcNonGdscAhb, kDispCc + kCcMdp,
                         kDispCc + kCcPclk0, kDispCc + kCcMdpRcg, kMdp, intfReg(1, 0), intfReg(2, 0), pccReg(0, 0), pccReg(1, 0),
                         pccReg(2, 0), pccReg(3, 0), dsiReg(0, 0), dsiReg(1, 0)};
  for (uint64_t pa : at)
    if (!pageVa(pa)) return false;
  for (unsigned c = 0; c < kCtlCount; ++c)
    if (!pageVa(ctlReg(c, 0))) return false;
  return true;
}

// ------------------------------------------------------------------------------------------------------------- the worker
void serve()
{
  uint64_t nextAlive = nowMs() + 600000;
  uint32_t publishedMatrices = 0, publishedCorrections = 0;
  for (;;) {
    IOLockLock(gLock);
    uint64_t due = nextAlive;
    if (!gS.wake) {
      const uint64_t now = nowMs();
      if (due > now) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(uint32_t(due - now), kMillisecondScale, &deadline);
        IOLockSleepDeadline(gLock, &gS, deadline, THREAD_UNINT);
      }
    }
    gS.wake = false;
    const int want = gS.panelWant;
    gS.panelWant = -1;
    const bool nightShiftDirty = gS.nightShiftDirty, modeSet = gS.modeSet;
    const uint32_t nightMatrices = gS.nightMatrixCalls, nightCorrections = gS.nightCorrectionCalls;
    gS.nightShiftDirty = gS.modeSet = false;
    const bool colorDirty = gS.colorDirty, matrixLog = gS.matrixLog;
    uint64_t raw[9];
    memcpy(raw, gS.lastRaw, sizeof raw);
    const uint32_t function = gS.lastFunction, arg = gS.lastArg, calls = gS.matrixCalls;
    const bool matrixOk = gS.lastMatrixOk;
    const char *matrixWhy = gS.lastMatrixWhy;
    gS.matrixLog = false;
    const bool gammaLog = gS.gammaLog;
    const uint32_t gammaCalls = gS.gammaCalls, gammaWords = gS.gammaWords, gammaWorst = gS.gammaWorstMilli;
    const char *gammaWhy = gS.lastGammaWhy;
    gS.gammaLog = false;
    IOLockUnlock(gLock);

    if (matrixLog && (calls <= 30 || !matrixOk))
      note("pcc: matrix call %u: function %u arg %#x: %016llx %016llx %016llx | %016llx %016llx %016llx | %016llx %016llx %016llx: %s",
           calls, function, arg, (unsigned long long)raw[0], (unsigned long long)raw[1], (unsigned long long)raw[2],
           (unsigned long long)raw[3], (unsigned long long)raw[4], (unsigned long long)raw[5], (unsigned long long)raw[6],
           (unsigned long long)raw[7], (unsigned long long)raw[8], matrixOk ? "taken" : matrixWhy);
    if (gammaLog && gammaCalls <= 30)
      note("pcc: gamma call %u: %u words: %s (worst deviation from scaled ramps %u/1000)", gammaCalls, gammaWords, gammaWhy, gammaWorst);
    // y12m merge (M4 + M5): the panel transition first (M5a), the colour after it (M4's Night Shift replay on a good wake, before the
    // synchronous caller is released, so the display comes back with its PCC), then the result handed to the waiting copy thread
    bool panelOk = true;
    if (want >= 0 && gA.panel) panelOk = want ? panelWake() : gAsleep || panelSleep();
    if (colorDirty && gA.pcc) pccUpdate(false, "macOS's matrices");
    if (gA.nightShift) {
      if (want >= 0) {
        gDisplayOff = !want;
        updateSleepFlags();
      }
      if ((want != 1 || panelOk) && (want == 1 || modeSet || nightShiftDirty))
        nightShiftUpdate(want == 1 || modeSet, want == 1 ? "display wake" : modeSet ? "display mode set" : "colour update");
      if (nightMatrices != publishedMatrices) {
        gService->setProperty("sm8750-dpu-night-shift-matrix-calls", nightMatrices, 32);
        publishedMatrices = nightMatrices;
      }
      if (nightCorrections != publishedCorrections) {
        gService->setProperty("sm8750-dpu-night-shift-correction-calls", nightCorrections, 32);
        publishedCorrections = nightCorrections;
      }
    }
    if (want >= 0 && gA.panel) {
      IOLockLock(gLock);
      const bool undoLateSleep = gS.panelGate.undoLateSleep(want, gAsleep);
      if (want && !panelOk) gS.panelGate.latchFallback();
      if (!gS.panelGate.fallback) {
        gS.panelGate.ready = !gPanelBroken;
        gS.panelGate.wakePending = gPanelBroken && !want;
      }
      gS.panelResult = panelOk ? kIOReturnSuccess : kIOReturnIOError;
      gS.panelDone = true;
      IOLockWakeup(gLock, &gS.panelDone, false);
      IOLockUnlock(gLock);
      publishPanelTrace();
      if (undoLateSleep) {
        // The copy worker is already on backlight-only power. Restore a late sleep on this worker.
        note("panel: sleep finished after its reply deadline; attempting one wake");
        panelWake();
        publishPanelTrace();
      }
    }
    if (nowMs() >= nextAlive) {
      nextAlive = nowMs() + 600000;
      IOLockLock(gLock);
      const uint32_t mc = gS.matrixCalls, gc = gS.gammaCalls, pc = gS.panelCalls;
      IOLockUnlock(gLock);
      note("slices: alive: pcc %u applies (%u failed, %u matrix calls, %u gamma calls); panel %s (%u sleeps, %u calls); %llu loads "
           "%llu stores %u refused %u map failures", gPccApplies, gPccFailures, mc, gc,
           gAsleep ? "asleep" : "awake", gSleeps, pc, (unsigned long long)gLoads, (unsigned long long)gStores, gRefused, gMapFailures);
    }
  }
}

void worker(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-dpu-slices");
  sm8750_dpu_slices_stage = 1;
  // The survey first (<= 120 s): its stages 1..5; B1b (sm8750-dpu=2) goes on with 6..8 (negative when a flip step failed: not ours).
  const int readyStage = gA.panel && gA.level >= 2 ? 8 : 5;
  for (unsigned i = 0; i < 1200 && sm8750_dpu_stage >= 0 && sm8750_dpu_stage < readyStage; ++i) IOSleep(100);
  if ((sm8750_dpu_stage >= 0 && sm8750_dpu_stage < readyStage) || (sm8750_dpu_stage < 0 && sm8750_dpu_stage > -6)) {
    sm8750_dpu_slices_stage = -1;
    note("slices: off: the survey failed at stage %d", -sm8750_dpu_stage);
    return;
  }
  sm8750_dpu_slices_stage = 2;
  if (!premap()) {
    sm8750_dpu_slices_stage = -2;
    note("slices: off: a register page did not map (%u mapped)", gPageCount);
    return;
  }
  const LivePath p = readPath(gIo, gA.ahbVote == 1);
  note("slices: path: %s; ctl%d (top %08x intf %x master %x) lms %02x dspps %x; intf1 en %x status %x frame %u, intf2 en %x status %x "
       "frame %u",
       p.why, p.ctl, p.ctlTop, p.intfActive, p.intfMaster, p.lms, p.dspps, p.link[0].en, p.link[0].status, p.link[0].frame,
       p.link[1].en, p.link[1].status, p.link[1].frame);
  if (!p.ok) {
    sm8750_dpu_slices_stage = -2;
    note("slices: off: %s (nothing written)", p.why);
    return;
  }
  gPath = p;
  if (gA.panel) {
    const CounterInit init = initCounters(gIo, gPath);
    gPanelBroken = !init.moving;
    note("panel: INTF counters: count-en %x/%x -> %x/%x; %s", p.link[0].countEn, p.link[1].countEn,
         gPath.link[0].countEn, gPath.link[1].countEn,
         init.moving ? "both frame and line counters advance" : "could not verify counter motion on both links; panel sleep off");
  }
  if (gA.pcc) {
    sm8750_dpu_slices_stage = 3;
    pccStart();
  }
  if (gA.nightShift) {
    gPccBroken = !pcc::capturePanelPcc(gIo, gPath, gNightShiftBase);
    gNightShiftLast = gNightShiftBase;
    gService->setProperty("sm8750-dpu-night-shift-matrix-calls", uint64_t(0), 32);
    gService->setProperty("sm8750-dpu-night-shift-correction-calls", uint64_t(0), 32);
    note("night shift: %s", gPccBroken ? "PCC base unavailable for DSPP0/1" : "captured base PCC for DSPP0/1");
  }
  if (gA.panel && !gPanelBroken) {
    sm8750_dpu_slices_stage = 5;
    panelStart();
  }
  sm8750_dpu_slices_stage = 6;
  note("slices: serving (pcc %s, panel %s)",
       gPccBroken ? "off" : gA.nightShift ? "Night Shift" : gA.pcc ? "on" : "off", gA.panel && !gPanelBroken ? "on" : "off");
  publish();
  IOLockLock(gLock);
  gS.panelGate.ready = gA.panel && !gPanelBroken;
  IOLockUnlock(gLock);
  serve();
}

}  // namespace

namespace dpu_slices_internal {

SliceArgs gA;
panel::TraceRing *gPanelTrace = nullptr;
KernelIo gIo;
IOService *gService;
IOLock *gLock;
Shared gS;
LivePath gPath;
bool gAsleep, gEnginesStopped, gPanelBroken, gPanelUnsafe, gPccBroken;
panel::Fetch gPanelFetch;
uint32_t gSleeps, gPccApplies, gPccFailures;
pcc::Matrix gPccBase = pcc::identity(), gPccLast = pcc::identity();
bool gPccLastValid;
pcc::PanelPcc gNightShiftBase, gNightShiftLast;
bool gDisplayOff;
uint32_t gSleepFlags;
bool gSleepScanoutStopped;
bool gSleepExternalActive;
panel::Options gPanelOptions;
PanelTraceReport gPanelReport;

void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vlog(fmt, ap);
  va_end(ap);
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

uint64_t nowMs() { return nowUs() / 1000; }

uint32_t KernelIo::rd(uint64_t pa)
{
  const uintptr_t va = pa & 3u ? 0 : pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

bool KernelIo::wr(uint64_t pa, uint32_t v, int panelCtl)
{
  if (!storeAllowed(pa, v, gA.panel && gA.panelEngines ? panelCtl : -1)) {
    if (++gRefused <= 8) note("REFUSED store %#llx = %08x (not a register of the slices)", (unsigned long long)pa, v);
    return false;
  }
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return false;
  }
  ++gStores;
  wr32(va + uintptr_t(pa & 0xfff), v);
  return true;
}

uint32_t KernelIo::modeUnderruns()
{
  const uint32_t raw = rd(kMdp + kTopIntrStatus);
  return (raw & kUnderrunBits) | flipPendingUnderruns(false);
}

bool KernelIo::clearModeUnderruns()
{
  flipPendingUnderruns(true);
  return wr(kMdp + kTopIntrClear, kUnderrunBits);
}

void updateSleepFlags()
{
  uint32_t f = 1u;
  if (gA.panel) f |= (1u << 1);
  if (gAsleep) f |= (1u << 2);
  if (gEnginesStopped) f |= (1u << 3);
  if (gPanelUnsafe) f |= (1u << 4);
  if (gDisplayOff) f |= (1u << 5);
  if (gSleepScanoutStopped) f |= (1u << 6);
  if (gSleepExternalActive) f |= (1u << 7);
  __atomic_store_n(&gSleepFlags, f, __ATOMIC_RELEASE);
}

void publishScanout(IOService *svc)
{
  updateSleepFlags();
  if (!svc) return;
  const bool active = panel::scanoutActive(gAsleep, gEnginesStopped, gPanelUnsafe,
                                           gSleepScanoutStopped, gSleepExternalActive);
  svc->setProperty("sm8750-display-scanout", active ? kOSBooleanTrue : kOSBooleanFalse);
}

void publish()
{
  publishScanout(gService);
  if (!gService) return;
  if (gA.panel) gService->setProperty("sm8750-dpu-panel", gPanelUnsafe ? "fault" : gAsleep ? "asleep" : "awake");
  if (gA.pcc && gPccLastValid) {
    char s[96];
    snprintf(s, sizeof s, "%d %d %d", pcc::milli(gPccLast.m[0][0]), pcc::milli(gPccLast.m[1][1]), pcc::milli(gPccLast.m[2][2]));
    gService->setProperty("sm8750-dpu-pcc", s);
  }
}

bool reread(const char *after)
{
  const LivePath p = readPath(gIo, gA.ahbVote == 1);
  if (!p.ok) {
    note("path after %s: %s", after, p.why);
    return false;
  }
  gPath = p;
  return true;
}

}  // namespace dpu_slices_internal

// ------------------------------------------------------------------------------------------------------------- the interface
void dpuSlicesReadArgs() { readSliceArgs(); }

bool dpuSlicesWanted()
{
  return gA.wanted();
}

void dpuSlicesStart(IOService *dpu)
{
  sleepScanoutInit(dpu);
  if (!dpuSlicesWanted() || gLock) return;
  note("slices: pcc=%u panel=%u (B1d/B1e: these write; the survey above stays read only)%s", gA.pcc,
       gA.panel, gA.level ? "" : ": sm8750-dpu=0, not started");
  if (!gA.level) return;
  gService = dpu;
  updateSleepFlags();
  gLock = IOLockAlloc();
  thread_t t = nullptr;
  if (!gLock || kernel_thread_start(worker, nullptr, &t) != KERN_SUCCESS) {
    sm8750_dpu_slices_stage = -1;
    note("slices: FAILED: no lock or no thread; nothing written");
    return;
  }
  thread_deallocate(t);
  if (gA.level < 2) dpu->registerService();   // level 2 publishes the shared service in Sm8750Dpu::start
}

void dpuSlicesSleepStatus(bool *started, bool *displayOff, bool *panelManaged, const char **panelState, bool *scanout)
{
  const uint32_t f = __atomic_load_n(&gSleepFlags, __ATOMIC_ACQUIRE);
  const bool st = (f & (1u << 0)) != 0;
  const bool managed = (f & (1u << 1)) != 0;
  const bool asleep = (f & (1u << 2)) != 0;
  const bool stopped = (f & (1u << 3)) != 0;
  const bool unsafe = (f & (1u << 4)) != 0;
  const bool dispOff = (f & (1u << 5)) != 0;
  const bool sleepStopped = (f & (1u << 6)) != 0;
  const bool extActive = (f & (1u << 7)) != 0;
  if (started) *started = st;
  if (displayOff) *displayOff = dispOff || asleep;
  if (panelManaged) *panelManaged = managed;
  if (panelState) *panelState = unsafe ? "fault" : asleep ? "asleep" : managed ? "awake" : "unmanaged";
  if (scanout) *scanout = panel::scanoutActive(asleep, stopped, unsafe, sleepStopped, extActive);
}

bool dpuSlicesPlatformFunction(const OSSymbol *name, void *p1, void *p2, void *p3, IOReturn *result)
{
  if (name && name->isEqualTo("IOPlatformSleepAction")) { sleepScanoutPreSleep(); *result = kIOReturnSuccess; return true; }
  if (name && name->isEqualTo("IOPlatformWakeAction")) { sleepScanoutPostResume(); *result = kIOReturnSuccess; return true; }
  if (!name) return false;
  if (!gLock) {
    if (!gA.panel || !name->isEqualTo("Sm8750DpuPanel")) return false;
    note("panel: %s refused: panel worker unavailable", p1 ? "wake" : "sleep");
    *result = kIOReturnNotReady;
    return true;
  }
  if (gA.nightShift && name->isEqualTo("Sm8750DpuNightShiftMatrix")) {
    uint64_t raw[9];
    if (!p1) {
      *result = kIOReturnBadArgument;
      return true;
    }
    memcpy(raw, p1, sizeof raw);
    IOLockLock(gLock);
    ++gS.nightMatrixCalls;
    const auto input = gS.nightShift.setMatrix(raw);
    if (input == pcc::NightShift::Input::accepted) gS.nightShiftDirty = true;
    gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
    *result = input == pcc::NightShift::Input::invalid ? kIOReturnBadArgument : kIOReturnSuccess;
    return true;
  }
  if (gA.nightShift && name->isEqualTo("Sm8750DpuNightShiftCorrection")) {
    IOLockLock(gLock);
    ++gS.nightCorrectionCalls;
    gS.nightShift.setCorrection(uint32_t(uintptr_t(p1)));
    gS.nightShiftDirty = gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
    *result = kIOReturnSuccess;
    return true;
  }
  if (gA.nightShift && name->isEqualTo("Sm8750DpuNightShiftModeSet")) {
    IOLockLock(gLock);
    gS.modeSet = gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
    *result = kIOReturnSuccess;
    return true;
  }
  if (name->isEqualTo("Sm8750DpuColorMatrix")) {
    if (!gA.pcc || !p1) {
      *result = kIOReturnUnsupported;
      return true;
    }
    uint64_t raw[9];
    memcpy(raw, p1, sizeof raw);
    const pcc::Decoded d = pcc::decodeS3132(raw);
    const uint32_t function = uint32_t(uintptr_t(p2));
    IOLockLock(gLock);
    ++gS.matrixCalls;
    memcpy(gS.lastRaw, raw, sizeof raw);
    gS.lastFunction = function;
    gS.lastArg = uint32_t(uintptr_t(p3));
    gS.lastMatrixWhy = d.ok && function >= pcc::State::kFunctions ? "the function is above 15" : d.why;
    gS.lastMatrixOk = d.ok && gS.color.setMatrix(function, d.m);
    if (gS.lastMatrixOk) gS.colorDirty = true;
    else ++gS.matrixRefused;
    gS.matrixLog = gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    const bool taken = gS.lastMatrixOk;
    IOLockUnlock(gLock);
    *result = taken ? kIOReturnSuccess : d.ok ? kIOReturnUnsupported : kIOReturnBadArgument;
    return true;
  }
  if (name->isEqualTo("Sm8750DpuGammaTable")) {
    const uint32_t words = uint32_t(uintptr_t(p2));
    pcc::GammaFit f;
    if (gA.pcc >= 2 && p1 && words >= pcc::kGammaWords) f = pcc::fitGamma(static_cast<const uint32_t *>(p1), words);
    IOLockLock(gLock);
    ++gS.gammaCalls;
    gS.lastGammaWhy = gA.pcc < 2 ? "sm8750-dpu-pcc=1: logged only" : f.why;
    gS.gammaWorstMilli = f.worstMilli;
    gS.gammaWords = words;
    gS.gammaLog = gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    if (f.ok) {
      ++gS.gammaFits;
      gS.color.setGamma(f.m);
      gS.colorDirty = gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
    }
    IOLockUnlock(gLock);
    *result = f.ok ? kIOReturnSuccess : kIOReturnUnsupported;
    return true;
  }
  if (gA.panel && name->isEqualTo("Sm8750DpuPanel")) {
    IOLockLock(gLock);
    if (!gA.panel && gA.nightShift) {   // M4 without M5a: the display power for the PCC replay, a notify (the worker does the rest)
      ++gS.panelCalls;
      gS.panelWant = p1 ? 1 : 0;
      gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
      *result = kIOReturnSuccess;
    } else if (!gS.panelGate.admit(p1 != nullptr, [](const char *line) { note("%s", line); })) {
      *result = kIOReturnNotReady;
    } else if (gS.panelBusy) {
      *result = kIOReturnBusy;
    } else {
      ++gS.panelCalls;
      gS.panelBusy = true;
      gS.panelDone = false;
      gS.panelWant = p1 ? 1 : 0;
      gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
      uint64_t deadline;
      clock_interval_to_deadline(panel::kPanelReplyTimeoutMs, kMillisecondScale, &deadline);
      while (!gS.panelDone && IOLockSleepDeadline(gLock, &gS.panelDone, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {}
      if (gS.panelDone) {
        *result = gS.panelResult;
      } else {
        // Cancel a queued sleep. A wake may already be needed to undo a completed sleep.
        if (p1) gS.panelGate.latchFallback();
        else gS.panelGate.sleepTimedOut(gS.panelWant);
        *result = kIOReturnTimeout;
      }
      gS.panelBusy = false;
    }
    IOLockUnlock(gLock);
    return true;
  }
  return false;
}
