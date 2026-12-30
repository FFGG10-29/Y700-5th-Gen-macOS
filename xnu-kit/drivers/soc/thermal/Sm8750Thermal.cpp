// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: lenzhang/UniXNU-xiaomipad8pro@2438556c77c90c22c7b76e57eb8b40c44b35f1af
// GPU ceiling ABI and SCMI/TSENS transport follow Sm8750Thermal, copyright 2026 Leo Zhang.
// Hardware reference: linux-sm8750 91cf63eb6f80c6dec942f7bdc95cb6b031677387 (baldur-v0.12.2),
// drivers/cpufreq/scmi-cpufreq.c, drivers/firmware/arm_scmi/{driver.c,perf.c,quirks.c},
// kernel/sched/cpufreq_schedutil.c, drivers/thermal/qcom/tsens-v2.c and arch/arm64/boot/dts/qcom/sm8750-baldur.dts.
#include "Sm8750ThermalInternal.h"

using namespace sm8750thermal;
using namespace sm8750thermal_internal;

extern "C" {
// The reported thermal state (envelope::Stage), -1 while unknown: before the first poll and after stop.
volatile int32_t sm8750_thermal_state = -1;
}

namespace sm8750thermal_internal {

int cpuMode = 2;
int thermalProfile = 0;

uint64_t nowUs(void *) {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

void delayUs(void *, uint32_t us) {
    if (us >= 1000) IOSleep((us + 999) / 1000);
    else IODelay(us);
}

}  // namespace sm8750thermal_internal

namespace {
int fixed0 = 0, fixed1 = 0, cap0 = 0, cap1 = 0, allClusters = 1;
uint32_t gPolledDemandReady = 0;
int config SYSCTL_HANDLER_ARGS;
SYSCTL_NODE_MANUAL(_kern, OID_AUTO, baldur_cpu, CTLFLAG_RW, 0, "CPU frequency policy");
#define CPU_CTL(name, ptr, description) \
    SYSCTL_OID_MANUAL(_kern_baldur_cpu, OID_AUTO, name, CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED, ptr, 0, config, "I", description)
CPU_CTL(mode, &cpuMode, "0 boot, 1 fixed, 2 schedutil governor");
CPU_CTL(all_clusters, &allClusters, "Allow utility/background thread groups on all CPU clusters");
CPU_CTL(fixed0_khz, &fixed0, "Domain 0 fixed kHz; 0 firmware maximum");
CPU_CTL(fixed1_khz, &fixed1, "Domain 1 fixed kHz; 0 firmware maximum");
CPU_CTL(cap0_khz, &cap0, "Domain 0 ceiling; 0 firmware maximum");
CPU_CTL(cap1_khz, &cap1, "Domain 1 ceiling; 0 firmware maximum");
CPU_CTL(thermal_profile, &thermalProfile, "0 balanced (90 C / board 48 C), 1 performance (95 C / 52 C), 2 quiet (80 C / Android's 43 C)");
struct sysctl_oid *controls[] = {&sysctl__kern_baldur_cpu, &sysctl__kern_baldur_cpu_mode,
    &sysctl__kern_baldur_cpu_fixed0_khz, &sysctl__kern_baldur_cpu_fixed1_khz,
    &sysctl__kern_baldur_cpu_cap0_khz, &sysctl__kern_baldur_cpu_cap1_khz,
    &sysctl__kern_baldur_cpu_all_clusters, &sysctl__kern_baldur_cpu_thermal_profile};

// The connector thermistors' last good readings, for the charge pump driver (sm8750_thermal_connector). The lock lives
// as long as the kernel: a reader may come at any time.
IOSimpleLock *connectorLock;
ConnectorReading connectorReadings[kConnectors];

void halt(thread_call_param_t, thread_call_param_t) {
    static char reason[] = "Critical TSENS temperature";
    reboot_kernel(RB_HALT, reason);
}
#include "SchedulerCallbacks.inc"
int config SYSCTL_HANDLER_ARGS {
    int value = __atomic_load_n(static_cast<int *>(arg1), __ATOMIC_RELAXED);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || (arg1 == &cpuMode && value > 2) ||
        (arg1 == &allClusters && value > 1) ||
        (arg1 == &thermalProfile && value >= int(baldur::sm8850::kProfileCount))) return EINVAL;
    if (arg1 == &cpuMode && value == 2 &&
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&gPolledDemandReady, __ATOMIC_ACQUIRE))
        return EOPNOTSUPP;
    __atomic_store_n(static_cast<int *>(arg1), value, __ATOMIC_RELAXED);
    return 0;
}
void setArray(IOService *service, const char *name, const uint64_t *values, unsigned count) {
    auto *array = OSArray::withCapacity(count);
    for (unsigned i = 0; array && i < count; ++i) {
        auto *number = OSNumber::withNumber(values[i], 64);
        if (number) array->setObject(number);
        OSSafeReleaseNULL(number);
    }
    if (array) service->setProperty(name, array);
    OSSafeReleaseNULL(array);
}
}  // namespace

