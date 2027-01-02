// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Zero-copy direct scan-out for SM8850 (baldur) external DisplayPort (baldur-dp-direct=1..2):
// page-table layout, 4x 64 MiB surface windows, fit rules, latch tracking, and platform contract.
//
// Why a stage-1 table: DPU 13.0 DMA address registers are 32-bit while macOS DRAM starts above
// 4 GiB (0x8c0000000+). Stream 0x800 in apps-smmu@15000000 gets a dedicated stage-1 context bank
// (BaldurDpSmmu.h) with this table:
//   - [0x00000000, 0x40000000): unmapped (faults, reported and terminated, never stalled)
//   - [0x40000000, 0x50000000): 4 x 64 MiB windows mapped at L3 (4 KiB pages) to WindowServer
//                               IOSurface physical pages; unused entries point at one black page
//   - [0x50000000, 0x80000000): unmapped (faults)
//   - [0x80000000, 0x100000000): two 1 GiB 1:1 identity blocks covering the built-in panel splash
//                                (0xfc800000..0xff300000) and external copy window (0xee000000)
//
// VMSAv8-64, 4 KiB granule, T0SZ=32 (32-bit input -> walk starts at level 1 with 4 entries).
// Contiguous allocation: 131 pages = L1 (1) + L2 (1) + 4*32 L3 (128) + black page (1).
#include <stdint.h>
#include <string.h>

namespace baldur_dp_direct {

constexpr unsigned kWindows = 4, kPage = 4096;
constexpr uint32_t kWindowBytes = 64u << 20, kWindowBase = 0x40000000u, kPagesPerWindow = kWindowBytes / kPage;
constexpr unsigned kTablesPerWindow = kWindowBytes >> 21, kTablePages = 2 + kWindows * kTablesPerWindow + 1;
constexpr uint64_t kIdentityBegin = 0x80000000ull, kIdentityEnd = 0x100000000ull;
constexpr uint32_t kMostStride = 0xffffu;  // DPU REC0 Y_STRIDE0 register width

// Arm ARM D5.3 stage-1 descriptor attributes:
//   nG (bit 11) | AF (bit 10) | SH=Inner (bits 9:8 = 3) | AP[1]=Unpriv RW (bit 6) | AttrIndx=0 (MAIR0 Normal NC).
// Every leaf MUST be non-global (nG) because SM8850 drops SCTLR.ASIDPNE (bit 12), so only the
// descriptor's nG bit ties our translations to our bank's ASID for TLBIASID invalidation.
constexpr uint64_t kBits = (1ull << 11) | (1ull << 10) | (3ull << 8) | (1ull << 6);
static_assert((kBits & (1ull << 11)) != 0, "stage-1 leaves must be non-global");
constexpr uint64_t kAddressBits = 0xfffffffff000ull;

enum DirectOutcome : uint8_t {
  kDirectShown = 0,
  kDirectNoWindow,
  kDirectNoPages,
  kDirectOff,
  kDirectGone,
  kDirectLate,
  kDirectOutcomes
};

// In-kernel callPlatformFunction ABI names for NativeGopDisplay <-> Sm8750Dp direct scan-out.
constexpr const char *kFnDirectShow = "BaldurDpDirectShow";
constexpr const char *kFnDirectLatched = "BaldurDpDirectLatched";
constexpr const char *kFnDirectRelease = "BaldurDpDirectRelease";
constexpr const char *kFnDirectStatus = "BaldurDpDirectStatus";

struct DirectShowRequest {
  void *memory = nullptr;   // IOMemoryDescriptor *
  uint64_t offset = 0;
  uint64_t stride = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint8_t cleanCache = 0;
  uint8_t reserved[3]{};
  int32_t outcome = kDirectOff;
};

struct DirectStatus {
  uint32_t level = 0;
  uint32_t active = 0;
  uint32_t bank = 0;
  uint32_t asid = 0;
  uint32_t mapped = 0;
  uint32_t faults = 0;
  uint32_t reprograms = 0;
  uint32_t reserved = 0;
  const char *why = nullptr;
};

struct Table {
  uint64_t *word = nullptr;  // kTablePages pages contiguous in VA
  uint64_t pa = 0;           // contiguous PA (< 40-bit) for TTBR0

  uint64_t *page(unsigned n) const { return word + uint64_t(n) * (kPage / 8); }
  uint64_t pageAt(unsigned n) const { return pa + uint64_t(n) * kPage; }
  uint64_t black() const { return pageAt(kTablePages - 1) | kBits | 3ull; }
  static constexpr unsigned level3(unsigned window, unsigned piece)
  {
    return 2u + window * kTablesPerWindow + piece;
  }

  void build()
  {
    memset(word, 0, uint64_t(kTablePages) * kPage);
    page(0)[1] = pageAt(1) | 3ull;
    page(0)[2] = kIdentityBegin | kBits | 1ull;
    page(0)[3] = (kIdentityBegin + (1ull << 30)) | kBits | 1ull;
    for (unsigned w = 0; w < kWindows; ++w) {
      for (unsigned p = 0; p < kTablesPerWindow; ++p)
        page(1)[w * kTablesPerWindow + p] = pageAt(level3(w, p)) | 3ull;
    }
    for (unsigned w = 0; w < kWindows; ++w) (void)fill(w, nullptr, 0);
  }

