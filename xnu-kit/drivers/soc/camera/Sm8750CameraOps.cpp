// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750CameraInternal.h"
#include "CameraBin.h"
#include <CmdDb.h>
#include <Sm8750MmVotes.h>

using namespace sm8750camera;

namespace {

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 96;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  cam_internal::stackCheck("a register page's mapping");
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}
uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  return rd32(va + uintptr_t(pa & 0xfff));
}
void store(uint64_t pa, uint32_t v)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return;
  }
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

// ------------------------------------------------------------------------------------------------------------------- PMIC pads
uint32_t spmiRd(void *, uint64_t pa) { return load(pa); }
void spmiWr(void *, uint64_t pa, uint32_t v) { store(pa, v); }
bool spmiMap(void *, uint64_t pa) { return pageVa(pa) != 0; }
void spmiDelay(void *, unsigned us) { IODelay(us); }
const sm8850spmi::Io gSpmiIo = {nullptr, spmiMap, spmiRd, spmiWr, spmiDelay};

// ---------------------------------------------------------------------------------------------------------------- cmd-db
uint8_t *gCmdDb;   // a copy, read once (IOMallocData), freed at the end of the run
int cmdDbLookup(const char *name, uint32_t *address)
{
  if (!gCmdDb) {
    cam_internal::stackCheck("cmd-db's mapping");
    uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
    IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) {
      if (copy) IOFreeData(copy, kCmdDbBytes);
      return -12;
    }
    const uintptr_t va = uintptr_t(map->getVirtualAddress());
    for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
      const uint32_t w = rd32(va + i);
      memcpy(copy + i, &w, 4);
    }
    map->release();
    gCmdDb = copy;
  }
  return sm8750_rpmh::cmdDbFind(gCmdDb, kCmdDbBytes, name, address);
}

