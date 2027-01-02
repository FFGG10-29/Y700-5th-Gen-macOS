// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable SMMU fault recovery budget for Sm8750Dpu (adapted from OPPO #410 for Y700 5th Gen / baldur).
//
// A single non-fatal display SMMU fault costs only the frame it hit: clear FSR (reading FAR/FSYNR0 before clearing) and
// continue scanout unless faults exceed kFaultMax either:
//   - within a kFaultMs time window, or
//   - consecutively with fewer than kFaultClean clean flips between them (so a fault stuck in one of the four SMMU
//     surface slots comes back before its run resets).
// Exceeding the budget latches `over = true`, prompting a sticky revert to the boot framebuffer for the rest of the boot.
// No kernel dependencies; host-tested in tests/dpu_fault_run_host.cpp.
#pragma once
#include <stdint.h>

namespace sm8750dpu {
namespace fault {

constexpr uint32_t kFaultMs = 2000u;
constexpr uint32_t kFaultMax = 8u;
constexpr uint32_t kFaultClean = 4u;

struct DpuFaultRun {
  uint32_t sinceMs = 0;   // window start for burst rate limit (within kFaultMs)
  uint32_t count = 0;     // faults inside current kFaultMs window
  uint32_t row = 0;       // faults in a row without kFaultClean clean flips
  uint32_t clean = 0;     // clean flips since last fault
  bool over = false;      // sticky budget exhaustion -> revert to boot framebuffer
};

// Record one observed SMMU fault at `nowMs` (unsigned subtraction tolerates 32-bit wraparound).
inline void faultFound(DpuFaultRun &run, uint32_t nowMs)
{
  if (run.count == 0u || static_cast<uint32_t>(nowMs - run.sinceMs) > kFaultMs) {
    run.sinceMs = nowMs;
    run.count = 0u;
  }
  run.clean = 0u;
  ++run.count;
  ++run.row;
  if (run.count > kFaultMax || run.row > kFaultMax) run.over = true;
}

// Record one clean flip (a real latched frame scanout with no SMMU fault).
// Do not call from idle watch ticks, or an idle display would reset `row` before a bad slot returns.
inline void faultNone(DpuFaultRun &run)
{
  if (run.row != 0u && ++run.clean >= kFaultClean) run.row = 0u;
}

}  // namespace fault
}  // namespace sm8750dpu
