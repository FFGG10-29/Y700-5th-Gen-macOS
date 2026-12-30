// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Dpu: piano's display processor (SM8750 MDSS / DPU 12.0, two bonded DSI 6G controllers, the NT36532 panel) for macOS 27, native
// at EL1. Design, the staged plan (zero-copy flips, Night Light, panel off/on) and the test plan:
// docs/drivers/dpu.md. Facts and their sources: DpuHw.h. This is level 1 only:
//   sm8750-dpu=1  a read-only survey of what the boot stages left driving the panel, logged as "Sm8750Dpu: ..." lines: the display
//                clocks (the gate: nothing of MDSS is loaded while its AHB or core clock is off), every pipe's source address,
//                size, position, stride and format, the CTL paths, the layer mixers' blend stages, the DSPPs' PCC/GC enables and
//                matrix, MERGE_3D, the DSC encoders, INTF1/INTF2's timing and counters, both DSI controllers' mode and timing,
//                the panel ID pin, the apps SMMU's entries for the DPU's streams 0x800-0x803 and their context bank; then the
//                refresh, measured from INTF1/INTF2's frame counters read twice; then the path and what a zero-copy flip would
//                write. Nothing is written: every MMIO access of this level is a load (DpuSurvey.h has no store at all).
// Other arguments: sm8750-dpu-smmu=N (0 skip the SMMU, 1 its global pages only, 2 (default) also the bank's registers, 3 also walk
// the bank's own translation of the splash framebuffer in the boot loader's page tables: loads from memory XNU does not own),
// sm8750-dpu-measure=MS (the counter interval, default 1000, 20..10000), sm8750-dpu-delay=S (wait S s first, default 0),
// sm8750-dpu-repeat=S with sm8750-dpu-samples=N (re-measure every S s, N times, default 3: one line each, to see a change after
// WindowServer starts or the display sleeps). Without sm8750-dpu the driver declines in probe() and maps nothing. NativeGopDisplay is
// not touched: this driver never registers a display.
//   sm8750-dpu-ahb-vote=N (default 0 at level 1: it stores nothing at all; 1 at level 2, since 2026-11-12) the GCC display AHB branch
//                before the survey (DpuAhbVote.h): 1 its
//                CLK_ENABLE set if clear (under Sm8750Gpu's GCC vote lock) and the gate's GCC check by Linux's rule (enabled and
//                hardware-gated counts as on), 2 also its HW_CTL cleared (forced on, CLK_OFF must read clear); the only stores of
//                level 1, all to GCC_DISP_AHB_CBCR, undone after the survey unless a later stage reads MDSS.
//   sm8750-dpu=2  level 1, then B1b, the zero-copy flips (DpuFlip.cpp: sm8750-dpu-flip=N, the ladder of docs/drivers/dpu.md section 8);
//                the service is registered so that NativeGopDisplay (native-gop-display-flip=1) finds its "Sm8750DpuFlip" function.
// The writing slices B1d (sm8750-dpu-pcc) and B1e (sm8750-dpu-panel) are DpuSlices.cpp's: their own thread,
// page maps and store guard, started here after the survey's thread and waiting for it (at any level >= 1); their platform functions
// come through callPlatformFunction below. Without their arguments nothing of them runs.
#include "Sm8750DpuInternal.h"

using namespace sm8750dpu;
using namespace dpu_internal;

// The writing slices (DpuSlices.cpp).
bool dpuSlicesWanted();
void dpuSlicesReadArgs();
void dpuSlicesStart(IOService *dpu);
bool dpuSlicesPlatformFunction(const OSSymbol *name, void *p1, void *p2, void *p3, IOReturn *result);
void dpuSlicesSleepStatus(bool *started, bool *displayOff, bool *panelManaged, const char **panelState, bool *scanout);

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_dpu_stage = 0;
}

