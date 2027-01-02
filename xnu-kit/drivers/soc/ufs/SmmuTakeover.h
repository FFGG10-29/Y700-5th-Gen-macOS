// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/xuqian-git/UniXNU-erhai @ c18858bb442308cd6ed5dcf8539fb82e8ecb8fb1, drivers/NativeUfs/SmmuTakeover.h
// qian, 2026-10-23: NativeUfs: baldur UFS reads work (identity stage-1 SMMU context, Hibern8 exit)
// Plan before any SMMU write. Interface register facts: ARM SMMUv2.
#include <stdint.h>
#include "Baldur.h"

// Stage-1 CBAR values (ARM SMMUv2 SMMU_CBARn, TYPE=0b01 Stage 1 with Stage 2 bypass):
// - kUfsSmmuCbarBypass (0x10000): MEMATTR=0 (Device), overrides Stage-1 WB-IS so DMA does not snoop CPU caches.
// - kUfsSmmuCbarStage1 (0x1f300): MEMATTR=0xf (WB), BPSHCFG=3 (NSH), leaves Stage-1 WB-IS PTE attributes in force
//   so a dma-coherent UFS controller snoops CPU caches (Linux arm-smmu.c arm_smmu_write_context_bank).
static constexpr uint32_t kUfsSmmuCbarBypass = 0x10000U;
static constexpr uint32_t kUfsSmmuCbarStage1 = (1U << 16) | (0xfU << 12) | (3U << 8);
static constexpr uint32_t kUfsSmmuSctlrIdentity = 0x67U;   // M | TRE | AFE | CFRE | CFIE, faults terminate
static constexpr uint32_t kUfsSmmuMairWb = 0x0444ffU;      // attr0 WB-RWA, attr1 NC, attr2 Device
static constexpr uint32_t kUfsSmmuFaults = 0xc00001feU;
// Stage-1 1 GiB block descriptor: nG | AF | SH=IS | AP=RW | AttrIndx=0 (WB) | Block (0xf41).
// nG (bit 11) tags TLB entries with the bank's private ASID so UFS never aliases other apps_smmu banks.
static constexpr uint64_t kUfsSmmuBlockWbIs = (1ULL << 11) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;

// Boot-arg policy for native-ufs-coherent: absent or nonzero requests coherent DMA (subject to the mandatory
// 6-read two-way runtime coherency probe); explicit 0 forces immediate software cache-maintenance fallback.
static inline bool ufsCoherenceWantedValue(bool present, uint32_t value)
{
  return !present || value != 0U;
}

