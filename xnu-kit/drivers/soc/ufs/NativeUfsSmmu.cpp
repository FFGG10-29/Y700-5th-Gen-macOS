// SPDX-License-Identifier: BSD-2-Clause-Patent
// SMMU stage-1 identity stream setup and MMIO/cache helpers for NativeUfs.
#include "NativeUfsInternal.h"

namespace nativeufs_internal {

uintptr_t mapPhys (uint64_t phys, uint64_t length, OSSharedPtr<IOMemoryMap> &keep)
{
  IODeviceMemory *memory = IODeviceMemory::withRange (phys, length);
  if (!memory) {
    return 0;
  }
  keep = OSSharedPtr<IOMemoryMap> (memory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  memory->release ();
  return keep ? static_cast<uintptr_t> (keep->getVirtualAddress ()) : 0;
}

void cacheClean (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc cvac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// Origin: https://github.com/xuqian-git/UniXNU-erhai @ c18858bb442308cd6ed5dcf8539fb82e8ecb8fb1, drivers/NativeUfs/NativeUfs.cpp
// qian, 2026-10-23: NativeUfs: baldur UFS reads work (identity stage-1 SMMU context, Hibern8 exit)
void configureStorageStream (uint16_t stream, OSSharedPtr<IOMemoryMap> &keep, uint32_t *report,
                             uint64_t dma, uint64_t bytes)
{
  uintptr_t smmu = mapPhys (UFS_SMMU_BASE, UFS_SMMU_SIZE, keep);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  static IOBufferMemoryDescriptor *table;
  if (!table) {
    table = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone), 8192, 4096);
  }
  uint64_t *entry = table ? static_cast<uint64_t *> (table->getBytesNoCopy ()) : nullptr;
  IOByteCount contiguous = 0;
  uint64_t tablePhys = table ? table->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone) : 0;
  if (contiguous < 8192 || !entry || !tablePhys || (tablePhys & 4095)) {
    panic ("NATIVE_UFS smmu: identity table allocation");
  }
  // Hardware 2026-10-23: a single level-1 page with T0SZ for the 36-bit IDR2.IAS faulted
  // (FSR TF, FSYNR0.PLVL=0): the walk really starts at level 0. Page 0 therefore works as
  // either: entry 0 is a table pointing at page 1 (level 0 reading: 0..512 GiB), entries
  // 1.. are 1 GiB blocks (level 1 reading; DMA never sits in the first GiB). Page 1 holds
  // the 512 level-1 blocks. Block: AttrIndx 0 (write-back), AP=01, inner shareable, AF.
  constexpr uint64_t block = 0x741;
  for (unsigned index = 0; index < 512; index++) {
    entry[index] = index ? ((uint64_t (index) << 30) | block) : ((tablePhys + 4096) | 3);
    entry[512 + index] = (uint64_t (index) << 30) | block;
  }
  cacheClean (entry, 8192);

