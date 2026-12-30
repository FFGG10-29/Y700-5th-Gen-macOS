// SPDX-License-Identifier: BSD-2-Clause-Patent
// Direct-mode concurrent async I/O, write-back sync, and UNMAP path for NativeRamBlock.
#include "NativeRamBlockInternal.h"

void NativeRamBlock::initDirectStages()
{
  if (!bitmapLock) bitmapLock = IOLockAlloc();
  if (!asyncWaitLock) asyncWaitLock = IOLockAlloc();
  if (!directFinishCall) {
    directFinishCall = thread_call_allocate_with_priority(directDeferredFinishFn, this, THREAD_CALL_PRIORITY_KERNEL);
  }
  directAsyncFree = (1U << kDirectStages) - 1U;
  unsigned bigStages = 0, totalStages = 0;
  for (unsigned k = 0; k < kDirectStages; ++k) {
    DirectStage &st = directStages[k];
    if (st.buf) continue;
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
      kernel_task,
      static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits>(kIOMemoryMapperNone),
      kDirectStageMaxPages * persist::kBlock, 4096);
    if (md) {
      uint8_t *va = static_cast<uint8_t *>(md->getBytesNoCopy());
      IOByteCount contiguous = 0;
      const uint64_t pa = md->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
      if (va && pa && !(pa & 4095) && !(reinterpret_cast<uintptr_t>(va) & 4095) &&
          contiguous >= kDirectStageMaxPages * persist::kBlock) {
        st.buf = va;
        st.pages = kDirectStageMaxPages;
        st.md = md;
        directStageFree |= 1U << k;
        ++bigStages;
        ++totalStages;
        continue;
      }
      md->release();
    }
    if (uint8_t *va = static_cast<uint8_t *>(IOMallocAligned(kDirectStageFallbackPages * persist::kBlock, 4096))) {
      st.buf = va;
      st.pages = kDirectStageFallbackPages;
      st.aligned = true;
      directStageFree |= 1U << k;
      ++totalStages;
    }
  }
  setProperty(kIOMaximumByteCountReadKey, 4ULL * 1024 * 1024, 64);
  setProperty(kIOMaximumByteCountWriteKey, 4ULL * 1024 * 1024, 64);
  setProperty(kIOMaximumBlockCountReadKey, 8192ULL, 64);
  setProperty(kIOMaximumBlockCountWriteKey, 8192ULL, 64);
  directConcurrent = totalStages > 0 && bitmapLock != nullptr && overlayDirty != nullptr && directFinishCall != nullptr;
  IOLog("NativeRamBlock: direct concurrency: %u stages (%u x 1 MiB contiguous), zero-copy async fast path + write-back cache + deferred bitmap on\n",
        totalStages, bigStages);
}

bool NativeRamBlock::hasRangeConflictLocked(bool write, uint64_t firstPage, uint64_t lastPage) const
{
  uint64_t m = activeRangeMask;
  while (m) {
    const unsigned i = static_cast<unsigned>(__builtin_ctzll(m));
    m &= m - 1ULL;
    if ((write || activeRanges[i].write) && firstPage <= activeRanges[i].last && activeRanges[i].first <= lastPage) {
      return true;
    }
  }
  return false;
}

bool NativeRamBlock::beginAllBarriers()
{
  if (!gate) return io.beginBarrier();
  IOLockLock(gate);
  ++directBarrier;
  IOLockUnlock(gate);
  if (!io.beginBarrier()) {
    IOLockLock(gate);
    if (directBarrier) --directBarrier;
    IOLockUnlock(gate);
    return false;
  }
  IOLockLock(gate);
  while (directActive > 0) IOLockSleep(gate, &activeRanges, THREAD_UNINT);
  IOLockUnlock(gate);
  return true;
}

void NativeRamBlock::endAllBarriers()
{
  if (gate) {
    IOLockLock(gate);
    if (directBarrier) --directBarrier;
    IOLockUnlock(gate);
  }
  io.endBarrier();
}

void NativeRamBlock::directDeferredFinishFn(thread_call_param_t param0, thread_call_param_t)
{
  auto *self = static_cast<NativeRamBlock *>(param0);
  for (;;) {
    IOLockLock(self->gate);
    DirectAsyncReq *req = self->directDeferredHead;
    if (!req) {
      self->directDeferredScheduled = false;
      IOLockUnlock(self->gate);
      self->release();
      return;
    }
    self->directDeferredHead = req->nextDeferred;
    req->nextDeferred = nullptr;
    IOLockUnlock(self->gate);
    self->finishDirectAsync(req);
  }
}

