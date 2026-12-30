// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Dpu sleep-scanout probing and cold power-down/rebuild path (DpuCold.h).
#include "DpuSlicesInternal.h"

using namespace sm8750dpu;
using namespace sm8750dpu::slices;
using namespace dpu_slices_internal;

namespace {

IOService *gSleepSvc;
IOMemoryMap *gSleepGcc, *gSleepDispcc, *gSleepIntf;
bool gSleepOn;
sleep_scanout::State gSleepState;
IOLock *gSleepProbeLock;
sm8750display::Follow gDisplayFollow;
uint32_t gWakePending, gDispOnPending, gDispOffPending;
uint32_t gWakeSeq, gDispOnSeq, gDispOffSeq;

IOMemoryMap *sleepMap(uint64_t phys, uint32_t size, bool ro)
{
  IODeviceMemory *m = IODeviceMemory::withRange(phys, size);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache | (ro ? kIOMapReadOnly : 0)) : nullptr;
  if (m) m->release();
  return map;
}

bool sleepClockOpen(const char **why)
{
  if (!gSleepGcc || !gSleepDispcc) {
    if (why) *why = "unmapped";
    return false;
  }
  const auto *gcc = reinterpret_cast<const volatile uint32_t *>(gSleepGcc->getVirtualAddress());
  const auto *cc = reinterpret_cast<const volatile uint32_t *>(gSleepDispcc->getVirtualAddress());
  const sleep_scanout::GateRegs gate{gcc[sleep_scanout::kGccDispAhbOff >> 2], cc[sleep_scanout::kDispccGdscOff >> 2],
                                     cc[sleep_scanout::kDispccAhbOff >> 2], cc[sleep_scanout::kDispccMdpOff >> 2]};
  return sleep_scanout::clockGateOpen(gate, why);
}

void sleepProbeEnqueue(uint32_t *pending)
{
  if (!gSleepProbeLock) return;
  IOLockLock(gSleepProbeLock);
  ++(*pending);
  IOLockWakeup(gSleepProbeLock, &gSleepProbeLock, false);
  IOLockUnlock(gSleepProbeLock);
}

void sleepProbeMeasure(const char *kind, uint32_t seq)
{
  if (!gSleepIntf) return;
  auto *intf = reinterpret_cast<volatile uint32_t *>(gSleepIntf->getVirtualAddress());
  const auto rd = [intf](uint32_t o) -> uint32_t { return intf[o >> 2]; };
  const auto m = sleep_scanout::measureRateGate(rd, [](uint32_t ms) { IOSleep(ms); }, nowUs, sleepClockOpen, 200u);
  char body[160];
  sleep_scanout::formatRate(body, sizeof body, m);
  note("display-scan (%s #%u): %s", kind, seq, body);
}

void sleepProbeLoop(void *, wait_result_t)
{
  for (;;) {
    bool wake = false, dispOn = false, dispOff = false;
    IOLockLock(gSleepProbeLock);
    while (!gWakePending && !gDispOnPending && !gDispOffPending)
      IOLockSleep(gSleepProbeLock, &gSleepProbeLock, THREAD_UNINT);
    if (gWakePending) { gWakePending = 0; wake = true; }
    if (gDispOnPending) { gDispOnPending = 0; dispOn = true; }
    if (gDispOffPending) { gDispOffPending = 0; dispOff = true; }
    IOLockUnlock(gSleepProbeLock);
    if (wake) sleepProbeMeasure("wake", ++gWakeSeq);
    if (dispOn) sleepProbeMeasure("display-on", ++gDispOnSeq);
    if (dispOff) sleepProbeMeasure("display-off", ++gDispOffSeq);
  }
}

bool propBool(IOService *svc, const char *key, bool *known = nullptr)
{
  OSObject *o = svc ? svc->copyProperty(key) : nullptr;
  const OSBoolean *b = OSDynamicCast(OSBoolean, o);
  if (known) *known = b != nullptr;
  const bool v = b ? b->isTrue() : false;
  OSSafeReleaseNULL(o);
  return v;
}

