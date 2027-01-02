// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurAudio runtime idle-quiesce state machine (AudioIdleGuard.h).
#include <cassert>
#include <cstdio>

#include "AudioIdleGuard.h"

using namespace baldur;

int main() {
    // 1. Default disabled: never enters IdlePending or Quiesced.
    {
        AudioIdleGuard g{};
        assert(!g.enabled && g.timeoutMs == 5000u);
        auto d = g.evaluate(true, false, false, 1000);
        assert(d.action == AudioIdleGuard::Action::None && d.nextWaitMs == 0);
        assert(!g.isPending() && !g.isQuiesced() && g.quiesces == 0 && g.resumes == 0);
    }

    // 2. Opt-in enabled: waits 5000 ms of inactivity, quiesces once, stays quiet until client resumes.
    {
        AudioIdleGuard g{};
        g.enabled = true;

        // Busy playback or capture stays Active with 0 idle wait.
        auto d = g.evaluate(true, true, false, 1000);
        assert(d.action == AudioIdleGuard::Action::None && d.nextWaitMs == 0);
        assert(!g.isPending() && !g.isQuiesced());

        // Clients become idle at t=2000 -> starts 5000 ms countdown.
        d = g.evaluate(true, false, false, 2000);
        assert(d.action == AudioIdleGuard::Action::None && d.nextWaitMs == 5000);
        assert(g.isPending() && !g.isQuiesced());

        // Still before 5000 ms (t=6999) -> returns remaining 1 ms.
        d = g.evaluate(true, false, false, 6999);
        assert(d.action == AudioIdleGuard::Action::None && d.nextWaitMs == 1);
        assert(g.isPending() && g.quiesces == 0);

        // At t=7000 (5000 ms elapsed) -> fires Quiesce and transitions to Quiesced with 0 wait.
        d = g.evaluate(true, false, false, 7000);
        assert(d.action == AudioIdleGuard::Action::Quiesce && d.nextWaitMs == 0);
        assert(g.isQuiesced() && !g.isPending() && g.quiesces == 1);

        // Subsequent idle passes while Quiesced remain no-ops with nextWaitMs == 0 (no polling).
        d = g.evaluate(true, false, false, 12000);
        assert(d.action == AudioIdleGuard::Action::None && d.nextWaitMs == 0);
        assert(g.isQuiesced() && g.quiesces == 1);

        // Playback or capture becomes active -> emits Resume once and returns to Active.
        d = g.evaluate(true, true, false, 12500);
        assert(d.action == AudioIdleGuard::Action::Resume && d.nextWaitMs == 0);
        assert(!g.isQuiesced() && !g.isPending() && g.resumes == 1);

        // Staying active does not emit duplicate Resume.
        d = g.evaluate(true, true, false, 12600);
        assert(d.action == AudioIdleGuard::Action::None && g.resumes == 1);
    }

    // 3. Client activity before timeout cancels pending quiesce cleanly (no Quiesce, no Resume).
    {
        AudioIdleGuard g{};
        g.enabled = true;
        auto d = g.evaluate(true, false, false, 100);
        assert(d.nextWaitMs == 5000);
        d = g.evaluate(true, true, false, 3000);
        assert(d.action == AudioIdleGuard::Action::None && d.nextWaitMs == 0);
        assert(!g.isPending() && !g.isQuiesced() && g.quiesces == 0 && g.resumes == 0);

        // Idle again restarts a fresh 5000 ms window from t=4000 (not t=100).
        d = g.evaluate(true, false, false, 4000);
        assert(d.nextWaitMs == 5000);
        d = g.evaluate(true, false, false, 8999);
        assert(d.action == AudioIdleGuard::Action::None && d.nextWaitMs == 1);
        d = g.evaluate(true, false, false, 9000);
        assert(d.action == AudioIdleGuard::Action::Quiesce && g.quiesces == 1);
    }

    // 4. System sleep cancels pending countdown without quiescing, and preserves Quiesced across sleep.
    {
        AudioIdleGuard g{};
        g.enabled = true;
        (void)g.evaluate(true, false, false, 500);
        assert(g.isPending());

        // S2idle begins during IdlePending -> countdown cleared; wakes cleanly with fresh 5000 ms window.
        auto d = g.evaluate(true, false, true, 1000);
        assert(d.action == AudioIdleGuard::Action::None && d.nextWaitMs == 0);
        assert(!g.isPending() && !g.isQuiesced());

        d = g.evaluate(true, false, false, 10000);
        assert(d.nextWaitMs == 5000);
        d = g.evaluate(true, false, false, 15000);
        assert(d.action == AudioIdleGuard::Action::Quiesce && g.isQuiesced());

        // Sleep while already Quiesced keeps Quiesced state until client activity resumes after wake.
        d = g.evaluate(true, false, true, 16000);
        assert(d.action == AudioIdleGuard::Action::None && g.isQuiesced());
        d = g.evaluate(true, false, false, 20000);
        assert(d.action == AudioIdleGuard::Action::None && g.isQuiesced());
        d = g.evaluate(true, true, false, 20100);
        assert(d.action == AudioIdleGuard::Action::Resume && !g.isQuiesced() && g.resumes == 1);
    }

    // 5. DSP down (!ready) resets state cleanly and never triggers Quiesce.
    {
        AudioIdleGuard g{};
        g.enabled = true;
        (void)g.evaluate(true, false, false, 100);
        assert(g.isPending());
        auto d = g.evaluate(false, false, false, 6000);
        assert(d.action == AudioIdleGuard::Action::None && d.nextWaitMs == 0);
        assert(!g.isPending() && !g.isQuiesced() && g.quiesces == 0);
    }

    std::puts("PASS: audio-idle-guard (default-off, 5000ms quiesce, resume-on-demand, sleep/DSP safety)");
    return 0;
}
