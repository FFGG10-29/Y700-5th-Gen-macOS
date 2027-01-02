// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurAudio stereo L/R speaker channel swap with display rotation.
#include <cassert>
#include <cstdio>
#include <cstdint>

#include "AudioChannelSwap.h"

using namespace baldur;

int main() {
    // 1. Display rotation normalization (degrees and quarter-turns) and fail-closed checks.
    {
        uint32_t deg = 999u;
        assert(normalizeDisplayRotation(0u, &deg) && deg == 0u);
        assert(normalizeDisplayRotation(1u, &deg) && deg == 90u);
        assert(normalizeDisplayRotation(2u, &deg) && deg == 180u);
        assert(normalizeDisplayRotation(3u, &deg) && deg == 270u);
        assert(normalizeDisplayRotation(90u, &deg) && deg == 90u);
        assert(normalizeDisplayRotation(180u, &deg) && deg == 180u);
        assert(normalizeDisplayRotation(270u, &deg) && deg == 270u);
        assert(normalizeDisplayRotation(360u, &deg) && deg == 0u);

        deg = 180u;
        assert(!normalizeDisplayRotation(4u, &deg) && deg == 180u);
        assert(!normalizeDisplayRotation(45u, &deg) && deg == 180u);
        assert(!normalizeDisplayRotation(0xffffffffu, &deg) && deg == 180u);
    }

    // 2. Rotation swap rule: 0 and 270 keep physical L/R; 90 and 180 swap L/R.
    {
        assert(!shouldSwapForDisplayRotation(0u));
        assert(shouldSwapForDisplayRotation(1u));
        assert(shouldSwapForDisplayRotation(2u));
        assert(!shouldSwapForDisplayRotation(3u));
        assert(shouldSwapForDisplayRotation(90u));
        assert(shouldSwapForDisplayRotation(180u));
        assert(!shouldSwapForDisplayRotation(270u));
        assert(!shouldSwapForDisplayRotation(360u));
        assert(!shouldSwapForDisplayRotation(123u)); // fail-closed
    }

    // 3. State machine & mode overrides (Auto, ForceNormal, ForceSwap).
    {
        AudioChannelSwapState s{};
        assert(s.mode == ChannelSwapMode::Auto && s.rotationDegrees == 0u && !s.effectiveSwap());

        assert(s.setRotation(90u) && s.rotationDegrees == 90u && s.effectiveSwap());
        assert(s.setRotation(180u) && s.rotationDegrees == 180u && s.effectiveSwap());
        assert(s.setRotation(270u) && s.rotationDegrees == 270u && !s.effectiveSwap());
        assert(s.setRotation(1u) && s.rotationDegrees == 90u && s.effectiveSwap());

        // Invalid updates keep previous state.
        assert(!s.setRotation(45u) && s.rotationDegrees == 90u);
        assert(!s.setMode(9u) && s.mode == ChannelSwapMode::Auto);

        // ForceNormal overrides 90/180 deg rotation.
        assert(s.setMode(uint32_t(ChannelSwapMode::ForceNormal)) && !s.effectiveSwap());
        assert(s.setRotation(180u) && !s.effectiveSwap());

        // ForceSwap overrides 0/270 deg rotation.
        assert(s.setMode(uint32_t(ChannelSwapMode::ForceSwap)) && s.effectiveSwap());
        assert(s.setRotation(0u) && s.effectiveSwap());

        // Returning to Auto follows stored rotation immediately.
        assert(s.setMode(uint32_t(ChannelSwapMode::Auto)) && !s.effectiveSwap());
        assert(s.setRotation(90u) && s.effectiveSwap());
    }

    // 4. Stereo PCM DMA routing and in-place frame swap (2ch and 4ch, plus invalid-input safety).
    {
        int16_t out0 = 0, out1 = 0;
        pickStereoChannels(100, -200, false, out0, out1);
        assert(out0 == 100 && out1 == -200);
        pickStereoChannels(100, -200, true, out0, out1);
        assert(out0 == -200 && out1 == 100);

        int16_t pcm2[6] = {10, 20, -30, 40, 32767, -32768};
        swapStereoFrames(pcm2, 3u, 2u);
        assert(pcm2[0] == 20 && pcm2[1] == 10);
        assert(pcm2[2] == 40 && pcm2[3] == -30);
        assert(pcm2[4] == -32768 && pcm2[5] == 32767);

        int16_t pcm4[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        swapStereoFrames(pcm4, 2u, 4u);
        assert(pcm4[0] == 2 && pcm4[1] == 1 && pcm4[2] == 4 && pcm4[3] == 3);
        assert(pcm4[4] == 6 && pcm4[5] == 5 && pcm4[6] == 8 && pcm4[7] == 7);

        // Fail-closed / safe no-op on null, zero frames, mono, or odd channel counts.
        swapStereoFrames(nullptr, 4u, 2u);
        int16_t mono[3] = {11, 22, 33};
        swapStereoFrames(mono, 3u, 1u);
        swapStereoFrames(mono, 1u, 3u);
        swapStereoFrames(mono, 0u, 2u);
        assert(mono[0] == 11 && mono[1] == 22 && mono[2] == 33);
    }

    std::puts("PASS: audio-channel-swap (rotation 0/90/180/270, mode overrides, PCM stereo L/R swap)");
    return 0;
}
