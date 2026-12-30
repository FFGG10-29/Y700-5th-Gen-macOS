// SPDX-License-Identifier: BSD-2-Clause-Patent
// Persistent store C ABI, partition helpers, UNMAP, DME_GET, and diagnostics for NativeUfs.
#include "NativeUfsInternal.h"

namespace nativeufs_internal {

StoreGeometry gStoreGeometry;
bool gLayoutReady;
volatile int gRootOutcome = 0;

bool layoutReady ()
{
  return __atomic_load_n (&gLayoutReady, __ATOMIC_ACQUIRE);
}

unsigned storeMode ()
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t value = 0;
    if (!PE_parse_boot_argn ("data-persist", &value, sizeof (value)) || value > 2) value = 0;
#if !NATIVE_UFS_DATA_WRITES
    if (value == 2) value = 0;
#endif
    cached = static_cast<int> (value);
  }
  return static_cast<unsigned> (cached);
}

void storeAccount (volatile uint64_t *ops, volatile uint64_t *ticks, uint64_t t0)
{
  const uint64_t spent = mach_absolute_time () - t0;
  __atomic_fetch_add (ops, 1, __ATOMIC_RELAXED);
  __atomic_fetch_add (ticks, spent, __ATOMIC_RELAXED);
  uint64_t seen = native_ufs_store_max_ticks;
  while (spent > seen && !__atomic_compare_exchange_n (&native_ufs_store_max_ticks, &seen, spent, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
}

static char gRootDiagnosticText[2500];

void rootDiagnosticFailure (const char *reason)
{
  // Kept even when the panic diagnostic is off, so the boot page can say why nothing was published.
  native_ufs_root_failure = reason;
  IOLog ("NativeUfs: FAILED at %s: %s\n", gRootDiagnostic.stage ? gRootDiagnostic.stage : "?", reason ? reason : "?");
  if (!gRootDiagnosticEnabled) return;
  formatUfsRootDiagnostics (gRootDiagnosticText, sizeof (gRootDiagnosticText), gRootDiagnostic, reason);
  IOLog ("%s\n", gRootDiagnosticText);   // UniXNU-piano: the panic text does not reach the pstore mailbox yet
  IOSleep (200);
  panic ("%s", gRootDiagnosticText);
}

void perfLinkLine ()
{
  static const uint16_t kAttr[] = { 0x1568, 0x1560, 0x1561, 0x1583, 0x1580, 0x1581, 0x1571, 0x156a, 0x1569, 0x1584 };
  uint32_t v[sizeof (kAttr) / sizeof (kAttr[0])];
  for (unsigned i = 0; i < sizeof (kAttr) / sizeof (kAttr[0]); ++i)
    if (!native_ufs_dme_get (kAttr[i], 0, &v[i])) v[i] = 0xffffffffU;
  IOLog ("NativeUfs: perf link: tx gear %u lanes %u of %u, rx gear %u lanes %u of %u, pwrmode %02x (rx<<4|tx: 1 fast, 2 slow, 4 fastauto,"
         " 5 slowauto), hs series %u (1 A, 2 B), termination tx %u rx %u; ahit %08x; slots %u, list mode %u, zero copy %d, dma limit %llx\n",
         v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], hostReadHc32 (0x18), native_ufs_slots, native_ufs_list_mode,
         hostIsZeroCopy () ? 1 : 0, static_cast<unsigned long long> (hostDmaLimit ()));
}

}  // namespace nativeufs_internal

using namespace nativeufs_internal;

extern "C" volatile uint64_t native_ufs_store_rd_ops = 0, native_ufs_store_rd_ticks = 0, native_ufs_store_wr_ops = 0,
                             native_ufs_store_wr_ticks = 0, native_ufs_store_sync_ops = 0, native_ufs_store_sync_ticks = 0,
                             native_ufs_store_max_ticks = 0;

extern "C" unsigned native_ufs_store_mode (void) { return storeMode (); }

