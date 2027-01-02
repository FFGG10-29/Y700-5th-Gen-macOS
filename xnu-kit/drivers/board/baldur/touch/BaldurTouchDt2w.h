// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure Novatek NT36536 double-tap-to-wake (DT2W) gesture packet decoder, S2idle
// IRQ storm guard, and soft-muted screen-off double-tap detector for TB-323FU
// (baldur). No kernel headers so host ASan/UBSan tests compile it directly.
//
// Hardware protocol reference:
//   tb323fu-linux 0248-Input-nt36536-add-double-tap-to-wake-DT2W-via-power-.patch
//   - EVENT_BUF_ADDR = 0x130900, EVENT_MAP_HOST_CMD = 0x50 (0x130950)
//   - Host command 0x11 = deep sleep, 0x13 = wakeup gesture mode
//   - Gesture packet = 65 bytes at 0x130900: bytes[0..63] + byte[64] negated sum
//     (total 8-bit sum == 0); gid = frame[0] >> 3, extended (gid == 0x1E &&
//     frame[1] == 0x01) -> gid = frame[2]; double-click gid == 0x0F.
#pragma once
#include <stdint.h>

namespace baldurtouch {

static constexpr uint32_t kEventBufAddr = 0x130900u;
static constexpr uint32_t kHostCmdAddr = 0x130950u;
static constexpr uint8_t kHostCmdDeepSleep = 0x11u;
static constexpr uint8_t kHostCmdWakeupGesture = 0x13u;

static constexpr unsigned kGestureFrameBytes = 65u;
static constexpr uint8_t kGestureIdDoubleClick = 0x0Fu;
static constexpr uint8_t kGestureIdExtended = 0x1Eu;
static constexpr uint8_t kGestureExtSubcmd = 0x01u;

static constexpr uint32_t kDt2wStormLimit = 32u;

enum class GestureKind : uint8_t {
    InvalidLen = 0,
    Recovery,
    BadChecksum,
    Other,
    DoubleTap,
};

constexpr GestureKind classifyGestureFrame(const uint8_t *frame, unsigned len, uint8_t *outGid = nullptr)
{
    if (outGid) *outGid = 0;
    if (!frame || len < kGestureFrameBytes) return GestureKind::InvalidLen;

    bool allRecovery = true;
    for (unsigned i = 0; i < 6u; ++i) {
        if (frame[i] != 0x77u) {
            allRecovery = false;
            break;
        }
    }
    if (allRecovery) return GestureKind::Recovery;

    uint8_t sum = 0;
    for (unsigned i = 0; i < kGestureFrameBytes; ++i) sum = uint8_t(sum + frame[i]);
    if (sum != 0u) return GestureKind::BadChecksum;

    uint8_t gid = uint8_t(frame[0] >> 3);
    if (gid == kGestureIdExtended && frame[1] == kGestureExtSubcmd) gid = frame[2];
    if (outGid) *outGid = gid;
    return gid == kGestureIdDoubleClick ? GestureKind::DoubleTap : GestureKind::Other;
}

constexpr bool isDoubleTapGesture(const uint8_t *frame, unsigned len, uint8_t *outGid = nullptr)
{
    return classifyGestureFrame(frame, len, outGid) == GestureKind::DoubleTap;
}

// Single-finger software double-tap detector used when the display is softly
// turned off via BaldurButtons (baldur-buttons-sleep=0, BaldurTouchMute=1) while
// the NT36536 remains in active coordinate reporting mode.
struct SoftDoubleTap {
    static constexpr uint64_t kMaxTapDurationMs = 280;
    static constexpr uint64_t kMinTapGapMs = 20;
    static constexpr uint64_t kMaxTapGapMs = 420;
    static constexpr int kMaxDriftPx = 120;
    static constexpr int kMaxPairDistPx = 180;

    bool fingerDown = false;
    bool multiInvalid = false;
    uint8_t downId = 0;
    uint64_t downMs = 0;
    int downX = 0, downY = 0;
    int lastX = 0, lastY = 0;

    bool hasFirstTap = false;
    uint64_t firstUpMs = 0;
    int firstX = 0, firstY = 0;

    void reset()
    {
        fingerDown = false;
        multiInvalid = false;
        downId = 0;
        downMs = 0;
        downX = downY = lastX = lastY = 0;
        hasFirstTap = false;
        firstUpMs = 0;
        firstX = firstY = 0;
    }

    static constexpr int absDiff(int a, int b) { return a >= b ? (a - b) : (b - a); }

    // Feeds one active touch frame while muted. Returns true on a clean double tap.
    bool feed(unsigned count, uint8_t firstId, bool firstPalm, int x, int y, uint64_t nowMs)
    {
        if (hasFirstTap && nowMs >= firstUpMs && (nowMs - firstUpMs) > kMaxTapGapMs && !fingerDown) {
            hasFirstTap = false;
        }
        if (count == 0) {
            if (!fingerDown) {
                multiInvalid = false;
                return false;
            }
            const bool validSingle = !multiInvalid && nowMs >= downMs &&
                                     (nowMs - downMs) <= kMaxTapDurationMs &&
                                     absDiff(lastX, downX) <= kMaxDriftPx &&
                                     absDiff(lastY, downY) <= kMaxDriftPx;
            fingerDown = false;
            multiInvalid = false;
            if (!validSingle) {
                hasFirstTap = false;
                return false;
            }
            if (hasFirstTap && nowMs >= firstUpMs) {
                const uint64_t gap = nowMs - firstUpMs;
                if (gap >= kMinTapGapMs && gap <= kMaxTapGapMs &&
                    absDiff(lastX, firstX) <= kMaxPairDistPx &&
                    absDiff(lastY, firstY) <= kMaxPairDistPx) {
                    reset();
                    return true;
                }
            }
            hasFirstTap = true;
            firstUpMs = nowMs;
            firstX = lastX;
            firstY = lastY;
            return false;
        }

        if (count > 1 || firstPalm) {
            multiInvalid = true;
            hasFirstTap = false;
            fingerDown = true;
            return false;
        }

        if (!fingerDown) {
            fingerDown = true;
            multiInvalid = false;
            downId = firstId;
            downMs = nowMs;
            downX = lastX = x;
            downY = lastY = y;
        } else if (firstId != downId) {
            multiInvalid = true;
            hasFirstTap = false;
        } else {
            lastX = x;
            lastY = y;
            if (absDiff(lastX, downX) > kMaxDriftPx || absDiff(lastY, downY) > kMaxDriftPx) {
                multiInvalid = true;
                hasFirstTap = false;
            }
        }
        return false;
    }
};

}  // namespace baldurtouch
