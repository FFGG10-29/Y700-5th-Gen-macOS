// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeGopInternal.h"

bool appendNumber(OSDictionary *dictionary, const char *key, uint64_t value, unsigned bits)
{
    OSNumber *number = OSNumber::withNumber(value, bits);
    bool done = number && dictionary->setObject(key, number);
    OSSafeReleaseNULL(number);
    return done;
}

bool appendString(OSDictionary *dictionary, const char *key, const char *value)
{
    OSString *string = OSString::withCString(value);
    bool done = string && dictionary->setObject(key, string);
    OSSafeReleaseNULL(string);
    return done;
}

bool appendDictionary(OSDictionary *dictionary, const char *key, OSDictionary *value)
{
    bool done = value && dictionary->setObject(key, value);
    OSSafeReleaseNULL(value);
    return done;
}

OSDictionary *point(uint32_t x, uint32_t y)
{
    OSDictionary *dictionary = OSDictionary::withCapacity(3);
    if (dictionary && !(appendNumber(dictionary, "X", x) && appendNumber(dictionary, "Y", y)))
        OSSafeReleaseNULL(dictionary);
    return dictionary;
}

static bool appendTiming(OSArray *timings, OSArray *colors, uint32_t id, uint32_t score, uint32_t width, uint32_t height,
                         unsigned hz, const sm8750dpu::Mode *mode)
{
    const uint32_t hsync = mode ? mode->hsync : 32, hbp = mode ? mode->hbp : 80, hfp = mode ? mode->hfp : 48;
    const uint32_t vsync = mode ? mode->vsync : 6, vbp = mode ? mode->vbp : 14, vfp = mode ? mode->vfp : 3;
    const uint32_t htotal = width + hsync + hbp + hfp, vtotal = height + vsync + vbp + vfp;
    uint8_t data[80] = {};
    at<uint32_t>(data, 4) = htotal;
    at<uint32_t>(data, 8) = width;
    at<uint32_t>(data, 12) = hsync;
    at<uint32_t>(data, 16) = hbp;
    at<uint32_t>(data, 20) = hfp;
    at<uint32_t>(data, 28) = 1;
    at<uint32_t>(data, 36) = vtotal;
    at<uint32_t>(data, 40) = height;
    at<uint32_t>(data, 44) = vsync;
    at<uint32_t>(data, 48) = vbp;
    at<uint32_t>(data, 52) = vfp;
    at<uint32_t>(data, 56) = hz << 16;
    at<uint32_t>(data, 68) = static_cast<uint32_t>(static_cast<uint64_t>(htotal) * vtotal * hz);
    OSObject *timing = ioavTimingWithData(data, 2, 4);
    if (!timing)
        return false;
    at<uint64_t>(timing, kElementID) = id;
    at<uint32_t>(timing, kElementScore) = score;
    ioavTimingSetColorElements(timing, colors);
    const bool ok = timings->setObject(timing);
    timing->release();
    return ok;
}

