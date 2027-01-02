// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for TB-323FU (baldur) NT36536 double-tap-to-wake
// (DT2W) across display sleep, S2idle PDC handoff, and soft-muted screen-off.
#include "BaldurTouchDt2w.h"
#include "BaldurTouchWake.h"
#include <assert.h>
#include <stdint.h>
#include <string.h>

namespace {

void finalizeChecksum(uint8_t frame[baldurtouch::kGestureFrameBytes])
{
    uint8_t sum = 0;
    for (unsigned i = 0; i < baldurtouch::kGestureFrameBytes - 1u; ++i)
        sum = uint8_t(sum + frame[i]);
    frame[baldurtouch::kGestureFrameBytes - 1u] = uint8_t(-sum);
}

struct FakeDt2wHw {
    bool firmwareAlive = true;
    bool reloadOk = true;
    bool armOk = true;
    bool irqArmed = false;
    bool s2idleArmed = false;
    unsigned pendingEdges = 0;

    unsigned sleepCalls = 0;
    unsigned armGestureCalls = 0;
    unsigned disarmToDeepCalls = 0;
    unsigned handoffCalls = 0;
    unsigned ackPanelWhileArmedCalls = 0;
    unsigned wakeFromSleepCalls = 0;
    unsigned gestureReads = 0;
    unsigned frameReads = 0;
    unsigned reloadCalls = 0;

    void onSleep()
    {
        irqArmed = false;
        s2idleArmed = false;
        ++sleepCalls;
    }

    bool armGestureSleep()
    {
        ++armGestureCalls;
        return armOk;
    }

    void disarmGestureToDeepSleep()
    {
        irqArmed = false;
        s2idleArmed = false;
        ++disarmToDeepCalls;
    }

    void handoffGestureToS2idle()
    {
        irqArmed = false;
        pendingEdges = 0;
        s2idleArmed = true;
        ++handoffCalls;
    }

    void ackPanelSleepWhileGestureArmed()
    {
        s2idleArmed = false;
        ++ackPanelWhileArmedCalls;
    }

    void onWakeFromSleep()
    {
        s2idleArmed = false;
        ++wakeFromSleepCalls;
    }

    void readGestureFrame() { ++gestureReads; }
    void syncPenAndUuid() {}
    bool checkFirmwareAlive() { return firmwareAlive; }
    bool reloadFirmware()
    {
        ++reloadCalls;
        if (!reloadOk) return false;
        firmwareAlive = true;
        return true;
    }
    bool irqLatched() const { return pendingEdges > 0; }
    void maskAndClearIrq()
    {
        irqArmed = false;
        if (pendingEdges > 0) --pendingEdges;
    }
    void armIrq() { irqArmed = true; }
    bool readFrame()
    {
        ++frameReads;
        return true;
    }
};

}  // namespace

