// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Sm8750Video: SM8750/SM8850 Iris video core (H.264/HEVC/VP9 decode, H.264/HEVC encode) for macOS 27, native at EL1.
#include "Sm8750VideoInternal.h"
#define SM8750_SCM_LOCK_KERNEL 1
#include <Sm8750ScmLock.h>
extern "C" {
#include "Sm8750Scm.h"
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_video_stage = 0;
}

namespace sm8750video {
bool managedPage(uint64_t pa) { return pmap_valid_address(pa); }
uint64_t dramEnd() { return gPhysBase + gPhysSize; }
}

namespace sm8750video_internal {

Args gArgs;

namespace {

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}
uint32_t clampArg(const char *name, uint32_t fallback, uint32_t most)
{
  const uint32_t v = bootArg(name, fallback);
  return v > most ? most : v;
}

bool vtBootArgEnabled()
{
  return bootArg("sm8750-video-vt", 0) != 0 || bootArg("baldur-video-vt", 0) != 0;
}

void readArgs()
{
  gArgs.baldur = bootArg("baldur-video", 0);
  const uint32_t sm8750Level = bootArg("sm8750-video", 0);
  gArgs.soc = gArgs.baldur ? SocProfile::Sm8850 : SocProfile::Sm8750;
  gArgs.level = sm8750Level ? sm8750Level : gArgs.baldur;
  gArgs.cc = bootArg("sm8750-video-cc", 1) ? 1 : 0;
  gArgs.smmu = clampArg("sm8750-video-smmu", 2, 2);
  gArgs.carveout = bootArg("sm8750-video-carveout", 0) ? 1 : 0;
  gArgs.delay = clampArg("sm8750-video-delay", 0, 600);
  gArgs.repeat = clampArg("sm8750-video-repeat", 0, 3600);
  gArgs.samples = clampArg("sm8750-video-samples", 3, 100);
  gArgs.cycles = clampArg("sm8750-video-cycles", 1, 1000);
  if (!gArgs.cycles) gArgs.cycles = 1;
  gArgs.holdMs = clampArg("sm8750-video-hold-ms", 50, 60000);
  gArgs.idleMs = clampArg("sm8750-video-idle-ms", kIdleCollapseMs, 600000);
  gArgs.resumes = clampArg("sm8750-video-resumes", gArgs.level == 4 ? 10 : 0, 1000);
  gArgs.unload = bootArg("sm8750-video-unload", gArgs.level == 4 ? 1 : 0) ? 1 : 0;
  gArgs.stop = clampArg("sm8750-video-stop", 0, kStepDone);
  const uint32_t requestedFloor = clampArg("sm8750-video-mmcx-floor", kMmcxDisplayFloor, 0x1000);
  // Until a native display voter exists, V1 must not lower the boot framebuffer's MMCX rail.
  gArgs.mmcxFloor = requestedFloor < kMmcxDisplayFloor ? kMmcxDisplayFloor : requestedFloor;
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 160;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads, gStores;

// ------------------------------------------------------------------------------------------------------ the secure world (V2, V3)
Sm8750Scm gScm;
IOLock *gScmLock;
bool gScmReady;
uint64_t scmNowUs(void *) { return nowUs(); }
void scmSleepUs(void *, uint32_t us)
{
  if (us >= 1000) IOSleep(us / 1000);
  else IODelay(us);
}
SM8750_SCM_KERNEL_LOCK(gScmShared, Sm8750ScmTagVideo, "Sm8750Video");
void scmLock(void *)
{
  IOLockLock(gScmLock);
  sm8750_scm_kernel_take(&gScmShared);
}
void scmUnlock(void *)
{
  sm8750_scm_kernel_give(&gScmShared);
  IOLockUnlock(gScmLock);
}
const Sm8750ScmOps gScmOps = {nullptr, Sm8750ScmSmcInstruction, scmNowUs, scmSleepUs, scmLock, scmUnlock, nullptr, nullptr};
bool scmReady()
{
  if (gScmReady) return true;
  if (!gScmLock && !(gScmLock = IOLockAlloc())) return false;
  Sm8750ScmInit(&gScm, &gScmOps);
  gScm.budget_us = 30u * 1000u * 1000u;   // as Sm8750Power: an image's authentication can take longer than the default second
  gScmReady = true;
  return true;
}
template <typename F>
int secure(const char *what, bool result, F call)
{
  if (!scmReady()) return -1;
  note("smc: %s: calling", what);
  IOSleep(20);
  Sm8750SmcResult r = {};
  const uint64_t t0 = nowUs();
  const Sm8750ScmStatus status = call(&r);
  const bool ok = status == Sm8750ScmOk && (!result || uint32_t(r.x1) == 0);
  note("smc: %s: %s (status %d, x0 %lld, x1 %#llx, %u SMCs: %u interrupted, %u wait-queue, %u busy; %llu us)", what, ok ? "ok" : "FAILED",
       int(status), (long long)r.x0, (unsigned long long)r.x1, r.calls, r.interrupted, r.waitq, r.busy,
       (unsigned long long)(nowUs() - t0));
  return ok ? 0 : 1;
}

}  // namespace

void vnote(const char *fmt, va_list ap)
{
  baldur_log::vlogf("Sm8750Video: ", fmt, ap);
}

void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vnote(fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  sm8750_video_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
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
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

void store(uint64_t pa, uint32_t v)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return;
  }
  ++gStores;
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

void cleanToPoc(const void *start, uint64_t length)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  for (uintptr_t a = uintptr_t(start) & ~(line - 1); a < uintptr_t(start) + length; a += line) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  dsb();
}

