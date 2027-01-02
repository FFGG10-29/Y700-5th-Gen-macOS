// SPDX-License-Identifier: BSD-2-Clause-Patent
// AudioIdleGuard.h: portable runtime idle-quiesce state machine for BaldurAudio.
//
// When enabled (opt-in via boot-arg baldur-audio-idle-quiesce=1), quiesces amplifier
// I2C/reset GPIO mappings (and unheld playback hardware) after kDefaultTimeoutMs of
// inactivity with no active playback or capture clients, eliminating idle work until
// CoreAudio opens a stream again.
#pragma once

#include <stdint.h>

namespace baldur {

struct AudioIdleGuard {
    static constexpr uint64_t kDefaultTimeoutMs = 5000u;

    enum class State : uint8_t {
        Active = 0,
        IdlePending = 1,
        Quiesced = 2,
    };

    enum class Action : uint8_t {
        None = 0,
        Quiesce = 1,
        Resume = 2,
    };

    struct Decision {
        Action action = Action::None;
        uint64_t nextWaitMs = 0;
    };

    bool enabled = false;
    uint64_t timeoutMs = kDefaultTimeoutMs;
    State state = State::Active;
    uint64_t idleSinceMs = 0;
    uint32_t quiesces = 0;
    uint32_t resumes = 0;

    bool isQuiesced() const { return state == State::Quiesced; }
    bool isPending() const { return state == State::IdlePending; }

    void reset() {
        state = State::Active;
        idleSinceMs = 0;
    }

    // Evaluate runtime idle state.
    // - ready: DSP/SPF is up and audio mode supports playback/capture.
    // - clientActive: playback graph active/requested or capture active/requested.
    // - sleeping: system sleep guard is asleep or awaiting S2idle quiesce.
    Decision evaluate(bool ready, bool clientActive, bool sleeping, uint64_t nowMs) {
        if (!enabled || !ready) {
            state = State::Active;
            idleSinceMs = 0;
            return {};
        }

        if (clientActive) {
            const bool wasQuiesced = (state == State::Quiesced);
            state = State::Active;
            idleSinceMs = 0;
            if (wasQuiesced) {
                ++resumes;
                return {Action::Resume, 0};
            }
            return {};
        }

        if (sleeping) {
            // Preserve Quiesced across system sleep; cancel any pending countdown until wake.
            if (state == State::IdlePending) {
                state = State::Active;
                idleSinceMs = 0;
            }
            return {};
        }

        switch (state) {
        case State::Active:
            if (timeoutMs == 0) {
                state = State::Quiesced;
                idleSinceMs = nowMs;
                ++quiesces;
                return {Action::Quiesce, 0};
            }
            state = State::IdlePending;
            idleSinceMs = nowMs;
            return {Action::None, timeoutMs};

        case State::IdlePending: {
            const uint64_t elapsed = (nowMs >= idleSinceMs) ? (nowMs - idleSinceMs) : 0;
            if (elapsed >= timeoutMs) {
                state = State::Quiesced;
                ++quiesces;
                return {Action::Quiesce, 0};
            }
            return {Action::None, timeoutMs - elapsed};
        }

        case State::Quiesced:
            return {Action::None, 0};
        }
        return {};
    }
};

} // namespace baldur
