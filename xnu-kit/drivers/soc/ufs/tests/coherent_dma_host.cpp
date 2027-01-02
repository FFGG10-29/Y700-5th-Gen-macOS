// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan+-Werror tests for Baldur UFS Stage-1 coherent DMA:
//   - SmmuTakeover.h: ufsSmmuFreeAsid() avoiding ASID 0 and occupied active banks, Stage-1 coherent CBAR/PTE constants,
//     S2idle suspend/resume state verification & restoration, CBAR switch + rollback on rejection, boot-arg policy.
//   - RootCommands.h: mandatory 6-read two-way runtime coherency probe (hostProbeSnoop) against a dual-copy CPU-cache
//     + DRAM controller model across all 4 coherency quadrants (none, write-only, read-only, two-way), SMMU fault
//     injection, identical LBA0/LBA1 guard, and native-ufs-coherent=0 forced incoherent mode.
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define NATIVE_UFS_DATA_WRITES 1

// ---- Minimal kernel stubs required by RootCommands.h ----
using IOReturn = int;
enum : IOReturn {
  kIOReturnSuccess = 0,
  kIOReturnBadArgument = 1,
  kIOReturnNotReady = 2,
  kIOReturnBusy = 3,
  kIOReturnIOError = 4,
  kIOReturnTimeout = 5,
  kIOReturnUnsupported = 6,
  kIOReturnNotWritable = 7,
  kIOReturnError = 8,
};
enum { kMicrosecondScale = 1000, kMillisecondScale = 1000000, THREAD_UNINT = 0 };
struct IOLock {};
static void IOLockLock (IOLock *) {}
static void IOLockUnlock (IOLock *) {}
static void IOLockSleep (IOLock *, void *, int) { assert (!"unexpected IOLockSleep"); }
static void IOLockWakeup (IOLock *, void *, bool) {}
static void IODelay (unsigned) {}
static void IOSleep (unsigned) {}

static uint64_t gNow = 1000;
static uint64_t mach_absolute_time (void) { return ++gNow; }
static void clock_interval_to_deadline (uint32_t interval, uint32_t scale, uint64_t *deadline)
{
  *deadline = gNow + uint64_t (interval) * (scale == kMillisecondScale ? 1000ULL : 1ULL);
}
static uint64_t hostMicros (uint64_t ticks) { return ticks; }

// ---- Dual-copy memory model: CPU cache vs DRAM ----
static constexpr uint64_t kBase = 0x8c8000000ULL;
static constexpr size_t kMemory = 8U << 20;
alignas (4096) static uint8_t gCpu[kMemory];
alignas (4096) static uint8_t gRam[kMemory];
static bool gReadsSnoop = false;   // controller DMA reads see CPU cache
static bool gWritesSnoop = false;  // controller DMA writes update CPU cache
static uint64_t gCacheCleanCalls = 0, gCacheCivacCalls = 0, gCacheInvalCalls = 0;
static uint64_t gCoherentReleaseCalls = 0, gCoherentAcquireCalls = 0;

static size_t offsetOf (const void *p)
{
  const auto addr = reinterpret_cast<uintptr_t> (p);
  const auto base = reinterpret_cast<uintptr_t> (gCpu);
  assert (addr >= base && addr < base + kMemory);
  return static_cast<size_t> (addr - base);
}

static void forEachLine (const void *p, size_t n, void (*fn) (size_t))
{
  if (!n) return;
  const size_t from = offsetOf (p) & ~size_t (63);
  const size_t to = (offsetOf (p) + n + 63) & ~size_t (63);
  assert (to <= kMemory);
  for (size_t at = from; at < to; at += 64) fn (at);
}

static void cacheClean (const void *p, size_t n)
{
  ++gCacheCleanCalls;
  forEachLine (p, n, [] (size_t at) { memcpy (gRam + at, gCpu + at, 64); });
}

