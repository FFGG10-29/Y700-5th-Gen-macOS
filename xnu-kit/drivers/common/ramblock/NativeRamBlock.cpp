// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeRamBlock/NativeRamBlock.cpp
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
#include "NativeRamBlockInternal.h"

extern "C" {
volatile uint32_t native_ram_block_ready = 0;
volatile uint64_t native_ram_block_bytes = 0;
volatile uint64_t native_ram_block_reads = 0;
volatile uint64_t native_ram_block_writes = 0;
volatile uint64_t native_ram_block_failures = 0;
volatile uint64_t native_ram_block_resident_bytes = 0;
volatile uint32_t native_ram_block_sparse = 0;
uint8_t native_ram_block_seed_sha256[32];

volatile uint32_t native_data_persist_state = 0, native_data_persist_header = 9, native_data_persist_gpt = 0xff,
                  native_data_persist_gpt_after = 0xff, native_data_persist_flags = 0, native_data_persist_store_tag = 0;
volatile uint64_t native_data_persist_pages = 0, native_data_persist_loaded = 0, native_data_persist_writes = 0,
                  native_data_persist_syncs = 0, native_data_persist_errors = 0, native_data_persist_first_lba = 0,
                  native_data_persist_present = 0, native_ram_block_volatile_bytes = 0;
volatile uint64_t native_data_persist_unmap_calls = 0, native_data_persist_unmap_pages = 0,
                  native_data_persist_unmap_skipped = 0, native_data_persist_unmap_failures = 0;
}

static_assert(sizeof(BlockIOQueue<NativeRamBlock, 31, false>) > 0, "block-barrier");
OSDefineMetaClassAndStructors(NativeRamBlock, IOBlockStorageDevice)

static void publishWhenBSDMatched(void *argument, wait_result_t)
{
  NativeRamBlock *ram = static_cast<NativeRamBlock *>(argument);
  if (OSDictionary *matching = IOService::resourceMatching(kIOBSDKey)) {
    if (IOService *resources = IOService::waitForMatchingService(matching)) resources->release();
    matching->release();
  }
  ram->publishProject();
  if (native_ufs_store_mode()) {
    if (OSDictionary *matching = IOService::resourceMatching("NativeUfsRoot")) {
      if (IOService *resources = IOService::waitForMatchingService(matching)) resources->release();
      matching->release();
    }
    const char *why = nullptr;
    if (native_ufs_store_result(&why) < 0) ram->storeUnavailable(why ? why : "native-ufs-root=0");
  }
  ram->attachStore();
  ram->joinPower();
  ram->registerService();
  ram->release();
}

