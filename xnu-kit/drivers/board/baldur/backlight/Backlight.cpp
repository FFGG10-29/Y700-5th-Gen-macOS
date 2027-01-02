// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoreBrightness interface and software I2C adapted from Leo Zhang's BaldurBacklight,
// lenzhang/UniXNU-xiaomipad8pro 3365412ecd7bfe63fd7a7c83e309a25c8bec6119.
// Hardware reference: linux-sm8750 658c139dd9f3f51acd019545febb65f7a7956be2,
// drivers/video/backlight/ktz8866.c (KTZ8868) and sm8750-baldur.dts.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include "Sm8750BitI2c.h"
#include "BacklightLogic.h"
#include "BaldurBacklightBoard.h"

namespace {
using sm8750i2c::BitI2c;
using sm8750i2c::I2c;

void delayUs(void *, unsigned us) {
    uint64_t interval = 0;
    nanoseconds_to_absolutetime(uint64_t(us) * 1000ULL, &interval);
    const uint64_t start = mach_absolute_time();
    while (mach_absolute_time() - start < interval) asm volatile("yield");
}

struct Pin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;
    uint32_t original = 0, output = 0, released = 0;
    bool owned = false;

    void write(unsigned word, uint32_t value) {
        regs[word] = value;
        __builtin_arm_dsb(0xf);
    }
    bool acquire(unsigned number, uint64_t tlmmBase = kTlmm) {
        IODeviceMemory *memory = IODeviceMemory::withRange(tlmmBase + number * 0x1000ULL, 4096);
        if (!memory) return false;
        map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        original = regs[0];
        output = regs[1] & 2u;
        // The other TLMM owns an eGPIO pin when its AP enable bit is clear.
        if ((original & (1u << 11)) && !(original & (1u << 12))) {
            OSSafeReleaseNULL(map);
            regs = nullptr;
            return false;
        }
        released = (original & ~0x23fu) | 3u;
        owned = true;
        return true;
    }
    void mux() {
        if (!owned) return;
        write(1, 0);
        write(0, released);
    }
    void restore() {
        if (!owned) return;
        write(0, released);
        write(1, output);
        write(0, original);
    }
    void line(bool high) { write(0, high ? released : (released | (1u << 9))); }
    bool high() const { return regs[1] & 1u; }
    void close() {
        if (owned) {
            restore();
            owned = false;
        }
        OSSafeReleaseNULL(map);
        regs = nullptr;
    }
};

// Shared i2c_master_hub_0 (0x9c0000) carries ADSP charger_pd and audio buses alongside primary
// backlight GPIO 64/65: mux TLMM pins only for the duration of an I2C burst and restore pin.ctl
// immediately afterwards (including before any IOSleep inside applyLamps).
struct Lamp {
    Pin sda, scl;
    BitI2c bus;
    uint8_t addr = kAddress;
    bool muxed = false;
    using State = baldurbacklight::LampState;
    bool acquireCustom(uint64_t tlmmBase, unsigned sdaPin, unsigned sclPin, uint8_t i2cAddr) {
        addr = i2cAddr;
        if (!sda.acquire(sdaPin, tlmmBase) || !scl.acquire(sclPin, tlmmBase)) return false;
        bus.configure({this,
            [](void *ctx, bool high) { static_cast<Lamp *>(ctx)->sda.line(high); },
            [](void *ctx, bool high) { static_cast<Lamp *>(ctx)->scl.line(high); },
            [](void *ctx) { return static_cast<Lamp *>(ctx)->sda.high(); },
            [](void *ctx) { return static_cast<Lamp *>(ctx)->scl.high(); },
            delayUs}, 5, 2000);
        return true;
    }
    bool acquire(unsigned i) {
        return acquireCustom(kTlmm, kPins[i][0], kPins[i][1], kAddress);
    }
    void ensureMuxed() {
        if (muxed) return;
        sda.mux();
        scl.mux();
        muxed = true;
        delayUs(nullptr, 12);
    }
    void finishBurst() {
        if (!muxed) return;
        sda.restore();
        scl.restore();
        muxed = false;
    }
    void close() { finishBurst(); scl.close(); sda.close(); }
    bool write(uint8_t reg, uint8_t value) {
        ensureMuxed();
        const uint8_t tx[] = {reg, value};
        return bus.write(addr, tx, sizeof(tx)) == I2c::ok;
    }
    bool read(uint8_t reg, uint8_t &value) {
        ensureMuxed();
        return bus.writeRead(addr, &reg, 1, &value, 1) == I2c::ok;
    }
};

