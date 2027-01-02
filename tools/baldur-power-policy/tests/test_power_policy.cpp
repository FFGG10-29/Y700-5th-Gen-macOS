// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for tools/baldur-power-policy/src/power_policy.h.
#include <assert.h>
#include <stdio.h>

#include "../src/power_policy.h"

static void testAcThermalHysteresis(void) {
  BaldurPowerConfig cfg;
  baldurPowerPolicyDefaults(&cfg);

  // Unavailable/invalid skinMc == 0 on AC -> MUST stay AC_BAL even under heavy load!
  BaldurPowerInput in = {true, false, false, 0, BALDUR_MODE_UNKNOWN, false, 80, 90};
  BaldurPowerDecision d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.applyPolicy && d.mode == BALDUR_MODE_AC_BAL && d.thermalProfile == 0);
  assert(d.cap0Khz == 0 && d.cap1Khz == 0 && d.nextSleepSec == 2u);

  // Valid cool skin (40 C) on AC idle/light load -> defaults to AC_BAL (no unconditional AC_PERF!)
  in.skinMc = 40000;
  in.cpuBusyPct = 10;
  in.gpuBusyPct = 15;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_BAL && d.thermalProfile == 0);

  // Heavy CPU load (>= 40%) while cool -> promotes to AC_PERF (profile=1)
  in.prevMode = d.mode;
  in.cpuBusyPct = 45;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_PERF && d.thermalProfile == 1);

  // Rise to 44 C while heavy -> stays AC_PERF (< 45 C exit)
  in.prevMode = d.mode;
  in.skinMc = 44000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_PERF);

  // Workload drops back to idle while cool -> returns to AC_BAL
  in.cpuBusyPct = 5;
  in.gpuBusyPct = 0;
  in.skinMc = 40000;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_BAL && d.thermalProfile == 0);

  // Heavy GPU load (>= 50%) promotes to AC_PERF, then hitting 45 C transitions to AC_BAL
  in.prevMode = d.mode;
  in.gpuBusyPct = 60;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_PERF && d.thermalProfile == 1);
  in.prevMode = d.mode;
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

  // Cool to 42.5 C with heavy load -> returns to AC_PERF
  in.prevMode = d.mode;
  in.skinMc = 42500;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_PERF);

  // Invalid skinMc == 0 while previously in AC_PERF or AC_QUIET -> safely drops to AC_BAL
  in.prevMode = BALDUR_MODE_AC_PERF;
  in.skinMc = 0;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_BAL);
  in.prevMode = BALDUR_MODE_AC_QUIET;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_AC_BAL);
}

static void testBatteryLpmAndSkinSamplingGate(void) {
  BaldurPowerConfig cfg;
  baldurPowerPolicyDefaults(&cfg);

  // Battery quiet: skips skin sampling, uses 5s poll, uncapped Quiet profile
  assert(!baldurPowerNeedsSkinSample(&cfg, false, false));
  assert(!baldurPowerNeedsSkinSample(&cfg, true, true));
  assert(baldurPowerNeedsSkinSample(&cfg, true, false));

  BaldurPowerInput in = {false, false, false, 0, BALDUR_MODE_AC_PERF, false, 0, 0};
  BaldurPowerDecision d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_BAT_QUIET && d.thermalProfile == 2);
  assert(d.cap0Khz == 0 && d.cap1Khz == 0 && d.batDisplaySleepMin == 3 && d.nextSleepSec == 5u);

  // Manual LPM: applies responsive-yet-cool CPU caps (~1.90 / 1.96 GHz) + displaysleep 2
  in.lowPowerMode = true;
  d = baldurPowerPolicyDecide(&cfg, &in);
  assert(d.mode == BALDUR_MODE_MANUAL_LPM && d.thermalProfile == 2);
  assert(d.cap0Khz == 1900800 && d.cap1Khz == 1958400 && d.batDisplaySleepMin == 2);

  // Workload threshold config keys clamp cleanly
  assert(baldurPowerPolicyApplyKV(&cfg, "AC_PERF_CPU_PCT", "5"));
  assert(cfg.acPerfCpuBusyPct == 10);
  assert(baldurPowerPolicyApplyKV(&cfg, "AC_PERF_GPU_PCT", "150"));
  assert(cfg.acPerfGpuBusyPct == 100);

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

  BaldurPowerInput in = {true, false, false, 47000, BALDUR_MODE_AC_BAL, false, 0, 0};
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

  // Display-asleep loop still releases thermal input-suspend once cooled or unplugged
  assert(!baldurPowerShouldReleaseHotInputSuspendOnSleep(&cfg, true, 45000, true));
  assert(baldurPowerShouldReleaseHotInputSuspendOnSleep(&cfg, true, 44000, true));
  assert(baldurPowerShouldReleaseHotInputSuspendOnSleep(&cfg, false, 52000, true));
  assert(!baldurPowerShouldReleaseHotInputSuspendOnSleep(&cfg, true, 40000, false));
}

int main(void) {
  testAcThermalHysteresis();
  testBatteryLpmAndSkinSamplingGate();
  testBatteryProtectionAndHotAcBypass();
  printf("test_power_policy: ALL PASS\n");
  return 0;
}
