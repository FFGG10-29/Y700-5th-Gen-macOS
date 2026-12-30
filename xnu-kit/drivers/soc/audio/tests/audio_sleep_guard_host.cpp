// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurAudio S2idle sleep/wake coordination (AudioSleepGuard.h).
#include <cassert>
#include <cstdio>

#include "AudioSleepGuard.h"

using namespace baldur;

int main() {
    int tok1 = 1, tok2 = 2, tok3 = 3;

    // 1. Sleep while idle (no active playback): acks immediately, no quiesce wait.
    {
        AudioSleepGuard g{};
        auto a = g.onWillSleep(&tok1, false, 1000);
        assert(!a.needAck && !a.kickWorker && a.staleRef == nullptr);
        assert(g.sleeping && !g.waitingQuiesce && g.sleeps == 1);
        assert(g.pollQuiesce(false, 1010) == nullptr);
        auto w = g.onWake(false);
        assert(!g.sleeping && g.wakes == 1 && !w.kickWorker);
        assert(!g.consumeResumeAfterSleep(false));
    }

    // 2. Active playback during WillSleep: defers ack until graph unwinds, duplicate WillSleep acks immediately,
    //    and wake re-enables playback graph cleanly when CoreAudio still wants output.
    {
        AudioSleepGuard g{};
        auto a1 = g.onWillSleep(&tok1, true, 2000);
        assert(a1.needAck && a1.kickWorker && a1.staleRef == nullptr);
        assert(g.sleeping && g.waitingQuiesce);

        // Still unwinding after 100 ms -> keeps holding ack.
        bool timedOut = false;
        assert(g.pollQuiesce(true, 2100, &timedOut) == nullptr && !timedOut);

        // Graph closed & amps off -> releases powerRef immediately.
        assert(g.pollQuiesce(false, 2150, &timedOut) == &tok1 && !timedOut);
        assert(g.sleeps == 1 && g.quiesceOk == 1 && !g.waitingQuiesce);

        // Duplicate WillSleep while already asleep -> immediate ack.
        auto a2 = g.onWillSleep(&tok2, false, 2200);
        assert(!a2.needAck && !a2.kickWorker);

        // System wakes with CoreAudio still streaming -> worker kicked and resume consumed once.
        auto w = g.onWake(true);
        assert(w.kickWorker && w.staleRef == nullptr && !g.sleeping);
        assert(g.consumeResumeAfterSleep(true));
        assert(g.resumes == 1);
        assert(!g.consumeResumeAfterSleep(true));
    }

    // 3. Quiesce timeout safety bound: never hangs system sleep even if DSP stalls during teardown.
    {
        AudioSleepGuard g{};
        auto a = g.onWillSleep(&tok1, true, 5000);
        assert(a.needAck);
        bool timedOut = false;
        assert(g.pollQuiesce(true, 5000 + AudioSleepGuard::kQuiesceBudgetMs - 1, &timedOut) == nullptr);
        assert(g.pollQuiesce(true, 5000 + AudioSleepGuard::kQuiesceBudgetMs, &timedOut) == &tok1);
        assert(timedOut && g.quiesceTimeout == 1 && !g.waitingQuiesce);
    }

    // 4. Sleep cancelled (WillNotSleep) before quiesce completes: staleRef acked cleanly.
    {
        AudioSleepGuard g{};
        auto a = g.onWillSleep(&tok3, true, 9000);
        assert(a.needAck);
        auto w = g.onWake(true);
        assert(w.staleRef == &tok3 && w.kickWorker && !g.sleeping && !g.waitingQuiesce);
        assert(g.pollQuiesce(false, 9100) == nullptr);
    }

    std::puts("PASS: audio-sleep-guard (idle, active quiesce+resume, duplicate WillSleep, timeout bound, cancel)");
    return 0;
}
