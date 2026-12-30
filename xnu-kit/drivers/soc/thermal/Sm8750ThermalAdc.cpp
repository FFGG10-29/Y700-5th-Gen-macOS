// SPDX-License-Identifier: BSD-2-Clause-Patent
// PMIC ADC bring-up, connector thermistors, GPU ceiling RPC, and IOPM thermal pressure publishing.
#include "Sm8750ThermalInternal.h"

using namespace sm8750thermal;
using namespace sm8750thermal_internal;

namespace sm8750thermal_internal {

bool gpuCeiling(unsigned khz) {
    auto *matching = IOService::serviceMatching("Sm8750Gpu");
    auto *service = matching ? IOService::copyMatchingService(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!service) return false;
    auto ret = service->callPlatformFunction("sm8750-gpu-ceiling", false,
                           reinterpret_cast<void *>(uintptr_t(khz)), nullptr, nullptr, nullptr);
    service->release();
    return ret == kIOReturnSuccess;
}

}  // namespace sm8750thermal_internal

void Sm8750Thermal::initAdc() {
    using namespace adc;
    if (sm8850Mode) {
        if (!baldurAdcArg) {
            setProperty("adc-ready", false);
            setProperty("adc-status", "disabled-by-boot-arg");
            return;
        }
        if (!spmi[0].open(sm8850::kSpmiCore, sm8850::kSpmiCoreBytes) ||
            !spmi[1].open(sm8850::kSpmiBus0Owner, sm8850::kSpmiBus0OwnerBytes) ||
            !spmi[4].open(sm8850::kSpmiChnlMap, sm8850::kSpmiChnlMapBytes)) {
            setProperty("adc-ready", false);
            setProperty("adc-status", "spmi-v8-map-failed");
            return;
        }
        Io io = {spmi,
            [](void *p, Win w, uint32_t o) { return static_cast<Region *>(p)[unsigned(w)].read(o); },
            [](void *p, Win w, uint32_t o, uint32_t v) { static_cast<Region *>(p)[unsigned(w)].write(o, v); },
            delayUs, nowUs};
        const Err findErr = adc.find(io);
        setProperty("adc-arbiter-version", adc.arbiter.version, 32);
        setProperty("adc-apid", uint64_t(uint32_t(adc.where.apid)), 32);
        if (findErr != Err::none) {
            setProperty("adc-ready", false);
            setProperty("adc-status", errName(findErr));
            return;
        }
        const uint64_t obsvPa = sm8850::kSpmiObsv + uint64_t(sm8850::kSpmiObsvStride) * uint64_t(adc.where.apid);
        const uint64_t chnlPa = sm8850::kSpmiChnls + uint64_t(sm8850::kSpmiChnlStride) * uint64_t(adc.where.apid);
        if (!spmi[2].open(obsvPa, sm8850::kSpmiObsvStride) || !spmi[3].open(chnlPa, sm8850::kSpmiChnlStride)) {
            setProperty("adc-ready", false);
            setProperty("adc-status", "spmi-v8-channel-map-failed");
            return;
        }
        Survey survey;
        const Err survErr = adc.survey(survey);
        if (survErr != Err::none) {
            setProperty("adc-ready", false);
            setProperty("adc-status", errName(survErr));
            return;
        }
        adc.enableWrites();
        adcReady = true;
        setProperty("adc-ready", true);
        setProperty("adc-status", "ok-spmi-v8");
        return;
    }
    if (!spmi[0].open(kSpmiCore, kCoreBytes) || !spmi[1].open(kSpmiCnfg, kCnfgBytes) ||
        !spmi[2].open(kSpmiObsv, kObsvBytes)) return;
    Io io = {spmi, [](void *p, Win w, uint32_t o) { return static_cast<Region *>(p)[unsigned(w)].read(o); },
          [](void *p, Win w, uint32_t o, uint32_t v) { static_cast<Region *>(p)[unsigned(w)].write(o, v); }, delayUs, nowUs};
    if (adc.find(io) != Err::none ||
        !spmi[3].open(kSpmiChnls + uint64_t(kChnlStride) * adc.where.apid, kChnlBytes)) return;
    Survey survey;
    if (adc.survey(survey) != Err::none) return;
    adc.enableWrites();
    adcReady = true;
}

