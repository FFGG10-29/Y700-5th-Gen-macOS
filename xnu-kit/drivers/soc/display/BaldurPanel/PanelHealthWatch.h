// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable panel health watch state machine for BaldurPanel (adapted from OPPO #422 for Y700 5th Gen / baldur).
//
// While the glass is lit, periodically checks MIPI DCS `get_power_mode` (0x0a, expecting 0x9c: booster on, sleep out,
// normal mode, display on). If a lit, previously responsive panel stops answering 0x9c for kWatchBadInARow consecutive
// probes, triggers up to kWatchRestarts recovery restarts (`PanelSleep::down()` + `PanelSleep::up()`) before standing
// down (`alone = true`) until the next off/on cycle so a misbehaving readback never blinks the screen endlessly.
//
// Hardware readback hook (SM8850 baldur, CSOT NT36523 dual-DSI video mode):
//   - DSI0 phys base in BaldurPanel.cpp: 0x09ac0000 (DSI1: 0x09ac3000), Mdp: 0x09801000.
//   - Required on-device verification before enabling `baldur-panel-watch=1` by default:
//       1. Exact SM8850 DSI0 BTA / readback registers (`DSI_RDBK_DATA_CTRL`, `DSI_RDBK_DATA0..3`, CMD_DMA BTA flag)
//          and video-mode BLLP command/BTA safety without disturbing active scanout or Novatek TDDI touch.
//       2. Confirmed DCS 0x0a response data type (0x21) and power-mode byte (0x9c) on CSOT NT36523.
//
// No kernel dependencies; host-tested in tests/panel_health_watch_host.cpp.
#pragma once
#include <stdint.h>

namespace baldurpanel {

constexpr uint32_t kWatchEveryMs = 5000u;     // cadence when healthy
constexpr uint32_t kWatchAgainMs = 200u;      // quick retry cadence after an odd/silent probe or restart
constexpr uint32_t kWatchSettleMs = 2000u;    // settle delay after panel lights before first probe
constexpr uint32_t kWatchBadInARow = 3u;      // consecutive bad probes before acting
constexpr uint32_t kWatchRestarts = 2u;       // max restarts without a good reply before standing down
constexpr uint32_t kWatchPowerModeOn = 0x9cu; // MIPI DCS 0x0a normal awake display-on value
constexpr uint32_t kDcsShortRead1Byte = 0x21u;

// First 32-bit word of the DSI host readback FIFO (packet header byte in [31:24], payload byte 0 in [23:16]).
inline bool parsePowerModeResponse(uint32_t word, uint32_t &mode)
{
    if ((word >> 24) != kDcsShortRead1Byte) return false;
    mode = (word >> 16) & 0xffu;
    return true;
}

enum class WatchAction : uint32_t { Nothing, Read, Restart };

struct HealthWatch {
    uint32_t dueMs = 0;       // 32-bit millisecond timestamp of next scheduled step
    uint32_t bad = 0;         // consecutive non-0x9c or failed probes
    uint32_t restarts = 0;    // restarts issued since last good 0x9c reply
    bool lit = false;         // panel was lit at previous watchStep()
    bool known = false;       // panel answered 0x9c at least once during this lit cycle
    bool alone = false;       // stood down until panel goes unlit (!lit)
    uint32_t looks = 0;       // total probes completed
    uint32_t odd = 0;         // probes that replied with unexpected data/mode
    uint32_t silent = 0;      // probes that failed/timed out without valid response
    uint32_t restarted = 0;   // recovery restarts performed
    uint32_t helped = 0;      // recoveries followed by a good 0x9c reply
};

// Called periodically while display services run. `lit` must be true only when panel is awake and idle from transitions.
inline WatchAction watchStep(HealthWatch &w, uint32_t nowMs, bool lit)
{
    if (!lit) {
        w.lit = w.known = w.alone = false;
        w.bad = w.restarts = 0u;
        return WatchAction::Nothing;
    }
    if (!w.lit) {
        w.lit = true;
        w.dueMs = nowMs + kWatchSettleMs;
        return WatchAction::Nothing;
    }
    if (w.alone || static_cast<int32_t>(nowMs - w.dueMs) < 0) return WatchAction::Nothing;
    return w.bad >= kWatchBadInARow ? WatchAction::Restart : WatchAction::Read;
}

// Record the result of one WatchAction::Read probe (`said` == valid DCS 1-byte response parsed).
inline void watchHeard(HealthWatch &w, uint32_t nowMs, bool said, uint32_t mode)
{
    ++w.looks;
    if (said && mode == kWatchPowerModeOn) {
        if (w.restarts != 0u) ++w.helped;
        w.bad = w.restarts = 0u;
        w.known = true;
        w.dueMs = nowMs + kWatchEveryMs;
        return;
    }
    if (said) ++w.odd;
    else ++w.silent;
    w.dueMs = nowMs + kWatchAgainMs;
    if (++w.bad < kWatchBadInARow) return;
    // Never restart if the panel never answered 0x9c in this lit session, or if kWatchRestarts didn't recover it.
    if (!w.known || w.restarts >= kWatchRestarts) w.alone = true;
}

// Record completion of one WatchAction::Restart attempt.
inline void watchRestarted(HealthWatch &w, uint32_t nowMs)
{
    ++w.restarted;
    ++w.restarts;
    w.bad = 0u;
    w.dueMs = nowMs + kWatchAgainMs;
}

}  // namespace baldurpanel
