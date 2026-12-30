// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeGopInternal.h"

void NativeGopDisplay::beginModeSwitch()
{
    if (fVBL)
        fVBL->cancelTimeout();
    if (!fCopyLock)
        return;
    IOLockLock(fCopyLock);
    fModeSwitchPause = true;
    const bool hadDropped = fSlot.busy;
    const Job dropped = fSlot.job;
    if (hadDropped) {
        fSlot = {};
        fCompletion.cancel(fBusy, dropped.serial);
    }
    if (fBusy.refresh)
        __atomic_store_n(&fAbortSerial, fBusy.serial, __ATOMIC_RELEASE);
    while (fBusy.serial)
        IOLockSleep(fCopyLock, &fBusy, THREAD_UNINT);
    IOLockUnlock(fCopyLock);
    if (hadDropped)
        releaseJob(dropped);
    completeInFlight();
}

void NativeGopDisplay::endModeSwitch()
{
    IOLockLock(fCopyLock);
    fModeSwitchPause = false;
    IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
}

void NativeGopDisplay::releaseExternalLayers()
{
    fPanel = {};
    fCompleteFrameContent = 0;
    fPipe.refreshLeft = 0;
    fPipe.afterOff = true;
    for (const void *surface : fPipe.layers.surface)
        if (surface)
            reinterpret_cast<const OSObject *>(surface)->release();
    fPipe.layers = {};
    for (auto &read : fPipe.reads)
        read = {};
    __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
}

struct NativeGopDisplay::ExternalProperties {
    enum : unsigned {
        Attributes, Transport, Colors, Timings, Source, Scaling, Layers, Width, Height, Timing, RefreshHz,
        Mode, Connected, Format, Depth, Refresh, Count,
    };
    static constexpr const char *keys[Count] = {
        "DisplayAttributes", "Transport", "ColorElements", "TimingElements", "IOMFBMaxSrcPixels", "IOMFBScalingLimits",
        "IOMFBNumLayers", "DisplayWidth", "DisplayHeight", "DPTimingModeId", "NativeGopRefreshHz", "NativeGopExtMode",
        "NativeGopExtConnected", "NativeGopExtFormat", "NativeGopExtBpc", "IOMFBDisplayRefresh",
    };
    OSObject *next[Count]{};
    OSObject *previous[Count]{};
    gopdp::PropertyJournal<Count> journal;

    ~ExternalProperties()
    {
        for (unsigned i = 0; i < Count; ++i) {
            OSSafeReleaseNULL(next[i]);
            OSSafeReleaseNULL(previous[i]);
        }
    }
    void snapshot(NativeGopDisplay &display)
    {
        for (unsigned i = 0; i < Count; ++i)
            previous[i] = display.copyProperty(keys[i]);
    }
    bool install(NativeGopDisplay &display)
    {
        return journal.install([&](unsigned i) {
            if (i == Refresh)
                return iomfbSetDisplayRefreshProperties(&display);
            return next[i] && display.setProperty(keys[i], next[i]);
        });
    }
    bool restore(NativeGopDisplay &display)
    {
        return journal.restore([&](unsigned i) {
            if (previous[i])
                return display.setProperty(keys[i], previous[i]);
            display.removeProperty(keys[i]);
            return display.getProperty(keys[i]) == nullptr;
        });
    }
};