struct LampArrayIo {
    Lamp *lamps;
    ~LampArrayIo() { finishBurst(); }
    void finishBurst() {
        lamps[0].finishBurst();
        lamps[1].finishBurst();
    }
    bool read(unsigned i, uint8_t reg, uint8_t &value) { return lamps[i].read(reg, value); }
    bool write(unsigned i, uint8_t reg, uint8_t value) { return lamps[i].write(reg, value); }
};

unsigned nearest(uint32_t value, bool byCode) {
    unsigned first = kMinLevel, last = kLastLevel;
    auto at = [byCode](unsigned n) -> uint32_t { return byCode ? kPanel[n].code : kPanel[n].nits; };
    if (value <= at(first)) return first;
    if (value >= at(last)) return last;
    while (last - first > 1) {
        unsigned mid = (first + last) / 2;
        if (at(mid) < value) first = mid;
        else last = mid;
    }
    return value - at(first) <= at(last) - value ? first : last;
}
uint32_t milli(uint32_t fixed) { return (uint64_t(fixed) * 1000 + 32768) >> 16; }

class NativeProperties {
 public:
  explicit NativeProperties(IOService &service) : service_(service), fields_(OSDictionary::withCapacity(6)) {}
  ~NativeProperties() { OSSafeReleaseNULL(fields_); }

  bool range(const char *key, uint32_t min, uint32_t max, uint32_t value)
  {
    OSDictionary *range = OSDictionary::withCapacity(3);
    const bool ok = fields_ && range && put(range, "min", min) && put(range, "max", max)
        && put(range, "value", value) && fields_->setObject(key, range);
    OSSafeReleaseNULL(range);
    return ok;
  }
  bool number(const char *key, uint32_t value) { return put(fields_, key, value); }
  bool scalar(const char *key, uint32_t value) { return service_.setProperty(key, uint64_t(value), 32); }
  bool data(const char *key, const void *bytes, unsigned size)
  {
    OSData *data = OSData::withBytes(bytes, size);
    const bool ok = data && service_.setProperty(key, data);
    OSSafeReleaseNULL(data);
    return ok;
  }
  bool commit(const char *key) { return fields_ && service_.setProperty(key, fields_); }

 private:
  static bool put(OSDictionary *dict, const char *key, uint32_t value)
  {
    OSNumber *number = OSNumber::withNumber(uint64_t(value), 32);
    const bool ok = dict && number && dict->setObject(key, number);
    OSSafeReleaseNULL(number);
    return ok;
  }
  IOService &service_;
  OSDictionary *fields_;
};

}  // namespace

class BaldurBacklight : public IOService {
    OSDeclareDefaultStructors(BaldurBacklight)
    Lamp lamps[2];
    IOLock *stateLock = nullptr;
    IOLock *hwLock = nullptr;
    thread_call_t work = nullptr;
    bool pmJoined = false;
    bool baldurMode = false;
    uint8_t baldurOnCfgD = 0xf8u;
    baldurbacklight::PolicyState policy{};
    baldurbacklight::AmbientController ambient{};
    uint64_t failures = 0;
    static void applyCall(thread_call_param_t self, thread_call_param_t);
    bool baldurReadAw(Lamp::State &st, uint8_t &cfg4, uint8_t &cfg5, uint8_t &cfgD);
    bool baldurSyncNow(Lamp::State readback[2], bool *okOut = nullptr);
    bool publish(unsigned code, bool calibration);
    void publishAmbientState();
    void recordReadback(const Lamp::State readback[2], bool ok, unsigned code, bool on, uint64_t seq);
    bool syncNow(Lamp::State readback[2], bool *okOut = nullptr);
    IOReturn request(bool powerRequest, int64_t value, bool sync);
    IOReturn handleStep(int32_t delta);
    IOReturn handleAmbient(int32_t permille, uint32_t lux);
    void shutdown();
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    IOReturn setProperties(OSObject *properties) override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};
OSDefineMetaClassAndStructors(BaldurBacklight, IOService)