void NativeRamBlock::directDeferredPush(DirectAsyncReq *req)
{
  bool schedule = false;
  IOLockLock(gate);
  req->nextDeferred = directDeferredHead;
  directDeferredHead = req;
  if (!directDeferredScheduled) {
    directDeferredScheduled = true;
    retain();
    schedule = true;
  }
  IOLockUnlock(gate);
  if (schedule) thread_call_enter(directFinishCall);
}

void NativeRamBlock::onDirectAsyncSubDone(void *ctx, int ok, bool live)
{
  auto *req = static_cast<DirectAsyncReq *>(ctx);
  if (req->batch.onSubDone(ok, live)) {
    req->self->finishDirectAsync(req);
  }
}

void NativeRamBlock::finishDirectAsync(DirectAsyncReq *req)
{
  const uint64_t cbStart = mach_absolute_time();
  const bool write = req->write;
  const bool live = req->batch.isLive();
  bool failed = req->batch.isFailed();
  const unsigned reqIdx = req->reqIdx;
  const unsigned rangeIdx = req->rangeIdx;
  const uint64_t firstPage = req->firstPage;
  const uint32_t totalPages = req->totalPages;
  const uint64_t bytes = req->bytes;
  const IODirection dir = req->dir;
  IOMemoryDescriptor *buffer = req->buffer;
  IOStorageCompletion completion = req->completion;

  if (live) {
    if (write) __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
    native_data_persist_state = 5;
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
    IOLog("NativeRamBlock: direct %s of %u pages at %llu held: transport quarantined with DMA possibly live\n",
          write ? "write" : "read", totalPages, firstPage);
    IOLockLock(gate);
    activeRangeMask &= ~(1ULL << rangeIdx);
    activeRanges[rangeIdx].used = false;
    directAsyncFree |= 1U << reqIdx;
    if (directActive) --directActive;
    IOLockWakeup(gate, &activeRanges, false);
    IOLockUnlock(gate);
    this->release();
    return;
  }

  if (!failed && write) {
    if (!directMarkPresent(firstPage, totalPages)) failed = true;
  }
  if (failed) {
    if (write) __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
    native_data_persist_state = 5;
    __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
  }
  if (!failed) {
    if (write) {
      __atomic_fetch_add(&native_data_persist_writes, totalPages, __ATOMIC_RELAXED);
      native_data_persist_present = __atomic_load_n(&overlay.present, __ATOMIC_RELAXED);
    } else {
      __atomic_fetch_add(&native_data_persist_loaded, totalPages, __ATOMIC_RELAXED);
    }
  }
  if (write) __atomic_fetch_add(&native_ram_block_writes, 1, __ATOMIC_RELAXED);
  else __atomic_fetch_add(&native_ram_block_reads, 1, __ATOMIC_RELAXED);
  const IOReturn status = failed ? kIOReturnIOError : kIOReturnSuccess;
  const uint64_t actual = failed ? 0 : bytes;
  if (status) __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);

  buffer->complete(dir);

  IOLockLock(gate);
  activeRangeMask &= ~(1ULL << rangeIdx);
  activeRanges[rangeIdx].used = false;
  directAsyncFree |= 1U << reqIdx;
  if (directActive) --directActive;
  IOLockWakeup(gate, &activeRanges, false);
  IOLockUnlock(gate);

  IOStorage::complete(&completion, status, actual);
  buffer->release();
  __atomic_fetch_add(&perfCbTicks, mach_absolute_time() - cbStart, __ATOMIC_RELAXED);
  __atomic_fetch_add(&perfCbCount, 1ULL, __ATOMIC_RELAXED);
  this->release();
}