static void cacheCivac (const void *p, size_t n)
{
  ++gCacheCivacCalls;
  forEachLine (p, n, [] (size_t at) { memcpy (gRam + at, gCpu + at, 64); });
}

static void cacheInvalidate (const void *p, size_t n)
{
  ++gCacheInvalCalls;
  forEachLine (p, n, [] (size_t at) { memcpy (gCpu + at, gRam + at, 64); });
}

static void ufsCoherentRelease (void) { ++gCoherentReleaseCalls; }
static void ufsCoherentAcquire (void) { ++gCoherentAcquireCalls; }

static uint64_t hostDmaAddress (const void *p) { return kBase + offsetOf (p); }

static void dmaRead (uint64_t at, void *to, size_t n)
{
  assert (at >= kBase && at + n <= kBase + kMemory);
  memcpy (to, (gReadsSnoop ? gCpu : gRam) + (at - kBase), n);
}

static void dmaWrite (uint64_t at, const void *from, size_t n)
{
  assert (at >= kBase && at + n <= kBase + kMemory);
  memcpy (gRam + (at - kBase), from, n);
  if (gWritesSnoop) memcpy (gCpu + (at - kBase), from, n);
}

// ---- Simulated UFS controller & disk ----
struct SimHost {
  uintptr_t hc = 0x1d84000;
  uint8_t *virt = gCpu;
  uint64_t phys = kBase;
  IOLock *lock = nullptr;
  bool ready = true;
  bool down = false;
};
static SimHost gHost;

static constexpr uint32_t kDiskBlocks = 64;
static std::vector<uint8_t> gDisk (size_t (kDiskBlocks) * 4096U);
static uint32_t gDoorbell = 0;
static uint32_t gIsr = 0;
static uint32_t gCommandsRun = 0;
static uint32_t gForceCorruptRound = 0;  // 1-indexed command count to corrupt read data (0 = off)

static uint32_t read32 (uintptr_t, unsigned offset);
static void hostWrite (unsigned offset, uint32_t value);

#include "Baldur.h"
#include "BaldurSlotSwitch.h"
#include "RootDiagnostics.h"
#include "RootTransportLayout.h"
#include "RootUnmap.h"
#include "SmmuTakeover.h"
#include "TransferPoll.h"
#include "UfsAsyncQueue.h"

static UfsRootDiagnostics gRootDiagnostic;
static IOReturn recordTransport (IOReturn result, uint32_t ocs)
{
  gRootDiagnostic.ocs = ocs;
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  return result;
}
static uint64_t gDmaLimit = 1ULL << 36;
static bool hostInterruptMode (void) { return false; }
static bool hostAsyncSubmit (const struct UfsSlot &, uint64_t, UfsAsyncCallback, void *) { return false; }
static bool hostAsyncSubmitDirect (const struct UfsSlot &, uint64_t) { return false; }
static void hostAsyncWaitDirect (unsigned, int *, uint32_t *, bool *) {}
static bool hostAsyncDown (void) { return false; }
static bool hostAsyncRecovering (void) { return false; }
static bool hostRecoverOwner (void) { return false; }
static bool hostRecoverFault (const char *) { return false; }
static void hostRequeueLater (unsigned) {}
static void hostCpuQosBegin (void) {}
static void hostCpuQosEnd (void) {}
static void hostAccountStoreOp (bool, uint64_t) {}
static void hostDmaCleanPhys (const struct UfsPrd *, unsigned) {}
static void hostDmaCivacPhys (const struct UfsPrd *, unsigned) {}
static void hostDmaInvalPhys (const struct UfsPrd *, unsigned) {}
static unsigned storeMode (void) { return 2; }

#include "RootCommands.h"