bool BaldurBacklight::publish(unsigned code, bool calibration) {
    const uint32_t lo = kPanel[kMinLevel].nits, hi = kPanel[kLastLevel].nits;
    const uint32_t minCode = baldurMode ? baldurbacklight::kBaldurMinCode12 : kPanel[kMinLevel].code;
    const uint32_t maxCode = baldurMode ? baldurbacklight::kBaldurMaxCode12 : kPanel[kLastLevel].code;
    const uint32_t nits = !code ? 0u
                        : baldurMode ? baldurbacklight::baldurCode12ToNits(code, hi)
                                     : kPanel[nearest(code, true)].nits;
    NativeProperties params(*this);
    if (!params.range("brightness", minCode, maxCode, code) ||
        !params.range("BrightnessMilliNits", milli(lo), milli(hi), milli(nits)) ||
        !params.commit("IODisplayParameters")) return false;
    if (!calibration) return true;
    const uint32_t table[] = {lo, kPanel[(kMinLevel + kLastLevel) / 2].nits, hi};
    const uint32_t headroom = baldurbacklight::kEdrPotentialHeadroomFixed;
    NativeProperties props(*this);
    // No force-brightness-control, as on the Apple silicon backlight nodes: brightness arrives with the
    // swap (BaldurBacklightNits), and WindowServer's sandbox allows brightness-nits only on AppleARMBacklight.
    return props.number("lMinProduct", table[0]) && props.number("lMidProduct", table[1]) &&
        props.number("lMaxProduct", table[2]) && props.number("lMinPanel", table[0]) &&
        props.number("lMidPanel", table[1]) && props.number("lMaxPanel", table[2]) &&
        props.commit("backlight-calibration-parameters") &&
        props.data("backlight-marketing-table", table, sizeof(table)) &&
        props.data("LmaxProduct", &table[2], sizeof(table[2])) &&
        props.data("EDRPotentialHeadroom", &headroom, sizeof(headroom)) &&
        props.scalar("LminProduct", (table[0] + 32768) >> 16) &&
        props.scalar("LmidProduct", (table[1] + 32768) >> 16) &&
        setProperty("backlight-control", true);
}

void BaldurBacklight::recordReadback(const Lamp::State readback[2], bool ok, unsigned code, bool on, uint64_t seq) {
    for (unsigned i = 0; i < 2; ++i) {
        setProperty(i == 0 ? "baldur-primary-code" : "baldur-secondary-code", uint64_t(readback[i].code), 32);
        setProperty(i == 0 ? "baldur-primary-control" : "baldur-secondary-control", uint64_t(readback[i].control), 32);
        setProperty(i == 0 ? "baldur-primary-sinks" : "baldur-secondary-sinks", uint64_t(readback[i].sinks), 32);
    }
    const bool done = ok && publish(on ? code : 0, false);
    if (!done) {
        IOLockLock(stateLock);
        const uint64_t errs = ++failures;
        IOLockUnlock(stateLock);
        setProperty("baldur-backlight-errors", errs, 64);
    }
    setProperty("baldur-backlight-applied", done);
    setProperty("baldur-backlight-request", seq, 64);
}

bool BaldurBacklight::baldurReadAw(Lamp::State &st, uint8_t &cfg4, uint8_t &cfg5, uint8_t &cfgD) {
    // Awinic AW99706A @ 0x76 on SM8850 QUP2 SE4 (TLMM GPIO 208 SDA / GPIO 209 SCL):
    //   0x04 = CFG4 (brightness MSB [3:0]), 0x05 = CFG5 (brightness LSB [7:0]), 0x0D = CFGD (bit 7 = enable, bits [6:3] = LED strings).
    const bool ok = lamps[0].read(0x04u, cfg4) && lamps[0].read(0x05u, cfg5) && lamps[0].read(0x0du, cfgD);
    lamps[0].finishBurst();
    if (!ok) return false;
    const unsigned code12 = (unsigned(cfg4 & 0x0fu) << 8) | unsigned(cfg5);
    st.code = code12 > baldurbacklight::kBaldurMaxCode12 ? baldurbacklight::kBaldurMaxCode12 : code12;
    st.control = (cfgD & 0x80u) ? 1u : 0u;
    st.sinks = cfgD;
    return true;
}

