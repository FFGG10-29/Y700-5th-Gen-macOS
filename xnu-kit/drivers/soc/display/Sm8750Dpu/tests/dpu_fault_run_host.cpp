// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for DpuFaultRun.h, DpuSmmu.h HUPCF RAZ/WI compatibility, and Flipper<HostHw> fault recovery (OPPO #410).
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include "DpuFlip.h"
#include "prepare_model.h"

using namespace sm8750dpu;
using namespace sm8750dpu::flip;
using namespace sm8750dpu::fault;
namespace sm = sm8750dpu::smmu;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace sm8750dpu::smmu {
uint64_t dramEnd() { return 0xb00000000ULL; }
bool managedPage(uint64_t pa) { return pa >= 0x880000000ULL && pa < dramEnd(); }
}  // namespace sm8750dpu::smmu

namespace {

struct Ram {
  std::vector<uint64_t> cpu, dram;
  uint64_t pa = 0x8c1000000ull;
  void alloc(size_t words)
  {
    cpu.assign(words, 0x5a5a5a5a5a5a5a5aull);
    dram.assign(words, 0xa5a5a5a5a5a5a5a5ull);
  }
  bool contains(uint64_t a) const { return a >= pa && a < pa + dram.size() * 8; }
  void clean(const void *p, size_t n)
  {
    const size_t off = size_t(static_cast<const uint8_t *>(p) - reinterpret_cast<const uint8_t *>(cpu.data()));
    const size_t first = off / 64 * 8, last = (off + n + 63) / 64 * 8;
    for (size_t i = first; i < last && i < cpu.size(); ++i) dram[i] = cpu[i];
  }
  uint64_t load64(uint64_t a) const { return contains(a) ? dram[(a - pa) / 8] : 0; }
};

struct SmmuModel {
  std::map<uint32_t, uint32_t> regs;
  std::map<uint64_t, uint64_t> tlb;
  Ram *ram = nullptr;
  unsigned pages = 128, bank = 2;
  unsigned syncBusy = 1, syncLeft = 0;
  bool hupcfRazWi = false;
  unsigned faultAfter = 0;
  uint32_t cb() const { return (pages + bank) * 4096; }

  explicit SmmuModel(uint32_t sctlr = 0xe0)
  {
    regs[0x20] = 0x6800007f;
    regs[0x24] = 0x60000053;
    regs[0x28] = 0x00001055;
    regs[0x800 + 4 * 5] = 0x80020800;
    regs[0xc00 + 4 * 5] = 0x00000002;
    regs[0x1000 + 4 * 2] = 0x0001f000;
    regs[0x1800 + 4 * 2] = 0x1;
    regs[cb()] = sctlr;
    regs[cb() + sm::kTcr] = 0x80000000;
    regs[cb() + sm::kTcr2] = 0x00000000;
    regs[cb() + sm::kTtbr0Lo] = 0x12345000;
    regs[cb() + sm::kTtbr0Hi] = 0x00030000;
    regs[cb() + sm::kMair0] = 0x0000ff44;
  }

  uint32_t rd(uint32_t off)
  {
    if (off == cb() + sm::kTlbStatus) {
      if (syncLeft) {
        --syncLeft;
        return 1;
      }
      return 0;
    }
    auto it = regs.find(off);
    return it == regs.end() ? 0 : it->second;
  }

  void wr(uint32_t off, uint32_t v)
  {
    if (off == cb() + sm::kFsr) {
      regs[off] &= ~v;
      if (!(regs[off] & sm::kFsrFaults)) {
        // Arm IHI 0062: FAR/FSYNR0 are undefined once FSR fault bits are cleared.
        regs[cb() + sm::kFarLo] = 0xdead0000u;
        regs[cb() + sm::kFarHi] = 0x0000bad0u;
        regs[cb() + sm::kFsynr0] = 0xdeadbeefu;
      }
      return;
    }
    if (off == cb() + sm::kTlbiAll) {
      tlb.clear();
      return;
    }
    if (off == cb() + sm::kTlbSync) {
      syncLeft = syncBusy;
      return;
    }
    if (off == cb() + sm::kResume) {
      regs[cb() + sm::kFsr] &= ~sm::kFsrSs;
      return;
    }
    if (off == cb() + sm::kSctlr && hupcfRazWi) v &= ~sm::kSctlrHupcf;
    regs[off] = v;
  }