extern "C" int native_ufs_store_open (uint64_t blocks, uint64_t *firstLba, const char **why)
{
  const char *reason = "";
  int ok = 0;
  uint64_t allowedFirst = 0, allowedLast = 0;
  const bool hasAllowed = hostAllowedDataBounds (&allowedFirst, &allowedLast);
  if (!storeMode ()) reason = "off";
  else if (!layoutReady () || !hostIsReady () || !hasAllowed) reason = "no macos partition layout";
  else if (hostStoreRegionBlocks ()) reason = "already open";
  else if (!hostAllowedDataFits (blocks) || !bridgeRangeFitsRead10 (allowedFirst, blocks)) reason = "the macos partition is smaller than the store";
  else {
    hostSetStoreRegion (allowedFirst, blocks);
    if (firstLba) *firstLba = allowedFirst;
    ok = 1;
  }
  if (why) *why = reason;
  return ok;
}

extern "C" int native_ufs_store_result (const char **why)
{
  if (why) *why = native_ufs_root_failure;
  return __atomic_load_n (&gRootOutcome, __ATOMIC_ACQUIRE);
}

extern "C" int native_ufs_store_header (void *block, uint64_t *partitionBlocks)
{
  uint64_t first = 0, last = 0;
  if (!block || !partitionBlocks || !storeMode () || !layoutReady () || !hostIsReady () || !hostAllowedDataBounds (&first, &last)) return 0;
  *partitionBlocks = last - first + 1;
  return bridgeRead4k (0, first, 1, block) == kIOReturnSuccess;
}

extern "C" int native_ufs_store_read (uint64_t rel, uint32_t blocks, void *dst)
{
  const uint64_t regionBlocks = hostStoreRegionBlocks ();
  const uint64_t regionFirst = hostStoreRegionFirst ();
  if (!regionBlocks || !dst || !blocks || rel >= regionBlocks || blocks > regionBlocks - rel) return 0;
  const uint64_t t0 = mach_absolute_time ();
  const uint32_t maxBlocks = hostXferMaxBlocks ();
  int ok = 1;
  while (blocks) {
    uint32_t chunk = blocks > maxBlocks ? maxBlocks : blocks;
    if (bridgeRead4k (0, regionFirst + rel, chunk, dst) != kIOReturnSuccess) { ok = 0; break; }
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_rd_ops, &native_ufs_store_rd_ticks, t0);
  return ok;
}