static void executeUfsEntry (unsigned entry)
{
  const int slotIdx = gEntrySlot[entry];
  assert (slotIdx >= 0);
  const UfsSlot &slot = gSlotGeom[slotIdx];
  uint32_t utrd[8];
  const uint64_t utrdPa = kBase + offsetOf (slot.utrd);
  dmaRead (utrdPa, utrd, sizeof (utrd));
  const uint64_t ucdPa = uint64_t (utrd[4]) | (uint64_t (utrd[5]) << 32);
  assert (ucdPa == slot.ucdPhys && (utrd[2] & 0xffU) == 0x0fU);

  uint8_t ucd[1024];
  dmaRead (ucdPa, ucd, sizeof (ucd));
  assert (ucd[0] == 0x01 && ucd[2] == 0);

  uint8_t rsp[64] = {};
  rsp[0] = 0x21;
  rsp[2] = ucd[2];
  rsp[3] = ucd[3];

  const uint8_t *cdb = ucd + 16;
  const uint32_t lba = loadBe32 (cdb + 2);
  const uint32_t blocks = (uint32_t (cdb[7]) << 8) | cdb[8];
  assert ((cdb[0] == 0x28 || cdb[0] == 0x2a) && lba + blocks <= kDiskBlocks);
  assert (loadBe32 (ucd + 12) == blocks * 4096U);

  const unsigned prds = utrd[7] & 0xffffU;
  std::vector<uint32_t> prdt (size_t (prds) * 4U);
  dmaRead (ucdPa + kPrdtOffset, prdt.data (), prdt.size () * 4U);

  ++gCommandsRun;
  uint64_t done = 0;
  for (unsigned i = 0; i < prds; ++i) {
    const uint64_t pa = uint64_t (prdt[4 * i]) | (uint64_t (prdt[4 * i + 1]) << 32);
    const uint32_t bytes = prdt[4 * i + 3] + 1U;
    uint8_t *diskPtr = gDisk.data () + uint64_t (lba) * 4096U + done;
    if (cdb[0] == 0x28) {
      std::vector<uint8_t> tmp (diskPtr, diskPtr + bytes);
      if (gForceCorruptRound && gCommandsRun == gForceCorruptRound) tmp[0] ^= 0xffU;
      dmaWrite (pa, tmp.data (), bytes);
    } else {
      dmaRead (pa, diskPtr, bytes);
    }
    done += bytes;
  }
  assert (done == uint64_t (blocks) * 4096U);

  dmaWrite (ucdPa + kRspOffset, rsp, sizeof (rsp));
  const uint32_t ocsOk = 0;
  dmaWrite (utrdPa + 8, &ocsOk, sizeof (ocsOk));
}

static uint32_t read32 (uintptr_t, unsigned offset)
{
  if (offset == 0x20) return gIsr;
  assert (offset == 0x58);
  if (gDoorbell) {
    const unsigned entry = static_cast<unsigned> (__builtin_ctz (gDoorbell));
    executeUfsEntry (entry);
    gDoorbell &= ~(1U << entry);
  }
  return gDoorbell;
}

static void hostWrite (unsigned offset, uint32_t value)
{
  if (offset == 0x20) gIsr &= ~value;
  else if (offset == 0x58) {
    assert (!(gDoorbell & value));
    gDoorbell |= value;
  }
}

static UfsPrd gTestPrds[kSlots][kMaxPrds];
static IOLock gTestLock;

