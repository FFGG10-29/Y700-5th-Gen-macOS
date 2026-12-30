// SPDX-License-Identifier: BSD-2-Clause-Patent
// Store attachment, volatile pool refill/telemetry, power management, and NativeProjectDisk.
#include "NativeRamBlockInternal.h"

void NativeRamBlock::storeUnavailable(const char *why)
{
  native_data_persist_state = 4;
  if (OSString *text = OSString::withCString(why)) { setProperty("DataStoreUnavailable", text); text->release(); }
  baldur_log::logf("NativeRamBlock: ", "the storage controller failed (%s): the macos partition cannot be opened; Data runs in RAM "
                  "this boot and everything written to it is lost at the next boot", why);
}

void NativeRamBlock::adoptStoreSize()
{
  if (!&native_ufs_store_header) return;
  uint8_t *block = static_cast<uint8_t *>(IOMallocZero(persist::kBlock));
  if (!block) return;
  uint64_t room = 0;
  persist::HeaderInfo info;
  if (native_ufs_store_header(block, &room) && !persist::parseHeader(block, &info) && info.pages != big.bytes / 4096) {
    const uint64_t pages = persist::systemStorePages(block, room);
    SeedDisk empty;
    empty.bytes = pages * 4096;
    uint8_t hash[32] = {};
    SHA256_CTX context;
    if (pages)
      seedIdentity(empty, context, [](SHA256_CTX &c) { SHA256_Init(&c); },
                   [](SHA256_CTX &c, const void *p, size_t n) { SHA256_Update(&c, p, n); },
                   [](SHA256_CTX &c, uint8_t *out) { SHA256_Final(out, &c); }, hash);
    if (pages && !memcmp(hash, info.seed, 32)) {
      IOLog("NativeRamBlock: the installed system disk has %llu MiB, the boot bundle says %llu MiB: the installed disk's size is used\n",
            pages / 256, big.bytes >> 20);
      big.bytes = sparse.bytes = empty.bytes;
      capacity = empty.bytes / 512;
      memcpy(seedHash, hash, 32);
      memcpy(native_ram_block_seed_sha256, hash, 32);
      native_ram_block_bytes = empty.bytes;
    } else {
      IOLog("NativeRamBlock: the installed system disk's header says %llu MiB (boot bundle %llu MiB, macos partition %llu MiB) and is not "
            "usable: not a system disk, or larger than the partition\n", info.pages / 256, big.bytes >> 20, room / 256);
    }
  }
  IOFree(block, persist::kBlock);
}

