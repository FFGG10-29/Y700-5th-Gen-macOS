// SPDX-License-Identifier: BSD-2-Clause-Patent
// AudioChannelSwap.h: portable stereo L/R speaker channel swap state machine & PCM helper.
//
// Adapts speaker L/R stereo routing to display rotation on dual-AW88461 SM8850 (baldur)
// at the PCM DMA sample boundary, avoiding unverified amplifier-side I2S slot registers.
#pragma once

#include <stdint.h>

namespace baldur {

enum class ChannelSwapMode : uint32_t {
    Auto = 0,
    ForceNormal = 1,
    ForceSwap = 2,
};

// Normalize either quarter-turns (0..3) or degrees (0, 90, 180, 270; 360 -> 0).
// Fails closed (returns false) for any invalid value.
inline bool normalizeDisplayRotation(uint32_t raw, uint32_t *outDegrees) {
    uint32_t deg = 0;
    switch (raw) {
    case 0u:
    case 360u:
        deg = 0u;
        break;
    case 1u:
    case 90u:
        deg = 90u;
        break;
    case 2u:
    case 180u:
        deg = 180u;
        break;
    case 3u:
    case 270u:
        deg = 270u;
        break;
    default:
        return false;
    }
    if (outDegrees) *outDegrees = deg;
    return true;
}

inline bool normalizeSwapMode(uint32_t raw, ChannelSwapMode *outMode) {
    if (raw > uint32_t(ChannelSwapMode::ForceSwap)) return false;
    if (outMode) *outMode = ChannelSwapMode(raw);
    return true;
}

// Match macOS CGDisplayRotation() clockwise orientation rule:
// 90 and 180 degrees swap stereo L/R; 0 and 270 degrees keep physical L/R.
// Invalid rotation fails closed to false (unswapped).
inline bool shouldSwapForDisplayRotation(uint32_t rot) {
    uint32_t deg = 0;
    if (!normalizeDisplayRotation(rot, &deg)) return false;
    return deg == 90u || deg == 180u;
}

struct AudioChannelSwapState {
    ChannelSwapMode mode = ChannelSwapMode::Auto;
    uint32_t rotationDegrees = 0u;

    bool setRotation(uint32_t raw) {
        uint32_t deg = 0;
        if (!normalizeDisplayRotation(raw, &deg)) return false;
        rotationDegrees = deg;
        return true;
    }

    bool setMode(uint32_t raw) {
        ChannelSwapMode m = ChannelSwapMode::Auto;
        if (!normalizeSwapMode(raw, &m)) return false;
        mode = m;
        return true;
    }

    bool effectiveSwap() const {
        switch (mode) {
        case ChannelSwapMode::ForceNormal:
            return false;
        case ChannelSwapMode::ForceSwap:
            return true;
        case ChannelSwapMode::Auto:
        default:
            return shouldSwapForDisplayRotation(rotationDegrees);
        }
    }

    const char *modeName() const {
        switch (mode) {
        case ChannelSwapMode::ForceNormal:
            return "normal";
        case ChannelSwapMode::ForceSwap:
            return "swap";
        case ChannelSwapMode::Auto:
        default:
            return "auto";
        }
    }
};

// Select (left, right) output pair for stereo DMA framing.
inline void pickStereoChannels(int16_t left, int16_t right, bool swap, int16_t &out0, int16_t &out1) {
    out0 = swap ? right : left;
    out1 = swap ? left : right;
}

// In-place stereo (or mirrored 2x2-channel) L/R swap helper for PCM DMA buffers.
inline void swapStereoFrames(int16_t *samples, unsigned frames, unsigned channels) {
    if (!samples || !frames || channels < 2u || (channels & 1u)) return;
    for (unsigned i = 0; i < frames; ++i) {
        int16_t *frame = samples + i * channels;
        for (unsigned ch = 0; ch + 1u < channels; ch += 2u) {
            const int16_t tmp = frame[ch];
            frame[ch] = frame[ch + 1u];
            frame[ch + 1u] = tmp;
        }
    }
}

} // namespace baldur
