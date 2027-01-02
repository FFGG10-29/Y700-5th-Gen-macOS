// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Inner GPT tail relocation and crash-safe v1 -> v2 SHNGDATA tail expansion.
//
// Only the protective MBR sector count, the primary GPT's AlternateLBA / LastUsableLBA, and the backup GPT copy at the
// new disk tail are updated. Partition entries (iBootSystemContainer and the main APFS Container) are NEVER modified, so
// the APFS partition bounds stay identical to the APFS superblock until macOS runs `diskutil apfs resizeContainer`.
//
// All large buffers are caller-supplied (heap-allocated in XNU, where kernel stack is 16 KiB).
#include <stdint.h>
#include <string.h>
#include "PersistOverlay.h"

namespace persist {

struct InnerGptPlan {
  bool valid = false;
  uint64_t oldSectors = 0;
  uint64_t newSectors = 0;
  uint64_t oldBackupLba = 0;
  uint64_t oldLastUsable = 0;
  uint8_t page0[kBlock] = {};          // updated inner page 0 (PMBR + updated primary GPT header + first 6 entries)
  uint8_t tailPages[5 * kBlock] = {};  // inner pages [newPages-5 .. newPages-1]: backup entries + backup GPT header
};

inline bool prepareInnerGptTailRelocation (const uint8_t headPages[5 * kBlock], uint64_t oldPages, uint64_t newPages,
                                           InnerGptPlan *plan)
{
  if (!plan || !oldPages || newPages <= oldPages || newPages < 16) return false;
  plan->valid = false;
  plan->oldSectors = plan->newSectors = plan->oldBackupLba = plan->oldLastUsable = 0;
  memset (plan->page0, 0, sizeof plan->page0);
  memset (plan->tailPages, 0, sizeof plan->tailPages);
  const uint64_t oldSectors = oldPages * 8ULL;
  const uint64_t newSectors = newPages * 8ULL;

  // Validate protective MBR in sector 0 (bytes 0..511).
  if (headPages[510] != 0x55 || headPages[511] != 0xAA) return false;
  if (headPages[446 + 4] != 0xEE) return false;

  // Validate primary GPT header in sector 1 (bytes 512..1023).
  const uint8_t *hdr = headPages + 512;
  if (memcmp (hdr, "EFI PART", 8) != 0) return false;
  const uint32_t rev = get32 (hdr + 8);
  const uint32_t hdrSize = get32 (hdr + 12);
  const uint32_t hdrCrc = get32 (hdr + 16);
  if (rev != 0x00010000U || hdrSize != 92U) return false;

  uint8_t hdrCopy[92];
  memcpy (hdrCopy, hdr, 92);
  put32 (hdrCopy + 16, 0);
  if (crc32 (hdrCopy, 92) != hdrCrc) return false;

  const uint64_t myLba = get64 (hdr + 24);
  const uint64_t backupLba = get64 (hdr + 32);
  const uint64_t firstUsable = get64 (hdr + 40);
  const uint64_t lastUsable = get64 (hdr + 48);
  const uint64_t entryLba = get64 (hdr + 72);
  const uint32_t numEntries = get32 (hdr + 80);
  const uint32_t entrySize = get32 (hdr + 84);
  const uint32_t entriesCrc = get32 (hdr + 88);

  if (myLba != 1 || firstUsable != 34 || entryLba != 2 || numEntries != 128 || entrySize != 128) return false;
  // Already relocated to new tail (nothing to do).
  if (backupLba == newSectors - 1 && lastUsable == newSectors - 34) return false;
  // Must match the old disk end.
  if (backupLba != oldSectors - 1 || lastUsable != oldSectors - 34) return false;

  // Partition entries live in sectors 2..33 = bytes 1024 .. 17407 (inside headPages[0 .. 5*4096-1]).
  const uint8_t *entries = headPages + 1024;
  constexpr size_t kEntriesBytes = 128U * 128U;  // 16384 bytes = 32 sectors
  if (crc32 (entries, kEntriesBytes) != entriesCrc) return false;

  // Sanity-check that no existing partition entry extends past oldLastUsable.
  for (uint32_t i = 0; i < numEntries; ++i) {
    const uint8_t *e = entries + i * entrySize;
    bool empty = true;
    for (unsigned k = 0; k < 16; ++k) if (e[k] != 0) { empty = false; break; }
    if (empty) continue;
    const uint64_t pFirst = get64 (e + 32);
    const uint64_t pLast = get64 (e + 40);
    if (pFirst < firstUsable || pLast < pFirst || pLast > lastUsable) return false;
  }

  // Build updated page 0 (PMBR + updated primary GPT header; partition entries bytes 1024..4095 untouched).
  memcpy (plan->page0, headPages, kBlock);
  const uint64_t mbrSectors64 = newSectors - 1;
  const uint32_t mbrSectors = mbrSectors64 > 0xFFFFFFFFULL ? 0xFFFFFFFFU : static_cast<uint32_t> (mbrSectors64);
  put32 (plan->page0 + 446 + 12, mbrSectors);

  uint8_t *newPrim = plan->page0 + 512;
  put64 (newPrim + 32, newSectors - 1);    // AlternateLBA
  put64 (newPrim + 48, newSectors - 34);   // LastUsableLBA
  put32 (newPrim + 16, 0);
  put32 (newPrim + 16, crc32 (newPrim, 92));

  // Build the 5 tail pages covering sectors [newSectors - 40 .. newSectors - 1]:
  //   bytes 0..3583       : zeros (sectors newSectors-40 .. newSectors-34)
  //   bytes 3584..19967   : 128 partition entries (sectors newSectors-33 .. newSectors-2)
  //   bytes 19968..20479  : backup GPT header (sector newSectors-1)
  memset (plan->tailPages, 0, sizeof plan->tailPages);
  memcpy (plan->tailPages + 7 * 512, entries, kEntriesBytes);

  uint8_t *newBack = plan->tailPages + (5 * kBlock - 512);
  memcpy (newBack, newPrim, 512);
  put64 (newBack + 24, newSectors - 1);    // MyLBA
  put64 (newBack + 32, 1);                 // AlternateLBA
  put64 (newBack + 72, newSectors - 33);   // PartitionEntryLBA
  put32 (newBack + 16, 0);
  put32 (newBack + 16, crc32 (newBack, 92));

  plan->valid = true;
  plan->oldSectors = oldSectors;
  plan->newSectors = newSectors;
  plan->oldBackupLba = backupLba;
  plan->oldLastUsable = lastUsable;
  return true;
}

enum class GrowResult {
  GrewWithGpt,
  GrewWithoutGpt,
  FailedBeforeCommit,   // block 0 is still original v1; caller may fall back cleanly
  FailedAfterCommit,    // block 0 is now v2; page 0 GPT update failed (recoverable next boot)
};

// Scratch workspace (heap-allocated by caller, ~48 KiB) for upgradeV1ToV2 / finishInnerGptRelocation.
struct GrowScratch {
  uint8_t headPages[5 * kBlock];
  uint8_t blockBuf[kBlock];
  InnerGptPlan gptPlan;
};

// Crash-safe zero-copy v1 -> v2 tail expansion:
//   1. Read inner logical pages 0..4 (honoring base bitmap block 0) and build InnerGptPlan.
//   2. Zero tail bitmap blocks [tailBase .. tailBase + tailBB) in stagePages chunks.
//   3. If InnerGptPlan is valid, write the 5 backup GPT pages at the new disk tail and mark their 5 tail bitmap bits.
//   4. sync()  (original v1 store at 0..tailBase-1 is still 100% untouched up to this point!).
//   5. Atomically write block 0 with the SHNGDATA v2 header + sync().
//   6. If InnerGptPlan is valid, write updated inner page 0 (PMBR + primary GPT AlternateLBA/LastUsableLBA) + sync().
template <class Ops>
inline GrowResult upgradeV1ToV2 (Ops &ops, uint64_t oldPages, uint64_t targetPages, const uint8_t targetSeed[32],
                                 uint32_t flags, uint64_t generation, uint64_t flattened, uint8_t *stage,
                                 uint32_t stagePages, GrowScratch *scratch)
{
  if (!stage || !stagePages || !scratch || !oldPages || targetPages <= oldPages ||
      (oldPages % kPagesPerBitmapBlock) != 0 || targetPages < 16) {
    return GrowResult::FailedBeforeCommit;
  }

  const uint64_t baseBB = oldPages / kPagesPerBitmapBlock;
  const uint64_t totalBB = bitmapBlocks (targetPages);
  if (totalBB <= baseBB) return GrowResult::FailedBeforeCommit;
  const uint64_t tailBB = totalBB - baseBB;
  const uint64_t basePage0Blk = 1 + baseBB;
  const uint64_t tailBase = basePage0Blk + oldPages;
  const uint64_t tailDataBase = tailBase + tailBB;

  // Step 1: Read logical pages 0..4 honoring base bitmap block 0 (clear bits are zero pages).
  if (!ops.read (1, 1, scratch->blockBuf)) return GrowResult::FailedBeforeCommit;
  for (uint64_t p = 0; p < 5; ++p) {
    uint8_t *dst = scratch->headPages + p * kBlock;
    if ((scratch->blockBuf[p >> 3] >> (p & 7)) & 1U) {
      if (!ops.read (basePage0Blk + p, 1, dst)) return GrowResult::FailedBeforeCommit;
    } else {
      memset (dst, 0, kBlock);
    }
  }
  const bool haveGpt = prepareInnerGptTailRelocation (scratch->headPages, oldPages, targetPages, &scratch->gptPlan);

  // Step 2: Zero all tail bitmap blocks (leaving original v1 area completely untouched).
  memset (stage, 0, static_cast<size_t> (stagePages) * kBlock);
  for (uint64_t done = 0; done < tailBB;) {
    const uint32_t run = static_cast<uint32_t> ((tailBB - done) < stagePages ? (tailBB - done) : stagePages);
    if (!ops.write (tailBase + done, run, stage)) return GrowResult::FailedBeforeCommit;
    done += run;
  }

  // Step 3: Stage backup GPT pages at the tail of the new disk and set their bits in the tail bitmap.
  if (haveGpt) {
    const uint64_t firstTailPage = targetPages - 5;
    if (firstTailPage < oldPages) return GrowResult::FailedBeforeCommit;
    const uint64_t firstTailBlk = tailDataBase + (firstTailPage - oldPages);
    if (!ops.write (firstTailBlk, 5, scratch->gptPlan.tailPages)) return GrowResult::FailedBeforeCommit;

    // Mark the 5 bits in the affected tail bitmap block(s) (normally just the single last block totalBB - 1).
    uint64_t curBlock = ~0ULL;
    for (uint64_t p = firstTailPage; p < targetPages; ++p) {
      const uint64_t b = p / kPagesPerBitmapBlock;
      if (b < baseBB || b >= totalBB) return GrowResult::FailedBeforeCommit;
      if (b != curBlock) {
        if (curBlock != ~0ULL && !ops.write (tailBase + (curBlock - baseBB), 1, scratch->blockBuf)) {
          return GrowResult::FailedBeforeCommit;
        }
        memset (scratch->blockBuf, 0, kBlock);
        curBlock = b;
      }
      const uint64_t bitInBlk = p % kPagesPerBitmapBlock;
      scratch->blockBuf[bitInBlk >> 3] |= static_cast<uint8_t> (1U << (bitInBlk & 7));
    }
    if (curBlock != ~0ULL && !ops.write (tailBase + (curBlock - baseBB), 1, scratch->blockBuf)) {
      return GrowResult::FailedBeforeCommit;
    }
  }

  // Step 4: Flush tail bitmap and tail backup GPT before touching block 0.
  if (!ops.sync ()) return GrowResult::FailedBeforeCommit;

  // Step 5: Atomically commit SHNGDATA v2 header at block 0.
  encodeHeaderV2 (scratch->blockBuf, targetPages, oldPages, targetSeed, generation, flags, flattened);
  if (!ops.write (0, 1, scratch->blockBuf) || !ops.sync ()) return GrowResult::FailedBeforeCommit;

  if (!haveGpt) return GrowResult::GrewWithoutGpt;

  // Step 6: Update inner page 0 so macOS sees a clean GPT spanning targetPages with untouched APFS partition bounds.
  if (!ops.write (basePage0Blk, 1, scratch->gptPlan.page0) || !ops.sync ()) return GrowResult::FailedAfterCommit;
  return GrowResult::GrewWithGpt;
}

// Idempotent recovery for a v2 store whose previous boot crashed between Step 5 and Step 6.
// Returns 0 if nothing needed, 1 if relocated now, -1 on I/O error.
template <class Ops>
inline int finishInnerGptRelocation (Ops &ops, Overlay &ov, GrowScratch *scratch)
{
  if (!scratch || !ov.isSplit () || !ov.active || ov.readOnly || !ov.system || !ov.selfContained) return 0;
  for (uint64_t p = 0; p < 5; ++p) {
    uint8_t *dst = scratch->headPages + p * kBlock;
    if (ov.has (p)) {
      if (!ops.read (ov.pageBlock (p), 1, dst)) return -1;
    } else {
      memset (dst, 0, kBlock);
    }
  }
  if (!prepareInnerGptTailRelocation (scratch->headPages, ov.basePages, ov.pages, &scratch->gptPlan)) return 0;
  if (!ov.writeRun (ops, ov.pages - 5, 5, scratch->gptPlan.tailPages) || !ops.sync ()) return -1;
  if (!ov.writeRun (ops, 0, 1, scratch->gptPlan.page0) || !ops.sync ()) return -1;
  return 1;
}

}  // namespace persist