int NativeRamBlock::trySubmitDirectAsync(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                         const IOStorageCompletion &completion)
{
  if (!direct || !directConcurrent || !gate) return kDirectTryFallback;
  const uint64_t offset = block * 512;
  const uint64_t bytes = count * 512;
  if (((offset | bytes) & 4095ULL) != 0) return kDirectTryFallback;
  const uint64_t firstPage = offset / 4096;
  const uint64_t totalPages64 = bytes / 4096;
  if (!totalPages64 || totalPages64 > static_cast<uint64_t>(kDirectMaxBatchCmds) * kDirectStageMaxPages) {
    return kDirectTryFallback;
  }
  const uint32_t totalPages = static_cast<uint32_t>(totalPages64);
  const bool write = buffer->getDirection() == kIODirectionOut;
  if (write && __atomic_load_n(&directFailed, __ATOMIC_ACQUIRE)) return kDirectTryFallback;
  if (!overlay.active || (write && overlay.readOnly)) return kDirectTryFallback;
  if (!write && !overlay.hasRange(firstPage, totalPages)) return kDirectTryFallback;

  const uint64_t subStart = mach_absolute_time();
  const IODirection dir = write ? kIODirectionOut : kIODirectionIn;
  if (buffer->prepare(dir) != kIOReturnSuccess) return kDirectTryFallback;

  const uint64_t lastPage = firstPage + totalPages - 1;
  unsigned reqIdx = 0, rangeIdx = 0;
  IOLockLock(gate);
  const uint64_t freeMask = ((1ULL << kMaxActiveRanges) - 1ULL) & ~activeRangeMask;
  if (!online || power.held || directBarrier || directFallbackQueued || !directAsyncFree || !freeMask ||
      hasRangeConflictLocked(write, firstPage, lastPage)) {
    IOLockUnlock(gate);
    buffer->complete(dir);
    return kDirectTryFallback;
  }
  reqIdx = static_cast<unsigned>(__builtin_ctz(directAsyncFree));
  directAsyncFree &= ~(1U << reqIdx);
  rangeIdx = static_cast<unsigned>(__builtin_ctzll(freeMask));
  activeRangeMask |= 1ULL << rangeIdx;
  activeRanges[rangeIdx] = { true, write, firstPage, lastPage };
  ++directActive;
  IOLockUnlock(gate);

  const unsigned expectedCmds = (totalPages + kDirectStageMaxPages - 1U) / kDirectStageMaxPages;
  DirectAsyncReq *req = &directAsyncReqs[reqIdx];
  req->self = this;
  req->buffer = buffer;
  req->completion = completion;
  req->dir = dir;
  req->write = write;
  req->reqIdx = reqIdx;
  req->rangeIdx = rangeIdx;
  req->firstPage = firstPage;
  req->totalPages = totalPages;
  req->bytes = bytes;
  req->nextDeferred = nullptr;
  req->batch.init(expectedCmds);

  this->retain();
  buffer->retain();

  const int rc = native_ufs_store_submit_pages_batch_async(
    write ? 1 : 0, 0, persist::pageBlock(overlay.pages, firstPage), totalPages,
    buffer, 0, onDirectAsyncSubDone, req);
  if (rc <= 0) {
    buffer->complete(dir);
    IOLockLock(gate);
    activeRangeMask &= ~(1ULL << rangeIdx);
    activeRanges[rangeIdx].used = false;
    directAsyncFree |= 1U << reqIdx;
    if (directActive) --directActive;
    IOLockWakeup(gate, &activeRanges, false);
    IOLockUnlock(gate);
    buffer->release();
    if (rc == 0) {
      if (write) __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&native_ram_block_failures, 1, __ATOMIC_RELAXED);
      this->release();
      return kDirectTryError;
    }
    this->release();
    return kDirectTryFallback;
  }

  if (expectedCmds > 1U && req->batch.finishMultiSubmit(static_cast<uint32_t>(rc))) {
    directDeferredPush(req);
  }
  __atomic_fetch_add(&perfSubTicks, mach_absolute_time() - subStart, __ATOMIC_RELAXED);
  __atomic_fetch_add(&perfFastCount, 1ULL, __ATOMIC_RELAXED);
  return kDirectTrySubmitted;
}

int NativeRamBlock::tryTakeExtraStage()
{
  IOLockLock(gate);
  int idx = -1;
  if (directStageFree) {
    idx = static_cast<int>(__builtin_ctz(directStageFree));
    directStageFree &= ~(1U << idx);
  }
  IOLockUnlock(gate);
  return idx;
}

void NativeRamBlock::returnExtraStage(unsigned idx)
{
  IOLockLock(gate);
  directStageFree |= 1U << idx;
  IOLockWakeup(gate, &activeRanges, false);
  IOLockUnlock(gate);
}