// ------------------------------------------------------------------------------------------------------------- KernelHw
bool KernelHw::drv2Take(uint32_t *waits)
{
  const uint32_t held = __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE);
  if (held) sm8750video_internal::note("rsc: the DRV-2 lock is held by %#x; waiting (at most 2 s)", held);
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, kDrv2Tag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      if (n) sm8750video_internal::note("rsc: DRV-2 lock taken after %u waits of 10 us", n);
      return true;
    }
    if (n >= 200000) {
      *waits = n;
      sm8750video_internal::note("rsc: the DRV-2 lock stayed held by %#x for 2 s: nothing voted", __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE));
      return false;
    }
    IODelay(10);
  }
}

void KernelHw::drv2Give()
{
  uint32_t expected = kDrv2Tag;
  __atomic_compare_exchange_n(&sm8750_rpmh_drv2_owner, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

const uint8_t *KernelHw::cmdDb(uint32_t *bytes)
{
  *bytes = uint32_t(kCmdDbBytes);
  if (db) return db;
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
  uint32_t mode = map ? 1u : 0u;
  if (!map && m) {
    map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (map) mode = 2u;
  }
  if (m) m->release();
  if (!map) {
    if (copy) IOFreeData(copy, kCmdDbBytes);
    sm8750video_internal::note("cmd-db: %#llx does not map", (unsigned long long)kCmdDb);
    return nullptr;
  }
  const uintptr_t va = uintptr_t(map->getVirtualAddress());
  for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
    const uint32_t w = rd32(va + i);
    memcpy(copy + i, &w, 4);
  }
  map->release();
  db = copy;
  cmdDbMapMode = mode;
  return db;
}

int KernelHw::fwRead(const uint8_t **bytes, uint64_t *size)
{
  fwRelease();
  *bytes = nullptr;
  *size = 0;
  vfs_context_t ctx = vfs_context_kernel();
  vnode_t file = nullptr;
  const uint32_t waitSec = gArgs.level == 6 ? 0u : 60u;
  if (gArgs.soc == SocProfile::Sm8850) {
    const char *foundPath = nullptr;
    int err = ENOENT;
    for (uint32_t waited = 0;; ++waited) {
      for (const char *candidate : sm8850::kFirmwareFsPaths) {
        err = vnode_lookup(candidate, 0, &file, ctx);
        if (!err) { foundPath = candidate; break; }
      }
      if (!err || (err != ENOENT && err != ENOTDIR) || waited >= waitSec) break;
      IOSleep(1000);
    }
    if (err || !foundPath) {
      sm8750video_internal::note("firmware: vpu40_2v.mbn not found under /Library/Firmware/{BaldurVideo,Sm8750Video,qcom/kaanapali/lenovo/baldur} (errno %d)", err);
      return err ? err : ENOENT;
    }
    if (!vnode_isreg(file)) {
      vnode_put(file);
      sm8750video_internal::note("firmware: %s: not a regular file", foundPath);
      return EINVAL;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    err = vnode_getattr(file, &va, ctx);
    if (err || !VATTR_IS_SUPPORTED(&va, va_data_size) || !va.va_data_size || va.va_data_size > sm8850::kCarveoutBytes) {
      vnode_put(file);
      sm8750video_internal::note("firmware: %s: invalid size %llu (errno %d)", foundPath, (unsigned long long)va.va_data_size, err);
      return err ? err : EINVAL;
    }
    const uint32_t fileBytes = uint32_t(va.va_data_size);
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(fileBytes));
    if (!buf) {
      vnode_put(file);
      return ENOMEM;
    }
    uint32_t off = 0;
    while (off < fileBytes) {
      const int want = int(fileBytes - off);
      int resid = want;
      err = vn_rdwr(UIO_READ, file, reinterpret_cast<caddr_t>(buf + off), want, off_t(off), UIO_SYSSPACE, 0,
                    vfs_context_ucred(ctx), &resid, kernproc);
      if (err) break;
      const int got = want - resid;
      if (got <= 0) { err = EIO; break; }
      off += uint32_t(got);
    }
    vnode_put(file);
    if (err) {
      IOFreeData(buf, fileBytes);
      sm8750video_internal::note("firmware: %s: read failed (errno %d, read %u/%u)", foundPath, err, off, fileBytes);
      return err;
    }
    fwBuf = buf;
    fwSize = fileBytes;
    sm8750video_internal::note("firmware: %s: loaded (%u bytes; verified by TrustZone PAS 9)", foundPath, fwSize);
    *bytes = fwBuf;
    *size = fwSize;
    return 0;
  }
  int err = ENOENT;
  for (uint32_t waited = 0;; ++waited) {
    err = vnode_lookup(kFirmwareFsPath, 0, &file, ctx);
    if (!err || (err != ENOENT && err != ENOTDIR) || waited >= waitSec) break;
    IOSleep(1000);
  }
  if (err) {
    sm8750video_internal::note("firmware: %s: vnode_lookup failed (errno %d)", kFirmwareFsPath, err);
    return err;
  }
  if (!vnode_isreg(file)) {
    vnode_put(file);
    sm8750video_internal::note("firmware: %s: not a regular file", kFirmwareFsPath);
    return EINVAL;
  }
  uint8_t *buf = static_cast<uint8_t *>(IOMallocData(kFirmwareBytes));
  if (!buf) {
    vnode_put(file);
    return ENOMEM;
  }
  uint32_t off = 0;
  while (off < kFirmwareBytes) {
    const int want = int(kFirmwareBytes - off);
    int resid = want;
    err = vn_rdwr(UIO_READ, file, reinterpret_cast<caddr_t>(buf + off), want, off_t(off), UIO_SYSSPACE, 0,
                  vfs_context_ucred(ctx), &resid, kernproc);
    if (err) break;
    const int got = want - resid;
    if (got <= 0) {
      err = EFBIG;
      break;
    }
    off += uint32_t(got);
  }
  if (!err) {
    uint8_t extra = 0;
    int extraResid = 1;
    err = vn_rdwr(UIO_READ, file, reinterpret_cast<caddr_t>(&extra), 1, off_t(kFirmwareBytes), UIO_SYSSPACE, 0,
                  vfs_context_ucred(ctx), &extraResid, kernproc);
    if (!err && extraResid == 0) err = EFBIG;
  }
  vnode_put(file);
  if (err) {
    IOFreeData(buf, kFirmwareBytes);
    sm8750video_internal::note("firmware: %s: read/size failed (errno %d, read %u/%u)", kFirmwareFsPath, err, off, kFirmwareBytes);
    return err;
  }
  uint8_t digest[32];
  sha256(buf, kFirmwareBytes, digest);
  if (!samePin(digest, kFirmwareSha256)) {
    IOFreeData(buf, kFirmwareBytes);
    sm8750video_internal::note("firmware: %s: SHA-256 mismatch", kFirmwareFsPath);
    return EINVAL;
  }
  fwBuf = buf;
  fwSize = kFirmwareBytes;
  sm8750video_internal::note("firmware: %s: ok (%u bytes)", kFirmwareFsPath, fwSize);
  *bytes = fwBuf;
  *size = fwSize;
  return 0;
}

void KernelHw::fwRelease()
{
  if (fwBuf) {
    IOFreeData(fwBuf, fwSize);
    fwBuf = nullptr;
    fwSize = 0;
  }
}

void KernelHw::sha256(const uint8_t *p, uint64_t n, uint8_t out[32])
{
  SHA256_CTX c;
  SHA256_Init(&c);
  SHA256_Update(&c, p, size_t(n));
  SHA256_Final(out, &c);
}

uint8_t *KernelHw::fwMetadata(uint64_t bytes, uint64_t *phys)
{
  fwMetadataFree();
  meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
                                                          bytes, 0x0000000ffffff000ull);
  if (!meta || meta->prepare() != kIOReturnSuccess) {
    if (meta) meta->release();
    meta = nullptr;
    return nullptr;
  }
  *phys = meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
  sm8750video_internal::note("firmware: metadata %llu bytes at %#llx", (unsigned long long)bytes, (unsigned long long)*phys);
  return static_cast<uint8_t *>(meta->getBytesNoCopy());
}