static void resetModel (bool readsSnoop, bool writesSnoop, bool identicalLba01 = false)
{
  gReadsSnoop = readsSnoop;
  gWritesSnoop = writesSnoop;
  gUfsCoherent = false;
  gUfsProbing = false;
  gUfsProbeCommand = false;
  gHost.ready = true;
  gHost.down = false;
  gDoorbell = 0;
  gIsr = 0;
  gCommandsRun = 0;
  gForceCorruptRound = 0;
  gCacheCleanCalls = gCacheCivacCalls = gCacheInvalCalls = 0;
  gCoherentReleaseCalls = gCoherentAcquireCalls = 0;
  gSlotPrds = gTestPrds;

  memset (gCpu, 0xee, kMemory);
  memset (gRam, 0x77, kMemory);
  for (size_t i = 0; i < gDisk.size (); ++i) {
    gDisk[i] = static_cast<uint8_t> (((i / 4096U) * 37U + (i & 255U) * 13U + 0x11U) & 0xffU);
  }
  // Block 0: protective MBR signature; Block 1: EFI PART header (distinct from block 0 unless identicalLba01).
  memset (gDisk.data (), 0x11, 4096);
  gDisk[510] = 0x55;
  gDisk[511] = 0xaa;
  memcpy (gDisk.data () + 4096, "EFI PART", 8);
  if (identicalLba01) memcpy (gDisk.data (), gDisk.data () + 4096, 4096);

  hostSlotGeometryRegionA (kRegionSlots);
  hostSlotsInit (kRegionSlots, &gTestLock);
  gAllowedData = { 4, kDiskBlocks - 1 };
  gStoreRegionFirst = 4;
  gStoreRegionBlocks = kDiskBlocks - 4;
}

// ---- Test 1: Free ASID selection (avoiding ASID 0 and occupied active banks) ----
static void testFreeAsidSelection (void)
{
  std::vector<uint32_t> smmu (UFS_SMMU_SIZE / 4U, 0U);
  const auto rd = [&] (unsigned off) -> uint32_t { return smmu[off / 4U]; };
  const auto setBank = [&] (unsigned b, bool active, uint32_t ttbr0Asid, uint32_t ttbr1Asid) {
    const unsigned cb = (128U + b) * 1024U;
    smmu[cb] = active ? kUfsSmmuSctlrIdentity : 0U;
    smmu[cb + 0x24U / 4U] = (ttbr0Asid << 16) | 0x8U;
    smmu[cb + 0x2cU / 4U] = (ttbr1Asid << 16);
  };

  // Prefers bank index itself when free.
  assert (ufsSmmuFreeAsid (128, 81, 80, rd) == 80U);

  // Own bank's existing ASID does not block re-selecting itself.
  setBank (80, true, 80, 80);
  assert (ufsSmmuFreeAsid (128, 81, 80, rd) == 80U);

  // Inactive bank (SCTLR.M == 0) holding stale ASID 80 does not block 80.
  setBank (3, false, 80, 80);
  assert (ufsSmmuFreeAsid (128, 81, 80, rd) == 80U);

  // Active bank holding 80 in TTBR0 forces skip to 81.
  setBank (3, true, 80, 7);
  assert (ufsSmmuAsidInUse (128, 81, 80, 80, rd));
  assert (ufsSmmuFreeAsid (128, 81, 80, rd) == 81U);

  // Active bank holding 81 in TTBR1 forces skip to 82.
  setBank (4, true, 9, 81);
  assert (ufsSmmuAsidInUse (128, 81, 80, 81, rd));
  assert (ufsSmmuFreeAsid (128, 81, 80, rd) == 82U);

  // Bank 0 NEVER returns ASID 0 -> returns 1.
  assert (ufsSmmuAsidInUse (128, 81, 0, 0, rd));
  assert (ufsSmmuFreeAsid (128, 81, 0, rd) == 1U);

  // Wrap-around past 255 NEVER returns ASID 0 -> wraps to 1 (or next free).
  std::fill (smmu.begin (), smmu.end (), 0U);
  setBank (1, true, 255, 1);
  assert (ufsSmmuFreeAsid (128, 128, 255, rd) == 2U);

  // 127 active banks occupying 2*b and 2*b+1: own bank (126) is ignored -> returns 252.
  std::fill (smmu.begin (), smmu.end (), 0U);
  for (unsigned b = 0; b < 128; ++b) setBank (b, true, 2U * b, 2U * b + 1U);
  assert (ufsSmmuFreeAsid (128, 127, 126, rd) == 252U);

  // Exhaustion: if all 255 non-zero ASIDs (1..255) are held by other active banks -> returns 0.
  std::fill (smmu.begin (), smmu.end (), 0U);
  for (unsigned b = 0; b < 128; ++b) {
    if (b == 127) continue;
    setBank (b, true, 2U * b + 1U, 2U * b + 2U);
  }
  // Banks 0..126 cover ASIDs 1..254; bank 126 TTBR1 is 254. Add bank 127 as 255, check bank 128 (if 129 banks).
  setBank (127, true, 255U, 255U);
  assert (ufsSmmuFreeAsid (128, 129, 128, rd) == 0U);
}

