// SPDX-License-Identifier: BSD-2-Clause-Patent
// AudioSleepGuard.h: portable S2idle sleep/wake coordination state machine for BaldurAudio.
//
// Ensures active AudioReach playback graphs and AW88461 smart amplifiers are cleanly stopped
// before system sleep (kIOMessageSystemWillSleep) and reopened cleanly on wake
// (kIOMessageSystemHasPoweredOn) when CoreAudio still holds an active output stream.
#pragma once

#include <stdint.h>

namespace baldur {

struct AudioPmCallbackAction {
    bool needAck = false;
    bool kickWorker = false;
    void *staleRef = nullptr;
};

struct AudioSleepGuard {
    static constexpr uint32_t kSleepAckUs = 5000000u;     // 5 s IOPMrootDomain ack budget
    static constexpr uint64_t kQuiesceBudgetMs = 4500u;   // bounded wait before force-acking sleep

    bool sleeping = false;
    bool waitingQuiesce = false;
    bool stoppedForSleep = false;
    uint64_t sleepStartMs = 0;
    void *pendingRef = nullptr;

    uint32_t sleeps = 0;
    uint32_t wakes = 0;
    uint32_t quiesceOk = 0;
    uint32_t quiesceTimeout = 0;
    uint32_t resumes = 0;

    // Called under lock from IOPMrootDomain's sleep/wake callback on kIOMessageSystemWillSleep.
    AudioPmCallbackAction onWillSleep(void *powerRef, bool playbackActive, uint64_t nowMs) {
        AudioPmCallbackAction act{};
        if (sleeping && !waitingQuiesce) {
            // Duplicate WillSleep while already parked asleep: acknowledge immediately.
            return act;
        }
        sleeping = true;
        if (!playbackActive) {
            ++sleeps;
            waitingQuiesce = false;
            act.staleRef = pendingRef;
            pendingRef = nullptr;
            return act;
        }
        waitingQuiesce = true;
        stoppedForSleep = true;
        sleepStartMs = nowMs;
        act.staleRef = pendingRef;
        pendingRef = powerRef;
        act.needAck = (powerRef != nullptr);
        act.kickWorker = true;
        return act;
    }

    // Called under lock from IOPMrootDomain's callback on kIOMessageSystemHasPoweredOn
    // or kIOMessageSystemWillNotSleep.
    AudioPmCallbackAction onWake(bool playbackRequested) {
        AudioPmCallbackAction act{};
        sleeping = false;
        waitingQuiesce = false;
        act.staleRef = pendingRef;
        pendingRef = nullptr;
        ++wakes;
        if (playbackRequested || stoppedForSleep) {
            act.kickWorker = true;
        }
        return act;
    }

    // Called under lock by the worker thread on each pass while waitingQuiesce is true.
    // Returns a non-null powerRef to acknowledge outside the lock once playback is stopped
    // or the bounded quiesce budget expires (so system sleep can never hang).
    void *pollQuiesce(bool playbackActive, uint64_t nowMs, bool *timedOut = nullptr) {
        if (timedOut) *timedOut = false;
        if (!waitingQuiesce) return nullptr;
        const bool expired = (nowMs >= sleepStartMs) && ((nowMs - sleepStartMs) >= kQuiesceBudgetMs);
        if (playbackActive && !expired) return nullptr;

        waitingQuiesce = false;
        ++sleeps;
        if (!playbackActive) {
            ++quiesceOk;
        } else {
            ++quiesceTimeout;
            if (timedOut) *timedOut = true;
        }
        void *ref = pendingRef;
        pendingRef = nullptr;
        return ref;
    }

    // Called under lock after wake when CoreAudio still wants output: clears the sleep-stop
    // marker so the worker resets attemptedEpoch and cleanly reopens the AudioReach graph.
    bool consumeResumeAfterSleep(bool playbackRequested) {
        if (sleeping || !stoppedForSleep) return false;
        stoppedForSleep = false;
        if (!playbackRequested) return false;
        ++resumes;
        return true;
    }
};

}  // namespace baldur