bool NativeGopDisplay::buildExternalProperties(ExternalProperties &properties, const gopext::ExtModeTable &table,
                                               const gopext::ExtMode &active, const baldurdp::BaldurDpDisplayInfo &info,
                                               uint8_t format, bool connected)
{
    const uint32_t width = active.desc.hActive, height = active.desc.vActive;
    auto *attributes = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8);
    auto *chromaticity = OSDictionary::withCapacity(3), *whitePoint = point(20493, 21561);
    auto *transport = OSDictionary::withCapacity(2), *sourceLimits = OSDictionary::withCapacity(7);
    auto *scalingLimits = OSDictionary::withCapacity(2), *numLayers = OSDictionary::withCapacity(1);
    auto *colors = OSArray::withCapacity(2), *timings = OSArray::withCapacity(table.count);
    auto *pipeWidths = OSArray::withCapacity(4), *pipeHeights = OSArray::withCapacity(4);
    OSObject *formats[2]{};
    bool done = false;
    do {
        if (!attributes || !product || !chromaticity || !whitePoint || !transport || !sourceLimits ||
            !scalingLimits || !numLayers || !colors || !timings || !pipeWidths || !pipeHeights || !table.count)
            break;
        uint8_t mask = 0;
        for (unsigned i = 0; i < table.count; ++i)
            mask |= table.modes[i].desc.formatMask;
        bool colorsOk = true;
        for (unsigned i = 0; i < 2; ++i) {
            if (!(mask & (1u << i)))
                continue;
            formats[i] = ioavColorWithCapabilities(2, i == baldurdp::kRgb10 ? 10 : 8, 0, 0, 0, 16,
                                                  false, nullptr, nullptr, nullptr, nullptr);
            if (!formats[i]) {
                colorsOk = false;
                break;
            }
            const uint32_t id = i == baldurdp::kRgb10 ? gopext::kRgb10ColorId : gopext::kRgb8ColorId;
            at<uint64_t>(formats[i], kElementID) = id;
            at<uint32_t>(formats[i], kElementScore) = id;
            if (!colors->setObject(formats[i])) {
                colorsOk = false;
                break;
            }
        }
        if (!colorsOk)
            break;
        bool timingsOk = true;
        for (unsigned i = 0; i < table.count; ++i) {
            const auto &mode = table.modes[i];
            uint8_t data[80]{};
            gopext::fillIoavTimingData(mode.desc, data);
            OSObject *timing = ioavTimingWithData(data, 2, 4);
            OSArray *timingColors = OSArray::withCapacity(2);
            bool added = timing && timingColors;
            if (added) {
                for (unsigned f = 0; f < 2 && added; ++f)
                    if (gopext::supportsFormat(mode.desc, f))
                        added = timingColors->setObject(formats[f]);
                if (added) {
                    at<uint64_t>(timing, kElementID) = mode.timingId;
                    at<uint32_t>(timing, kElementScore) = mode.score;
                    ioavTimingSetColorElements(timing, timingColors);
                    added = timings->setObject(timing);
                }
            }
            OSSafeReleaseNULL(timing);
            OSSafeReleaseNULL(timingColors);
            if (!added) {
                timingsOk = false;
                break;
            }
        }
        if (!timingsOk)
            break;
        char manufacturer[4], name[32];
        gopext::sanitizeMfgCode(info.mfgCode, manufacturer);
        gopext::sanitizeProductName(info.productName, name);
        const uint32_t widthMm = gopext::physicalSize(info.widthMm, gopext::kFallbackWidthMm);
        const uint32_t heightMm = gopext::physicalSize(info.heightMm, gopext::kFallbackHeightMm);
        if (!(appendString(product, "ManufacturerID", manufacturer) &&
              appendNumber(product, "LegacyManufacturerID", info.mfgId ? info.mfgId : 0x1614u) &&
              appendNumber(product, "ProductID", info.productId ? info.productId : 0x8751u) &&
              appendNumber(product, "SerialNumber", info.serialNumber ? info.serialNumber : ((width << 16) | height)) &&
              appendString(product, "ProductName", name) &&
              appendNumber(product, "WeekOfManufacture", info.mfgWeek ? info.mfgWeek : 1u) &&
              appendNumber(product, "YearOfManufacture", 1990u + (info.mfgYear ? info.mfgYear : 36u))))
            break;
        if (!(appendDictionary(chromaticity, "Red", point(41943, 21627)) &&
              appendDictionary(chromaticity, "Green", point(19661, 39322)) &&
              appendDictionary(chromaticity, "Blue", point(9830, 3932)) &&
              appendNumber(whitePoint, "Gamma", 144179)))
            break;
        if (!(attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) &&
              attributes->setObject("ProductAttributes", product) &&
              attributes->setObject("Chromaticity", chromaticity) &&
              attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanFalse) &&
              attributes->setObject("DefaultWhitePoint", whitePoint) &&
              attributes->setObject("SupportsStandby", kOSBooleanTrue) &&
              appendNumber(attributes, "ContinuousFrequencySupport", 3) &&
              appendNumber(attributes, "MaxHorizontalImageSize", (widthMm + 5) / 10) &&
              appendNumber(attributes, "MaxVerticalImageSize", (heightMm + 5) / 10) &&
              appendNumber(attributes, "NativeFormatHorizontalPixels", width) &&
              appendNumber(attributes, "NativeFormatVerticalPixels", height) &&
              appendNumber(attributes, "PreciseAspectRatio", (uint64_t(width) << 16) / height)))
            break;
        if (!(appendString(transport, "Upstream", "DisplayPort") && appendString(transport, "Downstream", "DisplayPort")))
            break;
        const uint64_t maxSrcTotal = uint64_t(gopext::kMaxSrcPipeWidth) * gopext::kMaxSrcPipeHeight;
        if (!(appendNumber(sourceLimits, "MaxSrcBufferWidth", 16384) &&
              appendNumber(sourceLimits, "MaxSrcBufferHeight", 16384) &&
              appendNumber(sourceLimits, "MaxSrcRectWidth", gopext::kMaxSrcPipeWidth) &&
              appendNumber(sourceLimits, "MaxSrcRectTotal", maxSrcTotal) &&
              appendNumber(sourceLimits, "IOMFBMaxCompressedSizeInBytes", 0)))
            break;
        for (unsigned i = 0; i < 4; ++i) {
            OSNumber *w = OSNumber::withNumber(i == 0 ? gopext::kMaxSrcPipeWidth : 0u, 32);
            OSNumber *h = OSNumber::withNumber(i == 0 ? gopext::kMaxSrcPipeHeight : 0u, 32);
            if (w) pipeWidths->setObject(w);
            if (h) pipeHeights->setObject(h);
            OSSafeReleaseNULL(w);
            OSSafeReleaseNULL(h);
        }
        if (!(pipeWidths->getCount() == 4 && pipeHeights->getCount() == 4 &&
              sourceLimits->setObject("MaxSrcRectWidthForPipe", pipeWidths) &&
              sourceLimits->setObject("MaxSrcRectHeightForPipe", pipeHeights) &&
              appendNumber(scalingLimits, "RGBLayer_MinScaleFraction", 4) &&
              appendNumber(scalingLimits, "RGBLayer_MaxScale", 4) &&
              appendNumber(numLayers, "MaxNumLayers", 1u, 32)))
            break;
        auto setObject = [&](unsigned index, OSObject *value) {
            value->retain();
            properties.next[index] = value;
        };
        setObject(ExternalProperties::Attributes, attributes);
        setObject(ExternalProperties::Transport, transport);
        setObject(ExternalProperties::Colors, colors);
        setObject(ExternalProperties::Timings, timings);
        setObject(ExternalProperties::Source, sourceLimits);
        setObject(ExternalProperties::Scaling, scalingLimits);
        setObject(ExternalProperties::Layers, numLayers);
        setObject(ExternalProperties::Connected, connected ? kOSBooleanTrue : kOSBooleanFalse);
        properties.next[ExternalProperties::Width] = OSNumber::withNumber(width, 32);
        properties.next[ExternalProperties::Height] = OSNumber::withNumber(height, 32);
        properties.next[ExternalProperties::Timing] = OSNumber::withNumber(active.timingId, 32);
        properties.next[ExternalProperties::RefreshHz] = OSNumber::withNumber(active.refreshHz, 32);
        properties.next[ExternalProperties::Depth] = OSNumber::withNumber(connected ? (format == baldurdp::kRgb10 ? 10 : 8) : 0, 32);
        properties.next[ExternalProperties::Format] =
            OSString::withCString(connected ? (format == baldurdp::kRgb10 ? "ARGB2101010" : "BGRA8") : "disconnected");
        char modeName[64];
        snprintf(modeName, sizeof(modeName), "%ux%u@%uHz (%u modes)", width, height, active.refreshHz, table.count);
        properties.next[ExternalProperties::Mode] = OSString::withCString(connected ? modeName : "disconnected");
        done = true;
        for (unsigned i = 0; i < ExternalProperties::Refresh; ++i)
            if (!properties.next[i])
                done = false;
    } while (false);
    OSSafeReleaseNULL(attributes);
    OSSafeReleaseNULL(product);
    OSSafeReleaseNULL(chromaticity);
    OSSafeReleaseNULL(whitePoint);
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(sourceLimits);
    OSSafeReleaseNULL(scalingLimits);
    OSSafeReleaseNULL(numLayers);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(pipeWidths);
    OSSafeReleaseNULL(pipeHeights);
    for (auto *&color : formats)
        OSSafeReleaseNULL(color);
    return done;
}