int main()
{
    using namespace baldurtouch;

    // 1. Gesture packet classification (NT36536 0x13 wakeup-gesture protocol).
    {
        uint8_t frame[kGestureFrameBytes]{};
        uint8_t gid = 0xffu;

        // Null / truncated input rejected.
        assert(classifyGestureFrame(nullptr, kGestureFrameBytes, &gid) == GestureKind::InvalidLen);
        assert(classifyGestureFrame(frame, kGestureFrameBytes - 1u, &gid) == GestureKind::InvalidLen);

        // All-zero packet: checksum passes (0), but gid == 0 -> Other.
        assert(classifyGestureFrame(frame, sizeof(frame), &gid) == GestureKind::Other);
        assert(gid == 0u);
        assert(!isDoubleTapGesture(frame, sizeof(frame)));

        // All-0xFF floating MISO line -> BadChecksum.
        memset(frame, 0xff, sizeof(frame));
        assert(classifyGestureFrame(frame, sizeof(frame), &gid) == GestureKind::BadChecksum);

        // Standard Double Click (gid 0x0F in frame[0] >> 3).
        memset(frame, 0, sizeof(frame));
        frame[0] = uint8_t(kGestureIdDoubleClick << 3);
        frame[3] = 0x42u;
        finalizeChecksum(frame);
        assert(classifyGestureFrame(frame, sizeof(frame), &gid) == GestureKind::DoubleTap);
        assert(gid == kGestureIdDoubleClick);
        assert(isDoubleTapGesture(frame, sizeof(frame)));

        // Single-bit corruption fails checksum.
        frame[3] ^= 0x01u;
        assert(classifyGestureFrame(frame, sizeof(frame), &gid) == GestureKind::BadChecksum);
        assert(!isDoubleTapGesture(frame, sizeof(frame)));

        // Extended gesture format: gid == 0x1E, subcmd == 0x01 -> gid = frame[2].
        memset(frame, 0, sizeof(frame));
        frame[0] = uint8_t(kGestureIdExtended << 3);
        frame[1] = kGestureExtSubcmd;
        frame[2] = kGestureIdDoubleClick;
        finalizeChecksum(frame);
        assert(classifyGestureFrame(frame, sizeof(frame), &gid) == GestureKind::DoubleTap);
        assert(gid == kGestureIdDoubleClick);

        // Extended non-double-tap gesture -> Other (must not wake).
        frame[2] = 0x10u;
        finalizeChecksum(frame);
        assert(classifyGestureFrame(frame, sizeof(frame), &gid) == GestureKind::Other);
        assert(gid == 0x10u);

        // Six-0x77 recovery frame rejected even when checksum byte is forged to 0.
        memset(frame, 0, sizeof(frame));
        for (unsigned i = 0; i < 6u; ++i) frame[i] = 0x77u;
        finalizeChecksum(frame);
        assert(classifyGestureFrame(frame, sizeof(frame), &gid) == GestureKind::Recovery);
    }

    // 2. Display sleep (CPU awake) -> S2idle handoff -> wake firmware reload.
    {
        FakeDt2wHw hw;
        TouchWakeMachine m;

        // Enter display sleep with DT2W enabled: sends 0x13 once, arms TLMM IRQ.
        assert(m.stepDt2w(hw, true, false, true, true, false) == kAsleepWaitMs);
        assert(m.phase == WakePhase::Asleep && m.dt2wActive && m.dt2wArmedCount == 1);
        assert(hw.armGestureCalls == 1 && hw.irqArmed && !hw.s2idleArmed && hw.sleepCalls == 0);

        // Gesture interrupt while display asleep (CPU awake): drains gesture packet and re-arms.
        hw.pendingEdges = 2;
        assert(m.stepDt2w(hw, true, false, true, true, false) == kAsleepWaitMs);
        assert(hw.gestureReads == 2 && m.dt2wEvents == 2 && hw.irqArmed && hw.armGestureCalls == 1);

        // System enters S2idle: masks TLMM IRQ, hands off to kernel PDC without re-sending 0x13 or 0x11.
        assert(m.stepDt2w(hw, true, true, true, true, false) == kAsleepWaitMs);
        assert(m.dt2wActive && !hw.irqArmed && hw.s2idleArmed && hw.handoffCalls == 1);
        assert(hw.armGestureCalls == 1 && hw.sleepCalls == 0);

        // System wakes from S2idle: disarms S2idle touch flag and reloads cascade firmware.
        assert(m.stepDt2w(hw, false, false, true, true, false) == kActiveIdleWaitMs);
        assert(m.phase == WakePhase::Active && !m.dt2wActive && !hw.s2idleArmed);
        assert(hw.wakeFromSleepCalls == 1 && hw.reloadCalls == 1 && hw.irqArmed);
    }

    // 3. One-way disarm while asleep (matches Linux 0248 nvt_pm_suspend): disabling DT2W
    //    while asleep sends 0x11 deep sleep; re-enabling waits for next wake.
    {
        FakeDt2wHw hw;
        TouchWakeMachine m;

        assert(m.stepDt2w(hw, true, false, true, true, false) == kAsleepWaitMs);
        assert(m.dt2wActive && hw.armGestureCalls == 1);

        assert(m.stepDt2w(hw, true, false, false, true, false) == kAsleepWaitMs);
        assert(!m.dt2wActive && hw.disarmToDeepCalls == 1 && !hw.irqArmed && !hw.s2idleArmed);

        // Re-enabling while still in deep sleep does NOT re-arm 0x13.
        assert(m.stepDt2w(hw, true, true, true, true, false) == kAsleepWaitMs);
        assert(!m.dt2wActive && hw.armGestureCalls == 1 && hw.handoffCalls == 0 && !hw.s2idleArmed);
    }

    // 4. Unhealthy firmware (forceReload == true) or DT2W disabled falls back to standard onSleep (0x11).
    {
        FakeDt2wHw hw;
        TouchWakeMachine m;
        m.forceReload = true;

        assert(m.stepDt2w(hw, true, true, true, true, false) == kAsleepWaitMs);
        assert(!m.dt2wActive && hw.armGestureCalls == 0 && hw.sleepCalls == 1 && !hw.s2idleArmed);
    }
    {
        FakeDt2wHw hw;
        TouchWakeMachine m;

        assert(m.stepDt2w(hw, true, true, false, true, false) == kAsleepWaitMs);
        assert(!m.dt2wActive && hw.armGestureCalls == 0 && hw.sleepCalls == 1 && !hw.s2idleArmed);
    }

    // 5. SoftDoubleTap detector (BaldurButtons soft screen-off with BaldurTouchMute=1).
    {
        SoftDoubleTap dt;

        // Clean single-finger double tap.
        assert(!dt.feed(1, 1, false, 500, 800, 1000));
        assert(!dt.feed(0, 0, false, 0, 0, 1080));
        assert(!dt.feed(1, 1, false, 540, 830, 1220));
        assert(dt.feed(0, 0, false, 0, 0, 1300));

        // Gap too long (> kMaxTapGapMs) must not trigger.
        assert(!dt.feed(1, 1, false, 500, 800, 2000));
        assert(!dt.feed(0, 0, false, 0, 0, 2060));
        assert(!dt.feed(1, 1, false, 500, 800, 2600));
        assert(!dt.feed(0, 0, false, 0, 0, 2660));

        // Second tap too far away (> kMaxPairDistPx) must not trigger.
        dt.reset();
        assert(!dt.feed(1, 1, false, 200, 200, 3000));
        assert(!dt.feed(0, 0, false, 0, 0, 3060));
        assert(!dt.feed(1, 1, false, 600, 200, 3180));
        assert(!dt.feed(0, 0, false, 0, 0, 3240));

        // Long press (> kMaxTapDurationMs) rejected.
        dt.reset();
        assert(!dt.feed(1, 1, false, 500, 800, 4000));
        assert(!dt.feed(0, 0, false, 0, 0, 4400));
        assert(!dt.feed(1, 1, false, 500, 800, 4500));
        assert(!dt.feed(0, 0, false, 0, 0, 4560));

        // Multi-touch or palm rejected.
        dt.reset();
        assert(!dt.feed(1, 1, false, 500, 800, 5000));
        assert(!dt.feed(2, 1, false, 500, 800, 5030));
        assert(!dt.feed(0, 0, false, 0, 0, 5070));
        assert(!dt.feed(1, 1, false, 500, 800, 5180));
        assert(!dt.feed(0, 0, false, 0, 0, 5230));
    }

    return 0;
}
