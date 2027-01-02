// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Unmap (TRIM) of the direct Data disk (DirectDisk.h): the store-window blocks an extent APFS freed lets go of.
// Page i of the disk (4096 bytes, eight of its 512-byte sectors) is the window's block persist::pageBlock(pages, i) (PersistOverlay.h),
// so an extent maps to one run of page-area blocks: the pages wholly inside it. A page only partly inside keeps its block (the rest
// of the page may be live data), and no extent maps to the header or the bitmap (window blocks 0 .. bitmapBlocks).
// The bits stay as they are, so unmap writes neither the header nor the bitmap: a page whose bit is set reads from its unmapped block
// (zeros, or what the device returns for an unmapped block) and APFS never reads a block it freed. Its next write rewrites the whole
// page, or merges a partial write into what the block now reads, whose other sectors were freed with it.
#include <stdint.h>
#include "PersistOverlay.h"

struct DirectRun {
  uint64_t block;   // the first window block (page area)
  uint64_t count;   // whole pages
};

// sectors: the disk's size in 512-byte sectors; pages: the store's page count. Returns true with the run when the extent
// [first, first + count) is inside the disk and holds at least one whole page; false when it holds none or leaves the disk.
inline bool directUnmapRun (uint64_t sectors, uint64_t pages, uint64_t first, uint64_t count, DirectRun *run)
{
  if (!count || first >= sectors || count > sectors - first) return false;
  const uint64_t begin = (first + 7) / 8;
  uint64_t end = (first + count) / 8;
  if (end > pages) end = pages;
  if (begin >= end) return false;
  run->block = persist::pageBlock (pages, begin);
  run->count = end - begin;
  return true;
}

// Overlay-aware variant supporting both v1 contiguous and v2 split (tail-extended) layouts.
// Returns 0, 1, or 2 window-block runs; never overlaps the header, base bitmap, or v2 tail bitmap.
inline unsigned directUnmapRuns (const persist::Overlay &ov, uint64_t sectors, uint64_t first, uint64_t count, DirectRun runs[2])
{
  if (!count || first >= sectors || count > sectors - first) return 0;
  const uint64_t begin = (first + 7) / 8;
  uint64_t end = (first + count) / 8;
  if (end > ov.pages) end = ov.pages;
  if (begin >= end) return 0;
  if (!ov.isSplit () || end <= ov.basePages || begin >= ov.basePages) {
    runs[0].block = ov.pageBlock (begin);
    runs[0].count = end - begin;
    return 1;
  }
  runs[0].block = ov.pageBlock (begin);
  runs[0].count = ov.basePages - begin;
  runs[1].block = ov.pageBlock (ov.basePages);
  runs[1].count = end - ov.basePages;
  return 2;
}