sleep_scanout::DisplayPolicy readDisplayPolicy()
{
  sleep_scanout::DisplayPolicy pol{};
  pol.panelAlreadyStopped = gAsleep && gEnginesStopped;
  if (OSDictionary *m = IOService::serviceMatching("NativeGopDisplay")) {
    if (OSIterator *it = IOService::getMatchingServices(m)) {
      while (IOService *d = OSDynamicCast(IOService, it->getNextObject())) {
        bool known = false;
        const bool on = propBool(d, "sm8750-display-power", &known);
        if (propBool(d, "sm8750-display-power-messages")) { pol.internalKnown = known; pol.internalOff = known && !on; }
        else if (known && on) pol.externalActive = true;
      }
      it->release();
    }
    m->release();
  }
  if (OSDictionary *m = IOService::serviceMatching("Sm8750Dp")) {
    if (IOService *dp = IOService::copyMatchingService(m)) {
      if (propBool(dp, "HPD") && propBool(dp, "AltMode")) pol.externalActive = true;
      dp->release();
    }
    m->release();
  }
  return pol;
}

// ------------------------------------------------------------------------------------------- the cold path (DpuCold.h)
// sm8750-dpu-cold=N: at sleep entry, once the engines stopped, the display down to depth N; at wake, MMCX confirmed by a completed
// ACTIVE vote, the display rebuilt before the engines start. All of it on the platform action's thread, spinning (IODelay), on this
// section's own maps, made at start. A capture that refuses keeps the backlight-only sleep; a power-off step that fails takes back
// what it took down, a rebuild that fails leaves the display dark: either turns the cold path off for the boot. Nothing is loaded
// from a display block the rebuild did not power (the gate is read first).
constexpr uint64_t kCmdDb = 0x81c60000, kCmdDbBytes = 0x20000;   // AOP's command database (read only, copied once)
constexpr unsigned kCmdDbVrm = 4;              // cmd-db's slave id of a VRM resource (Linux cmd-db.h CMD_DB_HW_VRM)
constexpr uint32_t kVrmEnable = 0x4;           // qcom-rpmh-regulator.c RPMH_REGULATOR_REG_ENABLE
constexpr uint32_t kRpmhActive = 0, kRpmhSleep = 2;
constexpr uint32_t kMmTagDisplay = 0x44495350u;   // "DISP"
// NOM_L1, what MMCX is at for the boot's 575 MHz MDP clock (the level the other clients' display floor names).
constexpr uint32_t kMmcxNeed = 0x140;

struct ColdRegion {
  uint64_t pa;
  uint32_t size;
  IOMemoryMap *map;
  uintptr_t va;
};
// The panel's three pins, GCC's display branches, DISPCC, MDSS top through both DSI PHYs (0xae00000-0xae98000), VBIF.
ColdRegion gColdRegions[] = {
  {cold::pinCfg(kPanelResetGpio), 0x1000, nullptr, 0}, {cold::pinCfg(kPanelVspGpio), 0x1000, nullptr, 0},
  {cold::pinCfg(kPanelVsnGpio), 0x1000, nullptr, 0},   {kGcc + 0x27000, 0x1000, nullptr, 0},
  {kDispCc, 0x10000, nullptr, 0},                      {kMdss, 0x98000, nullptr, 0},
  {kVbif, 0x1000, nullptr, 0},
};
unsigned gColdConfigured, gColdDepth;   // sm8750-dpu-cold; the depth in force (0 after a failure)
bool gColdFailed;                       // a step failed: the cold path is off for the boot
bool gColdOff, gColdSleepVote;          // the display is off; MMCX's SLEEP vote is 0 for this sleep
baldur_display_smmu::Permit gColdMdss;   // excludes external DMA until the shared MDSS state is restored
cold::Snapshot *gColdSnap;
Sm8750MmArc gColdMmcx;
uint32_t gColdLdo;                      // the panel's vddio VRM (board.toml [display.panel.power] vddio)
Sm8750MmVotes gColdVotes;
uint32_t gColdMisses, gColdRefused;