void KernelHw::fwMetadataFree()
{
  if (!meta) return;
  meta->complete();
  meta->release();
  meta = nullptr;
}

volatile uint8_t *KernelHw::carveoutMap(uint64_t pa, uint64_t bytes)
{
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  carveMap = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
  if (m) m->release();
  return carveMap ? reinterpret_cast<volatile uint8_t *>(carveMap->getVirtualAddress()) : nullptr;
}

void KernelHw::carveoutUnmap()
{
  if (carveMap) carveMap->release();
  carveMap = nullptr;
}

void KernelHw::scmHold(bool take)
{
  if (take) {
    const int result = sm8750_scm_kernel_take(&gScmShared);
    if (result == Sm8750ScmLockTakenOver)
      sm8750video_internal::note("secure-call lock: TAKEN OVER before the PAS 9 sequence (the previous holder exceeded its bound)");
  } else {
    sm8750_scm_kernel_give(&gScmShared);
  }
}

int KernelHw::scmPasInit(uint64_t metaPhys)
{
  return secure("PAS init_image(9)", true, [&](Sm8750SmcResult *r) { return Sm8750ScmPasInitImage(&gScm, kPasId, metaPhys, r); });
}

int KernelHw::scmPasMemSetup(uint64_t pa, uint64_t bytes)
{
  return secure("PAS mem_setup(9)", true, [&](Sm8750SmcResult *r) { return Sm8750ScmPasMemSetup(&gScm, kPasId, pa, bytes, r); });
}

