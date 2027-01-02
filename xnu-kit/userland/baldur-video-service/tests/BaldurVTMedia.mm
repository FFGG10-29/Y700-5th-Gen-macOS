// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "BaldurVTMedia.h"
#include "../../../drivers/soc/video/vt/Sm8750VideoCodec.h"

#include <Foundation/Foundation.h>
#include <cstring>
#include <vector>
#ifdef BALDUR_VT_SELF_TEST
#include "../../../drivers/soc/video/VideoFixture.h"
#include "../../../drivers/soc/video/tests/HEVCFixture.h"
#endif

namespace baldur {
namespace {
namespace codec = sm8750video::codec;
namespace caps = sm8750video::caps;

constexpr OSType kPixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
// Nine bits distinguish all 300 frame indices. Fixed tiles exercise both luma
// levels even on the first frame. Sample the center to avoid edge ringing.
constexpr unsigned kIndexTiles = 9, kColumns = 4, kRows = 3;
constexpr unsigned kTileWidth = kClipWidth / kColumns, kTileHeight = kClipHeight / kRows;
constexpr int kDark = 32, kBright = 224, kNeutralChroma = 128, kLumaTolerance = 16;
static_assert(kClipFrames <= (1u << kIndexTiles));
static_assert(kClipWidth % kColumns == 0 && kClipHeight % kRows == 0);

CMTime timestamp(unsigned frame) { return CMTimeMake(frame, kFrameRate); }

int frameIndex(CMTime pts, unsigned frames)
{
    if (!CMTIME_IS_NUMERIC(pts) || pts.epoch != 0 || pts.timescale <= 0)
        return -1;
    const int64_t index = CMTimeConvertScale(pts, kFrameRate, kCMTimeRoundingMethod_RoundTowardZero).value;
    return index >= 0 && index < frames && CMTimeCompare(pts, timestamp(static_cast<unsigned>(index))) == 0
        ? static_cast<int>(index) : -1;
}

int luma(unsigned frame, unsigned tile)
{
    bool bright = tile < kIndexTiles ? ((frame >> tile) & 1u) != 0 : (tile & 1u) == 0;
    return bright ? kBright : kDark;
}

NSDictionary *pixelAttributes()
{
    return @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kPixelFormat),
             (__bridge NSString *)kCVPixelBufferWidthKey: @(kClipWidth),
             (__bridge NSString *)kCVPixelBufferHeightKey: @(kClipHeight),
             (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
}

bool pixelLayout(CVImageBufferRef image)
{
    return image && CFGetTypeID(image) == CVPixelBufferGetTypeID() &&
           CVPixelBufferGetPixelFormatType(image) == kPixelFormat &&
           CVPixelBufferGetWidth(image) == kClipWidth && CVPixelBufferGetHeight(image) == kClipHeight &&
           CVPixelBufferGetPlaneCount(image) == 2 &&
           CVPixelBufferGetWidthOfPlane(image, 0) >= kClipWidth &&
           CVPixelBufferGetHeightOfPlane(image, 0) >= kClipHeight &&
           CVPixelBufferGetWidthOfPlane(image, 1) >= kClipWidth / 2 &&
           CVPixelBufferGetHeightOfPlane(image, 1) >= kClipHeight / 2 &&
           CVPixelBufferGetBytesPerRowOfPlane(image, 0) >= kClipWidth &&
           CVPixelBufferGetBytesPerRowOfPlane(image, 1) >= kClipWidth;
}

OSStatus paint(CVPixelBufferRef image, unsigned frame)
{
    if (!pixelLayout(image))
        return kCVReturnInvalidPixelBufferAttributes;
    OSStatus status = CVPixelBufferLockBaseAddress(image, 0);
    if (status != kCVReturnSuccess)
        return status;
    auto *y = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, 0));
    auto *uv = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, 1));
    if (!y || !uv) {
        CVPixelBufferUnlockBaseAddress(image, 0);
        return kCVReturnInvalidPixelBufferAttributes;
    }
    const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    for (unsigned row = 0; row < kClipHeight; ++row) {
        for (unsigned column = 0; column < kColumns; ++column)
            memset(y + row * stride + column * kTileWidth,
                   luma(frame, row / kTileHeight * kColumns + column), kTileWidth);
    }
    const size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
    for (unsigned row = 0; row < kClipHeight / 2; ++row)
        memset(uv + row * uvStride, kNeutralChroma, kClipWidth);
    return CVPixelBufferUnlockBaseAddress(image, 0);
}

