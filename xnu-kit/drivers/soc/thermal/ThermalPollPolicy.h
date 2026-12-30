// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ adaptive polling and IORegistry diagnostic throttling policy for SM8850 (baldur)
// Sm8750Thermal. Cuts idle 10 Hz timer wakeups and ~150/s IORegistry property allocations
// while preserving 100 ms responsiveness whenever warm, throttling, or frequency-scaling.
#pragma once

#include <stdint.h>

namespace sm8750thermal::poll_policy {

constexpr unsigned kBasePeriodMs       = 100u;
constexpr unsigned kLightIdlePeriodMs  = 250u;
constexpr unsigned kDeepIdlePeriodMs   = 500u;
constexpr uint64_t kLightIdleAfterMs   = 2000u;
constexpr uint64_t kDeepIdleAfterMs    = 5000u;
constexpr uint64_t kXoIntervalMs       = 1000u;
constexpr uint64_t kDiagIntervalMs     = 1000u;
constexpr uint64_t kLogIntervalMs      = 60000u;
// Conservative cool ceiling: well below 80 C Quiet / 90 C Balanced / 95 C Performance trips.
constexpr int32_t  kCoolCeilingDeciC   = 550;

struct Input {
    bool     fastSwitchOrReadOnly = false; // false when polled mailbox schedutil drives CPUFreq
    bool     tsensHealthy         = false;
    int32_t  socPeakDeciC         = -1000;
    bool     nominalStage         = false; // envelope::Stage::Nominal
    unsigned skinGear             = 0u;
    bool     anyLimited           = false; // junction, skin, or floor ceiling active
    bool     stateChanged         = false; // mode/profile/stage/ceiling/gear/guard/gpuCap changed
    bool     freqChanged          = false; // SCMI levelChanges counter advanced
    bool     forceLog             = false; // periodic log tick needs freshly formatted diag
    uint64_t nowMs                = 0u;
};

struct Decision {
    bool     publishDiag  = true;
    unsigned nextPeriodMs = kBasePeriodMs;
};

struct Tracker {
    bool     haveXo        = false;
    bool     haveLog       = false;
    bool     haveDiag      = false;
    bool     haveCoolIdle  = false;
    uint64_t lastXoMs      = 0u;
    uint64_t lastLogMs     = 0u;
    uint64_t lastDiagMs    = 0u;
    uint64_t coolIdleStart = 0u;

    static bool checkInterval(uint64_t nowMs, bool &haveLast, uint64_t &lastMs, uint64_t intervalMs) {
        if (!haveLast || nowMs < lastMs || (nowMs - lastMs) >= intervalMs) {
            haveLast = true;
            lastMs = nowMs;
            return true;
        }
        return false;
    }

    bool shouldRunXo(uint64_t nowMs) {
        return checkInterval(nowMs, haveXo, lastXoMs, kXoIntervalMs);
    }

    bool shouldRunLog(uint64_t nowMs) {
        return checkInterval(nowMs, haveLog, lastLogMs, kLogIntervalMs);
    }

    Decision step(const Input &in) {
        Decision out{};
        const bool diagDue = !haveDiag || in.nowMs < lastDiagMs ||
                             (in.nowMs - lastDiagMs) >= kDiagIntervalMs;
        out.publishDiag = diagDue || in.stateChanged || in.forceLog;
        if (out.publishDiag) {
            haveDiag = true;
            lastDiagMs = in.nowMs;
        }

        const bool coolIdleEligible =
            in.fastSwitchOrReadOnly &&
            in.tsensHealthy &&
            in.nominalStage &&
            in.skinGear == 0u &&
            !in.anyLimited &&
            !in.stateChanged &&
            !in.freqChanged &&
            in.socPeakDeciC > -1000 &&
            in.socPeakDeciC < kCoolCeilingDeciC;

        if (!coolIdleEligible) {
            haveCoolIdle = false;
            out.nextPeriodMs = kBasePeriodMs;
            return out;
        }

        if (!haveCoolIdle || in.nowMs < coolIdleStart) {
            haveCoolIdle = true;
            coolIdleStart = in.nowMs;
            out.nextPeriodMs = kBasePeriodMs;
            return out;
        }

        const uint64_t idleElapsed = in.nowMs - coolIdleStart;
        if (idleElapsed >= kDeepIdleAfterMs) {
            out.nextPeriodMs = kDeepIdlePeriodMs;
        } else if (idleElapsed >= kLightIdleAfterMs) {
            out.nextPeriodMs = kLightIdlePeriodMs;
        } else {
            out.nextPeriodMs = kBasePeriodMs;
        }
        return out;
    }
};

}  // namespace sm8750thermal::poll_policy