struct ColdIo {
  uintptr_t va(uint64_t pa) const
  {
    for (const ColdRegion &r : gColdRegions)
      if (r.va && pa >= r.pa && pa - r.pa < r.size) return r.va + uintptr_t(pa - r.pa);
    return 0;
  }
  uint32_t rd(uint64_t pa)
  {
    const uintptr_t a = pa & 3u ? 0 : va(pa);
    if (!a) {
      ++gColdMisses;
      return 0xffffffffu;
    }
    return rd32(a);
  }
  bool wr(uint64_t pa, uint32_t v, int = -1)
  {
    if (!cold::storeAllowed(pa)) {
      if (++gColdRefused <= 4) note("cold: REFUSED store %#llx = %08x (not the cold path's)", (unsigned long long)pa, v);
      return false;
    }
    const uintptr_t a = va(pa);
    if (!a) {
      ++gColdMisses;
      return false;
    }
    wr32(a, v);
    return true;
  }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IODelay(1000 * ms); }   // the platform actions' thread: spin
  uint64_t nowUs() { return dpu_slices_internal::nowUs(); }
  uintptr_t irqOff() { return uintptr_t(ml_set_interrupts_enabled(FALSE)); }
  void irqRestore(uintptr_t s) { ml_set_interrupts_enabled(boolean_t(s)); }
  // The panel's vddio: its VRM's enable from apps DRV-2, completed (Linux's regulator_enable / _disable of the RPMh LDO).
  bool vddio(bool on)
  {
    const sm8750_rpmh_cmd c = {gColdLdo + kVrmEnable, on ? 1u : 0u, 1u};
    return gColdLdo && sm8750_rpmh_write_batch(kRpmhActive, &c, 1) == 0;
  }
} gColdIo;

uint32_t coldMmAddress(void *, unsigned r) { return r == SM8750_MM_MMCX ? gColdMmcx.addr : 0; }
int coldMmLevel(void *, unsigned r, uint32_t vlvl, uint32_t *hlvl) { return r == SM8750_MM_MMCX ? sm8750_mm_arc_level(&gColdMmcx, vlvl, hlvl) : -3; }
int coldMmSend(void *, const Sm8750MmCmd *cmds, unsigned n)
{
  sm8750_rpmh_cmd c[SM8750_MM_RESOURCES];
  for (unsigned i = 0; i < n && i < SM8750_MM_RESOURCES; ++i) c[i] = {cmds[i].addr, cmds[i].data, 1u};
  return n && n <= SM8750_MM_RESOURCES && sm8750_rpmh_write_batch(kRpmhActive, c, n) == 0 ? 0 : -5;
}
void coldMmSleep(void *, uint32_t ms) { IODelay(1000 * ms); }
void coldMmReport(void *, uint32_t event, uint32_t a, uint32_t b)
{
  if (event == Sm8750MmLockBusy) note("cold: the shared vote lock stayed held by %#x for %u ms", a, b);
  else if (event == Sm8750MmLockLost) note("cold: the shared vote lock was found held by %#x when given back", a);
}
const Sm8750MmVotesOps gColdMmOps = {nullptr, coldMmAddress, coldMmLevel, coldMmSend, coldMmSleep, coldMmReport};

// Under the shared vote lock (then DRV-2's, inside the write): at entry MMCX's SLEEP vote 0, unless another client needs MMCX; at
// wake the level DRV-2 holds sent ACTIVE and completed, and set as its SLEEP vote again (so a sleep without the cold path keeps it).
int coldMmcx(bool sleepOff, uint32_t *held)
{
  if (int rc = sm8750_mm_lock(&gColdVotes)) return rc;
  int rc = Sm8750MmOk;
  *held = sm8750_mm_load(&sm8750_mm_votes[sm8750_mm_sent_index(SM8750_MM_MMCX)]);
  if (!(sm8750_mm_load(&sm8750_mm_votes[SM8750_MM_SENT_VALID]) & (1u << SM8750_MM_MMCX))) {
    rc = Sm8750MmNoLevel;   // never voted through the cache: a SLEEP vote would not be flushed against a wake one
  } else if (sleepOff) {
    const sm8750_rpmh_cmd c = {gColdMmcx.addr, 0, 0};
    if (sm8750_mm_holders(&gColdVotes, SM8750_MM_MMCX) & ~(1u << SM8750_MM_DISPLAY)) rc = Sm8750MmBusy;
    else if (sm8750_rpmh_write_batch(kRpmhSleep, &c, 1)) rc = Sm8750MmSend;
  } else {
    const sm8750_rpmh_cmd c = {gColdMmcx.addr, *held, 1u};
    if (sm8750_rpmh_write_batch(kRpmhActive, &c, 1) || sm8750_rpmh_write_batch(kRpmhSleep, &c, 1)) rc = Sm8750MmSend;
  }
  sm8750_mm_unlock(&gColdVotes);
  return rc;
}

