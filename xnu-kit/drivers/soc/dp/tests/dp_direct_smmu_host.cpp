// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for DP Zero-Copy Direct Scan-out:
//   - BaldurDpDirect.h (page table walk, 4x64MiB windows, LRU, fits, latch)
//   - BaldurDpSmmu.h (SM8850 quirks: ASIDPNE dropped, FSR.FORMAT 0x400, ~0u non-WZR TLB sync;
//     shared bank 2 untouched; idle bank allocation; S2idle reset re-program; fault fallback)
//   - BaldurDpMapping.h compatibility (proveDpMapping passes on our CB + BaldurDpDirect table)
//   - BaldurDpEngine.h end-to-end integration (direct enabled vs baldur-dp-direct=0 + S2idle)
#include "BaldurDpDirect.h"
#include "BaldurDpSmmu.h"
#include "BaldurDpEngine.h"
#include "DpHandoffModel.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

using namespace baldur_dp_direct;
using namespace sm8750dp::baldur;

// Realistic SM8850 apps-smmu@15000000 register model:
//   - 128 stream match groups, 80 context banks (0..79), 128 global pages (4 KiB each)
//   - Drops SCTLR.ASIDPNE (bit 12) on write (reads 0x127 for 0x1127, matching TB-323FU log 166)
//   - Keeps read-only FSR.FORMAT (0x400) set on context banks
//   - Enforces non-zero (~0u) stores to TLBIALLNSNH, TLBGSYNC, TLBSYNC (Gunyah EL2 quirk)
struct MockSm8850SmmuHal {
  static constexpr uint32_t kMatches = 128u;
  static constexpr uint32_t kBanks = 80u;
  static constexpr uint32_t kPage = 4096u;
  static constexpr uint32_t kFirstBank = 128u;

  std::unordered_map<uint32_t, uint32_t> regs;
  const uint64_t *tableWords = nullptr;
  uint64_t tablePa = 0;
  uint32_t tableBytes = 0;

  bool mapped = true;
  bool lockAvailable = true;
  bool dropAsidpne = true;
  bool keepFormatBit = true;
  bool stuckStallBit = false;
  bool failTlbSync = false;
  bool failGlobalSync = false;
  bool ignoreS2crWrite = false;
  bool corruptS2crWrite = false;
  bool raceMutateSmrBeforeRoute = false;

  unsigned lockCount = 0;
  unsigned unlockCount = 0;
  unsigned writes = 0;
  unsigned bank2Writes = 0;
  unsigned tlbiAsidCount = 0;
  unsigned tlbiAllCount = 0;

  MockSm8850SmmuHal() { resetToBootDefaults(); }

  static uint32_t cb(uint32_t bank, uint32_t reg) { return (kFirstBank + bank) * kPage + reg; }

  void resetToBootDefaults()
  {
    regs.clear();
    // IDR0: SMS(bit 27) | S1TS(bit 30) | S2TS(bit 29) | 128 SMRs
    regs[BaldurDpSmmu::Idr0] = (1u << 30) | (1u << 29) | (1u << 27) | kMatches;
    // IDR1: NUMPAGENDXB=6 (128 global pages) | 4K pages (bit 31=0) | NUMS2CB=0 | 80 CBs
    regs[BaldurDpSmmu::Idr1] = (6u << 28) | kBanks;
    // IDR2: real SM8850 apps-smmu@0x15000000 (0x5211): 4K granule (bit 12) | 36-bit OAS (1 << 4) | 36-bit IAS (1)
    regs[BaldurDpSmmu::Idr2] = 0x5211u;

    // Touch streams 0x536 & 0x523 share bank 2 (pass-through, SCTLR=0xe0)
    regs[BaldurDpSmmu::Smr + 0u * 4u] = BaldurDpSmmu::kValid | 0x536u;
    regs[BaldurDpSmmu::S2cr + 0u * 4u] = 2u;
    regs[BaldurDpSmmu::Smr + 1u * 4u] = BaldurDpSmmu::kValid | 0x523u;
    regs[BaldurDpSmmu::S2cr + 1u * 4u] = 2u;

    // Display stream 0x800 (mask 0x2 -> covers 0x800 & 0x802) also on shared bank 2
    regs[BaldurDpSmmu::Smr + 2u * 4u] = BaldurDpSmmu::kValid | (2u << 16) | 0x800u;
    regs[BaldurDpSmmu::S2cr + 2u * 4u] = 2u;

    // Shared bank 2: stage-1 with translation off, FSR.FORMAT (0x400) set
    regs[kPage + 2u * 4u] = 0x0001f000u;
    regs[kPage + BaldurDpSmmu::Cba2r + 2u * 4u] = 1u;
    regs[cb(2u, BaldurDpSmmu::Sctlr)] = 0x000000e0u;
    regs[cb(2u, BaldurDpSmmu::Fsr)] = keepFormatBit ? 0x400u : 0u;

    // Bank 78: occupied by USB host translating with ASID 79 (so DP must pick bank 77!)
    regs[BaldurDpSmmu::Smr + 10u * 4u] = BaldurDpSmmu::kValid | 0x700u;
    regs[BaldurDpSmmu::S2cr + 10u * 4u] = 78u;
    regs[kPage + 78u * 4u] = 0x00010000u;
    regs[cb(78u, BaldurDpSmmu::Sctlr)] = 0x27u;
    regs[cb(78u, BaldurDpSmmu::Ttbr0High)] = (79u << 16);

    // Every idle bank also carries read-only FSR.FORMAT = 0x400 on SM8850
    if (keepFormatBit) {
      for (uint32_t b = 1; b < kBanks; ++b) {
        if (b != 2u) regs[cb(b, BaldurDpSmmu::Fsr)] = 0x400u;
      }
    }
  }

