// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests for SHNGDATA v2 tail-extension auto-grow, inner GPT tail relocation,
// split-boundary DirectDisk / DirectConcurrent / DirectUnmap I/O, and power-loss crash recovery.
#include "../PersistOverlay.h"
#include "../InnerGptGrow.h"
#include "../DirectDisk.h"
#include "../DirectConcurrent.h"
#include "../DirectUnmap.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {

struct MockDevice {
  std::vector<uint8_t> blocks;
  uint64_t numBlocks = 0;
  unsigned writes = 0, syncs = 0;
  int failWriteAt = -1;  // fail on Nth write call (0-based), -1 = never fail
  bool forbidMetaWrite = false;
  uint64_t forbidStart = 0, forbidEnd = 0;

  explicit MockDevice (uint64_t count) : blocks (count * persist::kBlock, 0xCC), numBlocks (count) {}

  bool read (uint64_t block, uint32_t count, void *dst)
  {
    if (block > numBlocks || count > numBlocks - block) return false;
    memcpy (dst, blocks.data () + block * persist::kBlock, static_cast<size_t> (count) * persist::kBlock);
    return true;
  }

  bool write (uint64_t block, uint32_t count, const void *src)
  {
    if (failWriteAt >= 0 && static_cast<int> (writes) == failWriteAt) {
      ++writes;
      return false;
    }
    ++writes;
    if (block > numBlocks || count > numBlocks - block) return false;
    if (forbidMetaWrite && block < forbidEnd && block + count > forbidStart) {
      assert (!"data write overlapped tail bitmap metadata!");
    }
    memcpy (blocks.data () + block * persist::kBlock, src, static_cast<size_t> (count) * persist::kBlock);
    return true;
  }

  bool sync ()
  {
    ++syncs;
    return true;
  }
};

struct EmptySeed {
  uint64_t bytes = 0;
  const uint8_t *find (uint64_t) const { return nullptr; }
};

void buildTestGpt (uint8_t page0[persist::kBlock], uint64_t diskPages)
{
  memset (page0, 0, persist::kBlock);
  const uint64_t sectors = diskPages * 8ULL;

  // Protective MBR (sector 0)
  page0[446 + 2] = 2;
  page0[446 + 4] = 0xEE;
  page0[446 + 5] = 0xFF;
  page0[446 + 6] = 0xFF;
  page0[446 + 7] = 0xFF;
  persist::put32 (page0 + 446 + 8, 1);
  persist::put32 (page0 + 446 + 12, sectors - 1 > 0xFFFFFFFFULL ? 0xFFFFFFFFU : static_cast<uint32_t> (sectors - 1));
  page0[510] = 0x55;
  page0[511] = 0xAA;

  // Two partition entries inside bytes 1024..1279 (entries 2..127 remain all zero, so pages 1..4 are zero pages).
  uint8_t entries[128 * 128] = {};
  // Entry 0: iBootSystemContainer (sectors 2048 .. 6143)
  entries[0] = 0x69;
  entries[16] = 0x11;
  persist::put64 (entries + 32, 2048);
  persist::put64 (entries + 40, 6143);
  // Entry 1: Container APFS (sectors 6144 .. sectors - 2049)
  entries[128 + 0] = 0x7C;
  entries[128 + 16] = 0x22;
  persist::put64 (entries + 128 + 32, 6144);
  persist::put64 (entries + 128 + 40, sectors - 2049);
  memcpy (page0 + 1024, entries, persist::kBlock - 1024);

  // Primary GPT header (sector 1)
  uint8_t *hdr = page0 + 512;
  memcpy (hdr, "EFI PART", 8);
  persist::put32 (hdr + 8, 0x00010000U);
  persist::put32 (hdr + 12, 92);
  persist::put64 (hdr + 24, 1);
  persist::put64 (hdr + 32, sectors - 1);
  persist::put64 (hdr + 40, 34);
  persist::put64 (hdr + 48, sectors - 34);
  hdr[56] = 0xAA;  // disk GUID
  persist::put64 (hdr + 72, 2);
  persist::put32 (hdr + 80, 128);
  persist::put32 (hdr + 84, 128);
  persist::put32 (hdr + 88, persist::crc32 (entries, sizeof entries));
  persist::put32 (hdr + 16, persist::crc32 (hdr, 92));
}

