// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal shared declarations for NativeRamBlock split translation units.
#pragma once

#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <LogLine.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IOBSD.h>

#include "../block-io/DiskIdentity.h"
#include <sys/param.h>
#include <libkern/crypto/sha2.h>
#include <mach/machine.h>
#include <machine/machine_routines.h>
#include <mach/vm_param.h>
#include <vm/vm_kern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <libkern/libkern.h>
#include "SparseDisk.h"
#include "PersistOverlay.h"
#include "DirectDisk.h"
#include "DirectConcurrent.h"
#include "DirectUnmap.h"
#include "VolatileDisk.h"
#include "VolatilePool.h"
#include "ProjectDisk.h"
#include <IOKit/storage/IOStorage.h>
#include "PowerHold.h"
#include "../block-io/BlockIOQueue.h"
#include <Sm8750PowerContract.h>

extern "C" {
extern unsigned long gPhysBase, gPhysSize;
extern uint64_t gDramBase, gDramSize;
extern uint64_t vm_global_user_wire_limit;
int native_ram_block_volume_device(const char *, dev_t *, char *, size_t);
extern volatile uint32_t native_ram_block_ready;
extern volatile uint64_t native_ram_block_bytes;
extern volatile uint64_t native_ram_block_reads;
extern volatile uint64_t native_ram_block_writes;
extern volatile uint64_t native_ram_block_failures;
extern volatile uint64_t native_ram_block_resident_bytes;
extern volatile uint32_t native_ram_block_sparse;
extern uint8_t native_ram_block_seed_sha256[32];

unsigned native_ufs_store_mode(void);
int native_ufs_store_open(uint64_t, uint64_t *, const char **);
int native_ufs_store_header(void *, uint64_t *);
int native_ufs_store_read(uint64_t, uint32_t, void *);
int native_ufs_store_write(uint64_t, uint32_t, const void *);
int native_ufs_store_write_cached(uint64_t, uint32_t, const void *);
int native_ufs_store_read_async(uint64_t, uint32_t, void *, void (*)(void *, int, bool), void *);
int native_ufs_store_write_async(uint64_t, uint32_t, const void *, int, void (*)(void *, int, bool), void *);
int native_ufs_store_submit_pages_batch_async(int, int, uint64_t, uint32_t, void *, uint64_t,
                                              void (*)(void *, int, bool), void *);
void native_ufs_perf_snapshot(uint64_t out[6]);
int native_ufs_store_sync(void);
unsigned native_ufs_store_gpt_check(void);
int native_ufs_store_unmap_open(uint64_t, uint32_t *, const char **);
int native_ufs_store_unmap(uint64_t, uint64_t);
IOService *native_ufs_power_parent(void);
void native_ufs_power_veto(const char *who);
IONotifier *native_ufs_restart_notifier(IOService *disk);
void native_ufs_restart_after_sync(bool synced);
int native_ufs_store_result(const char **why);

extern volatile uint32_t native_data_persist_state, native_data_persist_header, native_data_persist_gpt,
                         native_data_persist_gpt_after, native_data_persist_flags, native_data_persist_store_tag;
extern volatile uint64_t native_data_persist_pages, native_data_persist_loaded, native_data_persist_writes,
                         native_data_persist_syncs, native_data_persist_errors, native_data_persist_first_lba,
                         native_data_persist_present, native_ram_block_volatile_bytes;
extern volatile uint64_t native_data_persist_unmap_calls, native_data_persist_unmap_pages,
                         native_data_persist_unmap_skipped, native_data_persist_unmap_failures;
}

extern volatile uint64_t native_project_disk_bytes;
extern volatile uint64_t native_project_disk_reads;

IOService *prepareProjectDisk(IOService *provider, const uint8_t *image, uint64_t bytes);

class NativeRamBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(NativeRamBlock)
  BlockIOQueue<NativeRamBlock, 31, false> io = {};
  IOLock *gate = nullptr;
  IOLock *bitmapLock = nullptr;
  IOLock *asyncWaitLock = nullptr;
  static constexpr unsigned kDirectStages = 31;
  static constexpr unsigned kMaxActiveRanges = kDirectStages * 2;
  static constexpr uint32_t kDirectStageMaxPages = 256;
  static constexpr uint32_t kDirectStageFallbackPages = 64;
  struct DirectStage {
    uint8_t *buf = nullptr;
    uint32_t pages = 0;
    IOBufferMemoryDescriptor *md = nullptr;
    bool aligned = false;
  };
  DirectStage directStages[kDirectStages];
  uint32_t directStageFree = 0;
  bool directConcurrent = false;
  struct ActiveRange {
    bool used = false;
    bool write = false;
    uint64_t first = 0, last = 0;
  };
  ActiveRange activeRanges[kMaxActiveRanges];
  uint64_t activeRangeMask = 0;
  enum : int { kDirectTryFallback = 0, kDirectTrySubmitted = 1, kDirectTryError = -1 };
  struct DirectAsyncReq {
    NativeRamBlock *self = nullptr;
    IOMemoryDescriptor *buffer = nullptr;
    IOStorageCompletion completion = {};
    IODirection dir = kIODirectionNone;
    bool write = false;
    unsigned reqIdx = 0;
    unsigned rangeIdx = 0;
    uint64_t firstPage = 0;
    uint32_t totalPages = 0;
    uint64_t bytes = 0;
    DirectAsyncBatch batch = {};
    DirectAsyncReq *nextDeferred = nullptr;
  };
  DirectAsyncReq directAsyncReqs[kDirectStages];
  uint32_t directAsyncFree = 0;
  unsigned directBarrier = 0;
  unsigned directActive = 0;
  unsigned directFallbackQueued = 0;
  thread_call_t directFinishCall = nullptr;
  DirectAsyncReq *directDeferredHead = nullptr;
  bool directDeferredScheduled = false;
  uint64_t perfFastCount = 0, perfFbCount = 0, perfSubTicks = 0, perfCbCount = 0, perfCbTicks = 0;
  uint64_t perfSz[4] = {};
  uint64_t lastPerfFast = 0, lastPerfFb = 0, lastPerfSubTicks = 0, lastPerfCbCount = 0, lastPerfCbTicks = 0;
  uint64_t lastPerfSz[4] = {};
  uint64_t lastUfsPerf[6] = {};
  uint8_t *memory = nullptr;
  uint64_t capacity = 0;
  bool online = false;
  RamSparseDisk sparse = {};
  SeedDisk big = {};
  bool isBig = false;
  VolatileDisk vol = {};
  VolatilePool pool;
  bool refillStop = false;
  uint8_t spareEvent = 0;
  uint64_t statusShown = ~0ULL, refusalsShown = 0, statusAt = 0, refillStartedAt = 0;
  bool reserveShown = false;
  static constexpr uint32_t kAdmitMs = 10000;
  static uint64_t volatileBudgetPages(uint64_t diskBytes) {
    const uint64_t disk = diskBytes / 4096 + VolatileDisk::entries(diskBytes), wireable = vm_global_user_wire_limit / 4096;
    return disk < wireable ? disk : wireable;
  }
  static uint64_t volatileReservePages(uint64_t budget) {
    uint64_t pages = gPhysSize / 6 / 4096;
    if (pages > 524288) pages = 524288;
    return pages < budget ? pages : budget;
  }
  static constexpr uint32_t kChunkKinds = 3;
  static uint8_t *volatileAllocChunk(uint32_t pages, uint32_t kind) {
    const vm_size_t bytes = (vm_size_t) pages * 4096;
    if (kind == 0) return static_cast<uint8_t *>(IOMallocData(bytes));
    if (kind == 1) return static_cast<uint8_t *>(IOMallocAligned(bytes, 4096));
    return static_cast<uint8_t *>(IOMalloc(bytes));
  }
  static void volatileFreeChunk(uint8_t *chunk, uint32_t pages, uint32_t kind) {
    const vm_size_t bytes = (vm_size_t) pages * 4096;
    if (kind == 0) IOFreeData(chunk, bytes);
    else if (kind == 1) IOFreeAligned(chunk, bytes);
    else IOFree(chunk, bytes);
  }
  static void volatileRefillThread(void *argument, wait_result_t);
  void volatileStatus(bool always);
  void volatileReserveShown();
  uint8_t seedHash[32] = {};
  persist::Overlay overlay;
  uint8_t *overlayBits = nullptr, *overlayDirty = nullptr, *stage = nullptr;
  static constexpr uint32_t kStagePages = 32;
  bool storeAttached = false;
  DataPowerHold power;
  IONotifier *restartNotifier = nullptr;
  bool pmInitialized = false, powerJoined = false, powerSeenOn = false;
  uint64_t powerWaits = 0;
  bool direct = false, directFailed = false;
  bool storeUnmap = false;
  uint64_t unmapTicks = 0, unmapShownAt = 0;

  void initDirectStages();
  bool hasRangeConflictLocked(bool write, uint64_t firstPage, uint64_t lastPage) const;
  bool beginAllBarriers();
  void endAllBarriers();
  static void directDeferredFinishFn(thread_call_param_t param0, thread_call_param_t);
  void directDeferredPush(DirectAsyncReq *req);
  static void onDirectAsyncSubDone(void *ctx, int ok, bool live);
  void finishDirectAsync(DirectAsyncReq *req);
  int trySubmitDirectAsync(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                           const IOStorageCompletion &completion);
  int tryTakeExtraStage();
  void returnExtraStage(unsigned idx);
  bool directMarkPresent(uint64_t index, uint32_t count);
  bool flushDirectStore();

  template<class Seed>
  uint64_t directIOConcurrent(const Seed &seed, IOMemoryDescriptor *buffer, bool write, uint64_t offset,
                              uint64_t length, unsigned primaryStage, bool *storeError) {
    struct Env {
      NativeRamBlock *self;
      IOMemoryDescriptor *buffer;
      uint8_t *stageBuf(unsigned idx) { return self->directStages[idx].buf; }
      uint32_t stagePages(unsigned idx) { return self->directStages[idx].pages; }
      int tryTakeExtraStage() { return self->tryTakeExtraStage(); }
      void returnExtraStage(unsigned idx) { self->returnExtraStage(idx); }
      uint64_t readBuf(uint64_t off, void *dst, uint64_t len) { return buffer->readBytes(off, dst, len); }
      uint64_t writeBuf(uint64_t off, const void *src, uint64_t len) { return buffer->writeBytes(off, src, len); }
      bool readSync(uint64_t blk, uint32_t pages, void *dst) { return native_ufs_store_read(blk, pages, dst) != 0; }
      bool writeSync(uint64_t blk, uint32_t pages, const void *src) { return native_ufs_store_write_cached(blk, pages, src) != 0; }
      bool markPresent(uint64_t pageIndex, uint32_t pages) { return self->directMarkPresent(pageIndex, pages); }
      void accountLoaded(uint32_t pages) { __atomic_fetch_add(&native_data_persist_loaded, pages, __ATOMIC_RELAXED); }
      bool canAsyncBatch() { return self->asyncWaitLock != nullptr; }
      void lockWait() { IOLockLock(self->asyncWaitLock); }
      void unlockWait() { IOLockUnlock(self->asyncWaitLock); }
      void sleepWait(void *event) { IOLockSleep(self->asyncWaitLock, event, THREAD_UNINT); }
      void wakeWait(void *event) { IOLockWakeup(self->asyncWaitLock, event, true); }
      int submitAsync(bool isWrite, uint64_t blk, uint32_t pages, void *buf,
                      void (*cb)(void *, int, bool), void *ctx) {
        return isWrite ? native_ufs_store_write_async(blk, pages, buf, 0, cb, ctx)
                       : native_ufs_store_read_async(blk, pages, buf, cb, ctx);
      }
    } env = { this, buffer };
    return directDiskIOConcurrent(seed, overlay, env, primaryStage, write, offset, length, storeError);
  }

  void storeUnmapOpen();
  void storeUnmapStatus();
  struct StoreOps {
    bool read(uint64_t b, uint32_t n, void *d) {
      __atomic_fetch_add(&native_data_persist_loaded, n, __ATOMIC_RELAXED);
      return native_ufs_store_read(b, n, d);
    }
    bool write(uint64_t b, uint32_t n, const void *s) { return native_ufs_store_write(b, n, s); }
    bool sync() { return native_ufs_store_sync(); }
  };
  void persistFailed() { overlay.active = false; native_data_persist_state = 5; __atomic_fetch_add(&native_data_persist_errors, 1, __ATOMIC_RELAXED); }