// ---- Test 2: Stage-1 coherent attributes, CBAR switch/rollback, and S2idle resume verification/restore ----
static void testSmmuStateAndSuspendResume (void)
{
  // Verify exact ARM SMMUv2 / VMSAv8-64 bitfields.
  static_assert (kUfsSmmuCbarBypass == 0x10000U, "bypass CBAR");
  static_assert (kUfsSmmuCbarStage1 == 0x1f300U, "Stage-1 WB/NSH CBAR");
  static_assert (kUfsSmmuBlockWbIs == 0xf41ULL, "Stage-1 nG|AF|SH=IS|AP=RW|WB block");
  static_assert ((kUfsSmmuBlockWbIs & (1ULL << 11)) != 0, "nG bit must be set for private ASID");

  std::vector<uint32_t> smmu (UFS_SMMU_SIZE / 4U, 0U);
  bool rejectCoherentCbar = false;
  unsigned ctxTlbiCount = 0, glbTlbiCount = 0;

  const auto rd = [&] (unsigned off) -> uint32_t { return smmu[off / 4U]; };
  const auto wr = [&] (unsigned off, uint32_t v) {
    if (off == 0x1000U + 4U * 80U && rejectCoherentCbar && v == kUfsSmmuCbarStage1) {
      // Simulate hypervisor refusing MEMATTR=0xf/BPSHCFG=3 write.
      smmu[off / 4U] = kUfsSmmuCbarBypass;
      return;
    }
    if (off == (128U + 80U) * 4096U + 0x618U) ++ctxTlbiCount;
    if (off == 0x68U) ++glbTlbiCount;
    smmu[off / 4U] = v;
  };
  const auto syncWait = [&] (unsigned) -> bool { return true; };

  UfsSmmuState st;
  st.valid = true;
  st.stream = kUfsStream;
  st.slot = 5;
  st.bank = 80;
  st.pages = 128;
  st.banks = 81;
  st.asid = 80;
  st.cbar = kUfsSmmuCbarBypass;
  st.cba2r = 1U;
  st.tcr2 = 0x38001U;
  st.tcr = 0x80351cU;
  st.mair0 = kUfsSmmuMairWb;
  st.sctlr = kUfsSmmuSctlrIdentity;
  st.tablePhys = 0x8c9000000ULL;

  // Initial restore programs full bank + stream route and passes verifyUfsSmmuState.
  assert (restoreUfsSmmuState (st, rd, wr, syncWait) == nullptr);
  assert (verifyUfsSmmuState (st, rd));
  assert (ctxTlbiCount == 1 && glbTlbiCount == 1);

  // Switch CBAR to Stage-1 coherent (0x1f300) succeeds.
  assert (switchUfsSmmuCbar (st, kUfsSmmuCbarStage1, rd, wr, syncWait) == nullptr);
  assert (st.cbar == kUfsSmmuCbarStage1);
  assert (rd (0x1000U + 4U * 80U) == kUfsSmmuCbarStage1);
  assert (verifyUfsSmmuState (st, rd));

  // Rollback to incoherent CBAR (0x10000) succeeds.
  assert (switchUfsSmmuCbar (st, kUfsSmmuCbarBypass, rd, wr, syncWait) == nullptr);
  assert (st.cbar == kUfsSmmuCbarBypass);
  assert (rd (0x1000U + 4U * 80U) == kUfsSmmuCbarBypass);
  assert (verifyUfsSmmuState (st, rd));

  // Hypervisor rejecting 0x1f300 returns error AND rolls hardware + st.cbar cleanly back to 0x10000.
  rejectCoherentCbar = true;
  assert (switchUfsSmmuCbar (st, kUfsSmmuCbarStage1, rd, wr, syncWait) != nullptr);
  assert (st.cbar == kUfsSmmuCbarBypass);
  assert (rd (0x1000U + 4U * 80U) == kUfsSmmuCbarBypass);
  assert (verifyUfsSmmuState (st, rd));
  rejectCoherentCbar = false;

  // Re-enable coherent CBAR for S2idle suspend/resume checks.
  assert (switchUfsSmmuCbar (st, kUfsSmmuCbarStage1, rd, wr, syncWait) == nullptr);
  assert (verifyUfsSmmuState (st, rd));

  // S2idle resume fast-path: intact state passes verify without rewriting registers.
  const unsigned tlbiBefore = ctxTlbiCount;
  assert (verifyUfsSmmuState (st, rd));
  assert (ctxTlbiCount == tlbiBefore);

  // S2idle deep collapse: bank wiped to 0 -> verify detects it, restore brings bank + ASID + CBAR back.
  const unsigned cb = (128U + 80U) * 4096U;
  smmu[cb / 4U] = 0U;
  smmu[(0x1000U + 4U * 80U) / 4U] = 0U;
  smmu[(0x800U + 4U * 5U) / 4U] = 0U;
  assert (!verifyUfsSmmuState (st, rd));
  assert (restoreUfsSmmuState (st, rd, wr, syncWait) == nullptr);
  assert (st.asid == 80U);
  assert (verifyUfsSmmuState (st, rd));

  // S2idle resume ASID collision: another active bank stole ASID 80 while UFS slept -> verify detects collision,
  // restore allocates a fresh non-zero ASID (81) and re-programs TTBR0/TTBR1 cleanly.
  const unsigned otherCb = (128U + 12U) * 4096U;
  smmu[otherCb / 4U] = kUfsSmmuSctlrIdentity;
  smmu[(otherCb + 0x24U) / 4U] = (80U << 16);
  assert (!verifyUfsSmmuState (st, rd));
  assert (restoreUfsSmmuState (st, rd, wr, syncWait) == nullptr);
  assert (st.asid == 81U);
  assert (rd (cb + 0x24U) == (static_cast<uint32_t> (st.tablePhys >> 32) | (81U << 16)));
  assert (rd (cb + 0x2cU) == (81U << 16));
  assert (verifyUfsSmmuState (st, rd));
}