bool NativeGopDisplay::createDisplayAttributes()
{
    uint64_t words[goprefresh::kWords] = {};
    get_timing_attributes_gated(reinterpret_cast<IOMFB::RefreshTimingAttributes *>(words), false);
    if (!iomfbSetDisplayRefreshProperties(this)) {
        GOPLOG("IOMFBDisplayRefresh (%u Hz) not published\n", fRefreshHz);
        return false;
    }
    if (fRefreshModeCount == 0) {
        fRefreshModeCount = goprefresh::buildRefreshModes(fBootRefreshHz, fMultiRefreshModes, kTimingID, fRefreshModes);
    }
    uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    bool done = false;
    OSDictionary *attributes = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8);
    OSDictionary *chromaticity = OSDictionary::withCapacity(3), *whitePoint = point(20493, 21561);
    OSDictionary *transport = OSDictionary::withCapacity(2), *sourceLimits = OSDictionary::withCapacity(5);
    OSDictionary *scalingLimits = OSDictionary::withCapacity(2), *numLayers = OSDictionary::withCapacity(1);
    OSArray *colors = OSArray::withCapacity(1), *timings = OSArray::withCapacity(fRefreshModeCount), *timingColors = OSArray::withCapacity(1);
    OSObject *color = ioavColorWithCapabilities(2, 8, 0, 0, 0, 16, false, nullptr, nullptr, nullptr, nullptr);
    do {
        if (!attributes || !product || !chromaticity || !whitePoint || !transport || !sourceLimits || !scalingLimits || !numLayers || !colors ||
            !timings || !timingColors || !color)
            break;
        at<uint64_t>(color, kElementID) = kColorID;
        at<uint32_t>(color, kElementScore) = kColorID;
        if (!colors->setObject(color) || !timingColors->setObject(color))
            break;
        const sm8750dpu::Mode *mode = &sm8750dpu::kModes[0];
        bool timingsOk = true;
        char rateList[64] = {};
        size_t rateUsed = 0;
        for (unsigned i = 0; i < fRefreshModeCount; ++i) {
            const goprefresh::RefreshMode &rm = fRefreshModes[i];
            if (!appendTiming(timings, timingColors, rm.timingId, rm.score, width, height, rm.hz, mode)) {
                timingsOk = false;
                break;
            }
            if (rateUsed < sizeof(rateList)) {
                const int n = snprintf(rateList + rateUsed, sizeof(rateList) - rateUsed, "%s%u", i ? "," : "", rm.hz);
                if (n > 0)
                    rateUsed += static_cast<size_t>(n);
            }
        }
        if (!timingsOk)
            break;
        setProperty("NativeGopSupportedHz", rateList);
        setProperty("NativeGopRefreshHz", uint64_t(fRefreshHz), 32);
        const uint64_t productID = fBuiltin ? sm8750dpu::kBuiltinProductId : sm8750dpu::kProductId;
        if (!(appendString(product, "ManufacturerID", "LEN") && appendNumber(product, "LegacyManufacturerID", 0x30ae) &&
              appendNumber(product, "ProductID", productID, fBuiltin ? 64 : 32) &&
              appendNumber(product, "SerialNumber", width << 16 | height) &&
              appendString(product, "ProductName", "Lenovo Legion Y700") &&
              appendNumber(product, "WeekOfManufacture", 1) && appendNumber(product, "YearOfManufacture", 2026)))
            break;
        if (!(appendDictionary(chromaticity, "Red", point(41943, 21627)) && appendDictionary(chromaticity, "Green", point(19661, 39322)) &&
              appendDictionary(chromaticity, "Blue", point(9830, 3932))))
            break;
        if (!appendNumber(whitePoint, "Gamma", 144179))
            break;
        if (!(attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) && attributes->setObject("ProductAttributes", product) &&
              attributes->setObject("Chromaticity", chromaticity) && attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanFalse) &&
              attributes->setObject("DefaultWhitePoint", whitePoint) && attributes->setObject("SupportsStandby", kOSBooleanTrue) &&
              appendNumber(attributes, "ContinuousFrequencySupport", 3) &&
              appendNumber(attributes, "MaxHorizontalImageSize", (fWidthMM + 5) / 10) &&
              appendNumber(attributes, "MaxVerticalImageSize", (fHeightMM + 5) / 10) &&
              appendNumber(attributes, "NativeFormatHorizontalPixels", width) && appendNumber(attributes, "NativeFormatVerticalPixels", height) &&
              appendNumber(attributes, "PreciseAspectRatio", (static_cast<uint64_t>(width) << 16) / height)))
            break;
        if (!(appendString(transport, "Upstream", "Other") && appendString(transport, "Downstream", "Other")))
            break;
        const uint64_t maxSrcTotal = uint64_t(sm8750dpu::kRenderMaxWidth) * sm8750dpu::kRenderMaxHeight;
        if (!(appendNumber(sourceLimits, "MaxSrcBufferWidth", 16384) && appendNumber(sourceLimits, "MaxSrcBufferHeight", 16384) &&
              appendNumber(sourceLimits, "MaxSrcRectWidth", 8192) && appendNumber(sourceLimits, "MaxSrcRectTotal", maxSrcTotal) &&
              appendNumber(sourceLimits, "IOMFBMaxCompressedSizeInBytes", 0)))
            break;
        OSArray *pipeWidths = OSArray::withCapacity(4), *pipeHeights = OSArray::withCapacity(4);
        if (!pipeWidths || !pipeHeights) {
            OSSafeReleaseNULL(pipeWidths);
            OSSafeReleaseNULL(pipeHeights);
            break;
        }
        for (unsigned i = 0; i < 4; ++i) {
            const uint32_t pw = i == 0 ? sm8750dpu::kRenderMaxWidth : (i == 1 && fHwCursor) ? 512u : 0u;
            const uint32_t ph = i == 0 ? sm8750dpu::kRenderMaxHeight : (i == 1 && fHwCursor) ? 512u : 0u;
            OSNumber *w = OSNumber::withNumber(pw, 32);
            OSNumber *h = OSNumber::withNumber(ph, 32);
            if (w) pipeWidths->setObject(w);
            if (h) pipeHeights->setObject(h);
            OSSafeReleaseNULL(w);
            OSSafeReleaseNULL(h);
        }
        const bool pipeLimits = pipeWidths->getCount() == 4 && pipeHeights->getCount() == 4 &&
                                sourceLimits->setObject("MaxSrcRectWidthForPipe", pipeWidths) &&
                                sourceLimits->setObject("MaxSrcRectHeightForPipe", pipeHeights);
        OSSafeReleaseNULL(pipeWidths);
        OSSafeReleaseNULL(pipeHeights);
        if (!pipeLimits)
            break;
        if (!(appendNumber(scalingLimits, "RGBLayer_MinScaleFraction", 4) && appendNumber(scalingLimits, "RGBLayer_MaxScale", 4)))
            break;
        const uint32_t maxLayers = fHwCursor ? 2u : 1u;
        if (!appendNumber(numLayers, "MaxNumLayers", maxLayers, 32) || !setProperty("IOMFBNumLayers", numLayers))
            break;
        setProperty("IOMFBRGBMultiPlaneSupportKey", kOSBooleanFalse);
        setProperty("IOMFBRGBSupportsCursorOnSCLregionKey", fHwCursor ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("IOMFBYUVSupportKey", kOSBooleanFalse);
        setProperty("IOMFBYUV420UnSupported", kOSBooleanTrue);
        setProperty("IOMFBYUVPackedUnSupported", kOSBooleanTrue);
        setProperty("IOMFBUUID", "4E474F50-4449-5350-0000-000000008750");
        setProperty("external", !fBuiltin);
        setProperty("primary", 0ULL, 32);
        done = setProperty("DisplayAttributes", attributes) && setProperty("Transport", transport) &&
            setProperty("ColorElements", colors) && setProperty("TimingElements", timings) &&
            setProperty("IOMFBMaxSrcPixels", sourceLimits) && setProperty("IOMFBScalingLimits", scalingLimits);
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
    OSSafeReleaseNULL(timingColors);
    OSSafeReleaseNULL(color);
    if (!done || set_digital_out_mode(kColorID, kTimingID) != kIOReturnSuccess) {
        GOPLOG("createDisplayAttributes failed (%s)\n", done ? "set_digital_out_mode" : "an element or a property");
        return false;
    }
    GOPLOG("layer policy: IOMFBNumLayers MaxNumLayers=%u (32-bit); %s; yuv=0\n",
           fHwCursor ? 2u : 1u, fHwCursor ? "base + hw cursor plane (512x512)" : "single composed plane");
    if (fBuiltin && fFlipMode && !setProperty("hardware-scale-api", uint64_t(kSm8750DpuFlipVersion), 32))
        return false;
    return true;
}