  void injectFault(uint32_t iova, uint32_t fsynr0 = 3u, uint32_t bit = 1u << 1)
  {
    uint32_t &fsr = regs[cb() + sm::kFsr];
    if (fsr & sm::kFsrFaults) {
      fsr |= 1u << 31;
      return;
    }
    fsr |= bit;
    regs[cb() + sm::kFarLo] = iova;
    regs[cb() + sm::kFarHi] = 0u;
    regs[cb() + sm::kFsynr0] = fsynr0;
  }

  bool translate(uint32_t iova, uint64_t *pa)
  {
    if (!(rd(cb()) & 1u)) {
      *pa = iova;
      return true;
    }
    if (faultAfter && !--faultAfter) {
      injectFault(iova);
      return false;
    }
    auto hit = tlb.find(iova >> 12);
    if (hit != tlb.end()) {
      *pa = hit->second << 12 | (iova & 0xfffu);
      return true;
    }
    SmmuBank b{};
    b.tcr = rd(cb() + sm::kTcr);
    b.ttbr0lo = rd(cb() + sm::kTtbr0Lo);
    b.ttbr0hi = rd(cb() + sm::kTtbr0Hi);
    const Walk w = walk(b, iova, [&](uint64_t a) { return ram && ram->contains(a) ? ram->load64(a) : 0; });
    if (!w.ok) {
      injectFault(iova, w.level);
      return false;
    }
    tlb[iova >> 12] = w.pa >> 12;
    *pa = w.pa;
    return true;
  }
};

struct DpuModel {
  std::map<uint64_t, uint32_t> regs, active;
  uint32_t pendingFlush = 0, status = 0, en = 0, frameCount = 1000;
  SmmuModel *smmu = nullptr;
  static constexpr uint64_t kFlush = kMdp + kCtlBase + kCtlFlush;

  uint32_t rd(uint64_t pa)
  {
    if (pa == kFlush) return pendingFlush;
    if (pa == kMdp + kTopIntrStatus) return status;
    if (pa == kMdp + kTopIntrEn) return en;
    if (pa == kMdss + kMdssIntrStatus) return (status & en) ? kMdssIntrMdp : 0;
    if (pa == kMdp + kIntfBase + kIntfStride + kIntfFrameCount) return frameCount;
    auto it = regs.find(pa);
    return it == regs.end() ? 0 : it->second;
  }

  void wr(uint64_t pa, uint32_t v)
  {
    if (pa == kFlush) {
      pendingFlush |= v;
      return;
    }
    if (pa == kMdp + kTopIntrClear) {
      status &= ~v;
      return;
    }
    if (pa == kMdp + kTopIntrEn) {
      en = v;
      return;
    }
    regs[pa] = v;
  }

  void latchPipe(unsigned i)
  {
    const uint64_t b = kMdp + kPipes[i].base;
    for (uint32_t off : {kSrc0Addr, kSrc1Addr, kYStride0, kSrcFormat, kSrcFormatRec1, kSrcXy, kSrcXyRec1, kSrcSize, kSrcSizeRec1,
                         kOutSize, kOutXy, kMultirect})
      active[b + off] = rd(b + off);
  }

