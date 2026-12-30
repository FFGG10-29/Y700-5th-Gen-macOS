// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeGopInternal.h"

bool NativeGopDisplay::ensureGpu()
{
    if (!fGpuFences)
        return false;
    if (!fGpu) {
        const uint64_t now = mach_absolute_time();
        if (now < fGpuLookupNext)
            return false;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fGpuLookupNext = now + second;
        OSDictionary *match = IOService::serviceMatching("Sm8750Gpu");
        IOService *gpu = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
        if (!gpu) {
            match = IOService::serviceMatching("AGXAccelerator");
            gpu = match ? IOService::copyMatchingService(match) : nullptr;
            if (match)
                match->release();
        }
        if (!gpu)
            return false;
        __atomic_store_n(&fGpu, gpu, __ATOMIC_RELEASE);
        GOPLOG("GPU fences from %s: a swap's copy waits for the GPU work handed out before it\n", gpu->getName());
    }
    return true;
}

// The newest fence the GPU handed out (the swap path only: it also looks Sm8750Gpu's service up, once a second until found).
bool NativeGopDisplay::gpuFence(uint32_t *fence, uint32_t *retiredOut)
{
    if (!fGpuFenceSymbol || !ensureGpu())
        return false;
    uint32_t retired = 0;
    const bool ok = fGpu->callPlatformFunction(fGpuFenceSymbol, false, fence, &retired, nullptr, nullptr) == kIOReturnSuccess;
    if (ok && retiredOut)
        *retiredOut = retired;
    return ok;
}

bool NativeGopDisplay::gpuHoldSnapshot(DisplayHoldSnapshot *out)
{
    if (!out)
        return false;
    *out = DisplayHoldSnapshot{};
    if (!fGpuHoldSymbol || !ensureGpu())
        return false;
    return fGpu->callPlatformFunction(fGpuHoldSymbol, false, nullptr, out, nullptr, nullptr) == kIOReturnSuccess;
}

static constexpr uint32_t kDisplayHoldWaitMs = 2000;
IOReturn NativeGopDisplay::waitGpuHold(IOService *gpu, uint64_t watermark, DisplayHoldWaitResult *out)
{
    if (!out)
        return kIOReturnBadArgument;
    *out = DisplayHoldWaitResult{};
    out->watermark = watermark;
    if (!gpu || !fGpuHoldSymbol || !watermark)
        return kIOReturnNotReady;
    return gpu->callPlatformFunction(fGpuHoldSymbol, false, reinterpret_cast<void *>(1),
                                     reinterpret_cast<void *>(uintptr_t(watermark)),
                                     reinterpret_cast<void *>(uintptr_t(kDisplayHoldWaitMs)), out);
}

void NativeGopDisplay::armGpuFenceDeadline(uint32_t fence)
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    if (!fence || !gpu || !fGpuDeadlineSymbol)
        return;
    uint64_t marginAbs = 0;
    nanoseconds_to_absolutetime(500000ULL, &marginAbs);
    const uint64_t periodAbs = effectivePeriodAbs();
    const uint64_t deadlineAbs = goprefresh::fenceDeadlineAbs(
        mach_absolute_time(), __atomic_load_n(&fVsyncAbs, __ATOMIC_ACQUIRE), periodAbs, marginAbs);
    gpu->callPlatformFunction(fGpuDeadlineSymbol, false, reinterpret_cast<void *>(uintptr_t(fence)),
                              reinterpret_cast<void *>(uintptr_t(deadlineAbs)), nullptr, nullptr);
}

gopfence::Outcome NativeGopDisplay::waitGpuFence(IOService *gpu, uint32_t fence)
{
    if (!gpu || !fGpuWaitSymbol)
        return gopfence::Outcome::NotReady;
    const uint64_t start = mach_absolute_time();
    uint64_t deadlineAbs = 0;
    clock_interval_to_deadline(kDisplayHoldWaitMs, kMillisecondScale, &deadlineAbs);
    const gopfence::Outcome outcome = gopfence::wait(fence, deadlineAbs, [&](uint32_t f, uint64_t deadline, int32_t *status) {
        return gpu->callPlatformFunction(fGpuWaitSymbol, false, reinterpret_cast<void *>(uintptr_t(f)),
                                         reinterpret_cast<void *>(uintptr_t(deadline)), status, nullptr);
    });
    uint64_t waited = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &waited);
    fLastFence = outcome;
    if (!gopfence::drawable(outcome))
        fGpuNotRetired++;
    fGpuWaits++;
    fGpuWaitNs += waited;
    if (waited > fGpuWaitMaxNs)
        fGpuWaitMaxNs = waited;
    return outcome;
}

bool NativeGopDisplay::waitJobSources(const Job &job, bool &covered)
{
    return gopcompose::readable(job, [&](const void *provider, uint64_t hold) {
        auto *gpu = static_cast<IOService *>(const_cast<void *>(provider));
        DisplayHoldWaitResult result{};
        if (waitGpuHold(gpu, hold, &result) != kIOReturnSuccess || result.timedOut ||
            result.fenceCount > kDisplayHoldMaxRings)
            return false;
        bool ready = true;
        for (unsigned i = 0; i < result.fenceCount; ++i) {
            const auto &fence = result.fences[i];
            if (fence.ring != 0 || fence.seqno > UINT32_MAX) {
                ready = false;
                continue;
            }
            const uint32_t sequence = static_cast<uint32_t>(fence.seqno);
            if (sequence && !gopfence::drawable(waitGpuFence(gpu, sequence)))
                ready = false;
        }
        return ready;
    }, [&](const void *provider, uint32_t fence) {
        auto *gpu = static_cast<IOService *>(const_cast<void *>(provider));
        return gopfence::drawable(waitGpuFence(gpu, fence));
    }, covered);
}

void NativeGopDisplay::copyThreadMain(void *owner, wait_result_t)
{
    static_cast<NativeGopDisplay *>(owner)->copyLoop();
    thread_terminate(current_thread());
}

