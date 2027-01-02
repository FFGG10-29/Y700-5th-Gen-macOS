// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C99/C++ system power, thermal-adaptive profile, and optional battery-protection
// policy for baldur-power-daemon. Shared between baldur_power_daemon.m and host unit tests.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum BaldurPowerMode {
  BALDUR_MODE_UNKNOWN = 0,
  BALDUR_MODE_AC_PERF = 1,
  BALDUR_MODE_AC_BAL = 2,
  BALDUR_MODE_AC_QUIET = 3,
  BALDUR_MODE_BAT_QUIET = 4,
  BALDUR_MODE_MANUAL_LPM = 5,
} BaldurPowerMode;

typedef struct BaldurPowerConfig {
  int lpmCap0Khz;
  int lpmCap1Khz;
  bool acThermalAdaptive;
  int acSkinPerfExitMc;
  int acSkinPerfEnterMc;
  int acSkinQuietEnterMc;
  int acSkinQuietExitMc;
  int acPerfCpuBusyPct;
  int acPerfGpuBusyPct;
  unsigned acPollSec;
  unsigned batPollSec;
  unsigned wifiFixSec;
  // Optional BaldurPower battery protection (all 0 = off by default)
  int chargeLimitPct;         // 0 = disabled, 55..100 = active cap (matches BaldurPower::validLimit)
  int acHotInputSuspendMc;    // 0 = disabled; e.g. 48000 (48 C) pauses battery charge while hot on AC
  int acHotInputResumeMc;     // hysteresis exit threshold; e.g. 44000 (44 C)
} BaldurPowerConfig;

typedef struct BaldurPowerInput {
  bool externalPower;
  bool lowPowerMode;
  bool manualPaused;
  int skinMc; // millidegrees C (0 if unavailable or not sampled)
  BaldurPowerMode prevMode;
  bool prevHotInputSuspended;
  int cpuBusyPct; // 0..100 system CPU busy % over last poll
  int gpuBusyPct; // 0..100 GPU utilization % over last poll
} BaldurPowerInput;

typedef struct BaldurPowerDecision {
  BaldurPowerMode mode;
  bool applyPolicy;
  int thermalProfile; // 0=Balanced, 1=Performance, 2=Quiet
  int cap0Khz;        // 0 = uncapped
  int cap1Khz;        // 0 = uncapped
  int batDisplaySleepMin;
  bool wantInputSuspend;
  unsigned nextSleepSec;
} BaldurPowerDecision;