namespace {

struct Args {
  uint32_t level, smmu, measure, delay, repeat, samples, ahbVote;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("sm8750-dpu", 0);
  gArgs.smmu = bootArg("sm8750-dpu-smmu", 2);
  if (gArgs.smmu > 3) gArgs.smmu = 3;
  gArgs.measure = bootArg("sm8750-dpu-measure", 1000);
  if (gArgs.measure < 20) gArgs.measure = 20;
  if (gArgs.measure > 10000) gArgs.measure = 10000;
  gArgs.delay = bootArg("sm8750-dpu-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.repeat = bootArg("sm8750-dpu-repeat", 0);
  if (gArgs.repeat > 3600) gArgs.repeat = 3600;
  gArgs.samples = bootArg("sm8750-dpu-samples", 3);
  if (gArgs.samples > 100) gArgs.samples = 100;
  // B1b's levels (sm8750-dpu=2) need the survey's path, which needs the gate open: the AHB vote's rule 1 by default there (2026-11-12:
  // dpu-ahb1 passed with it; it writes nothing while CLK_ENABLE reads set, as on the tablet). Level 1 keeps 0, loads only.
  gArgs.ahbVote = bootArg("sm8750-dpu-ahb-vote", gArgs.level >= 2 ? 1 : 0);
  if (gArgs.ahbVote > 2) gArgs.ahbVote = 0;   // an unknown value writes nothing
}

void stage(int32_t value, const char *what)
{
  sm8750_dpu_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// Explicit ldr, as Sm8750Audio, Sm8750Power and Sm8750Wifi do. The one store helper below (gccStore) serves sm8750-dpu-ahb-vote only.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// Sm8750Audio's scheme: a page is mapped (device memory, uncached) the first time one of its words is loaded. The survey touches
// about 60 pages: GCC, DISPCC, MDSS, the DPU blocks, both DSI controllers, one TLMM pin, the SMMU's global pages and one bank.
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 96;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

bool loadChecked(uint64_t pa, uint32_t &word)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return false;
  }
  ++gLoads;
  word = rd32(va + uintptr_t(pa & 0xfff));
  return true;
}

uint32_t load(uint64_t pa)
{
  uint32_t word = 0xffffffffu;
  loadChecked(pa, word);
  return word;
}

// sm8750-dpu-ahb-vote's store (DpuAhbVote.h): GCC_DISP_AHB_CBCR only, into the page its load mapped, never a new mapping.
uint64_t gStores;
void gccStore(uint64_t pa, uint32_t v)
{
  if (pa != kGcc + kGccDispAhb) return;
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) {
      __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(gPages[i].va + uintptr_t(pa & 0xfff)) : "memory");
      __builtin_arm_dsb(0xf);
      ++gStores;
      return;
    }
}

// Sm8750Gpu's lock word, BaldurTouch's protocol: tried every 10 us, at most 50 ms; not taken: nothing written.
struct GccLock {
  bool take(unsigned *tries)
  {
    for (unsigned n = 1; n <= kGccLockTries; ++n) {
      *tries = n;
      uint32_t expected = 0;
      if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kDpuGccVoteTag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
        return true;
      IODelay(10);
    }
    return false;
  }
  void give()
  {
    uint32_t expected = kDpuGccVoteTag;
    __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
};

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

uint64_t nowNs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns;
}

constexpr uint64_t kSleepPages[] = {
    (kGcc + kGccDispAhb) & ~0xfffull,
    (kDispCc + kCcAhb) & ~0xfffull,
    (kDispCc + kCcMdssGdsc) & ~0xfffull,
    panel::intfReg(1, 0) & ~0xfffull,
    panel::intfReg(2, 0) & ~0xfffull,
};
constexpr unsigned kSleepPageCount = sizeof(kSleepPages) / sizeof(kSleepPages[0]);
Page gSleepPages[kSleepPageCount];
uint32_t gSleepSeq;

void mapSleepPages()
{
  for (unsigned i = 0; i < kSleepPageCount; ++i) {
    if (gSleepPages[i].va) continue;
    IODeviceMemory *m = IODeviceMemory::withRange(kSleepPages[i], 0x1000);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (map) gSleepPages[i] = {kSleepPages[i], map, uintptr_t(map->getVirtualAddress())};
  }
}

uint32_t sleepLoad(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < kSleepPageCount; ++i) {
    if (gSleepPages[i].pa == base && gSleepPages[i].va) return rd32(gSleepPages[i].va + uintptr_t(pa & 0xfffull));
  }
  return 0xffffffffu;
}

void logSleepEntry()
{
  const unsigned seq = __atomic_add_fetch(&gSleepSeq, 1u, __ATOMIC_RELAXED);
  bool started = false, displayOff = false, panelManaged = false, scanoutFlag = true;
  const char *panelState = "unmanaged";
  dpuSlicesSleepStatus(&started, &displayOff, &panelManaged, &panelState, &scanoutFlag);
  const panel::SleepStatus st = panel::readSleepStatus(sleepLoad);
  const char *displayPower = panelManaged ? (displayOff ? "off" : "on")
                                          : (displayOff ? "off" : "unmanaged");
  const char *scanoutState = "unknown";
  if (started) scanoutState = scanoutFlag ? "running" : "stopped";
  else if (st.intfRead) scanoutState = ((st.intfEn[0] & 1u) || (st.intfEn[1] & 1u)) ? "running" : "stopped";
  else if (st.gccOk && st.dispccRead && !st.gdscPowered) scanoutState = "stopped";
  char body[245];
  panel::formatSleepStatus(body, sizeof(body), seq, displayPower, panelState, scanoutState, st);
  note("%s", body);
}