namespace sm8750thermal_internal {

void storeConnector(unsigned i, const ConnectorReading &r) {
    IOSimpleLock *lock = __atomic_load_n(&connectorLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOSimpleLockLock(lock);
    connectorReadings[i] = r;
    IOSimpleLockUnlock(lock);
}

uint64_t schedLevelChanges(unsigned d) {
    return d < 2 ? __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED) : 0;
}

uint64_t schedInputBoosts() {
    return __atomic_load_n(&schedState.inputBoosts, __ATOMIC_RELAXED);
}

}  // namespace sm8750thermal_internal

// The last good reading of the connector thermistor `name` (board.toml [thermal]) and its uptime in ms: 0, or -61 for
// a channel without one (not read yet, or failed for the boot), -2 for a name that is not a connector.
extern "C" int sm8750_thermal_connector(const char *name, int32_t *milliC, uint64_t *atMs) {
    IOSimpleLock *lock = __atomic_load_n(&connectorLock, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; name && i < kConnectors; ++i) {
        if (strcmp(adc::connectors[i].name, name)) continue;
        if (!lock) return -61;
        IOSimpleLockLock(lock);
        const ConnectorReading r = connectorReadings[i];
        IOSimpleLockUnlock(lock);
        if (!r.valid) return -61;
        *milliC = r.milliC;
        *atMs = r.atMs;
        return 0;
    }
    return -2;
}
extern "C" void sm8750_cpu_input_boost(void) { boostInputNow(); }

OSDefineMetaClassAndStructors(Sm8750Thermal, IOService)