// ---- Test 3: native-ufs-coherent=0 boot-arg override forces incoherent mode ----
static void testBootArgOverride (void)
{
  assert (ufsCoherenceWantedValue (false, 0U) == true);   // absent -> enabled (probe required)
  assert (ufsCoherenceWantedValue (true, 1U) == true);    // native-ufs-coherent=1 -> enabled (probe required)
  assert (ufsCoherenceWantedValue (true, 0U) == false);   // native-ufs-coherent=0 -> forced off

  // Even on a two-way coherent hardware model, when native-ufs-coherent=0 skips the probe,
  // gUfsCoherent stays false and software cache maintenance runs on every read & write.
  resetModel (/*readsSnoop=*/true, /*writesSnoop=*/true);
  const bool wantCoherent = ufsCoherenceWantedValue (true, 0U);
  assert (!wantCoherent);
  assert (!gUfsCoherent);

  uint8_t *buf = gCpu + (5U << 20);
  memset (buf, 0xaa, 4096);
  assert (hostRead4k (0, 1, 1, buf) == kIOReturnSuccess);
  assert (memcmp (buf, gDisk.data () + 4096, 4096) == 0);
  assert (gCacheCivacCalls > 0 && gCacheInvalCalls > 0);
  assert (gCoherentReleaseCalls == 0 && gCoherentAcquireCalls == 0);

  memset (buf, 0x3c, 4096);
  assert (hostWrite4k (0, 10, 1, buf, true) == kIOReturnSuccess);
  assert (memcmp (gDisk.data () + 10 * 4096, buf, 4096) == 0);
  assert (gCacheCleanCalls > 0);
}