Refresh measure(uint32_t ms)
{
  Refresh r;
  const uint64_t t0 = nowNs();
  r.a = readCounters(load);
  IOSleep(ms);
  r.b = readCounters(load);
  r.dtNs = nowNs() - t0;
  for (unsigned i = 0; i < 2; ++i) r.milliHz[i] = refreshMilliHz(r.a.frame[i], r.b.frame[i], r.dtNs);
  return r;
}

}  // namespace

namespace dpu_internal {

void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vlog(fmt, ap);
  va_end(ap);
}

uint64_t load64(uint64_t pa) { return uint64_t(load(pa)) | uint64_t(load(pa + 4)) << 32; }

}  // namespace dpu_internal

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Dpu : public IOService {
  OSDeclareDefaultStructors(Sm8750Dpu)
  void run();
  static void thread(void *self, wait_result_t);

 public:
  using IOService::callPlatformFunction;
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};

OSDefineMetaClassAndStructors(Sm8750Dpu, IOService)

IOService *Sm8750Dpu::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Dpu::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: sm8750-dpu=%u smmu=%u measure=%u ms delay=%u repeat=%u samples=%u (MDSS %#llx, DPU %#llx, DSI %#llx/%#llx)", gArgs.level,
       gArgs.smmu, gArgs.measure, gArgs.delay, gArgs.repeat, gArgs.samples, (unsigned long long)kMdss, (unsigned long long)kMdp,
       (unsigned long long)kDsi[0], (unsigned long long)kDsi[1]);
  if (gArgs.level > 2) note("sm8750-dpu=%u: levels 1 and 2 exist (docs/drivers/dpu.md section 8); running level 2", gArgs.level);
  if (gArgs.ahbVote)
    note("level 1: loads only, but sm8750-dpu-ahb-vote=%u: GCC_DISP_AHB_CBCR (GCC %#x) %s, under the GCC vote lock, before the survey%s",
         gArgs.ahbVote, kGccDispAhb, gArgs.ahbVote >= 2 ? "enable set and hw gating off if not so" : "enable set if clear",
         gArgs.level >= 2 ? "; then B1b (sm8750-dpu=2): the flips of sm8750-dpu-flip" : "");
  else note("level 1: loads only, nothing written%s", gArgs.level >= 2 ? "; then B1b (sm8750-dpu=2): the flips of sm8750-dpu-flip" : "");
  setProperty("sm8750-dpu", gArgs.level, 32);
  mapSleepPages();
  setProperty("IOPlatformSleepAction", 90000u, 32);
  dpuSlicesReadArgs();   // the survey may consult these options as soon as its thread runs
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750Dpu::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    return true;
  }
  thread_deallocate(t);
  dpuSlicesStart(this);
  if (gArgs.level >= 2) registerService();   // publish after the slice callouts can accept requests
  return true;
}

IOReturn Sm8750Dpu::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
  IOReturn result = kIOReturnUnsupported;
  if (flipFunction(name, p1, p2, &result)) return result;
  if (vsyncFunction(name, p1, &result)) return result;
  if (name && name->isEqualTo(kSm8750DpuScanoutFunction))
    return scanoutRead(static_cast<Sm8750DpuScanoutRequest *>(p1), static_cast<Sm8750DpuScanoutDiagnostics *>(p2));
  if (name && name->isEqualTo("IOPlatformSleepAction")) {
    IOReturn r = kIOReturnSuccess;
    dpuSlicesPlatformFunction(name, p1, p2, p3, &r);
    logSleepEntry();
    return r;
  }
  if (dpuSlicesPlatformFunction(name, p1, p2, p3, &result)) return result;
  return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

void Sm8750Dpu::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-dpu");
  static_cast<Sm8750Dpu *>(self)->run();
}