IOReturn NativeGopDisplay::get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *attributes, bool fixed) const
{
    uint64_t *words = reinterpret_cast<uint64_t *>(attributes);
    auto nsToAbs = [](uint64_t ns) { uint64_t abs = 0; nanoseconds_to_absolutetime(ns, &abs); return abs; };
    if (fExternalDp) {
        const auto &table = fExtRefreshCandidate ? *fExtRefreshCandidate : fExtModes;
        const gopext::RefreshBounds bounds = gopext::extRefreshBounds(table, fExtRefreshCandidate || fExtConnected);
        if (!words || !gopext::rangeRefreshAttributes(bounds.minHz, bounds.maxHz, nsToAbs, words))
            return 0;
        if (++fTimingAttributeCalls <= 6)
            GOPLOG("external DP get_timing_attributes_gated(fixed %d): %u..%u Hz\n", fixed, bounds.minHz, bounds.maxHz);
        return 1;
    }
    const uint32_t hz = __atomic_load_n(&fRefreshHz, __ATOMIC_ACQUIRE);
    if (!words || !goprefresh::fixedAttributes(hz, nsToAbs, words))
        return 0;
    if (++fTimingAttributeCalls <= 6)
        GOPLOG("get_timing_attributes_gated(fixed %d): %u Hz, min = max %#llx\n", fixed, hz,
               static_cast<unsigned long long>(words[goprefresh::kMinFixed]));
    return 1;
}