// ---------------------------------------------------------------------------------------------------------- the lock words
bool lockAcquire(volatile uint32_t *word, uint32_t *waits, unsigned steps)
{
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(word, &expected, cam_internal::kTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      return true;
    }
    if (n >= steps) {
      *waits = n;
      return false;
    }
    IODelay(10);
  }
}
void lockRelease(volatile uint32_t *word)
{
  uint32_t expected = cam_internal::kTag;
  __atomic_compare_exchange_n(word, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// ------------------------------------------------------------------ the shared multimedia votes (Sm8750MmVotes.h): MXC, MMCX, MM1
// This kext is the helper's camera client: CAMCC's domains and MM1 for the camera NoC. The resources from
// the cmd-db copy (the helper's reader), each transaction one sm8750_rpmh_write_batch.
Sm8750MmArc gArc[2];   // mxc.lvl, mmcx.lvl
uint32_t gMm1Addr;
int gMmLookup = 1;    // 1 not looked up, 0 found, negative missing
const char *gMmMissing = "";
int mmLookup()
{
  if (gMmLookup <= 0) return gMmLookup;
  uint32_t any = 0;
  (void)cmdDbLookup("mxc.lvl", &any);   // the copy, made once
  if (!gCmdDb) {
    gMmMissing = "cmd-db";
    return gMmLookup = -12;
  }
  int rc = sm8750_mm_cmd_db_arc(gCmdDb, kCmdDbBytes, "mxc.lvl", &gArc[0]);
  if (rc) gMmMissing = "mxc.lvl";
  if (!rc && (rc = sm8750_mm_cmd_db_arc(gCmdDb, kCmdDbBytes, "mmcx.lvl", &gArc[1]))) gMmMissing = "mmcx.lvl";
  if (!rc && (rc = sm8750_mm_cmd_db(gCmdDb, kCmdDbBytes, "MM1", SM8750_MM_SLAVE_BCM, &gMm1Addr, nullptr, nullptr))) gMmMissing = "MM1";
  if (!rc && (gArc[0].addr == gArc[1].addr || gMm1Addr == gArc[0].addr || gMm1Addr == gArc[1].addr)) {
    rc = -3;
    gMmMissing = "distinct addresses";
  }
  gMmLookup = rc ? rc : 0;
  if (!rc)
    cam_internal::note("votes: mxc.lvl %#x (%u levels, top vlvl %#x), mmcx.lvl %#x (%u levels), MM1 %#x", gArc[0].addr, gArc[0].count,
                       gArc[0].vlvl[gArc[0].count - 1], gArc[1].addr, gArc[1].count, gMm1Addr);
  return gMmLookup;
}
uint32_t mmAddress(void *, unsigned r) { return r == SM8750_MM_MXC ? gArc[0].addr : r == SM8750_MM_MMCX ? gArc[1].addr : r == SM8750_MM_MM1 ? gMm1Addr : 0; }
int mmLevel(void *, unsigned r, uint32_t vlvl, uint32_t *hlvl) { return r < 2 ? sm8750_mm_arc_level(&gArc[r], vlvl, hlvl) : -3; }
int rpmhSend(const sm8750_rpmh_cmd *cmds, unsigned n)
{
  const int rc = sm8750_rpmh_write_batch(0, cmds, n);
  if (rc) cam_internal::note("rpmh: %u command(s) from %#x=%#x: NOT completed (rc %d)", n, cmds[0].addr, cmds[0].data, rc);
  return rc ? -5 : 0;
}
int mmSend(void *, const Sm8750MmCmd *cmds, unsigned n)
{
  sm8750_rpmh_cmd c[3];
  if (!n || n > 3) return -22;
  for (unsigned i = 0; i < n; ++i) c[i] = {cmds[i].addr, cmds[i].data, 1};
  return rpmhSend(c, n);
}
void mmSleep(void *, uint32_t ms) { IOSleep(ms); }
void mmReport(void *, uint32_t event, uint32_t a, uint32_t b)
{
  if (event == Sm8750MmLockWaiting) cam_internal::note("votes: the shared vote lock is held by %#x; waiting", a);
  else if (event == Sm8750MmLockGot) cam_internal::note("votes: the shared vote lock taken after %u ms (from %#x)", b, a);
  else if (event == Sm8750MmLockBusy) cam_internal::note("votes: the shared vote lock stayed held by %#x for %u ms: nothing voted", a, b);
  else if (event == Sm8750MmLockLost) cam_internal::note("votes: the shared vote lock was found held by %#x when given back", a);
}
const Sm8750MmVotesOps gMmOps = {nullptr, mmAddress, mmLevel, mmSend, mmSleep, mmReport};
Sm8750MmVotes gMm;
int mmUpdate(uint32_t mask, const uint32_t need[SM8750_MM_RESOURCES], const char *what)
{
  if (mmLookup()) {
    cam_internal::note("votes: %s: cmd-db lacks %s: nothing voted", what, gMmMissing);
    return -19;
  }
  gMm.words = sm8750_mm_votes;
  gMm.lock = &sm8750_mm_votes_owner;
  gMm.tag = Sm8750MmTagCamera;
  gMm.client = SM8750_MM_CAMERA;
  gMm.floor[SM8750_MM_MMCX] = kCamMmcxFloor;
  gMm.ops = &gMmOps;
  const int rc = sm8750_mm_votes_update(&gMm, mask, need);
  if (mask & (1u << SM8750_MM_MXC))
    cam_internal::note("votes: %s: %s; mxc hlvl %u (vlvl %#x, others %#x), mmcx hlvl %u (vlvl %#x, floor %#x, others %#x); %u command(s) sent", what,
                       rc ? "FAILED" : "ok", gMm.level[SM8750_MM_MXC], gMm.vote[SM8750_MM_MXC], gMm.others[SM8750_MM_MXC], gMm.level[SM8750_MM_MMCX],
                       gMm.vote[SM8750_MM_MMCX], kCamMmcxFloor, gMm.others[SM8750_MM_MMCX], gMm.count);
  else
    cam_internal::note("votes: %s: %s; MM1 %08x (other clients %s it); %u command(s) sent", what, rc ? "FAILED" : "ok", gMm.level[SM8750_MM_MM1],
                       gMm.others[SM8750_MM_MM1] ? "need" : "do not need", gMm.count);
  return rc;
}

}  // namespace

namespace cam_internal {

bool Ops::managed(uint64_t pa, uint64_t bytes)
{
  for (uint64_t offset = 0; offset < bytes; offset += 4096)
    if (!pmap_valid_address(pa + offset)) return false;
  return true;
}

uint32_t Ops::rd(uint64_t pa) { return load(pa); }
void Ops::wr(uint64_t pa, uint32_t v) { store(pa, v); }

void Ops::udelay(unsigned us)
{
  if (us >= 2000) IOSleep((us + 999) / 1000);
  else IODelay(us);
}

void Ops::msleep(unsigned ms) { IOSleep(ms); }

int Ops::vrm(const char *name, const VrmCmd *cmds, unsigned n)
{
  uint32_t base = 0;
  if (cmdDbLookup(name, &base) || !base) {
    cam_internal::note("rpmh: cmd-db has no %s: nothing sent", name);
    return -19;
  }
  sm8750_rpmh_cmd c[3];
  if (!n || n > 3) return -22;
  for (unsigned i = 0; i < n; ++i) c[i] = {base + cmds[i].reg, cmds[i].value, 1};
  const int rc = rpmhSend(c, n);
  cam_internal::note("rpmh: %s (%#x): +%u=%u%s: %s", name, base, cmds[n - 1].reg, cmds[n - 1].value, n > 1 ? " with its mode and voltage" : "",
                     rc ? "FAILED" : "done");
  return rc;
}

// The four PMIC pads (two resets, two MCLK outputs), found once: Sm8850Spmi.h's write gate decides whether they may be driven.
sm8850spmi::Peripheral *Ops::pad(uint16_t ppid)
{
  for (Pad &p : pads)
    if (p.ppid == ppid) return &p.pmic;
  return nullptr;
}

bool Ops::padOpen(uint16_t ppid)
{
  if (pad(ppid)) return true;
  for (Pad &p : pads) {
    if (p.ppid) continue;
    const char *no = p.pmic.open(gSpmiIo, ppid);
    if (!no && p.pmic.type != kPadType) no = "not a GPIO";
    if (!no) no = p.pmic.allowWrites();
    cam_internal::note("spmi: pad %#05x: APID %d owner EE %u type %02x/%02x: %s", ppid, p.pmic.apid, p.pmic.owner, p.pmic.type, p.pmic.subtype,
                       no ? no : "ours");
    if (no) return false;
    p.ppid = ppid;
    return true;
  }
  return false;
}

bool Ops::padRead(uint16_t ppid, uint8_t reg, uint8_t &value)
{
  sm8850spmi::Peripheral *p = pad(ppid);
  return p && p->read(reg, &value, 1);
}

bool Ops::padUpdate(uint16_t ppid, uint8_t reg, uint8_t mask, uint8_t value)
{
  sm8850spmi::Peripheral *p = pad(ppid);
  return p && p->update(reg, mask, value);
}

bool Ops::gccLock(bool take)
{
  if (!take) {
    if (gccHeld) lockRelease(&sm8750_gcc_vote_owner);
    gccHeld = false;
    return true;
  }
  uint32_t waits = 0;
  gccHeld = lockAcquire(&sm8750_gcc_vote_owner, &waits, 5000);
  if (!gccHeld)
    note("GCC vote lock held by %#x for 50 ms: the camera branch is written anyway (no other driver writes it)",
         __atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE));
  return gccHeld;
}

int Ops::mmRails(bool on)
{
  const uint32_t need[SM8750_MM_RESOURCES] = {on ? kCamMxcNeed : 0u, on ? kCamMmcxNeed : 0u, 0u};
  return mmUpdate(1u << SM8750_MM_MXC | 1u << SM8750_MM_MMCX, need, on ? "CAMCC's domains up" : "CAMCC's domains withdrawn");
}

int Ops::mmBus(bool on)
{
  const uint32_t need[SM8750_MM_RESOURCES] = {0u, 0u, on ? SM8750_MM_BCM_ON : 0u};
  return mmUpdate(1u << SM8750_MM_MM1, need, on ? "the camera NoC (MM1) on" : "the camera NoC (MM1) withdrawn");
}

void Ops::step(int n, const char *what)
{
  sm8750_camera_stage = n;
  note("step %d: %s", n, what);
}

void Ops::note(const char *fmt, ...)
{
  stackMark();
  va_list ap;
  va_start(ap, fmt);
  baldur_log::vlogf("Sm8750Camera: ", fmt, ap);
  va_end(ap);
}

// The reserve is taken before the desktop fragments wired memory. This costs
// 32 MiB + 16 KiB for the service's lifetime, not one allocation per app start.
// No MMIO, power or SMMU route is changed here. Failed hardware teardown keeps
// the lease; the existing unsafe-state gate then refuses another start.
bool Ops::reserveDma()
{
  Dma d;
  if (!dmaAlloc(kDmaReserveBytes, d)) return false;
  dmaReserve.install(d);
  cam_internal::note("dma reserve ready bytes=%llu pa=%#llx tables=%#llx alignment=2097152 policy=early-dma-v1",
                     (unsigned long long)d.bytes, (unsigned long long)d.pa, (unsigned long long)d.tablePa);
  return true;
}

// The frame buffer (one physically contiguous range, 2 MiB aligned, below 1 TiB: the write master's reach), a cacheable
// kernel view; the window's two 4 KiB table pages in a 16 KiB contiguous allocation.
bool Ops::dmaAlloc(uint64_t bytes, Dma &d)
{
  d = Dma();
  if (dmaReserve.ready()) {
    const bool ok = dmaReserve.take(bytes, true, d);
    cam_internal::note("dma reserve lease bytes=%llu busy=%u result=%u pa=%#llx", (unsigned long long)bytes,
                       dmaReserve.busy(), ok, (unsigned long long)d.pa);
    return ok;
  }
  stackCheck("the frame buffer's allocation");
  IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, 0x000000ffffe00000ull);
  if (!buf) {
    cam_internal::note("dma: failed step=frame-alloc bytes=%llu alignment=2097152 result=%#x", (unsigned long long)bytes, kIOReturnNoMemory);
    return false;
  }
  const IOReturn prepared = buf->prepare();
  if (prepared != kIOReturnSuccess) {
    cam_internal::note("dma: failed step=frame-prepare bytes=%llu result=%#x", (unsigned long long)bytes, prepared);
    buf->release();
    return false;
  }
  IOByteCount length = 0;
  d.pa = buf->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
  d.bytes = bytes;
  d.cpu = static_cast<uint8_t *>(buf->getBytesNoCopy());
  d.cookie = buf;
  if (!d.pa || length < bytes || !d.cpu || (d.pa & (kIovaBlockBytes - 1)) || d.pa >= kWmAddressLimit ||
      bytes > kWmAddressLimit - d.pa || !managed(d.pa, bytes)) {
    cam_internal::note("dma: failed step=frame-layout pa=%#llx segment=%llu bytes=%llu cpu=%u result=%#x", (unsigned long long)d.pa,
                       (unsigned long long)length, (unsigned long long)bytes, d.cpu != nullptr, kIOReturnBadArgument);
    dmaFree(d);
    return false;
  }
  {
    tableMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), 0x4000, 0x000000fffffff000ull);
    if (!tableMem) {
      cam_internal::note("dma: failed step=table-alloc bytes=16384 result=%#x", kIOReturnNoMemory);
      dmaFree(d);
      return false;
    }
    const IOReturn tablePrepared = tableMem->prepare();
    if (tablePrepared != kIOReturnSuccess) {
      cam_internal::note("dma: failed step=table-prepare result=%#x", tablePrepared);
      tableMem->release();
      tableMem = nullptr;
      dmaFree(d);
      return false;
    }
    IOByteCount tableLength = 0;
    d.tablePa = tableMem->getPhysicalSegment(0, &tableLength, kIOMemoryMapperNone);
    d.tables = static_cast<uint64_t *>(tableMem->getBytesNoCopy());
    if (!d.tablePa || (d.tablePa & 0xfff) || tableLength < 0x4000 || !d.tables || !managed(d.tablePa, 0x4000)) {
      cam_internal::note("dma: failed step=table-layout pa=%#llx segment=%llu cpu=%u result=%#x", (unsigned long long)d.tablePa,
                         (unsigned long long)tableLength, d.tables != nullptr, kIOReturnBadArgument);
      dmaFree(d);
      return false;
    }
  }
  cam_internal::note("dma: frame buffer %llu bytes at %#llx, the window's tables at %#llx", (unsigned long long)bytes, (unsigned long long)d.pa,
                     (unsigned long long)d.tablePa);
  return true;
}