// ---- Test 4: 6-read two-way runtime coherency probe across all 4 hardware quadrants ----
static void testTwoWayProbeQuadrants (void)
{
  alignas (4096) uint8_t ref[4096];
  alignas (4096) uint8_t ref0[4096];
  uint8_t *const probeBuf = gCpu + (5U << 20);
  uint8_t *const ioBuf = gCpu + (6U << 20);

  for (unsigned ways = 0; ways < 4; ++ways) {
    const bool readsSnoop = (ways & 1U) != 0;
    const bool writesSnoop = (ways & 2U) != 0;
    resetModel (readsSnoop, writesSnoop);

    // Reference blocks read via incoherent software-maintained path (matching hostBringUp).
    assert (hostRead4k (0, 1, 1, gCpu + (4U << 20)) == kIOReturnSuccess);
    memcpy (ref, gCpu + (4U << 20), 4096);
    assert (hostRead4k (0, 0, 1, gCpu + (4U << 20)) == kIOReturnSuccess);
    memcpy (ref0, gCpu + (4U << 20), 4096);
    assert (memcmp (ref, ref0, 4096) != 0);

    int outcome = 0;
    const uint32_t cmdsBefore = gCommandsRun;
    const bool passed = hostProbeSnoop (probeBuf, hostDmaAddress (probeBuf), ref, ref0,
                                        [] () { return false; }, &outcome);
    const uint32_t probeCmds = gCommandsRun - cmdsBefore;

    assert (!gUfsProbing && !gUfsProbeCommand && !gHost.down);
    assert (gUfsCoherent == passed);

    if (!writesSnoop) {
      // Write-incoherent (both reads=0,writes=0 and reads=1,writes=0): fails on round 1!
      assert (!passed);
      assert (outcome == -1);
      assert (probeCmds == 1U);
    } else if (!readsSnoop) {
      // Write-coherent ONLY (reads=0,writes=1): passes 3 write-snoop rounds, caught on round 4 (read-snoop)!
      assert (!passed);
      assert (outcome == -4);
      assert (probeCmds == 4U);
    } else {
      // Two-way coherent (reads=1,writes=1): passes all 6 reads!
      assert (passed);
      assert (outcome == 1);
      assert (probeCmds == 6U);
    }

    // Verify subsequent APFS-like reads and writes produce 100% exact data in BOTH coherent and fallback modes,
    // and that software cache maintenance is dropped ONLY when two-way coherent passed.
    gCacheCleanCalls = gCacheCivacCalls = gCacheInvalCalls = 0;
    gCoherentReleaseCalls = gCoherentAcquireCalls = 0;

    for (uint32_t lba = 8; lba < 16; ++lba) {
      for (size_t i = 0; i < 4096; ++i) ioBuf[i] = static_cast<uint8_t> ((lba * 53U + i * 7U) & 0xffU);
      // Dirty CPU cache without cleaning; on write-only/incoherent hardware, fallback cacheClean MUST flush to DRAM.
      assert (hostWrite4k (0, lba, 1, ioBuf, true) == kIOReturnSuccess);
      assert (memcmp (gDisk.data () + uint64_t (lba) * 4096U, ioBuf, 4096) == 0);

      // Dirty ioBuf with stale pattern before reading back.
      memset (ioBuf, 0xdd, 4096);
      assert (hostRead4k (0, lba, 1, ioBuf) == kIOReturnSuccess);
      assert (memcmp (ioBuf, gDisk.data () + uint64_t (lba) * 4096U, 4096) == 0);
    }

    if (passed) {
      assert (gCacheCleanCalls == 0 && gCacheCivacCalls == 0 && gCacheInvalCalls == 0);
      assert (gCoherentReleaseCalls > 0 && gCoherentAcquireCalls > 0);
    } else {
      assert (gCacheCleanCalls > 0 && gCacheCivacCalls > 0 && gCacheInvalCalls > 0);
    }
  }
}