bool BaldurBacklight::baldurSyncNow(Lamp::State readback[2], bool *okOut) {
    IOLockLock(hwLock);
    bool lastOk = false;
    for (;;) {
        IOLockLock(stateLock);
        const bool ready = policy.ready;
        const unsigned code = policy.wantCode();
        const bool on = policy.wantOn();
        const uint64_t seq = policy.seq;
        IOLockUnlock(stateLock);
        if (!ready) {
            IOLockUnlock(hwLock);
            if (okOut) *okOut = false;
            return false;
        }
        bool done = false;
        uint8_t rb4 = 0, rb5 = 0, rbD = 0;
        for (unsigned attempt = 0; attempt <= 2u; ++attempt) {
            bool wrOk = false;
            if (!on || code == 0u) {
                wrOk = lamps[0].write(0x0du, 0x00u) && lamps[0].write(0x04u, 0x00u) && lamps[0].write(0x05u, 0x00u);
            } else {
                unsigned code12 = code;
                if (code12 < baldurbacklight::kBaldurMinCode12) code12 = baldurbacklight::kBaldurMinCode12;
                if (code12 > baldurbacklight::kBaldurMaxCode12) code12 = baldurbacklight::kBaldurMaxCode12;
                wrOk = lamps[0].write(0x04u, uint8_t((code12 >> 8) & 0x0fu)) &&
                       lamps[0].write(0x05u, uint8_t(code12 & 0xffu)) &&
                       lamps[0].write(0x0du, baldurOnCfgD);
            }
            lamps[0].finishBurst();
            if (wrOk && baldurReadAw(readback[0], rb4, rb5, rbD)) {
                readback[1] = readback[0];
                const bool expectOn = on && code != 0u;
                if (bool(rbD & 0x80u) == expectOn) {
                    done = true;
                    break;
                }
            }
        }
        char diag[160];
        snprintf(diag, sizeof(diag), "aw99706@0x76 ok=%u on=%u code=%u cfg4=%02x cfg5=%02x cfgd=%02x (onCfgD=%02x)",
                 unsigned(done), unsigned(on), code, unsigned(rb4), unsigned(rb5), unsigned(rbD), unsigned(baldurOnCfgD));
        setProperty("baldur-backlight-diag", diag);
        IOLockLock(stateLock);
        policy.appliedSeq = seq;
        IOLockUnlock(stateLock);
        recordReadback(readback, done, code, on, seq);
        lastOk = done;

        IOLockLock(stateLock);
        const bool rNext = policy.ready;
        const uint64_t seqNext = policy.seq;
        IOLockUnlock(stateLock);
        if (!rNext || seqNext == seq) break;
    }
    IOLockUnlock(hwLock);
    if (okOut) *okOut = lastOk;
    return lastOk;
}

bool BaldurBacklight::syncNow(Lamp::State readback[2], bool *okOut) {
    if (baldurMode) return baldurSyncNow(readback, okOut);
    IOLockLock(hwLock);
    LampArrayIo io{lamps};
    const bool ok = baldurbacklight::syncLamps(
        io, [&io](unsigned ms) { io.finishBurst(); IOSleep(ms); }, kSinks,
        [this](bool &r, unsigned &c, bool &o, uint64_t &s) {
            IOLockLock(stateLock);
            r = policy.ready;
            c = policy.wantCode();
            o = policy.wantOn();
            s = policy.seq;
            IOLockUnlock(stateLock);
        },
        [this](uint64_t seq, bool appliedOk, unsigned code, bool on, const Lamp::State rb[2]) {
            IOLockLock(stateLock);
            policy.appliedSeq = seq;
            IOLockUnlock(stateLock);
            recordReadback(rb, appliedOk, code, on, seq);
        },
        readback);
    IOLockUnlock(hwLock);
    if (okOut) *okOut = ok;
    return ok;
}

void BaldurBacklight::applyCall(thread_call_param_t arg, thread_call_param_t) {
    auto *self = static_cast<BaldurBacklight *>(arg);
    Lamp::State readback[2]{};
    (void)self->syncNow(readback);
}