bool NativeGopDisplay::publishExternalPlaceholder()
{
    ExternalProperties properties;
    const auto &mode = fExtModes.modes[0];
    if (!buildExternalProperties(properties, fExtModes, mode, {}, baldurdp::kRgb8, false))
        return false;
    properties.snapshot(*this);
    if (!properties.install(*this)) {
        properties.restore(*this);
        return false;
    }
    at<uint32_t>(this, kDisplayWidth) = mode.desc.hActive;
    at<uint32_t>(this, kDisplayHeight) = mode.desc.vActive;
    fActiveTimingID = mode.timingId;
    return true;
}

void NativeGopDisplay::dpHotplugCallback(void *context, uint32_t, uint32_t state)
{
    auto *self = static_cast<NativeGopDisplay *>(context);
    gopcompose::Entry entry(self->fEntries);
    if (!entry)
        return;
    if (state == baldurdp::kStopped)
        __atomic_store_n(&self->fDpStopped, true, __ATOMIC_RELEASE);
    self->fDpEvent->interruptOccurred(nullptr, nullptr, 0);
}

void NativeGopDisplay::dpEventAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<NativeGopDisplay *>(owner);
    gopcompose::Entry entry(self->fEntries);
    if (entry)
        self->handleDpStateChange_gated();
}