  bool hasSmmu() const { return mapped; }
  bool smmuLock()
  {
    if (!lockAvailable) return false;
    ++lockCount;
    return true;
  }
  void smmuUnlock() { ++unlockCount; }
  void delayUs(unsigned) {}

  bool readSmmu(uint32_t off, uint32_t &word)
  {
    if (!mapped || off + 4u > BaldurDpSmmu::kSmmuBytes) return false;
    auto it = regs.find(off);
    word = it == regs.end() ? 0u : it->second;
    if (raceMutateSmrBeforeRoute && off == BaldurDpSmmu::Smr + 2u * 4u && writes > 8u) {
      // Simulate another agent changing SMR[2] right before our S2CR write
      word ^= 1u;
    }
    return true;
  }

  void wrSmmu(uint32_t off, uint32_t v)
  {
    CHECK(mapped && off + 4u <= BaldurDpSmmu::kSmmuBytes);
    ++writes;

    // Detect any illegal write to shared bank 2 or touch entries 0/1!
    if (off == kPage + 2u * 4u || off == kPage + BaldurDpSmmu::Cba2r + 2u * 4u ||
        (off >= cb(2u, 0) && off < cb(3u, 0))) {
      ++bank2Writes;
    }

    if (off == BaldurDpSmmu::TlbiAllNsnh) {
      CHECK(v == BaldurDpSmmu::kDummy);  // Non-WZR Gunyah requirement
      ++tlbiAllCount;
      return;
    }
    if (off == BaldurDpSmmu::TlbGSync) {
      CHECK(v == BaldurDpSmmu::kDummy);  // Non-WZR Gunyah requirement
      regs[BaldurDpSmmu::TlbGStatus] = failGlobalSync ? 1u : 0u;
      return;
    }
    if (off == BaldurDpSmmu::S2cr + 2u * 4u) {
      if (ignoreS2crWrite) return;
      if (corruptS2crWrite) {
        regs[off] = v ^ 0x10u;
        return;
      }
      regs[off] = v;
      return;
    }

    if (off >= kFirstBank * kPage) {
      const uint32_t bankIdx = (off - kFirstBank * kPage) / kPage;
      const uint32_t reg = (off - kFirstBank * kPage) % kPage;
      if (reg == BaldurDpSmmu::TlbiAsid) {
        ++tlbiAsidCount;
        return;
      }
      if (reg == BaldurDpSmmu::TlbSync) {
        CHECK(v == BaldurDpSmmu::kDummy);  // Non-WZR Gunyah requirement
        regs[cb(bankIdx, BaldurDpSmmu::TlbStatus)] = failTlbSync ? 1u : 0u;
        return;
      }
      if (reg == BaldurDpSmmu::Fsr) {
        const uint32_t ro = keepFormatBit ? 0x400u : 0u;
        regs[off] = (regs[off] & ~(v & BaldurDpSmmu::kFaults)) | ro;
        return;
      }
      if (reg == BaldurDpSmmu::Sctlr) {
        if (dropAsidpne) v &= ~(1u << 12);  // SM8850 drops ASIDPNE -> reads 0x127
        if (stuckStallBit) v |= BaldurDpSmmu::kStall;
        regs[off] = v;
        return;
      }
    }
    regs[off] = v;
  }