void NativeRamBlock::attachStore()
{
  if (!gate) return;
  IOLockLock(gate);
  if (storeAttached) { IOLockUnlock(gate); return; }
  storeAttached = true;
  char ours[9], theirs[9] = "-";
  seedText(seedHash, ours);
  unsigned mode = &native_ufs_store_mode ? native_ufs_store_mode() : 0;
  const bool systemSeed = isBig && !big.capacity;
  if (mode && systemSeed) adoptStoreSize();
  seedText(seedHash, ours);
  if (mode && (sparse.pages || isBig) && !systemSeed) {
    native_data_persist_state = 4;
    IOLog("NativeRamBlock: seed %s is not a system disk's empty seed: the macos partition is not opened; Data is volatile\n", ours);
  } else if (mode && (sparse.pages || isBig) && &native_ufs_store_open && &native_ufs_store_read && &native_ufs_store_write &&
      &native_ufs_store_sync && &native_ufs_store_gpt_check) {
    uint64_t pages = (isBig ? big.bytes : sparse.bytes) / 4096, first = 0;
    const char *why = "";
    native_data_persist_pages = pages;
    native_data_persist_gpt = native_ufs_store_gpt_check();
    if (!native_ufs_store_open(persist::windowBlocks(pages), &first, &why)) {
      native_data_persist_state = 4;
      IOLog("NativeRamBlock: persistent store refused: %s\n", why);
    } else {
      native_data_persist_first_lba = first;
      uint64_t bb = persist::bitmapBlocks(pages);
      overlayBits = static_cast<uint8_t *>(IOMallocZero(bb * persist::kBlock));
      overlayDirty = static_cast<uint8_t *>(IOMallocZero(persist::dirtyBitmapBytes(pages)));
      stage = static_cast<uint8_t *>(IOMallocZero(kStagePages * persist::kBlock));
      overlay.setDirtyBitmap(overlayDirty);
      StoreOps ops;
      persist::Open result = overlayBits && stage ? overlay.open(ops, pages, seedHash, mode == 1, overlayBits, systemSeed)
                                                  : persist::Open::Failed;
      native_data_persist_header = static_cast<uint32_t>(overlay.header);
      native_data_persist_flags = overlay.flags;
      native_data_persist_store_tag = persist::seedTag(overlay.storeSeed);
      if (overlay.header == 0 || overlay.header == 3) seedText(overlay.storeSeed, theirs);
      if (result == persist::Open::Failed) {
        native_data_persist_state = 4;
        overlay.active = false;
      } else if (result == persist::Open::Missing) {
        native_data_persist_state = 4;
        overlay.active = false;
        IOLog("NativeRamBlock: the macos partition holds no system disk (header %d): nothing written; install the system disk\n",
              overlay.header);
      } else if (result == persist::Open::Kept && (systemSeed || overlay.system)) {
        native_data_persist_state = 7;
        overlay.active = false;
        IOLog("NativeRamBlock: %s (store seed %s, this seed %s): kept untouched\n",
              overlay.system ? "the store is a system disk made for another seed or size" : "the store is not a system disk", theirs, ours);
      } else if (result == persist::Open::Blank) {
        native_data_persist_state = 1;
      } else if (result == persist::Open::Kept) {
        native_data_persist_state = 7;
        overlay.active = false;
        IOLog("NativeRamBlock: the store belongs to seed %s (this seed %s): kept; Data is volatile this boot\n",
              theirs, ours);
      } else if (result == persist::Open::Fresh) {
        native_data_persist_state = 3;
        direct = mode == 2;
      } else if (mode == 2) {
        direct = true;
        native_data_persist_state = 2;
      } else if (isBig) {
        native_data_persist_state = 6;
        overlay.active = false;
        IOLog("NativeRamBlock: read-only probe: the store's %llu pages are not applied to a large disk; Data is the seed's this boot\n",
              overlay.present);
      } else {
        if (overlay.selfContained && !overlay.sameSeed) {
          for (uint64_t i = 0; i < sparse.bytes / 4096; ++i)
            if (sparse.pages[i]) { IOFree(sparse.pages[i], 4096); sparse.pages[i] = nullptr; sparse.resident -= 4096; }
        }
        struct Loader {
          NativeRamBlock *self;
          bool operator()(uint64_t i, const uint8_t *page) {
            if (i >= self->sparse.bytes / 4096) return false;
            if (!self->sparse.pages[i]) {
              uint8_t *fresh = static_cast<uint8_t *>(IOMallocZero(4096));
              if (!fresh) return false;
              self->sparse.pages[i] = fresh;
              self->sparse.resident += 4096;
            }
            memcpy(self->sparse.pages[i], page, 4096);
            __atomic_fetch_add(&native_data_persist_loaded, 1, __ATOMIC_RELAXED);
            return true;
          }
        } load = { this };
        if (overlay.forEachPresent(ops, load, stage, kStagePages)) {
          native_data_persist_state = mode == 1 ? 6 : 2;
          native_ram_block_resident_bytes = sparse.resident;
        } else {
          native_data_persist_state = 4;
          overlay.active = false;
        }
      }
      if (result == persist::Open::Resumed && overlay.selfContained)
        IOLog("NativeRamBlock: self-contained store (made with seed %s, %llu pages written by the installer; this seed %s): the seed is not read\n",
              theirs, overlay.flattened, ours);
      native_data_persist_present = overlay.present;
      native_data_persist_gpt_after = native_ufs_store_gpt_check();
      if (direct && !directFailed && overlay.active && !overlay.readOnly) {
        initDirectStages();
        storeUnmapOpen();
      }
    }
  }
  if (isBig && !direct) {
    vol.bytes = big.bytes;
    pool.budgetPages = volatileBudgetPages(vol.bytes);
    pool.prefillPages = volatileReservePages(pool.budgetPages);
    pool.chunkCapacity = VolatilePool::capacityFor(pool.budgetPages);
    pool.chunks = static_cast<VolatileChunk *>(IOMallocZero(pool.chunkCapacity * sizeof(VolatileChunk)));
    refillStartedAt = mach_absolute_time();
    vol.dir = static_cast<uint8_t ***>(IOMallocZero(VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **)));
    thread_t refill = nullptr;
    if (vol.dir && pool.chunks) {
      retain();
      if (kernel_thread_start(volatileRefillThread, this, &refill) != KERN_SUCCESS) { release(); refill = nullptr; }
      else thread_deallocate(refill);
    }
    if (!refill) {
      if (vol.dir) IOFree(vol.dir, VolatileDisk::entries(vol.bytes) * sizeof(uint8_t **));
      if (pool.chunks) IOFree(pool.chunks, pool.chunkCapacity * sizeof(VolatileChunk));
      vol.dir = nullptr; pool.chunks = nullptr; pool.chunkCapacity = 0;
      IOLog("NativeRamBlock: the volatile disk could not be set up: Data writes are refused this boot\n");
    } else {
      if (OSDictionary *features = OSDictionary::withCapacity(1)) {
        features->setObject(kIOStorageFeatureUnmap, kOSBooleanTrue);
        setProperty(kIOStorageFeaturesKey, features);
        features->release();
      }
      baldur_log::logf("NativeRamBlock: ",
                      "volatile: budget %llu MiB (the disk, up to XNU's wire limit of %llu MiB), %llu MiB reserved at start, "
                      "chunks of 2 MiB down to a page; a write past the budget (no space) or after %u ms without pages (no memory) fails as an "
                      "I/O error", pool.budgetPages / 256, (unsigned long long)(vm_global_user_wire_limit >> 20), pool.prefillPages / 256,
                      kAdmitMs);
    }
  }
  if (!direct)
    IOLog("NativeRamBlock: Data is volatile this boot (state %u, data-persist=%u): its changes stay in RAM and are gone at the next boot\n",
          native_data_persist_state, mode);
  baldur_log::logf("NativeRamBlock: ",
                  "Data store state %u (1 blank, 2 resumed, 3 fresh, 4 failed, 7 kept), header %u, first LBA %llu, %llu pages, "
                  "direct %d, seed %s, store seed %s, flags %u, generation %llu, present %llu",
                  native_data_persist_state, native_data_persist_header, native_data_persist_first_lba, native_data_persist_pages, direct,
                  ours, theirs, native_data_persist_flags, overlay.generation, overlay.present);
  IOLockUnlock(gate);
}