IOReturn NativeGopDisplay::set_digital_out_mode(unsigned int colorID, unsigned int timingID)
{
    gopcompose::Entry entry(fEntries);
    if (!entry)
        return kIOReturnOffline;
    if (fExternalDp) {
        auto *loop = getWorkLoop();
        if (!loop)
            return kIOReturnNotReady;
        return loop->runAction(externalModeAction, this, reinterpret_cast<void *>(uintptr_t(colorID)),
                               reinterpret_cast<void *>(uintptr_t(timingID)));
    }
    if (colorID != kColorID)
        return kIOReturnBadArgument;
    const goprefresh::RefreshMode *spec = goprefresh::findRefreshModeByTimingId(fRefreshModes, fRefreshModeCount, timingID);
    if (!spec)
        return kIOReturnBadArgument;
    at<uint32_t>(this, kDisplayWidth) = static_cast<uint32_t>(fVideo.v_width);
    at<uint32_t>(this, kDisplayHeight) = static_cast<uint32_t>(fVideo.v_height);
    setProperty("DisplayWidth", fVideo.v_width, 32);
    setProperty("DisplayHeight", fVideo.v_height, 32);
    if (!setProperty("DPTimingModeId", timingID, 32))
        return kIOReturnNoResources;
    fActiveTimingID = timingID;
    const uint32_t oldHz = __atomic_load_n(&fRefreshHz, __ATOMIC_ACQUIRE);
    if (spec->hz != oldHz) {
        __atomic_store_n(&fRefreshHz, spec->hz, __ATOMIC_RELEASE);
        __atomic_fetch_add(&fRefreshModeGen, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&fCalibratedPeriodAbs, 0, __ATOMIC_RELEASE);
        (void)iomfbSetDisplayRefreshProperties(this);
        setProperty("NativeGopRefreshHz", uint64_t(spec->hz), 32);
        GOPLOG("set_digital_out_mode: timingID=%u -> %u Hz (was %u Hz)\n", timingID, spec->hz, oldHz);
    }
    if (fDpuNightShift)
        nightShiftCall("Sm8750DpuNightShiftModeSet");
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::get_dot_pitch(unsigned int *pitch)
{
    *pitch = gopdisplay::dotsPerInch(static_cast<uint32_t>(fVideo.v_width), fWidthMM);
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::verify_swap(IOMFBSwapIORequest *)
{
    if (!fSubmitted++)
        GOPLOG("first swap submitted\n");
    return 1;
}
IOReturn NativeGopDisplay::swap_layer_map(IOMFBSwapIORequest *, unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::set_display_device(unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::get_gamma_table(IOMFBGammaTable *) {return kIOReturnUnsupported;}

IOReturn NativeGopDisplay::set_gamma_table(IOMFBGammaTable *table)
{
    if (!table)
        return kIOReturnBadArgument;
    if (!fDpuPcc)
        return kIOReturnUnsupported;
    const uint32_t *w = reinterpret_cast<const uint32_t *>(table);
    const unsigned words = fDpuPcc >= 2 ? kGammaWords : 16;
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < words; i++)
        hash = (hash ^ w[i]) * 16777619u;
    fGammaCalls++;
    if (fGammaChanges && hash == fGammaHash)
        return fGammaResult;
    fGammaHash = hash;
    if (++fGammaChanges <= 8 || fGammaChanges % 100 == 0)
        GOPLOG("set_gamma_table #%u (call %u): %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x%s\n",
              fGammaChanges, fGammaCalls, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14],
              w[15], fDpuPcc >= 2 ? " (771 words handed over)" : "");
    IOService *dpu = dpuService(true);
    fGammaResult = dpu ? dpu->callPlatformFunction("Sm8750DpuGammaTable", false, const_cast<uint32_t *>(w),
                                                   reinterpret_cast<void *>(uintptr_t(fDpuPcc >= 2 ? kGammaWords : 0)), nullptr, nullptr)
                       : kIOReturnNotReady;
    return fGammaResult;
}
IOReturn NativeGopDisplay::set_color_remap_mode(DisplayColorRemapMode mode)
{
    fColorRemapMode = mode;
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::get_color_remap_mode(DisplayColorRemapMode *mode) const
{
    *mode = fColorRemapMode;
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::swap_set_color_matrix(IOMFBColorFixedMatrix *matrix, IOMFBColorMatrixFunction function, unsigned int arg)
{
    uint64_t raw[9];
    const uint32_t f = static_cast<uint32_t>(function);
    switch (gopcolor::planSwapColorMatrix(matrix, NATIVE_GOP_IOMFB_ABI == 2, fDpuPcc != 0, f, arg, raw)) {
    case gopcolor::SwapColorMatrixAction::unsupported:
        return kIOReturnUnsupported;
    case gopcolor::SwapColorMatrixAction::noopIdentity:
        return kIOReturnSuccess;
    case gopcolor::SwapColorMatrixAction::forwardToPcc:
        break;
    }
    const uint32_t slot = f % kColorFunctions;
    fColorCalls++;
    if ((fColorSeen >> slot & 1) && fColorFunction[slot] == f && !memcmp(fColorLast[slot], raw, sizeof(raw)))
        return fColorResult[slot];
    fColorSeen |= 1u << slot;
    fColorFunction[slot] = f;
    memcpy(fColorLast[slot], raw, sizeof(raw));
    if (++fColorChanges <= 16 || fColorChanges % 100 == 0)
        GOPLOG("swap_set_color_matrix #%u (call %u): function %u arg %#x: %016llx %016llx %016llx | %016llx %016llx %016llx | "
              "%016llx %016llx %016llx\n", fColorChanges, fColorCalls, f, arg, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
              raw[8]);
    IOService *dpu = dpuService(true);
    fColorResult[slot] = dpu ? dpu->callPlatformFunction("Sm8750DpuColorMatrix", false, raw, reinterpret_cast<void *>(uintptr_t(f)),
                                                         reinterpret_cast<void *>(uintptr_t(arg)), nullptr)
                             : kIOReturnNotReady;
    return fColorResult[slot];
}

IOReturn NativeGopDisplay::nightShiftCall(const char *name, void *value)
{
    IOService *dpu = dpuService(true);
    return dpu ? dpu->callPlatformFunction(name, false, value, nullptr, nullptr, nullptr) : kIOReturnNotReady;
}

IOReturn NativeGopDisplay::set_matrix(unsigned int location, unsigned long long const (*matrix)[3][3])
{
    if (!fColorLog)
        return kIOReturnUnsupported;
    if (!matrix)
        return fDpuNightShift ? kIOReturnBadArgument : kIOReturnUnsupported;
    uint64_t m[9];
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned c = 0; c < 3; ++c)
            m[3 * r + c] = (*matrix)[r][c];
    const uint32_t hash = gopcolor::matrixHash(location, m);
    IOLockLock(fCopyLock);
    const uint32_t calls = ++fMatrixCalls;
    const bool changed = !fMatrixChanges || hash != fMatrixHash;
    if (changed) {
        fMatrixHash = hash;
        ++fMatrixChanges;
    }
    const uint32_t changes = fMatrixChanges;
    IOLockUnlock(fCopyLock);
    const IOReturn result = fDpuNightShift && location == gopcolor::kNightShiftLocation
        ? nightShiftCall("Sm8750DpuNightShiftMatrix", m) : kIOReturnUnsupported;
    if (changed && gopcolor::logged(changes)) {
        long long k[9];
        for (unsigned i = 0; i < 9; ++i)
            k[i] = static_cast<long long>(gopcolor::s3132ToMilli(m[i]));
        GOPLOG("set_matrix #%u (call %u): location %u, %s [%lld %lld %lld | %lld %lld %lld | %lld %lld %lld] (thousandths, [out][in]); "
               "raw %016llx %016llx %016llx | %016llx %016llx %016llx | %016llx %016llx %016llx; result %#x\n",
               changes, calls, location, gopcolor::shapeName(gopcolor::shape(m)), k[0], k[1], k[2], k[3], k[4], k[5], k[6],
               k[7], k[8], m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], result);
    }
    return result;
}
IOReturn NativeGopDisplay::setBrightnessCorrection(unsigned int value)
{
    if (!fColorLog)
        return kIOReturnUnsupported;
    IOLockLock(fCopyLock);
    const uint32_t calls = ++fCorrectionCalls;
    const bool changed = !fCorrectionChanges || value != fCorrectionLast;
    if (changed) {
        fCorrectionLast = value;
        ++fCorrectionChanges;
    }
    const uint32_t changes = fCorrectionChanges, matrixCalls = fMatrixCalls;
    IOLockUnlock(fCopyLock);
    const IOReturn result = fDpuNightShift ? nightShiftCall("Sm8750DpuNightShiftCorrection", reinterpret_cast<void *>(uintptr_t(value)))
                                           : kIOReturnUnsupported;
    if (changed && gopcolor::logged(changes))
        GOPLOG("setBrightnessCorrection #%u (call %u): %#x (%u thousandths, 16.16), matrix calls %u; result %#x\n", changes,
               calls, value, gopcolor::u1616ToMilli(value), matrixCalls, result);
    return result;
}

IOReturn NativeGopDisplay::set_notify_tag_mask_gated(IOMFB_NotificationType type, IOMFBNotifyRequest *request, unsigned int mask)
{
    if (type != 3)
        return kIOReturnBadArgument;
    at<uint32_t>(request, kNotifyMask) = mask;
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::supported_frame_info(unsigned int, unsigned int *, char (*)[64], unsigned int *) {return kIOReturnUnsupported;}
IOReturn NativeGopDisplay::factory_portal(void *, task *) {return kIOReturnUnsupported;}
IOReturn NativeGopDisplay::executeFactoryConfigurations_gated() {return kIOReturnUnsupported;}
IOReturn NativeGopDisplay::set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) {return kIOReturnSuccess;}

IOReturn NativeGopDisplay::notify_swap_done_gated(unsigned int swapID, ::SwapInfoBlob *, unsigned int *, unsigned int)
{
    finishSwap(swapID);
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    if (at<uint32_t>(swap, kSwapDropReasons)) {
        fPendingRelbufAbs = 0;
        return kIOReturnUnsupported;
    }
#if NATIVE_GOP_IOMFB_ABI == 2
    if (swapID) {
        const uint64_t shownAbs = fPendingRelbufAbs ? fPendingRelbufAbs : mach_absolute_time();
        (void)iomfbRelbufInfoDispatch(this, swapID, shownAbs, shownAbs);
    }
#endif
    fPendingRelbufAbs = 0;
    SwapInfo *info = &fSwapInfo[fSwapInfoWrite];
    *info = {swapID, {at<uint64_t>(this, kSwapInfoTime), 0, at<uint64_t>(swap, kSwapInfoA), at<uint32_t>(swap, kSwapInfoB), 0}};
    if (swapInfoHeld(this)) {
        fSwapInfoWrite = (fSwapInfoWrite + 1) % kSwapInfoRing;
        return kIOReturnSuccess;
    }
    for (; fSwapInfoRead != fSwapInfoWrite; fSwapInfoRead = (fSwapInfoRead + 1) % kSwapInfoRing)
        iomfbSwapInfoDispatch(this, &fSwapInfo[fSwapInfoRead]);
    iomfbSwapInfoDispatch(this, info);
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::do_swap_info_notify_gated(IOMFBNotifyRequest *request, const SwapInfoBlob *blob)
{
    const SwapInfo *info = reinterpret_cast<const SwapInfo *>(blob);
    uint32_t mask = at<uint32_t>(request, kNotifyMask);
    io_user_reference_t args[12] = {mask, info->swapID};
    unsigned count = 2;
    for (unsigned word = 0; word < 5; word++) {
        if (!(mask >> word & 1))
            continue;
        const uint64_t last = at<uint64_t>(request, kNotifyLastTime);
        uint64_t value = word == 1 ? (last && info->words[0] >= last ? info->words[0] - last : 0) : info->words[word];
        unsigned need = mask >> 31 ? 2 : 1;
        if (count + need > 12) {
            IOLog("IOMFB Packer put: ran out of space\n");
            continue;
        }
        if (need == 2) {
            args[count++] = static_cast<uint32_t>(value);
            args[count++] = value >> 32;
        } else {
            args[count++] = value;
        }
    }
    at<uint64_t>(request, kNotifyLastTime) = info->words[0];
    return userClientSendAsyncResult(&at<io_user_reference_t>(request, kNotifyAsyncReference), kIOReturnSuccess, args, count,
                                     kIOUserNotifyOptionCanDrop);
}
IOReturn NativeGopDisplay::notify_crc_ready_gated(unsigned int) {return kIOReturnSuccess;}
bool NativeGopDisplay::are_timings_enabled() const {return false;}
