// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Line-counter VBlank pacing for external DisplayPort (BaldurDpClock.h).
//
// Computes the refresh timestamp told to macOS and the next timer deadline from the DPU INTF0
// line counter rather than letting a free-running timer drift against the monitor's actual
// pixel clock (e.g. 59.94 Hz vs 60.00 Hz). Pure logic; all timestamps are in the caller's unit
// (mach ticks or nanoseconds).
#include <stdint.h>

namespace baldur_dp_clock {

struct Next {
  uint64_t told;  // refresh timestamp reported to macOS now
  uint64_t wake;  // deadline to wake for the following refresh
  uint64_t off;   // distance from the monitor's actual refresh when the timer fired
};

// Timer fired at `now` (planned for `planned`). `since` and `left` come from the monitor's line
// counter (time since the last refresh and time until the next one); `known` is true when the
// counter reading is valid. A timer up to half a refresh early represents the upcoming refresh;
// otherwise the one that just passed. `before` prevents reporting the same refresh twice.
inline Next next(uint64_t now, uint64_t planned, uint64_t interval, bool known,
                 uint64_t since, uint64_t left, uint64_t before)
{
  Next n = {now, planned + interval, 0};
  if (known && interval && since <= now && since + left >= interval / 2 &&
      since + left <= 2 * interval) {
    const bool early = left < since && left < interval / 2;
    n.told = early ? now + left : now - since;
    n.off = early ? left : since;
    if (before && n.told < before + interval / 2) n.told = before + interval;
    n.wake = (early ? now + left : now - since) + interval;
  }
  if (n.wake <= now) n.wake = now + interval;
  return n;
}

// First timer wake: align to the monitor's next refresh when the line counter is available.
inline uint64_t first(uint64_t now, uint64_t interval, bool known, uint64_t left)
{
  return known && left && left <= interval ? now + left : now + interval;
}

// Convert DPU INTF0 line counter (`line` in [0, vTotal)) and frame `period` into `(since, left)`.
inline bool placeFromLine(uint32_t line, uint32_t vTotal, uint64_t period,
                          uint64_t *since, uint64_t *left)
{
  if (!vTotal || !period || line >= vTotal || !since || !left) return false;
  const uint64_t past = (period * line) / vTotal;
  *since = past;
  *left = period - past;
  return true;
}

}  // namespace baldur_dp_clock