bool pixelsMatch(CVImageBufferRef image, unsigned frame)
{
    if (!pixelLayout(image) ||
        CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return false;

    const auto *y = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, 0));
    const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    bool good = y != nullptr;
    unsigned observed = 0;
    constexpr unsigned area = (kTileWidth / 2) * (kTileHeight / 2);
    for (unsigned tile = 0; good && tile < kColumns * kRows; ++tile) {
        const unsigned left = tile % kColumns * kTileWidth + kTileWidth / 4;
        const unsigned top = tile / kColumns * kTileHeight + kTileHeight / 4;
        unsigned sum = 0;
        for (unsigned row = top; row < top + kTileHeight / 2; ++row) {
            for (unsigned x = left; x < left + kTileWidth / 2; ++x)
                sum += y[row * stride + x];
        }
        if (tile < kIndexTiles && sum > (kDark + kBright) * area / 2)
            observed |= 1u << tile;
        const int target = luma(frame, tile);
        good = sum >= (target - kLumaTolerance) * area && sum <= (target + kLumaTolerance) * area;
    }
    const OSStatus unlocked = CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    return good && observed == frame && unlocked == kCVReturnSuccess;
}

CFDataRef configAtom(CMVideoFormatDescriptionRef format, CMVideoCodecType type)
{
    if (!format || CMFormatDescriptionGetMediaSubType(format) != type)
        return nullptr;
    CFPropertyListRef atoms = CMFormatDescriptionGetExtension(
        format, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID())
        return nullptr;
    const void *atom = CFDictionaryGetValue(static_cast<CFDictionaryRef>(atoms),
                                            type == kCMVideoCodecType_H264 ? CFSTR("avcC") : CFSTR("hvcC"));
    return atom && CFGetTypeID(atom) == CFDataGetTypeID() ? static_cast<CFDataRef>(atom) : nullptr;
}

bool parseFormat(CMVideoFormatDescriptionRef format, CMVideoCodecType type, unsigned width,
                 unsigned height, codec::Config &config)
{
    const CFDataRef atom = configAtom(format, type);
    if (!atom || CFDataGetLength(atom) <= 0 || CFDataGetLength(atom) > UINT32_MAX)
        return false;
    const CMVideoDimensions visible = CMVideoFormatDescriptionGetDimensions(format);
    return visible.width == static_cast<int32_t>(width) && visible.height == static_cast<int32_t>(height) &&
           codec::parseConfig(type, CFDataGetBytePtr(atom), static_cast<uint32_t>(CFDataGetLength(atom)),
                              width, height, config) &&
           codec::nativeAdmitted(config) && config.depth == 8 && config.pixelFormat() == kPixelFormat &&
           config.s.width == width && config.s.height == height;
}

bool validSample(CMSampleBufferRef sample, CMVideoFormatDescriptionRef format,
                 const codec::Config &config, unsigned frame)
{
    auto description = sample ? CMSampleBufferGetFormatDescription(sample) : nullptr;
    if (!description || !format || !CMFormatDescriptionEqual(format, description))
        return false;
    CMBlockBufferRef buffer = CMSampleBufferGetDataBuffer(sample);
    if (!buffer)
        return false;
    const size_t bytes = CMBlockBufferGetDataLength(buffer);
    if (!bytes || bytes > UINT32_MAX || CMSampleBufferGetSampleSize(sample, 0) != bytes)
        return false;
    char *address = nullptr;
    size_t contiguous = 0;
    std::vector<uint8_t> copy;
    if (CMBlockBufferGetDataPointer(buffer, 0, &contiguous, nullptr, &address) || contiguous != bytes) {
        copy.resize(bytes);
        if (CMBlockBufferCopyDataBytes(buffer, 0, bytes, copy.data()))
            return false;
    }
    const auto *data = copy.empty() ? reinterpret_cast<const uint8_t *>(address) : copy.data();
    codec::Picture picture;
    if (!codec::accessUnit(data, static_cast<uint32_t>(bytes), config, &picture))
        return false;
    if (config.isHevc())
        return picture.hasPoc && (frame != 0 || (picture.nalType >= 16 && picture.nalType <= 21));
    return frame != 0 || picture.idr;
}

