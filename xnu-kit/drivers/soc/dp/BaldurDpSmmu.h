// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Dedicated apps-SMMU stage-1 context bank manager for SM8850 (baldur) display stream 0x800.
//
// Design & SM8850 safety invariants:
//   1. The bootloader routes MDSS stream 0x800 (mask 0x2, covering 0x800 and 0x802) to a stage-1
//      context bank with translation off (e.g. bank 2 on TB-323FU). Touch/Wi-Fi/Audio drivers can
//      share that pass-through bank for DMA above 4 GiB, so we NEVER modify the shared home bank.
//      Instead we allocate an idle bank from the top (skipping bank 0, stage-2 banks, and the top
//      two firmware-reserved banks), program our BaldurDpDirect table (which identity-maps 2..4 GiB
//      for the panel + 4x64 MiB zero-copy windows at 0x40000000), verify every register, and
//      atomically retarget S2CR[entry] to our dedicated bank followed by global TLB invalidation.
//   2. SM8850 ARM SMMU-500 / Gunyah EL2 quirks:
//      - SCTLR.ASIDPNE (bit 12) is not retained by this SMMU (writes 0x1127, reads back 0x127):
//        verify only kControlKept (M | TRE | AFE | CFRE) and require CFCFG (stall, bit 7) clear.
//      - FSR.FORMAT (bit 10, 0x400) is read-only and set: always mask fault checks with kFaults
//        (0xc00001fe) so 0x400 is never mistaken for a fault.
//      - TLB invalidation/sync registers (TLBIALLNSNH, TLBGSYNC, TLBSYNC) MUST be written with
//        non-zero (~0u, never WZR) because Gunyah EL2 drops WZR stores to trapped TLB words.
//   3. S2idle resume & hotplug safety:
//      - verifyOrReenable() re-reads SMR[entry], S2CR[entry], and all bank registers on resume /
//        reconnect. If intact, optionally flushes the bank's ASID TLB and continues. If S2idle
//        reset the SMMU back to untranslated boot defaults, it cleanly re-allocates/re-programs
//        the bank and stream route. On any fault or unexpected takeover, it refuses cleanly so
//        the caller falls back to memcpy scan-out.
//   4. Once S2CR[entry] is written, our bank is never switched off while stream 0x800 may be
//      scanning through it. If route readback or global TLB sync fails, `doubt` stays set and
//      direct scan-out is refused for the rest of the boot.
#include <stdint.h>
#include "DpHw.h"

namespace sm8750dp::baldur {

struct BaldurDpSmmu {
  static constexpr uint64_t kSmmuPa = kAppsSmmu;
  static constexpr uint32_t kSmmuBytes = kAppsSmmuBytes;
  static constexpr uint32_t kStream = kDisplaySmmuSid;

  enum Reg : uint32_t {
    // Global space 0 (offset 0x0000) & Global space 1 (offset `page`, 0x1000)
    Idr0 = 0x20,
    Idr1 = 0x24,
    Idr2 = 0x28,
    GlobalFault = 0x48,
    TlbiAllNsnh = 0x68,
    TlbGSync = 0x70,
    TlbGStatus = 0x74,
    Smr = 0x800,
    S2cr = 0xc00,
    Cba2r = 0x800,  // relative to global space 1 (`page`)
    // Context bank registers (relative to `(firstBank + bank) * page`)
    Sctlr = 0x00,
    Tcr2 = 0x10,
    Ttbr0 = 0x20,
    Ttbr0High = 0x24,
    Ttbr1 = 0x28,
    Ttbr1High = 0x2c,
    Tcr = 0x30,
    ContextId = 0x34,
    Mair0 = 0x38,
    Mair1 = 0x3c,
    Fsr = 0x58,
    Far = 0x60,
    FarHigh = 0x64,
    Fsynr0 = 0x68,
    TlbiAsid = 0x610,
    TlbSync = 0x7f0,
    TlbStatus = 0x7f4,
  };

  static constexpr uint32_t kValid = 1u << 31;
  static constexpr uint32_t kFaults = 0xc00001feu;  // excludes read-only FSR.FORMAT (0x400)
  static constexpr uint32_t kStage1 = 1u;
  static constexpr uint32_t kDummy = 0xffffffffu;   // non-WZR store for Gunyah EL2 TLB sync