bool NativeRamBlock::directMarkPresent(uint64_t index, uint32_t count)
{
  if (overlay.hasRange(index, count)) return true;
  IOLockLock(bitmapLock);
  const bool ok = overlay.markRangeDirty(index, count);
  IOLockUnlock(bitmapLock);
  return ok;
}

bool NativeRamBlock::flushDirectStore()
{
  if (!directConcurrent || !bitmapLock) return native_ufs_store_sync() != 0;
  struct SyncOps {
    bool write(uint64_t b, uint32_t n, const void *s) { return native_ufs_store_write_cached(b, n, s) != 0; }
    bool sync() { return native_ufs_store_sync() != 0; }
  } sops;
  IOLockLock(bitmapLock);
  const bool ok = overlay.syncDeferred(sops);
  IOLockUnlock(bitmapLock);
  return ok;
}

IOReturn NativeRamBlock::doSynchronizeCache()
{
  if (!beginAllBarriers()) return kIOReturnNotReady;
  IOLockLock(gate);
  const bool okOnline = online;
  const bool needSync = okOnline && direct && overlay.active && !overlay.readOnly;
  IOLockUnlock(gate);
  IOReturn result = okOnline ? kIOReturnSuccess : kIOReturnNotReady;
  if (needSync) {
    if (!flushDirectStore()) {
      __atomic_store_n(&directFailed, true, __ATOMIC_RELEASE);
      native_data_persist_state = 5;
      __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED);
      result = kIOReturnIOError;
    } else {
      __atomic_fetch_add(&native_data_persist_syncs, 1, __ATOMIC_RELAXED);
    }
  }
  endAllBarriers();
  return result;
}

void NativeRamBlock::storeUnmapOpen()
{
  uint32_t perCommand = 0;
  const char *why = "";
  const uint64_t floor = persist::pageBlock(overlay.pages, 0);
  if (!native_ufs_store_unmap_open(floor, &perCommand, &why)) {
    IOLog("NativeRamBlock: Data unmap off: %s; the disk does not advertise unmap\n", why);
    return;
  }
  if (OSDictionary *features = OSDictionary::withCapacity(1)) {
    features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
    setProperty(kIOStorageFeaturesKey, features);
    features->release();
  }
  storeUnmap = true;
  IOLog("NativeRamBlock: Data unmap on: a freed page's block (window block %llu and up, %u blocks per UFS command) is unmapped on "
        "the medium; the header, the bitmap and the bits are never touched\n", floor, perCommand);
}