void NativeGopDisplay::dpPollFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<NativeGopDisplay *>(owner);
    gopcompose::Entry entry(self->fEntries);
    if (!entry || self->fExtDpRegistered)
        return;
    if (self->tryRegisterDpService()) {
        self->handleDpStateChange_gated();
        return;
    }
    if (++self->fExtDpPollAttempts == 60)
        GOPLOG("external DP: waiting for a display contract provider\n");
    self->fDpPollTimer->setTimeoutMS(500);
}

bool NativeGopDisplay::tryRegisterDpService()
{
    if (fExtDpRegistered)
        return true;
    if (!fDpEvent || !fJobDone || !fDpRegisterSymbol || !fDpGetInfoSymbol || !fDpSetModeSymbol)
        return false;
    OSDictionary *match = IOService::serviceMatching(baldurdp::kDpServiceClass);
    fDpService = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (!fDpService)
        return false;
    fExtWindow.ownerId = 0;
    fExtWindow.flags = 0;
    const IOReturn rc = fDpService->callPlatformFunction(
        fDpRegisterSymbol, false, &fExtWindow, reinterpret_cast<void *>(sizeof(fExtWindow)), nullptr, nullptr);
    if (rc != kIOReturnSuccess || !fExtWindow.ownerId) {
        OSSafeReleaseNULL(fDpService);
        return false;
    }
    fExtAllocationReleasable = false;
    fExtDpRegistered = true;
    fExtDpPollAttempts = 0;
    if (fDpPollTimer)
        fDpPollTimer->cancelTimeout();
    GOPLOG("external DP: registered window %#llx +%#llx, kind %u owner %u\n",
           fExtBasePhys, fExtMaxBytes, fExtWindow.kind, fExtWindow.ownerId);
    return true;
}

bool NativeGopDisplay::unregisterDpService()
{
    if (!fExtDpRegistered)
        return true;
    auto registration = fExtWindow;
    registration.callback = nullptr;
    registration.context = nullptr;
    registration.flags = 0;
    const IOReturn rc = fDpService->callPlatformFunction(
        fDpRegisterSymbol, false, &registration, reinterpret_cast<void *>(sizeof(registration)), nullptr, nullptr);
    if (rc == kIOReturnSuccess && (registration.flags & baldurdp::kMayRelease))
        fExtAllocationReleasable = true;
    fExtWindow.ownerId = 0;
    fExtDpRegistered = false;
    return rc == kIOReturnSuccess;
}