void NativeRamBlock::volatileRefillThread(void *argument, wait_result_t)
{
  NativeRamBlock *self = static_cast<NativeRamBlock *>(argument);
  struct Env {
    NativeRamBlock *self;
    bool stopping() { return self->refillStop; }
    void idle() {
      self->volatileReserveShown();
      AbsoluteTime deadline;
      clock_interval_to_deadline(10, kSecondScale, &deadline);
      IOLockSleepDeadline(self->gate, &self->pool, deadline, THREAD_UNINT);
      self->volatileStatus(false);
    }
    void unlock() { IOLockUnlock(self->gate); }
    void lock() { IOLockLock(self->gate); }
    uint32_t kinds() { return kChunkKinds; }
    uint8_t *allocChunk(uint32_t pages, uint32_t kind) { return volatileAllocChunk(pages, kind); }
    void freeChunk(uint8_t *chunk, uint32_t pages, uint32_t kind) { volatileFreeChunk(chunk, pages, kind); }
    VolatileChunk *allocRecords(uint64_t n) { return static_cast<VolatileChunk *>(IOMallocZero(n * sizeof(VolatileChunk))); }
    void freeRecords(VolatileChunk *records, uint64_t n) { IOFree(records, n * sizeof(VolatileChunk)); }
    void wakeWriters() { IOLockWakeup(self->gate, &self->spareEvent, false); }
    void backoff(uint32_t ms) {
      AbsoluteTime deadline;
      clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
      IOLockSleepDeadline(self->gate, &self->refillStop, deadline, THREAD_UNINT);
      self->volatileStatus(false);
    }
  } env = { self };
  IOLockLock(self->gate);
  volatileRefill(self->pool, env);
  IOLockUnlock(self->gate);
  self->release();
}