void Sm8750Dpu::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  static Survey s;   // ~3 KiB: not on the thread's stack
  GccLock lock;
  AhbVote vote;
  if (gArgs.ahbVote) {
    stage(1, "clock gate: sm8750-dpu-ahb-vote first (GCC_DISP_AHB_CBCR, under the GCC vote lock), then GCC display AHB, DISPCC MDSS "
             "GDSC / AHB / MDP (read only)");
    vote = ahbVote(gArgs.ahbVote, load, gccStore, [](unsigned us) { IODelay(us); }, lock);
    reportVote(vote);
  } else {
    stage(1, "clock gate: GCC display AHB, DISPCC MDSS GDSC / AHB / MDP (read only)");
  }
  // sm8750-dpu-ahb-vote=1: GCC's display AHB branch enabled and hardware-gated counts as on (Linux's rule); 2 keeps the strict rule.
  s.clocks = surveyClocks(load, &s.loads, gArgs.ahbVote == 1);
  reportClocks(s.clocks);
  if (s.clocks.readable) {
    stage(2, "MDSS, DPU and DSI registers (read only)");
    surveyDpu(s, load);
    reportTop(s);
    reportPipes(s);
    reportCtls(s);
    reportLms(s);
    reportDspps(s);
    reportDsc(s);
    reportIntfs(s);
    reportDsi(s);
    reportColdImage(s);
    reportColdWords(s);
  } else {
    stage(2, "MDSS, DPU and DSI skipped: the gate is closed (docs/drivers/dpu.md section 8: the next step)");
  }
  SmmuSurvey m;
  if (gArgs.smmu) {
    stage(3, gArgs.smmu >= 3 ? "SMMU streams 0x800-0x803, their bank and its translation of the splash (read only)"
                             : "SMMU streams 0x800-0x803 and their bank (read only)");
    baldur_display_smmu::Permit permit;
    if (baldur_display_smmu::acquireRead(permit)) {
      m = surveySmmuChecked(gArgs.smmu, [](uint32_t off, uint32_t &word) { return loadChecked(kSmmu + off, word); });
    } else {
      m.error = "the display SMMU is being changed";
    }
    reportSmmu(m);
    if (gArgs.smmu >= 3 && !m.error && permit.context != baldur_display_smmu::Context::unknown) reportWalk(m);
    baldur_display_smmu::release(permit);
  }
  Refresh r;
  char summary[240] = "gate closed";
  if (s.clocks.readable) {
    stage(4, "refresh: INTF1/INTF2 frame counters read twice");
    r = measure(gArgs.measure);
    reportRefresh(s, r);
    reportPath(s, m, r, summary, sizeof summary);
    if (r.milliHz[0]) setProperty("sm8750-dpu-refresh-mhz", r.milliHz[0], 64);
    if (!dpuSlicesWanted()) {
      const panel::SleepStatus st = panel::readSleepStatus(load);
      const bool active = st.intfRead && ((st.intfEn[0] & 1u) || (st.intfEn[1] & 1u));
      setProperty("sm8750-display-scanout", active ? kOSBooleanTrue : kOSBooleanFalse);
    }
  }
  setProperty("sm8750-dpu-survey", summary);
  note("summary: %s", summary);
  for (uint32_t i = 1; gArgs.repeat && s.clocks.readable && i <= gArgs.samples; ++i) {
    IOSleep(gArgs.repeat * 1000);
    const Refresh again = measure(gArgs.measure);
    const Path p = viewPath(s);
    uint32_t addr[2] = {0, 0};
    unsigned k = 0;
    for (unsigned q = 0; q < kPipeCount && k < 2; ++q)
      if ((p.splashPipes >> q) & 1u) addr[k++] = load(kMdp + kPipes[q].base + kSrc0Addr);
    note("sample %u (+%u s): %llu.%03llu Hz, intf1 status %08x, splash pipes' SRC0 now %08x %08x, ctl%d flush %08x", i, i * gArgs.repeat,
         (unsigned long long)(again.milliHz[0] / 1000), (unsigned long long)(again.milliHz[0] % 1000),
         load(kMdp + kIntfBase + kIntfStride + kIntfStatus), addr[0], addr[1], p.ctl,
         p.ctl >= 0 ? load(kMdp + kCtlBase + kCtlStride * unsigned(p.ctl) + kCtlFlush) : 0);
  }
  if (vote.setEnable || vote.clearedHwCtl) {
    // B1b (sm8750-dpu=2) and the writing slices read MDSS after this: the vote stays for the boot; else the found bits come back.
    if (gArgs.level >= 2 || dpuSlicesWanted()) {
      note("ahb vote %u: kept for the boot (%s reads MDSS after the survey): GCC_DISP_AHB_CBCR %08x", vote.mode,
           gArgs.level >= 2 ? "B1b" : "a writing slice", load(kGcc + kGccDispAhb));
    } else {
      ahbUndo(vote, load, gccStore, lock);
      if (vote.undone) note("ahb vote %u: undone after the survey: GCC_DISP_AHB_CBCR %08x (found %08x)", vote.mode, vote.undoneTo, vote.found);
      else note("ahb vote %u: NOT undone: the GCC vote lock stayed taken; GCC_DISP_AHB_CBCR %08x stays as voted", vote.mode,
                load(kGcc + kGccDispAhb));
    }
  }
  stage(5, "done");
  note("done: %llu MMIO loads, %llu stores%s; %u pages mapped, %u map failures", (unsigned long long)gLoads,
       (unsigned long long)gStores, gStores ? " (sm8750-dpu-ahb-vote's, GCC_DISP_AHB_CBCR only)" : "", gPageCount, gMapFailures);
  unmapAll();
  if (gArgs.level >= 2 && s.clocks.readable) flipRun(this, s, m, gArgs.smmu);   // B1b: DpuFlip.cpp, its own mappings and stores
}