void Sm8750Thermal::initScmi() {
    fastSwitchReady = false;
    polledDemandReady = false;
    __atomic_store_n(&gPolledDemandReady, 0u, __ATOMIC_RELEASE);
    fastSwitchReason[0] = 0;
    for (auto &lock : schedState.fcLock)
        if (!lock) lock = IOSimpleLockAlloc();
    const uint64_t shmemPa = sm8850Mode ? scmi::sm8850::kShmemTx : scmi::kShmemTx;
    const uint32_t shmemBytes = sm8850Mode ? scmi::sm8850::kShmemBytes : scmi::kShmemBytes;
    const uint64_t mboxPa = sm8850Mode ? scmi::sm8850::kMboxTx : scmi::kMboxTx;
    setProperty("scmi-transport", sm8850Mode ? "pdp0-0x19980000/shmem-0x81f08100" : "cpucp-0x17830000/shmem-0x17b4e000");
    if (!schedState.fcLock[0] || !schedState.fcLock[1] || !shm.open(shmemPa, shmemBytes) || !mbox.open(mboxPa, 4096)) {
        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "scmi transport setup failed");
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        return;
    }
    channel.shmemBytes = shmemBytes;
    channel.io = {this,
        [](void *p, uint32_t o) { return static_cast<Sm8750Thermal *>(p)->shm.read(o); },
        [](void *p, uint32_t o, uint32_t v) { static_cast<Sm8750Thermal *>(p)->shm.write(o, v); },
        [](void *p) {
            auto *self = static_cast<Sm8750Thermal *>(p);
            const uint32_t off = self->sm8850Mode ? scmi::sm8850::kDoorbell : scmi::kDoorbell;
            const uint32_t val = self->sm8850Mode ? (((++self->scmiRingSeq & 0x3ffu) << 1) | 1u) : 1u;
            self->mbox.write(off, val);
        }, nowUs, delayUs};
    scmi::Protocol protocol{};
    int r = scmi::queryProtocol(channel, protocol);
    if (r) {
        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "scmi protocol unavailable (%d)", r);
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        IOLog("Sm8750Thermal: SCMI protocol unavailable (%d)\n", r);
        return;
    }
    setProperty("scmi-version", protocol.version, 32);
    setProperty("scmi-domains", protocol.domains, 32);
    int32_t fcSetStatus[2] = {-1, -1};
    bool anyDomain = false, anyCanSet = false, allFast = true;
    for (unsigned d = 0; d < 2 && d < protocol.domains; ++d) {
        r = scmi::describeDomain(channel, protocol.version, d, domains[d]);
        if (r) domains[d].count = 0;
        if (domains[d].count) {
            anyDomain = true;
            if (domains[d].canSet) anyCanSet = true;
            scmi::DomainFastChannels fcDesc{};
            scmi::describeDomainFastChannels(channel, domains[d], d, fcDesc);
            // SM8850 PDP firmware may omit PROTOCOL_MESSAGE_ATTRIBUTES fastchannel bits; probe directly if needed.
            if (sm8850Mode && domains[d].canSet && !fcDesc.set.valid) {
                fcDesc.setStatus = scmi::describeFastChannel(channel, d, scmi::kLevelSet, 4, true, true, fcDesc.set);
            }
            if (sm8850Mode && !fcDesc.get.valid) {
                fcDesc.getStatus = scmi::describeFastChannel(channel, d, scmi::kLevelGet, 4, false, true, fcDesc.get);
            }
            fcSetStatus[d] = fcDesc.setStatus;
            if (fcDesc.get.valid && fcGetMap[d].open(fcDesc.get.chanAddr, fcDesc.get.chanSize)) {
                fcGet[d].chan = reinterpret_cast<volatile uint32_t *>(fcGetMap[d].addr);
                fcGet[d].rateLimitUs = fcDesc.get.rateLimitUs;
                fcGetChanPa[d] = fcDesc.get.chanAddr;
            }
            const bool setAddrSafe = fcDesc.set.valid &&
                !scmi::isForbiddenFastChannelWriteAddr(fcDesc.set.chanAddr, fcDesc.set.chanSize) &&
                (!fcDesc.set.hasDoorbell ||
                 !scmi::isForbiddenFastChannelWriteAddr(fcDesc.set.dbAddr, fcDesc.set.dbWidth));
            if (setAddrSafe && fcSetChanMap[d].open(fcDesc.set.chanAddr, fcDesc.set.chanSize)) {
                if (!fcDesc.set.hasDoorbell || fcSetDbMap[d].open(fcDesc.set.dbAddr, fcDesc.set.dbWidth)) {
                    schedState.fcSet[d].chan = reinterpret_cast<volatile uint32_t *>(fcSetChanMap[d].addr);
                    schedState.fcSet[d].db = fcSetDbMap[d].addr;
                    schedState.fcSet[d].dbWidth = fcDesc.set.dbWidth;
                    schedState.fcSet[d].dbSet = fcDesc.set.dbSet;
                    schedState.fcSet[d].dbPreserve = fcDesc.set.dbPreserve;
                    schedState.fcSet[d].rateLimitUs = fcDesc.set.rateLimitUs;
                    fcSetChanPa[d] = fcDesc.set.chanAddr;
                    fcSetDbPa[d] = fcDesc.set.hasDoorbell ? fcDesc.set.dbAddr : 0ULL;
                } else {
                    fcSetChanMap[d].close();
                }
            } else if (fcDesc.set.valid && !setAddrSafe) {
                IOLog("Sm8750Thermal: domain %u rejected unsafe FC write addr chan=0x%llx db=0x%llx\n",
                      d, (unsigned long long)fcDesc.set.chanAddr, (unsigned long long)fcDesc.set.dbAddr);
            }
            if (!domains[d].canSet || !schedState.fcSet[d].ready()) {
                allFast = false;
                if (!fastSwitchReason[0]) {
                    if (!domains[d].canSet)
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u cannot set level", d);
                    else if (fcDesc.set.valid && !setAddrSafe)
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u FC addr in forbidden RX range", d);
                    else if (!sm8850Mode && !(domains[d].attributes & scmi::kDomFastChannel))
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason), "domain %u has no fastchannel attribute", d);
                    else if (fcSetStatus[d])
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason),
                                 "domain %u LEVEL_SET fastchannel status %d (%s)",
                                 d, fcSetStatus[d], scmi::statusName(fcSetStatus[d]));
                    else
                        snprintf(fastSwitchReason, sizeof(fastSwitchReason),
                                 "domain %u LEVEL_SET fastchannel map failed", d);
                }
            }
            if (!fcGet[d].ready() || !scmi::fastLevelGet(fcGet[d], domains[d], saved[d]))
                scmi::levelGet(channel, domains[d], d, saved[d]);
            applied[d] = saved[d];
            char name[48];
            if (domains[d].name[0]) {
                snprintf(name, sizeof(name), "cpu%u-name", d);
                setProperty(name, domains[d].name);
            }
            snprintf(name, sizeof(name), "cpu%u-level-count", d);
            setProperty(name, domains[d].count, 32);
            snprintf(name, sizeof(name), "cpu%u-boot-khz", d);
            if (saved[d] >= 0) {
                setProperty(name, domains[d].levels[saved[d]].khz, 32);
                snprintf(name, sizeof(name), "cpu%u-boot-mhz", d);
                setProperty(name, (domains[d].levels[saved[d]].khz + 500u) / 1000u, 32);
            }
            snprintf(name, sizeof(name), "cpu%u-levels-khz", d);
            uint32_t levels[scmi::kMaxLevels];
            for (unsigned i = 0; i < domains[d].count; ++i) levels[i] = domains[d].levels[i].khz;
            setProperty(name, levels, domains[d].count * sizeof(uint32_t));
            snprintf(name, sizeof(name), "cpu%u-min-khz", d);
            setProperty(name, domains[d].levels[0].khz, 32);
            snprintf(name, sizeof(name), "cpu%u-max-khz", d);
            setProperty(name, domains[d].levels[domains[d].count - 1].khz, 32);
            snprintf(name, sizeof(name), "cpu%u-sustained-khz", d);
            setProperty(name, domains[d].sustainedKhz, 32);
            snprintf(name, sizeof(name), "cpu%u-can-set", d);
            setProperty(name, domains[d].canSet);
            snprintf(name, sizeof(name), "cpu%u-fc-set", d);
            setProperty(name, schedState.fcSet[d].ready());
            snprintf(name, sizeof(name), "cpu%u-fc-set-pa", d);
            setProperty(name, fcSetChanPa[d], 64);
            snprintf(name, sizeof(name), "cpu%u-fc-db-pa", d);
            setProperty(name, fcSetDbPa[d], 64);
            snprintf(name, sizeof(name), "cpu%u-fc-get", d);
            setProperty(name, fcGet[d].ready());
        }
        IOLog("Sm8750Thermal: SCMI domain %u (%s) levels=%u boot=%d(%u MHz) max=%u MHz status=%d fcSet=%d(0x%llx/0x%llx,%s) fcGet=%d\n",
              d, domains[d].name[0] ? domains[d].name : "-", domains[d].count, saved[d],
              (saved[d] >= 0 && domains[d].count) ? (domains[d].levels[saved[d]].khz + 500u) / 1000u : 0u,
              domains[d].count ? (domains[d].levels[domains[d].count - 1].khz + 500u) / 1000u : 0u,
              r, schedState.fcSet[d].ready() ? 1 : 0,
              (unsigned long long)fcSetChanPa[d], (unsigned long long)fcSetDbPa[d], scmi::statusName(fcSetStatus[d]),
              fcGet[d].ready() ? 1 : 0);
    }
    fastSwitchReady = anyDomain && allFast;
    polledDemandReady = sm8850Mode && anyDomain && anyCanSet && !fastSwitchReady;
    if (fastSwitchReady) {
        __atomic_store_n(&schedState.fastSwitchReady, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&cpuMode, 2, __ATOMIC_RELEASE);
        setProperty("cpu-fast-switch", true);
    } else {
        if (!fastSwitchReason[0]) snprintf(fastSwitchReason, sizeof(fastSwitchReason), "no perf domains");
        setProperty("cpu-fast-switch", false);
        setProperty("cpu-mode2-disabled-reason", fastSwitchReason);
        if (polledDemandReady) {
            __atomic_store_n(&gPolledDemandReady, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&cpuMode, 2, __ATOMIC_RELEASE);
            IOLog("Sm8750Thermal: fastchannel unavailable (%s); polled mailbox schedutil fallback ready\n", fastSwitchReason);
        } else {
            __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
            IOLog("Sm8750Thermal: mode 2 unavailable (%s); running in mode 0\n", fastSwitchReason);
        }
    }
    if (sm8850Mode && baldurCpufreqArg == 0) {
        // Staged bring-up: baldur-thermal=1 alone stays in read-only monitoring mode (mode 0)
        // until baldur-cpufreq=1|2 or runtime sysctl kern.baldur_cpu.mode=2 enables scaling.
        __atomic_store_n(&cpuMode, 0, __ATOMIC_RELEASE);
    }
}