  void frame()
  {
    ++frameCount;
    for (unsigned i = 0; i < 2; ++i)
      if ((pendingFlush >> kPipes[i].flushBit) & 1u) latchPipe(i);
    pendingFlush = 0;
    if (smmu) {
      for (unsigned i = 0; i < 2; ++i) {
        const uint64_t b = kMdp + kPipes[i].base;
        const uint32_t baseIova = active[b + kSrc0Addr];
        if (!baseIova) continue;
        uint64_t pa = 0;
        (void)smmu->translate(baseIova, &pa);
      }
    }
    status |= kVsyncIntf1;
  }
};

static void bootState(DpuModel &d)
{
  auto set = [&](uint64_t pa, uint32_t v) { d.regs[pa] = v; };
  set(kGcc + kGccDispAhb, 1);
  set(kDispCc + kCcMdssGdsc, 0x80000000);
  set(kDispCc + kCcAhb, 1);
  set(kDispCc + kCcMdp, 1);
  const uint64_t c = kMdp + kCtlBase;
  set(c + kCtlTop, 0xf0000000);
  set(c + kCtlIntfActive, 0x6);
  set(c + kCtlIntfMaster, 0x2);
  set(c + kCtlLayerActive, 0x3);
  set(c + kCtlDscActive, 0x3);
  for (unsigned l = 0; l < kLmCount; ++l)
    for (unsigned st = 0; st < kLmStages; ++st) set(kMdp + kLmBase + kLmStride * l + lmStage(st) + kLmFgSrcSel, 0xc0c0);
  for (unsigned v = 0; v < 2; ++v) {
    const uint64_t b = kMdp + kPipes[v].base;
    set(b + kSrcSize, 2400u << 16 | 1696);
    set(b + kOutSize, 2400u << 16 | 1696);
    set(b + kSrcXy, v ? 1696 : 0);
    set(b + kSrc0Addr, uint32_t(kSplash));
    set(b + kYStride0, kSplashStride);
    set(b + kSrcFormat, 0x000237ff);
    set(b + kUnpack, 0x03020001);
  }
  set(c + kCtlPipeActive, 1u << 16 | 1u << 17);
  set(c + kCtlFetchActive, 1u << 16 | 1u << 17);
  set(kMdp + kLmBase + lmStage(0) + kLmFgSrcSel, 0xc040);
  set(kMdp + kLmBase + kLmStride + lmStage(0) + kLmFgSrcSel, 0xc041);
  set(kMdp + kLmBase + kLmOutSize, 2400u << 16 | 1696);
  set(kMdp + kLmBase + kLmStride + kLmOutSize, 2400u << 16 | 1696);
  set(kMdp + kLmBase + kLmStride + kLmOpMode, 0x80000000);
  for (unsigned i = 1; i <= 2; ++i) {
    const uint64_t b = kMdp + kIntfBase + kIntfStride * i;
    const unsigned htotal = 576, vtotal = 2310;
    set(b + kIntfEn, 1);
    set(b + kIntfHsyncCtl, htotal << 16 | 16);
    set(b + kIntfVsyncPeriod, vtotal * htotal);
    set(b + kIntfVsyncWidth, 2 * htotal);
    set(b + kIntfDispVStart, 106 * htotal);
    set(b + kIntfDispVEnd, (vtotal - 68) * htotal - 1);
    set(b + kIntfDispHctl, (htotal - 117 - 1) << 16 | 32);
    set(b + kIntfConfig2, 0x1011);
    set(b + kIntfCountEn, 3);
  }
  for (unsigned i = 0; i < kPipeCount; ++i) d.latchPipe(i);
}

struct FakeSurface {
  std::vector<uint64_t> pages;
  uint64_t length = 0;
  int refs = 0;
  PrepareModel md;
  FakeSurface(uint64_t base, uint64_t bytes) : length(bytes)
  {
    for (uint64_t off = 0; off < bytes; off += 4096) pages.push_back(base + off);
  }
};

struct Cookie {
  FakeSurface *s;
  bool prepared;
};

struct HostHw {
  DpuModel &dpu;
  SmmuModel &smmu;
  Ram &ram;
  uint64_t now = 0, nextFrame = 8333;
  uint32_t gen = 0, armed = 0, sticky = 0;
  uint64_t vsyncAbs = 0, vsyncSeq = 0;
  uint64_t handled = 0;
  bool attached = false;
  std::vector<std::string> notes;
  FakeSurface testBuf{0x900000000ull, 2400ull * 13568};

  HostHw(DpuModel &d, SmmuModel &s, Ram &r) : dpu(d), smmu(s), ram(r) {}