bool NativeRamBlock::start(IOService *provider)
{
  if (!IOBlockStorageDevice::start(provider)) return false;
  markInternalStorage(this, "RAM");
  IOLog("NativeRamBlock: RAM window 0x%lx..0x%lx (%lu MiB); DRAM total %llu MiB; max_mem %llu MiB\n", gPhysBase,
        gPhysBase + gPhysSize, gPhysSize >> 20, (unsigned long long)(gDramSize >> 20), (unsigned long long)(max_mem >> 20));
  IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
  if (!map) return false;
  OSData *packed = OSDynamicCast(OSData, map->getProperty("PackedRAMDisk"));
  OSData *range = OSDynamicCast(OSData, map->getProperty("RAMDisk"));
  OSData *addonRange = OSDynamicCast(OSData, map->getProperty("GpuAddon"));
  if (packed && range) { map->release(); return false; }
  if (packed) range = packed;
  bool packedInput = packed != nullptr;
  uint64_t physical = 0, bytes = 0;
  uint64_t addonPhys = 0, addonBytes = 0;
  if (range && range->getLength() == 16) {
    memcpy(&physical, range->getBytesNoCopy(), 8);
    memcpy(&bytes, static_cast<const uint8_t *>(range->getBytesNoCopy()) + 8, 8);
  }
  if (addonRange && addonRange->getLength() == 16) {
    memcpy(&addonPhys, addonRange->getBytesNoCopy(), 8);
    memcpy(&addonBytes, static_cast<const uint8_t *>(addonRange->getBytesNoCopy()) + 8, 8);
  }
  map->release();
  if (!bytes || bytes > 0x80000000 || (physical & 4095) || (!packedInput && (bytes & 4095)) ||
      physical < gPhysBase || bytes > gPhysSize || physical - gPhysBase > gPhysSize - bytes) return false;
  memory = reinterpret_cast<uint8_t *>(ml_static_ptovirt(physical));
  if (!memory || !(gate = IOLockAlloc())) return false;
  const uint8_t *projectImage = nullptr; uint64_t projectBytes = 0;
  if (packedInput) {
    uint64_t span = 0;
    if (!ramPackedSpan(memory, bytes, &span)) return false;
    projectImage = memory + span; projectBytes = bytes - span; bytes = span;
  }
  if (!projectBytes && addonBytes > 4096 && !(addonPhys & 4095) &&
      addonPhys >= gPhysBase && addonBytes <= gPhysSize && addonPhys - gPhysBase <= gPhysSize - addonBytes) {
    const uint8_t *addonPtr = reinterpret_cast<const uint8_t *>(ml_static_ptovirt(addonPhys));
    if (addonPtr && memcmp(addonPtr, "NGPUADD2PROJ_4K\0", 16) == 0) {
      projectImage = addonPtr + 4096;
      projectBytes = addonBytes - 4096;
      IOLog("NativeRamBlock: project image from GpuAddon (%llu bytes)\n", (unsigned long long)projectBytes);
    }
  }
  uint64_t logical = bytes;
  if (packedInput) {
    if (!ramPackedLayout(memory, bytes, &logical)) return false;
    struct ImportOps { uint8_t *allocate() { return static_cast<uint8_t *>(IOMallocZero(4096)); } } ops;
    if (logical > 0x80000000ULL) {
      uint64_t nonzero = 0;
      if (!seedCountNonzero(memory, bytes, &nonzero)) return false;
      big.bytes = logical; big.capacity = nonzero;
      big.index = static_cast<uint64_t *>(IOMallocZero((nonzero ? nonzero : 1) * sizeof(uint64_t)));
      big.page = static_cast<uint8_t **>(IOMallocZero((nonzero ? nonzero : 1) * sizeof(uint8_t *)));
      if (!big.index || !big.page || !seedImportSparse(big, memory, bytes, ops)) return false;
      isBig = true; sparse.bytes = logical;
    } else {
      sparse.bytes = logical;
      sparse.pages = static_cast<uint8_t **>(IOMallocZero((logical / 4096) * sizeof(uint8_t *)));
      if (!ramSparseImport(sparse, memory, bytes, ops)) return false;
    }
  }
  capacity = logical / 512;
  SHA256_CTX context;
  SHA256_Init(&context);
  if (isBig) {
    seedIdentity(big, context, [](SHA256_CTX &c) { SHA256_Init(&c); }, [](SHA256_CTX &c, const void *p, size_t n) { SHA256_Update(&c, p, n); },
                 [](SHA256_CTX &c, uint8_t *out) { SHA256_Final(out, &c); }, seedHash);
    memory = nullptr;
  } else {
    if (sparse.pages) {
      static const uint8_t zero[4096] = {};
      for (uint64_t i = 0; i < logical / 4096; ++i) SHA256_Update(&context, sparse.pages[i] ? sparse.pages[i] : zero, 4096);
      memory = nullptr;
    } else SHA256_Update(&context, memory, bytes);
    SHA256_Final(seedHash, &context);
  }
  memcpy(native_ram_block_seed_sha256, seedHash, 32);
  native_ram_block_bytes = logical;
  native_ram_block_sparse = (sparse.pages || isBig) ? 1 : 0;
  native_ram_block_resident_bytes = isBig ? big.resident : sparse.pages ? sparse.resident : logical;
  if (!io.start(31, "NativeRamBlock.IO")) return false;
  online = true;
  native_ram_block_ready = 1;
  if (projectBytes) projectDisk = prepareProjectDisk(provider, projectImage, projectBytes);
  retain();
  thread_t thread;
  if (kernel_thread_start(publishWhenBSDMatched, this, &thread) != KERN_SUCCESS) {
    dropProject(provider);
    online = false;
    native_ram_block_ready = 0;
    io.stop();
    release();
    return false;
  }
  thread_deallocate(thread);
  return true;
}