public:
  static void seedText(const uint8_t digest[32], char out[9]) { snprintf(out, 9, "%08x", persist::seedTag(digest)); }
  void storeUnavailable(const char *why);
  void adoptStoreSize();
  void attachStore();

  bool available() const { return online && (memory || sparse.pages || isBig) && capacity; }
  bool seedInfo(uint64_t *base, uint64_t *bytes, uint8_t hash[32]) {
    if (!gate || !base || !bytes || !hash) return false;
    IOLockLock(gate);
    bool ready = available();
    if (ready) { *base = (sparse.pages || isBig) ? 0 : reinterpret_cast<uint64_t>(memory); *bytes = capacity * 512; memcpy(hash, seedHash, 32); }
    IOLockUnlock(gate);
    return ready;
  }

  IOService *projectDisk = nullptr;
  void publishProject() {
    if (!projectDisk) return;
    markInternalStorage(projectDisk, "RAM");
    projectDisk->registerService();
    projectDisk->release();
    projectDisk = nullptr;
  }
  void dropProject(IOService *provider) {
    if (!projectDisk) return;
    projectDisk->detach(provider);
    projectDisk->release();
    projectDisk = nullptr;
  }

  bool start(IOService *) override;
  void stop(IOService *) override;
  void free() override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void systemWillShutdown(IOOptionBits specifier) override;
  void joinPower();
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("Native"); }
  char *getProductString() override { return const_cast<char *>("RAM Data"); }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("volatile storage; no persistent trust claim"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override;
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
  IOReturn getWriteCacheState(bool *value) override {
    *value = direct && overlay.active && !overlay.readOnly;
    return kIOReturnSuccess;
  }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
  __attribute__((noinline)) BlockIOResult transfer(IOMemoryDescriptor *, UInt64, UInt64, UInt64);
  IOReturn unmap(IOBlockStorageDeviceExtent *, UInt32);
  IOReturn doUnmap(IOBlockStorageDeviceExtent *, UInt32, IOStorageUnmapOptions) override;
};