// What the DISPCC PLLs read (at start, or a refused capture's): which PLL the MDP and AHB sources take, and each PLL's words.
void coldCcNote(const char *tag)
{
  static const char *const kSource[] = {"pll0", "pll1", "xo", "no parent of its map"};
  const cold::Snapshot &s = *gColdSnap;
  note("%s: DISPCC mdp source cfg %08x (%s), ahb source cfg %08x (%s): PLLs in use%s%s%s", tag, s.rcgCfg[cold::kRcgMdp],
       kSource[cold::ccPllOf(true, s.rcgCfg[cold::kRcgMdp])], s.rcgCfg[cold::kRcgAhb],
       kSource[cold::ccPllOf(false, s.rcgCfg[cold::kRcgAhb])], s.ccUse & 1u ? " pll0" : "", s.ccUse & 2u ? " pll1" : "",
       s.ccUse ? "" : " none");
  for (unsigned p = 0; p < 2; ++p) {
    const uint32_t *w = s.pll[p];   // cold::kPllWords' order: L, ALPHA, CONFIG_CTL, _U, _U1, USER_CTL, _U, TEST_CTL, _U
    note("%s: DISPCC pll%u (%s, %s): mode %08x opmode %08x user %08x %08x l %08x alpha %08x config %08x %08x %08x test %08x %08x",
         tag, p, s.ccUse & (1u << p) ? "in use" : "unused", cold::pllRunning(s.ccMode[p], s.ccOpmode[p]) ? "running" : "not running",
         s.ccMode[p], s.ccOpmode[p], w[5], w[6], w[0], w[1], w[2], w[3], w[4], w[7], w[8]);
  }
}

// machdep.sm8750_dpu_cold: the depth the next sleeps power the display down to, 0 up to the boot's sm8750-dpu-cold (whose start
// made what that depth needs), so that one boot can compare depths. Refused after a failure turned the path off for the boot.
int coldDepthSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gColdDepth, __ATOMIC_RELAXED));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || unsigned(value) > gColdConfigured || gColdFailed) return EINVAL;
  __atomic_store_n(&gColdDepth, unsigned(value), __ATOMIC_RELAXED);
  note("cold: depth %d from the next sleep (machdep.sm8750_dpu_cold; the boot's sm8750-dpu-cold=%u)", value, gColdConfigured);
  return 0;
}
void registerColdDepthSysctl()
{
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "sm8750_dpu_cold";
  oid.oid_handler = coldDepthSysctl;
  oid.oid_fmt = "I";
  oid.oid_descr = "Sm8750Dpu cold path depth for the next sleeps (0 .. sm8750-dpu-cold)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}

// At start, with interrupts on: the maps, cmd-db's two resources, the display's MMCX need (so DRV-2's vote is in the cache).
void coldInit()
{
  uint32_t n = cold::kMdssDepth;   // the panel, the DSI link and MDSS, MMCX let go
  PE_parse_boot_argn("sm8750-dpu-cold", &n, sizeof n);
  if (!n) return;
  gColdConfigured = n > cold::kMdssDepth ? cold::kMdssDepth : n;
  const char *why = nullptr;
  for (ColdRegion &r : gColdRegions) {
    IODeviceMemory *m = IODeviceMemory::withRange(r.pa, r.size);
    r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!r.map) why = "a display region could not be mapped";
    else r.va = uintptr_t(r.map->getVirtualAddress());
  }
  gColdSnap = why ? nullptr : static_cast<cold::Snapshot *>(IOMallocZero(sizeof(cold::Snapshot)));
  if (!why && !gColdSnap) why = "no memory for the capture";
  if (!why) {
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    IODeviceMemory *m = db ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (map) {
      const uintptr_t va = uintptr_t(map->getVirtualAddress());
      for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
        const uint32_t w = rd32(va + i);
        memcpy(db + i, &w, 4);
      }
      map->release();
      if (sm8750_mm_cmd_db(db, kCmdDbBytes, kPanelVddio, kCmdDbVrm, &gColdLdo, nullptr, nullptr)) why = "cmd-db has no panel vddio";
      else if (gColdConfigured >= cold::kMdssDepth && sm8750_mm_cmd_db_arc(db, kCmdDbBytes, "mmcx.lvl", &gColdMmcx))
        why = "cmd-db has no mmcx.lvl";
    } else {
      why = "cmd-db could not be read";
    }
    if (db) IOFreeData(db, kCmdDbBytes);
  }
  if (!why && gColdConfigured >= cold::kMdssDepth) {
    gColdVotes.words = sm8750_mm_votes;
    gColdVotes.lock = &sm8750_mm_votes_owner;
    gColdVotes.tag = kMmTagDisplay;
    gColdVotes.client = SM8750_MM_DISPLAY;
    gColdVotes.bound_ms = 100;
    gColdVotes.floor[SM8750_MM_MMCX] = kMmcxNeed;
    gColdVotes.ops = &gColdMmOps;
    const uint32_t need[SM8750_MM_RESOURCES] = {0, kMmcxNeed, 0};
    const int rc = sm8750_mm_votes_update(&gColdVotes, 1u << SM8750_MM_MMCX, need);
    note("cold: the display's MMCX need %#x: %s, hlvl %u, %u command(s) sent", kMmcxNeed, rc ? "FAILED" : "ok",
         gColdVotes.level[SM8750_MM_MMCX], gColdVotes.count);
    if (rc) why = "the display's MMCX vote failed";
  }
  if (why) {
    note("cold: sm8750-dpu-cold=%u off: %s", gColdConfigured, why);
    gColdConfigured = 0;
    return;
  }
  gColdDepth = gColdConfigured;
  registerColdDepthSysctl();
  note("cold: sm8750-dpu-cold=%u: vddio %s at %#x, mmcx.lvl at %#x (%u levels); a sleep with the internal display off powers it "
       "down to depth %u", gColdDepth, kPanelVddio, gColdLdo, gColdMmcx.addr, gColdMmcx.count, gColdDepth);
  // The PLLs depth 3 stops and rebuilds, as the boot left them (loads only: DISPCC is in MMCX, up while the display runs).
  if (gColdDepth >= cold::kMdssDepth) {
    cold::readCcPlls(gColdIo, *gColdSnap);
    coldCcNote("cold");
  }
}