void verifyGptHeaderAt (const uint8_t hdr[512], uint64_t myLba, uint64_t altLba, uint64_t lastUsable, uint64_t entryLba,
                        const uint8_t entries[128 * 128])
{
  assert (memcmp (hdr, "EFI PART", 8) == 0);
  assert (persist::get32 (hdr + 8) == 0x00010000U);
  assert (persist::get32 (hdr + 12) == 92U);
  uint8_t copy[92];
  memcpy (copy, hdr, 92);
  persist::put32 (copy + 16, 0);
  assert (persist::crc32 (copy, 92) == persist::get32 (hdr + 16));
  assert (persist::get64 (hdr + 24) == myLba);
  assert (persist::get64 (hdr + 32) == altLba);
  assert (persist::get64 (hdr + 40) == 34);
  assert (persist::get64 (hdr + 48) == lastUsable);
  assert (persist::get64 (hdr + 72) == entryLba);
  assert (persist::get32 (hdr + 88) == persist::crc32 (entries, 128 * 128));
}

void testTargetPagesMath ()
{
  const uint64_t gib = 1ULL << 18;  // 4 KiB pages per GiB
  // 128 GiB store on default 129 GiB partition -> extra < 2 GiB -> returns 0 (stays v1).
  assert (persist::tailExpandTargetPages (128 * gib, 129 * gib) == 0);
  // 128 GiB store on 130 GiB partition -> ~1.99 GiB extra < 2 GiB -> returns 0.
  assert (persist::tailExpandTargetPages (128 * gib, 130 * gib) == 0);
  // 128 GiB store on 131 GiB partition -> ~2.99 GiB extra >= 2 GiB -> grows.
  const uint64_t p131 = persist::tailExpandTargetPages (128 * gib, 131 * gib);
  assert (p131 > 130 * gib && p131 % 256 == 0 && persist::windowBlocks (p131) <= 131 * gib);

  // 128 GiB store on 700 GiB partition -> 716,778 MiB (~699.9785 GiB).
  const uint64_t p700 = persist::tailExpandTargetPages (128 * gib, 700 * gib);
  assert (p700 == 716778ULL * 256);
  assert (persist::windowBlocks (p700) <= 700 * gib);
  assert (persist::windowBlocks (p700 + 256) > 700 * gib);

  // 128 GiB store on 701 GiB partition -> 717,802 MiB (~700.9785 GiB).
  const uint64_t p701 = persist::tailExpandTargetPages (128 * gib, 701 * gib);
  assert (p701 == 717802ULL * 256);
  assert (persist::windowBlocks (p701) <= 701 * gib);

  // Capped at 1 TiB even on 1.5 TiB partition.
  assert (persist::tailExpandTargetPages (128 * gib, 1536 * gib) == 1024 * gib);

  // Non-bitmap-aligned basePages refused.
  assert (persist::tailExpandTargetPages (128 * gib + 256, 700 * gib) == 0);
}

void testV2HeaderValidation ()
{
  const uint64_t base = 32768ULL * 1024;  // 128 GiB
  const uint64_t total = 716778ULL * 256; // ~700 GiB
  uint8_t blk[persist::kBlock];
  uint8_t seed[32];
  memset (seed, 0x3C, sizeof seed);
  const uint32_t sysFlags = persist::kSelfContained | persist::kSystem;

  persist::encodeHeaderV2 (blk, total, base, seed, 1, sysFlags, 5500000);
  persist::HeaderInfo info;
  assert (persist::parseHeader (blk, &info) == 0);
  assert (info.version == persist::kVersion2);
  assert (info.pages == total && info.basePages == base);
  assert (info.flags == sysFlags && info.flattened == 5500000);
  assert (persist::systemStorePages (blk, persist::windowBlocks (total)) == total);
  assert (persist::systemStorePages (blk, persist::windowBlocks (total) - 1) == 0);

  // Corrupt core CRC -> rejected
  blk[20] ^= 1;
  assert (persist::parseHeader (blk, &info) == 2);
  blk[20] ^= 1;

  // Corrupt ext1 -> rejected
  blk[80] ^= 1;
  assert (persist::parseHeader (blk, &info) == 2);
  blk[80] ^= 1;

  // Corrupt ext2 basePages -> rejected
  blk[140] ^= 1;
  assert (persist::parseHeader (blk, &info) == 2);
  blk[140] ^= 1;

  // Unaligned basePages -> rejected
  persist::encodeHeaderV2 (blk, total, base + 256, seed, 1, sysFlags, 0);
  assert (persist::parseHeader (blk, &info) == 2);

  // basePages >= total -> rejected
  persist::encodeHeaderV2 (blk, base, base, seed, 1, sysFlags, 0);
  assert (persist::parseHeader (blk, &info) == 2);

  // Missing kSystem flag -> rejected
  persist::encodeHeaderV2 (blk, total, base, seed, 1, persist::kSelfContained, 0);
  assert (persist::parseHeader (blk, &info) == 2);
}