  bool readSmmuPte(uint64_t phys, uint64_t &desc) const
  {
    if (!tableWords || phys < tablePa || phys + 8u > tablePa + tableBytes || (phys & 7u)) return false;
    desc = tableWords[(phys - tablePa) / 8u];
    return true;
  }
};

void testDirectTableWindowsFitsLatch()
{
  std::vector<uint64_t> mem(kTablePages * kPage / 8u + kPage / 8u);
  uint64_t *aligned = reinterpret_cast<uint64_t *>(
      (reinterpret_cast<uintptr_t>(mem.data()) + kPage - 1u) & ~uintptr_t(kPage - 1u));
  Table t{aligned, 0x8c4000000ull};
  t.build();

  CHECK(kTablePages == 131u && kPagesPerWindow == 16384u && kTablesPerWindow == 32u);
  CHECK(kWindowBase + kWindows * kWindowBytes <= kIdentityBegin);

  unsigned level = 0;
  for (uint64_t a : {0x80000000ull, 0xba000000ull, 0xbe000000ull, 0xc0000000ull,
                     0xee000000ull, 0xfc800000ull + 0x3b8u, 0xffffffffull}) {
    CHECK(t.walk(uint32_t(a), &level) == a && level == 1u);
  }
  for (uint32_t a : {0u, 0x1000u, 0x3fffffffu}) CHECK(t.walk(a, &level) == 0u && level == 1u);
  for (uint32_t a : {0x50000000u, 0x7fffffffu}) CHECK(t.walk(a, &level) == 0u && level == 2u);

  const uint64_t black = t.pageAt(kTablePages - 1u);
  for (uint32_t a : {kWindowBase, kWindowBase + 0x123456u, kWindowBase + kWindows * kWindowBytes - 1u}) {
    CHECK(t.walk(a, &level) == black + (a & 0xfffu) && level == 3u);
  }

  // Every leaf has nG (bit 11) set.
  CHECK((t.page(0)[2] & 0xfffu) == (kBits | 1u));
  CHECK((t.page(0)[3] & 0xfffu) == (kBits | 1u));

  // Scattered high-PA (>4 GiB) 16 KiB IOSurface pages in window 2.
  std::vector<uint64_t> pages;
  for (uint32_t i = 0; i < 8100u; ++i)
    pages.push_back(0x8c0000000ull + uint64_t(i / 4u) * 0x50000ull + (i % 4u) * 0x1000ull);
  CHECK(t.fill(2u, pages.data(), uint32_t(pages.size())));
  for (uint32_t i = 0; i < pages.size(); i += 97u)
    CHECK(t.walk(Windows::iova(2u, uint64_t(i) * kPage + 0x234u), &level) == pages[i] + 0x234u && level == 3u);
  CHECK(t.walk(Windows::iova(2u, pages.size() * kPage)) == black);
  CHECK(t.walk(Windows::iova(1u, 0u)) == black && t.walk(0xee000000u) == 0xee000000u);
  CHECK(!t.fill(4u, pages.data(), 1u) && !t.fill(0u, pages.data(), kPagesPerWindow + 1u));
  CHECK(!t.fill(0u, nullptr, 1u) && t.fill(2u, nullptr, 0u) && t.walk(Windows::iova(2u, 0x234u)) == black + 0x234u);

  uint32_t off = 0, bytes = 0;
  Table::filled(2u, &off, &bytes);
  CHECK(off == Table::level3(2u, 0u) * kPage && bytes == kTablesPerWindow * kPage);
  CHECK(pagesFor(0x4000u, 15360u, 2160u) == (0x4000u + 15360u * 2160u + kPage - 1u) / kPage);

  // Windows LRU & busy protection.
  Windows w{};
  const void *keys[] = {&w, &t, &mem, &pages};
  CHECK(w.pick() == 0 && w.find(nullptr) < 0 && w.find(keys[0]) < 0);
  w.take(0u, keys[0], 10u);
  w.take(1u, keys[1], 10u);
  w.take(2u, keys[2], 10u);
  w.take(3u, keys[3], 10u);
  CHECK(w.pick() == 0);
  w.touch(0u);
  CHECK(w.pick() == 1);
  w.busy = (1u << 1) | (1u << 2);
  CHECK(w.pick() == 3);
  w.busy = 0xfu;
  CHECK(w.pick() < 0);

  // Fit rules.
  CHECK(fits(true, false, 15360u, 3840u, 2160u, 0u, 15360ull * 2160u) == kFits);
  CHECK(fits(true, false, 15424u, 3840u, 2160u, 0x4000u, 15424ull * 2160u + 0x4000u) == kFits);
  CHECK(fits(false, false, 15360u, 3840u, 2160u, 0u, 15360ull * 2160u) == kNotWhole);
  CHECK(fits(true, true, 30720u, 3840u, 2160u, 0u, 30720ull * 2160u) == kHalf);
  CHECK(fits(true, false, 15361u, 3840u, 2160u, 0u, 15361ull * 2160u) == kStride);
  CHECK(fits(true, false, 65536u, 3840u, 2160u, 0u, 65536ull * 2160u) == kStride);
  CHECK(fits(true, false, 15360u, 3840u, 2160u, 0x1000u, 15360ull * 2160u) == kTooLarge);

  // Latch tracking.
  Latch l{};
  l.flushed(100u, 0x44000000u);
  CHECK(!l.done(100u, true, 0x44000000u));
  CHECK(!l.done(101u, false, 0x44000000u));
  CHECK(!l.done(101u, true, 0xee000000u));
  CHECK(l.done(102u, true, 0xee000000u) && !l.named);
  l.flushed(200u, 0x48000000u);
  CHECK(l.done(201u, true, 0x48000000u) && l.named);
  l.flushed(300u, 0x4c000000u);
  CHECK(!l.done(302u, true, 0x48000000u) && l.done(303u, true, 0x4c000000u));
  l.flushed(0xffffffffu, 0x44000000u);
  CHECK(l.done(0u, true, 0x44000000u));
}