IOReturn NativeRamBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
    IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= capacity ||
      count > capacity - block || buffer->getLength() < count * 512 ||
      (buffer->getDirection() != kIODirectionIn && buffer->getDirection() != kIODirectionOut)) return kIOReturnBadArgument;
  const uint64_t bytes = count * 512;
  const unsigned szIdx = bytes <= 4096 ? 0 : bytes <= 131072 ? 1 : bytes <= 1048576 ? 2 : 3;
  __atomic_fetch_add(&perfSz[szIdx], 1ULL, __ATOMIC_RELAXED);

  const int fast = trySubmitDirectAsync(buffer, block, count, *completion);
  if (fast == kDirectTrySubmitted) return kIOReturnSuccess;
  if (fast == kDirectTryError) return kIOReturnIOError;

  __atomic_fetch_add(&perfFbCount, 1ULL, __ATOMIC_RELAXED);
  uint64_t fallbackFlag = 0;
  if (direct && directConcurrent && gate) {
    IOLockLock(gate);
    ++directFallbackQueued;
    IOLockUnlock(gate);
    fallbackFlag = 1;
  }
  const IOReturn r = io.submit(this, buffer, block, count, *completion, fallbackFlag);
  if (r != kIOReturnSuccess && fallbackFlag) {
    IOLockLock(gate);
    if (directFallbackQueued) --directFallbackQueued;
    IOLockUnlock(gate);
  }
  return r;
}