void BaldurBacklight::publishAmbientState() {
    IOLockLock(stateLock);
    const bool isAuto = ambient.automatic;
    const bool isReq = ambient.requested();
    const bool isValid = ambient.haveTarget;
    const uint32_t lux = ambient.lux;
    const int32_t permille = ambient.haveTarget ? int32_t(ambient.permille) : -1;
    const int32_t trim = ambient.trimCode12;
    IOLockUnlock(stateLock);
    setProperty("baldur-backlight-auto", isAuto);
    setProperty("baldur-backlight-auto-requested", isReq);
    setProperty("baldur-backlight-ambient-valid", isValid);
    setProperty("baldur-backlight-ambient-lux", uint64_t(lux), 32);
    setProperty("baldur-backlight-ambient-permille", uint64_t(uint32_t(permille)), 32);
    setProperty("baldur-backlight-trim", uint64_t(uint32_t(trim)), 32);
}

IOReturn BaldurBacklight::handleAmbient(int32_t permille, uint32_t lux) {
    if (!baldurMode) return kIOReturnUnsupported;
    IOLockLock(stateLock);
    if (!policy.ready || !ambient.allowed) {
        IOLockUnlock(stateLock);
        return kIOReturnUnsupported;
    }
    if (ambient.onAmbientTarget(permille, lux)) {
        policy.target = ambient.code12();
        ++policy.seq;
        thread_call_enter(work);
    }
    IOLockUnlock(stateLock);
    publishAmbientState();
    return kIOReturnSuccess;
}

IOReturn BaldurBacklight::setProperties(OSObject *properties) {
    if (!baldurMode || !stateLock) return IOService::setProperties(properties);
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict) return kIOReturnBadArgument;
    OSObject *autoObj = dict->getObject("baldur-backlight-auto");
    if (!autoObj) return IOService::setProperties(properties);
    bool wantAuto = false;
    if (auto *b = OSDynamicCast(OSBoolean, autoObj)) {
        wantAuto = b->getValue();
    } else if (auto *n = OSDynamicCast(OSNumber, autoObj)) {
        wantAuto = n->unsigned32BitValue() != 0u;
    } else {
        return kIOReturnBadArgument;
    }
    IOLockLock(stateLock);
    if (!policy.ready || !ambient.allowed || !work) {
        IOLockUnlock(stateLock);
        return kIOReturnUnsupported;
    }
    if (ambient.setAutomatic(wantAuto)) {
        policy.target = ambient.code12();
        ++policy.seq;
        thread_call_enter(work);
    }
    IOLockUnlock(stateLock);
    publishAmbientState();
    return kIOReturnSuccess;
}