void NativeGopDisplay::copyLoop()
{
    IOLockLock(fCopyLock);
    while (!fCopyStop) {
        bool on;
        if (fPanelPower.begin(on)) {
            const uint32_t system = fPanelSystem, api = fPanelAPI;
            IOLockUnlock(fCopyLock);
            setPanelPower(on, system, api);
            IOLockLock(fCopyLock);
            fPanelPower.finish(on);
            if (fPanelPower.wakeComplete) {
                IOLockUnlock(fCopyLock);
                fJobDone->interruptOccurred(nullptr, nullptr, 0);
                IOLockLock(fCopyLock);
            }
            continue;
        }
        Job job;
        if (fModeSwitchPause || !fPanelPower.canPresent() || !gopcompose::takeJob(fSlot, fBusy, &job)) {
            IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
            continue;
        }
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - fCopyRequestTime, &waited);
        IOLockUnlock(fCopyLock);
        if (waited > 20000000) {
            fWakeLate++;
            if (waited > fWakeMaxNs)
                fWakeMaxNs = waited;
        }
        if (fCopyAB) {
            const uint32_t wanted = __atomic_load_n(&fCopyModeWanted, __ATOMIC_ACQUIRE);
            if (wanted != fCopyMode) {
                releaseSurfaceMaps();
                fCopyMode = wanted;
                fAbSwitches++;
            }
        }
        bool covered = false;
        const bool retired = waitJobSources(job, covered);
        baldurTrace(fTrace, kBaldurTraceFenceDone, uint32_t(job.content), job.fence,
                   (retired ? 1u : 0u) | (covered ? 2u : 0u) | (job.fenced ? 4u : 0u) | (job.refresh ? 8u : 0u));
        bool flipped = false;
        if (fShotEnabled)
            __atomic_add_fetch(&fShotEpoch, 1, __ATOMIC_ACQ_REL);
        if (!fEntries.closed())
            runJob(job, retired, covered, &flipped);
        if (fShotEnabled)
            __atomic_add_fetch(&fShotEpoch, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&fLastFlipped, flipped, __ATOMIC_RELEASE);
        releaseJob(job);
        IOLockLock(fCopyLock);
        const bool signal = fCompletion.finish(fBusy, fWaitSerial);
        if (fModeSwitchPause)
            IOLockWakeup(fCopyLock, &fBusy, false);
        IOLockUnlock(fCopyLock);
        if (signal && fJobDone)
            fJobDone->interruptOccurred(nullptr, nullptr, 0);
        IOLockLock(fCopyLock);
    }
    IOLockUnlock(fCopyLock);
    if (fPanelNeedsWake || fPanelTouch)
        setPanelPower(true, 0, 0);
    OSSafeReleaseNULL(fPanelTouch);
    IOLockLock(fCopyLock);
    fCopyThreadDone = true;
    IOLockWakeup(fCopyLock, &fCopyThreadDone, false);
    IOLockUnlock(fCopyLock);
}

