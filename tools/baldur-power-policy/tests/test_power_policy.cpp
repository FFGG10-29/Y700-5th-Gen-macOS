// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for tools/baldur-power-policy/src/power_policy.h.
#include <assert.h>
#include <stdio.h>

#include "../src/power_policy.h"

static void testAcThermalHysteresis(void) {
  BaldurPowerConfig cfg;
  baldurPowerPolicyDefaults(&cfg);

  // Cool AC -> AC_PERF (profile=1, uncapped, 2s poll)
  BaldurPowerInput in = {true, false, false, 40000, BALDUR_MODE_UNKNOWN, false};
  BaldurPowerDecision d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.applyPolicy && d.mode == BALDUR_MODE_AC_PERF && d.thermalProfile == 1);
  assert(d.cap0Khz == 0 && d.cap1Khz == 0 && d.nextSleepSec == 2u);

  // Rise to 44 C -> stays AC_PERF (< 45 C exit)
  in.prevMode = d.mode;
  in.skinMc = 44000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_PERF);

  // Hit 45 C -> transitions to AC_BAL (profile=0)
  in.skinMc = 45000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_BAL && d.thermalProfile == 0);

  // Cool to 44 C -> stays AC_BAL (hysteresis enter < 43 C)
  in.prevMode = d.mode;
  in.skinMc = 44000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_BAL);

  // Hit 50 C -> transitions to AC_QUIET (profile=2)
  in.skinMc = 50000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_QUIET && d.thermalProfile == 2);

  // Cool to 48 C -> stays AC_QUIET (exit < 47 C)
  in.prevMode = d.mode;
  in.skinMc = 48000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_QUIET);

  // Cool to 46.5 C -> returns to AC_BAL
  in.skinMc = 46500;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_BAL);

  // Cool to 42.5 C -> returns to AC_PERF
  in.prevMode = d.mode;
  in.skinMc = 42500;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_PERF);
}

static void testBatteryLpmAndSkinSamplingGate(void) {
  BaldurPowerConfig cfg;
  baldurPowerPolicyDefaults(&cfg);

  // Battery quiet: skips skin sampling, uses 5s poll, uncapped Quiet profile
  assert(!baldurPowerNeedsSkinSample(&cfg, false, false));
  assert(!baldurPowerNeedsSkinSample(&cfg, true, true));
  assert(baldurPowerNeedsSkinSample(&cfg, true, false));

  BaldurPowerInput in = {false, false, false, 0, BALDUR_MODE_AC_PERF, false};
  BaldurPowerDecision d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_BAT_QUIET && d.thermalProfile == 2);
  assert(d.cap0Khz == 0 && d.cap1Khz == 0 && d.batDisplaySleepMin == 3 && d.nextSleepSec == 5u);

  // Manual LPM: applies CPU caps + displaysleep 2
  in.lowPowerMode = true;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_MANUAL_LPM && d.thermalProfile == 2);
  assert(d.cap0Khz == 1113600 && d.cap1Khz == 1382400 && d.batDisplaySleepMin == 2);

  // Manual pause: never applies policy or holds input suspend
  in.manualPaused = true;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(!d.applyPolicy && !d.wantInputSuspend);
}

static void testBatteryProtectionAndHotAcBypass(void) {
  BaldurPowerConfig cfg;
  baldurPowerPolicyDefaults(&cfg);
  assert(cfg.chargeLimitPct == 0 && cfg.acHotInputSuspendMc == 0);

  // Valid charge limits clamp to 0 or 55..100 (matching BaldurPower::validLimit)
  assert(baldurPowerPolicyApplyKV(&cfg, "CHARGE_LIMIT_PCT", "80"));
  assert(cfg.chargeLimitPct == 80);
  assert(baldurPowerPolicyApplyKV(&cfg, "CHARGE_LIMIT_PCT", "20"));
  assert(cfg.chargeLimitPct == 55);
  assert(baldurPowerPolicyApplyKV(&cfg, "CHARGE_LIMIT_PCT", "0"));
  assert(cfg.chargeLimitPct == 0);

  // Hot-AC bypass charging with hysteresis (48 C enter, 44 C resume)
  assert(baldurPowerPolicyApplyKV(&cfg, "AC_HOT_INPUT_SUSPEND_MC", "48000"));
  assert(baldurPowerPolicyApplyKV(&cfg, "AC_HOT_INPUT_RESUME_MC", "44000"));
  assert(baldurPowerNeedsSkinSample(&cfg, true, true));

  BaldurPowerInput in = {true, false, false, 47000, BALDUR_MODE_AC_BAL, false};
  BaldurPowerDecision d = baldurPowerPolicyDecide(&cfg, &in);
  assert(!d.wantInputSuspend);

  // Hit 48 C on AC -> suspends battery charging
  in.skinMc = 48000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.wantInputSuspend);

  // Drop to 45 C -> stays suspended (hysteresis > 44 C)
  in.prevHotInputSuspended = true;
  in.skinMc = 45000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.wantInputSuspend);

  // Drop to 44 C -> resumes charging
  in.skinMc = 44000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(!d.wantInputSuspend);

  // Unplugging AC while suspended immediately releases suspend
  in.prevHotInputSuspended = true;
  in.externalPower = false;
  in.skinMc = 52000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(!d.wantInputSuspend);
}

int main(void) {
  testAcThermalHysteresis();
  testBatteryLpmAndSkinSamplingGate();
  testBatteryProtectionAndHotAcBypass();
  printf("test_power_policy: ALL PASS\n");
  return 0;
}