  unsigned index = 0, bank = 0;
  uint32_t cbar = 0, sctlr = 0;
  {
    Sm8750AppsSmmuGuard smmuGuard (0x55465330u);
    if (!smmuGuard.held) {
      panic ("NATIVE_UFS smmu: apps SMMU lock timeout (owner=%#x)",
             __atomic_load_n (&sm8750_apps_smmu_owner, __ATOMIC_ACQUIRE));
    }
    UfsSmmuPlan plan = planUfsSmmu (stream, dma, bytes, [smmu](unsigned offset) { return read32 (smmu, offset); });
    gRootDiagnostic.smmuId1 = read32 (smmu, 0x24);
    gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
    gRootDiagnostic.smmuSlot = plan.slot;
    if (plan.error) {
      gRootDiagnostic.stage = "SMMU planning";
      gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
      gRootDiagnostic.smr = plan.smr; gRootDiagnostic.s2cr = plan.s2cr;
      rootDiagnosticFailure (plan.error);
      panic ("NATIVE_UFS smmu: %s slot=%u smr=%x s2cr=%x idr0=%x idr1=%x idr2=%x", plan.error, plan.slot, plan.smr, plan.s2cr,
             read32 (smmu, 0x20), gRootDiagnostic.smmuId1, gRootDiagnostic.smmuId2);
    }
    bank = plan.bank;
    index = plan.slot;
    uintptr_t cb = smmu + (plan.pages + bank) * 4096;
    auto readGr = [smmu](unsigned offset) { return read32 (smmu, offset); };
    auto writeGr = [smmu](unsigned offset, uint32_t value) {
      write32 (smmu, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    };
    const char *failure = prepareUfsContext (plan, readGr, writeGr);
    cbar = readGr (0x1000 + 4 * bank);
    sctlr = read32 (cb, 0);
    gRootDiagnostic.cbar = cbar;
    gRootDiagnostic.cba2r = readGr (0x1800 + 4 * bank);
    if (failure) {
      gRootDiagnostic.stage = "SMMU readback";
      gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
      rootDiagnosticFailure (failure);
      panic ("NATIVE_UFS smmu: %s idx=%u bank=%u cba2r=%x", failure, index, bank,
             gRootDiagnostic.cba2r);
    }
    unsigned ias = ufsSmmuAddressBits (read32 (smmu, 0x28) & 15);
    if (ias < 32 || ias > 39) {
      panic ("NATIVE_UFS smmu: identity map needs 32..39-bit input, idr2=%x", read32 (smmu, 0x28));
    }
    auto put = [cb] (unsigned offset, uint32_t value) {
      write32 (cb, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    };
    put (0x0, 0);                                         // SCTLR off while programming
    // TCR2: PASize = IDR2.OAS, SEP = upstream (7). Hardware 2026-10-23: with SEP=0 (sign bit 31)
    // the DMA address 0x8c806a000 was taken as a TTBR1 address and faulted at level 0 (EPD1).
    put (0x10, ((read32 (smmu, 0x28) >> 4) & 7) | (7U << 15));
    put (0x20, static_cast<uint32_t> (tablePhys));        // TTBR0, ASID 0
    put (0x24, static_cast<uint32_t> (tablePhys >> 32));
    put (0x28, 0);
    put (0x2c, 0);
    uint32_t tcr = (64 - ias) | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23);  // T0SZ, WB walks, IS, 4K, EPD1
    put (0x30, tcr);
    put (0x34, 0);
    put (0x38, 0x0444ff);                                 // MAIR0: attr0 WB, attr1 NC, attr2 device
    put (0x3c, 0);
    put (0x58, read32 (cb, 0x58));                        // clear stale FSR
    put (0x618, ~0U);                                       // TLBIALL
    put (0x7f0, ~0U);                                       // TLBSYNC
    for (unsigned loops = 0; (read32 (cb, 0x7f4) & 1) && loops < 100000; loops++) IODelay (1);
    if (read32 (cb, 0x7f4) & 1) panic ("NATIVE_UFS: context TLB sync timeout");
    put (0x0, 0x67);                                      // M | TRE | AFE | CFRE | CFIE, faults terminate
    sctlr = read32 (cb, 0x0);
    if (sctlr != 0x67 || read32 (cb, 0x30) != tcr) {
      panic ("NATIVE_UFS smmu: identity context readback sctlr=%x tcr=%x ttbr0=%x", sctlr, read32 (cb, 0x30), read32 (cb, 0x20));
    }
    gRootDiagnostic.sctlr = sctlr;
    failure = attachUfsStream (plan, stream, readGr, writeGr);
    if (failure) panic ("NATIVE_UFS smmu: %s slot=%u bank=%u", failure, index, bank);
    // Complete the firmware-to-driver translation handoff before restarting UFS.
    writeGr (0x68, ~0U); // TLBIALLNSNH
    writeGr (0x70, ~0U); // sTLBGSYNC (Qualcomm requires a non-WZR write)
    uint64_t deadline;
    clock_interval_to_deadline (100, kMillisecondScale, &deadline);
    while (readGr (0x74) & 1) {
      if (mach_absolute_time () >= deadline) panic ("NATIVE_UFS smmu: global TLB sync timeout");
    }
    gRootDiagnostic.smr = readGr (0x800 + 4 * index);
    gRootDiagnostic.s2cr = readGr (0xc00 + 4 * index);
  }
  IOLog ("NativeUfs: stage-1 active SID=%x slot=%u bank=%u sctlr=%x\n", stream, index, bank, sctlr);
  report[0] = index | (bank << 16);
  report[1] = cbar;
  report[2] = sctlr;
}

}  // namespace nativeufs_internal
