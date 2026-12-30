// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal cross-translation-unit declarations for Sm8750Thermal.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <sys/reboot.h>
#include <sys/sysctl.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "Scmi.h"
#include "PmicAdc.h"
#include "BaldurThermalConnectors.h"   // generated from boards/baldur/board.toml [thermal] (board-header.py)
#include "Governor.h"
#include "ThermalEnvelope.h"
#include "ThermalPollPolicy.h"
#include "Sm8750ThermalHid.h"
#include <Sm8750PowerContract.h>

extern "C" {
void adreno830_dcvs_park(void);
void adreno830_dcvs_park_if_above(uint32_t requiredKhz);
// The fused bin's GPU levels in kHz, lowest first, up to the effective top; returns how many.
uint32_t baldur_gpu_levels_khz(uint32_t *khz, uint32_t capacity);
// The reported thermal state (envelope::Stage), -1 while unknown: before the first poll and after stop.
extern volatile int32_t sm8750_thermal_state;
int reboot_kernel(int howto, char *message);
}

namespace sm8750thermal_internal {

// Mode 2 switches on scheduler events (Governor.h); the poll reads TSENS, applies the cooling states and publishes.
constexpr unsigned kThermalPeriodMs = 100;
// The XO and connector thermistors are read every second: the XO zone's trip-crossing latency.
constexpr uint64_t kXoPollTicks = 1000 / kThermalPeriodMs, kLogPollTicks = 60000 / kThermalPeriodMs;
constexpr bool shouldPollXo(uint64_t tickNum) { return (tickNum % kXoPollTicks) == 0; }
constexpr bool shouldLog(uint64_t tickNum) { return (tickNum % kLogPollTicks) == 0; }
static_assert(shouldPollXo(0) && shouldLog(0) && shouldPollXo(kLogPollTicks) && shouldLog(kLogPollTicks),
              "periodic log ticks must coincide with XO ADC poll ticks");

struct Region {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    bool open(uint64_t pa, uint32_t bytes) {
        if (!pa || !bytes) return false;
        const uint64_t page = pa & ~0xfffULL;
        const uint64_t offset = pa & 0xfffULL;
        const uint64_t span = (offset + bytes + 0xfffULL) & ~0xfffULL;
        auto *mem = IODeviceMemory::withRange(page, span);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (map) base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + offset);
        return map != nullptr;
    }
    uint32_t read(unsigned offset) const {
#if defined(__aarch64__)
        uint32_t v = 0;
        volatile uint8_t *p = reinterpret_cast<volatile uint8_t *>(const_cast<uint32_t *>(base)) + offset;
        __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(p) : "memory");
        return v;
#else
        return base[offset / 4];
#endif
    }
    void write(unsigned offset, uint32_t value) {
#if defined(__aarch64__)
        volatile uint8_t *p = reinterpret_cast<volatile uint8_t *>(const_cast<uint32_t *>(base)) + offset;
        __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(value), "r"(p) : "memory");
#else
        base[offset / 4] = value;
        __builtin_arm_dsb(0xf);
#endif
    }
    void close() { OSSafeReleaseNULL(map); base = nullptr; }
};

struct MmioMap {
    IOMemoryMap *map = nullptr;
    volatile void *addr = nullptr;
    bool open(uint64_t pa, uint32_t bytes) {
        if (!pa || !bytes) return false;
        const uint64_t page = pa & ~0xfffULL;
        const uint64_t offset = pa & 0xfffULL;
        const uint64_t span = (offset + bytes + 0xfffULL) & ~0xfffULL;
        auto *mem = IODeviceMemory::withRange(page, span);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return false;
        addr = reinterpret_cast<volatile void *>(map->getVirtualAddress() + offset);
        return true;
    }
    void close() { OSSafeReleaseNULL(map); addr = nullptr; }
};

struct ConnectorReading { int32_t milliC; uint64_t atMs; bool valid; };
constexpr unsigned kConnectors = sizeof(sm8750thermal::adc::connectors) / sizeof(sm8750thermal::adc::connectors[0]);

extern int cpuMode;
extern int thermalProfile;

uint64_t nowUs(void *);
void delayUs(void *, uint32_t us);
void storeConnector(unsigned i, const ConnectorReading &r);
bool gpuCeiling(unsigned khz);
uint64_t schedLevelChanges(unsigned d);
uint64_t schedInputBoosts();

}  // namespace sm8750thermal_internal