void Sm8750Thermal::applyClassPolicy() {
    const int value = __atomic_load_n(&allClusters, __ATOMIC_RELAXED);
    if (value == appliedClassPolicy) return;
    // The native platform supplies no Apple performance controller. AMP's
    // static default otherwise confines utility/background work to E cores,
    // even with a runnable queue and idle P cores (processor.c).
    // Follow the thread group's recommendation; QoS priorities stay in force.
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_UTILITY, value != 0);
    sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_BACKGROUND, value != 0);
    appliedClassPolicy = value;
    setProperty("all-clusters", value != 0);
}

void Sm8750Thermal::scaleCpu(unsigned d, unsigned thermalCeilingLevel, unsigned coolingState, uint64_t now, bool critical,
                             bool tsensHealthy) {
    auto &dom = domains[d];
    if (!dom.count) return;
    const int rawMode = __atomic_load_n(&cpuMode, __ATOMIC_RELAXED);
    const int effectiveMode = (rawMode == 2 && !fastSwitchReady && !polledDemandReady) ? 0 : rawMode;
    const unsigned cap = __atomic_load_n(d ? &cap1 : &cap0, __ATOMIC_RELAXED);
    const unsigned fixed = __atomic_load_n(d ? &fixed1 : &fixed0, __ATOMIC_RELAXED);

    unsigned ceiling = dom.count - 1;
    if (critical) {
        ceiling = 0;
    } else {
        if (effectiveMode == 0 && saved[d] >= 0) ceiling = unsigned(saved[d]);
        else if (effectiveMode == 1 && fixed) ceiling = scmi::fastestAtMost(dom, fixed);
        if (cap) {
            const unsigned capLevel = scmi::fastestAtMost(dom, cap);
            if (ceiling > capLevel) ceiling = capLevel;
        }
        if (ceiling > thermalCeilingLevel) ceiling = thermalCeilingLevel;
        if (sm8850Mode && !tsensHealthy) {
            const unsigned safeBoot = (saved[d] >= 0 && unsigned(saved[d]) < dom.count) ? unsigned(saved[d]) : 0u;
            if (ceiling > safeBoot) ceiling = safeBoot;
        }
    }

    auto &ds = schedState.sched[d];
    const uint32_t curKhz = __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED);
    const uint32_t thermalCapKhz = dom.levels[ceiling].khz;
    const uint32_t reqKhz = (taskDemand && !critical)
        ? tracker.domainDemandKhz(schedState.domainMask[d], now, curKhz, schedState.maxKhz[d], thermalCapKhz, d)
        : 0;

    int status = 0;
    const bool readOnlyHold = sm8850Mode && effectiveMode == 0 && !critical && !cap &&
                              (saved[d] < 0 || thermalCeilingLevel >= unsigned(saved[d]));
    if (schedState.fcSet[d].ready()) {
        FcGuard guard(schedState.fcLock[d]);
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        if (dom.canSet && !readOnlyHold) {
            const unsigned current = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
            unsigned desired = (critical || effectiveMode != 2) ? ceiling : scmi::slowestAtLeast(dom, reqKhz);
            if (desired > ceiling) desired = ceiling;
            auto request = governor::FastRequest::Demand;
            if (critical || (current > ceiling && (current > thermalCeilingLevel ||
                                                   (cap && dom.levels[current].khz > cap) ||
                                                   (sm8850Mode && !tsensHealthy)))) {
                request = governor::FastRequest::Clamp;
            } else if (effectiveMode != 2 && applied[d] < 0) {
                request = governor::FastRequest::SetUnknown;
            }
            const int committed = ds.commitFast(schedState.fcSet[d], dom, desired, mach_absolute_time, request);
            if (committed >= 0) {
                __atomic_store_n(&schedState.curKhz[d], dom.levels[committed].khz, __ATOMIC_RELEASE);
                if (!critical || applied[d] != committed)
                    __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
                applied[d] = committed;
            } else if (effectiveMode == 2) {
                applied[d] = int(current);
            }
        }
    } else {
        __atomic_store_n(&ds.maxLevel, ceiling, __ATOMIC_RELEASE);
        unsigned desired = (critical || effectiveMode != 2) ? ceiling : scmi::slowestAtLeast(dom, reqKhz);
        if (desired > ceiling) desired = ceiling;
        if (dom.canSet && !readOnlyHold && (critical || applied[d] < 0 || int(desired) != applied[d])) {
            status = scmi::levelSet(channel, dom, d, desired);
            if (!status) {
                applied[d] = int(desired);
                __atomic_store_n(&ds.nextLevel, desired, __ATOMIC_RELEASE);
                __atomic_store_n(&schedState.curKhz[d], dom.levels[desired].khz, __ATOMIC_RELEASE);
                __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
            }
        }
    }

    if (critical) return;

    // Time at each level: the level read at the previous poll held until this one.
    if (residencyLevel[d] >= 0 && now > residencyStamp[d]) residency[d][residencyLevel[d]] += now - residencyStamp[d];
    residencyStamp[d] = now;

    int current = -1;
    int readStatus = 0;
    if (fcGet[d].ready()) {
        if (!scmi::fastLevelGet(fcGet[d], dom, current)) readStatus = -2;
    } else {
        readStatus = scmi::levelGet(channel, dom, d, current);
        if (!readStatus && current < 0) readStatus = -2;
    }
    if (!status) status = readStatus;
    residencyLevel[d] = (!status && current >= 0) ? current : -1;

    unsigned publishedTarget = ((schedState.fcSet[d].ready() || polledDemandReady) && dom.canSet)
        ? __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)
        : ceiling;
    if (publishedTarget >= dom.count) publishedTarget = ceiling;
    if (!status && current == int(dom.count - 1) && publishedTarget == dom.count - 1) ++boostSamples[d];

    char name[48];
    snprintf(name, sizeof(name), "cpu%u-target-khz", d); setProperty(name, dom.levels[publishedTarget].khz, 32);
    snprintf(name, sizeof(name), "cpu%u-ceiling-khz", d); setProperty(name, dom.levels[ceiling].khz, 32);
    snprintf(name, sizeof(name), "cpu%u-ceiling-mhz", d); setProperty(name, (dom.levels[ceiling].khz + 500u) / 1000u, 32);
    snprintf(name, sizeof(name), "cpu%u-cooling-state", d); setProperty(name, coolingState, 32);
    if (hottestDeciC[d] > -2049) {
        snprintf(name, sizeof(name), "cpu%u-temp-deci-c", d);
        setProperty(name, uint64_t(uint32_t(hottestDeciC[d])), 32);
    }
    if (peakCpuDeciC[d] > envelope::kTsensInvalidDeciC) {
        snprintf(name, sizeof(name), "cpu%u-peak-temp-deci-c", d);
        setProperty(name, uint64_t(uint32_t(peakCpuDeciC[d])), 32);
    }
    snprintf(name, sizeof(name), "cpu%u-boost-samples", d); setProperty(name, boostSamples[d], 64);
    snprintf(name, sizeof(name), "cpu%u-level-changes", d);
    setProperty(name, __atomic_load_n(&schedState.levelChanges[d], __ATOMIC_RELAXED), 64);
    snprintf(name, sizeof(name), "cpu%u-csw-updates", d);
    setProperty(name, __atomic_load_n(&schedState.cswUpdates[d], __ATOMIC_RELAXED), 64);
    uint64_t ms[scmi::kMaxLevels];
    for (unsigned i = 0; i < dom.count; ++i) { absolutetime_to_nanoseconds(residency[d][i], &ms[i]); ms[i] /= 1000000; }
    snprintf(name, sizeof(name), "cpu%u-residency-ms", d); setArray(this, name, ms, dom.count);
    snprintf(name, sizeof(name), "cpu%u-current-khz", d);
    if (!status && current >= 0) {
        const uint32_t curLiveKhz = dom.levels[current].khz;
        const uint32_t curLiveMhz = (curLiveKhz + 500u) / 1000u;
        if (curLiveMhz < minMhzSeen[d]) minMhzSeen[d] = curLiveMhz;
        if (curLiveMhz > maxMhzSeen[d]) maxMhzSeen[d] = curLiveMhz;
        setProperty(name, curLiveKhz, 32);
        snprintf(name, sizeof(name), "cpu%u-current-mhz", d);
        setProperty(name, curLiveMhz, 32);
        snprintf(name, sizeof(name), "cpu%u-opp-index", d);
        setProperty(name, uint32_t(current), 32);
        snprintf(name, sizeof(name), "cpu%u-min-mhz-seen", d);
        setProperty(name, minMhzSeen[d], 32);
        snprintf(name, sizeof(name), "cpu%u-max-mhz-seen", d);
        setProperty(name, maxMhzSeen[d], 32);
    } else {
        removeProperty(name);
    }
    snprintf(name, sizeof(name), "cpu%u-scmi-status", d); setProperty(name, uint32_t(status), 32);
    snprintf(name, sizeof(name), "cpu%u-demand-khz", d); setProperty(name, reqKhz, 32);
}