BlockIOResult NativeRamBlock::transfer(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, UInt64 fallbackFlag)
{
  const uint64_t bytes = count * 512;
  const bool write = buffer->getDirection() == kIODirectionOut;
  IOLockLock(gate);
  auto dropFallback = [&]() {
    if (fallbackFlag) {
      if (directFallbackQueued) --directFallbackQueued;
      fallbackFlag = 0;
    }
  };
  while (power.held) { ++powerWaits; IOLockSleep(gate, &power, THREAD_UNINT); }
  if (!online) { dropFallback(); IOLockUnlock(gate); return {kIOReturnNotReady, 0}; }
  if (direct && directConcurrent) {
    const uint64_t offset = block * 512;
    const uint64_t firstPage = offset / 4096;
    const uint64_t lastPage = (offset + bytes - 1) / 4096;
    while (power.held || !directStageFree || hasRangeConflictLocked(write, firstPage, lastPage)) {
      if (power.held) { ++powerWaits; IOLockSleep(gate, &power, THREAD_UNINT); }
      else IOLockSleep(gate, &activeRanges, THREAD_UNINT);
      if (!online) { dropFallback(); IOLockUnlock(gate); return {kIOReturnNotReady, 0}; }
    }
    const uint64_t freeMask = ((1ULL << kMaxActiveRanges) - 1ULL) & ~activeRangeMask;
    const unsigned rangeIdx = static_cast<unsigned>(__builtin_ctzll(freeMask));
    const unsigned stageIdx = static_cast<unsigned>(__builtin_ctz(directStageFree));
    directStageFree &= ~(1U << stageIdx);
    activeRangeMask |= 1ULL << rangeIdx;
    activeRanges[rangeIdx] = { true, write, firstPage, lastPage };
    dropFallback();
    IOLockUnlock(gate);

    bool storeError = false;
    uint64_t actual = 0;
    if (!(write && __atomic_load_n(&directFailed, __ATOMIC_ACQUIRE))) {
      actual = isBig ? directIOConcurrent(big, buffer, write, offset, bytes, stageIdx, &storeError)
                     : directIOConcurrent(sparse, buffer, write, offset, bytes, stageIdx, &storeError);
    }
    if (storeError) {
      if (write) __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
    }
    if (write && actual) {
      __atomic_fetch_add(&native_data_persist_writes, (actual + 4095) / 4096, __ATOMIC_RELAXED);
      native_data_persist_present = __atomic_load_n(&overlay.present, __ATOMIC_RELAXED);
    }
    if (write) __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
    const IOReturn status = actual == bytes ? kIOReturnSuccess : kIOReturnIOError;
    if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);

    IOLockLock(gate);
    activeRangeMask &= ~(1ULL << rangeIdx);
    activeRanges[rangeIdx].used = false;
    directStageFree |= 1U << stageIdx;
    IOLockWakeup(gate, &activeRanges, false);
    IOLockUnlock(gate);
    return {status, actual};
  }
  dropFallback();
  uint64_t actual; bool noMemory = false; IOReturn refused = kIOReturnSuccess;
  if (isBig && !direct && !vol.dir) {
    if (buffer->getDirection() == kIODirectionIn) {
      struct SeedReadOps {
        IOMemoryDescriptor *buffer;
        uint64_t copy(uint64_t at, const void *p, uint64_t n) { return buffer->writeBytes(at, p, n); }
      } rops = {buffer};
      static const uint8_t zero[4096] = {};
      uint64_t done = 0, offset = block * 512;
      while (done < bytes) {
        uint64_t at = offset + done, index = at / 4096, skip = at & 4095, n = 4096 - skip;
        if (n > bytes - done) n = bytes - done;
        const uint8_t *page = big.find(index);
        uint64_t got = rops.copy(done, (page ? page : zero) + skip, n);
        done += got; if (got != n) break;
      }
      __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
      IOReturn early = done == bytes ? kIOReturnSuccess : kIOReturnIOError;
      if (early) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
      IOLockUnlock(gate);
      return {early, done};
    }
    IOLockUnlock(gate); return {kIOReturnNotReady, 0};
  }
  if (isBig && !direct) {
    struct VolatileOps {
      IOMemoryDescriptor *buffer; VolatilePool *pool;
      uint8_t *allocate() { return pool->take(); }
      uint64_t read(uint64_t at, void *p, uint64_t n) { return buffer->readBytes(at, p, n); }
      uint64_t copy(uint64_t at, const void *p, uint64_t n) { return buffer->writeBytes(at, p, n); }
    } vops = {buffer, &pool};
    bool isWrite = buffer->getDirection() == kIODirectionOut;
    if (isWrite) {
      struct AdmitEnv {
        NativeRamBlock *self; uint64_t deadline, offset, length;
        uint64_t need() { return self->online ? volatileNeed(self->vol, offset, length) : 0; }
        void wakeRefill() { IOLockWakeup(self->gate, &self->pool, false); }
        bool sleep() { return IOLockSleepDeadline(self->gate, &self->spareEvent, deadline, THREAD_UNINT) != THREAD_TIMED_OUT; }
      } env = {this, 0, block * 512, bytes};
      clock_interval_to_deadline(kAdmitMs, kMillisecondScale, &env.deadline);
      VolatileAdmit admit = volatileAdmit(pool, env);
      if (admit != VolatileAdmit::Ok) refused = kIOReturnIOError;
      if (!online) { IOLockUnlock(gate); return {kIOReturnNotReady, 0}; }
    }
    actual = refused ? 0 : volatileDiskIO(big, vol, isWrite, block * 512, bytes, vops, vops, noMemory);
    if (noMemory) { refused = kIOReturnIOError; ++pool.refusedNoMemory; }
    if (refused) IOLockWakeup(gate, &pool, false);
    if (isWrite) __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
    native_ram_block_volatile_bytes = vol.resident;
    native_ram_block_resident_bytes = big.resident + pool.heldBytes();
  } else if (sparse.pages || isBig) {
    struct Operations {
      IOMemoryDescriptor *buffer;
      uint8_t *allocate() { return static_cast<uint8_t *>(IOMallocZero(4096)); }
      uint64_t read(uint64_t at, void *p, uint64_t n) { return buffer->readBytes(at, p, n); }
      uint64_t copy(uint64_t at, const void *p, uint64_t n) { return buffer->writeBytes(at, p, n); }
    } ops = {buffer};
    bool isWrite = buffer->getDirection() == kIODirectionOut;
    if (direct) {
      struct BufferOps {
        IOMemoryDescriptor *buffer;
        uint64_t read(uint64_t at, void *p, uint64_t n) { return buffer->readBytes(at, p, n); }
        uint64_t copy(uint64_t at, const void *p, uint64_t n) { return buffer->writeBytes(at, p, n); }
      } bops = {buffer};
      StoreOps store; bool storeError = false;
      if (isWrite && directFailed) actual = 0;
      else actual = isBig ? directDiskIO(big, overlay, store, stage, kStagePages, isWrite, block * 512, bytes, bops, &storeError)
                          : directDiskIO(sparse, overlay, store, stage, kStagePages, isWrite, block * 512, bytes, bops, &storeError);
      if (storeError) {
        if (isWrite) directFailed = true;
        native_data_persist_state = 5; __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      }
      if (isWrite && actual) { __atomic_fetch_add(&native_data_persist_writes, (actual + 4095) / 4096, __ATOMIC_RELAXED); __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED); native_data_persist_present = overlay.present; }
    } else {
      actual = ramSparseIO(sparse, isWrite, block * 512, bytes, ops, noMemory);
    }
    if (!direct && isWrite && actual == bytes && overlay.active && !overlay.readOnly) {
      StoreOps store;
      uint64_t firstPage = block * 512 / 4096, lastPage = (block * 512 + bytes - 1) / 4096;
      for (uint64_t i = firstPage; i <= lastPage && overlay.active;) {
        uint32_t n = 0;
        while (n < kStagePages && i + n <= lastPage && sparse.pages[i + n]) { memcpy(stage + (uint64_t)n * persist::kBlock, sparse.pages[i + n], persist::kBlock); ++n; }
        if (!n || !overlay.writeRun(store, i, n, stage)) { persistFailed(); break; }
        __atomic_fetch_add(&native_data_persist_writes, n, __ATOMIC_RELAXED);
        __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
        native_data_persist_present = overlay.present;
        i += n;
      }
    }
    if (isWrite) __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
    native_ram_block_resident_bytes = isBig ? big.resident : sparse.resident;
  } else if (buffer->getDirection() == kIODirectionIn) {
    actual = buffer->writeBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
  } else {
    actual = buffer->readBytes(0, memory + block * 512, bytes);
    __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
  }
  IOReturn status = refused ? refused : actual == bytes ? kIOReturnSuccess : noMemory ? kIOReturnNoMemory : kIOReturnIOError;
  if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
  IOLockUnlock(gate);
  return {status, actual};
}