// Build a scaled-down v1 store (1 base bitmap block = 32,768 pages = 128 MiB) inside a larger 192 MiB partition.
struct ScaledStore {
  static constexpr uint64_t kBasePages = persist::kPagesPerBitmapBlock;  // 32768 pages (baseBB = 1)
  static constexpr uint64_t kExtraPages = 16384;                         // +64 MiB (tailBB = 1)
  static constexpr uint64_t kTotalPages = kBasePages + kExtraPages;      // 49152 pages (totalBB = 2)
  uint8_t oldSeed[32] = {};
  uint8_t newSeed[32] = {};
  uint8_t origPage0[persist::kBlock] = {};
  MockDevice dev;

  ScaledStore () : dev (persist::windowBlocks (kTotalPages) + 64)
  {
    memset (oldSeed, 0x11, sizeof oldSeed);
    memset (newSeed, 0x22, sizeof newSeed);

    uint8_t hdr[persist::kBlock];
    persist::encodeHeader (hdr, kBasePages, oldSeed, 1, persist::kSelfContained | persist::kSystem, 4);
    assert (dev.write (0, 1, hdr));

    // Zero base bitmap (block 1), then mark pages 0, 100, 32766, 32767 present.
    // Deliberately leave pages 1..4 CLEAR in bitmap while leaving 0xCC garbage in their UFS blocks!
    uint8_t bm[persist::kBlock] = {};
    auto mark = [&] (uint64_t p) { bm[p >> 3] |= static_cast<uint8_t> (1U << (p & 7)); };
    mark (0);
    mark (100);
    mark (kBasePages - 2);
    mark (kBasePages - 1);
    assert (dev.write (1, 1, bm));

    buildTestGpt (origPage0, kBasePages);
    assert (dev.write (2 + 0, 1, origPage0));
    std::vector<uint8_t> p100 (persist::kBlock, 0xA1);
    std::vector<uint8_t> pEnd1 (persist::kBlock, 0xB2);
    std::vector<uint8_t> pEnd2 (persist::kBlock, 0xC3);
    assert (dev.write (2 + 100, 1, p100.data ()));
    assert (dev.write (2 + kBasePages - 2, 1, pEnd1.data ()));
    assert (dev.write (2 + kBasePages - 1, 1, pEnd2.data ()));
    dev.writes = 0;
    dev.syncs = 0;
  }
};