struct EncoderOutput {
    std::array<CMSampleBufferRef, kClipFrames> &samples;
    std::mutex mutex;
    OSStatus status = 0;
    bool valid = true;

    explicit EncoderOutput(std::array<CMSampleBufferRef, kClipFrames> &buffers) : samples(buffers) {}
};

void encoded(void *context, void *, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample)
{
    auto &out = *static_cast<EncoderOutput *>(context);
    std::lock_guard lock(out.mutex);
    if (!out.status)
        out.status = status;
    const int index = sample ? frameIndex(CMSampleBufferGetPresentationTimeStamp(sample), kClipFrames) : -1;
    if (status || (flags & kVTEncodeInfo_FrameDropped) || index < 0 ||
        !CMSampleBufferDataIsReady(sample) || CMSampleBufferGetNumSamples(sample) != 1 || out.samples[index]) {
        out.valid = false;
        return;
    }
    CFRetain(sample);
    out.samples[index] = sample;
}

OSStatus encodeFrames(VTCompressionSessionRef session, CMVideoCodecType type)
{
    const CFStringRef profile = type == kCMVideoCodecType_H264 ? kVTProfileLevel_H264_Main_AutoLevel
                                                               : kVTProfileLevel_HEVC_Main_AutoLevel;
    NSDictionary *properties = @{
        (__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel: (__bridge NSString *)profile,
        (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering: @NO,
        (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate: @(kFrameRate)
    };
    OSStatus status = VTSessionSetProperties(session, (__bridge CFDictionaryRef)properties);
    if (!status)
        status = VTCompressionSessionPrepareToEncodeFrames(session);
    if (status)
        return status;
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
    if (!pool)
        return kVTAllocationFailedErr;
    for (unsigned frame = 0; frame < kClipFrames; ++frame) {
        CVPixelBufferRef pixel = nullptr;
        status = CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &pixel);
        if (status)
            return status;
        status = paint(pixel, frame);
        if (!status)
            status = VTCompressionSessionEncodeFrame(session, pixel, timestamp(frame), timestamp(1),
                                                      nullptr, nullptr, nullptr);
        CVPixelBufferRelease(pixel);
        if (status)
            return status;
    }
    return 0;
}

CMSampleBufferRef makeSample(CMVideoFormatDescriptionRef format, const uint8_t *bytes, size_t length,
                             OSStatus &status)
{
    CMBlockBufferRef block = nullptr;
    status = CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, length, nullptr, nullptr,
                                                 0, length, kCMBlockBufferAssureMemoryNowFlag, &block);
    if (status)
        return nullptr;
    status = CMBlockBufferReplaceDataBytes(bytes, block, 0, length);
    CMSampleBufferRef sample = nullptr;
    if (!status) {
        const CMSampleTimingInfo timing = {timestamp(1), timestamp(0), kCMTimeInvalid};
        status = CMSampleBufferCreateReady(nullptr, block, format, 1, 1, &timing, 1, &length, &sample);
    }
    CFRelease(block);
    return sample;
}

#ifdef BALDUR_VT_SELF_TEST
CMVideoFormatDescriptionRef testFormat(CMVideoCodecType type, unsigned width, unsigned height, NSData *atom)
{
    NSString *key = type == kCMVideoCodecType_H264 ? @"avcC" : @"hvcC";
    NSDictionary *extensions = @{
        (__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms: @{key: atom}
    };
    CMVideoFormatDescriptionRef format = nullptr;
    const OSStatus status = CMVideoFormatDescriptionCreate(nullptr, type, width, height,
                                                          (__bridge CFDictionaryRef)extensions, &format);
    return status ? nullptr : format;
}

bool headersTest()
{
    // VideoFixture.h supplies the original 320x240 fixture as Annex-B SPS22 and PPS5.
    constexpr unsigned avcWidth = 320, avcHeight = 240;
    const uint8_t *avc = sm8750video::session::kAccessUnit;
    const uint8_t *parameters[] = {avc + 4, avc + 30};
    const size_t lengths[] = {22, 5};
    CMVideoFormatDescriptionRef avcFormat = nullptr;
    if (CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, 2, parameters, lengths, 4, &avcFormat))
        return false;

    codec::Config config;
    bool good = parseFormat(avcFormat, kCMVideoCodecType_H264, avcWidth, avcHeight, config);
    OSStatus status = 0;
    CMSampleBufferRef invalidAvc = makeSample(avcFormat, kMalformedAvc, sizeof(kMalformedAvc), status);
    good = good && !status && invalidAvc && !validSample(invalidAvc, avcFormat, config, 0);
    if (invalidAvc)
        CFRelease(invalidAvc);
    CFRelease(avcFormat);
    if (!good)
        return false;

    const hevcfixture::Fixture fixture;
    NSMutableData *hvcc = [NSMutableData dataWithBytes:fixture.hvcc.data() length:fixture.hvcc.size()];
    CMVideoFormatDescriptionRef hevc = testFormat(kCMVideoCodecType_HEVC, kClipWidth, kClipHeight, hvcc);
    if (!hevc)
        return false;
    hevcfixture::Bytes bytes;
    hevcfixture::append(bytes, fixture.slice());
    CMSampleBufferRef sample = makeSample(hevc, bytes.data(), bytes.size(), status);
    good = !status && sample && parseFormat(hevc, kCMVideoCodecType_HEVC, kClipWidth, kClipHeight, config) &&
           validSample(sample, hevc, config, 0);
    if (sample)
        CFRelease(sample);
    CFRelease(hevc);

    // Break the configuration version while keeping the advertised codec and dimensions.
    static_cast<uint8_t *>(hvcc.mutableBytes)[0] = 0;
    CMVideoFormatDescriptionRef invalidHevc = testFormat(kCMVideoCodecType_HEVC, kClipWidth, kClipHeight, hvcc);
    if (!invalidHevc)
        return false;
    good = good && !parseFormat(invalidHevc, kCMVideoCodecType_HEVC, kClipWidth, kClipHeight, config);
    CFRelease(invalidHevc);
    return good;
}
#endif
} // namespace

