// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ worker idle-backoff and submission UCHE flush policy for BaldurGpuProbe.
// Tested under Mac host ASan+UBSan in xnu-kit/drivers/soc/gpu/tests/baldur-gpu-sm8850.cpp.
#pragma once

#include <stdint.h>

namespace baldur_gpu_idle {

constexpr uint32_t kActiveTickMs     = 16u;   // 62.5 Hz active DCVS/IFPC loop
constexpr uint32_t kLightIdleTickMs  = 100u;  // 10 Hz once settled idle >= 250 ms
constexpr uint32_t kDeepIdleTickMs   = 250u;  // 4 Hz once settled idle >= 1000 ms
constexpr uint32_t kWatchdogTickMs   = 2000u; // 0.5 Hz when both DCVS and IFPC are off
constexpr uint64_t kLightIdleAfterMs = 250ULL;
constexpr uint64_t kDeepIdleAfterMs  = 1000ULL;

struct WorkerSleepInput {
    bool     dcvsOn;
    bool     ifpcOn;
    bool     ifpcWant;
    bool     dcvsTransitionPending; // wantDcvs != isDcvs
    bool     backoffEnabled;        // gpu-idle-backoff (default true)
    bool     uiActive;
    bool     hasPendingFence;       // issued != retired
    uint32_t curOpp;                // 1 = floor OPP (160 MHz)
    bool     minbwWant;
    bool     minbwActive;
    bool     ifpcSettled;           // fast: minbwActive && !coreOob; legacy: !coreOob
    uint64_t idleMs;                // settled idle duration in ms
};

inline uint32_t computeWorkerSleepMs(const WorkerSleepInput &in) {
    if (!in.dcvsOn && !in.ifpcOn && !in.ifpcWant) return kWatchdogTickMs;
    if (!in.backoffEnabled) return kActiveTickMs;
    if (in.dcvsTransitionPending || (in.ifpcWant != in.ifpcOn)) return kActiveTickMs;
    if (in.hasPendingFence || in.uiActive) return kActiveTickMs;
    if (in.dcvsOn && in.curOpp > 1u) return kActiveTickMs;
    if (in.minbwWant && !in.minbwActive) return kActiveTickMs;
    if (in.ifpcOn && !in.ifpcSettled) return kActiveTickMs;
    if (in.idleMs >= kDeepIdleAfterMs) return kDeepIdleTickMs;
    if (in.idleMs >= kLightIdleAfterMs) return kLightIdleTickMs;
    return kActiveTickMs;
}

// Submission prologue UCHE flush/invalidate + CP_WAIT_FOR_IDLE policy:
//   mode != 0 (default 1): emit on every submission (conservative baseline)
//   mode == 0 (opt-in):    emit only on address-space switch (spaceSwitched == true)
inline bool submitNeedsUcheFlush(uint32_t submitUcheMode, bool spaceSwitched) {
    return (submitUcheMode != 0u) || spaceSwitched;
}

// Idle MINBW transition policy for gpuDcvsTick():
//   - Explicitly enters MINBW when gpu-minbw=1 (minbwWant) and settled idle >= 80 ms.
//   - When fast-IFPC (ifpcOn && ifpcFast) entered MINBW after 80 ms idle, keep MINBW active
//     even if minbwWant == 0 until GPU becomes non-idle (fenceMoved, uiActive, busy/idleMs==0,
//     OPP change) or fast-IFPC is turned off. Prevents 16 ms HFI ping-pong between MINBW and bwIdx=1.
struct MinBwTransitionInput {
    bool     prevMinBw;
    bool     minbwWant;
    bool     ifpcOn;
    bool     ifpcFast;
    bool     sameOpp;     // nextOpp == prevOpp
    bool     fenceMoved;
    bool     uiActive;
    uint64_t idleMs;      // gDcvs.idleMs (0 when busyPct >= 1 || fenceMoved)
};

inline bool computeEffectiveMinBw(const MinBwTransitionInput &in) {
    const bool idleReady = (in.idleMs >= 80ULL) && !in.fenceMoved && !in.uiActive;
    const bool wantMinBw = in.sameOpp && in.minbwWant && idleReady;
    const bool ifpcHoldMinBw = in.prevMinBw && in.ifpcOn && in.ifpcFast &&
                               in.sameOpp && (in.idleMs > 0ULL) && !in.fenceMoved && !in.uiActive;
    const bool leaveMinBw = in.prevMinBw && (!in.sameOpp || in.fenceMoved || in.uiActive ||
                                             (!wantMinBw && !ifpcHoldMinBw));
    return wantMinBw ? true : (in.prevMinBw && !leaveMinBw);
}

}  // namespace baldur_gpu_idle