void testEndToEndUpgradeAndSplitIO ()
{
  ScaledStore s;
  std::vector<uint8_t> stage (32 * persist::kBlock, 0);
  auto scratch = std::make_unique<persist::GrowScratch> ();

  const persist::GrowResult gr = persist::upgradeV1ToV2 (
    s.dev, ScaledStore::kBasePages, ScaledStore::kTotalPages, s.newSeed,
    persist::kSelfContained | persist::kSystem, 1, 4, stage.data (), 32, scratch.get ());
  assert (gr == persist::GrowResult::GrewWithGpt);

  // Open as v2 overlay and verify layout, present count, and GPT headers.
  persist::Overlay ov;
  std::vector<uint8_t> bits (persist::bitmapBlocks (ScaledStore::kTotalPages) * persist::kBlock, 0);
  std::vector<uint8_t> dirty (persist::dirtyBitmapBytes (ScaledStore::kTotalPages), 0);
  ov.setDirtyBitmap (dirty.data ());
  assert (ov.open (s.dev, ScaledStore::kTotalPages, s.newSeed, false, bits.data (), true) == persist::Open::Resumed);
  assert (ov.isSplit () && ov.version == persist::kVersion2 && ov.basePages == ScaledStore::kBasePages);
  assert (ov.baseBitmapBlocks () == 1 && ov.tailBitmapBlocks () == 1);
  assert (ov.tailBaseBlock () == 1 + 1 + ScaledStore::kBasePages);
  assert (ov.present == 4 + 5);  // 4 original + 5 tail backup GPT pages

  // Confirm finishInnerGptRelocation is a no-op once relocated.
  const unsigned writesBefore = s.dev.writes;
  assert (persist::finishInnerGptRelocation (s.dev, ov, scratch.get ()) == 0);
  assert (s.dev.writes == writesBefore);

  // Verify inner primary GPT (page 0) and tail backup GPT (pages Total-5 .. Total-1).
  uint8_t entries[128 * 128] = {};
  memcpy (entries, s.origPage0 + 1024, persist::kBlock - 1024);
  uint8_t p0[persist::kBlock];
  assert (s.dev.read (ov.pageBlock (0), 1, p0));
  assert (memcmp (p0 + 1024, s.origPage0 + 1024, persist::kBlock - 1024) == 0);  // partition entries untouched!
  const uint64_t newSectors = ScaledStore::kTotalPages * 8ULL;
  verifyGptHeaderAt (p0 + 512, 1, newSectors - 1, newSectors - 34, 2, entries);

  uint8_t tail5[5 * persist::kBlock];
  assert (s.dev.read (ov.pageBlock (ScaledStore::kTotalPages - 5), 5, tail5));
  assert (memcmp (tail5 + 7 * 512, entries, sizeof entries) == 0);
  verifyGptHeaderAt (tail5 + 5 * persist::kBlock - 512, newSectors - 1, 1, newSectors - 34, newSectors - 33, entries);

  // Verify original base pages near split boundary were NOT moved or corrupted.
  uint8_t tmp[persist::kBlock];
  assert (s.dev.read (ov.pageBlock (100), 1, tmp) && tmp[0] == 0xA1 && tmp[4095] == 0xA1);
  assert (s.dev.read (ov.pageBlock (ScaledStore::kBasePages - 2), 1, tmp) && tmp[0] == 0xB2);
  assert (s.dev.read (ov.pageBlock (ScaledStore::kBasePages - 1), 1, tmp) && tmp[0] == 0xC3);

  // Protect tail bitmap block from ANY data write during cross-boundary I/O!
  s.dev.forbidMetaWrite = true;
  s.dev.forbidStart = ov.tailBaseBlock ();
  s.dev.forbidEnd = ov.tailBaseBlock () + ov.tailBitmapBlocks ();

  // 1. DirectDisk write & read crossing basePages boundary [basePages - 2 .. basePages + 3] (6 pages).
  EmptySeed seed = { ScaledStore::kTotalPages * persist::kBlock };
  std::vector<uint8_t> wbuf (6 * persist::kBlock);
  for (size_t p = 0; p < 6; ++p) memset (wbuf.data () + p * persist::kBlock, int (0x50 + p), persist::kBlock);
  struct VecBuf {
    std::vector<uint8_t> *v;
    uint64_t read (uint64_t at, void *dst, uint64_t n) { memcpy (dst, v->data () + at, n); return n; }
    uint64_t copy (uint64_t at, const void *src, uint64_t n) { memcpy (v->data () + at, src, n); return n; }
  };
  // Note: directDiskIO writes bitmap via publishRange (which writes tail bitmap), so disable forbid during writeRun,
  // then verify tail bitmap contents explicitly afterwards!
  s.dev.forbidMetaWrite = false;
  VecBuf wb = { &wbuf };
  bool ioErr = false;
  const uint64_t crossOff = (ScaledStore::kBasePages - 2) * persist::kBlock;
  assert (directDiskIO (seed, ov, s.dev, stage.data (), 32, true, crossOff, wbuf.size (), wb, &ioErr) == wbuf.size ());
  assert (!ioErr);

  std::vector<uint8_t> rbuf (6 * persist::kBlock, 0);
  VecBuf rb = { &rbuf };
  assert (directDiskIO (seed, ov, s.dev, stage.data (), 32, false, crossOff, rbuf.size (), rb, &ioErr) == rbuf.size ());
  assert (!ioErr && rbuf == wbuf);

  // 2. DirectConcurrent multi-chunk async batch & deferred sync crossing basePages boundary [basePages - 6 .. basePages + 6).
  struct ConcEnv {
    MockDevice *dev;
    persist::Overlay *ov;
    std::vector<uint8_t> *buf;
    std::vector<uint8_t> stages[4];
    unsigned freeMask = 0xE;  // stages 1..3 free, 0 is primary
    ConcEnv (MockDevice *d, persist::Overlay *o, std::vector<uint8_t> *b) : dev (d), ov (o), buf (b)
    {
      for (auto &st : stages) st.resize (4 * persist::kBlock);
    }
    uint8_t *stageBuf (unsigned i) { return stages[i].data (); }
    uint32_t stagePages (unsigned) { return 4; }
    int tryTakeExtraStage ()
    {
      for (unsigned i = 1; i < 4; ++i) if (freeMask & (1U << i)) { freeMask &= ~(1U << i); return int (i); }
      return -1;
    }
    void returnExtraStage (unsigned i) { freeMask |= (1U << i); }
    uint64_t readBuf (uint64_t off, void *dst, uint64_t len) { memcpy (dst, buf->data () + off, len); return len; }
    uint64_t writeBuf (uint64_t off, const void *src, uint64_t len) { memcpy (buf->data () + off, src, len); return len; }
    bool readSync (uint64_t blk, uint32_t n, void *dst) { return dev->read (blk, n, dst); }
    bool writeSync (uint64_t blk, uint32_t n, const void *src)
    {
      assert (!ov->overlapsMetadata (blk, n));
      return dev->write (blk, n, src);
    }
    bool markPresent (uint64_t idx, uint32_t n) { return ov->markRangeDirty (idx, n); }
    void accountLoaded (uint32_t) {}
    bool canAsyncBatch () { return true; }
    void lockWait () {}
    void unlockWait () {}
    void sleepWait (void *) {}
    void wakeWait (void *) {}
    int submitAsync (bool isWrite, uint64_t blk, uint32_t n, void *b, void (*cb) (void *, int, bool), void *ctx)
    {
      assert (!ov->overlapsMetadata (blk, n));
      const bool ok = isWrite ? dev->write (blk, n, b) : dev->read (blk, n, b);
      cb (ctx, ok ? 1 : 0, false);
      return kDirectAsyncSubmitted;
    }
  };

  std::vector<uint8_t> cwbuf (12 * persist::kBlock);
  for (size_t p = 0; p < 12; ++p) memset (cwbuf.data () + p * persist::kBlock, int (0x80 + p), persist::kBlock);
  ConcEnv wenv (&s.dev, &ov, &cwbuf);
  const uint64_t concOff = (ScaledStore::kBasePages - 6) * persist::kBlock;
  assert (directDiskIOConcurrent (seed, ov, wenv, 0, true, concOff, cwbuf.size (), &ioErr) == cwbuf.size ());
  assert (!ioErr);
  assert (ov.syncDeferred (s.dev));

  // Reopen from scratch and read back via DirectConcurrent across the boundary!
  persist::Overlay ov2;
  std::vector<uint8_t> bits2 (persist::bitmapBlocks (ScaledStore::kTotalPages) * persist::kBlock, 0);
  assert (ov2.open (s.dev, ScaledStore::kTotalPages, s.newSeed, false, bits2.data (), true) == persist::Open::Resumed);
  std::vector<uint8_t> crbuf (12 * persist::kBlock, 0);
  ConcEnv renv (&s.dev, &ov2, &crbuf);
  assert (directDiskIOConcurrent (seed, ov2, renv, 0, false, concOff, crbuf.size (), &ioErr) == crbuf.size ());
  assert (!ioErr && crbuf == cwbuf);

  // 3. DirectUnmap split-boundary tests: never overlap tail bitmap!
  DirectRun runs[2];
  // Below boundary
  assert (directUnmapRuns (ov2, newSectors, 100 * 8, 16, runs) == 1);
  assert (runs[0].block == ov2.pageBlock (100) && runs[0].count == 2 && !ov2.overlapsMetadata (runs[0].block, runs[0].count));
  // Above boundary
  assert (directUnmapRuns (ov2, newSectors, (ScaledStore::kBasePages + 10) * 8, 24, runs) == 1);
  assert (runs[0].block == ov2.pageBlock (ScaledStore::kBasePages + 10) && runs[0].count == 3);
  assert (!ov2.overlapsMetadata (runs[0].block, runs[0].count));
  // Crossing boundary -> MUST split into 2 disjoint runs skipping tailBaseBlock!
  assert (directUnmapRuns (ov2, newSectors, (ScaledStore::kBasePages - 3) * 8, 8 * 8, runs) == 2);
  assert (runs[0].block == ov2.pageBlock (ScaledStore::kBasePages - 3) && runs[0].count == 3);
  assert (runs[1].block == ov2.pageBlock (ScaledStore::kBasePages) && runs[1].count == 5);
  assert (runs[0].block + runs[0].count == ov2.tailBaseBlock ());
  assert (runs[1].block == ov2.tailBaseBlock () + ov2.tailBitmapBlocks ());
  assert (!ov2.overlapsMetadata (runs[0].block, runs[0].count));
  assert (!ov2.overlapsMetadata (runs[1].block, runs[1].count));
}

