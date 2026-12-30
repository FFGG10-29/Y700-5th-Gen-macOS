// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Sm8750Sensors platform layer: apps SMMU setup, ESP/Addon sensor pack loading, and FastRPC arena mapping.
#include "Sm8750SensorsInternal.h"

namespace sm8750sensors_int {

namespace {

IOMemoryMap *gSmmuMap;
uintptr_t gSmmuVa;
IOBufferMemoryDescriptor *gArenaDesc;
IOBufferMemoryDescriptor *gPtDesc;
uint8_t *gPtVa;
uint64_t gPtPa;
bool gBaldurSmmuUp;
uint32_t gBaldurCb, gBaldurSmr;
IOMemoryMap *gArenaMap;

uint32_t smmuRead(uint32_t off) { return rd32(gSmmuVa + off); }

bool baldurForbiddenCb(uint32_t b, uint32_t ncb)
{
  return b == 0u || b == 3u || b == 7u || b == 8u || b == 78u || b == 79u || b >= ncb;
}

bool mapSmmu()
{
  if (gSmmuVa) return true;
  IODeviceMemory *m = IODeviceMemory::withRange(kSmmu, kSmmuBytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return false;
  gSmmuMap = map;
  gSmmuVa = uintptr_t(map->getVirtualAddress());
  return true;
}

// The sensors PD's stream ids for the context bank: compute-cb@3's 0x1003 (mask 0x80) and 0x1043 (mask 0x20) as exact ids, the first
// required (Pagani's planner does the same for its bank 4).
void streamsOf(uint32_t bank, uint16_t out[4])
{
  const uint16_t base = uint16_t(PS_STREAM_A + bank - PS_CONTEXT_BANK);
  const uint16_t second = uint16_t(PS_STREAM_B + bank - PS_CONTEXT_BANK);
  out[0] = base;
  out[1] = uint16_t(base | PS_STREAM_A_MASK);
  out[2] = second;
  out[3] = uint16_t(second | PS_STREAM_B_MASK);
}

// Read request uses only the existing permanent mapping. It never calls mapSmmu/applySmmu.
int sysctlFaults(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  return sm8750observe::readOnly(req, [](sm8750observe::Text &t) {
    t.add("sens-trace2 version=1 export=smmu start_ms=%llu mapped=%u\n", (unsigned long long)nowMs(), gSmmuVa != 0);
    if (!gSmmuVa) t.add("status=unmapped\n");
    else {uint16_t sids[4]; streamsOf(gArgs.bank, sids); sensorsobserve::faults(t, smmuRead, kSmmuBytes, sids);}
    t.add("end_ms=%llu truncated=%u\n", (unsigned long long)nowMs(), t.truncated);
  });
}

// ------------------------------------------------------------------------------------------------------------ the pack (the ESP)
struct Partition {
  uint32_t lun;
  uint64_t first;
  uint64_t cached;
  uint8_t block[4096];
};

int partitionRead(void *context, uint64_t offset, void *to, size_t length)
{
  Partition *p = static_cast<Partition *>(context);
  uint8_t *out = static_cast<uint8_t *>(to);
  while (length) {
    const uint64_t lba = offset / 4096;
    const size_t within = size_t(offset % 4096);
    if (!within && length >= 4096) {
      const uint32_t n = length / 4096 > 256 ? 256 : uint32_t(length / 4096);
      if (!native_ufs_part_read(p->lun, p->first + lba, n, out)) return -1;
      out += size_t(n) * 4096;
      offset += uint64_t(n) * 4096;
      length -= size_t(n) * 4096;
      continue;
    }
    if (p->cached != lba) {
      p->cached = ~0ull;
      if (!native_ufs_part_read(p->lun, p->first + lba, 1, p->block)) return -1;
      p->cached = lba;
    }
    const size_t take = 4096 - within < length ? 4096 - within : length;
    memcpy(out, p->block + within, take);
    out += take;
    offset += take;
    length -= take;
  }
  return 0;
}

void packOk(const SspPack &table, const char *from)
{
  snprintf(gPackText, sizeof gPackText, "ok: %u entries, %u bytes;%s%s%s%s; from %s", table.count, gPackBytes,
           gPackBits & SL_HAS_REG_CONFIG ? " sns_reg_config" : " NO sns_reg_config", gPackBits & SL_HAS_JSON_LIST ? " json.lst" : " NO json.lst",
           gPackBits & SL_HAS_REGISTRY ? " registry" : " NO registry (stock defaults)", gPackBits & SL_HAS_SOC0 ? " soc0" : " NO soc0", from);
}

// libkern's zlib takes its allocations from the caller: IOMallocData with the size in front.
voidpf zAlloc(voidpf, uInt items, uInt size)
{
  const uint64_t bytes = uint64_t(items) * size;
  if (!bytes || bytes > (16u << 20)) return Z_NULL;
  uint64_t *p = static_cast<uint64_t *>(IOMallocData(size_t(bytes) + 16));
  if (!p) return Z_NULL;
  p[0] = bytes + 16;
  return p + 2;
}
void zFree(voidpf, voidpf address)
{
  if (!address) return;
  uint64_t *p = static_cast<uint64_t *>(address) - 2;
  IOFreeData(p, size_t(p[0]));
}

// One addon entry's zlib stream into out: exactly its size, and the stream's end (tests/addon.c does the same with the host's zlib).
int inflateEntry(const SaEntry &e, uint8_t *out)
{
  z_stream z;
  bzero(&z, sizeof z);
  z.zalloc = zAlloc;
  z.zfree = zFree;
  z.next_in = const_cast<Bytef *>(e.data);
  z.avail_in = uInt(e.compressed);
  z.next_out = out;
  z.avail_out = uInt(e.size);
  if (inflateInit(&z) != Z_OK) return -1;
  const int rc = inflate(&z, Z_FINISH);
  const bool ok = rc == Z_STREAM_END && z.total_out == e.size;
  inflateEnd(&z);
  return ok ? 0 : -1;
}

// The pack a RAM test image carries (SensorsAddon.h; build-ram-images.py's SM8750_SENSOR_PACK): DarwinBoot's addon slot, read where the
// loader put it (the kernel's static memory, as NativeRamBlock reads its RAMDisk). -1 when this boot has none (then the ESP's), else
// SL_* (a carried pack that does not check is not replaced by the ESP's: the test image is wrong, and says so).
int loadPackFromAddon()
{
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  OSData *range = map ? OSDynamicCast(OSData, map->getProperty("GpuAddon")) : nullptr;
  uint64_t pa = 0, bytes = 0;
  if (range && range->getLength() == 16) {
    memcpy(&pa, range->getBytesNoCopy(), 8);
    memcpy(&bytes, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
  }
  OSSafeReleaseNULL(map);
  if (!bytes) return -1;
  if (bytes > SA_MAX_BYTES || pa < gPhysBase || pa - gPhysBase > gPhysSize || bytes > gPhysSize - (pa - gPhysBase)) {
    snprintf(gPackText, sizeof gPackText, "the RAM image's addon (%#llx + %#llx) is outside the kernel's memory", (unsigned long long)pa,
             (unsigned long long)bytes);
    return SL_INVALID;
  }
  const uint8_t *blob = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(vm_offset_t(pa)));
  SaEntry e;
  const int found = blob ? sa_find(blob, bytes, SA_PACK_PATH, &e) : SA_INVALID;
  if (found == SA_NOT_FOUND) {
    note("pack: the RAM image's addon (%llu bytes) carries no %s: the ESP's is read", (unsigned long long)bytes, SA_PACK_PATH);
    return -1;
  }
  if (found != SA_OK) {
    note("pack: the RAM image's addon (%llu bytes) is not a sensor addon (%s): falling back to the ESP", (unsigned long long)bytes, sa_error_name(found));
    return -1;
  }
  if (e.size > SL_MAX_BYTES || e.size < SSP_HEADER) {
    snprintf(gPackText, sizeof gPackText, "%s (the RAM image's, %llu bytes)", sl_error_name(e.size > SL_MAX_BYTES ? SL_TOO_BIG : SL_INVALID),
             (unsigned long long)e.size);
    return e.size > SL_MAX_BYTES ? SL_TOO_BIG : SL_INVALID;
  }
  uint8_t *buf = static_cast<uint8_t *>(IOMallocData(size_t(e.size)));
  if (!buf) return SL_READ;
  SspPack table;
  const int rc = inflateEntry(e, buf) ? SL_INVALID : sl_check(buf, uint32_t(e.size), &table);
  if (rc != SL_OK) {
    IOFreeData(buf, size_t(e.size));
    snprintf(gPackText, sizeof gPackText, "%s (the RAM image's %s)", sl_error_name(rc), SA_PACK_PATH);
    return rc;
  }
  gPack = buf;
  gPackBytes = uint32_t(e.size);
  gPackBits = sl_contents(&table);
  packOk(table, "the RAM image");
  return SL_OK;
}

}  // namespace

uint64_t gArenaIova;
char gSmmuText[200] = "not read";
uint8_t *gPack;
uint32_t gPackBytes, gPackBits;
volatile int32_t gPackState = -1;   // -1 not yet, else SL_*
char gPackText[160] = "not read";
uint8_t *gArena, *gBounce, *gShadow;   // gShadow: the DSP's calls served in normal memory (SensorsRpc.h, SSR_SHADOW_BYTES)
char gArenaText[200] = "none (sm8750-sensors-rpc-pa=0)";

bool isBaldurAdsp()
{
  uint32_t v = 0;
  return PE_parse_boot_argn("baldur-adsp", &v, sizeof v) && v != 0;
}

void registerFaultObserve()
{
  static struct sysctl_oid oid;
  sm8750observe::registerReadOnly(oid, "sm8750_sensors_faults", 0, sysctlFaults);
}

// Level 1: the plan only (every access a load).
void surveySmmu()
{
  if (!mapSmmu()) {strlcpy(gSmmuText, "cannot map the apps SMMU", sizeof gSmmuText); return;}
  uint16_t sids[4];
  streamsOf(gArgs.bank, sids);
  size_t n = 0;
  gSmmuText[0] = 0;
  for (unsigned i = 0; i < 4 && n < sizeof gSmmuText - 1; ++i) {
    const sm8750sensors::SmmuPlan p = sm8750sensors::planSmmuStream(sids[i], kSmmuBytes, smmuRead);
    note("SMMU stream %#x: %s slot %u (smr %08x s2cr %08x) bank %u%s%s%s", sids[i], p.reuse ? "existing entry" : "free", p.slot,
         p.smr, p.s2cr, p.bank, p.keep ? ", already bypasses" : "", p.error ? ": " : "", p.error ? p.error : "");
    n += size_t(snprintf(gSmmuText + n, sizeof gSmmuText - n, "%s%#x %s", i ? ", " : "", sids[i],
                         p.error ? p.error : p.keep ? "bypass already" : p.reuse ? "entry to redirect" : "free"));
  }
}

// Level 2 (the file service's prepare, just before the first attach): the streams through SMMU.
int applySmmu()
{
  if (!gArgs.smmu) {note("SMMU: left alone (sm8750-sensors-smmu=0): the streams must bypass already"); return 0;}
  if (!mapSmmu()) return -12;
  if (isBaldurAdsp()) {
    if (gBaldurSmmuUp) return 0;
    if (!gPtPa || !gPtVa) {note("SMMU (baldur): stage-1 page table not ready"); return -12;}
    Sm8750AppsSmmuGuard guard(0x53454e31u);
    if (!guard.held) return -16;
    auto wr = [](uint32_t off, uint32_t v) { wr32(gSmmuVa + off, v); dsb(); };
    const uint32_t id0 = smmuRead(0x20u), id1 = smmuRead(0x24u);
    const uint32_t nsmr = id0 & 0xffu, ncb = id1 & 0xffu;
    const uint32_t page = (id1 >> 31) ? 0x10000u : 0x1000u;
    const uint32_t npage = 1u << (((id1 >> 28) & 7u) + 1u);
    const uint32_t lim = nsmr < 128u ? nsmr : 128u;
    const uint16_t sidA = uint16_t(PS_STREAM_A + gArgs.bank - PS_CONTEXT_BANK);
    const uint16_t sidB = uint16_t(PS_STREAM_B + gArgs.bank - PS_CONTEXT_BANK);
    const uint32_t want[2] = {
      (1u << 31) | (uint32_t(PS_STREAM_A_MASK) << 16) | sidA,
      (1u << 31) | (uint32_t(PS_STREAM_B_MASK) << 16) | sidB,
    };
    for (uint32_t i = 0; i < lim; ++i) {
      const uint32_t smr = smmuRead(0x800u + 4u * i);
      if (smr >> 31) {
        const uint32_t id = smr & 0x7fffu, mask = (smr >> 16) & 0x7fffu;
        if (((sidA ^ id) & ~mask & 0x7fffu) == 0u || ((sidB ^ id) & ~mask & 0x7fffu) == 0u) {
          note("SMMU (baldur): stream %#x/%#x already matched by SMR[%u]=%08x", sidA, sidB, i, smr);
          snprintf(gSmmuText, sizeof gSmmuText, "baldur conflict SMR[%u]=%08x", i, smr);
          return -16;
        }
      }
    }
    uint32_t bank = 0u;
    for (uint32_t b = 9u; b < ncb && b < 78u; ++b) {
      if (baldurForbiddenCb(b, ncb)) continue;
      const uint64_t cbOff = uint64_t(npage + b) * page;
      if (cbOff + page > kSmmuBytes) continue;
      bool busy = false;
      for (uint32_t i = 0; i < lim; ++i) {
        const uint32_t smr = smmuRead(0x800u + 4u * i), s2cr = smmuRead(0xc00u + 4u * i);
        if ((smr >> 31) && (((s2cr >> 16) & 3u) == 0u) && ((s2cr & 0xffu) == b)) {busy = true; break;}
      }
      if (busy) continue;
      const uint32_t sctlr = smmuRead(uint32_t(cbOff));
      const uint32_t cbar = smmuRead(page + 4u * b);
      const uint32_t fsr = smmuRead(uint32_t(cbOff + 0x58u));
      if ((sctlr & 1u) || (cbar != 0u && cbar != kBaldurFrpcCbar) || (fsr & 0xc00001feu)) continue;
      wr(page + 0x800u + 4u * b, 1u);
      wr(page + 4u * b, kBaldurFrpcCbar);
      if (smmuRead(page + 4u * b) == kBaldurFrpcCbar) {bank = b; break;}
    }
    if (!bank) {
      note("SMMU (baldur): no free writable CB in [9..77] (ncb=%u)", ncb);
      snprintf(gSmmuText, sizeof gSmmuText, "baldur no free CB");
      return -16;
    }
    const uint32_t cbOff = uint32_t(uint64_t(npage + bank) * page);
    wr(cbOff + 0x10u, 2u);   // TCR2: 40-bit PA
    wr(cbOff + 0x20u, uint32_t(gPtPa));
    wr(cbOff + 0x24u, uint32_t(gPtPa >> 32) | (bank << 16));
    wr(cbOff + 0x30u, (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u);
    wr(cbOff + 0x38u, 0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24));
    wr(cbOff + 0x3cu, 0u);
    wr(cbOff + 0x610u, bank);
    wr(cbOff + 0x7f0u, 0u);
    for (unsigned i = 0; i < 1000u && (smmuRead(cbOff + 0x7f4u) & 1u); ++i) IODelay(10);
    const uint32_t staleFsr = smmuRead(cbOff + 0x58u);
    if (staleFsr) wr(cbOff + 0x58u, staleFsr);
    wr(cbOff + 0x00u, (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | 1u);   // SCTLR = 0x1027
    bool paired = false;
    uint32_t smrStart = 0;
    for (uint32_t at = 14u; at + 1u < lim; ++at) {
      const uint32_t f0 = smmuRead(0x800u + 4u * at), f1 = smmuRead(0x800u + 4u * (at + 1u));
      if ((f0 >> 31) || (f1 >> 31)) continue;
      const uint32_t s0 = smmuRead(0xc00u + 4u * at), s1 = smmuRead(0xc00u + 4u * (at + 1u));
      wr(0xc00u + 4u * at, bank);
      wr(0xc00u + 4u * (at + 1u), bank);
      wr(0x800u + 4u * at, want[0]);
      wr(0x800u + 4u * (at + 1u), want[1]);
      if (smmuRead(0x800u + 4u * at) == want[0] && smmuRead(0x800u + 4u * (at + 1u)) == want[1]) {
        smrStart = at;
        paired = true;
        break;
      }
      wr(0x800u + 4u * at, f0);
      wr(0x800u + 4u * (at + 1u), f1);
      wr(0xc00u + 4u * at, s0);
      wr(0xc00u + 4u * (at + 1u), s1);
    }
    if (!paired) {
      wr(cbOff + 0x00u, 0u);
      note("SMMU (baldur): no free SMR pair accepted %08x/%08x", want[0], want[1]);
      snprintf(gSmmuText, sizeof gSmmuText, "baldur no free SMR pair");
      return -16;
    }
    gBaldurCb = bank;
    gBaldurSmr = smrStart;
    gBaldurSmmuUp = true;
    const uint64_t dspBase = (uint64_t(gArgs.bank) << 56) | kBaldurFrpcIova;
    note("SMMU (baldur stage-1): CB%u SMR[%u/%u]=%08x/%08x DSP=%#llx FSR=%#x",
         bank, smrStart, smrStart + 1u, want[0], want[1], (unsigned long long)dspBase, smmuRead(cbOff + 0x58u));
    snprintf(gSmmuText, sizeof gSmmuText, "baldur stage-1 CB%u SMR[%u/%u] %08x/%08x",
             bank, smrStart, smrStart + 1u, want[0], want[1]);
    return 0;
  }
  Sm8750AppsSmmuGuard guard(0x53454e31u);
  if (!guard.held) return -16;
  uint16_t sids[4];
  streamsOf(gArgs.bank, sids);
  int required = -19;
  size_t n = 0;
  for (unsigned i = 0; i < 4; ++i) {
    const sm8750sensors::SmmuPlan p = sm8750sensors::planSmmuStream(sids[i], kSmmuBytes, smmuRead);
    const uint64_t deadline = nowMs() + 100;
    const char *failure = sm8750sensors::applySmmuStream(p, sids[i], smmuRead, [](uint32_t off, uint32_t v) { wr32(gSmmuVa + off, v); dsb(); },
                                                         [deadline] { return nowMs() >= deadline; });
    note("SMMU stream %#x: %s (slot %u bank %u)", sids[i], failure ? failure : p.keep ? "left as it was" : "bypass set", p.slot, p.bank);
    if (n < sizeof gSmmuText - 1)
      n += size_t(snprintf(gSmmuText + n, sizeof gSmmuText - n, "%s%#x %s", i ? ", " : "", sids[i], failure ? failure : p.keep ? "kept" : "bypass"));
    if (n > sizeof gSmmuText - 1) n = sizeof gSmmuText - 1;
    if (!i) required = failure ? -16 : 0;
  }
  return required;
}

void loadPack()
{
  const int carried = loadPackFromAddon();
  if (carried >= 0) {
    note("pack: %s", gPackText);
    __atomic_store_n(&gPackState, carried, __ATOMIC_RELEASE);
    wake(&gRpcEvents, kEvPack);
    return;
  }
  uint32_t lun = 0;
  uint64_t first = 0, blocks = 0;
  // NativeUfs matches the same root device at a higher probe score and starts first, so its bring-up is decided by now.
  if (!native_ufs_part_find(SL_PARTITION, &lun, &first, &blocks)) {
    strlcpy(gPackText, "no ESP partition (\"" SL_PARTITION "\" not in the UFS partition tables, or the UFS host is down)", sizeof gPackText);
    note("pack: %s", gPackText);
    __atomic_store_n(&gPackState, SL_NOT_FOUND, __ATOMIC_RELEASE);
    wake(&gRpcEvents, kEvPack);
    return;
  }
  Partition *part = IOMallocType(Partition);
  FatVolume *volume = IOMallocType(FatVolume);
  int rc = SL_READ;
  if (part && volume) {
    part->lun = lun;
    part->first = first;
    part->cached = ~0ull;
    FatFile f;
    if (fat_mount(volume, blocks * 4096, partitionRead, part)) {
      rc = SL_NOT_FAT;
    } else if (fat_open(volume, SL_PATH, &f) || f.directory) {
      rc = SL_NOT_FOUND;
    } else if (f.size > SL_MAX_BYTES || f.size < SSP_HEADER) {
      rc = f.size > SL_MAX_BYTES ? SL_TOO_BIG : SL_INVALID;
    } else if (!(gPack = static_cast<uint8_t *>(IOMallocData(f.size)))) {
      rc = SL_READ;
    } else {
      SspPack table;
      uint32_t size = 0;
      rc = sl_load(volume, SL_PATH, gPack, f.size, &size, &table);
      if (rc == SL_OK) {
        gPackBytes = size;
        gPackBits = sl_contents(&table);
        packOk(table, "the ESP");
      } else {
        IOFreeData(gPack, f.size);
        gPack = nullptr;
      }
    }
  }
  if (part) IOFreeType(part, Partition);
  if (volume) IOFreeType(volume, FatVolume);
  if (rc != SL_OK) snprintf(gPackText, sizeof gPackText, "%s (%s on the ESP)", sl_error_name(rc), SL_PATH);
  note("pack: %s", gPackText);
  __atomic_store_n(&gPackState, rc, __ATOMIC_RELEASE);
  wake(&gRpcEvents, kEvPack);
}

// The arena: checked against the known owners of low DRAM and XNU's window, mapped write-combined, zeroed with 8-byte stores. The mapping
// takes an alignment fault for an unaligned access on the tablet (s1b, 2026-11-14), as device memory does: SensorsRpc.c touches it only
// through SensorsArena.h's aligned or byte accesses and serves the DSP's calls in normal memory (gShadow).
bool mapArena()
{
  const uint64_t bytes = SSR_ARENA_BYTES;
  if (isBaldurAdsp()) {
    if (gArgs.level < 2) {
      snprintf(gArenaText, sizeof gArenaText, "baldur stage-1 IOVA %#llx + %#llx acceptable, not mapped at level 1",
               (unsigned long long)kBaldurFrpcIova, (unsigned long long)bytes);
      return false;
    }
    gArenaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), bytes, 0x000000ffffffffffULL);
    gPtDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
        kBaldurPtBytes, 0x000000ffffffffffULL);
    gBounce = static_cast<uint8_t *>(IOMallocData(SSR_BOUNCE));
    gShadow = static_cast<uint8_t *>(IOMallocData(SSR_SHADOW_BYTES));
    if (!gArenaDesc || gArenaDesc->prepare() != kIOReturnSuccess ||
        !gPtDesc || gPtDesc->prepare() != kIOReturnSuccess || !gBounce || !gShadow) {
      snprintf(gArenaText, sizeof gArenaText, "baldur stage-1 arena/pt alloc failed");
      return false;
    }
    gArena = static_cast<uint8_t *>(gArenaDesc->getBytesNoCopy());
    gPtVa = static_cast<uint8_t *>(gPtDesc->getBytesNoCopy());
    IOByteCount ptSeg = 0;
    gPtPa = gPtDesc->getPhysicalSegment(0, &ptSeg, kIOMemoryMapperNone);
    if (!gArena || !gPtVa || !gPtPa || ptSeg < kBaldurPtBytes) {
      snprintf(gArenaText, sizeof gArenaText, "baldur stage-1 pt non-contiguous (%llu)", (unsigned long long)ptSeg);
      return false;
    }
    bzero(gPtVa, kBaldurPtBytes);
    bzero(gArena, bytes);
    uint64_t *l1 = reinterpret_cast<uint64_t *>(gPtVa + 0x0000u);
    uint64_t *l2 = reinterpret_cast<uint64_t *>(gPtVa + 0x1000u);
    uint64_t *l3 = reinterpret_cast<uint64_t *>(gPtVa + 0x2000u);
    l1[(kBaldurFrpcIova >> 30) & 0x1ffu] = (gPtPa + 0x1000ULL) | 3ULL;
    const uint32_t l2Base = (kBaldurFrpcIova >> 21) & 0x1ffu;
    for (uint32_t k = 0; k < 4u; ++k)
      l2[l2Base + k] = (gPtPa + 0x2000ULL + uint64_t(k) * 0x1000ULL) | 3ULL;
    for (uint32_t i = 0; i < bytes / 4096u; ++i) {
      IOByteCount seg = 0;
      const uint64_t pa = gArenaDesc->getPhysicalSegment(static_cast<IOByteCount>(i) * 4096u, &seg, kIOMemoryMapperNone);
      if (!pa || seg < 4096u) {
        snprintf(gArenaText, sizeof gArenaText, "baldur stage-1 page %u bad pa=%#llx seg=%llu",
                 i, (unsigned long long)pa, (unsigned long long)seg);
        return false;
      }
      // Page | AF | ISH | RW unpriv | AttrIndx=1 (WB-RWA dma-coherent) | nG | UXN+PXN
      l3[i] = (pa & 0xfffffffff000ULL) | 3ULL | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) |
              (1ULL << 2) | (1ULL << 11) | (3ULL << 53);
    }
    flush_dcache64(reinterpret_cast<addr64_t>(gPtVa), kBaldurPtBytes, 0);
    flush_dcache64(reinterpret_cast<addr64_t>(gArena), bytes, 0);
    dsb();
    gArenaIova = kBaldurFrpcIova;
    snprintf(gArenaText, sizeof gArenaText, "baldur stage-1 IOVA %#llx + %#llx (coherent RAM, pt %#llx)",
             (unsigned long long)gArenaIova, (unsigned long long)bytes, (unsigned long long)gPtPa);
    return true;
  }
  const uint64_t pa = gArgs.rpcPa;
  const char *why = nullptr;
  if (!pa) return false;
  if (ps_arena_check(pa, bytes, &why) == 0 && pa < uint64_t(gPhysBase) + gPhysSize && pa + bytes > uint64_t(gPhysBase)) why = "XNU's memory";
  if (why) {
    snprintf(gArenaText, sizeof gArenaText, "%#llx + %#llx refused: %s", (unsigned long long)pa, (unsigned long long)bytes, why);
    return false;
  }
  const char *which = pa == PS_ARENA_DEFAULT ? "the default, the CDSP carveout's sensors slice" : "named by sm8750-sensors-rpc-pa";
  if (gArgs.level < 2) {
    snprintf(gArenaText, sizeof gArenaText, "%#llx + %#llx (%s) acceptable, not mapped at level 1", (unsigned long long)pa,
             (unsigned long long)bytes, which);
    return false;
  }
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  gArenaMap = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
  if (m) m->release();
  gBounce = static_cast<uint8_t *>(IOMallocData(SSR_BOUNCE));
  gShadow = static_cast<uint8_t *>(IOMallocData(SSR_SHADOW_BYTES));
  if (!gArenaMap || !gBounce || !gShadow) {
    snprintf(gArenaText, sizeof gArenaText, "%#llx + %#llx: cannot map", (unsigned long long)pa, (unsigned long long)bytes);
    return false;
  }
  gArena = reinterpret_cast<uint8_t *>(gArenaMap->getVirtualAddress());
  volatile uint64_t *z = reinterpret_cast<volatile uint64_t *>(gArena);
  for (uint64_t i = 0; i < bytes / 8; ++i) z[i] = 0;
  dsb();
  snprintf(gArenaText, sizeof gArenaText, "%#llx + %#llx (%s) mapped write-combined", (unsigned long long)pa, (unsigned long long)bytes,
           which);
  return true;
}

}  // namespace sm8750sensors_int