IOReturn BaldurBacklight::request(bool powerRequest, int64_t value, bool sync) {
    IOLockLock(stateLock);
    if (!policy.ready) { IOLockUnlock(stateLock); return kIOReturnNotReady; }
    if (powerRequest) policy.displayPower = value != 0;
    else if (value >= 0) {
        const uint32_t clamped = value > INT32_MAX ? INT32_MAX : uint32_t(value);
        policy.target = baldurMode
            ? baldurbacklight::baldurNitsToCode12(clamped, kPanel[kLastLevel].nits)
            : kPanel[nearest(clamped, false)].code;
        if (baldurMode && ambient.requested()) {
            ambient.onUserSlider(policy.target);
        }
    } else { IOLockUnlock(stateLock); return kIOReturnBadArgument; }
    ++policy.seq;
    if (!sync) thread_call_enter(work);
    IOLockUnlock(stateLock);
    if (!sync) return kIOReturnSuccess;
    Lamp::State readback[2]{};
    return syncNow(readback) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn BaldurBacklight::setPowerState(unsigned long powerStateOrdinal, IOService *) {
    const bool wake = powerStateOrdinal != 0;
    IOLockLock(stateLock);
    if (!policy.ready) { IOLockUnlock(stateLock); return kIOPMAckImplied; }
    policy.systemAwake = wake;
    ++policy.seq;
    const uint32_t sleepId = wake ? 0u : ++policy.sleepSeq;
    IOLockUnlock(stateLock);

    Lamp::State readback[2]{};
    bool ok = false;
    (void)syncNow(readback, &ok);
    if (!wake) {
        char line[160];
        baldurbacklight::formatSleepLine(line, sizeof(line), sleepId, ok, readback);
        IOLog("%s\n", line);
    }
    return kIOPMAckImplied;
}

IOReturn BaldurBacklight::handleStep(int32_t delta) {
    if (!delta) return kIOReturnSuccess;
    IOLockLock(stateLock);
    if (!policy.ready || !work) {
        IOLockUnlock(stateLock);
        return kIOReturnNotReady;
    }
    if (baldurMode) {
        constexpr int64_t kStepCode = int64_t((baldurbacklight::kBaldurMaxCode12 - baldurbacklight::kBaldurMinCode12) / 16u);
        int64_t next = int64_t(policy.target) + int64_t(delta) * kStepCode;
        if (next < int64_t(baldurbacklight::kBaldurMinCode12)) next = baldurbacklight::kBaldurMinCode12;
        if (next > int64_t(baldurbacklight::kBaldurMaxCode12)) next = baldurbacklight::kBaldurMaxCode12;
        policy.target = unsigned(next);
        if (ambient.requested()) ambient.onUserSlider(policy.target);
    } else {
        const unsigned stepIdx = (kLastLevel - kMinLevel) >= 16u ? ((kLastLevel - kMinLevel) / 16u) : 1u;
        unsigned curIdx = kMinLevel;
        for (unsigned i = kMinLevel; i <= kLastLevel; ++i) {
            if (kPanel[i].code >= policy.target) { curIdx = i; break; }
            curIdx = i;
        }
        int64_t nextIdx = int64_t(curIdx) + int64_t(delta) * int64_t(stepIdx);
        if (nextIdx < int64_t(kMinLevel)) nextIdx = kMinLevel;
        if (nextIdx > int64_t(kLastLevel)) nextIdx = kLastLevel;
        policy.target = kPanel[unsigned(nextIdx)].code;
    }
    ++policy.seq;
    thread_call_enter(work);
    IOLockUnlock(stateLock);
    return kIOReturnSuccess;
}

IOReturn BaldurBacklight::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) {
    if (name && name->isEqualTo("BaldurBacklightNits")) return request(false, int32_t(uintptr_t(p1)), false);
    if (name && name->isEqualTo("BaldurBacklightDisplay")) return request(true, uintptr_t(p1) != 0, p4 != nullptr);
    if (name && name->isEqualTo("BaldurBacklightStep")) return handleStep(int32_t(intptr_t(p1)));
    if (name && name->isEqualTo("BaldurBacklightAmbient")) {
        return handleAmbient(int32_t(intptr_t(p1)), uint32_t(uintptr_t(p3)));
    }
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

bool BaldurBacklight::start(IOService *provider) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("baldur-backlight", &enabled, sizeof(enabled)) || enabled != 2) return false;
    unsigned baldurArg = 0;
    baldurMode = (!PE_parse_boot_argn("baldur-backlight-aw", &baldurArg, sizeof(baldurArg)) || baldurArg != 0);
    if (!IOService::start(provider)) return false;
    stateLock = IOLockAlloc();
    hwLock = IOLockAlloc();
    work = thread_call_allocate_with_options(applyCall, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    if (baldurMode) {
        constexpr uint64_t kBaldurTlmm = 0x0f100000ULL;
        constexpr unsigned kBaldurSdaPin = 208u, kBaldurSclPin = 209u;
        constexpr uint8_t kAw99706Addr = 0x76u;
        Lamp::State s0{};
        uint8_t cfg4 = 0, cfg5 = 0, cfgD = 0;
        if (!stateLock || !hwLock || !work ||
            !lamps[0].acquireCustom(kBaldurTlmm, kBaldurSdaPin, kBaldurSclPin, kAw99706Addr) ||
            !baldurReadAw(s0, cfg4, cfg5, cfgD)) {
            IOLog("BaldurBacklight: baldur AW99706A probe failed (sda=%08x scl=%08x)\n",
                  lamps[0].sda.original, lamps[0].scl.original);
            shutdown();
            return false;
        }
        baldurOnCfgD = (cfgD & 0x80u) ? cfgD : 0xf8u;
        policy.target = s0.code >= baldurbacklight::kBaldurMinCode12 ? s0.code : baldurbacklight::kBaldurDefaultCode12;
        policy.displayPower = (cfgD & 0x80u) != 0u;
        policy.systemAwake = true;
        uint32_t autoArg = 0;
        (void)PE_parse_boot_argn("baldur-backlight-auto", &autoArg, sizeof(autoArg));
        ambient.configure(autoArg == 1u);
        if (!publish(policy.displayPower ? policy.target : 0, true)) {
            shutdown();
            return false;
        }
        publishAmbientState();
        Lamp::State rb[2] = {s0, s0};
        recordReadback(rb, true, policy.target, policy.displayPower, 0u);
        char diag[160];
        snprintf(diag, sizeof(diag), "aw99706@0x76 init on=%u code=%u cfg4=%02x cfg5=%02x cfgd=%02x sda=%08x scl=%08x",
                 unsigned(policy.displayPower), policy.target, unsigned(cfg4), unsigned(cfg5), unsigned(cfgD),
                 lamps[0].sda.original, lamps[0].scl.original);
        setProperty("baldur-backlight-diag", diag);
        IOLockLock(stateLock);
        policy.ready = true;
        IOLockUnlock(stateLock);

        static IOPMPowerState states[2] = {
            {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
            {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
        };
        PMinit();
        pmJoined = true;
        if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(provider, this);
        if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateTo(1);
        registerService();
        IOLog("BaldurBacklight: baldur AW99706A ready (%s)\n", diag);
        return true;
    }
    Lamp::State s[2]{};
    LampArrayIo io{lamps};
    if (!stateLock || !hwLock || !work || !lamps[0].acquire(0) || !lamps[1].acquire(1) ||
        !baldurbacklight::readLampState(io, 0, s[0]) || !baldurbacklight::readLampState(io, 1, s[1])) {
        shutdown();
        return false;
    }
    policy.target = s[0].code ? s[0].code : kPanel[kBootLevel].code;
    policy.displayPower = s[0].on();
    policy.systemAwake = true;
    Lamp::State rb[2]{};
    if (!baldurbacklight::applyLamps(io, [&io](unsigned ms) { io.finishBurst(); IOSleep(ms); }, policy.target, policy.displayPower, kSinks, rb) ||
        !publish(policy.displayPower ? policy.target : 0, true)) {
        shutdown();
        return false;
    }
    recordReadback(rb, true, policy.target, policy.displayPower, 0u);
    IOLockLock(stateLock);
    policy.ready = true;
    IOLockUnlock(stateLock);

    // Join IOKit's power tree so system sleep/shutdown waits for synchronous lamp-off + readback.
    static IOPMPowerState states[2] = {
        {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    PMinit();
    pmJoined = true;
    if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(provider, this);
    if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateTo(1);

    registerService();
    IOLog("BaldurBacklight: paired KTZ8868 ready, inherited code %u, display power %u\n",
          policy.target, unsigned(policy.displayPower));
    return true;
}

void BaldurBacklight::shutdown() {
    bool wasReady = false;
    if (stateLock) {
        IOLockLock(stateLock);
        wasReady = policy.ready;
        policy.systemAwake = false;
        ++policy.seq;
        IOLockUnlock(stateLock);
    }
    if (wasReady && hwLock) {
        Lamp::State rb[2]{};
        (void)syncNow(rb);
    }
    if (stateLock) {
        IOLockLock(stateLock);
        policy.ready = false;
        IOLockUnlock(stateLock);
    }
    if (work) {
        thread_call_cancel_wait(work);
        thread_call_free(work);
        work = nullptr;
    }
    if (pmJoined) {
        pmJoined = false;
        PMstop();
    }
    for (Lamp &lamp : lamps) lamp.close();
}
void BaldurBacklight::stop(IOService *provider) { shutdown(); IOService::stop(provider); }
void BaldurBacklight::free() {
    shutdown();
    if (stateLock) { IOLockFree(stateLock); stateLock = nullptr; }
    if (hwLock) { IOLockFree(hwLock); hwLock = nullptr; }
    IOService::free();
}