  uint32_t rd(uint64_t pa) { return dpu.rd(pa); }
  void wr(uint64_t pa, uint32_t v) { dpu.wr(pa, v); }
  void barrier() {}
  uint32_t smmuRd(uint32_t off) { return smmu.rd(off); }
  bool smmuRead(uint32_t off, uint32_t &word)
  {
    word = smmu.rd(off);
    return true;
  }
  bool smmuWr(uint32_t off, uint32_t v)
  {
    smmu.wr(off, v);
    return true;
  }
  bool smmuReadPte(uint64_t pa, uint64_t &word)
  {
    if (!ram.contains(pa)) return false;
    word = ram.load64(pa);
    return true;
  }
  uint64_t lastVsyncAbs() const { return vsyncAbs; }
  uint64_t lastVsyncSeq() const { return vsyncSeq; }
  template <class Fn>
  void withIntrLock(Fn &&fn) { fn(); }
  uint64_t nowUs() { return now; }
  void tick()
  {
    now = nextFrame;
    nextFrame += 8333;
    dpu.frame();
    if (irqLive() && (dpu.rd(kMdss + kMdssIntrStatus) & kMdssIntrMdp)) {
      const uint32_t bits = serviceIrq([&](uint64_t pa) { return dpu.rd(pa); }, [&](uint64_t pa, uint32_t v) { dpu.wr(pa, v); });
      if (bits) {
        sticky |= bits;
        ++handled;
        ++gen;
        if (bits & kVsyncIntf1) {
          ++vsyncSeq;
          vsyncAbs = now * 24;
        }
      }
    }
  }
  void advance(uint64_t us)
  {
    const uint64_t target = now + us;
    while (nextFrame <= target) tick();
    now = target;
  }
  void delayUs(uint32_t us) { advance(us); }
  void sleepMs(uint32_t ms) { advance(uint64_t(ms) * 1000); }
  void vsyncArm() { armed = gen; }
  bool waitVsync(uint32_t us)
  {
    const uint64_t target = now + us;
    while (nextFrame <= target) {
      tick();
      if (gen != armed) {
        armed = gen;
        return true;
      }
    }
    now = target;
    return false;
  }
  void attachIrq() { attached = true; }
  bool irqLive() const { return attached; }
  void irqMiss() {}
  void irqDelivered() {}
  uint64_t irqCount() const { return handled; }
  uint32_t takeIrqBits()
  {
    const uint32_t b = sticky;
    sticky = 0;
    return b;
  }
  void clean(const void *p, size_t n) { ram.clean(p, n); }
  bool allocTables(uint64_t **cpu, uint64_t *pa)
  {
    ram.alloc(size_t(sm::kTablePages) * 512);
    *cpu = ram.cpu.data();
    *pa = ram.pa;
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    *pa = 0x8c2000000ull;
    return true;
  }
  void freeTables()
  {
    ram.cpu.clear();
    ram.dram.clear();
  }
  uint64_t surfaceLength(const Sm8750DpuFlipRequest &r) { return static_cast<FakeSurface *>(r.surface)->length; }
  bool surfaceMap(const Sm8750DpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **)
  {
    FakeSurface *f = static_cast<FakeSurface *>(r.surface);
    if (f->pages.size() > max || f->md.prepareShared() == sm8750PrepareNone) return false;
    for (size_t i = 0; i < f->pages.size(); ++i) pages[i] = f->pages[i];
    *count = unsigned(f->pages.size());
    *cookie = new Cookie{f, true};
    ++f->refs;
    return true;
  }
  uint32_t surfaceCacheMode(void *) { return 0; }
  CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    return cachePages(count, [&](unsigned i) { return pages[i] & sm::kOutMask; },
                      [&](uint64_t, unsigned &attr) { attr = 1; return true; }, 1, 1);
  }
  bool surfaceCleanPhysical(const uint64_t *, uint64_t, uint64_t) { return true; }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (c->prepared) c->s->md.complete();
    --c->s->refs;
    delete c;
  }
  bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)
  {
    if (testBuf.pages.size() > max) return false;
    for (size_t i = 0; i < testBuf.pages.size(); ++i) pages[i] = testBuf.pages[i];
    *count = unsigned(testBuf.pages.size());
    *cookie = new Cookie{&testBuf, false};
    ++testBuf.refs;
    return true;
  }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    notes.emplace_back(line);
  }
  bool said(const char *needle) const
  {
    for (const auto &n : notes)
      if (n.find(needle) != std::string::npos) return true;
    return false;
  }
};

struct Rig {
  Ram ram;
  SmmuModel smmu;
  DpuModel dpu;
  HostHw hw{dpu, smmu, ram};
  Survey s;
  SmmuSurvey m;
  Flipper<HostHw> f{hw};
  std::vector<uint64_t> pageList = std::vector<uint64_t>(sm::kSlotPages);

