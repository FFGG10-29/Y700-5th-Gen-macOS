// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for BaldurPanel/PanelHealthWatch.h (adapted from OPPO #422).
#include "../PanelHealthWatch.h"
#include <cstdio>
#include <cstdlib>

using namespace baldurpanel;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

void testPacketParsing()
{
    uint32_t mode = 0u;
    CHECK(parsePowerModeResponse(0x219c0000u, mode) && mode == kWatchPowerModeOn);
    CHECK(parsePowerModeResponse(0x21081234u, mode) && mode == 0x08u);
    CHECK(!parsePowerModeResponse(0x229c0000u, mode));
    CHECK(!parsePowerModeResponse(0x1c9c0000u, mode));
}

void testSettleAndHealthyCadence()
{
    HealthWatch w{};
    uint32_t t = 1000u;

    // Unlit returns Nothing and keeps state cleared.
    CHECK(watchStep(w, t, false) == WatchAction::Nothing);
    CHECK(!w.lit && !w.known && !w.alone);

    // Transitioning to lit arms settle delay (kWatchSettleMs).
    CHECK(watchStep(w, t, true) == WatchAction::Nothing);
    CHECK(w.lit && w.dueMs == t + kWatchSettleMs);
    CHECK(watchStep(w, t + kWatchSettleMs - 1u, true) == WatchAction::Nothing);

    t += kWatchSettleMs;
    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, kWatchPowerModeOn);
    CHECK(w.known && w.looks == 1u && w.bad == 0u && w.dueMs == t + kWatchEveryMs);

    // No probe until kWatchEveryMs elapses.
    CHECK(watchStep(w, t + kWatchEveryMs - 1u, true) == WatchAction::Nothing);
    t += kWatchEveryMs;
    CHECK(watchStep(w, t, true) == WatchAction::Read);
}

void testUnknownPanelStandsDownWithoutRestarting()
{
    HealthWatch w{};
    uint32_t t = 1000u;
    CHECK(watchStep(w, t, true) == WatchAction::Nothing);
    t += kWatchSettleMs;

    // Never saw 0x9c since lighting (`known == false`): 3 bad replies mark `alone` and never request Restart.
    for (uint32_t i = 0; i < kWatchBadInARow; ++i) {
        CHECK(watchStep(w, t, true) == WatchAction::Read);
        watchHeard(w, t, false, 0u);
        t += kWatchAgainMs;
    }
    CHECK(!w.known && w.alone && w.silent == kWatchBadInARow && w.restarted == 0u);
    CHECK(watchStep(w, t + 60000u, true) == WatchAction::Nothing);

    // Turning screen off clears `alone` so the next wake retries cleanly.
    CHECK(watchStep(w, t + 60000u, false) == WatchAction::Nothing);
    CHECK(!w.alone && !w.lit && w.bad == 0u);
}

void testSingleGlitchAndRecoveryRestart()
{
    HealthWatch w{};
    uint32_t t = 5000u;
    (void)watchStep(w, t, true);
    t += kWatchSettleMs;
    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, kWatchPowerModeOn);
    t += kWatchEveryMs;

    // One odd response followed by good response does not trigger Restart.
    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, 0x08u);
    CHECK(w.odd == 1u && w.bad == 1u && w.restarted == 0u);
    t += kWatchAgainMs;
    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, kWatchPowerModeOn);
    CHECK(w.bad == 0u && w.helped == 0u && w.restarted == 0u);
    t += kWatchEveryMs;

    // Three consecutive bad replies on a known-good panel -> Restart -> recovers on next read -> helped++.
    for (uint32_t i = 0; i < kWatchBadInARow; ++i) {
        CHECK(watchStep(w, t, true) == WatchAction::Read);
        watchHeard(w, t, i == 0u, 0x08u);
        t += kWatchAgainMs;
    }
    CHECK(!w.alone && w.bad == kWatchBadInARow);
    CHECK(watchStep(w, t, true) == WatchAction::Restart);
    watchRestarted(w, t);
    CHECK(w.restarted == 1u && w.restarts == 1u && w.bad == 0u);
    t += kWatchAgainMs;

    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, kWatchPowerModeOn);
    CHECK(w.helped == 1u && w.restarts == 0u && !w.alone);
}

void testRestartBudgetExhaustionAndWraparound()
{
    HealthWatch w{};
    uint32_t t = 0xfffffc00u;
    (void)watchStep(w, t, true);
    // Due across 32-bit wraparound: 0xfffffc00 + 2000 = 0x000003d0.
    CHECK(watchStep(w, 0xffffffffu, true) == WatchAction::Nothing);
    t += kWatchSettleMs;
    CHECK(watchStep(w, t, true) == WatchAction::Read);
    watchHeard(w, t, true, kWatchPowerModeOn);
    t += kWatchEveryMs;

    // Exhaust kWatchRestarts (2 restarts fail to restore 0x9c), then 3rd bad run sets `alone = true`.
    for (uint32_t r = 0; r < kWatchRestarts; ++r) {
        for (uint32_t i = 0; i < kWatchBadInARow; ++i) {
            CHECK(watchStep(w, t, true) == WatchAction::Read);
            watchHeard(w, t, false, 0u);
            t += kWatchAgainMs;
        }
        CHECK(!w.alone);
        CHECK(watchStep(w, t, true) == WatchAction::Restart);
        watchRestarted(w, t);
        t += kWatchAgainMs;
    }
    for (uint32_t i = 0; i < kWatchBadInARow; ++i) {
        CHECK(watchStep(w, t, true) == WatchAction::Read);
        watchHeard(w, t, false, 0u);
        t += kWatchAgainMs;
    }
    CHECK(w.alone && w.restarted == kWatchRestarts);
    CHECK(watchStep(w, t + kWatchEveryMs, true) == WatchAction::Nothing);
}

}  // namespace

int main()
{
    testPacketParsing();
    testSettleAndHealthyCadence();
    testUnknownPanelStandsDownWithoutRestarting();
    testSingleGlitchAndRecoveryRestart();
    testRestartBudgetExhaustionAndWraparound();
    if (failures) {
        std::printf("panel_health_watch_host: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("panel_health_watch_host: ok\n");
    return 0;
}