void testSmmuAllocationQuirksAndS2idle()
{
  std::vector<uint64_t> mem(kTablePages * kPage / 8u + kPage / 8u);
  uint64_t *aligned = reinterpret_cast<uint64_t *>(
      (reinterpret_cast<uintptr_t>(mem.data()) + kPage - 1u) & ~uintptr_t(kPage - 1u));
  const uint64_t pa = 0x8ea0cb000ull;
  Table tbl{aligned, pa};
  tbl.build();

  // 1. Happy path on SM8850: shared bank 2 untouched, idle bank 77 chosen, ASIDPNE dropped (0x127), FSR.FORMAT (0x400) tolerated.
  {
    MockSm8850SmmuHal hal;
    hal.tableWords = aligned;
    hal.tablePa = pa;
    hal.tableBytes = kTablePages * kPage;

    BaldurDpSmmu smmu{};
    CHECK(smmu.enable(hal, pa));
    CHECK(smmu.active() && !smmu.doubt);
    CHECK(smmu.entry == 2u && smmu.home == 2u && smmu.sharer == 0u);
    CHECK(smmu.bank == 77u);           // 79 & 78 skipped (top 2 firmware-reserved; 78 also USB)
    CHECK(smmu.asid == 78u);           // bank 77 + 1 = 78 (79 is taken by bank 78)
    CHECK(smmu.paSize == 1u && smmu.paBits == 36u && smmu.programmedTcr2 == 0x38001u);  // matches IDR2.OAS=1 (36-bit)
    CHECK(smmu.programmedSctlr == 0x127u);  // ASIDPNE bit 12 dropped by SM8850
    CHECK(hal.bank2Writes == 0u);      // Shared bank 2 NEVER written!
    CHECK(hal.regs[BaldurDpSmmu::S2cr + 0u * 4u] == 2u);  // Touch entry 0 stays on bank 2
    CHECK(hal.regs[BaldurDpSmmu::S2cr + 1u * 4u] == 2u);  // Touch entry 1 stays on bank 2
    CHECK(hal.regs[BaldurDpSmmu::S2cr + 2u * 4u] == 77u); // Display entry 2 moved to bank 77
    CHECK(hal.tlbiAsidCount == 1u && hal.tlbiAllCount == 1u);
    CHECK(hal.lockCount == 1u && hal.unlockCount == 1u);

    // BaldurDpMapping::proveDpMapping() MUST prove [0x80000000, 0x100000000) through CB 77!
    baldur_display_smmu::Permit permit;
    CHECK(baldur_display_smmu::acquireRead(permit));
    DpMappingProof proof{};
    const char *why = nullptr;
    CHECK(proveDpMapping(hal, permit, 0xee000000ull, 0xf0000000ull, proof, &why));
    CHECK(proof.valid && proof.routes.exclusiveDisplayBank(77u));
    CHECK(proveDpMapping(hal, permit, 0xfc800000ull, 0xff300000ull, proof, &why));
    // Regression test for Issue #80: unreadable PTE in DRAM must fail cleanly with "smmu-pte-walk".
    const uint64_t *savedWords = hal.tableWords;
    hal.tableWords = nullptr;
    why = nullptr;
    CHECK(!proveDpMapping(hal, permit, 0xee000000ull, 0xf0000000ull, proof, &why));
    CHECK(why != nullptr && strcmp(why, "smmu-pte-walk") == 0);
    hal.tableWords = savedWords;

    // Regression test for v0.3.3 SM8850 IDR2.OAS=1 (36-bit) vs hardcoded PASize=2 (40-bit):
    // if CB_TCR2.PASize > IDR2.OAS, readWalk() rejects with "smmu-walk-cfg" and verifyLive() fails.
    const uint32_t savedTcr2 = hal.regs[MockSm8850SmmuHal::cb(77u, BaldurDpSmmu::Tcr2)];
    hal.regs[MockSm8850SmmuHal::cb(77u, BaldurDpSmmu::Tcr2)] = 2u | (7u << 15);  // 40-bit PASize on 36-bit OAS
    why = nullptr;
    CHECK(!proveDpMapping(hal, permit, 0xee000000ull, 0xf0000000ull, proof, &why));
    CHECK(why != nullptr && strcmp(why, "smmu-walk-cfg") == 0);
    CHECK(!smmu.verifyLive(hal, pa));
    hal.regs[MockSm8850SmmuHal::cb(77u, BaldurDpSmmu::Tcr2)] = savedTcr2;
    CHECK(smmu.verifyLive(hal, pa));
    baldur_display_smmu::release(permit);

    // 2. S2idle resume where SMMU state survived intact: fast verify + TLB flush, zero reprograms.
    CHECK(smmu.verifyOrReenable(hal, pa, true));
    CHECK(smmu.active() && smmu.verifyHits == 1u && smmu.reprograms == 0u && hal.tlbiAsidCount == 2u);

    // 3. S2idle resume where SMMU reset completely back to boot defaults (S2CR[2] -> bank 2, CB 77 wiped).
    hal.resetToBootDefaults();
    CHECK(smmu.verifyOrReenable(hal, pa, true));
    CHECK(smmu.active() && smmu.bank == 77u && smmu.reprograms == 1u);
    CHECK(hal.bank2Writes == 0u);
    CHECK(hal.regs[BaldurDpSmmu::S2cr + 2u * 4u] == 77u);

    // 4. S2idle resume where S2CR[2] still points at bank 77, but bank 77 lost SCTLR.M=0 and table.
    hal.regs[MockSm8850SmmuHal::cb(77u, BaldurDpSmmu::Sctlr)] = 0xe0u;
    hal.regs[MockSm8850SmmuHal::cb(77u, BaldurDpSmmu::Ttbr0)] = 0u;
    CHECK(smmu.verifyOrReenable(hal, pa, true));
    CHECK(smmu.active() && smmu.reprograms == 2u);
    CHECK(hal.bank2Writes == 0u);

    // 5. Context fault on our bank -> fault() reports FAR/FSR/FSYNR0, clears fault bits, preserves FORMAT 0x400;
    //    verifyOrReenable() refuses cleanly so caller falls back to memcpy!
    hal.regs[MockSm8850SmmuHal::cb(smmu.bank, BaldurDpSmmu::Fsr)] = 0x402u;  // FORMAT | TF
    hal.regs[MockSm8850SmmuHal::cb(smmu.bank, BaldurDpSmmu::Far)] = 0x41234000u;
    hal.regs[MockSm8850SmmuHal::cb(smmu.bank, BaldurDpSmmu::FarHigh)] = 0u;
    hal.regs[MockSm8850SmmuHal::cb(smmu.bank, BaldurDpSmmu::Fsynr0)] = 0x11u;
    CHECK(!smmu.verifyOrReenable(hal, pa, false));
    CHECK(!smmu.active() && smmu.why != nullptr);

    // Re-check fault() helper directly when bank was active.
    smmu.on = true;
    uint64_t far = 0;
    uint32_t fsr = 0, fsynr = 0;
    CHECK(smmu.fault(hal, &far, &fsr, &fsynr));
    CHECK(far == 0x41234000ull && fsr == 0x402u && fsynr == 0x11u);
    CHECK(hal.regs[MockSm8850SmmuHal::cb(smmu.bank, BaldurDpSmmu::Fsr)] == 0x400u);  // FORMAT preserved
    CHECK(!smmu.fault(hal, &far, &fsr, &fsynr));  // no longer faulting
  }

  // 6. Refusal & rollback cases.
  {
    MockSm8850SmmuHal hal;
    BaldurDpSmmu smmu{};
    // PA >= 36 bits (exceeds SM8850 IDR2.OAS=1) or unaligned
    CHECK(!smmu.enable(hal, 1ull << 36) && !smmu.active());
    CHECK(!smmu.enable(hal, 1ull << 40) && !smmu.active());
    CHECK(!smmu.enable(hal, pa + 4u) && !smmu.active());

    // Unsupported IDR2: 32-bit OAS or missing 4K AArch64 granule
    hal.regs[BaldurDpSmmu::Idr2] = (1u << 12) | 1u;  // OAS=0 (32-bit)
    CHECK(!smmu.enable(hal, pa) && !smmu.active());
    hal.regs[BaldurDpSmmu::Idr2] = 0x0011u;          // PTFS_4K=0
    CHECK(!smmu.enable(hal, pa) && !smmu.active());
    hal.resetToBootDefaults();

    // Dynamic OAS adaptation: 40-bit and 48-bit SMMUs program matching PASize and pass proveDpMapping().
    for (uint32_t oas : {2u, 5u}) {
      MockSm8850SmmuHal wideHal;
      wideHal.regs[BaldurDpSmmu::Idr2] = (1u << 12) | (oas << 4) | oas;
      wideHal.tableWords = aligned;
      wideHal.tablePa = pa;
      wideHal.tableBytes = kTablePages * kPage;
      BaldurDpSmmu wideSmmu{};
      CHECK(wideSmmu.enable(wideHal, pa));
      CHECK(wideSmmu.paSize == oas && wideSmmu.programmedTcr2 == BaldurDpSmmu::tcr2For(oas));
      baldur_display_smmu::Permit permit;
      CHECK(baldur_display_smmu::acquireRead(permit));
      DpMappingProof proof{};
      const char *why = nullptr;
      CHECK(proveDpMapping(wideHal, permit, 0xee000000ull, 0xf0000000ull, proof, &why));
      CHECK(proof.valid);
      baldur_display_smmu::release(permit);
    }

    // Stall bit stuck -> refused and rolled back (SCTLR restored, S2CR untouched)
    hal.stuckStallBit = true;
    CHECK(!smmu.enable(hal, pa) && !smmu.active() && !smmu.doubt);
    CHECK(hal.regs[BaldurDpSmmu::S2cr + 2u * 4u] == 2u);
    CHECK((hal.regs[MockSm8850SmmuHal::cb(77u, BaldurDpSmmu::Sctlr)] & 1u) == 0u);
    hal.stuckStallBit = false;

    // SMR mutated concurrently before route write -> refused and rolled back
    hal.raceMutateSmrBeforeRoute = true;
    CHECK(!smmu.enable(hal, pa) && !smmu.active() && !smmu.doubt);
    CHECK(hal.regs[BaldurDpSmmu::S2cr + 2u * 4u] == 2u);
    hal.raceMutateSmrBeforeRoute = false;

    // SMR mask covering unrelated streams -> refused
    hal.regs[BaldurDpSmmu::Smr + 2u * 4u] = BaldurDpSmmu::kValid | (0x10u << 16) | 0x800u;
    CHECK(!smmu.enable(hal, pa) && !smmu.active());
    hal.resetToBootDefaults();

    // Foreign driver already translating stream 0x800 -> refused without writes
    hal.regs[MockSm8850SmmuHal::cb(2u, BaldurDpSmmu::Sctlr)] = 0x127u;
    const unsigned beforeW = hal.writes;
    CHECK(!smmu.enable(hal, pa) && !smmu.active() && hal.writes == beforeW);
    hal.resetToBootDefaults();

    // Global TLB sync failure after S2CR write -> doubt stays true, bank stays ON, future retries refused
    hal.failGlobalSync = true;
    CHECK(!smmu.enable(hal, pa) && !smmu.active() && smmu.doubt);
    CHECK((hal.regs[MockSm8850SmmuHal::cb(77u, BaldurDpSmmu::Sctlr)] & 1u) == 1u);
    hal.failGlobalSync = false;
    CHECK(!smmu.enable(hal, pa) && !smmu.verifyOrReenable(hal, pa, true));
  }
}