void NativeRamBlock::volatileStatus(bool always)
{
  const uint64_t refusals = pool.refusedNoSpace + pool.refusedNoMemory;
  const uint64_t pages = vol.resident / 4096;
  uint64_t now = mach_absolute_time(), since = 0;
  absolutetime_to_nanoseconds(now - statusAt, &since);
  const bool due = statusAt == 0 || since >= 10000000000ULL;
  const bool refusedNow = refusals != refusalsShown && (statusAt == 0 || since >= 1000000000ULL);
  if (!always && !refusedNow && !(due && pages != statusShown)) return;
  statusAt = now;
  statusShown = pages;
  refusalsShown = refusals;
  const uint64_t held = pool.heldBytes() >> 20, budget = pool.budgetPages / 256, peak = pool.peak / 256;
  const uint64_t noSpace = pool.refusedNoSpace, noMemory = pool.refusedNoMemory, waits = pool.waits, failures = pool.chunkFailures;
  const uint64_t unmapped = pool.unmapped, fallbacks = pool.fallbackChunks, exhausted = pool.exhaustedRounds;
  const uint64_t ready = pool.available() / 256, reserve = pool.reservePages / 256;
  IOLockUnlock(gate);
  baldur_log::logf("NativeRamBlock: ",
                  "volatile: %llu pages, %llu MiB resident (%llu MiB held in chunks, peak %llu MiB, budget %llu MiB); "
                  "%llu pages unmapped; writes refused: %llu no space, %llu no memory; %llu waits, %llu chunk failures; %llu MiB ready "
                  "(reserve %llu MiB), %llu fallback chunks, %llu rounds with nothing to be had",
                  pages, pages / 256, held, peak, budget, unmapped, noSpace, noMemory, waits, failures, ready, reserve, fallbacks, exhausted);
  IOLockLock(gate);
}

void NativeRamBlock::volatileReserveShown()
{
  if (reserveShown || !pool.prefilled()) return;
  reserveShown = true;
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time() - refillStartedAt, &ns);
  const uint64_t held = pool.heldBytes() >> 20, chunks = pool.chunkCount, fallbacks = pool.fallbackChunks, failures = pool.chunkFailures;
  IOLockUnlock(gate);
  IOLog("NativeRamBlock: volatile: %llu MiB reserved at start in %llu ms (%llu chunks, %llu of them fallbacks, %llu failed "
        "allocations): writes under it never wait for memory\n", held, ns / 1000000, chunks, fallbacks, failures);
  IOLockLock(gate);
}

void NativeRamBlock::joinPower()
{
  if (!gate || pmInitialized || !overlay.active || overlay.readOnly) return;
  IOService *parent = native_ufs_power_parent();
  PMinit();
  pmInitialized = true;
  if (!parent) {
    if (IOPlatformExpert *platform = IOService::getPlatform()) {
      platform->PMRegisterDevice(getProvider(), this);
      restartNotifier = native_ufs_restart_notifier(this);
    }
    return;
  }
  parent->addPowerChild(this);
  const IOReturn r = registerPowerDriver(this, sm8750power::powerStates(), sm8750power::kStateCount);
  if (r != kIOReturnSuccess) {
    IOLog("NativeRamBlock: power: registerPowerDriver failed (%#x): the Data disk takes no part in a system sleep\n", r);
    PMstop();
    pmInitialized = false;
    return;
  }
  changePowerStateTo(sm8750power::kOn);
  powerJoined = true;
  restartNotifier = native_ufs_restart_notifier(this);
  IOLog("NativeRamBlock: power: native-ufs-suspend=1: the Data disk is NativeUfs's power child (a sleep syncs its store and holds "
        "its requests before the link goes down, and releases them once the link is back)\n");
}

void NativeRamBlock::systemWillShutdown(IOOptionBits specifier)
{
  bool needSync = false;
  if (gate) {
    IOLockLock(gate);
    needSync = online && direct && overlay.active && !overlay.readOnly && !power.held;
    IOLockUnlock(gate);
  }
  const bool synced = needSync && doSynchronizeCache() == kIOReturnSuccess;
  if (restartNotifier && specifier == kIOMessageSystemWillRestart)
    native_ufs_restart_after_sync(synced && !__atomic_load_n(&directFailed, __ATOMIC_ACQUIRE));
  IOBlockStorageDevice::systemWillShutdown(specifier);
}