struct UfsSmmuPlan {
  unsigned slot = 0xffffffffU, bank = 0, pages = 0;
  uint32_t smr = 0, s2cr = 0;
  bool reuse = false; // The existing stream already selects the candidate bank.
  const char *error = nullptr;
};
// ARM IHI 0062D.c sections 1.6 and 3.7: VA64=0 still rejects inputs above
// 32 bits with SCTLR.M=0. With VA64=1 the bypass range is bounded by all
// three hardware widths, not TCR2.PASize (which only limits translation).
static unsigned ufsSmmuAddressBits(unsigned code)
{
  switch (code) {
    case 0: return 32; case 1: return 36; case 2: return 40;
    case 3: return 42; case 4: return 44; case 5: return 48;
    default: return 0;
  }
}
// One attempt with a given context bank (counted from the top). The caller falls back to lower banks when this one is held by another stream.
template <class Read>
static UfsSmmuPlan planUfsSmmuBank(uint16_t stream, uint64_t dma, uint64_t bytes, Read read, unsigned bankFromTop)
{
  UfsSmmuPlan p;
  uint32_t idr0 = read(0x20), idr2 = read(0x28);
  unsigned count = idr0 & 255;
  if (!(idr0 & (1U << 30)) || !(idr2 & (1U << 12))) {
    p.error = "SMMU AArch64 stage 1 unsupported"; return p;
  }
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    unsigned bits = ufsSmmuAddressBits((idr2 >> shift) & 15);
    if (!bits || !bytes || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma) {
      p.error = "DMA exceeds SMMU address width"; return p;
    }
  }
  uint32_t idr1 = read(0x24);
  unsigned banks = idr1 & 255;
  p.pages = 1U << (((idr1 >> 28) & 7) + 1);
  if ((idr1 >> 31) || !count || p.pages > 128 || banks < 2 || banks > 128 ||
      (p.pages + banks) * 4096 > UFS_SMMU_SIZE) {
    p.error = "unsupported SMMU geometry"; return p;
  }
  if (count > 128) count = 128; // Firmware's reliably accessible groups only.
  if (bankFromTop >= banks - 1) {p.error = "no free context bank"; return p;}
  p.bank = banks - 1 - bankFromTop;
  unsigned matches = 0;
  for (unsigned i = 0; i < count; ++i) {
    uint32_t smr = read(0x800 + 4 * i);
    if (!(smr & 0x80000000U)) {
      if (!matches) p.slot = i;
      continue;
    }
    uint32_t s2cr = read(0xc00 + 4 * i);
    uint32_t mask = (smr >> 16) & 0x7fff;
    bool match = ((smr ^ stream) & 0xffff & ~mask) == 0;
    bool ourBank = ((s2cr >> 16) & 3) == 0 && (s2cr & 255) == p.bank;
    if (match) {
      ++matches;
      // A unique exact translating route belongs to this UFS host. Preserve its
      // match slot and old bank while preparing an exclusive successor bank.
      const bool transferable = s2cr < banks;
      if (matches > 1 || mask || !transferable) {
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      }
      p.reuse = ourBank; p.slot = i; p.smr = smr; p.s2cr = s2cr;
    } else if (ourBank) {
      p.slot = i; p.smr = smr; p.s2cr = s2cr;
      p.error = "reserved context bank already used"; return p;
    }
  }
  uint32_t sctlr = read((p.pages + p.bank) * 4096);
  if ((sctlr & 1) || (p.reuse && (sctlr || read(0x1000 + 4 * p.bank) != 0x10000 ||
                                (read(0x1800 + 4 * p.bank) & ~1U)))) {
    p.error = "reserved context bank not bypass"; return p;
  }
  if (p.slot == 0xffffffffU) p.error = "no free stream-match group";
  return p;
}

// The UFS stream's context bank: the top bank first. A stream mapping left behind by an earlier run (or by another OS that used the SMMU before a
// warm reset) can still point another stream at that bank; rather than refuse to boot, the next banks down are tried, each held to the same checks
// (no other valid stream maps it, translation off). Any other refusal (a conflicting mapping of our own stream, no free group, unsupported geometry)
// is final and is reported as the first attempt saw it.
template <class Read>
static UfsSmmuPlan planUfsSmmu(uint16_t stream, uint64_t dma, uint64_t bytes, Read read)
{
  enum {kBankAttempts = 8};
  UfsSmmuPlan first = planUfsSmmuBank(stream, dma, bytes, read, 0);
  if (!first.error) return first;
  // "conflicting" is retried too: our own stream may already sit on a lower bank from an earlier run that had to fall back.
  auto retryable = [](const char *e) {
    return !__builtin_strcmp(e, "reserved context bank already used") || !__builtin_strcmp(e, "reserved context bank not bypass") ||
           !__builtin_strcmp(e, "conflicting UFS stream mapping");
  };
  if (!retryable(first.error)) return first;
  for (unsigned attempt = 1; attempt < kBankAttempts; ++attempt) {
    UfsSmmuPlan next = planUfsSmmuBank(stream, dma, bytes, read, attempt);
    if (!next.error) return next;
    if (!retryable(next.error)) break;
  }
  return first;
}

// The caller must first quiesce the UFS queue. The planner refuses other
// streams sharing this bank and enabled translation; no live context is
// disabled here. Write callbacks must complete an MMIO barrier before return.
template <class Read, class Write>
static const char *prepareUfsContext(const UfsSmmuPlan &p, Read read, Write write)
{
  if (p.error) return p.error;
  unsigned cb = (p.pages + p.bank) * 4096;
  if (!p.reuse) write(cb, 0);
  if (read(cb) != 0) return "SMMU bypass disable readback";
  // Set VA64 before exposing a newly allocated stream. Repair an exclusive
  // existing 32-bit bypass too; do not silently reuse the faulty state.
  if (read(0x1800 + 4 * p.bank) != 1) write(0x1800 + 4 * p.bank, 1);
  if (!p.reuse) write(0x1000 + 4 * p.bank, 0x10000);
  if (read(0x1800 + 4 * p.bank) != 1 || read(0x1000 + 4 * p.bank) != 0x10000 || read(cb) != 0)
    return "SMMU VA64 bypass readback";
  return nullptr;
}