// ---- Test 5: Probe edge cases (SMMU fault, late round failure, identical LBA0/LBA1, bad args) ----
static void testProbeEdgeCases (void)
{
  alignas (4096) uint8_t ref[4096];
  alignas (4096) uint8_t ref0[4096];
  uint8_t *const probeBuf = gCpu + (5U << 20);

  // 5a. Identical LBA 0 and LBA 1 cannot prove read-direction snooping -> refuse (-11) and stay incoherent.
  resetModel (true, true, /*identicalLba01=*/true);
  memcpy (ref, gDisk.data () + 4096, 4096);
  memcpy (ref0, gDisk.data (), 4096);
  int outcome = 0;
  assert (!hostProbeSnoop (probeBuf, hostDmaAddress (probeBuf), ref, ref0, [] () { return false; }, &outcome));
  assert (outcome == -11 && !gUfsCoherent && gCommandsRun == 0);

  // 5b. SMMU fault injected on round 6 -> fails (-6) and stays incoherent.
  resetModel (true, true);
  memcpy (ref, gDisk.data () + 4096, 4096);
  memcpy (ref0, gDisk.data (), 4096);
  unsigned faultChecks = 0;
  assert (!hostProbeSnoop (probeBuf, hostDmaAddress (probeBuf), ref, ref0,
                           [&] () { return ++faultChecks == 6; }, &outcome));
  assert (outcome == -6 && !gUfsCoherent && !gUfsProbing && !gUfsProbeCommand);

  // 5c. Data mismatch on round 3 (last write-snoop round) -> fails (-3) and stays incoherent.
  resetModel (true, true);
  memcpy (ref, gDisk.data () + 4096, 4096);
  memcpy (ref0, gDisk.data (), 4096);
  gForceCorruptRound = 3;
  assert (!hostProbeSnoop (probeBuf, hostDmaAddress (probeBuf), ref, ref0, [] () { return false; }, &outcome));
  assert (outcome == -3 && !gUfsCoherent);

  // 5d. Data mismatch on round 6 (last read-snoop round) -> fails (-6) and stays incoherent.
  resetModel (true, true);
  memcpy (ref, gDisk.data () + 4096, 4096);
  memcpy (ref0, gDisk.data (), 4096);
  gForceCorruptRound = 6;
  assert (!hostProbeSnoop (probeBuf, hostDmaAddress (probeBuf), ref, ref0, [] () { return false; }, &outcome));
  assert (outcome == -6 && !gUfsCoherent);

  // 5e. Null / misaligned buffer rejected (-10).
  assert (!hostProbeSnoop (nullptr, hostDmaAddress (probeBuf), ref, ref0, [] () { return false; }, &outcome));
  assert (outcome == -10 && !gUfsCoherent);
  assert (!hostProbeSnoop (probeBuf, hostDmaAddress (probeBuf) + 64, ref, ref0, [] () { return false; }, &outcome));
  assert (outcome == -10 && !gUfsCoherent);
}

int main (void)
{
  testFreeAsidSelection ();
  testSmmuStateAndSuspendResume ();
  testBootArgOverride ();
  testTwoWayProbeQuadrants ();
  testProbeEdgeCases ();
  std::puts ("PASS: ufs-coherent-dma (free ASID, Stage-1 CBAR/S2idle restore, 6-read two-way probe, native-ufs-coherent=0 fallback)");
  return 0;
}