static inline int baldurPwrClampInt(int v, int lo, int hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline unsigned baldurPwrClampUint(unsigned v, unsigned lo, unsigned hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline const char *baldurPowerModeName(BaldurPowerMode m) {
  switch (m) {
    case BALDUR_MODE_AC_PERF:    return "AC_PERF";
    case BALDUR_MODE_AC_BAL:     return "AC_BAL";
    case BALDUR_MODE_AC_QUIET:   return "AC_QUIET";
    case BALDUR_MODE_BAT_QUIET:  return "BAT_QUIET";
    case BALDUR_MODE_MANUAL_LPM: return "MANUAL_LPM";
    case BALDUR_MODE_UNKNOWN:    return "INIT";
  }
  return "UNKNOWN";
}

static inline void baldurPowerPolicyDefaults(BaldurPowerConfig *cfg) {
  cfg->lpmCap0Khz = 1900800;
  cfg->lpmCap1Khz = 1958400;
  cfg->acThermalAdaptive = true;
  cfg->acSkinPerfExitMc = 45000;
  cfg->acSkinPerfEnterMc = 43000;
  cfg->acSkinQuietEnterMc = 50000;
  cfg->acSkinQuietExitMc = 47000;
  cfg->acPerfCpuBusyPct = 40;
  cfg->acPerfGpuBusyPct = 50;
  cfg->acPollSec = 2u;
  cfg->batPollSec = 5u;
  cfg->wifiFixSec = 15u;
  cfg->chargeLimitPct = 0;
  cfg->acHotInputSuspendMc = 0;
  cfg->acHotInputResumeMc = 44000;
}

static inline bool baldurPowerPolicyApplyKV(BaldurPowerConfig *cfg,
                                            const char *key,
                                            const char *val) {
  if (!cfg || !key || !val || !*key || !*val) return false;
  if (strcmp(key, "LPM_CAP0_KHZ") == 0) {
    cfg->lpmCap0Khz = baldurPwrClampInt(atoi(val), 0, 5000000);
    return true;
  }
  if (strcmp(key, "LPM_CAP1_KHZ") == 0) {
    cfg->lpmCap1Khz = baldurPwrClampInt(atoi(val), 0, 5000000);
    return true;
  }
  if (strcmp(key, "AC_THERMAL_ADAPTIVE") == 0) {
    cfg->acThermalAdaptive = (atoi(val) != 0);
    return true;
  }
  if (strcmp(key, "AC_SKIN_PERF_EXIT_MC") == 0) {
    cfg->acSkinPerfExitMc = baldurPwrClampInt(atoi(val), 25000, 70000);
    return true;
  }
  if (strcmp(key, "AC_SKIN_PERF_ENTER_MC") == 0) {
    cfg->acSkinPerfEnterMc = baldurPwrClampInt(atoi(val), 20000, 70000);
    return true;
  }
  if (strcmp(key, "AC_SKIN_QUIET_ENTER_MC") == 0) {
    cfg->acSkinQuietEnterMc = baldurPwrClampInt(atoi(val), 30000, 75000);
    return true;
  }
  if (strcmp(key, "AC_SKIN_QUIET_EXIT_MC") == 0) {
    cfg->acSkinQuietExitMc = baldurPwrClampInt(atoi(val), 25000, 75000);
    return true;
  }
  if (strcmp(key, "AC_PERF_CPU_PCT") == 0) {
    cfg->acPerfCpuBusyPct = baldurPwrClampInt(atoi(val), 10, 100);
    return true;
  }
  if (strcmp(key, "AC_PERF_GPU_PCT") == 0) {
    cfg->acPerfGpuBusyPct = baldurPwrClampInt(atoi(val), 10, 100);
    return true;
  }
  if (strcmp(key, "POLL_INTERVAL") == 0) {
    cfg->acPollSec = baldurPwrClampUint((unsigned)atoi(val), 1u, 60u);
    return true;
  }
  if (strcmp(key, "BAT_POLL_INTERVAL") == 0) {
    cfg->batPollSec = baldurPwrClampUint((unsigned)atoi(val), 1u, 120u);
    return true;
  }
  if (strcmp(key, "WIFI_FIX_INTERVAL") == 0) {
    cfg->wifiFixSec = baldurPwrClampUint((unsigned)atoi(val), 2u, 300u);
    return true;
  }
  if (strcmp(key, "CHARGE_LIMIT_PCT") == 0) {
    const int v = atoi(val);
    cfg->chargeLimitPct = (v == 0) ? 0 : baldurPwrClampInt(v, 55, 100);
    return true;
  }
  if (strcmp(key, "AC_HOT_INPUT_SUSPEND_MC") == 0) {
    const int v = atoi(val);
    cfg->acHotInputSuspendMc = (v <= 0) ? 0 : baldurPwrClampInt(v, 38000, 65000);
    return true;
  }
  if (strcmp(key, "AC_HOT_INPUT_RESUME_MC") == 0) {
    cfg->acHotInputResumeMc = baldurPwrClampInt(atoi(val), 30000, 62000);
    return true;
  }
  return false;
}

static inline bool baldurPowerNeedsSkinSample(const BaldurPowerConfig *cfg,
                                              bool externalPower,
                                              bool lowPowerMode) {
  if (!cfg || !externalPower) return false;
  if (!lowPowerMode && cfg->acThermalAdaptive) return true;
  if (cfg->acHotInputSuspendMc > 0) return true;
  return false;
}

static inline bool baldurAcWorkloadHeavy(const BaldurPowerConfig *cfg,
                                         int cpuBusyPct,
                                         int gpuBusyPct) {
  if (!cfg) return false;
  return (cpuBusyPct >= cfg->acPerfCpuBusyPct) || (gpuBusyPct >= cfg->acPerfGpuBusyPct);
}

static inline BaldurPowerMode baldurPickAcMode(const BaldurPowerConfig *cfg,
                                               int skinMc,
                                               bool heavyLoad,
                                               BaldurPowerMode prev) {
  if (!cfg->acThermalAdaptive || skinMc <= 0) return BALDUR_MODE_AC_BAL;
  switch (prev) {
    case BALDUR_MODE_AC_PERF:
      if (skinMc >= cfg->acSkinQuietEnterMc) return BALDUR_MODE_AC_QUIET;
      if (!heavyLoad || skinMc >= cfg->acSkinPerfExitMc) return BALDUR_MODE_AC_BAL;
      return BALDUR_MODE_AC_PERF;
    case BALDUR_MODE_AC_BAL:
      if (skinMc >= cfg->acSkinQuietEnterMc) return BALDUR_MODE_AC_QUIET;
      if (heavyLoad && skinMc < cfg->acSkinPerfEnterMc) return BALDUR_MODE_AC_PERF;
      return BALDUR_MODE_AC_BAL;
    case BALDUR_MODE_AC_QUIET:
      if (skinMc < cfg->acSkinQuietExitMc) {
        return (heavyLoad && skinMc < cfg->acSkinPerfEnterMc) ? BALDUR_MODE_AC_PERF : BALDUR_MODE_AC_BAL;
      }
      return BALDUR_MODE_AC_QUIET;
    default:
      if (skinMc >= cfg->acSkinQuietEnterMc) return BALDUR_MODE_AC_QUIET;
      if (heavyLoad && skinMc < cfg->acSkinPerfEnterMc) return BALDUR_MODE_AC_PERF;
      return BALDUR_MODE_AC_BAL;
  }
}

static inline BaldurPowerDecision baldurPowerPolicyDecide(const BaldurPowerConfig *cfg,
                                                          const BaldurPowerInput *in) {
  BaldurPowerDecision d = {BALDUR_MODE_UNKNOWN, false, 0, 0, 0, 3, false, 2u};
  if (!cfg || !in) return d;

  const unsigned acSec = baldurPwrClampUint(cfg->acPollSec, 1u, 60u);
  const unsigned batSec = baldurPwrClampUint(cfg->batPollSec, 1u, 120u);
  d.nextSleepSec = in->externalPower ? acSec : batSec;

  if (in->manualPaused) {
    d.mode = in->prevMode;
    d.applyPolicy = false;
    d.wantInputSuspend = false;
    return d;
  }

  d.applyPolicy = true;
  if (in->lowPowerMode) {
    d.mode = BALDUR_MODE_MANUAL_LPM;
    d.thermalProfile = 2;
    d.cap0Khz = cfg->lpmCap0Khz;
    d.cap1Khz = cfg->lpmCap1Khz;
    d.batDisplaySleepMin = 2;
  } else if (in->externalPower) {
    const bool heavy = baldurAcWorkloadHeavy(cfg, in->cpuBusyPct, in->gpuBusyPct);
    d.mode = baldurPickAcMode(cfg, in->skinMc, heavy, in->prevMode);
    d.thermalProfile = (d.mode == BALDUR_MODE_AC_PERF) ? 1 : (d.mode == BALDUR_MODE_AC_QUIET ? 2 : 0);
    d.cap0Khz = 0;
    d.cap1Khz = 0;
    d.batDisplaySleepMin = 3;
  } else {
    d.mode = BALDUR_MODE_BAT_QUIET;
    d.thermalProfile = 2;
    d.cap0Khz = 0;
    d.cap1Khz = 0;
    d.batDisplaySleepMin = 3;
  }

  // Optional thermal bypass charging while hot on AC (never holds suspend off AC).
  if (cfg->acHotInputSuspendMc > 0 && in->externalPower && in->skinMc > 0) {
    const int resumeMc = (cfg->acHotInputResumeMc < cfg->acHotInputSuspendMc)
                             ? cfg->acHotInputResumeMc
                             : (cfg->acHotInputSuspendMc - 3000);
    if (in->prevHotInputSuspended) {
      d.wantInputSuspend = (in->skinMc > resumeMc);
    } else {
      d.wantInputSuspend = (in->skinMc >= cfg->acHotInputSuspendMc);
    }
  } else {
    d.wantInputSuspend = false;
  }

  return d;
}

// While the display is asleep, still release an active thermal input-suspend once the
// device cools below the resume threshold, external power is removed, or the knob is disabled.
static inline bool baldurPowerShouldReleaseHotInputSuspendOnSleep(const BaldurPowerConfig *cfg,
                                                                  bool externalPower,
                                                                  int skinMc,
                                                                  bool prevHotInputSuspended) {
  if (!prevHotInputSuspended) return false;
  if (!cfg || cfg->acHotInputSuspendMc <= 0 || !externalPower) return true;
  if (skinMc <= 0) return false;
  const int resumeMc = (cfg->acHotInputResumeMc < cfg->acHotInputSuspendMc)
                           ? cfg->acHotInputResumeMc
                           : (cfg->acHotInputSuspendMc - 3000);
  return skinMc <= resumeMc;
}

#ifdef __cplusplus
}
#endif