// Attach only after the new stage-1 table and context have been enabled.
template <class Read, class Write>
static const char *attachUfsStream(const UfsSmmuPlan &p, uint16_t stream, Read read, Write write)
{
  if (!p.reuse) {
    write(0xc00 + 4 * p.slot, p.bank);
    if (read(0xc00 + 4 * p.slot) != p.bank) return "SMMU stream context readback";
    if (!p.smr) write(0x800 + 4 * p.slot, 0x80000000U | stream);
  }
  if (read(0x800 + 4 * p.slot) != (0x80000000U | stream) ||
      read(0xc00 + 4 * p.slot) != p.bank)
    return "SMMU stream mapping readback";
  return nullptr;
}

// Check whether an 8-bit ASID is reserved (0) or currently held by any OTHER active context bank (SCTLR.M=1)
// in TTBR0[63:48] (cb+0x24) or TTBR1[63:48] (cb+0x2c). apps_smmu banks share one ASID space.
template <class Read>
static bool ufsSmmuAsidInUse(unsigned pages, unsigned banks, unsigned bank, unsigned asid, Read read)
{
  const unsigned target = asid & 255U;
  if (!target) return true;
  for (unsigned b = 0; b < banks; ++b) {
    if (b == bank) continue;
    const unsigned cb = (pages + b) * 4096U;
    if (!(read(cb) & 1U)) continue;
    if (((read(cb + 0x24U) >> 16) & 255U) == target || ((read(cb + 0x2cU) >> 16) & 255U) == target) return true;
  }
  return false;
}

// Translations are kept under VMID and ASID, and this SMMU's banks share one ASID space (IDR0 has no private one).
// Pick a non-zero 8-bit ASID not held by any other active bank: `bank` itself if free, else the next free value.
// ASID 0 is never returned (0 = none free).
template <class Read>
static unsigned ufsSmmuFreeAsid(unsigned pages, unsigned banks, unsigned bank, Read read)
{
  uint32_t taken[8] = {1U};
  for (unsigned b = 0; b < banks; ++b) {
    const unsigned cb = (pages + b) * 4096U;
    if (b == bank || !(read(cb) & 1U)) continue;
    const uint32_t used[2] = {read(cb + 0x24U) >> 16, read(cb + 0x2cU) >> 16};
    for (uint32_t asid : used) taken[(asid & 255U) >> 5] |= 1U << (asid & 31U);
  }
  for (unsigned i = 0; i < 256U; ++i) {
    const unsigned asid = (bank + i) & 255U;
    if (!((taken[asid >> 5] >> (asid & 31U)) & 1U)) return asid;
  }
  return 0U;
}

// Saved UFS Stage-1 SMMU context for S2idle suspend/resume verification/restoration and CBAR switching.
struct UfsSmmuState {
  bool valid = false;
  uint16_t stream = 0;
  unsigned slot = 0, bank = 0, pages = 0, banks = 0, asid = 0;
  uint32_t cbar = kUfsSmmuCbarBypass, cba2r = 1U, tcr2 = 0, tcr = 0;
  uint32_t mair0 = kUfsSmmuMairWb, sctlr = kUfsSmmuSctlrIdentity;
  uint64_t tablePhys = 0;
};