  explicit Rig(bool faultRecover, bool hupcfRazWi = false)
  {
    baldur_display_smmu::WriteGuard boot;
    CHECK(bool(boot));
    boot.permit.context = baldur_display_smmu::Context::boot;
    f.pages = pageList.data();
    f.cfg.faultRecover = faultRecover;
    smmu.hupcfRazWi = hupcfRazWi;
    smmu.ram = &ram;
    dpu.smmu = &smmu;
    bootState(dpu);
    survey(s, [&](uint64_t pa) { return dpu.rd(pa); });
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    f.cfg.holdMs = 10;
    f.cfg.minuteMs = 100;
  }

  bool ready()
  {
    f.cfg.level = 4;
    return f.ladder(s, m, false);
  }
};

Sm8750DpuFlipRequest makeReq(FakeSurface *s)
{
  Sm8750DpuFlipRequest r{};
  r.size = sizeof r;
  r.version = kSm8750DpuFlipVersion;
  r.surface = s;
  r.memory = s;
  r.format = kFourccBgra;
  r.planes = 1;
  r.width = kPanelWidth;
  r.height = kPanelHeight;
  r.rowBytes = kSplashStride;
  return r;
}

void testFaultRunStateMachine()
{
  // 1. Clean flips < kFaultClean do NOT clear `row`; kFaultClean resets `row`.
  DpuFaultRun run{};
  faultFound(run, 1000u);
  CHECK(!run.over && run.count == 1u && run.row == 1u && run.clean == 0u);
  for (uint32_t i = 0; i < kFaultClean - 1u; ++i) faultNone(run);
  CHECK(run.row == 1u && run.clean == kFaultClean - 1u);
  faultNone(run);
  CHECK(run.row == 0u && run.clean == kFaultClean);

  // 2. Bad slot in 4: 1 fault followed by 3 clean flips (> kFaultMs apart) builds `row` to kFaultMax then trips on 9th.
  run = {};
  uint32_t now = 1000u;
  for (uint32_t i = 0; i < kFaultMax; ++i) {
    faultFound(run, now);
    CHECK(!run.over && run.row == i + 1u && run.count == 1u);
    for (uint32_t j = 0; j < kFaultClean - 1u; ++j) faultNone(run);
    now += kFaultMs + 100u;
  }
  faultFound(run, now);
  CHECK(run.over && run.row == kFaultMax + 1u);

  // 3. With kFaultClean clean flips between isolated faults (> kFaultMs apart), `row` resets every time -> never trips.
  run = {};
  now = 1000u;
  for (uint32_t i = 0; i < 20u; ++i) {
    faultFound(run, now);
    CHECK(!run.over && run.row == 1u);
    for (uint32_t j = 0; j < kFaultClean; ++j) faultNone(run);
    CHECK(run.row == 0u);
    now += kFaultMs + 1u;
  }

  // 4. Time window boundary: exact kFaultMs stays in same window; kFaultMs + 1 starts a fresh window.
  run = {};
  for (uint32_t i = 0; i < kFaultMax; ++i) {
    faultFound(run, 5000u + i * 10u);
    for (uint32_t j = 0; j < kFaultClean; ++j) faultNone(run);
  }
  CHECK(!run.over && run.count == kFaultMax && run.row == 0u);
  // Boundary inside same window -> trips!
  DpuFaultRun boundary = run;
  faultFound(boundary, 5000u + kFaultMs);
  CHECK(boundary.over && boundary.count == kFaultMax + 1u);
  // One ms later -> fresh window, does NOT trip!
  faultFound(run, 5000u + kFaultMs + 1u);
  CHECK(!run.over && run.count == 1u && run.row == 1u);

  // 5. 32-bit wraparound safety.
  run = {};
  faultFound(run, 0xfffffc00u);
  CHECK(!run.over && run.count == 1u);
  faultFound(run, 0x00000200u);   // elapsed 0x600 = 1536 <= kFaultMs -> same window
  CHECK(!run.over && run.count == 2u);
  faultFound(run, 0x00000401u);   // elapsed 0x801 = 2049 > kFaultMs -> new window
  CHECK(!run.over && run.count == 1u);
}