  static constexpr uint32_t kIdr0S1ts = 1u << 30;
  static constexpr uint32_t kIdr2Ptfs4k = 1u << 12;
  static constexpr unsigned kPaBits[6] = {32u, 36u, 40u, 42u, 44u, 48u};

  // T0SZ=32 (32-bit IOVA), 4 KiB granule, WBWA inner-shareable walks, EPD1=1; PASize from IDR2.OAS, SEP=7; Attr0=Normal NC.
  static constexpr uint32_t kTcr = 32u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);
  static constexpr uint32_t kTcr2Sep = 7u << 15;
  static constexpr uint32_t tcr2For(uint32_t paSizeCode) { return (paSizeCode & 7u) | kTcr2Sep; }
  static constexpr uint32_t kMair0 = 0x44u;

  // M | TRE | AFE | CFRE | HUPCF | ASIDPNE (SM8850 drops bit 12 ASIDPNE -> reads 0x127; stall bit 7 must stay 0).
  static constexpr uint32_t kControl = 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 8) | (1u << 12);
  static constexpr uint32_t kControlKept = 1u | (1u << 1) | (1u << 2) | (1u << 5);
  static constexpr uint32_t kStall = 1u << 7;

  uint32_t matches = 0, banks = 0, stage2Banks = 0, page = 0, firstBank = 0;
  uint32_t idr2 = 0, paSize = 0, paBits = 0;
  uint32_t entry = 0, home = 0, bank = 0, asid = 0, sharer = 0;
  uint32_t foundMatch = 0, foundRoute = 0;
  uint32_t programmedCbar = 0, programmedSctlr = 0, programmedTcr2 = 0;
  uint64_t programmedTablePa = 0;
  uint32_t verifyHits = 0, reprograms = 0;
  const char *why = nullptr;
  bool on = false, doubt = false;

  bool active() const { return on; }
  bool refuse(const char *reason)
  {
    why = reason;
    return false;
  }

  static bool covers(uint32_t match)
  {
    return (match & kValid) && !((match ^ kStream) & 0x7fffu & ~((match >> 16) & 0x7fffu));
  }

  uint32_t context(uint32_t b, uint32_t reg) const { return (firstBank + b) * page + reg; }

  template <class Hal>
  static uint32_t rd(Hal &hal, uint32_t off)
  {
    uint32_t word = 0;
    return hal.readSmmu(off, word) ? word : 0u;
  }

  template <class Hal>
  static bool waitClear(Hal &hal, uint32_t off, uint32_t mask, unsigned totalUs = 10000u, unsigned stepUs = 10u)
  {
    for (unsigned elapsed = 0; elapsed <= totalUs; elapsed += stepUs) {
      uint32_t v = 0;
      if (!hal.readSmmu(off, v)) return false;
      if (!(v & mask)) return true;
      hal.delayUs(stepUs);
    }
    return false;
  }

  template <class Hal>
  struct LockScope {
    Hal &hal;
    bool held = true;
    explicit LockScope(Hal &h) : hal(h)
    {
      if constexpr (requires(Hal &x) { x.smmuLock(); }) held = hal.smmuLock();
    }
    ~LockScope()
    {
      if constexpr (requires(Hal &x) { x.smmuUnlock(); }) {
        if (held) hal.smmuUnlock();
      }
    }
    LockScope(const LockScope &) = delete;
    LockScope &operator=(const LockScope &) = delete;
  };

  template <class Hal>
  uint32_t smr(Hal &hal, uint32_t i) const
  {
    return rd(hal, Smr + 4u * i);
  }

  template <class Hal>
  uint32_t route(Hal &hal, uint32_t i) const
  {
    return rd(hal, S2cr + 4u * i);
  }

  template <class Hal>
  uint32_t attribute(Hal &hal, uint32_t b) const
  {
    return rd(hal, page + 4u * b);
  }

  // Find an ASID (1..255) not used by any currently translating bank.
  template <class Hal>
  uint32_t freeAsid(Hal &hal) const
  {
    uint32_t taken[8] = {1u};  // reserve ASID 0
    for (uint32_t b = 0; b < banks; ++b) {
      if (b == bank || !(rd(hal, context(b, Sctlr)) & 1u)) continue;
      const uint32_t used[3] = {
          rd(hal, context(b, Ttbr0High)) >> 16,
          rd(hal, context(b, Ttbr1High)) >> 16,
          rd(hal, context(b, ContextId)),
      };
      for (uint32_t a : used) taken[(a & 0xffu) >> 5] |= 1u << (a & 31u);
    }
    for (uint32_t i = 1; i < 256u; ++i) {
      const uint32_t a = (bank + i) & 0xffu;
      if (!((taken[a >> 5] >> (a & 31u)) & 1u)) return a;
    }
    return 0u;
  }

  // Any valid entry other than `entry` routed to bank `b`; returns `matches` if none.
  template <class Hal>
  uint32_t routedTo(Hal &hal, uint32_t b) const
  {
    for (uint32_t i = 0; i < matches; ++i) {
      if (i == entry) continue;
      const uint32_t m = smr(hal, i);
      if (!(m & kValid)) continue;
      const uint32_t r = route(hal, i);
      if (!((r >> 16) & 3u) && (r & 0xffu) == b) return i;
    }
    return matches;
  }

  // Idle bank predicate: not stage-2, no other stream routed, translation off, stage-1 or untyped, no faults.
  template <class Hal>
  bool idle(Hal &hal, uint32_t b) const
  {
    const uint32_t cbar = attribute(hal, b);
    return b >= stage2Banks && routedTo(hal, b) == matches && !(rd(hal, context(b, Sctlr)) & 1u) &&
           (cbar == 0u || ((cbar >> 16) & 3u) == kStage1) && !(rd(hal, context(b, Fsr)) & kFaults);
  }

  // Allocate an idle bank from top down, skipping bank 0 and the last two firmware-reserved banks.
  template <class Hal>
  uint32_t freeBank(Hal &hal) const
  {
    for (uint32_t i = 1; i + 2u < banks; ++i) {
      const uint32_t candidate = banks - 2u - i;
      if (idle(hal, candidate)) return candidate;
    }
    return banks;
  }

  // Read-only discovery of geometry, stream 0x800's unique SMR/S2CR, and home bank state.
  template <class Hal>
  bool look(Hal &hal)
  {
    if (!hal.hasSmmu()) return refuse("the SMMU's registers are not mapped");
    uint32_t id0 = 0, id1 = 0, id2 = 0;
    if (!hal.readSmmu(Idr0, id0) || !hal.readSmmu(Idr1, id1) || !hal.readSmmu(Idr2, id2))
      return refuse("the SMMU's ID registers could not be read");
    const uint32_t ias = id2 & 0xfu;
    const uint32_t oas = (id2 >> 4) & 0xfu;
    if (!(id0 & kIdr0S1ts) || !(id2 & kIdr2Ptfs4k))
      return refuse("the SMMU does not support AArch64 4 KiB stage-1 translation");
    if (ias > 5u || oas > 5u || oas < 1u)
      return refuse("the SMMU address width is unsupported");
    idr2 = id2;
    paSize = oas;
    paBits = kPaBits[paSize];
    matches = id0 & 0xffu;
    banks = id1 & 0xffu;
    stage2Banks = (id1 >> 16) & 0xffu;
    page = (id1 >> 31) ? 0x10000u : 0x1000u;
    firstBank = 1u << (((id1 >> 28) & 7u) + 1u);
    if (!matches || matches > 128u || banks < 4u || uint64_t(firstBank + banks) * page > kSmmuBytes)
      return refuse("the SMMU's layout is not understood");

    unsigned found = 0;
    for (uint32_t i = 0; i < matches; ++i) {
      if (covers(smr(hal, i))) {
        entry = i;
        ++found;
      }
    }
    if (found != 1u)
      return refuse(found ? "more than one entry covers the stream" : "no entry covers the stream");

    const uint32_t matchWord = smr(hal, entry);
    if (((matchWord >> 16) & 0x7fffu) & ~2u)
      return refuse("the stream's entry covers other streams too");

    const uint32_t to = route(hal, entry);
    const uint32_t kind = (to >> 16) & 3u;
    home = to & 0xffu;
    if (kind != 0u || home >= banks) return refuse("the stream is not routed to a bank");

    sharer = routedTo(hal, home);
    foundMatch = matchWord;
    foundRoute = to;

    const uint32_t cbar = attribute(hal, home);
    const uint32_t control = rd(hal, context(home, Sctlr));
    const uint32_t fsr = rd(hal, context(home, Fsr));
    if (((cbar >> 16) & 3u) != kStage1 || (!on && (control & 1u)) || (fsr & kFaults))
      return refuse("the stream's bank is not stage 1 with translation off and no fault");

    return true;
  }

  // ASID-scoped TLB invalidation + non-WZR TLBSYNC for our context bank.
  template <class Hal>
  bool invalidate(Hal &hal) const
  {
    hal.wrSmmu(context(bank, TlbiAsid), asid);
    hal.wrSmmu(context(bank, TlbSync), kDummy);
    return waitClear(hal, context(bank, TlbStatus), 1u);
  }

  // Global non-secure TLB invalidation + non-WZR TLBGSYNC after retargeting S2CR[entry].
  template <class Hal>
  bool invalidateAll(Hal &hal) const
  {
    hal.wrSmmu(TlbiAllNsnh, kDummy);
    hal.wrSmmu(TlbGSync, kDummy);
    return waitClear(hal, TlbGStatus, 1u);
  }

  // Check whether our previously enabled bank & stream route are still intact in hardware.
  template <class Hal>
  bool verifyLive(Hal &hal, uint64_t tablePa, bool *faulted = nullptr) const
  {
    if (faulted) *faulted = false;
    if (!on || !hal.hasSmmu() || !tablePa || tablePa != programmedTablePa || !banks || bank >= banks)
      return false;

    const uint32_t curSmr = smr(hal, entry);
    const uint32_t curS2cr = route(hal, entry);
    if (!covers(curSmr) || (((curSmr >> 16) & 0x7fffu) & ~2u)) return false;
    if (((curS2cr >> 16) & 3u) != 0u || (curS2cr & 0xffu) != bank) return false;

    const uint32_t fsr = rd(hal, context(bank, Fsr));
    if (fsr & kFaults) {
      if (faulted) *faulted = true;
      return false;
    }

    const uint32_t high = uint32_t(tablePa >> 32) | (asid << 16);
    const uint32_t sctlr = rd(hal, context(bank, Sctlr));
    return programmedTcr2 && attribute(hal, bank) == programmedCbar && rd(hal, page + Cba2r + 4u * bank) == 1u &&
           (rd(hal, context(bank, Tcr2)) & (7u | kTcr2Sep)) == programmedTcr2 &&
           rd(hal, context(bank, Tcr)) == kTcr && rd(hal, context(bank, Ttbr0)) == uint32_t(tablePa) &&
           rd(hal, context(bank, Ttbr0High)) == high && rd(hal, context(bank, Ttbr1)) == 0u &&
           rd(hal, context(bank, Ttbr1High)) == 0u && (rd(hal, context(bank, Mair0)) & 0xffu) == kMair0 &&
           (sctlr & (kControlKept | kStall)) == kControlKept;
  }

  // Allocate an idle context bank, program our table, verify readback, and retarget stream 0x800.
  template <class Hal>
  bool enable(Hal &hal, uint64_t tablePa)
  {
    if (on) return true;
    if (doubt) return refuse("the stream's route is in doubt from an earlier try");
    why = nullptr;
    if (!tablePa || (tablePa & 0xfffu)) return refuse("table physical address is invalid");

    LockScope<Hal> guard(hal);
    if (!guard.held) return refuse("apps SMMU lock unavailable");
    if (!look(hal)) return false;
    if (tablePa >> paBits) return refuse("table physical address exceeds SMMU OAS");

    bank = freeBank(hal);
    if (bank >= banks) return refuse("no bank is idle");
    asid = freeAsid(hal);
    if (!asid) return refuse("no ASID is free");

    const uint32_t homeCbar = attribute(hal, home);
    const uint32_t foundControl = rd(hal, context(bank, Sctlr));
    const uint32_t high = uint32_t(tablePa >> 32) | (asid << 16);
    const uint32_t tcr2 = tcr2For(paSize);

    hal.wrSmmu(page + 4u * bank, homeCbar);
    if (rd(hal, page + Cba2r + 4u * bank) != 1u) hal.wrSmmu(page + Cba2r + 4u * bank, 1u);
    // Controls before table base registers (arm_smmu_write_context_bank order).
    hal.wrSmmu(context(bank, Tcr2), tcr2);
    hal.wrSmmu(context(bank, Tcr), kTcr);
    hal.wrSmmu(context(bank, Ttbr0), uint32_t(tablePa));
    hal.wrSmmu(context(bank, Ttbr0High), high);
    hal.wrSmmu(context(bank, Ttbr1), 0u);
    hal.wrSmmu(context(bank, Ttbr1High), 0u);
    hal.wrSmmu(context(bank, Mair0), kMair0);
    hal.wrSmmu(context(bank, Mair1), 0u);
    if (!invalidate(hal)) return refuse("the bank does not finish a TLB invalidation");

    const uint32_t pendingFsr = rd(hal, context(bank, Fsr)) & kFaults;
    if (pendingFsr) hal.wrSmmu(context(bank, Fsr), pendingFsr);
    hal.wrSmmu(context(bank, Sctlr), kControl);

    const uint32_t readSctlr = rd(hal, context(bank, Sctlr));
    const bool kept =
        attribute(hal, bank) == homeCbar && rd(hal, page + Cba2r + 4u * bank) == 1u &&
        (rd(hal, context(bank, Tcr2)) & (7u | kTcr2Sep)) == tcr2 &&
        rd(hal, context(bank, Tcr)) == kTcr && rd(hal, context(bank, Ttbr0)) == uint32_t(tablePa) &&
        rd(hal, context(bank, Ttbr0High)) == high && rd(hal, context(bank, Ttbr1)) == 0u &&
        rd(hal, context(bank, Ttbr1High)) == 0u && (rd(hal, context(bank, Mair0)) & 0xffu) == kMair0 &&
        (readSctlr & (kControlKept | kStall)) == kControlKept &&
        !(rd(hal, context(bank, Fsr)) & kFaults);
    if (!kept) {
      hal.wrSmmu(context(bank, Sctlr), foundControl);
      (void)invalidate(hal);
      return refuse("the bank does not keep its setup");
    }

    if (smr(hal, entry) != foundMatch || route(hal, entry) != foundRoute) {
      hal.wrSmmu(context(bank, Sctlr), foundControl);
      (void)invalidate(hal);
      return refuse("the stream's entry changed meanwhile");
    }

    const uint32_t was = foundRoute;
    const uint32_t to = (was & ~0xffu) | bank;
    doubt = true;  // never turn the bank off once S2CR has been written
    hal.wrSmmu(S2cr + 4u * entry, to);
    const bool routed = route(hal, entry) == to;
    const bool dropped = invalidateAll(hal);
    if (!routed || !dropped) {
      return refuse(routed ? "the SMMU did not finish dropping the old route"
                    : route(hal, entry) == was ? "the stream's route write was ignored"
                                               : "the stream's route changed unexpectedly");
    }

    doubt = false;
    on = true;
    programmedCbar = homeCbar;
    programmedSctlr = readSctlr;
    programmedTcr2 = tcr2;
    programmedTablePa = tablePa;
    return true;
  }

  // S2idle resume / hotplug reconnect entry point: verifies our bank & route are still intact;
  // if lost across S2idle (reset to untranslated boot state), cleanly re-allocates & re-programs.
  template <class Hal>
  bool verifyOrReenable(Hal &hal, uint64_t tablePa, bool flushTlb = false)
  {
    if (doubt) return refuse("the stream's route is in doubt from an earlier try");
    if (on) {
      bool faulted = false;
      if (verifyLive(hal, tablePa, &faulted)) {
        if (flushTlb) {
          LockScope<Hal> guard(hal);
          if (!guard.held || !invalidate(hal)) {
            on = false;
            return refuse("the bank does not finish a TLB invalidation");
          }
        }
        ++verifyHits;
        return true;
      }
      if (faulted) {
        on = false;
        return refuse("the context bank has a pending fault");
      }
      // Bank or route lost across S2idle; attempt clean re-programming via enable().
      on = false;
      if (!enable(hal, tablePa)) return false;
      ++reprograms;
      return true;
    }
    return enable(hal, tablePa);
  }

  // Check and W1C-clear any pending fault on our context bank (masking out read-only FSR.FORMAT 0x400).
  template <class Hal>
  bool fault(Hal &hal, uint64_t *address, uint32_t *status, uint32_t *detail) const
  {
    if (!on || !hal.hasSmmu()) return false;
    const uint32_t fsr = rd(hal, context(bank, Fsr));
    if (!(fsr & kFaults)) return false;
    if (status) *status = fsr;
    if (address)
      *address = (uint64_t(rd(hal, context(bank, FarHigh))) << 32) | rd(hal, context(bank, Far));
    if (detail) *detail = rd(hal, context(bank, Fsynr0));
    hal.wrSmmu(context(bank, Fsr), fsr & kFaults);
    return true;
  }
};

}  // namespace sm8750dp::baldur