// Sleep entry, both engines stopped (the gate was open for that).
void coldSleep(unsigned seq)
{
  gColdOff = gColdSleepVote = false;
  const unsigned depth = __atomic_load_n(&gColdDepth, __ATOMIC_RELAXED);
  if (!depth) return;
  if (depth >= cold::kMdssDepth && !baldur_display_smmu::acquireWrite(gColdMdss)) {
    note("cold #%u: kept (the display context is in use)", seq);
    return;
  }
  const char *why = "";
  if (!cold::capture(gColdIo, depth, *gColdSnap, &why)) {
    const cold::Snapshot &s = *gColdSnap;
    if (s.ccRefused >= 0)
      note("cold #%u: kept (%s: pll%d, mode %08x opmode %08x user %08x): the panel keeps its power", seq, why, s.ccRefused,
           s.ccMode[s.ccRefused], s.ccOpmode[s.ccRefused], s.pll[s.ccRefused][cold::kPllUserCtlWord]);
    else
      note("cold #%u: kept (%s): the panel keeps its power", seq, why);
    if (s.ccRead) {
      char tag[16];
      snprintf(tag, sizeof tag, "cold #%u", seq);
      coldCcNote(tag);
    }
    baldur_display_smmu::release(gColdMdss);
    return;
  }
  const cold::Report off = cold::powerOff(gColdIo, *gColdSnap);
  if (!off.ok) {
    const cold::Report undo = cold::powerOn(gColdIo, *gColdSnap, off.reached);
    note("cold #%u: off FAILED at %s (%s; DCS %02x: %s, %u stores): undone from depth %u %s in %llu ms%s%s; cold off for this boot",
         seq, off.step, off.failed, off.lastDcs, off.dcsWhy, off.stores, off.reached, undo.ok ? "ok" : "FAILED",
         (unsigned long long)(undo.us / 1000), undo.ok ? "" : " at ", undo.ok ? "" : undo.failed);
    gColdDepth = 0;
    gColdFailed = true;
    if (undo.ok || off.reached < cold::kMdssDepth) baldur_display_smmu::release(gColdMdss);
    return;
  }
  gColdOff = true;
  const char *vote = "not asked";
  if (gColdSnap->depth >= cold::kMdssDepth) {
    uint32_t held = 0;
    const int rc = coldMmcx(true, &held);
    gColdSleepVote = rc == Sm8750MmOk;
    vote = rc == Sm8750MmOk ? "0 (held level " : rc == Sm8750MmBusy ? "kept: another client needs it (" : "kept: FAILED (";
    note("cold #%u: off to depth %u in %llu ms (%u stores, DCS %u, DISPCC PLLs%s%s%s); MMCX sleep vote %s%u)", seq,
         gColdSnap->depth, (unsigned long long)(off.us / 1000), off.stores, off.dcsSent, gColdSnap->ccUse & 1u ? " pll0" : "",
         gColdSnap->ccUse & 2u ? " pll1" : "", gColdSnap->ccUse ? "" : " none", vote, held);
    return;
  }
  note("cold #%u: off to depth %u in %llu ms (%u stores, DCS %u); MMCX %s", seq, gColdSnap->depth,
       (unsigned long long)(off.us / 1000), off.stores, off.dcsSent, vote);
}