void Sm8750Thermal::cleanup() {
    __atomic_store_n(&schedState.fastSwitchReady, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gPolledDemandReady, 0u, __ATOMIC_RELEASE);
    for (unsigned d = 0; d < 2; ++d) {
        if (schedState.fcLock[d]) {
            FcGuard guard(schedState.fcLock[d]);
            schedState.fcSet[d] = {};
        }
        fcGet[d] = {};
    }
    if (__atomic_exchange_n(&attached, false, __ATOMIC_ACQ_REL)) {
        timer->cancelTimeout();
        loop->removeEventSource(timer);
    }
    if (shutdownCall) {
        thread_call_cancel_wait(shutdownCall);
        thread_call_free(shutdownCall);
        shutdownCall = nullptr;
    }
    OSSafeReleaseNULL(timer);
    OSSafeReleaseNULL(loop);
    OSSafeReleaseNULL(symThermalWarning);
    OSSafeReleaseNULL(symCpuPowerLimits);
    for (unsigned d = 0; d < 2; ++d) {
        fcSetChanMap[d].close();
        fcSetDbMap[d].close();
        fcGetMap[d].close();
    }
    for (auto &r : tm) r.close();
    for (auto &r : spmi) r.close();
    shm.close(); mbox.close();
}

bool Sm8750Thermal::prepareHardware() {
    if (!connectorLock) __atomic_store_n(&connectorLock, IOSimpleLockAlloc(), __ATOMIC_RELEASE);
    baldurThermalArg = 0;
    baldurCpufreqArg = 0;
    baldurAdcArg = 1;
    (void)PE_parse_boot_argn("baldur-thermal", &baldurThermalArg, sizeof(baldurThermalArg));
    (void)PE_parse_boot_argn("baldur-cpufreq", &baldurCpufreqArg, sizeof(baldurCpufreqArg));
    (void)PE_parse_boot_argn("baldur-thermal-adc", &baldurAdcArg, sizeof(baldurAdcArg));
    uint32_t idleArg = idlePeriodMs;
    if (PE_parse_boot_argn("baldur-thermal-idle-ms", &idleArg, sizeof(idleArg))) {
        idlePeriodMs = idleArg < kThermalPeriodMs ? kThermalPeriodMs : (idleArg > 2000u ? 2000u : idleArg);
    }
    sm8850Mode = (baldurThermalArg != 0u || baldurCpufreqArg != 0u);
    if (sm8850Mode && baldurThermalArg == 0u) baldurThermalArg = 1u;
    if (sm8850Mode && baldurCpufreqArg >= 2u) {
        __atomic_store_n(&thermalProfile, 1, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&thermalProfile, 0, __ATOMIC_RELEASE);
    }
    setProperty("baldur-soc", sm8850Mode ? "sm8850" : "sm8750");
    setProperty("baldur-thermal-arg", baldurThermalArg, 32);
    setProperty("baldur-cpufreq-arg", baldurCpufreqArg, 32);

    unsigned mappedTsens = 0;
    if (sm8850Mode) {
        for (unsigned c = 0; c < baldur::sm8850::kTsensCount; ++c) {
            if (tm[c].open(baldur::sm8850::tsens[c].tm, 4096)) ++mappedTsens;
            else IOLog("Sm8750Thermal: cannot map SM8850 TSENS%u @ 0x%x\n", c, baldur::sm8850::tsens[c].tm);
        }
        setProperty("tsens-controllers", mappedTsens, 32);
    } else {
        for (unsigned c = 0; c < 4; ++c) {
            if (tm[c].open(baldur::tsens[c].tm, 4096)) ++mappedTsens;
            else IOLog("Sm8750Thermal: cannot map TSENS%u\n", c);
        }
    }
    loop = IOWorkLoop::workLoop();
    timer = IOTimerEventSource::timerEventSource(this, tick);
    shutdownCall = thread_call_allocate(halt, nullptr);
    symThermalWarning = OSSymbol::withCStringNoCopy(kIOPMThermalLevelWarningKey);
    symCpuPowerLimits = OSSymbol::withCStringNoCopy(kIOPMCPUPowerLimitsKey);
    if (const auto *topo = ml_get_topology_info(); topo && topo->num_cpus)
        onlineCpuCount = topo->num_cpus;
    setProperty("cpu-online-count", onlineCpuCount, 32);
    const bool ready = loop && timer && shutdownCall &&
                     loop->addEventSource(timer) == kIOReturnSuccess;
    __atomic_store_n(&attached, ready, __ATOMIC_RELEASE);
    if (!ready) {
        cleanup();
        return false;
    }
    initScmi();
    for (auto *oid : controls) sysctl_register_oid(oid);
    for (unsigned d = 0; d < 2; ++d) {
        schedState.domains[d] = domains[d];
        junctionCeil[d].reset(domains[d]);
        if (!domains[d].count) continue;
        schedState.maxKhz[d] = domains[d].levels[domains[d].count - 1].khz;
        zones.setMaxState(d, domains[d].count - 1);
        const uint32_t initKhz = saved[d] >= 0 ? domains[d].levels[saved[d]].khz : schedState.maxKhz[d];
        __atomic_store_n(&schedState.curKhz[d], initKhz, __ATOMIC_RELEASE);
        __atomic_store_n(&schedState.sched[d].nextLevel, saved[d] >= 0 ? uint32_t(saved[d]) : 0u, __ATOMIC_RELEASE);
        // On SM8850, start maxLevel clamped to boot OPP (or 0 if boot OPP unknown) until the first poll verifies live TSENS!
        const uint32_t initCap = sm8850Mode
            ? ((saved[d] >= 0 && unsigned(saved[d]) < domains[d].count) ? uint32_t(saved[d]) : 0u)
            : uint32_t(domains[d].count - 1);
        __atomic_store_n(&schedState.sched[d].maxLevel, initCap, __ATOMIC_RELEASE);
        const uint32_t hwRlUs = governor::rateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        const uint32_t upRlUs = governor::upRateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        const uint32_t downRlUs = governor::downRateLimitUs(domains[d], schedState.fcSet[d].rateLimitUs);
        nanoseconds_to_absolutetime(uint64_t(upRlUs) * 1000ULL, &schedState.sched[d].upRateLimitAbs);
        nanoseconds_to_absolutetime(uint64_t(downRlUs) * 1000ULL, &schedState.sched[d].downRateLimitAbs);
        char name[48];
        snprintf(name, sizeof(name), "cpu%u-rate-limit-us", d);
        setProperty(name, hwRlUs, 32);
        snprintf(name, sizeof(name), "cpu%u-up-rate-limit-us", d);
        setProperty(name, upRlUs, 32);
        snprintf(name, sizeof(name), "cpu%u-down-rate-limit-us", d);
        setProperty(name, downRlUs, 32);
    }
    if (fastSwitchReady || polledDemandReady) {
        for (auto &cd : schedState.coreDomain) cd = -1;
        schedState.domainMask[0] = schedState.domainMask[1] = 0;
        const auto *topology = ml_get_topology_info();
        for (unsigned i = 0; topology && i < topology->num_cpus && i < governor::Tracker::kCores; ++i) {
            const unsigned d = (topology->cpus[i].phys_id >> 16) & 255;
            const unsigned cid = topology->cpus[i].cpu_id;
            if (d < 2 && cid < governor::Tracker::kCores) {
                schedState.coreDomain[cid] = int8_t(d);
                schedState.domainMask[d] |= uint64_t(1) << cid;
            }
        }
        setProperty("cpu0-core-mask", schedState.domainMask[0], 64);
        setProperty("cpu1-core-mask", schedState.domainMask[1], 64);
        tracker = {};  // Packed per-core stamps are relative to this registration.
        nanoseconds_to_absolutetime(32 * NSEC_PER_MSEC, &tracker.halfLife);   // PELT's half-life
        tracker.base = mach_absolute_time();
        nanoseconds_to_absolutetime(uint64_t(governor::kInputBoostDurationMs) * NSEC_PER_MSEC,
                                    &schedState.inputBoostDurationAbs);
    }
    return true;
}