void NativeRamBlock::stop(IOService *provider)
{
  if (restartNotifier) { restartNotifier->remove(); restartNotifier = nullptr; }
  if (pmInitialized) { PMstop(); pmInitialized = false; powerJoined = false; }
  if (gate) {
    IOLockLock(gate);
    online = false;
    ++directBarrier;
    if (power.on()) IOLockWakeup(gate, &power, false);
    IOLockWakeup(gate, &activeRanges, false);
    refillStop = true;
    IOLockWakeup(gate, &pool, false);
    IOLockWakeup(gate, &refillStop, false);
    IOLockWakeup(gate, &spareEvent, false);
    IOLockUnlock(gate);
  }
  io.stop();
  IOBlockStorageDevice::stop(provider);
}

void NativeRamBlock::free()
{
  io.destroy();
  if (directFinishCall) { thread_call_free(directFinishCall); directFinishCall = nullptr; }
  for (unsigned k = 0; k < kDirectStages; ++k) {
    if (directStages[k].md) directStages[k].md->release();
    else if (directStages[k].aligned && directStages[k].buf) IOFreeAligned(directStages[k].buf, directStages[k].pages * persist::kBlock);
    directStages[k] = {};
  }
  directStageFree = 0;
  if (bitmapLock) { IOLockFree(bitmapLock); bitmapLock = nullptr; }
  if (asyncWaitLock) { IOLockFree(asyncWaitLock); asyncWaitLock = nullptr; }
  if (overlayDirty) { IOFree(overlayDirty, persist::dirtyBitmapBytes(sparse.bytes / 4096)); overlayDirty = nullptr; }
  if (overlayBits) { IOFree(overlayBits, persist::bitmapBlocks(sparse.bytes / 4096) * persist::kBlock); overlayBits = nullptr; }
  if (stage) { IOFree(stage, kStagePages * persist::kBlock); stage = nullptr; }
  if (pool.chunks) {
    struct Release { void operator()(uint8_t *chunk, uint32_t pages, uint32_t kind) { volatileFreeChunk(chunk, pages, kind); } } release;
    pool.release(release);
    IOFree(pool.chunks, pool.chunkCapacity * sizeof(VolatileChunk));
    pool.chunks = nullptr;
  }
  if (vol.dir) {
    IOFree(vol.dir, VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **));
    vol = {};
  }
  if (isBig) {
    for (uint64_t k = 0; k < big.count; ++k) IOFree(big.page[k], 4096);
    if (big.index) IOFree(big.index, (big.capacity ? big.capacity : 1) * sizeof(uint64_t));
    if (big.page) IOFree(big.page, (big.capacity ? big.capacity : 1) * sizeof(uint8_t *));
    big = {}; isBig = false;
  }
  if (gate) { IOLockFree(gate); gate = nullptr; }
  if (sparse.pages) {
    for (uint64_t i = 0; i < sparse.bytes / 4096; ++i) if (sparse.pages[i]) IOFree(sparse.pages[i], 4096);
    IOFree(sparse.pages, (sparse.bytes / 4096) * sizeof(uint8_t *)); sparse = {};
  }
  IOBlockStorageDevice::free();
}