// Verify that the UFS stream route, context bank registers, CBAR, table base, and private non-zero ASID
// remain intact and unaliased against every other active bank.
template <class Read>
static bool verifyUfsSmmuState(const UfsSmmuState &st, Read read)
{
  if (!st.valid || !st.asid || st.asid >= 256U || !st.banks || st.bank >= st.banks) return false;
  if (ufsSmmuAsidInUse(st.pages, st.banks, st.bank, st.asid, read)) return false;
  if (read(0x800U + 4U * st.slot) != (0x80000000U | st.stream)) return false;
  if (read(0xc00U + 4U * st.slot) != st.bank) return false;
  if (read(0x1800U + 4U * st.bank) != st.cba2r) return false;
  if (read(0x1000U + 4U * st.bank) != st.cbar) return false;
  const unsigned cb = (st.pages + st.bank) * 4096U;
  const uint32_t ttbr0Lo = static_cast<uint32_t>(st.tablePhys);
  const uint32_t ttbr0Hi = static_cast<uint32_t>(st.tablePhys >> 32) | (st.asid << 16);
  const uint32_t ttbr1Hi = st.asid << 16;
  return read(cb + 0x00U) == st.sctlr &&
         read(cb + 0x10U) == st.tcr2 &&
         read(cb + 0x20U) == ttbr0Lo &&
         read(cb + 0x24U) == ttbr0Hi &&
         read(cb + 0x28U) == 0U &&
         read(cb + 0x2cU) == ttbr1Hi &&
         read(cb + 0x30U) == st.tcr &&
         read(cb + 0x38U) == st.mair0;
}

// Re-program the saved UFS Stage-1 SMMU bank (with UFS queue stopped or idle), allocating a fresh non-zero ASID
// via ufsSmmuFreeAsid() if the saved ASID is zero or was taken by another active bank during suspend.
// `syncWait(statusOffset)` returns true when bit 0 clears within timeout.
template <class Read, class Write, class SyncWait>
static const char *restoreUfsSmmuState(UfsSmmuState &st, Read read, Write write, SyncWait syncWait)
{
  if (!st.valid || !st.banks || st.bank >= st.banks) return "SMMU state not initialized";
  unsigned asid = st.asid;
  if (!asid || asid >= 256U || ufsSmmuAsidInUse(st.pages, st.banks, st.bank, asid, read)) {
    asid = ufsSmmuFreeAsid(st.pages, st.banks, st.bank, read);
    if (!asid) return "no free SMMU ASID";
  }
  const unsigned cb = (st.pages + st.bank) * 4096U;
  const uint32_t ttbr0Lo = static_cast<uint32_t>(st.tablePhys);
  const uint32_t ttbr0Hi = static_cast<uint32_t>(st.tablePhys >> 32) | (asid << 16);
  const uint32_t ttbr1Hi = asid << 16;
  write(cb + 0x00U, 0U);
  write(0x1800U + 4U * st.bank, st.cba2r);
  write(0x1000U + 4U * st.bank, st.cbar);
  write(cb + 0x10U, st.tcr2);
  write(cb + 0x20U, ttbr0Lo);
  write(cb + 0x24U, ttbr0Hi);
  write(cb + 0x28U, 0U);
  write(cb + 0x2cU, ttbr1Hi);
  write(cb + 0x30U, st.tcr);
  write(cb + 0x34U, 0U);
  write(cb + 0x38U, st.mair0);
  write(cb + 0x3cU, 0U);
  const uint32_t fsr = read(cb + 0x58U);
  if (fsr) write(cb + 0x58U, fsr);
  write(cb + 0x618U, ~0U);
  write(cb + 0x7f0U, ~0U);
  if (!syncWait(cb + 0x7f4U)) return "context TLB sync timeout";
  write(cb + 0x00U, st.sctlr);
  write(0xc00U + 4U * st.slot, st.bank);
  write(0x800U + 4U * st.slot, 0x80000000U | st.stream);
  write(0x68U, ~0U);
  write(0x70U, ~0U);
  if (!syncWait(0x74U)) return "global TLB sync timeout";
  st.asid = asid;
  if (!verifyUfsSmmuState(st, read)) return "SMMU state readback mismatch";
  return nullptr;
}

// Switch CBAR on the active UFS Stage-1 bank (queue must be stopped). Rolls back to the previous CBAR on rejection.
template <class Read, class Write, class SyncWait>
static const char *switchUfsSmmuCbar(UfsSmmuState &st, uint32_t newCbar, Read read, Write write, SyncWait syncWait)
{
  if (!st.valid) return "SMMU state not initialized";
  const uint32_t savedCbar = st.cbar;
  st.cbar = newCbar;
  const char *err = restoreUfsSmmuState(st, read, write, syncWait);
  if (err) {
    st.cbar = savedCbar;
    (void) restoreUfsSmmuState(st, read, write, syncWait);
    return err;
  }
  return nullptr;
}