IOReturn NativeRamBlock::setPowerState(unsigned long state, IOService *)
{
  if (!powerJoined || !gate) return kIOPMAckImplied;
  struct Store {
    NativeRamBlock *self;
    bool sync() { return self->flushDirectStore(); }
    void veto(const char *who) { native_ufs_power_veto(who); }
  } store = { this };
  IOLockLock(gate);
  const bool fence = state == sm8750power::kOff && powerSeenOn && !power.held;
  if (fence) {
    IOLockUnlock(gate);
    if (!beginAllBarriers()) return kIOPMAckImplied;
    IOLockLock(gate);
  }
  if (state != sm8750power::kOff) powerSeenOn = true;
  if (state == sm8750power::kOff && !powerSeenOn) {
    IOLog("NativeRamBlock: power: an off before the first on (not a system sleep): ignored\n");
  } else if (state == sm8750power::kOff) {
    const bool wasHeld = power.held;
    const uint64_t t0 = mach_absolute_time();
    const bool held = power.off(store, overlay.active && !overlay.readOnly);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    if (!wasHeld && held)
      IOLog("NativeRamBlock: suspend %u: store synced in %llu us (state %u, generation %llu, %llu pages present); new requests held\n",
            power.holds, ns / 1000, native_data_persist_state, overlay.generation, overlay.present);
    else if (!held)
      IOLog("NativeRamBlock: suspend: the store's cache sync FAILED (%llu us): the Data disk keeps running and NativeUfs leaves the "
            "link up for this sleep\n", ns / 1000);
  } else if (power.on()) {
    IOLockWakeup(gate, &power, false);
    IOLog("NativeRamBlock: resume %u: requests released (%llu waits across the sleep)\n", power.holds, powerWaits);
  }
  IOLockUnlock(gate);
  if (fence) endAllBarriers();
  return kIOPMAckImplied;
}

volatile uint64_t native_project_disk_bytes = 0;
volatile uint64_t native_project_disk_reads = 0;

class NativeProjectDisk : public IOBlockStorageDevice {
  OSDeclareDefaultStructors(NativeProjectDisk)
  PackedView view;
public:
  bool open(const uint8_t *image, uint64_t bytes) {
    struct Ops { void *allocate(uint64_t n) { return IOMallocZero(n); } } ops;
    return packedViewOpen(view, image, bytes, ops);
  }
  void free() override {
    if (view.data) IOFree(view.data, (view.count ? view.count : 1) * sizeof(uint64_t));
    view = {};
    IOBlockStorageDevice::free();
  }
  IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
  UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
  char *getVendorString() override { return const_cast<char *>("Native"); }
  char *getProductString() override { return const_cast<char *>("Project Image"); }
  char *getRevisionString() override { return const_cast<char *>("1.0"); }
  char *getAdditionalDeviceInfoString() override { return const_cast<char *>("read-only image from the boot bundle"); }
  IOReturn reportBlockSize(UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock(UInt64 *value) override { *value = view.bytes / 512 - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState(bool *present, bool *changed) override {
    *present = true; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache() override { return kIOReturnSuccess; }
  IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return kIOReturnSuccess; }
  IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count, IOStorageAttributes *,
      IOStorageCompletion *completion) override {
    const uint64_t blocks = view.bytes / 512;
    if (!buffer || !completion || !completion->action || !count || block >= blocks || count > blocks - block ||
        buffer->getLength() < count * 512) return kIOReturnBadArgument;
    if (buffer->getDirection() != kIODirectionIn) return kIOReturnNotWritable;
    struct Ops {
      IOMemoryDescriptor *buffer;
      uint64_t copy(uint64_t at, const void *p, uint64_t n) { return buffer->writeBytes(at, p, n); }
    } ops = {buffer};
    const uint64_t done = packedViewRead(view, block * 512, count * 512, ops);
    __atomic_fetch_add(&native_project_disk_reads, 1, __ATOMIC_RELAXED);
    IOStorage::complete(completion, done == count * 512 ? kIOReturnSuccess : kIOReturnIOError, done);
    return kIOReturnSuccess;
  }
};
OSDefineMetaClassAndStructors(NativeProjectDisk, IOBlockStorageDevice)

IOService *prepareProjectDisk(IOService *provider, const uint8_t *image, uint64_t bytes)
{
  NativeProjectDisk *disk = OSTypeAlloc(NativeProjectDisk);
  bool attached = false;
  if (disk && disk->init(nullptr) && disk->open(image, bytes) && (attached = disk->attach(provider)) && disk->start(provider)) {
    uint64_t last = 0;
    disk->reportMaxValidBlock(&last);
    native_project_disk_bytes = (last + 1) * 512;
    IOLog("NativeRamBlock: project image: %llu bytes packed, a read-only disk of %llu MiB\n", bytes, (last + 1) >> 11);
    return disk;
  }
  IOLog("NativeRamBlock: project image: %llu bytes after the Data seed are not a packed disk or could not be attached; "
        "the system runs without it\n", bytes);
  if (attached) disk->detach(provider);
  if (disk) disk->release();
  return nullptr;
}