void NativeRamBlock::storeUnmapStatus()
{
  const uint64_t now = mach_absolute_time();
  uint64_t shown = __atomic_load_n(&unmapShownAt, __ATOMIC_RELAXED), interval = 0;
  nanoseconds_to_absolutetime(60ULL * NSEC_PER_SEC, &interval);
  if (shown && now - shown < interval) return;
  if (!__atomic_compare_exchange_n(&unmapShownAt, &shown, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
  uint64_t ms = 0;
  absolutetime_to_nanoseconds(__atomic_load_n(&unmapTicks, __ATOMIC_RELAXED), &ms);
  const uint64_t pages = native_data_persist_unmap_pages;
  uint64_t ufsNow[6] = {};
  native_ufs_perf_snapshot(ufsNow);
  const uint64_t fastNow = __atomic_load_n(&perfFastCount, __ATOMIC_RELAXED);
  const uint64_t fbNow = __atomic_load_n(&perfFbCount, __ATOMIC_RELAXED);
  const uint64_t subNow = __atomic_load_n(&perfSubTicks, __ATOMIC_RELAXED);
  const uint64_t cbCntNow = __atomic_load_n(&perfCbCount, __ATOMIC_RELAXED);
  const uint64_t cbTicksNow = __atomic_load_n(&perfCbTicks, __ATOMIC_RELAXED);
  uint64_t szD[4];
  for (unsigned i = 0; i < 4; ++i) {
    const uint64_t v = __atomic_load_n(&perfSz[i], __ATOMIC_RELAXED);
    szD[i] = v - lastPerfSz[i];
    lastPerfSz[i] = v;
  }
  const uint64_t fastD = fastNow - lastPerfFast; lastPerfFast = fastNow;
  const uint64_t fbD = fbNow - lastPerfFb; lastPerfFb = fbNow;
  const uint64_t subD = subNow - lastPerfSubTicks; lastPerfSubTicks = subNow;
  const uint64_t cbCntD = cbCntNow - lastPerfCbCount; lastPerfCbCount = cbCntNow;
  const uint64_t cbTicksD = cbTicksNow - lastPerfCbTicks; lastPerfCbTicks = cbTicksNow;
  uint64_t ufsD[6];
  for (unsigned i = 0; i < 6; ++i) {
    ufsD[i] = ufsNow[i] >= lastUfsPerf[i] ? (ufsNow[i] - lastUfsPerf[i]) : 0;
    lastUfsPerf[i] = ufsNow[i];
  }
  auto ticksToUs = [](uint64_t t) -> uint64_t {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(t, &ns);
    return ns / 1000;
  };
  const uint64_t subUs = fastD ? ticksToUs(subD) / fastD : 0;
  const uint64_t devUs = ufsD[0] ? ticksToUs(ufsD[1]) / ufsD[0] : 0;
  const uint64_t irq2cbUs = ufsD[2] ? ticksToUs(ufsD[3]) / ufsD[2] : 0;
  const uint64_t cbUs = cbCntD ? ticksToUs(cbTicksD) / cbCntD : 0;
  const uint64_t qosMs = ticksToUs(ufsD[5]) / 1000;
  baldur_log::logf("NativeRamBlock: ",
                  "Data unmap: %llu calls, %llu pages (%llu MiB) unmapped on UFS in %llu ms, %llu extents with no whole page "
                  "(or skipped), %llu failed; io fast %llu fb %llu sz %llu/%llu/%llu/%llu sub %llu dev %llu irq2cb %llu cb %llu us qos %llu/%llums",
                  native_data_persist_unmap_calls, pages, pages / 256, ms / 1000000,
                  native_data_persist_unmap_skipped, native_data_persist_unmap_failures,
                  fastD, fbD, szD[0], szD[1], szD[2], szD[3], subUs, devUs, irq2cbUs, cbUs, ufsD[4], qosMs);
}

IOReturn NativeRamBlock::doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount, IOStorageUnmapOptions)
{
  if (!beginAllBarriers()) return kIOReturnNotReady;
  IOReturn result = unmap(extents, extentsCount);
  endAllBarriers();
  if (storeUnmap && result == kIOReturnSuccess) storeUnmapStatus();
  return result;
}

IOReturn NativeRamBlock::unmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount)
{
  if (!extents && extentsCount) return kIOReturnBadArgument;
  IOLockLock(gate);
  if (storeUnmap) {
    while (power.held) { ++powerWaits; IOLockSleep(gate, &power, THREAD_UNINT); }
    if (!online) { IOLockUnlock(gate); return kIOReturnNotReady; }
    const bool usable = !directFailed && overlay.active && !overlay.readOnly;
    const uint64_t t0 = mach_absolute_time();
    for (UInt32 k = 0; k < extentsCount; ++k) {
      DirectRun run;
      if (!usable || !directUnmapRun(capacity, overlay.pages, extents[k].blockStart, extents[k].blockCount, &run)) {
        __atomic_fetch_add(&native_data_persist_unmap_skipped, 1, __ATOMIC_RELAXED);
        continue;
      }
      if (native_ufs_store_unmap(run.block, run.count)) __atomic_fetch_add(&native_data_persist_unmap_pages, run.count, __ATOMIC_RELAXED);
      else __atomic_fetch_add(&native_data_persist_unmap_failures, 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&unmapTicks, mach_absolute_time() - t0, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_data_persist_unmap_calls, 1, __ATOMIC_RELAXED);
    IOLockUnlock(gate);
    return kIOReturnSuccess;
  }
  if (!online || !isBig || direct || !vol.dir) { IOLockUnlock(gate); return kIOReturnUnsupported; }
  struct Give { VolatilePool *pool; void operator()(uint8_t *page) { pool->give(page); } } give = { &pool };
  for (UInt32 k = 0; k < extentsCount; ++k) {
    const uint64_t first = extents[k].blockStart, count = extents[k].blockCount;
    if (first >= capacity || count > capacity - first) continue;
    pool.unmapped += volatileUnmap(vol, first * 512, count * 512, give);
  }
  native_ram_block_volatile_bytes = vol.resident;
  IOLockUnlock(gate);
  return kIOReturnSuccess;
}