void Ops::dmaFree(Dma &d)
{
  if (dmaReserve.ready()) {
    const uint64_t pa = d.pa;
    const bool ok = dmaReserve.giveBack(d);
    cam_internal::note("dma reserve return pa=%#llx result=%u busy=%u", (unsigned long long)pa, ok, dmaReserve.busy());
    return;   // keep both prepared descriptors; never free a live DMA target
  }
  if (IOBufferMemoryDescriptor *buf = static_cast<IOBufferMemoryDescriptor *>(d.cookie)) {
    buf->complete();
    buf->release();
  }
  if (tableMem) {
    tableMem->complete();
    tableMem->release();
    tableMem = nullptr;
  }
  d = Dma();
}

void Ops::cacheLines(const void *p, uint64_t n)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  for (uintptr_t a = uintptr_t(p) & ~(line - 1); a < uintptr_t(p) + n; a += line) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  dsb();
}

void Ops::cacheClean(const void *p, uint64_t n) { cacheLines(p, n); }        // clean + invalidate to the PoC before the device writes
void Ops::cacheInvalidate(const void *p, uint64_t n) { cacheLines(p, n); }   // and after: the CPU wrote nothing in between

uint64_t Ops::nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

uint64_t Ops::hostTicks() { return mach_absolute_time(); }