void testDefaultStrictRevert()
{
  Rig r(false);
  CHECK(r.ready());
  CHECK((r.smmu.rd(r.smmu.cb() + sm::kSctlr) & sm::kSctlrHupcf) == 0u);
  FakeSurface a(0x8d0000000ull, uint64_t(kPanelHeight) * kSplashStride);
  auto q = makeReq(&a);
  r.smmu.faultAfter = 1;
  CHECK(r.f.request(q) == kSm8750DpuFlipFault);
  CHECK(r.f.state == State::failed && !r.f.smmuOn && a.refs == 0);
  CHECK(r.f.st.faults == 0u && r.f.st.faultsRecovered == 0u);
}

void testTransientRecoveryAndHupcfVariants()
{
  for (bool razWi : {false, true}) {
    Rig r(true, razWi);
    CHECK(r.ready());
    const uint32_t sctlr = r.smmu.rd(r.smmu.cb() + sm::kSctlr);
    CHECK(((sctlr & sm::kSctlrHupcf) != 0u) == !razWi);
    CHECK(r.hw.said(razWi ? "HUPCF ignored" : "HUPCF on"));

    FakeSurface a(0x8d0000000ull, uint64_t(kPanelHeight) * kSplashStride);
    FakeSurface b(0x8e0000000ull, uint64_t(kPanelHeight) * kSplashStride);
    // Inject one transient fault on flip #1: cleared, logged BEFORE clearing (not dead0000), scanout continues.
    r.smmu.faultAfter = 1;
    auto qa = makeReq(&a);
    CHECK(r.f.request(qa) == kSm8750DpuFlipShown);
    CHECK(r.f.state == State::ready && r.f.smmuOn);
    CHECK(r.f.st.faults == 1u && r.f.st.faultsRecovered == 1u && r.f.faultRun.row == 1u);
    CHECK((r.f.fsr() & sm::kFsrFaults) == 0u);
    CHECK(!r.hw.said("dead0000"));

    // Idle watch() checks MUST NOT advance `clean` or clear `row`.
    for (int i = 0; i < 6; ++i) r.f.watch();
    CHECK(r.f.faultRun.row == 1u && r.f.faultRun.clean == 0u && r.f.state == State::ready);

    // Alternating clean flips (4 real latched flips) reset `faultRun.row` to 0.
    for (int i = 0; i < int(kFaultClean); ++i) {
      auto q = makeReq((i & 1) ? &a : &b);
      CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    }
    CHECK(r.f.faultRun.row == 0u && r.f.state == State::ready);
    CHECK(r.f.smmuStop("test-clean-stop") && !r.f.smmuOn);
  }
}

void testPersistentFaultRevertsOverBudget()
{
  Rig r(true, false);
  CHECK(r.ready());
  FakeSurface a(0x8d0000000ull, uint64_t(kPanelHeight) * kSplashStride);
  FakeSurface b(0x8e0000000ull, uint64_t(kPanelHeight) * kSplashStride);

  // 8 faults within kFaultMs are recovered; the 9th trips `over` and reverts safely.
  for (uint32_t i = 0; i < kFaultMax; ++i) {
    r.smmu.faultAfter = 1;
    auto q = makeReq((i & 1u) ? &a : &b);
    CHECK(r.f.request(q) == kSm8750DpuFlipShown);
    CHECK(r.f.state == State::ready && r.f.st.faults == i + 1u && r.f.st.faultsRecovered == i + 1u);
  }
  r.smmu.faultAfter = 1;
  // i = 7 showed &a, so switch to &b to trigger an actual hardware flip.
  auto qOver = makeReq(&b);
  CHECK(r.f.request(qOver) == kSm8750DpuFlipFault);
  CHECK(r.f.faultRun.over && r.f.state == State::failed && !r.f.smmuOn);
  CHECK(r.f.st.faults == kFaultMax + 1u && r.f.st.faultsRecovered == kFaultMax);
  CHECK(a.refs == 0 && b.refs == 0);
  CHECK(r.hw.said("over budget"));
}

}  // namespace

int main()
{
  testFaultRunStateMachine();
  testDefaultStrictRevert();
  testTransientRecoveryAndHupcfVariants();
  testPersistentFaultRevertsOverBudget();
  if (failures) {
    std::printf("dpu_fault_run_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("dpu_fault_run_host: ok\n");
  return 0;
}