int KernelHw::scmPasAuth()
{
  return secure("PAS auth_and_reset(9)", true, [&](Sm8750SmcResult *r) { return Sm8750ScmPasAuthAndReset(&gScm, kPasId, r); });
}

int KernelHw::scmMpVideoVar(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
  const uint64_t args[4] = {a, b, c, d};
  return secure("MP_VIDEO_VAR (0x42000c08)", true, [&](Sm8750SmcResult *r) {
    return Sm8750ScmCall(&gScm, kScmMpVideoVar, SM8750_SCM_ARGS(kScmMpVideoVarArgs, 0, 0, 0, 0), args, r);
  });
}

int KernelHw::scmPasShutdown()
{
  const uint64_t args[4] = {kPasId, 0, 0, 0};
  return secure("PAS shutdown(9)", true, [&](Sm8750SmcResult *r) {
    return Sm8750ScmCall(&gScm, SM8750_SCM_FID(0, Sm8750ScmSvcPil, kScmPilShutdownCmd), SM8750_SCM_ARGS(1, 0, 0, 0, 0), args, r);
  });
}

int KernelHw::scmRemoteState(uint32_t state)
{
  return secure(state ? "SET_REMOTE_STATE(1, 0)" : "SET_REMOTE_STATE(0, 0)", true,
                [&](Sm8750SmcResult *r) { return Sm8750ScmPasSetRemoteState(&gScm, state, 0, r); });
}

void KernelHw::dmaOwners(const char *stageName)
{
  sm8750video_internal::note("V9h boot reservation owners %s ledger %u UC %u tables %u arena %u prepared %u/%u/%u/%u coherent 1",
                             stageName, unsigned(ledgerMem != nullptr), unsigned(ucMem != nullptr), unsigned(tableMem != nullptr),
                             unsigned(arenaMem != nullptr), unsigned(ledgerPrepared), unsigned(ucPrepared),
                             unsigned(tablePrepared), unsigned(arenaPrepared));
}

bool KernelHw::rememberPage(uint64_t pa)
{
  if ((pa & 4095) || !managedPage(pa)) return false;
  const uint64_t n = pa >> 12;
  const unsigned mask = uniqueCapacity - 1;
  unsigned slot = unsigned(n ^ (n >> 15)) & mask;
  for (unsigned i = 0; i < uniqueCapacity; ++i) {
    if (uniquePages[slot] == pa) return false;
    if (!uniquePages[slot]) { uniquePages[slot] = pa; return true; }
    slot = (slot + 1) & mask;
  }
  return false;
}

bool KernelHw::dmaAllocCore(Dma &d)
{
  if (ucMem || tableMem || arenaMem || ledgerMem || d.uc || d.tables || d.arena) return false;
  const uint64_t bytes = (uint64_t(kUcBytes) + 4096 + 0x3fff) & ~0x3fffull;
  const unsigned tablePages = d.session ? vsmmu::kMaxSessionTablePages : vsmmu::kTablePages;
  const uint64_t tableBytes = (tablePages * 4096ull + 16383) & ~16383ull;
  ucMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), bytes, 0x0000000ffffff000ull);
  tableMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
      IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), tableBytes, 0x0000000fffffc000ull);
  if (!ucMem || !tableMem) {
    sm8750video_internal::note("core DMA allocation refused UC %u tables %u", unsigned(ucMem != nullptr), unsigned(tableMem != nullptr));
    dmaFree(d);
    return false;
  }
  ucPrepared = ucMem->prepare() == kIOReturnSuccess;
  tablePrepared = tableMem->prepare() == kIOReturnSuccess;
  if (!ucPrepared || !tablePrepared) {
    dmaFree(d);
    return false;
  }
  uint8_t *cached = static_cast<uint8_t *>(ucMem->getBytesNoCopy());
  d.tables = static_cast<uint64_t *>(tableMem->getBytesNoCopy());
  IOByteCount tableSegment = 0;
  d.tablesPa = tableMem->getPhysicalSegment(0, &tableSegment, kIOMemoryMapperNone);
  bool ok = cached && d.tables && d.tablesPa && tableSegment >= tableBytes;
  if (ok) {
    bzero(cached, bytes);
    bzero(d.tables, tableBytes);
    for (unsigned i = 0; ok && i < vsmmu::kUcPages; ++i) {
      IOByteCount segment = 0;
      d.pages[i] = ucMem->getPhysicalSegment(4096ull * i, &segment, kIOMemoryMapperNone);
      ok = segment >= 4096 && (d.pages[i] & 4095) == 0 && managedPage(d.pages[i]);
    }
    d.scratch = ucMem->getPhysicalSegment(kUcBytes, nullptr, kIOMemoryMapperNone);
    ok = ok && (d.scratch & 4095) == 0 && managedPage(d.scratch);
    for (unsigned i = 0; ok && i < tableBytes / 4096; ++i)
      ok = ((d.tablesPa + 4096ull * i) & 4095) == 0 && managedPage(d.tablesPa + 4096ull * i);
  }
  d.uc = ok ? reinterpret_cast<volatile uint32_t *>(cached) : nullptr;
  if (!ok) {
    dmaFree(d);
    return false;
  }
  tableAllocatedBytes = uint32_t(tableBytes);
  dsb();
  sm8750video_internal::note("dma: core UC %u bytes (%u pages, first %#llx), table %#llx (%llu pages)",
                             kUcBytes, vsmmu::kUcPages, (unsigned long long)d.pages[0],
                             (unsigned long long)d.tablesPa, (unsigned long long)(tableBytes / 4096));
  return true;
}

