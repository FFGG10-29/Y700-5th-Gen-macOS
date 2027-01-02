// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hardware video decoding for sandboxed apps (App Store apps, Chromium/Firefox media processes).
//
// Sandboxed processes cannot open AppleVideoToolboxParavirtualizationDriver directly, so macOS
// routes them to VTDecoderXPCService. That service can open the driver, but skips paravirtualized
// decoders (Sm8750VideoVTHost.cpp) unless one is requested by DecoderID. This VideoToolbox plug-in
// registers as a standard hardware decoder at VTRating 300 (< 400 for the direct kernel entries),
// and forwards instantiation to the kernel's paravirtualized decoder by explicit DecoderID.
//
// Based on yzddmr6/onepluspad-2pro-macos (userland/video-service) and juniorWee/y700-gen5-macos
// (package/BaldurVideo/userland/service), exposed in /System/Library/Video/Plug-Ins via
// local/baldur-video-plugin-view.patch and the read-only project image.
#ifndef BALDUR_VIDEO_SERVICE_HOST_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CMFormatDescription.h>
#include <VideoToolbox/VTErrors.h>
#endif
#include <stdint.h>

#define BALDUR_FOURCC(a, b, c, d) \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
     ((uint32_t)(uint8_t)(c) << 8)  |  (uint32_t)(uint8_t)(d))

extern const CFStringRef kVTVideoDecoderSpecification_DecoderID;
extern OSStatus VTSelectAndCreateVideoDecoderInstance(CMVideoCodecType codec, CFAllocatorRef allocator,
                                                      CFDictionaryRef specification, CFTypeRef *decoder);

// CMFactoryFunction named in Info.plist (generated and cross-checked by build.py).
// "paravirtualized:" is the VideoToolbox registry prefix for Sm8750VideoCaps.h vtId entries.
__attribute__((visibility("default")))
OSStatus BaldurVideoServiceCreateInstance(CMVideoCodecType codec, CFAllocatorRef allocator, CFTypeRef *decoder)
{
    if (!decoder) {
        return kVTParameterErr;
    }

    const char *name;
    switch (codec) {
    case BALDUR_FOURCC('a', 'v', 'c', '1'): name = "paravirtualized:org.baldur.sm8750video.decoder.avc"; break;
    case BALDUR_FOURCC('h', 'v', 'c', '1'): name = "paravirtualized:org.baldur.sm8750video.decoder.hevc"; break;
    case BALDUR_FOURCC('v', 'p', '0', '9'): name = "paravirtualized:org.baldur.sm8750video.decoder.vp9"; break;
    case BALDUR_FOURCC('a', 'v', '0', '1'): name = "paravirtualized:org.baldur.sm8750video.decoder.av1"; break;
    default: return kVTCouldNotFindVideoDecoderErr;
    }

    CFStringRef decoder_id = CFStringCreateWithCString(allocator, name, kCFStringEncodingUTF8);
    if (!decoder_id) {
        return kVTAllocationFailedErr;
    }

    const void *key = kVTVideoDecoderSpecification_DecoderID;
    const void *value = decoder_id;
    CFDictionaryRef specification = CFDictionaryCreate(allocator, &key, &value, 1,
                                                       &kCFTypeDictionaryKeyCallBacks,
                                                       &kCFTypeDictionaryValueCallBacks);
    CFRelease(decoder_id);
    if (!specification) {
        return kVTAllocationFailedErr;
    }
    const OSStatus status = VTSelectAndCreateVideoDecoderInstance(codec, allocator, specification, decoder);
    CFRelease(specification);
    return status;
}