  // Map `count` 4 KiB pages into window `w` from its start; fill remaining entries with black page.
  bool fill(unsigned w, const uint64_t *pages, uint32_t count)
  {
    if (w >= kWindows || count > kPagesPerWindow || (count && !pages)) return false;
    uint64_t *l3 = page(level3(w, 0));
    const uint64_t blk = black();
    for (uint32_t i = 0; i < kPagesPerWindow; ++i)
      l3[i] = i < count ? ((pages[i] & kAddressBits) | kBits | 3ull) : blk;
    return true;
  }

  // Byte range within the table buffer touched by fill(w), for DC CVAC cache cleaning.
  static void filled(unsigned w, uint32_t *offset, uint32_t *bytes)
  {
    *offset = level3(w, 0) * kPage;
    *bytes = kTablesPerWindow * kPage;
  }

  // Software page-table walk matching SMMU VMSAv8-64 4 KiB T0SZ=32; returns 0 on fault.
  uint64_t walk(uint32_t iova, unsigned *level = nullptr) const
  {
    const uint64_t l1 = page(0)[iova >> 30];
    if (level) *level = 1;
    if (!(l1 & 1ull)) return 0;
    if ((l1 & 3ull) == 1ull) return (l1 & 0xffffc0000000ull) | (iova & 0x3fffffffu);
    const uint64_t *two = word + ((l1 & kAddressBits) - pa) / 8;
    const uint64_t l2 = two[(iova >> 21) & 511u];
    if (level) *level = 2;
    if (!(l2 & 1ull)) return 0;
    if ((l2 & 3ull) == 1ull) return (l2 & 0xffffffe00000ull) | (iova & 0x1fffffu);
    const uint64_t *three = word + ((l2 & kAddressBits) - pa) / 8;
    const uint64_t l3 = three[(iova >> 12) & 511u];
    if (level) *level = 3;
    return (l3 & 3ull) == 3ull ? ((l3 & kAddressBits) | (iova & 0xfffu)) : 0;
  }
};

// LRU tracker for the 4 surface windows. A busy window (on screen or pending latch) is never evicted.
struct Windows {
  struct Slot {
    const void *key = nullptr;
    uint64_t used = 0;
    uint32_t pages = 0;
  };
  Slot slot[kWindows]{};
  uint64_t clock = 0;
  uint32_t busy = 0;

  int find(const void *key) const
  {
    for (unsigned w = 0; key && w < kWindows; ++w)
      if (slot[w].key == key) return int(w);
    return -1;
  }

  int pick() const
  {
    int best = -1;
    for (unsigned w = 0; w < kWindows; ++w) {
      if ((busy >> w) & 1u) continue;
      if (!slot[w].key) return int(w);
      if (best < 0 || slot[w].used < slot[best].used) best = int(w);
    }
    return best;
  }

  void take(unsigned w, const void *key, uint32_t pages) { slot[w] = {key, ++clock, pages}; }
  void touch(unsigned w) { slot[w].used = ++clock; }
  static constexpr uint32_t iova(unsigned w, uint64_t offset)
  {
    return kWindowBase + w * kWindowBytes + uint32_t(offset);
  }
};

// Eligibility check for zero-copy direct scan-out of a WindowServer IOSurface.
enum Reason : uint8_t { kFits, kNotWhole, kHalf, kStride, kTooLarge, kReasons };

inline Reason fits(bool whole, bool half, uint64_t stride, uint32_t width, uint32_t height,
                   uint64_t offset, uint64_t length)
{
  if (half) return kHalf;
  if (!whole) return kNotWhole;
  if (!width || !height || stride > kMostStride || (stride & 63u) || stride < uint64_t(width) * 4u)
    return kStride;
  const uint64_t rows = stride * height;
  if (height && rows / height != stride) return kTooLarge;
  const uint64_t used = offset + rows;
  if (used < offset || used > length || used > kWindowBytes) return kTooLarge;
  return kFits;
}

inline uint32_t pagesFor(uint64_t offset, uint64_t stride, uint32_t height)
{
  return uint32_t((offset + stride * height + kPage - 1u) / kPage);
}

// Latch rule: the previous surface is only safe to release/reuse after the frame counter has
// advanced, CTL_FLUSH is clear, and DMA_REC0_CURRENT_SRC0_ADDR names the new IOVA. A pipe that
// has never reported an address is accepted after 2 frames unless it still reports `before`.
struct Latch {
  uint32_t frame = 0, want = 0, before = 0;
  bool named = false;

  void flushed(uint32_t frameNow, uint32_t address)
  {
    frame = frameNow;
    before = want;
    want = address;
  }

  bool done(uint32_t frameNow, bool flushClear, uint32_t reading)
  {
    if (frameNow == frame || !flushClear) return false;
    if (reading == want) return named = true;
    if (named || (before && reading == before)) return false;
    return uint32_t(frameNow - frame) >= 2u;
  }
};

}  // namespace baldur_dp_direct