void NativeGopDisplay::applyExtDisconnect_gated()
{
    const bool notify = fExtConnected;
    const bool hadModes = fExtActiveDpMode != baldurdp::kKeepActiveMode;
    fExtConnected = false;
    beginModeSwitch();
    releaseExternalLayers();
    fExtActiveDpMode = baldurdp::kKeepActiveMode;
    fExtActiveFormat = baldurdp::kInvalidFormat;
    fExtGeneration = 0;
    if (fExtIdentity)
        *fExtIdentity = {};
    fExtModes = gopext::fallbackExtModes(fExtMaxBytes);
    const auto &placeholder = fExtModes.modes[0];
    fActiveTimingID = placeholder.timingId;
    fVideo.v_width = placeholder.desc.hActive;
    fVideo.v_height = placeholder.desc.vActive;
    fVideo.v_rowBytes = placeholder.rowBytes;
    fScanoutFormat = gopcompose::ScanoutFormat::Rgb8;
    fWidthMM = gopext::kFallbackWidthMm;
    fHeightMM = gopext::kFallbackHeightMm;
    __atomic_store_n(&fRefreshHz, placeholder.refreshHz, __ATOMIC_RELEASE);
    __atomic_store_n(&fCalibratedPeriodAbs, 0, __ATOMIC_RELEASE);
    if (hadModes && (fEntries.closed() || !publishExternalPlaceholder())) {
        removeProperty("TimingElements");
        removeProperty("ColorElements");
        removeProperty("DisplayAttributes");
        removeProperty("DPTimingModeId");
        removeProperty("IOMFBDisplayRefresh");
        setProperty("NativeGopExtConnected", kOSBooleanFalse);
        setProperty("NativeGopExtMode", "disconnected");
        setProperty("NativeGopExtFormat", "disconnected");
        setProperty("NativeGopExtBpc", 0ULL, 32);
    }
    if (notify)
        hotPlug_notify(0);
    swap_begin_gated();
    wakeSwapWaiters();
    fVblStopped = true;
    fVBLDue = 0;
}