// The connector thermistors (board.toml [thermal]), published for the charge pump's guard. A channel that fails stays
// off for the boot with its reason published, as the ADC driver's per-channel errors mean.
void Sm8750Thermal::readConnectors() {
    static constexpr adc::ChannelDesc kSm8850Connectors[2] = {adc::sm8850::kUsbConn, adc::sm8850::kBattConn};
    const unsigned count = sm8850Mode ? 2u : unsigned(sizeof(adc::connectors) / sizeof(adc::connectors[0]));
    for (unsigned i = 0; i < count && i < kConnectors && adcReady; ++i) {
        const auto &c = sm8850Mode ? kSm8850Connectors[i] : adc::connectors[i];
        if (connectorErr[i] != adc::Err::none) continue;
        adc::Reading reading;
        connectorErr[i] = adc.convert(c, reading);
        char key[48];
        snprintf(key, sizeof(key), "%s-code", c.name);
        setProperty(key, reading.code, 32);
        snprintf(key, sizeof(key), "%s-status", c.name);
        setProperty(key, adc::errName(connectorErr[i]));
        snprintf(key, sizeof(key), "%s-mC", c.name);
        storeConnector(i, {reading.milliC, nowUs(nullptr) / 1000, connectorErr[i] == adc::Err::none});
        if (connectorErr[i] == adc::Err::none) setProperty(key, uint64_t(uint32_t(reading.milliC)), 32);
        else {
            removeProperty(key);
            IOLog("Sm8750Thermal: %s unavailable (%s)\n", c.name, adc::errName(connectorErr[i]));
            if (adc.stopped != adc::Err::none) adcReady = false;
        }
    }
}

void Sm8750Thermal::publishThermalPressure(envelope::Stage stage, uint32_t speedLimitPct, int peakCpuDeciC) {
    const int32_t stateVal = static_cast<int32_t>(stage);
    const uint32_t warnLevel = envelope::iopmThermalWarningLevel(stage);
    __atomic_store_n(&sm8750_thermal_state, stateVal, __ATOMIC_RELEASE);
    setProperty("thermal-state", uint64_t(uint32_t(stateVal)), 32);
    setProperty("thermal-warning-level", warnLevel, 32);
    setProperty("cpu-speed-limit", speedLimitPct, 32);
    if (peakCpuDeciC > -2049)
        setProperty("hottest-cpu-deci-c", uint64_t(uint32_t(peakCpuDeciC)), 32);

    IOPMrootDomain *root = getPMRootDomain();
    if (root && symThermalWarning && warnLevel != publishedWarningLevel) {
        if (root->systemPowerEventOccurred(symThermalWarning, warnLevel) == kIOReturnSuccess)
            publishedWarningLevel = warnLevel;
    }
    if (root && symCpuPowerLimits && (speedLimitPct != publishedSpeedLimitPct || stateVal != publishedThermalState)) {
        OSDictionary *limits = OSDictionary::withCapacity(3);
        OSNumber *speedNum = OSNumber::withNumber(speedLimitPct, 32);
        OSNumber *cpusNum = OSNumber::withNumber(onlineCpuCount, 32);
        OSNumber *schedNum = OSNumber::withNumber(100ULL, 32);
        if (limits && speedNum && cpusNum && schedNum) {
            limits->setObject(kIOPMCPUPowerLimitProcessorSpeedKey, speedNum);
            limits->setObject(kIOPMCPUPowerLimitProcessorCountKey, cpusNum);
            limits->setObject(kIOPMCPUPowerLimitSchedulerTimeKey, schedNum);
            if (root->systemPowerEventOccurred(symCpuPowerLimits, limits) == kIOReturnSuccess)
                publishedSpeedLimitPct = speedLimitPct;
        }
        OSSafeReleaseNULL(schedNum);
        OSSafeReleaseNULL(cpusNum);
        OSSafeReleaseNULL(speedNum);
        OSSafeReleaseNULL(limits);
    }
    if (stateVal != publishedThermalState) {
        IOLog("Sm8750Thermal: thermal state %d -> %d (IOPM warning %u, CPU speed limit %u%%, peak CPU %d deci-C)\n",
              publishedThermalState, stateVal, warnLevel, speedLimitPct, peakCpuDeciC);
        publishedThermalState = stateVal;
        messageClients(kIOMessageServicePropertyChange, const_cast<char *>("thermal-state"));
    }
}
