// SPDX-License-Identifier: BSD-2-Clause-Patent
// TSENS polling loops (SM8850 and legacy SM8750) for Sm8750Thermal.
#include "Sm8750ThermalInternal.h"

using namespace sm8750thermal;
using namespace sm8750thermal_internal;

void Sm8750Thermal::pollSm8850(uint64_t tickNum, bool doXo, bool doLog, uint64_t nowMs) {
    (void)tickNum;
    int32_t cdevMax[3] = {envelope::kTsensInvalidDeciC, envelope::kTsensInvalidDeciC, envelope::kTsensInvalidDeciC};
    int32_t socPeak = envelope::kTsensInvalidDeciC;
    int32_t ddrTemp = envelope::kTsensInvalidDeciC;
    unsigned hotCtrl = 0, hotSensor = 0;
    unsigned totalValid = 0, cpuValid = 0;

    for (unsigned c = 0; c < baldur::sm8850::kTsensCount; ++c) {
        if (!tm[c].base) continue;
        const auto &spec = baldur::sm8850::tsens[c];
        for (unsigned s = 0; s < spec.count && s < baldur::sm8850::kTsensMaxSensors; ++s) {
            const unsigned off = 0xa0u + 4u * s;
            const uint32_t r0 = tm[c].read(off);
            const uint32_t r1 = (r0 & envelope::kTsensTrdyBit) ? r0 : tm[c].read(off);
            const uint32_t r2 = ((r0 & envelope::kTsensTrdyBit) || (r1 & envelope::kTsensTrdyBit) ||
                                 ((r0 & 0xfffu) == (r1 & 0xfffu) && r0 != 0u))
                                    ? r1
                                    : tm[c].read(off);
            int32_t temp = envelope::kTsensInvalidDeciC;
            if (!envelope::resolveTsensReads(r0, r1, r2, temp)) continue;
            ++totalValid;
            if (temp > socPeak) {
                socPeak = temp;
                hotCtrl = c;
                hotSensor = s;
            }
            if (spec.cdev >= 0 && spec.cdev < 3 && s >= spec.passiveFirst && s <= spec.passiveLast) {
                if (spec.cdev < 2) ++cpuValid;
                if (temp > cdevMax[spec.cdev]) cdevMax[spec.cdev] = temp;
            }
            if (c == baldur::sm8850::kDdrCtrl && s == baldur::sm8850::kDdrSensor) ddrTemp = temp;
        }
    }

    lastValidTsens = totalValid;
    lastValidCpuTsens = cpuValid;
    lastSocPeakDeciC = socPeak;
    lastDdrDeciC = ddrTemp;
    lastHotCtrl = hotCtrl;
    lastHotSensor = hotSensor;
    for (unsigned i = 0; i < 3; ++i) {
        if (cdevMax[i] > envelope::kTsensInvalidDeciC) {
            hottestDeciC[i] = cdevMax[i];
            if (i < 2 && cdevMax[i] > peakCpuDeciC[i]) peakCpuDeciC[i] = cdevMax[i];
        }
    }
    if (cpuValid > 0) lastValidCpuTsensMs = nowMs;
    const bool tsensHealthy = lastValidCpuTsensMs != 0 && nowMs >= lastValidCpuTsensMs &&
                              (nowMs - lastValidCpuTsensMs) <= baldur::sm8850::kTsensStaleMs;

    const bool critical = critTracker.step(socPeak);
    if (critical) {
        const uint64_t critNow = mach_absolute_time();
        uint32_t speedPct = 100u;
        for (unsigned d = 0; d < 2; ++d) {
            scaleCpu(d, 0u, domains[d].count ? domains[d].count - 1u : 0u, critNow, true, tsensHealthy);
            if (domains[d].count) {
                const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[0].khz,
                                                                    domains[d].levels[domains[d].count - 1].khz);
                if (pct < speedPct) speedPct = pct;
            }
        }
        setProperty("cpu-thermal-guard", "critical");
        setProperty("thermal-throttle-state", "critical");
        publishThermalPressure(envelope::Stage::Critical, speedPct, socPeak);
        adreno830_dcvs_park();
        if (!halting) {
            halting = true;
            IOLog("Sm8750Thermal: SM8850 critical trip (%d deci-C on tsens%u[%u]), requesting halt\n",
                  socPeak, hotCtrl, hotSensor);
            thread_call_enter(shutdownCall);
        }
        timer->setTimeoutMS(1000);
        return;
    }

    const unsigned prof = envelope::knownProfile(unsigned(__atomic_load_n(&thermalProfile, __ATOMIC_RELAXED)));
    if (doXo) {
        adc::Reading reading;
        auto err = adc.convert(adc::sm8850::kQuiet, reading);
        if (err == adc::Err::none) {
            lastQuietMilliC = reading.milliC;
            skinGears.update(reading.milliC, prof);
            if (skinGears.gear > maxSkinGear) maxSkinGear = skinGears.gear;
            if (reading.milliC > maxQuietMilliC) maxQuietMilliC = reading.milliC;
            setProperty("skin-gear-max", maxSkinGear, 32);
            if (maxQuietMilliC > 0) setProperty("quiet-max-mC", uint64_t(uint32_t(maxQuietMilliC)), 32);
            setProperty("quiet-mC", uint64_t(uint32_t(reading.milliC)), 32);
            setProperty("skin-gear", skinGears.gear, 32);
        } else {
            removeProperty("quiet-mC");
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        if (adcReady) {
            err = adc.convert(adc::sm8850::kXo, reading);
            if (err == adc::Err::none) setProperty("xo-mC", uint64_t(uint32_t(reading.milliC)), 32);
            else removeProperty("xo-mC");
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        if (adcReady) {
            err = adc.convert(adc::sm8850::kSkin, reading);
            if (err == adc::Err::none) setProperty("skin-mC", uint64_t(uint32_t(reading.milliC)), 32);
            else removeProperty("skin-mC");
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        readConnectors();
    }

    const uint64_t now = mach_absolute_time();
    uint32_t speedPct = 100u;
    bool anyJunctionLimited = false, anySkinLimited = false, anyFloorLimited = false;
    unsigned appliedCeiling[2] = {0, 0};

    for (unsigned d = 0; d < 2; ++d) {
        if (!domains[d].count) continue;
        const unsigned top = domains[d].count - 1u;
        const unsigned jLevel = junctionCeil[d].update(domains[d], hottestDeciC[d], prof, nowMs);
        if (jLevel < top) anyJunctionLimited = true;
        bool skinLim = false;
        const unsigned effLevel = envelope::sm8850EffectiveCeiling(
            domains[d], saved[d], tsensHealthy, jLevel, skinGears.cpuCapKhz(d), skinLim);
        if (skinLim) anySkinLimited = true;
        if (effLevel == 0u && tsensHealthy) anyFloorLimited = true;
        appliedCeiling[d] = effLevel;
        const unsigned coolState = top >= effLevel ? (top - effLevel) : 0u;
        scaleCpu(d, effLevel, coolState, now, false, tsensHealthy);
        const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[effLevel].khz,
                                                            domains[d].levels[top].khz);
        if (pct < speedPct) speedPct = pct;
    }

    // GPU ceiling: BaldurGpu (AGXAccelerator) manages its own GMU DCVS + TSENS5 85 C thermal throttle;
    // only escalate to emergency adreno830_dcvs_park_if_above on severe GPU (>= 105 C) or skin gear 4 (>= 49 C).
    uint32_t gpuLevels[scmi::kMaxLevels];
    uint32_t gpuLevelCount = baldur_gpu_levels_khz(gpuLevels, scmi::kMaxLevels);
    if (gpuLevelCount > scmi::kMaxLevels) gpuLevelCount = scmi::kMaxLevels;
    uint32_t gpuCap = skinGears.gpuCapKhz();
    const bool gpuSevere = (hottestDeciC[2] >= baldur::gpuPassive.milliC / 100) || (skinGears.gear >= 4u);
    if (gpuLevelCount > 0 && hottestDeciC[2] >= baldur::gpuPassive.milliC / 100) {
        const uint32_t passiveCap = gpuLevels[gpuLevelCount > 2 ? gpuLevelCount - 2 : 0];
        if (!gpuCap || passiveCap < gpuCap) gpuCap = passiveCap;
    }
    if (gpuLevelCount > 0) gpuVote.update(gpuCap, gpuSevere ? gpuCap : 0u, gpuCeiling, adreno830_dcvs_park_if_above);

    const int peakCpu = hottestDeciC[0] > hottestDeciC[1] ? hottestDeciC[0] : hottestDeciC[1];
    envelope::Stage stage = envelope::Stage::Nominal;
    const char *throttleLabel = "nominal";
    const int curMode = __atomic_load_n(&cpuMode, __ATOMIC_RELAXED);
    if (!tsensHealthy) {
        throttleLabel = "guard-no-tsens";
        stage = curMode ? envelope::Stage::Fair : envelope::Stage::Nominal;
    } else if (socPeak >= baldur::sm8850::kHotDeciC || peakCpu >= baldur::sm8850::kFloorDeciC ||
               anyFloorLimited || skinGears.gear >= 4u) {
        stage = envelope::Stage::Serious;
        throttleLabel = skinGears.gear >= 4u ? "skin-serious" : "junction-serious";
    } else if (anyJunctionLimited || anySkinLimited) {
        stage = envelope::Stage::Fair;
        throttleLabel = anySkinLimited ? "skin-gear" : "junction-throttle";
    }

    // How long each limit held the CPU ceiling below the top OPP: what separates a throttled benchmark from a governor that never
    // asked for speed.
    if (lastLimitMs && nowMs > lastLimitMs) {
        if (anySkinLimited) skinLimitedMs += nowMs - lastLimitMs;
        else if (anyJunctionLimited) junctionLimitedMs += nowMs - lastLimitMs;
    }
    lastLimitMs = nowMs;

    const uint64_t curLevelChanges = schedLevelChanges(0) + schedLevelChanges(1);
    const bool stateChanged =
        !havePrevSm8850Diag ||
        curMode != prevDiagMode ||
        prof != prevDiagProf ||
        tsensHealthy != prevDiagTsensHealthy ||
        stage != prevDiagStage ||
        skinGears.gear != prevDiagGear ||
        gpuCap != prevDiagGpuCap ||
        appliedCeiling[0] != prevDiagCeil[0] ||
        appliedCeiling[1] != prevDiagCeil[1];
    const bool freqChanged = !havePrevSm8850Diag || (curLevelChanges != prevLevelChanges);
    havePrevSm8850Diag = true;
    prevDiagMode = curMode;
    prevDiagProf = prof;
    prevDiagTsensHealthy = tsensHealthy;
    prevDiagStage = stage;
    prevDiagGear = skinGears.gear;
    prevDiagGpuCap = gpuCap;
    prevDiagCeil[0] = appliedCeiling[0];
    prevDiagCeil[1] = appliedCeiling[1];
    prevLevelChanges = curLevelChanges;

    const poll_policy::Input pIn = {
        fastSwitchReady || curMode == 0,
        tsensHealthy,
        socPeak,
        stage == envelope::Stage::Nominal,
        skinGears.gear,
        anyJunctionLimited || anySkinLimited || anyFloorLimited,
        stateChanged,
        freqChanged,
        doLog,
        nowMs,
    };
    const poll_policy::Decision pDec = pollPolicy.step(pIn);

    if (pDec.publishDiag) {
        setProperty("gpu-ceiling-khz", gpuCap, 32);
        setProperty("skin-limited-ms", skinLimitedMs, 64);
        setProperty("junction-limited-ms", junctionLimitedMs, 64);

        setProperty("tsens-valid-sensors", totalValid, 32);
        setProperty("tsens-valid-cpu-sensors", cpuValid, 32);
        if (socPeak > envelope::kTsensInvalidDeciC) setProperty("hottest-soc-deci-c", uint64_t(uint32_t(socPeak)), 32);
        char hotName[24];
        snprintf(hotName, sizeof(hotName), "tsens%u[%u]", hotCtrl, hotSensor);
        setProperty("hottest-soc-sensor", hotName);
        if (hottestDeciC[2] > -2049) setProperty("gpu-temp-deci-c", uint64_t(uint32_t(hottestDeciC[2])), 32);
        if (ddrTemp > envelope::kTsensInvalidDeciC) setProperty("ddr-temp-deci-c", uint64_t(uint32_t(ddrTemp)), 32);
        setProperty("cpu-mode", uint32_t(curMode), 32);
        setProperty("cpu-thermal-profile", curMode == 0 ? "read-only" : (prof == 1u ? "performance" : prof == 2u ? "quiet" : "balanced"));
        setProperty("cpu-thermal-guard", !tsensHealthy ? "no-valid-tsens" : (curMode == 0 ? "read-only" : "ok"));
        setProperty("thermal-throttle-state", throttleLabel);
        setProperty("cpu-input-boosts", schedInputBoosts(), 64);

        char diag[320];
        const auto safeDeci = [](int32_t d) -> int32_t { return d > envelope::kTsensInvalidDeciC ? d : 0; };
        const int32_t dSoc = safeDeci(socPeak), dC0 = safeDeci(hottestDeciC[0]), dC1 = safeDeci(hottestDeciC[1]);
        const int32_t dGpu = safeDeci(hottestDeciC[2]), dDdr = safeDeci(ddrTemp);
        const uint32_t d0CurMhz = domains[0].count && residencyLevel[0] >= 0 ? (domains[0].levels[residencyLevel[0]].khz + 500u) / 1000u : 0u;
        const uint32_t d1CurMhz = domains[1].count && residencyLevel[1] >= 0 ? (domains[1].levels[residencyLevel[1]].khz + 500u) / 1000u : 0u;
        const uint32_t d0CapMhz = domains[0].count ? (domains[0].levels[appliedCeiling[0]].khz + 500u) / 1000u : 0u;
        const uint32_t d1CapMhz = domains[1].count ? (domains[1].levels[appliedCeiling[1]].khz + 500u) / 1000u : 0u;
        snprintf(diag, sizeof(diag),
                 "sm8850 mode=%d(%s) prof=%s guard=%s tsens=%u/%u(cpu=%u) die=%d.%dC(%s,c0=%d.%d,c1=%d.%d,gpu=%d.%d,ddr=%d.%d) "
                 "quiet=%d.%dC(g%u) d0=%uMHz[%u..%u,cap=%u,idx=%d/%u] d1=%uMHz[%u..%u,cap=%u,idx=%d/%u] chg=%llu/%llu",
                 curMode, fastSwitchReady ? "fc" : (polledDemandReady ? "poll" : "ro"),
                 prof == 1u ? "perf" : prof == 2u ? "quiet" : "bal", tsensHealthy ? "ok" : "no-tsens",
                 totalValid, baldur::sm8850::kTsensTotalSensors, cpuValid,
                 dSoc / 10, (dSoc < 0 ? -dSoc : dSoc) % 10, hotName,
                 dC0 / 10, (dC0 < 0 ? -dC0 : dC0) % 10,
                 dC1 / 10, (dC1 < 0 ? -dC1 : dC1) % 10,
                 dGpu / 10, (dGpu < 0 ? -dGpu : dGpu) % 10,
                 dDdr / 10, (dDdr < 0 ? -dDdr : dDdr) % 10,
                 lastQuietMilliC > INT32_MIN ? lastQuietMilliC / 1000 : 0,
                 lastQuietMilliC > INT32_MIN ? ((lastQuietMilliC < 0 ? -lastQuietMilliC : lastQuietMilliC) % 1000) / 100 : 0,
                 skinGears.gear,
                 d0CurMhz, minMhzSeen[0] == UINT32_MAX ? 0u : minMhzSeen[0], maxMhzSeen[0], d0CapMhz,
                 residencyLevel[0], domains[0].count ? domains[0].count - 1u : 0u,
                 d1CurMhz, minMhzSeen[1] == UINT32_MAX ? 0u : minMhzSeen[1], maxMhzSeen[1], d1CapMhz,
                 residencyLevel[1], domains[1].count ? domains[1].count - 1u : 0u,
                 (unsigned long long)schedLevelChanges(0),
                 (unsigned long long)schedLevelChanges(1));
        setProperty("baldur-thermal-diag", diag);
        if (doLog) IOLog("Sm8750Thermal: %s\n", diag);
    }

    publishThermalPressure(stage, speedPct, peakCpu);
    if (!__atomic_load_n(&pmSuspended, __ATOMIC_ACQUIRE)) timer->setTimeoutMS(pDec.nextPeriodMs);
}

void Sm8750Thermal::poll() {
    if (__atomic_load_n(&pmSuspended, __ATOMIC_ACQUIRE)) return;
    const uint64_t tickNum = polls++;
    const uint64_t nowMs = nowUs(nullptr) / 1000;
    applyClassPolicy();
    if (sm8850Mode) {
        const bool doXo = adcReady && pollPolicy.shouldRunXo(nowMs);
        const bool doLog = pollPolicy.shouldRunLog(nowMs);
        pollSm8850(tickNum, doXo, doLog, nowMs);
        return;
    }
    const bool doXo = adcReady && shouldPollXo(tickNum);
    const bool doLog = shouldLog(tickNum);
    uint32_t gpuLevels[scmi::kMaxLevels];
    uint32_t gpuLevelCount = baldur_gpu_levels_khz(gpuLevels, scmi::kMaxLevels);
    if (gpuLevelCount > scmi::kMaxLevels) gpuLevelCount = scmi::kMaxLevels;
    zones.setMaxState(envelope::kGpu, gpuLevelCount ? gpuLevelCount - 1 : 0);
    bool critical = false;
    for (unsigned c = 0; c < 4; ++c) {
        if (!tm[c].base) continue;
        int peak = -2049, passivePeak = -2049;
        unsigned hottest = 0, valid = 0;
        for (unsigned s = 0; s < baldur::tsens[c].count && s < envelope::Zones::kTsensSensors; ++s) {
            // Linux tsens_read_temp (drivers/thermal/qcom/tsens.c, MAX_READ_RETRY): up to three reads for a sample with the
            // VALID bit; without one, the second read when it equals the first, else the third when it equals the second.
            uint32_t reads[3] = {}, raw = 0;
            bool got = false;
            for (unsigned r = 0; r < 3 && !got; ++r) {
                reads[r] = tm[c].read(0xa0 + 4 * s);
                if (reads[r] & (1u << 21)) { raw = reads[r]; got = true; }
            }
            if (!got) {
                if ((reads[0] & 0xfff) == (reads[1] & 0xfff)) raw = reads[1];
                else if ((reads[1] & 0xfff) == (reads[2] & 0xfff)) raw = reads[2];
                else continue;
            }
            int temp = int(raw & 0xfff);
            if (temp & 0x800) temp -= 4096;
            if (temp > peak) { peak = temp; hottest = s; }
            ++valid;
            if (temp * 100 >= baldur::criticalMilliC) critical = true;
            zones.sample(zones.tsens[c][s], temp * 100, nowMs);
            if (c < 3 && s >= 1 && s <= baldur::tsens[c].passiveLast && temp > passivePeak) passivePeak = temp;
        }
        if (c < 3 && passivePeak > -2049) hottestDeciC[c] = passivePeak;
        if (doLog || critical) {
            if (valid) IOLog("Sm8750Thermal: TSENS%u peak s%u = %d deci-C (%u valid)\n", c, hottest, peak, valid);
            else IOLog("Sm8750Thermal: TSENS%u no valid sensors\n", c);
        }
    }
    if (critical) {
        const uint64_t critNow = mach_absolute_time();
        uint32_t speedPct = 100u;
        for (unsigned d = 0; d < 2; ++d) {
            scaleCpu(d, 0u, 0u, critNow, true, true);
            if (domains[d].count) {
                const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[0].khz,
                                                                    domains[d].levels[domains[d].count - 1].khz);
                if (pct < speedPct) speedPct = pct;
            }
        }
        publishThermalPressure(envelope::Stage::Critical, speedPct, baldur::criticalMilliC / 100);
        adreno830_dcvs_park();
        if (!halting) {
            halting = true;
            IOLog("Sm8750Thermal: critical trip, requesting halt\n");
            thread_call_enter(shutdownCall);
        }
        timer->setTimeoutMS(1000);
        return;
    }
    if (doXo) {
        adc::Reading reading;
        auto err = adc.convert(adc::xo, reading);
        if (err == adc::Err::none) {
            zones.sample(zones.xo, reading.milliC, nowMs);
            setProperty("xo-mC", uint64_t(uint32_t(reading.milliC)), 32);
            if (doLog || zones.xo.hotState.reached) IOLog("Sm8750Thermal: XO %d mC\n", reading.milliC);
        } else {
            removeProperty("xo-mC");
            if (doLog || adc.stopped != adc::Err::none) {
                IOLog("Sm8750Thermal: XO unavailable (%s)\n", adc::errName(err));
                if (adc.stopped != adc::Err::none) adcReady = false;
            }
        }
        if (adcReady) {
            err = adc.convert(adc::skin, reading);
            if (err == adc::Err::none) setProperty("skin-mC", uint64_t(uint32_t(reading.milliC)), 32);
            else removeProperty("skin-mC");
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
        readConnectors();
    }
    const uint64_t now = mach_absolute_time();
    uint32_t speedPct = 100u;
    for (unsigned d = 0; d < 2; ++d) {
        if (!domains[d].count) continue;
        const unsigned state = zones.cdev[d].state;
        const unsigned level = envelope::cpuCeilingLevel(domains[d], state);
        scaleCpu(d, level, state, now, false, true);
        const uint32_t pct = envelope::cpuSpeedLimitPercent(domains[d].levels[level].khz,
                                                            domains[d].levels[domains[d].count - 1].khz);
        if (pct < speedPct) speedPct = pct;
    }
    const unsigned gpuState = zones.cdev[envelope::kGpu].state;
    const uint32_t gpuCap = envelope::gpuCeilingKhz(gpuLevels, gpuLevelCount, gpuState);
    gpuVote.update(gpuCap, gpuCap, gpuCeiling, adreno830_dcvs_park_if_above);
    setProperty("gpu-cooling-state", gpuState, 32);
    setProperty("gpu-ceiling-khz", gpuCap, 32);
    if (hottestDeciC[2] > -2049) setProperty("gpu-temp-deci-c", uint64_t(uint32_t(hottestDeciC[2])), 32);
    const int peakCpu = hottestDeciC[0] > hottestDeciC[1] ? hottestDeciC[0] : hottestDeciC[1];
    setProperty("cpu-input-boosts", schedInputBoosts(), 64);
    publishThermalPressure(zones.stage(), speedPct, peakCpu);
    if (doLog)
        IOLog("Sm8750Thermal: thermal state %d (CPU %d/%d deci-C, states %u/%u; GPU %d deci-C, state %u, %u kHz)\n",
              sm8750_thermal_state, hottestDeciC[0], hottestDeciC[1], zones.cdev[0].state, zones.cdev[1].state,
              hottestDeciC[2], gpuState, gpuCap);
    if (!__atomic_load_n(&pmSuspended, __ATOMIC_ACQUIRE)) timer->setTimeoutMS(kThermalPeriodMs);
}