IOReturn NativeGopDisplay::switchExternalMode(const gopext::ExtModeTable &table, const gopext::ExtMode &mode,
                                              const baldurdp::BaldurDpDisplayInfo &info, uint8_t format)
{
    if (!fExtDpRegistered || !gopext::supportsFormat(mode.desc, format) ||
        (format == baldurdp::kRgb10 && fExtWindow.kind != baldurdp::kReservedWindow) ||
        !baldurdp::validFrame(fExtWindow, mode.desc.hActive, mode.desc.vActive, mode.rowBytes))
        return kIOReturnBadArgument;
    ExternalProperties properties;
    if (!buildExternalProperties(properties, table, mode, info, format, true))
        return kIOReturnNoResources;
    properties.snapshot(*this);
    baldurdp::BaldurDpModeRequest request{sizeof(request), baldurdp::kContractVersion, fExtWindow.ownerId,
                                       info.generation, 0, mode.dpModeIndex, format};
    baldurdp::Transaction transaction{};
    const bool wasConnected = fExtConnected;
    const bool sameGeneration = wasConnected && fExtGeneration == info.generation;
    bool preserve = false;
    bool sameSink = sameGeneration;
    const bool sameGeometry = fVideo.v_width == mode.desc.hActive && fVideo.v_height == mode.desc.vActive &&
                              fVideo.v_rowBytes == mode.rowBytes;
    const auto target = format == baldurdp::kRgb10 ? gopcompose::ScanoutFormat::Rgb10 : gopcompose::ScanoutFormat::Rgb8;
    IOReturn error = kIOReturnError;
    uint32_t failureStage = 0;
    const auto outcome = gopdp::runTransaction(
        [&](uint32_t operation) {
            if (fEntries.closed() && operation != baldurdp::kCommit && operation != baldurdp::kAbort &&
                operation != baldurdp::kDiscard) {
                if (!failureStage) {
                    error = kIOReturnOffline;
                    failureStage = operation;
                }
                return false;
            }
            const bool stoppingAbort = fEntries.closed() && operation == baldurdp::kAbort;
            if (stoppingAbort)
                operation = baldurdp::kDiscard;
            request.operation = operation;
            const IOReturn rc = fDpService->callPlatformFunction(
                fDpSetModeSymbol, false, &request, reinterpret_cast<void *>(sizeof(request)),
                &transaction, reinterpret_cast<void *>(sizeof(transaction)));
            if (rc != kIOReturnSuccess && !failureStage) {
                error = rc;
                failureStage = operation;
            }
            return rc == kIOReturnSuccess && !stoppingAbort;
        },
        [&] { beginModeSwitch(); },
        [&] {
            if (fEntries.closed())
                return gopdp::Pixels::Untouched;
            preserve = wasConnected && sameGeometry && (transaction.flags & baldurdp::kMayPreserveFrame);
            sameSink = sameSink || preserve;
            if (preserve && target == fScanoutFormat)
                return gopdp::Pixels::Untouched;
            initDynamicScanout();
            gopdp::replaceFrame(fScanout, mode.rowBytes, mode.desc.vActive, target, preserve);
            __asm__ volatile("dsb sy" ::: "memory");
            return gopdp::Pixels::Modified;
        },
        [&] {
            fExtRefreshCandidate = &table;
            const bool ok = properties.install(*this);
            if (!ok) failureStage = baldurdp::kPublish;
            fExtRefreshCandidate = nullptr;
            return ok;
        },
        [&] { return properties.restore(*this); },
        [&] {
            Job job;
            fPipe.snapshot(job);
            bool covered = false;
            if (!sameGeneration || !fCompleteFrameContent || job.content != fCompleteFrameContent ||
                !waitJobSources(job, covered))
                return false;
            job.kind = Job::kFull;
            job.serial = 0;
            gopcompose::Plan full;
            full.count = 1;
            full.full = true;
            full.rect[0] = gopcompose::panelRect(fVideo.v_width, fVideo.v_height);
            auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
            auto *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
            gopcompose::Overlay overlay;
            overlayOf(cursor, job.x1, job.y1, &overlay);
            const auto onPanel = gopcompose::overlayOnPanel(overlay, fVideo.v_width, fVideo.v_height);
            bool copied = false;
            return !compose(full, job, base, cursor, overlay, onPanel, &copied) && copied;
        });
    if (outcome != gopdp::Outcome::Committed) {
        GOPLOG("external DP: mode %u format %u failed at stage %u (%#x, outcome %u)\n",
               mode.dpModeIndex, format, failureStage, error, static_cast<unsigned>(outcome));
        if (sameGeneration && (outcome == gopdp::Outcome::Restored || outcome == gopdp::Outcome::Rejected)) {
            if (outcome == gopdp::Outcome::Restored) {
                endModeSwitch();
                if (fDisplayOn)
                    swap_begin_gated();
            }
        } else {
            applyExtDisconnect_gated();
        }
        return error;
    }

    fExtModes = table;
    if (!fExtIdentity)
        fExtIdentity = static_cast<baldurdp::BaldurDpDisplayInfo *>(IOMallocZero(sizeof(baldurdp::BaldurDpDisplayInfo)));
    if (fExtIdentity)
        *fExtIdentity = info;
    fExtGeneration = info.generation;
    fExtActiveDpMode = mode.dpModeIndex;
    fExtActiveFormat = format;
    fScanoutFormat = target;
    fExtConnected = true;
    fActiveTimingID = mode.timingId;
    fVideo.v_width = mode.desc.hActive;
    fVideo.v_height = mode.desc.vActive;
    fVideo.v_rowBytes = mode.rowBytes;
    fVideo.v_depth = 32;
    at<uint32_t>(this, kDisplayWidth) = mode.desc.hActive;
    at<uint32_t>(this, kDisplayHeight) = mode.desc.vActive;
    fWidthMM = gopext::physicalSize(info.widthMm, gopext::kFallbackWidthMm);
    fHeightMM = gopext::physicalSize(info.heightMm, gopext::kFallbackHeightMm);
    fLastShape = 0;
    __atomic_store_n(&fRefreshHz, mode.refreshHz, __ATOMIC_RELEASE);
    __atomic_fetch_add(&fRefreshModeGen, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&fCalibratedPeriodAbs, 0, __ATOMIC_RELEASE);
    if (!sameSink)
        releaseExternalLayers();
    fPanel.current = false;
    fCompleteFrameContent = 0;
    endModeSwitch();
    if (sameSink && (!sameGeometry || !preserve)) {
        Job redraw;
        if (fPipe.forcedRefreshJob(&redraw))
            queueRefresh(redraw);
    }
    if (!wasConnected || !sameGeneration)
        hotPlug_notify(1);
    if (fDisplayOn)
        swap_begin_gated();
    GOPLOG("external DP: mode %u gen %u %ux%u@%u Hz RGB%u stride %u\n", mode.dpModeIndex, info.generation,
           mode.desc.hActive, mode.desc.vActive, mode.refreshHz, format == baldurdp::kRgb10 ? 10u : 8u, mode.rowBytes);
    return kIOReturnSuccess;
}