bool Ops::liveCancelled()
{
  IOLockLock(gServeLock);
  const bool cancelled = gLiveStop;
  IOLockUnlock(gServeLock);
  return cancelled;
}

// One frame of the sensor, binned 2 x 2 into a free slot of the client's ring.
void Ops::liveFrame(const uint8_t *raw, const SensorFacts &f, uint32_t rawStride, uint32_t exposure, uint32_t gain, uint64_t sequence,
                    uint64_t sof, uint64_t missing)
{
  const uint32_t width = f.width / 2, height = f.height / 2, stride = raw10Stride(width), bytes = stride * height;
  IOLockLock(gServeLock);
  gLiveStatus.dropped += missing;
  gLiveMissed += missing;
  if (gLiveStop) {
    IOLockUnlock(gServeLock);
    return;
  }
  unsigned slot = 0;
  while (slot < kSm8750CameraSlots && gSlotState[slot] != slotFree) ++slot;
  if (slot == kSm8750CameraSlots || bytes > kSm8750CameraSlotBytes) {
    ++gLiveStatus.dropped;
    ++gLiveSlotFull;
    IOLockUnlock(gServeLock);
    return;
  }
  auto *base = static_cast<uint8_t *>(gLiveMemory->getBytesNoCopy());
  gSlotState[slot] = slotWriting;
  IOLockUnlock(gServeLock);
  binRaw10(raw, f.width, f.height, rawStride, base + uint64_t(slot) * kSm8750CameraSlotBytes, stride);
  IOLockLock(gServeLock);
  if (gLiveStop) {
    gSlotState[slot] = slotFree;
  } else {
    gSlots[slot] = {kSm8750CameraLiveVersion, gLiveSensor, slot, width, height, stride, f.bayer, kRawBlack,
                    exposure, gain, f.gUnit, bytes, sequence, sof, gLiveStatus.dropped};
    // Unlock publishes both the metadata and completed payload. Wait acquires
    // the same lock before granting a lease.
    gSlotState[slot] = slotReady;
    gLiveStatus.state = kSm8750CameraStreaming;
    if (++gLiveStatus.produced == 1)
      cam_internal::note("abi2 first RAW sensor=%u seq=%llu sof=%llu %ux%u", gLiveSensor, (unsigned long long)sequence, (unsigned long long)sof,
                         width, height);
    IOLockWakeup(gServeLock, &gLiveStatus, false);
  }
  IOLockUnlock(gServeLock);
}

}  // namespace cam_internal
