// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure synchronization and state-transition helpers for Adreno 840v2 hang recovery
// (BaldurGpuProbe.cpp) and AGXDeviceUserClient::live(mWaitFence) teardown checks
// (BaldurAgxAccelerator.cpp). Header-only so host unit tests exercise the exact
// production state machine under ASan/UBSan and ThreadSanitizer.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace baldur_gpu_recovery {

enum class WaitFenceTailOutcome : uint8_t {
    Retired = 0,
    ConnectionInactive = 1,
};

static inline WaitFenceTailOutcome waitFenceTailOutcome(bool closed, bool stopped) {
    return (closed || stopped) ? WaitFenceTailOutcome::ConnectionInactive : WaitFenceTailOutcome::Retired;
}

static inline bool shouldDeferSpaceFree(bool wasCurrentSpace, bool switchRetired) {
    return wasCurrentSpace && !switchRetired;
}

struct SubmitTraceEntry {
    uint32_t fence;
    uint32_t space;
    uint32_t asid;
    uint32_t nIbs;
    uint64_t firstIb;
    uint32_t firstDwords;
    uint16_t ringStart;
    uint16_t ringEnd;
    uint8_t  switchedSpace;
    uint8_t  valid;
    uint16_t reserved;
};

struct SubmitTraceRing {
    static constexpr size_t kCapacity = 16u;

    SubmitTraceEntry entries[kCapacity] = {};
    uint32_t head = 0u;
    uint32_t count = 0u;

    void clear() {
        head = 0u;
        count = 0u;
        for (size_t i = 0; i < kCapacity; ++i) {
            entries[i].valid = 0u;
        }
    }

    void record(const SubmitTraceEntry &entry) {
        SubmitTraceEntry copy = entry;
        copy.valid = 1u;
        entries[head] = copy;
        head = static_cast<uint32_t>((head + 1u) % kCapacity);
        if (count < kCapacity) {
            ++count;
        }
    }

    // Collects recorded submissions with fence > retiredFence (signed 32-bit wrap-safe)
    // in chronological order so out[0] is the earliest unretired submission on a hang.
    size_t collectUnretired(uint32_t retiredFence, SubmitTraceEntry *out, size_t maxOut) const {
        if (!out || maxOut == 0u || count == 0u) return 0u;
        const size_t n = (count < kCapacity) ? count : kCapacity;
        const size_t oldest = (head + kCapacity - n) % kCapacity;
        size_t written = 0u;
        for (size_t i = 0; i < n && written < maxOut; ++i) {
            const SubmitTraceEntry &e = entries[(oldest + i) % kCapacity];
            if (!e.valid) continue;
            if (static_cast<int32_t>(e.fence - retiredFence) > 0) {
                out[written++] = e;
            }
        }
        return written;
    }
};

struct RecoveryGuard {
    static constexpr uint32_t kGateClosed = 1u << 31;
    static constexpr uint32_t kWaiterMask = kGateClosed - 1u;

    // Bit 31: gate closed (recovery in progress or GPU down); bits 0..30: active waiter count.
    // Single-word CAS prevents speculative waiter bumps after beginRecovery(), so once waiters()
    // reaches 0 while closed it stays monotonically 0 until endRecovery(reopenGate=true).
    volatile uint32_t waitGate = 0u;
    volatile uint32_t hfiGen = 0u;
    volatile uint32_t ifpcSuppressed = 0u;
    volatile uint32_t recovering = 0u;

    bool tryEnterWait(const volatile bool *apiUp) {
        if (!apiUp || !__atomic_load_n(apiUp, __ATOMIC_ACQUIRE)) return false;
        uint32_t cur = __atomic_load_n(&waitGate, __ATOMIC_ACQUIRE);
        for (;;) {
            if ((cur & kGateClosed) != 0u) return false;
            if ((cur & kWaiterMask) == kWaiterMask) return false;
            if (__atomic_compare_exchange_n(&waitGate, &cur, cur + 1u, true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return true;
            }
        }
    }

    // Returns true when the last active waiter exits (count 1 -> 0) so the caller
    // can wake a recovery thread draining waiters.
    bool leaveWait() {
        const uint32_t after = __atomic_sub_fetch(&waitGate, 1u, __ATOMIC_ACQ_REL);
        return (after & kWaiterMask) == 0u;
    }

    uint32_t waiters() const {
        return __atomic_load_n(&waitGate, __ATOMIC_ACQUIRE) & kWaiterMask;
    }

    bool gateClosed() const {
        return (__atomic_load_n(&waitGate, __ATOMIC_ACQUIRE) & kGateClosed) != 0u;
    }

    bool isRecovering() const {
        return __atomic_load_n(&recovering, __ATOMIC_ACQUIRE) != 0u;
    }

    // During a transient hang recovery, keep shared status pages non-poisoned so userspace
    // (NMAdrenoMetal / WindowServer) does not latch permanent device-lost (-6) before recovery finishes.
    bool statusEffectivelyUp(bool apiUp) const {
        return apiUp || isRecovering();
    }

    // Suppresses IFPC without overwriting policy/user gGpuIfpcWant, closes the waiter gate,
    // marks the GPU API down, and advances the HFI session generation so any pre-recovery vote
    // queued behind gHfiLock is rejected even after recovery completes.
    uint32_t beginRecovery(volatile bool *apiUp) {
        __atomic_store_n(&recovering, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&ifpcSuppressed, 1u, __ATOMIC_RELEASE);
        __atomic_or_fetch(&waitGate, kGateClosed, __ATOMIC_ACQ_REL);
        if (apiUp) {
            __atomic_store_n(apiUp, false, __ATOMIC_SEQ_CST);
        }
        return __atomic_add_fetch(&hfiGen, 1u, __ATOMIC_SEQ_CST);
    }

    void endRecovery(bool reopenGate) {
        if (reopenGate) {
            __atomic_and_fetch(&waitGate, ~kGateClosed, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&ifpcSuppressed, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&recovering, 0u, __ATOMIC_RELEASE);
    }

    uint32_t snapshotHfiGen() const {
        return __atomic_load_n(&hfiGen, __ATOMIC_ACQUIRE);
    }

    bool canVoteHfi(const volatile bool *apiUp, bool hfiMapped, uint32_t expectedGen) const {
        return apiUp && __atomic_load_n(apiUp, __ATOMIC_ACQUIRE) && hfiMapped &&
               (__atomic_load_n(&hfiGen, __ATOMIC_ACQUIRE) == expectedGen);
    }

    bool effectiveIfpcWant(const volatile uint32_t *want) const {
        return want && (__atomic_load_n(&ifpcSuppressed, __ATOMIC_ACQUIRE) == 0u) &&
               (__atomic_load_n(want, __ATOMIC_ACQUIRE) != 0u);
    }

    static bool recoverySucceeded(bool coreOk, bool hasFenceView) {
        return coreOk && hasFenceView;
    }
};

template <typename WakeFn>
struct WaiterScope {
    RecoveryGuard *guard;
    WakeFn wakeFn;
    bool entered;

    WaiterScope(RecoveryGuard *g, const volatile bool *apiUp, WakeFn fn)
        : guard(g), wakeFn(fn), entered(g && g->tryEnterWait(apiUp)) {}

    ~WaiterScope() {
        if (entered && guard->leaveWait()) {
            wakeFn();
        }
    }

    WaiterScope(const WaiterScope &) = delete;
    WaiterScope &operator=(const WaiterScope &) = delete;
};

} // namespace baldur_gpu_recovery