bool KernelHw::dmaAllocArena(Dma &d, uint32_t arenaBytes)
{
  if (arenaMem || ledgerMem || d.arena || d.arenaPages || !arenaBytes || !d.uc || !d.tablesPa) return false;
  static constexpr uint64_t arenaPhysicalMask = 0x0000000ffffff000ull;
  const unsigned arenaPages = arenaBytes / 4096;
  unsigned cap = 4096;
  const unsigned need = arenaPages + vsmmu::kUcPages + (tableAllocatedBytes / 4096) + 64u;
  while (cap < need * 2u) cap <<= 1;
  uniqueCapacity = cap;
  const uint64_t ledgerBytes = uint64_t(uniqueCapacity + arenaPages) * sizeof(uint64_t);
  ledgerMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), ledgerBytes, arenaPhysicalMask);
  arenaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, IOOptionBits(kIODirectionInOut), arenaBytes, arenaPhysicalMask);
  if (!ledgerMem || !arenaMem) {
    sm8750video_internal::note("V11 arena allocation refused bytes %u metadata %llu owners ledger %u arena %u",
                               arenaBytes, (unsigned long long)ledgerBytes, unsigned(ledgerMem != nullptr), unsigned(arenaMem != nullptr));
    dmaFreeArena(d);
    return false;
  }
  ledgerPrepared = ledgerMem->prepare() == kIOReturnSuccess;
  arenaPrepared = arenaMem->prepare() == kIOReturnSuccess;
  uint64_t *ledger = ledgerPrepared ? static_cast<uint64_t *>(ledgerMem->getBytesNoCopy()) : nullptr;
  uint8_t *arenaCached = arenaPrepared ? static_cast<uint8_t *>(arenaMem->getBytesNoCopy()) : nullptr;
  if (!ledger || !arenaCached) {
    dmaFreeArena(d);
    return false;
  }
  bzero(ledger, ledgerBytes);
  bzero(arenaCached, arenaBytes);
  d.arenaPages = ledger;
  d.arenaBytes = arenaBytes;
  uniquePages = ledger + arenaPages;
  bool ok = true;
  for (unsigned i = 0; ok && i < vsmmu::kUcPages; ++i) ok = rememberPage(d.pages[i]);
  ok = ok && rememberPage(d.scratch);
  for (unsigned i = 0; ok && i < tableAllocatedBytes / 4096; ++i) ok = rememberPage(d.tablesPa + 4096ull * i);
  for (unsigned i = 0; ok && i < arenaPages; ++i) {
    IOByteCount segment = 0;
    d.arenaPages[i] = arenaMem->getPhysicalSegment(4096ull * i, &segment, kIOMemoryMapperNone);
    ok = segment >= 4096 && rememberPage(d.arenaPages[i]);
  }
  d.arena = ok ? reinterpret_cast<volatile uint8_t *>(arenaCached) : nullptr;
  if (!ok || !d.arena) {
    dmaFreeArena(d);
    return false;
  }
  dsb();
  sm8750video_internal::note("V11 session arena allocated %u bytes (%u pages, hash-cap %u)", arenaBytes, arenaPages, uniqueCapacity);
  return true;
}

void KernelHw::dmaFreeArena(Dma &d)
{
  if (arenaMem) { if (arenaPrepared) arenaMem->complete(); arenaMem->release(); }
  if (ledgerMem) { if (ledgerPrepared) ledgerMem->complete(); ledgerMem->release(); }
  arenaMem = ledgerMem = nullptr;
  arenaPrepared = ledgerPrepared = false;
  uniquePages = nullptr; uniqueCapacity = 0;
  d.arenaPages = nullptr; d.arena = nullptr; d.arenaBytes = 0;
}