// A rebuilt link's hosts: TEST_PATTERN_GEN_CTRL as their power-on left it; the boot chain's words outside Linux's that the power-on
// had changed (power-on value -> the value written back); the configuration words that still read otherwise than at sleep entry.
void coldDsiNote(unsigned seq, const cold::Report &on)
{
  const auto list = [](char *out, size_t size, const cold::Report::Diff *d, unsigned n) {
    size_t at = 0;
    out[0] = 0;
    for (unsigned k = 0; k < n && at < size; ++k)
      at += size_t(snprintf(out + at, size - at, "%s dsi%u+%03x %08x->%08x", k ? "," : ":", d[k].link, d[k].off, d[k].was, d[k].now));
  };
  char reset[12 * 30 + 1], differ[4 * 30 + 1];
  list(reset, sizeof reset, on.reset, on.resets);
  list(differ, sizeof differ, on.diff, on.diffs);
  note("cold #%u: DSI hosts rebuilt: test-pattern control at power-on %08x/%08x; %u/%u boot chain words the power-on had "
       "changed, written back%s; %u/%u configuration words read otherwise than at sleep entry%s", seq, on.tpgFound[0],
       on.tpgFound[1], on.resetDiffer[0], on.resetDiffer[1], reset, on.dsiDiffer[0], on.dsiDiffer[1], differ);
}

// Wake, before the engines start: true when the display is powered and they may.
bool coldWake(unsigned seq, bool *rebuilt)
{
  *rebuilt = false;
  if (!gColdConfigured) return true;   // as without the cold path
  if (gColdConfigured >= cold::kMdssDepth && gColdMmcx.addr) {
    uint32_t held = 0;
    const int rc = coldMmcx(false, &held);
    if (rc && (rc != Sm8750MmNoLevel || gColdSleepVote)) {
      note("cold #%u: MMCX's ACTIVE vote (hlvl %u) did not complete (%d): the display is not touched", seq, held, rc);
      gColdOff = gColdSleepVote = false;
      gColdDepth = 0;
      gColdFailed = true;
      return false;
    }
    gColdSleepVote = false;
  }
  if (gColdOff) {
    gColdOff = false;
    const cold::Report on = cold::powerOn(gColdIo, *gColdSnap, gColdSnap->depth);
    if (on.dsiChecked) coldDsiNote(seq, on);
    if (on.ok) {
      *rebuilt = true;
      note("cold #%u: on from depth %u in %llu ms (%u stores, DCS %u)", seq, gColdSnap->depth, (unsigned long long)(on.us / 1000),
           on.stores, on.dcsSent);
    } else {
      note("cold #%u: on FAILED at %s (%s; DCS %02x: %s, %u sent) after %llu ms; cold off for this boot", seq, on.step, on.failed,
           on.lastDcs, on.dcsWhy, on.dcsSent, (unsigned long long)(on.us / 1000));
      gColdDepth = 0;
      gColdFailed = true;
    }
  }
  const char *why = "";
  if (sleepClockOpen(&why)) return true;
  note("cold #%u: the display clocks are not open (%s): the engines stay stopped, the display dark", seq, why);
  return false;
}

}  // namespace

