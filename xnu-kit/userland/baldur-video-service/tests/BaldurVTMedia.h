// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <VideoToolbox/VideoToolbox.h>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace baldur {
inline constexpr int kFrameRate = 30;
inline constexpr unsigned kClipWidth = 1920, kClipHeight = 1080, kClipFrames = 300;
// One byte of AVC IDR data with a four-byte prefix declaring two.
inline constexpr uint8_t kMalformedAvc[] = {0, 0, 0, 2, 0x65};
inline constexpr VTDecodeFrameFlags kMalformedDecodeFlags = 0;

struct Clip {
    Clip() = default;
    ~Clip();
    Clip(const Clip &) = delete;
    Clip &operator=(const Clip &) = delete;

    CMVideoCodecType codec = 0;
    unsigned codedWidth = 0, codedHeight = 0, profile = 0, level = 0;
    OSStatus status = 0;

private:
    friend bool generate(Clip &, CMVideoCodecType);
    friend class Decoder;
    void clear();
    std::array<CMSampleBufferRef, kClipFrames> samples_{};
    CMVideoFormatDescriptionRef format_ = nullptr;
};

struct Output {
    unsigned submitted = 0, callbacks = 0, verified = 0, images = 0;
    int hardware = -1;
    OSStatus status = 0;
};

bool generate(Clip &, CMVideoCodecType);

class Decoder {
public:
    Decoder() = default;
    ~Decoder();
    Decoder(const Decoder &) = delete;
    Decoder &operator=(const Decoder &) = delete;

    // The validated clip must live until close().
    bool open(const Clip &clip, unsigned frames);
    bool submit();
    bool drain();
    bool malformed();
    void close();
    Output output();

private:
#ifdef BALDUR_VT_SELF_TEST
    friend bool mediaTest(const char *);
#endif
    static void callback(void *, void *, OSStatus, VTDecodeInfoFlags, CVImageBufferRef, CMTime, CMTime);
    OSStatus decode(CMSampleBufferRef sample, VTDecodeFrameFlags flags);
    bool queryHardware();

    VTDecompressionSessionRef session_ = nullptr;
    const Clip *clip_ = nullptr;
    unsigned expected_ = 0;
    std::mutex mutex_;
    std::condition_variable activity_;
    Output result_;
    std::array<bool, kClipFrames> seen_{};
    bool invalidCallback_ = false;
};

#ifdef BALDUR_VT_SELF_TEST
bool mediaTest(const char *name);
#endif
} // namespace baldur