static int storeWrite (uint64_t rel, uint32_t blocks, const void *src, bool fua)
{
  const uint64_t regionBlocks = hostStoreRegionBlocks ();
  const uint64_t regionFirst = hostStoreRegionFirst ();
  if (storeMode () != 2 || !regionBlocks || !src || !blocks || rel >= regionBlocks ||
      blocks > regionBlocks - rel) return 0;
  const uint64_t t0 = mach_absolute_time ();
  const uint32_t maxBlocks = hostXferMaxBlocks ();
  int ok = 1;
  while (blocks) {
    uint32_t chunk = blocks > maxBlocks ? maxBlocks : blocks;
    if (bridgeWrite4k (0, regionFirst + rel, chunk, src, fua) != kIOReturnSuccess) { ok = 0; break; }
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  storeAccount (&native_ufs_store_wr_ops, &native_ufs_store_wr_ticks, t0);
  return ok;
}

extern "C" int native_ufs_store_write (uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite (rel, blocks, src, true);
}

extern "C" int native_ufs_store_write_cached (uint64_t rel, uint32_t blocks, const void *src)
{
  return storeWrite (rel, blocks, src, false);
}

extern "C" int native_ufs_store_read_async (uint64_t rel, uint32_t blocks, void *dst,
                                            void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  const uint64_t regionBlocks = hostStoreRegionBlocks ();
  if (!cb || !regionBlocks || !dst || !blocks || rel >= regionBlocks || blocks > regionBlocks - rel ||
      hostIsTransportBlocked ()) return 0;
  if (blocks > hostXferMaxBlocks ()) return -1;
  const IOReturn r = bridgeStoreSubmitAsync (false, false, hostStoreRegionFirst () + rel, blocks, dst, cb, ctx);
  if (r != kIOReturnSuccess) return r == kIOReturnUnsupported ? -1 : 0;
  return 1;
}

extern "C" int native_ufs_store_write_async (uint64_t rel, uint32_t blocks, const void *src, int fua,
                                             void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  const uint64_t regionBlocks = hostStoreRegionBlocks ();
  if (!cb || storeMode () != 2 || !regionBlocks || !src || !blocks || rel >= regionBlocks ||
      blocks > regionBlocks - rel || hostIsTransportBlocked ()) return 0;
  if (blocks > hostXferMaxBlocks ()) return -1;
  const IOReturn r = bridgeStoreSubmitAsync (true, fua != 0, hostStoreRegionFirst () + rel, blocks, const_cast<void *> (src), cb, ctx);
  if (r != kIOReturnSuccess) return r == kIOReturnUnsupported ? -1 : 0;
  return 1;
}

extern "C" int native_ufs_store_submit_pages_batch_async (int write, int fua, uint64_t rel, uint32_t blocks,
                                                          void *mdPtr, uint64_t baseOffset,
                                                          void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  const uint64_t regionBlocks = hostStoreRegionBlocks ();
  if (!cb || !mdPtr || !regionBlocks || !blocks || rel >= regionBlocks ||
      blocks > regionBlocks - rel) return 0;
  if (write && storeMode () != 2) return 0;
  IOMemoryDescriptor *md = static_cast<IOMemoryDescriptor *> (mdPtr);
  return bridgeStoreSubmitPagesBatchAsync (write != 0, fua != 0, hostStoreRegionFirst () + rel, blocks,
                                           md, baseOffset, cb, ctx);
}

extern "C" void native_ufs_perf_snapshot (uint64_t out[6])
{
  bridgePerfSnapshot (out);
}

extern "C" int native_ufs_store_sync (void)
{
  if (storeMode () != 2 || !hostStoreRegionBlocks ()) return 0;
  const uint64_t t0 = mach_absolute_time ();
  const int ok = bridgeSyncCache () == kIOReturnSuccess ? 1 : 0;
  storeAccount (&native_ufs_store_sync_ops, &native_ufs_store_sync_ticks, t0);
  return ok;
}

static uint32_t gStoreUnmapMax;
static uint64_t gStoreUnmapFailures;   // the first four get a console line

extern "C" int native_ufs_store_unmap_open (uint64_t floor, uint32_t *maxBlocks, const char **why)
{
  const char *reason = "";
  *maxBlocks = 0;
#if !NATIVE_UFS_DATA_WRITES
  (void) floor;
  reason = "this NativeUfs writes nothing";
#else
  const uint64_t regionBlocks = hostStoreRegionBlocks ();
  if (storeMode () != 2) reason = "the store is not read-write";
  else if (!layoutReady () || !hostIsReady ()) reason = "no macos partition layout";
  else if (!regionBlocks) reason = "no store window";
  else if (hostStoreUnmapFloor ()) reason = "already open";
  else if (floor < 2 || floor >= regionBlocks) reason = "no page area in the window";
  else {
    uint8_t rc16[32] = {}, b0[64] = {}, b2[8] = {};
    uint32_t rc16Bytes = 0, b0Bytes = 0, b2Bytes = 0, rcScsi = 0, b0Scsi = 0, b2Scsi = 0;
    const uint8_t readCapacity[16] = { 0x9e, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, sizeof rc16, 0, 0 };
    const uint8_t blockLimits[6] = { 0x12, 1, 0xb0, 0, sizeof b0, 0 };
    const uint8_t provisioning[6] = { 0x12, 1, 0xb2, 0, sizeof b2, 0 };
    const IOReturn rc = bridgeScsiReadShort (0, readCapacity, sizeof readCapacity, sizeof rc16, rc16, &rc16Bytes, &rcScsi);
    if (rc == kIOReturnSuccess && bridgeScsiReadShort (0, blockLimits, sizeof blockLimits, sizeof b0, b0, &b0Bytes, &b0Scsi) != kIOReturnSuccess)
      b0Bytes = 0;
    if (rc == kIOReturnSuccess && bridgeScsiReadShort (0, provisioning, sizeof provisioning, sizeof b2, b2, &b2Bytes, &b2Scsi) != kIOReturnSuccess)
      b2Bytes = 0;
    UfsUnmapLimits limits;
    const uint32_t max = ufsUnmapSupport (rc16, rc16Bytes, b0, b0Bytes, b2, b2Bytes, &limits, &reason);
    IOLog ("NativeUfs: unmap probe: READ CAPACITY(16) %#x/%#x (%u bytes) LBPME %u LBPRZ %u; Block Limits VPD %#x (%u bytes): max %u "
           "blocks, %u descriptors, granularity %u, alignment %u; Provisioning VPD %#x (%u bytes) LBPU %u\n", rc, rcScsi, rc16Bytes,
           rc16[14] >> 7 & 1, rc16[14] >> 6 & 1, b0Scsi, b0Bytes, limits.deviceMaxBlocks, limits.maxDescriptors, limits.granularity,
           limits.alignment, b2Scsi, b2Bytes, b2Bytes >= 8 ? b2[5] >> 7 : 0);
    if (max) {
      gStoreUnmapMax = max;
      hostSetStoreUnmapFloor (floor);
      *maxBlocks = max;
    }
  }
#endif
  if (why) *why = reason;
  return *maxBlocks != 0;
}

extern "C" int native_ufs_store_unmap (uint64_t rel, uint64_t blocks)
{
  uint64_t lba = 0;
  const uint64_t floor = hostStoreUnmapFloor ();
  if (!floor || !ufsUnmapWindowRun (hostStoreRegionFirst (), hostStoreRegionBlocks (), floor, rel, blocks, &lba)) return 0;
  while (blocks) {
    const uint32_t chunk = blocks > gStoreUnmapMax ? gStoreUnmapMax : static_cast<uint32_t> (blocks);
    uint32_t scsi = 0;
    const IOReturn status = bridgeUnmap4k (lba, chunk, &scsi);
    if (status != kIOReturnSuccess) {
      const uint64_t failures = __atomic_add_fetch (&gStoreUnmapFailures, 1, __ATOMIC_RELAXED);
      if (failures <= 4)
        IOLog ("NativeUfs: UNMAP of %u blocks at LBA %llu failed: %#x, SCSI status %#x, sense %05x%s\n", chunk, lba, status, scsi,
               gRootDiagnostic.sense, failures == 4 ? " (later failures are only counted by NativeRamBlock)" : "");
      return 0;
    }
    lba += chunk;
    blocks -= chunk;
  }
  return 1;
}

extern "C" int native_ufs_log_open (uint64_t *, uint64_t *, const char **why)
{
  if (why) *why = "disabled";
  return 0;
}
extern "C" int native_ufs_log_write (uint64_t, uint32_t, const void *) { return 0; }
extern "C" uint64_t native_ufs_export_blocks (void) { return 0; }
extern "C" int native_ufs_export_write (uint64_t, uint32_t, const void *) { return 0; }

extern "C" int native_ufs_dme_get (uint32_t attribute, uint32_t selector, uint32_t *value)
{
  return bridgeDmeGet (attribute, selector, value);
}

extern "C" int native_ufs_part_find (const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
{
  if (!hostIsReady () || !name || !lun || !first || !blocks) return 0;
  uint8_t *buffer = static_cast<uint8_t *> (IOMalloc (4096));
  if (!buffer) return 0;
  int found = 0;
  const size_t length = strlen (name);
  for (uint32_t l = 0; l < 6 && !found; ++l) {
    if (bridgeRead4k (static_cast<uint8_t> (l), 1, 1, buffer) != kIOReturnSuccess || memcmp (buffer, "EFI PART", 8)) continue;
    uint64_t entriesLba;
    uint32_t count, size;
    memcpy (&entriesLba, buffer + 72, 8);
    memcpy (&count, buffer + 80, 4);
    memcpy (&size, buffer + 84, 4);
    if (size < 128 || size > 4096 || count > 512) continue;
    for (uint32_t i = 0; i < count && !found; ++i) {
      const uint64_t at = static_cast<uint64_t> (i) * size;
      if (i == 0 || at % 4096 < size) {
        if (bridgeRead4k (static_cast<uint8_t> (l), entriesLba + at / 4096, 1, buffer) != kIOReturnSuccess) break;
      }
      const uint8_t *entry = buffer + at % 4096;
      uint64_t firstLba, lastLba;
      memcpy (&firstLba, entry + 32, 8);
      memcpy (&lastLba, entry + 40, 8);
      if (!firstLba || lastLba < firstLba) continue;
      size_t n = 0;
      while (n < length && n < 36 && entry[56 + 2 * n] == static_cast<uint8_t> (name[n]) && entry[57 + 2 * n] == 0) ++n;
      if (n == length && (n == 36 || (entry[56 + 2 * n] == 0 && entry[57 + 2 * n] == 0))) {
        *lun = l;
        *first = firstLba;
        *blocks = lastLba - firstLba + 1;
        found = 1;
      }
    }
  }
  IOFree (buffer, 4096);
  return found;
}

extern "C" int native_ufs_part_read (uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
{
  if (!hostIsReady () || !dst || lun > 5 || !bridgeRangeFitsRead10 (lba, blocks)) return 0;
  const uint32_t maxBlocks = hostXferMaxBlocks ();
  while (blocks) {
    uint32_t chunk = blocks > maxBlocks ? maxBlocks : blocks;
    if (bridgeRead4k (static_cast<uint8_t> (lun), lba, chunk, dst) != kIOReturnSuccess) return 0;
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    lba += chunk;
    blocks -= chunk;
  }
  return 1;
}

extern "C" void native_ufs_slot_stats (uint32_t *slots, uint32_t *peak, uint64_t *waits)
{
  bridgeSlotStats (slots, peak, waits);
}

extern "C" int native_ufs_log_sync (void) { return 0; }

static inline uint32_t readLe32 (const uint8_t *p)
{
  return uint32_t (p[0]) | (uint32_t (p[1]) << 8) | (uint32_t (p[2]) << 16) | (uint32_t (p[3]) << 24);
}

extern "C" unsigned native_ufs_store_gpt_check (void)
{
  if (!layoutReady () || !hostIsReady ()) return 1;
  static uint8_t block[4096];
  if (bridgeRead4k (0, 1, 1, block) != kIOReturnSuccess) return 2;
  uint32_t headerBytes = readLe32 (block + 12);
  if (headerBytes < 92 || headerBytes > 4096 || bridgeCrc32 (block, headerBytes, true) != readLe32 (block + 16) ||
      readLe32 (block + 16) != gStoreGeometry.headerCrc) return 3;
  uint32_t blocks = (gStoreGeometry.entryCount * 128 + 4095) / 4096;
  static uint8_t entries[4096 * 4];
  if (blocks > 4 || bridgeRead4k (0, gStoreGeometry.entriesLba, blocks, entries) != kIOReturnSuccess) return 4;
  return bridgeCrc32 (entries, gStoreGeometry.entryCount * 128, false) == gStoreGeometry.entriesCrc ? 0 : 5;
}

extern "C" void native_ufs_progress_text (char *out, size_t size)
{
  UfsRootDiagnostics sample = gRootDiagnostic;
  formatUfsRootDiagnostics (out, size, sample, "cached values; not a new HW fault sample", "UFS CACHED SNAPSHOT");
}