Clip::~Clip() { clear(); }

void Clip::clear()
{
    for (auto &sample : samples_) {
        if (sample)
            CFRelease(sample);
        sample = nullptr;
    }
    format_ = nullptr;
    codec = 0;
    codedWidth = codedHeight = profile = level = 0;
    status = 0;
}

bool generate(Clip &clip, CMVideoCodecType type)
{
    clip.clear();
    if (type != kCMVideoCodecType_H264 && type != kCMVideoCodecType_HEVC)
        return false;
    EncoderOutput out(clip.samples_);
    VTCompressionSessionRef session = nullptr;
    clip.status = VTCompressionSessionCreate(nullptr, kClipWidth, kClipHeight, type, nullptr,
                                             (__bridge CFDictionaryRef)pixelAttributes(), nullptr,
                                             encoded, &out, &session);
    if (clip.status)
        return false;
    clip.status = encodeFrames(session, type);
    const OSStatus completed = VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
    VTCompressionSessionInvalidate(session);
    CFRelease(session);
    if (!clip.status)
        clip.status = completed ? completed : out.status;
    if (clip.status || !out.valid || !clip.samples_[0])
        return false;

    const auto format = CMSampleBufferGetFormatDescription(clip.samples_[0]);
    codec::Config config;
    if (!parseFormat(format, type, kClipWidth, kClipHeight, config))
        return false;
    for (unsigned frame = 0; frame < kClipFrames; ++frame) {
        if (!validSample(clip.samples_[frame], format, config, frame))
            return false;
    }
    clip.format_ = format;
    clip.codec = type;
    clip.codedWidth = caps::codedAlignUp(config.s.codedWidth, config.codecAlign());
    clip.codedHeight = caps::codedAlignUp(config.s.codedHeight, config.codecAlign());
    clip.profile = config.s.profile;
    clip.level = config.s.level;
    return true;
}