void testScanoutDirectHelpers()
{
  // Verify ScanoutPlan::directShow, directFlushClear, currentSrc0Addr, latchedAt on single & dual LM.
  struct MiniHal {
    std::unordered_map<uint32_t, uint32_t> mdss;
    uint32_t rdMdss(uint32_t off) const
    {
      auto it = mdss.find(off);
      return it == mdss.end() ? 0u : it->second;
    }
    void wrMdss(uint32_t off, uint32_t v)
    {
      mdss[off] = v;
      if (off == kCtl1 + kCtlFlush) {
        // Simulate latch on flush
        mdss[kDma0Rec0 + kRecCurrentSrc0Addr] = mdss[kDma0Rec0 + kRecSrc0Addr];
        mdss[kDma1Rec0 + kRecCurrentSrc0Addr] = mdss[kDma1Rec0 + kRecSrc0Addr];
      }
    }
  };

  MiniHal h;
  ScanoutPlan plan{};
  plan.fb = {0xee000000u, 3440u, 1440u, 13760u};
  plan.bytes = 32ull << 20;
  plan.dual = true;
  plan.format = sm8750dp::DpPixelFormat::Rgb8;
  plan.srcFormat = sm8750dp::dpPixelFormatInfo(plan.format).srcFormat;
  plan.unpack = sm8750dp::dpPixelFormatInfo(plan.format).unpack;
  CHECK(plan.layout(3440u, 1440u));

  // Populate initial pipe state matching layout
  for (unsigned n = 0; n < 2u; ++n) {
    const uint32_t base = n ? kDma1Rec0 : kDma0Rec0;
    h.mdss[base + kRecSrcFormat] = plan.srcFormat;
    h.mdss[base + kRecUnpackPattern] = plan.unpack;
    h.mdss[base + kRecImgSize] = (1440u << 16) | 3440u;
    h.mdss[base + kRecSrcSize] = plan.pipes[n].size();
    h.mdss[base + kRecOutSize] = plan.pipes[n].size();
    h.mdss[base + kRecSrcXy] = plan.pipes[n].srcX;
    h.mdss[base + kRecOutXy] = plan.pipes[n].output();
    h.mdss[base + kRecCdpCntl] = kRecCdpPreload64Enable;
  }
  h.mdss[kIntf0 + kIntfPanelFormat] = sm8750dp::dpPixelFormatInfo(plan.format).panelFormat;

  const uint32_t mask = plan.directShow(h, 0x44000000u, 13824u);
  CHECK(mask == ((1u << 17) | (3u << 11)));
  CHECK(!plan.directFlushClear(h));
  CHECK(h.rdMdss(kDma0Rec0 + kRecSrc0Addr) == 0x44000000u);
  CHECK(h.rdMdss(kDma1Rec0 + kRecSrc0Addr) == 0x44000000u);
  CHECK(h.rdMdss(kDma0Rec0 + kRecYStride0) == 13824u);
  CHECK(h.rdMdss(kDma1Rec0 + kRecYStride0) == 13824u);
  CHECK(plan.currentSrc0Addr(h, 0) == 0x44000000u);
  CHECK(plan.currentSrc0Addr(h, 1) == 0x44000000u);
  CHECK(plan.latchedAt(h, 0x44000000u, 13824u));
  h.mdss[kCtl1 + kCtlFlush] = 0u;
  CHECK(plan.directFlushClear(h));
}

}  // namespace

int main()
{
  testDirectTableWindowsFitsLatch();
  testSmmuAllocationQuirksAndS2idle();
  testScanoutDirectHelpers();
  std::puts("dp_direct_smmu_host: all passed");
  return 0;
}