bool KernelHw::dmaAlloc(Dma &d)
{
  const uint32_t wantArena = d.arenaBytes;
  if (!dmaAllocCore(d)) return false;
  if (d.session && !dmaAllocArena(d, wantArena)) {
    dmaFree(d);
    return false;
  }
  return true;
}

void KernelHw::hashActive(const volatile uint8_t *base, char text[65])
{
  SHA256_CTX ctx; SHA256_Init(&ctx);
  session::activeRows(base, [&](const uint8_t *p, unsigned n) { SHA256_Update(&ctx, p, n); });
  uint8_t hash[32]; SHA256_Final(hash, &ctx); session::hexDigest(hash, text);
}

void KernelHw::dmaFree(Dma &d)
{
  dmaFreeArena(d);
  if (ucMem) { if (ucPrepared) ucMem->complete(); ucMem->release(); }
  if (tableMem) { if (tablePrepared) tableMem->complete(); tableMem->release(); }
  ucMem = tableMem = nullptr;
  ucPrepared = tablePrepared = false;
  tableAllocatedBytes = 0;
  d.uc = nullptr; d.tables = nullptr; d.tablesPa = 0;
}

KernelHw gHw;
Bringup<KernelHw> gBringup(gHw);

IOLock *gNativeLock;
IOLock *gCoreLock;
bool gSystemSleeping;
bool gPmJoined;
stream::Owner gNativeState;
NativeOwner *gNativeOwner;
NativeEncOwner *gNativeEncOwner;
IOService *gVideoService;
session::Observation gPreviousNative;

}  // namespace sm8750video_internal

using namespace sm8750video;
using namespace sm8750video_internal;

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Video : public IOService {
  OSDeclareDefaultStructors(Sm8750Video)
  void run();
  void bringup();
  static void thread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(Sm8750Video, IOService)

IOService *Sm8750Video::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Video::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  gBringup.opt.soc = gArgs.soc;
  gBringup.pst.soc = gArgs.soc;
  gBringup.firmware.soc = gArgs.soc;
  gBringup.votes.rscBase = rscDrv2BaseOf(gArgs.soc);
  if (gArgs.soc == SocProfile::Sm8850) gBringup.firmware.pinBytes = 0;
  if (gArgs.level == 6) {
    gNativeLock = IOLockAlloc();
    gCoreLock = IOLockAlloc();
    if (!gNativeLock || !gCoreLock) {
      if (gCoreLock) { IOLockFree(gCoreLock); gCoreLock = nullptr; }
      if (gNativeLock) { IOLockFree(gNativeLock); gNativeLock = nullptr; }
      return false;
    }
    gVideoService = this;
    gBringup.dma.session = true;
    gBringup.dma.arenaBytes = 0;
    if (!vtBootArgEnabled()) {
      note("V11 boot core reservation skipped: sm8750-video-vt=0, no session can open");
    } else if ((gBringup.dmaHeld = gHw.dmaAllocCore(gBringup.dma))) {
      gHw.dmaOwners("core-ready");
      note("V11 boot core-only DMA ready (no session arena allocated at idle)");
    } else {
      note("V11 boot core reservation failed no-decoders 1");
    }
    note("V6 bounded AVC streaming ready level 6 exclusive credits8 inputs2 RAW-reuse coherent 1");
    note("V6c completion disposition AVC-known NOSHOW40 ancillary-ignored finish-sticky");
    note("V6f first-timeout snapshot armed passive console IORegistry before-cleanup");
    note("V8 bounded AVC High geometry1920x1080 aperture256 Ncap16 scratch4");
    note("V9 HEVC Main/Main10 geometry3840x2160 aperture-layout max768 Ncap10 P010 sync8s candidate-unqualified");
    note("V9e HEVC layout-sized backing round2MiB AVC256 unchanged quarantine-preserved");
    note("V9c native-failure quarantine no-reopen no-cleanup-MMIO owning-task identity");
    note("V9d HEVC admission1080 level120 before-native no4K quarantine-preserved");
  }
  if (vtBootArgEnabled()) {
    const int vt = sm8750_video_vt_attach();
    note("vt attach: sm8750-video-vt=1 result=%d", vt);
  }
  if (gArgs.soc == SocProfile::Sm8850) {
    note("start: baldur-video=%u level=%u cc=%u smmu=%u carveout=%u delay=%u repeat=%u samples=%u (SM8850 Iris 4.0 2-pipe: Iris %#llx, "
         "VIDEO_CC %#llx, SPI %u, streams %#x/%#x/%#x/%#x, carveout %#llx)",
         gArgs.baldur, gArgs.level, gArgs.cc, gArgs.smmu, gArgs.carveout, gArgs.delay, gArgs.repeat, gArgs.samples,
         (unsigned long long)sm8850::kIris, (unsigned long long)sm8850::kVideoCc, kIrisSpi,
         sm8750::kStreams[0], sm8750::kStreams[1], sm8750::kStreams[2], sm8750::kStreams[3],
         (unsigned long long)sm8850::kCarveout);
  } else {
    note("start: sm8750-video=%u cc=%u smmu=%u carveout=%u delay=%u repeat=%u samples=%u (Iris %#llx, VIDEO_CC %#llx, SPI %u, streams "
         "%#x/%#x, carveout %#llx)",
         gArgs.level, gArgs.cc, gArgs.smmu, gArgs.carveout, gArgs.delay, gArgs.repeat, gArgs.samples, (unsigned long long)kIris,
         (unsigned long long)kVideoCc, kIrisSpi, kStreamFirst, kStreamSecond, (unsigned long long)kCarveout);
  }
  if (gArgs.level > 6) note("sm8750-video=%u: the highest level is 6; running the survey only", gArgs.level);
  if (gArgs.level >= 2 && gArgs.level <= 5)
    note("levels 2-4: cycles=%u hold-ms=%u idle-ms=%u resumes=%u unload=%u stop=%u mmcx-floor=%#x", gArgs.cycles, gArgs.holdMs,
         gArgs.idleMs, gArgs.resumes, gArgs.unload, gArgs.stop, gArgs.mmcxFloor);
  if (gArgs.level != 6) note("level 1: loads only, nothing written");
  setProperty("sm8750-video", gArgs.level, 32);
  setProperty("baldur-video-soc", gArgs.soc == SocProfile::Sm8850 ? "sm8850-iris4" : "sm8750-iris35");
  setProperty("baldur-video-pipes", vppPipesOf(gArgs.soc), 32);
  if (gArgs.level == 6) {
    char bootDiag[160];
    snprintf(bootDiag, sizeof bootDiag, "boot-idle soc=%s dmaHeld=%u vt=%u floor=%#x",
             gArgs.soc == SocProfile::Sm8850 ? "sm8850" : "sm8750", unsigned(gBringup.dmaHeld),
             unsigned(vtBootArgEnabled()), gArgs.mmcxFloor);
    setProperty("baldur-video-diag", bootDiag);
  }
  if (gArgs.level == 6) {
    gPmJoined = (sm8750power::join(this) == kIOReturnSuccess);
    note("sleep: PM tree %s", gPmJoined ? "joined" : "failed");
  }
  if (!gArgs.level || gArgs.level == 6) return true;
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750Video::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    return true;
  }
  thread_deallocate(t);
  return true;
}