namespace dpu_slices_internal {

void sleepScanoutInit(IOService *dpu)
{
  if (!dpu || gSleepSvc || gA.level < 2) return;
  uint32_t en = 1;
  PE_parse_boot_argn("sm8750-dpu-sleep-scanout", &en, sizeof en);
  gSleepOn = en != 0;
  gSleepSvc = dpu;
  gSleepGcc = sleepMap(sleep_scanout::kGccDispPage, sleep_scanout::kGccDispPageSize, true);
  gSleepDispcc = sleepMap(sleep_scanout::kDispccPage, sleep_scanout::kDispccPageSize, true);
  gSleepIntf = sleepMap(sleep_scanout::kIntfPage, sleep_scanout::kIntfPageSize, false);
  if (gSleepOn) coldInit();
  dpu->setProperty("IOPlatformSleepAction", sleep_scanout::kPlatformActionPriority, 32);
  dpu->setProperty("IOPlatformWakeAction", sleep_scanout::kPlatformActionPriority, 32);
  gSleepProbeLock = IOLockAlloc();
  if (gSleepProbeLock) {
    thread_t t = nullptr;
    if (kernel_thread_start(sleepProbeLoop, nullptr, &t) == KERN_SUCCESS) thread_deallocate(t);
    gDisplayFollow.start([](void *, int st) {
      if (st == sm8750display::kOn) sleepProbeEnqueue(&gDispOnPending);
      else if (st == sm8750display::kOff) sleepProbeEnqueue(&gDispOffPending);
    }, nullptr);
  }
}

void sleepScanoutPreSleep()
{
  if (!gSleepOn || !gSleepSvc) return;
  const auto pol = readDisplayPolicy();
  if (pol.internalKnown) gDisplayOff = pol.internalOff;
  gSleepExternalActive = pol.externalActive;
  const auto act = sleep_scanout::evaluatePolicy(pol);
  if (act != sleep_scanout::PolicyAction::StopEngines) {
    gSleepScanoutStopped = false;
    publishScanout(gSleepSvc);
    note("sleep scanout: %s (int=%u/%u ext=%u)", act == sleep_scanout::PolicyAction::AlreadyStopped ? "panel-asleep" : "kept-running",
         unsigned(pol.internalKnown), unsigned(pol.internalOff), unsigned(pol.externalActive));
    return;
  }
  if (!gSleepIntf) { gSleepScanoutStopped = false; publishScanout(gSleepSvc); return; }
  const char *why = "closed";
  const bool open = sleepClockOpen(&why);
  auto *intf = reinterpret_cast<volatile uint32_t *>(gSleepIntf->getVirtualAddress());
  flipPanelBegin();
  const auto rd = [intf](uint32_t o) -> uint32_t { return intf[o >> 2]; };
  const auto wr = [intf](uint32_t o, uint32_t v) { intf[o >> 2] = v; __asm__ volatile("dsb sy" ::: "memory"); };
  const auto out = sleep_scanout::stop(rd, wr, [](uint32_t us) { IODelay(us); }, open, why, gSleepState);
  if (!out.ok) flipPanelEnd(false);
  gSleepScanoutStopped = gSleepState.stopped;
  publishScanout(gSleepSvc);
  note("sleep scanout: %s (wrote=%#x st=%#x/%#x f=%u/%u)", out.why, out.wroteMask, out.after.st[0], out.after.st[1], out.after.f[0], out.after.f[1]);
  if (out.ok) coldSleep(gSleepState.seq);
}

void sleepScanoutPostResume()
{
  if (!gSleepSvc) return;
  if (gSleepOn) {
    gSleepExternalActive = false;
    if (gSleepState.stopped) {
      bool rebuilt = false;
      const bool powered = coldWake(gSleepState.seq, &rebuilt);   // with sm8750-dpu-cold=0: true, nothing read
      auto *intf = gSleepIntf ? reinterpret_cast<volatile uint32_t *>(gSleepIntf->getVirtualAddress()) : nullptr;
      if (!powered) {
        note("sleep scanout: resume skipped: the display is not powered");
      } else if (intf) {
        const auto rd = [intf](uint32_t o) -> uint32_t { return intf[o >> 2]; };
        const auto wr = [intf](uint32_t o, uint32_t v) { intf[o >> 2] = v; __asm__ volatile("dsb sy" ::: "memory"); };
        const auto out = sleep_scanout::start(rd, wr, [](uint32_t us) { IODelay(us); }, gSleepState);
        note("sleep scanout: resume %s (wrote=%#x st=%#x/%#x f=%u/%u)", out.why, out.wroteMask, out.after.st[0], out.after.st[1], out.after.f[0], out.after.f[1]);
        if (rebuilt) cold::interruptsOn(gColdIo, *gColdSnap);
      } else { gSleepState.stoppedMask = 0; gSleepState.stopped = false; }
      if (powered && rebuilt) baldur_display_smmu::release(gColdMdss);
      flipPanelEnd(!powered);
    }
    gSleepScanoutStopped = gSleepState.stopped;
    publishScanout(gSleepSvc);
  }
  sleepProbeEnqueue(&gWakePending);
}

}  // namespace dpu_slices_internal