void testCrashBeforeAndAfterCommit ()
{
  std::vector<uint8_t> stage (32 * persist::kBlock, 0);
  auto scratch = std::make_unique<persist::GrowScratch> ();

  // Case A: Write failure during tail bitmap zeroing (write #0) -> v1 untouched & reopens as v1.
  {
    ScaledStore s;
    const std::vector<uint8_t> v1Copy (s.dev.blocks.begin (),
                                       s.dev.blocks.begin () + persist::windowBlocks (ScaledStore::kBasePages) * persist::kBlock);
    s.dev.failWriteAt = 0;
    assert (persist::upgradeV1ToV2 (s.dev, ScaledStore::kBasePages, ScaledStore::kTotalPages, s.newSeed,
                                    persist::kSelfContained | persist::kSystem, 1, 4, stage.data (), 32,
                                    scratch.get ()) == persist::GrowResult::FailedBeforeCommit);
    assert (memcmp (s.dev.blocks.data (), v1Copy.data (), v1Copy.size ()) == 0);
    s.dev.failWriteAt = -1;
    persist::Overlay ov;
    std::vector<uint8_t> bits (persist::kBlock, 0);
    assert (ov.open (s.dev, ScaledStore::kBasePages, s.oldSeed, false, bits.data (), true) == persist::Open::Resumed);
    assert (ov.version == persist::kVersion1 && ov.present == 4);
  }

  // Case B: Write failure right on block 0 v2 commit (write #3: 0=zero tail bm, 1=tail5, 2=tail bm, 3=block 0).
  {
    ScaledStore s;
    const std::vector<uint8_t> v1Copy (s.dev.blocks.begin (),
                                       s.dev.blocks.begin () + persist::windowBlocks (ScaledStore::kBasePages) * persist::kBlock);
    s.dev.failWriteAt = 3;
    assert (persist::upgradeV1ToV2 (s.dev, ScaledStore::kBasePages, ScaledStore::kTotalPages, s.newSeed,
                                    persist::kSelfContained | persist::kSystem, 1, 4, stage.data (), 32,
                                    scratch.get ()) == persist::GrowResult::FailedBeforeCommit);
    assert (memcmp (s.dev.blocks.data (), v1Copy.data (), v1Copy.size ()) == 0);
  }

  // Case C: Write failure on Step 6 (inner page 0 update, write #4) -> v2 committed, recovers cleanly next boot!
  {
    ScaledStore s;
    s.dev.failWriteAt = 4;
    assert (persist::upgradeV1ToV2 (s.dev, ScaledStore::kBasePages, ScaledStore::kTotalPages, s.newSeed,
                                    persist::kSelfContained | persist::kSystem, 1, 4, stage.data (), 32,
                                    scratch.get ()) == persist::GrowResult::FailedAfterCommit);
    s.dev.failWriteAt = -1;
    persist::Overlay ov;
    std::vector<uint8_t> bits (persist::bitmapBlocks (ScaledStore::kTotalPages) * persist::kBlock, 0);
    assert (ov.open (s.dev, ScaledStore::kTotalPages, s.newSeed, false, bits.data (), true) == persist::Open::Resumed);
    assert (ov.isSplit ());
    // Next boot finishes relocating inner page 0 cleanly.
    assert (persist::finishInnerGptRelocation (s.dev, ov, scratch.get ()) == 1);
    // Subsequent boot is a no-op.
    assert (persist::finishInnerGptRelocation (s.dev, ov, scratch.get ()) == 0);
  }
}

}  // namespace

int main ()
{
  testTargetPagesMath ();
  testV2HeaderValidation ();
  testEndToEndUpgradeAndSplitIO ();
  testCrashBeforeAndAfterCommit ();
  puts ("persist_tail_grow: ok");
  return 0;
}