void Sm8750Video::stop(IOService *provider)
{
  if (gPmJoined) {
    PMstop();
    gPmJoined = false;
  }
  sm8750_video_vt_release_surface_root();
  IOService::stop(provider);
}

IOReturn Sm8750Video::setPowerState(unsigned long state, IOService *)
{
  if (gArgs.level != 6 || !gCoreLock) return sm8750power::kAckNow;
  IOLockLock(gCoreLock);
  if (state == sm8750power::kOff) {
    gSystemSleeping = true;
    int rc = kOk;
    if (gBringup.firstHfi && !gBringup.residentCollapsed && !gBringup.quarantineReason) {
      irisIrqDisable(gBringup);
      rc = gBringup.suspendResident(freeZeroCopyPin);
      if (rc != kOk && !gBringup.residentCollapsed && gBringup.domainPowerReady()) irisIrqEnable();
    }
    note("sleep: kOff resident=%u collapsed=%u zc-active=%u rc=%d", unsigned(gBringup.firstHfi),
         unsigned(gBringup.residentCollapsed), gBringup.extSlots.activeCount(), rc);
  } else {
    gSystemSleeping = false;
    int rc = kOk;
    if ((gNativeOwner || gNativeEncOwner) && gBringup.residentCollapsed) {
      rc = gBringup.resumeResident();
      if (!rc) {
        irisIrqEnable();
        const unsigned opp = (gNativeOwner && gNativeOwner->prepared)
                                 ? gNativeOwner->targetOpp
                                 : ((gNativeEncOwner && gNativeEncOwner->prepared) ? gNativeEncOwner->targetOpp : 0u);
        if (opp) (void)gBringup.setOpp(opp);
      }
      note("sleep: kOn active-session resume rc=%d", rc);
    } else {
      note("sleep: kOn lazy collapsed=%u", unsigned(gBringup.residentCollapsed));
    }
  }
  IOLockUnlock(gCoreLock);
  return sm8750power::kAckNow;
}

void Sm8750Video::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-video");
  static_cast<Sm8750Video *>(self)->run();
}