static int selectVolumeSeed(const char *uuid, dev_t *device, char *path, size_t size,
    uint64_t *seedBase, uint64_t *seedBytes, uint8_t seedDigest[32])
{
  if (!uuid || strlen(uuid) != 36 || !device || !path || size < 6) return 0;
  *device = NODEV;
  path[0] = 0;
  OSDictionary *matching = IOService::serviceMatching("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity(1);
  OSString *wanted = OSString::withCString(uuid);
  if (!matching || !properties || !wanted) {
    OSSafeReleaseNULL(wanted); OSSafeReleaseNULL(properties); OSSafeReleaseNULL(matching);
    return 0;
  }
  bool ready = properties->setObject("UUID", wanted) && matching->setObject("IOPropertyMatch", properties);
  wanted->release(); properties->release();
  OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
  matching->release();
  if (!iterator) return 0;
  bool selected = false;
  unsigned matches = 0;
  dev_t candidate = NODEV;
  char candidatePath[64] = {};
  uint64_t base = 0, bytes = 0; uint8_t hash[32] = {};
  while (OSObject *object = iterator->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, object);
    if (!media) continue;
    if (++matches != 1) { selected = false; break; }
    OSString *identity = OSDynamicCast(OSString, media->getProperty("UUID"));
    OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
    OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
    OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
    if (!identity || strcmp(identity->getCStringNoCopy(), uuid) || !name || !mjr || !mnr ||
        !name->getLength() || name->getLength() >= sizeof(candidatePath) - 6 || name->getLength() >= size - 6 ||
        mjr->unsigned64BitValue() > 255 || mnr->unsigned64BitValue() > 0xffffff) continue;
    unsigned depth = 0;
    for (IOService *provider = media; provider && depth++ < 64; provider = provider->getProvider()) {
      NativeRamBlock *ram = OSDynamicCast(NativeRamBlock, provider);
      if (!ram) continue;
      ram->attachStore();
      if (!ram->seedInfo(&base, &bytes, hash)) continue;
      candidate = static_cast<dev_t>(makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()));
      snprintf(candidatePath, sizeof(candidatePath), "/dev/%s", name->getCStringNoCopy());
      selected = true;
      break;
    }
  }
  iterator->release();
  if (!selected || matches != 1) return 0;
  *device = candidate;
  strlcpy(path, candidatePath, size);
  if (seedBase) *seedBase = base;
  if (seedBytes) *seedBytes = bytes;
  if (seedDigest) memcpy(seedDigest, hash, 32);
  return 1;
}

extern "C" int native_ram_block_volume_device(const char *uuid, dev_t *device, char *path, size_t size)
{
  return selectVolumeSeed(uuid, device, path, size, nullptr, nullptr, nullptr);
}

extern "C" int native_ram_block_volume_seed(const char *uuid, dev_t *device, char *path, size_t size,
    uint64_t *base, uint64_t *bytes, uint8_t digest[32])
{
  if (!base || !bytes || !digest) return 0;
  *base = 0; *bytes = 0; memset(digest, 0, 32);
  return selectVolumeSeed(uuid, device, path, size, base, bytes, digest);
}