class Sm8750Thermal : public IOService {
    OSDeclareDefaultStructors(Sm8750Thermal)
    sm8750thermal_internal::Region tm[sm8750thermal::baldur::sm8850::kTsensCount], shm, mbox, spmi[5];
    sm8750thermal_internal::MmioMap fcSetChanMap[2], fcSetDbMap[2], fcGetMap[2];
    uint64_t fcSetChanPa[2]{}, fcSetDbPa[2]{}, fcGetChanPa[2]{};
    bool sm8850Mode = false;
    uint32_t baldurThermalArg = 0, baldurCpufreqArg = 0, baldurAdcArg = 1;
    uint32_t scmiRingSeq = 0;
    sm8750thermal::adc::Adc adc;
    bool adcReady = false;
    sm8750thermal::scmi::Channel channel;
    sm8750thermal::scmi::Domain domains[2]{};
    sm8750thermal::scmi::FastChannel fcGet[2]{};
    int saved[2] = {-1, -1}, applied[2] = {-1, -1};
    uint32_t minMhzSeen[2] = {UINT32_MAX, UINT32_MAX}, maxMhzSeen[2]{};
    int32_t peakCpuDeciC[2] = {sm8750thermal::envelope::kTsensInvalidDeciC, sm8750thermal::envelope::kTsensInvalidDeciC};
    uint64_t boostSamples[2]{};
    uint64_t residency[2][sm8750thermal::scmi::kMaxLevels]{}, residencyStamp[2]{};
    int residencyLevel[2] = {-1, -1};
    bool taskDemand = false, fastSwitchReady = false, polledDemandReady = false;
    char fastSwitchReason[128]{};
    int appliedClassPolicy = -1;
    void applyClassPolicy();
    sm8750thermal::envelope::Zones zones{};
    sm8750thermal::envelope::JunctionCeiling junctionCeil[2]{};
    sm8750thermal::envelope::SkinGearTracker skinGears{};
    unsigned maxSkinGear = 0;
    int32_t maxQuietMilliC = INT32_MIN;
    uint64_t lastLimitMs = 0, skinLimitedMs = 0, junctionLimitedMs = 0;
    sm8750thermal::envelope::CriticalTracker critTracker{};
    uint64_t lastValidCpuTsensMs = 0;
    unsigned lastValidTsens = 0, lastValidCpuTsens = 0;
    int32_t lastSocPeakDeciC = sm8750thermal::envelope::kTsensInvalidDeciC;
    int32_t lastDdrDeciC = sm8750thermal::envelope::kTsensInvalidDeciC;
    int32_t lastQuietMilliC = INT32_MIN;
    unsigned lastHotCtrl = 0, lastHotSensor = 0;
    int hottestDeciC[3] = {-2049, -2049, -2049};   // the passive zones of CPU cluster 0, CPU cluster 1 and the GPU
    sm8750thermal::envelope::GpuVote gpuVote{};
    sm8750thermal::poll_policy::Tracker pollPolicy{};
    bool havePrevSm8850Diag = false;
    int prevDiagMode = -1;
    unsigned prevDiagProf = ~0u, prevDiagGear = ~0u, prevDiagCeil[2] = {~0u, ~0u};
    bool prevDiagTsensHealthy = false;
    sm8750thermal::envelope::Stage prevDiagStage = sm8750thermal::envelope::Stage::Nominal;
    uint32_t prevDiagGpuCap = ~0u;
    uint64_t prevLevelChanges = 0;
    int publishedThermalState = -1;
    uint32_t publishedWarningLevel = UINT32_MAX;
    uint32_t publishedSpeedLimitPct = 0;
    unsigned onlineCpuCount = 8;
    const OSSymbol *symThermalWarning = nullptr;
    const OSSymbol *symCpuPowerLimits = nullptr;
    sm8750thermal::adc::Err connectorErr[sizeof(sm8750thermal::adc::connectors) / sizeof(sm8750thermal::adc::connectors[0])]{};
    bool halting = false, attached = false, pmJoined = false, wentOff = false;
    volatile bool pmSuspended = false;
    uint32_t idlePeriodMs = 250u;
    uint64_t polls = 0;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    thread_call_t shutdownCall = nullptr;
    bool prepareHardware();
    void startPolling();
    void initScmi();
    void initAdc();
    void readConnectors();
    void publishThermalPressure(sm8750thermal::envelope::Stage stage, uint32_t speedLimitPct, int peakCpuDeciC);
    void scaleCpu(unsigned domain, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical,
                  bool tsensHealthy);
    void pollSm8850(uint64_t tickNum, bool doXo, bool doLog, uint64_t nowMs);
    void poll();
    void cleanup();
    static void tick(OSObject *owner, IOTimerEventSource *) { static_cast<Sm8750Thermal *>(owner)->poll(); }
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long state, IOService *whatDevice) override;
};