void Sm8750Video::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  if (gArgs.level == 4 || gArgs.level == 5) {
    note("V3 survey deferred: c5 power precedes Iris MMIO and video TLB maintenance");
    bringup();
    unmapAll();
    return;
  }
  unsigned loads = 0;
  Clocks c;
  stage(1, "GCC video branches (read only)");
  surveyGcc(c, load, &loads, gArgs.soc);
  reportGcc(c);
  stage(2, gArgs.cc ? "VIDEO_CC behind GCC's video AHB (read only)" : "VIDEO_CC skipped (sm8750-video-cc=0)");
  surveyVideoCc(c, load, gArgs.cc, &loads, gArgs.soc);
  if (c.ccRead) reportVideoCc(c);
  note("gate: %s", c.why);
  Core r;
  if (c.controller) {
    stage(3, "the core's controller registers (and the codec's idle words when its domain is on), read only");
    r = surveyCore(c, load, &loads);
  } else {
    stage(3, "the core skipped: its gate is closed");
  }
  reportCore(c, r);
  const CoreState s = coreState(c, r);
  note("core: %s: %s", coreStateName(s), coreVerdict(s));
  SmmuSurvey m;
  if (gArgs.smmu) {
    stage(4, gArgs.soc == SocProfile::Sm8850
                 ? (gArgs.smmu >= 2 ? "SMMU streams 0x1940-0x194f/0x1a20-0x1a21 and their banks (read only)"
                                    : "SMMU streams 0x1940-0x194f/0x1a20-0x1a21 (global pages, read only)")
                 : (gArgs.smmu >= 2 ? "SMMU streams 0x1940-0x194f and their banks (read only)"
                                    : "SMMU streams 0x1940-0x194f (global pages, read only)"));
    Sm8750AppsSmmuGuard guard(kDrv2Tag);
    if (!guard.held) { note("SMMU survey busy"); unmapAll(); return; }
    m = surveySmmu(gArgs.smmu, [](uint32_t off) { return load(kSmmu + off); }, gArgs.soc);
    reportSmmu(m);
  }
  Carveout fw;
  if (gArgs.carveout) {
    stage(5, "the firmware carveout's first words (read only; memory XNU does not own)");
    fw = surveyCarveout(load, &loads, gArgs.soc);
    note("carveout %#llx: %08x %08x %08x %08x %08x %08x %08x %08x: %s", (unsigned long long)carveoutOf(gArgs.soc), fw.words[0],
         fw.words[1], fw.words[2], fw.words[3], fw.words[4], fw.words[5], fw.words[6], fw.words[7], carveoutVerdict(fw));
  }
  char summary[240];
  summarize(c, r, m, summary, sizeof summary);
  setProperty("sm8750-video-survey", summary);
  note("summary: %s", summary);
  for (uint32_t i = 1; gArgs.repeat && i <= gArgs.samples; ++i) {
    IOSleep(gArgs.repeat * 1000);
    unsigned again = 0;
    const Clocks k = surveyClocks(load, gArgs.cc, &again, gArgs.soc);
    note("sample %u (+%u s): gcc ahb %08x axi0 %08x axi1 %08x; mvs0c gdsc %08x mvs0 gdsc %08x pll0 mode %08x mvs0 %08x", i, i * gArgs.repeat,
         k.gccAhb, k.gccAxi0, k.gccAxi1, k.mvs0cGdsc, k.mvs0Gdsc, k.pllMode, k.mvs0);
  }
  stage(6, "done");
  note("done: %llu MMIO loads, %llu stores; %u pages mapped, %u map failures", (unsigned long long)gLoads, (unsigned long long)gStores,
       gPageCount, gMapFailures);
  if (gArgs.level >= 2 && gArgs.level <= 5) bringup();
  unmapAll();   // the register pages only: V3's steady state keeps its UC region and table (KernelHw), and a later level maps again
}

void Sm8750Video::bringup()
{
  Options o;
  o.soc = gArgs.soc;
  o.level = gArgs.level;
  o.cycles = gArgs.cycles;
  o.holdMs = gArgs.holdMs;
  o.idleMs = gArgs.idleMs;
  o.resumes = gArgs.resumes;
  o.unload = gArgs.unload != 0;
  o.stop = int(gArgs.stop);
  o.mmcxFloor = gArgs.mmcxFloor;
  note("level %u: writes start here; every register write is logged the first time it is written", gArgs.level);
  const uint64_t loads0 = gLoads, stores0 = gStores;
  const int rc = gBringup.run(o);
  setProperty("sm8750-video-bringup", gBringup.rep.summary);
  note("bring-up: %s", gBringup.rep.summary);
  note("bring-up %s: %llu MMIO loads, %llu stores (%u distinct writes logged, %u repeats); %u pages mapped, %u map failures; DRV-2 "
       "requests %u",
       rc ? "FAILED" : "done", (unsigned long long)(gLoads - loads0), (unsigned long long)(gStores - stores0), gBringup.log.logged,
       gBringup.log.repeats, gPageCount, gMapFailures, gBringup.votes.requests);
}