const uint8_t *NativeGopDisplay::surfaceBytes(IOSurface *surface, IOMemoryDescriptor *memory, bool *cached)
{
    SurfaceMap *slot = &fSurfaceMaps[0];
    for (SurfaceMap &entry : fSurfaceMaps) {
        if (entry.surface == surface && entry.map->getMemoryDescriptor() == memory) {
            entry.used = ++fSurfaceMapClock;
            *cached = (entry.map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache;
            return reinterpret_cast<const uint8_t *>(entry.map->getVirtualAddress());
        }
        if (entry.used < slot->used)
            slot = &entry;
    }
    if (slot->surface)
        dropSurfaceMap(*slot);
    const Sm8750Prepared how = sm8750PrepareSurface(
        [memory](bool readOnly) { return memory->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
    if (how == sm8750PrepareNone) {
        fMapFailures++;
        return nullptr;
    }
    if (how == sm8750PrepareReadOnly && fReadOnlyPrepares++ < 4)
        GOPLOG("a %llux%llu surface's memory is prepared read-only by another holder: read through a read-only prepare (%llu so far)\n",
              ioSurfaceWidth(surface), ioSurfaceHeight(surface), fReadOnlyPrepares);
    IOMemoryMap *map = nullptr;
    if (fCopyMode & kCopyCachedRead) {
        map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
        if (!map && !fCachedMapRefused) {
            fCachedMapRefused = true;
            GOPLOG("a cacheable mapping of a %llux%llu surface was refused: it is read uncached\n", ioSurfaceWidth(surface),
                  ioSurfaceHeight(surface));
        }
    }
    if (!map)
        map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    if (!map) {
        memory->complete();
        fMapFailures++;
        return nullptr;
    }
    reinterpret_cast<OSObject *>(surface)->retain();
    *slot = {surface, map, ++fSurfaceMapClock};
    *cached = (map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache;
    return reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
}

static void invalidateForRead(const uint8_t *start, uint64_t length, bool barrier = true)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ull << ((ctr >> 16) & 15);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t p = reinterpret_cast<uintptr_t>(start) & ~(line - 1); p < end; p += line)
        __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    if (barrier)
        __asm__ volatile("dsb sy" ::: "memory");
}

struct GopShotRead {
    NativeGopDisplay *display;
    struct sysctl_req *req;
    GopShotHeader header;
    size_t *pixelBytes;
};

int NativeGopDisplay::shotRead(void *context, const OSObject *surface, IOMemoryMap *map, uint64_t offset, uint32_t stride,
                               uint32_t width, uint32_t height)
{
    auto *read = static_cast<GopShotRead *>(context);
    uint32_t format = GOP_SHOT_BGRA8;
    if (surface) {
        format = ioSurfacePixelFormat(reinterpret_cast<const IOSurface *>(surface));
        if (format != GOP_SHOT_BGRA8 && format != GOP_SHOT_BGA)
            return ENOTSUP;
    } else {
        const auto *display = read->display;
        if (display->fVideo.v_width != GOP_SHOT_WIDTH || display->fVideo.v_height != GOP_SHOT_HEIGHT ||
            display->fVideo.v_rowBytes > UINT16_MAX)
            return ENXIO;
        map = display->fScanoutMap;
        stride = static_cast<uint32_t>(display->fVideo.v_rowBytes);
        width = GOP_SHOT_WIDTH;
        height = GOP_SHOT_HEIGHT;
    }
    const uint64_t address = map ? map->getVirtualAddress() : 0;
    const int bounds = gop_shot_bounds_sized(address != 0, map ? map->getLength() : 0, offset, stride, width, height);
    if (bounds)
        return bounds;
    size_t totalBytes = 0;
    if (gop_shot_frame_bytes(width, height, &totalBytes))
        return EINVAL;
    if (!read->req->oldptr)
        return SYSCTL_OUT(read->req, nullptr, totalBytes);
    if (read->req->oldlen < read->req->oldidx || read->req->oldlen - read->req->oldidx < totalBytes)
        return ENOMEM;
    const auto *bytes = reinterpret_cast<const uint8_t *>(address) + offset;
    const bool cached = surface && (map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache;
    read->header = GopShotHeader{GOP_SHOT_VERSION, width, height, format,
                                 surface ? GOP_SHOT_FLIP : GOP_SHOT_BOOT, 0};
    int error = SYSCTL_OUT(read->req, &read->header, sizeof read->header);
    size_t position = 0, count = 0;
    while (!error) {
        uint64_t at = 0;
        count = gop_shot_chunk_sized(position, stride, width, height, &at);
        if (!count)
            break;
        if (cached)
            invalidateForRead(bytes + at, count);
        error = SYSCTL_OUT(read->req, bytes + at, count);
        position += count;
    }
    if (read->pixelBytes)
        *read->pixelBytes = error ? position - count : position;
    return error;
}

int NativeGopDisplay::shotSysctl(struct sysctl_oid *, void *arg, int, struct sysctl_req *req)
{
    auto *display = static_cast<NativeGopDisplay *>(arg);
    const int access = gop_shot_access(display->fShotEnabled, kauth_cred_issuser(kauth_cred_get()), req->newptr != 0);
    if (access)
        return access;
    const size_t headerIdx = req->oldidx;
    const auto nowUs = [] {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000;
    };
    const bool diagnose = display->fShotDiagnostics && req->oldptr != 0;
    const uint64_t startUs = diagnose ? nowUs() : 0;
    const uint64_t epoch = __atomic_load_n(&display->fShotEpoch, __ATOMIC_ACQUIRE);
    Sm8750DpuScanoutDiagnostics dpuDiagnostics;
    size_t pixelBytes = 0;
    GopShotRead read{display, req, {}, diagnose ? &pixelBytes : nullptr};
    Sm8750DpuScanoutRequest request{shotRead, &read, 0, false};
    OSDictionary *match = IOService::serviceMatching(kSm8750DpuServiceClass);
    IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    const IOReturn result = dpu ? dpu->callPlatformFunction(kSm8750DpuScanoutFunction, false, &request,
                                                          diagnose ? &dpuDiagnostics : nullptr, nullptr, nullptr)
                                : kIOReturnNotFound;
    OSSafeReleaseNULL(dpu);
    if (result == kIOReturnNotFound)
        request.error = shotRead(&read, nullptr, nullptr, 0, 0, 0, 0);
    else if (result != kIOReturnSuccess)
        return ENXIO;
    if (request.error)
        return request.error;
    if (!req->oldptr)
        return 0;
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
    const uint64_t endEpoch = __atomic_load_n(&display->fShotEpoch, __ATOMIC_ACQUIRE);
    const bool flipped = request.changed || (epoch & 1) != 0 || epoch != endEpoch;
    if (flipped) {
        read.header.flags |= GOP_SHOT_FLAG_FLIPPED;
        const size_t endIdx = req->oldidx;
        req->oldidx = headerIdx;
        const int headerError = SYSCTL_OUT(req, &read.header, sizeof read.header);
        req->oldidx = endIdx;
        if (headerError)
            return headerError;
        if (diagnose) {
            const gopshot::BusyReason reason = request.changed ? gopshot::BusyReason::scanoutChanged
                                             : (epoch & 1)     ? gopshot::BusyReason::oddEpoch
                                                               : gopshot::BusyReason::finalEpoch;
            const uint64_t endUs = nowUs();
            const auto wide = [](uint64_t value) { return static_cast<unsigned long long>(value); };
            const auto &before = dpuDiagnostics.before;
            const auto &after = dpuDiagnostics.after;
            baldur_log::logf("NativeGopDisplay: ",
                  "gop-shot flipped reason=%s count=%llu start-us=%llu end-us=%llu epoch=%llu/%llu bytes=%zu "
                  "before=%u target=%s/%08x/%u state=%u flips=%llu reshows=%llu to-boot=%llu "
                  "after=%u target=%s/%08x/%u state=%u flips=%llu reshows=%llu to-boot=%llu",
                  gopshot::busyReasonName(reason), wide(display->fShotBusy.record(reason)), wide(startUs), wide(endUs),
                  wide(epoch), wide(endEpoch), pixelBytes,
                  unsigned(before.available), before.surface ? "surface" : "boot", before.base, before.stride, before.state,
                  wide(before.flips), wide(before.reshows), wide(before.toBoot),
                  unsigned(after.available), after.surface ? "surface" : "boot", after.base, after.stride, after.state,
                  wide(after.flips), wide(after.reshows), wide(after.toBoot));
        }
    }
    return 0;
}

void NativeGopDisplay::registerShot()
{
    bzero(&fShotOid, sizeof fShotOid);
    fShotOid.oid_parent = &sysctl__machdep_children;
    fShotOid.oid_number = OID_AUTO;
    fShotOid.oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    fShotOid.oid_arg1 = this;
    fShotOid.oid_name = "native_gop_display_shot";
    fShotOid.oid_handler = shotSysctl;
    fShotOid.oid_fmt = "S,GopShotHeader";
    fShotOid.oid_descr = "Root-only native panel scanout debugging";
    fShotOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&fShotOid);
    fShotRegistered = true;
}

static void invalidateRows(const gopcompose::RowSource &source, int64_t x0, int64_t x1, int64_t y0, int64_t y1)
{
    x0 = gopcompose::max64(x0, 0);
    y0 = gopcompose::max64(y0, 0);
    x1 = gopcompose::min64(x1, source.width);
    y1 = gopcompose::min64(y1, source.height);
    if (x1 <= x0 || y1 <= y0)
        return;
    const unsigned pixelBytes = gopcompose::bytesPerPixel(source.format);
    if (x0 == 0 && uint64_t(x1) == source.width) {
        invalidateForRead(source.bytes + uint64_t(y0) * source.rowBytes,
                          uint64_t(y1 - y0 - 1) * source.rowBytes + uint64_t(x1) * pixelBytes, false);
        return;
    }
    for (int64_t y = y0; y < y1; y++)
        invalidateForRead(source.bytes + uint64_t(y) * source.rowBytes + uint64_t(x0) * pixelBytes, uint64_t(x1 - x0) * pixelBytes, false);
}

void NativeGopDisplay::stopCopies()
{
    if (!fCopyLock)
        return;
    IOLockLock(fCopyLock);
    fCopyStop = true;
    IOLockWakeup(fCopyLock, &fSlot, true);
    while (!fCopyThreadDone)
        IOLockSleep(fCopyLock, &fCopyThreadDone, THREAD_UNINT);
    const bool left = fSlot.busy;
    const Job job = fSlot.job;
    fSlot = gopcompose::Slot();
    IOLockUnlock(fCopyLock);
    if (left)
        releaseJob(job);
    setFlippedSurface(nullptr, {});
    IOLockFree(fCopyLock);
    fCopyLock = nullptr;
}

void NativeGopDisplay::dropSurfaceMap(SurfaceMap &entry)
{
    if (IOMemoryDescriptor *memory = entry.map->getMemoryDescriptor())
        memory->complete();
    entry.map->release();
    reinterpret_cast<OSObject *>(entry.surface)->release();
    entry = {};
}

void NativeGopDisplay::releaseSurfaceMaps()
{
    for (SurfaceMap &entry : fSurfaceMaps)
        if (entry.surface)
            dropSurfaceMap(entry);
}

bool NativeGopDisplay::ensureBuffers()
{
    if (fLine)
        return true;
    const uint64_t allocW = fExternalDp ? gopext::kMaxExtWidth : fVideo.v_width;
    fRowBytes = allocW * 8;
    fRow = static_cast<uint8_t *>(IOMalloc(fRowBytes));
    fOverlayRow = static_cast<uint32_t *>(IOMalloc(allocW * 4));
    fTables = static_cast<gopcompose::Tables *>(IOMalloc(sizeof(gopcompose::Tables)));
    uint32_t *line = static_cast<uint32_t *>(IOMalloc(allocW * 4));
    if (!fRow || !fOverlayRow || !fTables || !line) {
        if (fRow)
            IOFree(fRow, fRowBytes);
        if (fOverlayRow)
            IOFree(fOverlayRow, allocW * 4);
        if (fTables)
            IOFree(fTables, sizeof(gopcompose::Tables));
        if (line)
            IOFree(line, allocW * 4);
        fRow = nullptr;
        fOverlayRow = nullptr;
        fTables = nullptr;
        fAllocWidth = 0;
        GOPLOG("no memory for the row buffers\n");
        return false;
    }
    fTables->init();
    fAllocWidth = allocW;
    fLine = line;
    return true;
}

bool NativeGopDisplay::openSource(IOSurface *surface, gopcompose::RowSource *source, Mapped *mapped, bool base)
{
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    uint64_t rowBytes = ioSurfaceBytesPerRow(surface), offset = ioSurfaceBaseOffset(surface);
    const uint32_t format = ioSurfacePixelFormat(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    if (base && format != fSurfaceFormat) {
        GOPLOG("surface %llux%llu row %llu offset %llu format %#x memory %p\n", width, height, rowBytes, offset, format, memory);
        for (uint32_t plane = 0, planes = ioSurfacePlaneCount(surface); plane < planes; plane++)
            GOPLOG(" plane %u: %llux%llu offset %llu row %llu element %llu\n", plane, ioSurfacePlaneWidth(surface, plane),
                  ioSurfacePlaneHeight(surface, plane), ioSurfacePlaneOffset(surface, plane), ioSurfacePlaneBytesPerRow(surface, plane),
                  ioSurfacePlaneBytesPerElement(surface, plane));
        fSurfaceFormat = format;
    }
    const bool lossless = format == gopcompose::kFormatBGRALossless;
    const uint32_t readFormat = lossless ? gopcompose::kFormatBGRA : format;
    bool usable = lossless || (base ? gopcompose::baseFormat(format) : format == gopcompose::kFormatBGRA);
    if (usable && (format == gopcompose::kFormatB3A8 || lossless)) {
        const uint32_t planes = ioSurfacePlaneCount(surface);
        usable = (lossless ? planes == 1 : planes >= 1) && ioSurfacePlaneBytesPerElement(surface, 0) == 4 &&
                 ioSurfacePlaneWidth(surface, 0) >= width && ioSurfacePlaneHeight(surface, 0) >= height;
        if (usable) {
            offset = ioSurfacePlaneOffset(surface, 0);
            rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
        }
    }
    const uint64_t pixelBytes = gopcompose::bytesPerPixel(readFormat);
    if (!memory || !usable || !width || !height || width > 16384 || height > 16384 ||
        !gopcompose::surfaceRowsFit(memory->getLength(), offset, rowBytes, width * pixelBytes, height)) {
        static unsigned refused;
        if (refused++ < 8)
            GOPLOG("%s surface %llux%llu format %#x row %llu offset %llu (memory %llu bytes) is not read\n", base ? "a frame" : "a cursor",
                  width, height, format, rowBytes, offset, memory ? static_cast<uint64_t>(memory->getLength()) : 0ull);
        return false;
    }
    bool cached = false;
    const uint8_t *bytes = surfaceBytes(surface, memory, &cached);
    if (!bytes) {
        GOPLOG("cannot map a %llux%llu surface\n", width, height);
        return false;
    }
    *source = {bytes + offset, rowBytes, static_cast<uint32_t>(width), static_cast<uint32_t>(height), readFormat};
    *mapped = {memory, cached};
    return true;
}

struct NativeGopDisplay::BandWork {
    NativeGopDisplay *owner;
    const gopcompose::RowSource *base;
    const gopcompose::RowSource *cursor;
    bool haveBase, haveCursor, sample, thumb, halfFloat;
    gopcompose::Overlay overlay;
    Rect onPanel, rect;
    const Job *job;
    BandResult *result;
    IOLock *doneLock;
    uint32_t *pending;
};

uint64_t NativeGopDisplay::beamNow()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

bool NativeGopDisplay::sampleBeam(gopbeam::ScanLine *line)
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return false;
    if (!fBeam) {
        const uint64_t now = beamNow();
        if (now < fBeamLookupNext)
            return false;
        fBeamLookupNext = now + 1000000000ull;
        if (!fBeamSymbol)
            fBeamSymbol = OSSymbol::withCStringNoCopy(gopbeam::kFnScanLine);
        OSDictionary *match = IOService::serviceMatching(baldurdp::kDpServiceClass);
        fBeam = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (!fBeam || !fBeamSymbol)
            return false;
    }
    const uintptr_t intf = fExternalDp ? gopbeam::kIntfDp : gopbeam::kIntfPanel;
    const IOReturn status = fBeam->callPlatformFunction(fBeamSymbol, false, line, reinterpret_cast<void *>(intf), nullptr, nullptr);
    if (status != kIOReturnSuccess) {
        OSSafeReleaseNULL(fBeam);
        return false;
    }
    return gopbeam::usable(*line, uint32_t(fVideo.v_height));
}

void NativeGopDisplay::planPace(int32_t top, int32_t bottom, unsigned workers)
{
    fPace = {};
    if (!__atomic_load_n(&gBeamPacing, __ATOMIC_ACQUIRE) || bottom <= top || !workers)
        return;
    gopbeam::ScanLine line;
    uint64_t now = beamNow();
    if (now < fBeamRetryNs || !sampleBeam(&line)) {
        fBeamUnpaced++;
        return;
    }
    now = beamNow();
    const uint32_t per = fBeamLast.valid ? gopbeam::lineTime(fBeamLast, line, now - fBeamLastNs) : 0;
    if (per && gopbeam::near(per, fBeamPerLine)) {
        fBeamPerLine = per;
    } else if (!fBeamPerLine || per) {
        const gopbeam::ScanLine first = line;
        const uint64_t firstNs = now;
        IODelay(200);
        if (!sampleBeam(&line)) {
            fBeamUnpaced++;
            return;
        }
        now = beamNow();
        fBeamPerLine = gopbeam::lineTime(first, line, now - firstNs);
        if (!fBeamPerLine && ++fBeamStalls >= 8) {
            fBeamStalls = 0;
            fBeamRetryNs = now + 10000000000ull;
        }
    }
    fBeamLast = line;
    fBeamLastNs = now;
    const uint64_t rows = (uint64_t(bottom - top) + workers - 1) / workers;
    const uint64_t copyNs = rows * (fBeamRowNs ? fBeamRowNs : 5000) + 150000;
    fPace = gopbeam::plan(line, uint32_t(fVideo.v_height), fBeamPerLine, copyNs, top, now);
    fBeamPerLine ? fBeamPaced++ : fBeamUnpaced++;
    if (!fBeamLogged) {
        fBeamLogged = true;
        GOPLOG("beam%s: line %u of %u (active %u from %u), %u ns/line, %s (native-gop-display-beam)\n",
               fExternalDp ? " (external DP)" : "", line.line, line.vTotal, line.vActive, line.vStart, fBeamPerLine >> 8,
               fBeamPerLine ? "copies follow it" : "its counter stands still: copies are not ordered");
        setProperty("NativeGopBeam", fBeamPerLine ? "paced" : "counter-stopped");
    }
}

uint64_t NativeGopDisplay::waitForBeam(int32_t endRow) const
{
    const uint64_t ns = fPace.waitNs(endRow, beamNow());
    if (!ns || ns > 50000000ull)
        return 0;
    if (ns < 40000) {
        IODelay(unsigned(ns / 1000) + 1);
        return ns;
    }
    uint64_t interval = 0;
    nanoseconds_to_absolutetime(ns, &interval);
    int never = 0;
    assert_wait_deadline(&never, THREAD_UNINT, mach_absolute_time() + interval);
    thread_block(THREAD_CONTINUE_NULL);
    return ns;
}

void NativeGopDisplay::composeBand(const gopcompose::RowSource &base, const gopcompose::RowSource &cursor, bool haveBase,
                                   bool haveCursor, const gopcompose::Overlay &o, const Rect &onPanel, const Rect &r,
                                   const Job &job, BandResult *result, IOLock *, uint32_t *)
{
    const uint64_t lineBytes = uint64_t(fVideo.v_width) * 4;
    const auto geometry = gopscale::resolve(job.geometry, base.width, base.height, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    const bool scaled = haveBase && !gopscale::identity(geometry, base.width, base.height, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    const uint64_t scratchBytes = scaled ? gopcompose::max64(fVideo.v_width, base.width) * 8 : uint64_t(fVideo.v_width) * 8;
    const uint64_t scaleBytes = scaled ? uint64_t(base.width) * 8 : 0;
    const uint64_t mapBytes = scaled ? uint64_t(fVideo.v_width) * sizeof(gopscale::Axis) : 0;
    auto *scaleRows = scaled ? static_cast<uint32_t *>(IOMalloc(scaleBytes)) : nullptr;
    auto *xmap = scaled ? static_cast<gopscale::Axis *>(IOMalloc(mapBytes)) : nullptr;
    gopscale::Rows scaleCache;
    if (scaleRows) {
        scaleCache.a = scaleRows;
        scaleCache.b = scaleRows + base.width;
    }
    if (xmap) {
        for (int32_t x = r.x; x < r.right(); ++x)
            if (x >= geometry.destination.x && x < geometry.destination.right())
                xmap[x] = gopscale::axis(x, geometry.destination.x, geometry.destination.w, geometry.source.x, geometry.source.w);
    }
    uint32_t *line = static_cast<uint32_t *>(IOMalloc(lineBytes));
    uint8_t *scratch = static_cast<uint8_t *>(IOMalloc(scratchBytes));
    uint32_t *overlayScratch = static_cast<uint32_t *>(IOMalloc(uint64_t(fVideo.v_width) * 4));
    if (!line || !scratch || !overlayScratch || (scaled && (!scaleRows || !xmap))) {
        if (scaleRows) IOFree(scaleRows, scaleBytes);
        if (xmap) IOFree(xmap, mapBytes);
        if (line) IOFree(line, lineBytes);
        if (scratch) IOFree(scratch, scratchBytes);
        if (overlayScratch) IOFree(overlayScratch, uint64_t(fVideo.v_width) * 4);
        result->aborted = true;
        return;
    }
    uint64_t mark = mach_absolute_time();
    for (int32_t y = r.y; y < r.bottom(); y++) {
        if (r.empty()) break;
        if (fPace.on && uint32_t(y - r.y) % gopbeam::kChunkRows == 0) {
            const int64_t end = int64_t(y) + gopbeam::kChunkRows;
            result->beamNs += waitForBeam(int32_t(end < r.bottom() ? end : r.bottom()));
            mark = mach_absolute_time();
        }
        if (fEntries.closed() || (job.refresh && __atomic_load_n(&fAbortSerial, __ATOMIC_ACQUIRE) == job.serial)) {
            result->aborted = true;
            break;
        }
        uint32_t count = 0;
        if (scaled)
            gopscale::row(line, scratch, y, r.x, static_cast<int32_t>(r.right()), base, geometry, xmap, scaleCache, *fTables, fScanoutFormat);
        else
            count = gopcompose::readBaseSpan(line, scratch, y, r.x, static_cast<int32_t>(r.right()), haveBase ? &base : nullptr);
        uint64_t now = mach_absolute_time(), ns = 0;
        absolutetime_to_nanoseconds(now - mark, &ns);
        result->readNs += ns;
        mark = now;
        if (!scaled)
            gopcompose::convertBaseSpan(line, scratch, r.x, static_cast<int32_t>(r.right()), count, haveBase ? &base : nullptr, *fTables, fScanoutFormat);
        if (haveCursor)
            gopcompose::blendOverlayRow(line, overlayScratch, y, r.x, static_cast<int32_t>(r.right()), &cursor, o, onPanel, fScanoutFormat);
        now = mach_absolute_time();
        absolutetime_to_nanoseconds(now - mark, &ns);
        result->convertNs += ns;
        mark = now;
        uint8_t *target = fScanout + uint64_t(y) * fVideo.v_rowBytes + uint64_t(r.x) * 4;
        if (fScanoutFormat == gopcompose::ScanoutFormat::Rgb10) {
            auto *pixels = reinterpret_cast<volatile uint32_t *>(target);
            for (int32_t x = 0; x < r.w; ++x)
                pixels[x] = line[r.x + x];
        } else {
            memcpy(target, line + r.x, static_cast<size_t>(r.w) * 4);
        }
        now = mach_absolute_time();
        absolutetime_to_nanoseconds(now - mark, &ns);
        result->writeNs += ns;
        mark = now;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (scaleRows) IOFree(scaleRows, scaleBytes);
    if (xmap) IOFree(xmap, mapBytes);
    IOFree(line, lineBytes);
    IOFree(scratch, scratchBytes);
    IOFree(overlayScratch, uint64_t(fVideo.v_width) * 4);
}

void NativeGopDisplay::copyBandThreadMain(void *arg, wait_result_t)
{
    BandWork *w = static_cast<BandWork *>(arg);
    w->owner->composeBand(*w->base, *w->cursor, w->haveBase, w->haveCursor, w->overlay, w->onPanel, w->rect, *w->job,
                          w->result, w->doneLock, w->pending);
    IOLockLock(w->doneLock);
    if (*w->pending)
        --*w->pending;
    IOLockWakeup(w->doneLock, w->pending, true);
    IOLockUnlock(w->doneLock);
    thread_terminate(current_thread());
}

bool NativeGopDisplay::compose(const gopcompose::Plan &plan, const Job &job, IOSurface *base, IOSurface *cursor,
                               const gopcompose::Overlay &o, const Rect &onPanel, bool *copied)
{
    *copied = false;
    if (!fScanout || !plan.count || !ensureBuffers())
        return true;
    const bool full = plan.full, refresh = job.refresh;
    uint64_t partialLaps = 0;
    uint64_t &prepareNs = full ? fPrepareNs : partialLaps, &readNs = full ? fReadNs : partialLaps;
    uint64_t &convertNs = full ? fConvertNs : partialLaps, &writeNs = full ? fWriteNs : partialLaps;
    const uint64_t abReadBefore = readNs;
    const uint64_t began = mach_absolute_time();
    uint64_t mark = began, now;
    auto lap = [&](uint64_t &total) {
        now = mach_absolute_time();
        uint64_t ns;
        absolutetime_to_nanoseconds(now - mark, &ns);
        total += ns;
        mark = now;
    };
    const bool first = full && !refresh && base && !fCopies && fSurfaceFormat == 0;
    gopcompose::RowSource baseRows, cursorRows;
    Mapped baseMap = {}, cursorMap = {};
    const bool haveBase = base && openSource(base, &baseRows, &baseMap, true);
    const bool haveCursor = cursor && o.visible && !onPanel.empty() && openSource(cursor, &cursorRows, &cursorMap, false);
    if ((base && !haveBase) || (cursor && o.visible && !onPanel.empty() && !haveCursor)) return true;
    const auto geometry = gopscale::resolve(job.geometry, baseRows.width, baseRows.height,
                                            uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    const bool scaled = haveBase && !gopscale::identity(geometry, baseRows.width, baseRows.height,
                                                        uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
    lap(prepareNs);
    if (baseMap.cached || cursorMap.cached) {
        for (unsigned i = 0; i < plan.count; i++) {
            const Rect &r = plan.rect[i];
            if (haveBase && baseMap.cached) {
                if (scaled) {
                    const Rect b = gopcompose::intersect(r, geometry.destination);
                    if (!b.empty()) {
                        const auto xx0 = gopscale::axis(b.x, geometry.destination.x, geometry.destination.w, geometry.source.x, geometry.source.w);
                        const auto xx1 = gopscale::axis(int32_t(b.right() - 1), geometry.destination.x, geometry.destination.w, geometry.source.x, geometry.source.w);
                        const auto yy0 = gopscale::axis(b.y, geometry.destination.y, geometry.destination.h, geometry.source.y, geometry.source.h);
                        const auto yy1 = gopscale::axis(int32_t(b.bottom() - 1), geometry.destination.y, geometry.destination.h, geometry.source.y, geometry.source.h);
                        invalidateRows(baseRows, xx0.lo, int64_t(xx1.hi) + 1, yy0.lo, int64_t(yy1.hi) + 1);
                    }
                } else {
                    invalidateRows(baseRows, r.x, r.right(), r.y, r.bottom());
                }
            }
            const Rect c = gopcompose::intersect(r, onPanel);
            if (haveCursor && cursorMap.cached && !c.empty())
                invalidateRows(cursorRows, int64_t(c.x) - o.x, c.right() - o.x, int64_t(c.y) - o.y, c.bottom() - o.y);
        }
        __asm__ volatile("dsb sy" ::: "memory");
        lap(fInvalidateNs);
        fInvalidates++;
    }
    FrameStats stats = {};
    bool thumb = full && fThumbPeriod && (fThumbNext ? mach_absolute_time() >= fThumbNext : !refresh);
    if (thumb && !fThumbLuma) {
        fThumbLuma = static_cast<uint32_t *>(IOMalloc(kThumbCols * kThumbRows * sizeof(uint32_t)));
        fThumbCount = static_cast<uint32_t *>(IOMalloc(kThumbCols * kThumbRows * sizeof(uint32_t)));
        if (!fThumbLuma || !fThumbCount) {
            if (fThumbLuma)
                IOFree(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
            if (fThumbCount)
                IOFree(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
            fThumbLuma = fThumbCount = nullptr;
            fThumbPeriod = 0;
            GOPLOG("no memory for the thumbnail; thumbnails off\n");
            thumb = false;
        }
    }
    if (thumb) {
        bzero(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
        bzero(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
    }
    const bool sample = full && (thumb || !fFirstLitLogged);
    const uint64_t width = fVideo.v_width, height = fVideo.v_height;
    const bool halfFloat = haveBase && baseRows.format == gopcompose::kFormatRGhA;
    bool aborted = false;
    unsigned workerCount = __atomic_load_n(&gCopyThreads, __ATOMIC_ACQUIRE);
    if (workerCount < 1 || workerCount > 6)
        workerCount = 4;
    BandWork works[16] = {};
    BandResult results[16] = {};
    unsigned bandCount = 0;
    for (unsigned i = 0; i < plan.count && bandCount < 16; i++) {
        const Rect &r = plan.rect[i];
        const unsigned count = gopcopy::sliceCount(r.y, static_cast<int32_t>(r.bottom()), workerCount);
        for (unsigned j = 0; j < count && bandCount < 16; j++) {
            const gopcopy::RowSlice slice = gopcopy::sliceAt(r.y, static_cast<int32_t>(r.bottom()), workerCount, j);
            works[bandCount].owner = this;
            works[bandCount].base = &baseRows;
            works[bandCount].cursor = &cursorRows;
            works[bandCount].haveBase = haveBase;
            works[bandCount].haveCursor = haveCursor;
            works[bandCount].sample = sample;
            works[bandCount].thumb = thumb;
            works[bandCount].halfFloat = halfFloat;
            works[bandCount].overlay = o;
            works[bandCount].onPanel = onPanel;
            works[bandCount].rect = {r.x, slice.y0, r.w, slice.y1 - slice.y0};
            works[bandCount].job = &job;
            works[bandCount].result = &results[bandCount];
            ++bandCount;
        }
    }
    if (bandCount) {
        int32_t top = works[0].rect.y, bottom = int32_t(works[0].rect.bottom());
        for (unsigned i = 1; i < bandCount; i++) {
            if (works[i].rect.y < top) top = works[i].rect.y;
            if (works[i].rect.bottom() > bottom) bottom = int32_t(works[i].rect.bottom());
        }
        if (!job.serial)
            fPace = {};
        else
            planPace(top, bottom, workerCount);
    }
    IOLock *bandLock = bandCount > 1 ? IOLockAlloc() : nullptr;
    uint32_t pending = 0;
    for (unsigned i = 1; i < bandCount; i++) {
        works[i].doneLock = bandLock;
        works[i].pending = &pending;
        thread_t thread = nullptr;
        bool started = false;
        if (bandLock) {
            IOLockLock(bandLock);
            ++pending;
            started = kernel_thread_start(copyBandThreadMain, &works[i], &thread) == KERN_SUCCESS;
            if (!started)
                --pending;
            IOLockUnlock(bandLock);
        }
        if (started) {
            thread_deallocate(thread);
        } else {
            composeBand(baseRows, cursorRows, haveBase, haveCursor, o, onPanel, works[i].rect, job, &results[i], bandLock, &pending);
        }
    }
    if (bandCount) {
        works[0].sample = sample;
        works[0].thumb = thumb;
        composeBand(baseRows, cursorRows, haveBase, haveCursor, o, onPanel, works[0].rect, job, &results[0], bandLock, &pending);
    }
    if (bandLock) {
        IOLockLock(bandLock);
        while (pending)
            IOLockSleep(bandLock, &pending, THREAD_UNINT);
        IOLockUnlock(bandLock);
        IOLockFree(bandLock);
    }
    uint64_t slowestRowNs = 0;
    for (unsigned i = 0; i < bandCount; i++) {
        const BandResult &result = results[i];
        const uint64_t rowNs = works[i].rect.h > 0 ? (result.readNs + result.convertNs + result.writeNs) / uint64_t(works[i].rect.h) : 0;
        if (full && rowNs > slowestRowNs)
            slowestRowNs = rowNs;
        fBeamWaitNs += result.beamNs;
        readNs += result.readNs;
        convertNs += result.convertNs;
        writeNs += result.writeNs;
        stats.samples += result.stats.samples;
        stats.lit += result.stats.lit;
        stats.raw += result.stats.raw;
        stats.red += result.stats.red;
        stats.green += result.stats.green;
        stats.blue += result.stats.blue;
        if (result.stats.centre || (stats.centre == 0 && result.stats.samples))
            stats.centre = result.stats.centre;
        aborted |= result.aborted;
    }
    if (full && slowestRowNs && !aborted)
        fBeamRowNs = slowestRowNs > fBeamRowNs ? slowestRowNs : (fBeamRowNs * 15 + slowestRowNs) / 16;
    if (sample && !aborted) {
        __asm__ volatile("dsb sy" ::: "memory");
        for (uint64_t y = 0; y < height; y += kSampleStep) {
            const uint32_t *row = reinterpret_cast<const uint32_t *>(fScanout + y * fVideo.v_rowBytes);
            sampleRow(row, nullptr, 4, y, width, height, stats, thumb);
        }
    }
    if (plan.damage && !refresh && !aborted && haveBase)
        auditDamage(plan, baseRows, baseMap.cached, onPanel);
    if (aborted)
        return true;
    *copied = bandCount != 0;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    if (plan.damage) {
        if (refresh) {
            fDamageRefreshes++;
            return false;
        }
        fDamageCopies++;
        fDamageNs += ns;
        if (ns > fDamageMaxNs)
            fDamageMaxNs = ns;
        fDamagePixels += uint64_t(gopcompose::planArea(plan));
        return false;
    }
    if (!full) {
        fCursorJobs++;
        fCursorNs += ns;
        if (ns > fCursorMaxNs)
            fCursorMaxNs = ns;
        return false;
    }
    fCopies++;
    fCopyNs += ns;
    if (ns > fCopyMaxNs)
        fCopyMaxNs = ns;
    if (fCopyAB && haveBase) {
        const unsigned m = baseMap.cached ? 1 : 0;
        fAbReads[m]++;
        fAbReadNs[m] += readNs - abReadBefore;
        fAbCopyNs[m] += ns;
    }
    const uint32_t format = haveBase ? baseRows.format : 0;
    if (first && haveBase)
        GOPLOG("first copy %llux%llu format %#x into the framebuffer in %llu us\n", width, height, format, ns / 1000);
    if (thumb) {
        logThumbnail(stats, width, height, format, refresh);
        uint64_t period;
        nanoseconds_to_absolutetime(static_cast<uint64_t>(fThumbPeriod) * 1000000000ULL, &period);
        fThumbNext = mach_absolute_time() + period;
        fThumbRequested = false;
        if (fThumbLimit && ++fThumbsTaken >= fThumbLimit) {
            fThumbPeriod = 0;
            GOPLOG("%u thumbnails taken, no more this boot (native-gop-display-thumbs)\n", fThumbsTaken);
        }
    }
    if (refresh)
        return false;
    const uint64_t samples = stats.samples ? stats.samples : 1;
    fLastLitPerMille = stats.lit * 1000 / samples;
    fLastMean = (stats.red / samples) << 16 | (stats.green / samples) << 8 | stats.blue / samples;
    fLastCenter = stats.centre;
    if (!fFirstLitLogged && stats.samples && fLastLitPerMille >= 500) {
        fFirstLitLogged = true;
        uint64_t nowNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
        const uint64_t nowMs = nowNs / 1000000ull;
        GOPLOG("first lit frame: frame %llu, %llu.%llu%% non-black, mean #%06llx, at %llu ms (%llu ms after the first frame)\n", fFrames,
              fLastLitPerMille / 10, fLastLitPerMille % 10, fLastMean, nowMs,
              fFirstFrameMs && nowMs >= fFirstFrameMs ? nowMs - fFirstFrameMs : 0);
    }
    if (haveBase && format != gopcompose::kFormatBGRA && (fFrames <= 8 || fFrames % 50 == 0))
        GOPLOG("frame %llu: %llu of %llu sampled pixels non-black, %llu nonzero in the source, centre #%06x\n", fFrames,
              stats.lit, stats.samples, stats.raw, stats.centre);
    return false;
}

void NativeGopDisplay::auditDamage(const gopcompose::Plan &plan, const gopcompose::RowSource &base, bool cached, const Rect &cursorNow)
{
    Rect exclude[5];
    unsigned excluded = 0;
    for (unsigned i = 0; i < plan.count && i < 3; i++)
        exclude[excluded++] = plan.rect[i];
    exclude[excluded++] = fPanel.cursor;
    exclude[excluded++] = cursorNow;
    const gopcompose::AuditPoints points = gopcompose::auditPoints(fAuditState, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height),
                                                                  exclude, excluded);
    unsigned bad = 0;
    for (unsigned i = 0; i < points.count; i++) {
        const int32_t x = points.x[i], y = points.y[i];
        if (cached && uint32_t(x) < base.width && uint32_t(y) < base.height)
            invalidateForRead(base.bytes + uint64_t(y) * base.rowBytes + uint64_t(x) * gopcompose::bytesPerPixel(base.format),
                              gopcompose::bytesPerPixel(base.format));
        const uint32_t count = gopcompose::readBaseSpan(fLine, fRow, y, x, x + 1, &base);
        gopcompose::convertBaseSpan(fLine, fRow, x, x + 1, count, &base, *fTables, fScanoutFormat);
        const uint32_t wanted = fLine[x];
        const uint32_t shown = reinterpret_cast<const volatile uint32_t *>(fScanout + uint64_t(y) * fVideo.v_rowBytes)[x];
        if (shown != wanted && !bad++) {
            fAuditX = x;
            fAuditY = y;
            fAuditShown = shown;
            fAuditWanted = wanted;
        }
    }
    fAuditSamples += points.count;
    fAuditMismatches += bad;
    if (bad) {
        fAuditFailedNow = true;
        fAuditBad = bad;
        fAuditCount = points.count;
    }
}

void NativeGopDisplay::sampleRow(const uint32_t *line, const uint8_t *source, unsigned pixelBytes, uint64_t y, uint64_t width,
                                 uint64_t height, FrameStats &stats, bool thumb)
{
    const uint64_t centreY = height / 2 / kSampleStep * kSampleStep, centreX = width / 2 / kSampleStep * kSampleStep;
    const uint64_t cellRow = y * kThumbRows / height;
    for (uint64_t x = 0; x < width; x += kSampleStep) {
        const uint32_t pixel = fScanoutFormat == gopcompose::ScanoutFormat::Rgb10 ? gopcompose::reduceRgb10(line[x]) : line[x];
        const uint32_t red = pixel >> 16 & 255, green = pixel >> 8 & 255, blue = pixel & 255;
        stats.samples++;
        stats.red += red;
        stats.green += green;
        stats.blue += blue;
        const uint32_t brightest = red > green ? (red > blue ? red : blue) : (green > blue ? green : blue);
        stats.lit += brightest > 8;
        if (source)
            stats.raw += pixelBytes == 8 ? *reinterpret_cast<const uint64_t *>(source + x * 8) != 0
                                         : *reinterpret_cast<const uint32_t *>(source + x * 4) != 0;
        else
            stats.raw += (pixel & 0xffffff) != 0;
        if (y == centreY && x == centreX)
            stats.centre = pixel & 0xffffff;
        if (thumb) {
            const uint64_t cell = cellRow * kThumbCols + x * kThumbCols / width;
            fThumbLuma[cell] += (54 * red + 183 * green + 19 * blue) >> 8;
            fThumbCount[cell]++;
        }
    }
}

void NativeGopDisplay::logThumbnail(const FrameStats &stats, uint64_t width, uint64_t height, uint32_t format, bool refresh)
{
    static const char kRamp[] = " .:-=+*#%@";
    const uint64_t samples = stats.samples ? stats.samples : 1, perMille = stats.lit * 1000 / samples;
    const uint64_t mean = (stats.red / samples) << 16 | (stats.green / samples) << 8 | stats.blue / samples;
    const char code[5] = {static_cast<char>(format >> 24), static_cast<char>(format >> 16), static_cast<char>(format >> 8),
                          static_cast<char>(format), 0};
    GOPLOG("thumb frame %llu%s: %llux%llu '%s', %llu.%llu%% non-black, mean #%06llx, centre #%06x, %ux%u cells of "
          "%llux%llu px, ramp \" .:-=+*#%%@\"\n", fFrames, refresh ? " (screen unchanged)" : "", width, height, code, perMille / 10,
          perMille % 10, mean, stats.centre, kThumbCols, kThumbRows, width / kThumbCols, height / kThumbRows);
    char text[kThumbCols + 1];
    for (unsigned row = 0; row < kThumbRows; row++) {
        for (unsigned column = 0; column < kThumbCols; column++) {
            const unsigned cell = row * kThumbCols + column;
            const uint32_t luma = fThumbCount[cell] ? fThumbLuma[cell] / fThumbCount[cell] : 0;
            text[column] = kRamp[luma * 10 / 256];
        }
        text[kThumbCols] = 0;
        GOPLOG("thumb %02u |%s|\n", row, text);
    }
}