void NativeGopDisplay::applyExtConnect_gated(const baldurdp::BaldurDpDisplayInfo &info, uint32_t preferredIndex)
{
    if (fExtConnected && info.generation == fExtGeneration)
        return;
    static uint32_t nextTiming = kTimingID;
    uint32_t first = __atomic_load_n(&nextTiming, __ATOMIC_RELAXED);
    while (first <= UINT32_MAX - baldurdp::kMaxModes &&
           !__atomic_compare_exchange_n(&nextTiming, &first, first + baldurdp::kMaxModes, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (first > UINT32_MAX - baldurdp::kMaxModes) {
        applyExtDisconnect_gated();
        return;
    }
    const gopext::ExtModeTable table = gopext::buildExtModes(info, fExtMaxBytes, first);
    if (!table.count) {
        applyExtDisconnect_gated();
        return;
    }
    unsigned selected = table.initialIdx;
    for (unsigned i = 0; i < table.count; ++i)
        if (table.modes[i].dpModeIndex == preferredIndex) {
            selected = i;
            break;
        }
    const auto &mode = table.modes[selected];
    const uint8_t format = info.state == baldurdp::kActive && info.activeModeIdx == mode.dpModeIndex &&
                           gopext::supportsFormat(mode.desc, info.activeFormat) ? info.activeFormat : mode.desc.preferredFormat;
    if (switchExternalMode(table, mode, info, format) != kIOReturnSuccess && fExtConnected && info.generation != fExtGeneration)
        applyExtDisconnect_gated();
}

void NativeGopDisplay::handleDpStateChange_gated()
{
    if (!fExternalDp || !fExtDpRegistered)
        return;
    if (__atomic_exchange_n(&fDpStopped, false, __ATOMIC_ACQ_REL)) {
        applyExtDisconnect_gated();
        fExtDpRegistered = false;
        fExtWindow.ownerId = 0;
        OSSafeReleaseNULL(fDpService);
        if (fDpPollTimer)
            fDpPollTimer->setTimeoutMS(500);
        return;
    }
    baldurdp::BaldurDpDisplayInfo info{};
    info.size = sizeof(info);
    info.version = baldurdp::kContractVersion;
    uint32_t preferred = baldurdp::kKeepActiveMode;
    const IOReturn rc = fDpService->callPlatformFunction(fDpGetInfoSymbol, false, &info,
        reinterpret_cast<void *>(sizeof(info)), reinterpret_cast<void *>(uintptr_t(fExtWindow.ownerId)), &preferred);
    if (rc == kIOReturnBusy)
        return;
    if (rc != kIOReturnSuccess || !gopext::validDisplayInfo(info) || info.state == baldurdp::kDisconnected) {
        applyExtDisconnect_gated();
        return;
    }
    if (info.state == baldurdp::kPending || info.state == baldurdp::kActive)
        applyExtConnect_gated(info, preferred);
}

IOReturn NativeGopDisplay::externalModeAction(OSObject *owner, void *colorId, void *timingId, void *, void *)
{
    auto *self = static_cast<NativeGopDisplay *>(owner);
    if (self->fEntries.closed())
        return kIOReturnOffline;
    const uint32_t id = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(timingId));
    const auto format = gopext::colorFormat(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(colorId)));
    const auto *mode = gopext::findExtModeByTimingId(self->fExtModes, id);
    if (!mode || !gopext::supportsFormat(mode->desc, format))
        return kIOReturnBadArgument;
    if (!self->fExtConnected)
        return mode->dpModeIndex == baldurdp::kKeepActiveMode ? kIOReturnSuccess : kIOReturnOffline;
    if (self->fModeSwitchPause)
        return kIOReturnBusy;
    if (id == self->fActiveTimingID && format == self->fExtActiveFormat)
        return kIOReturnSuccess;
    if (!self->fExtIdentity)
        return kIOReturnNoMemory;
    return self->switchExternalMode(self->fExtModes, *mode, *self->fExtIdentity, format);
}