void Sm8750Thermal::startPolling() {
    setProperty("task-demand", taskDemand);
    applyClassPolicy();
    initAdc();
    IOLog("Sm8750Thermal: XO conversion %s\n", adcReady ? "available" : "unavailable");
    timer->setTimeoutMS(1);
    registerService();
    sm8750_hid::publish<Sm8750ThermalHidService>(this, kThermalHidSensors);
}
#include "ThermalServiceStart.inc"

IOReturn Sm8750Thermal::setPowerState(unsigned long state, IOService *) {
    if (state == sm8750power::kOff) {
        __atomic_store_n(&pmSuspended, true, __ATOMIC_RELEASE);
        wentOff = true;
        if (timer && __atomic_load_n(&attached, __ATOMIC_ACQUIRE)) timer->cancelTimeout();
        return sm8750power::kAckNow;
    }
    if (!wentOff) return sm8750power::kAckNow;
    wentOff = false;
    __atomic_store_n(&pmSuspended, false, __ATOMIC_RELEASE);
    if (timer && __atomic_load_n(&attached, __ATOMIC_ACQUIRE)) timer->setTimeoutMS(1);
    return sm8750power::kAckNow;
}

void Sm8750Thermal::stop(IOService *provider) {
    if (pmJoined) { PMstop(); pmJoined = false; }
    if (taskDemand) unregisterPerfcontrol();
    if (__atomic_exchange_n(&attached, false, __ATOMIC_ACQ_REL)) {
        timer->cancelTimeout();
        loop->removeEventSource(timer);
    }
    taskDemand = false;
    for (unsigned i = sizeof(controls) / sizeof(controls[0]); i > 0; --i) sysctl_unregister_oid(controls[i - 1]);
    for (unsigned d = 0; d < 2; ++d) {
        if (saved[d] < 0 || !domains[d].canSet) continue;
        if (schedState.fcSet[d].ready()) {
            // No scheduler or timer writer remains. Honor the last write's
            // firmware interval before restoring the boot OPP, with IRQs enabled.
            auto &ds = schedState.sched[d];
            if (ds.lastUpdate) clock_delay_until(ds.lastUpdate + ds.upRateLimitAbs);
            if (scmi::fastLevelSet(schedState.fcSet[d], domains[d], unsigned(saved[d])))
                __atomic_store_n(&ds.lastUpdate, mach_absolute_time(), __ATOMIC_RELEASE);
        } else {
            scmi::levelSet(channel, domains[d], d, saved[d]);
        }
    }
    if (gpuVote.acceptedKhz) gpuCeiling(0);
    __atomic_store_n(&sm8750_thermal_state, -1, __ATOMIC_RELEASE);
    cleanup();
    IOService::stop(provider);
}