Decoder::~Decoder() { close(); }

bool Decoder::open(const Clip &clip, unsigned frames)
{
    if (session_ || !clip.format_ || frames > kClipFrames || (!frames && clip.codec != kCMVideoCodecType_H264))
        return false;
    clip_ = &clip;
    expected_ = frames;
    result_ = {};
    seen_ = {};
    invalidCallback_ = false;
    NSDictionary *specification = @{
        (__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES
    };
    const VTDecompressionOutputCallbackRecord record = {callback, this};
    result_.status = VTDecompressionSessionCreate(nullptr, clip.format_, (__bridge CFDictionaryRef)specification,
        (__bridge CFDictionaryRef)pixelAttributes(), &record, &session_);
    return result_.status == 0 && session_;
}

void Decoder::callback(void *context, void *, OSStatus status, VTDecodeInfoFlags flags,
                       CVImageBufferRef image, CMTime pts, CMTime)
{
    auto &decoder = *static_cast<Decoder *>(context);
    const int index = frameIndex(pts, decoder.expected_);
    const bool valid = !status && !(flags & kVTDecodeInfo_FrameDropped) && index >= 0 &&
                       pixelsMatch(image, static_cast<unsigned>(index));
    {
        std::lock_guard lock(decoder.mutex_);
        Output &out = decoder.result_;
        ++out.callbacks;
        if (image)
            ++out.images;
        if (status && !out.status)
            out.status = status;
        if (valid && !decoder.seen_[index]) {
            decoder.seen_[index] = true;
            ++out.verified;
        } else {
            decoder.invalidCallback_ = true;
        }
    }
    decoder.activity_.notify_one();
}

OSStatus Decoder::decode(CMSampleBufferRef sample, VTDecodeFrameFlags flags)
{
    {
        std::lock_guard lock(mutex_);
        ++result_.submitted;
    }
    VTDecodeInfoFlags info = 0;
    const OSStatus status = VTDecompressionSessionDecodeFrame(session_, sample, flags, nullptr, &info);
    std::lock_guard lock(mutex_);
    if (status && !result_.status)
        result_.status = status;
    if (info & kVTDecodeInfo_FrameDropped)
        invalidCallback_ = true;
    return status;
}

bool Decoder::queryHardware()
{
    CFTypeRef value = nullptr;
    const OSStatus status = VTSessionCopyProperty(session_,
        kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, nullptr, &value);
    int hardware = -1;
    if (!status && value && CFGetTypeID(value) == CFBooleanGetTypeID())
        hardware = CFBooleanGetValue(static_cast<CFBooleanRef>(value)) ? 1 : 0;
    if (value)
        CFRelease(value);
    std::lock_guard lock(mutex_);
    if (status && !result_.status)
        result_.status = status;
    result_.hardware = hardware;
    return hardware == 1;
}

bool Decoder::submit()
{
    if (!session_ || !expected_ || output().submitted)
        return false;
    bool queried = false;
    for (unsigned frame = 0; frame < expected_; ++frame) {
        if (decode(clip_->samples_[frame], kVTDecodeFrame_EnableAsynchronousDecompression))
            return false;
        const Output current = output();
        if (current.status)
            return false;
        if (!queried && current.verified) {
            if (!queryHardware())
                return false;
            queried = true;
        }
    }

    if (queried)
        return true;
    // The caller's submit-phase watchdog bounds a decoder that never produces a callback.
    std::unique_lock lock(mutex_);
    activity_.wait(lock, [this] { return result_.verified || invalidCallback_; });
    if (invalidCallback_)
        return false;
    lock.unlock();
    return queryHardware();
}

bool Decoder::drain()
{
    if (!session_ || !expected_)
        return false;
    const OSStatus finished = VTDecompressionSessionFinishDelayedFrames(session_);
    const OSStatus waited = VTDecompressionSessionWaitForAsynchronousFrames(session_);
    std::lock_guard lock(mutex_);
    if (!result_.status)
        result_.status = finished ? finished : waited;
    return !result_.status && !invalidCallback_ && result_.hardware == 1 &&
           result_.submitted == expected_ && result_.callbacks == expected_ && result_.verified == expected_;
}

bool Decoder::malformed()
{
    if (!session_ || expected_ || output().submitted)
        return false;
    OSStatus status = 0;
    CMSampleBufferRef sample = makeSample(clip_->format_, kMalformedAvc, sizeof(kMalformedAvc), status);
    if (status || !sample) {
        std::lock_guard lock(mutex_);
        result_.status = status;
        return false;
    }
    // With neither asynchronous nor temporal processing enabled, any callback
    // completes before DecodeFrame returns.
    const OSStatus decodeStatus = decode(sample, kMalformedDecodeFlags);
    CFRelease(sample);
    const Output out = output();
    return out.images == 0 && out.status == kVTVideoDecoderBadDataErr &&
           ((!decodeStatus && out.callbacks == 1) ||
            (decodeStatus == kVTVideoDecoderBadDataErr && out.callbacks == 0));
}

void Decoder::close()
{
    if (session_) {
        VTDecompressionSessionInvalidate(session_);
        CFRelease(session_);
        session_ = nullptr;
    }
    clip_ = nullptr;
}

Output Decoder::output()
{
    std::lock_guard lock(mutex_);
    return result_;
}

#ifdef BALDUR_VT_SELF_TEST
bool mediaTest(const char *name)
{
    if (strcmp(name, "headers") == 0)
        return headersTest();

    const bool ptsTest = strcmp(name, "pts") == 0;
    if (!ptsTest && strcmp(name, "pixels") != 0)
        return false;
    constexpr unsigned index = 257;
    CVPixelBufferRef image = nullptr;
    if (CVPixelBufferCreate(nullptr, kClipWidth, kClipHeight, kPixelFormat, nullptr, &image))
        return false;

    bool good = paint(image, index) == 0;
    if (good && ptsTest) {
        Decoder decoder;
        decoder.expected_ = kClipFrames;
        Decoder::callback(&decoder, nullptr, 0, 0, image, CMTimeMake(2 * index + 1, 2 * kFrameRate), {});
        good = decoder.invalidCallback_ && decoder.output().verified == 0;
        decoder.invalidCallback_ = false;
        Decoder::callback(&decoder, nullptr, 0, 0, image, CMTimeMake(2 * index, 2 * kFrameRate), {});
        good = good && !decoder.invalidCallback_ && decoder.output().verified == 1;
        Decoder::callback(&decoder, nullptr, 0, 0, image, timestamp(index), {});
        good = good && decoder.invalidCallback_ && decoder.output().verified == 1;
    } else if (good) {
        good = pixelsMatch(image, index) && !pixelsMatch(image, index - 1);
        if (CVPixelBufferLockBaseAddress(image, 0) == kCVReturnSuccess) {
            auto *y = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, 0));
            const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
            // Keep bit zero bright, but push its mean beyond the luma tolerance.
            for (unsigned row = 0; row < kTileHeight; ++row)
                memset(y + row * stride, kBright + kLumaTolerance + 1, kTileWidth);
            good = CVPixelBufferUnlockBaseAddress(image, 0) == 0 && good && !pixelsMatch(image, index);
        } else {
            good = false;
        }
    }
    CVPixelBufferRelease(image);
    return good;
}
#endif
} // namespace baldur
