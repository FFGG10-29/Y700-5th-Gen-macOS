// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal declarations shared across BaldurTouch (Nt36536) translation units.
#pragma once

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IONotifier.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include "../../../common/tlmm/Sm8750TlmmIrq.h"
#include "../../../common/privilege/CallerPrivilege.h"
#include <Sm8750DisplayFollow.h>
#include <BaldurTouchClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <sys/proc.h>
#include <libkern/crypto/sha2.h>
#include "BaldurBoard.h"
#include "BaldurTouchWake.h"
#include "TouchRotation.h"
#include "TouchScreenHid.h"
#include "TouchNative.h"
#include "TouchInject.h"
#include "StylusHid.h"

extern "C" void sm8750_cpu_input_boost(void);
extern "C" void sm8750_gpu_input_boost(void);

constexpr uint32_t kStylusVendorId = 0x1af4, kStylusProductId = 0x5055;

namespace baldurtouch_int {

struct Pin {
    IOMemoryMap *map;
    volatile uint32_t *regs;
    uint32_t control, output, intr;
    bool open(unsigned n, bool readOnly = false) {
        auto *mem = IODeviceMemory::withRange(baldur::tlmm + n * baldur::stride, baldur::stride);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache | (readOnly ? kIOMapReadOnly : 0)) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!map) return false;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        control = regs[0]; output = regs[1] & 2; intr = regs[2];
        return true;
    }
    void configure(unsigned drive, bool out) {
        regs[0] = (control & ~0x3ffu) | (drive << 6) | (unsigned(out) << 9) |
                  ((control & (1u << 11)) ? (1u << 12) : 0u);
    }
    void set(bool high) {
        regs[1] = high ? 2 : 0;
        __builtin_arm_dsb(0xf);
    }
    void setRaw(bool high) { regs[1] = high ? 2 : 0; }
    bool hasDirection(bool out) const {
        const uint32_t ctl = regs[0];
        return !(ctl & (0xfu << 2)) && bool(ctl & (1u << 9)) == out &&
               (!(ctl & (1u << 11)) || (ctl & (1u << 12)));
    }
    void log(unsigned n, const char *name) const {
        if (!map) {
            IOLog("BaldurTouch: %s GPIO%u unmapped\n", name, n);
            return;
        }
        const uint32_t ctl = regs[0], io = regs[1];
        IOLog("BaldurTouch: %s GPIO%u ctl=%08x (was %08x) mux=%u oe=%u io=%08x in=%u out=%u\n",
              name, n, ctl, control, (ctl >> 2) & 0xf, (ctl >> 9) & 1, io, io & 1, (io >> 1) & 1);
    }
};

uint64_t nowMs();
bool panelDisplayUuid(char *out, size_t size);
IOBufferMemoryDescriptor *loadImage();

}  // namespace baldurtouch_int

class BaldurStylusHID : public IOHIDDevice {
    OSDeclareDefaultStructors(BaldurStylusHID)
public:
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override;
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newProductString() const override { return OSString::withCString("NT36536 Active Pen"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kStylusVendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kStylusProductId, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x0d, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(2, 32); }
};

// Standard HID Digitizer / Touch Screen (TouchScreenHid.h) for macOS 27.3's direct-touch stack.
class BaldurTouchScreenHID : public IOHIDDevice {
    OSDeclareDefaultStructors(BaldurTouchScreenHID)
public:
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override;
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Lenovo"); }
    OSString *newProductString() const override { return OSString::withCString("NT36536 Touch Screen"); }
    OSString *newSerialNumberString() const override { return OSString::withCString("BaldurTouchScreen"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(baldurtouch::kScreenVendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(baldurtouch::kScreenProductId, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(baldurtouch::kScreenLocationId, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(baldurtouch::kPageDigitizer, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(baldurtouch::kUsageTouchScreen, 32); }
};

class BaldurVirtualKbdHID : public IOHIDDevice {
    OSDeclareDefaultStructors(BaldurVirtualKbdHID)
    IOLock *emitLock = nullptr;
    uint32_t sentCount = 0;
public:
    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;

    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override;
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
    IOReturn emitKeyState(uint8_t mods, const uint8_t keys[6]);
    OSString *newTransportString() const override { return OSString::withCString("USB"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Lenovo"); }
    OSString *newProductString() const override { return OSString::withCString("Baldur Virtual Keyboard"); }
    OSString *newSerialNumberString() const override { return OSString::withCString("BaldurVkbd0"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x0627u, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x0001u, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x454b4200u, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x01u, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x06u, 32); }
};

class BaldurVkbdCtrlHID : public IOHIDDevice {
    OSDeclareDefaultStructors(BaldurVkbdCtrlHID)
    BaldurVirtualKbdHID *targetKbd = nullptr;
    uint32_t rxCount = 0;
public:
    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;

    void setTargetKeyboard(BaldurVirtualKbdHID *kbd) { targetKbd = kbd; }
    bool start(IOService *provider) override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **d) const override;
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override;
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Lenovo"); }
    OSString *newProductString() const override { return OSString::withCString("Baldur Keyboard Control"); }
    OSString *newSerialNumberString() const override { return OSString::withCString("BaldurVkbdCtrl0"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x1af4u, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x4b42u, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x454b4201u, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0xFF00u, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x01u, 32); }
};

class BaldurTouchHID : public IOService {
    OSDeclareDefaultStructors(BaldurTouchHID)
    baldurtouch_int::Pin bus[4]{}, interrupt{};
    sm8750tlmm::Pin irqPin{};
    IOBufferMemoryDescriptor *firmware = nullptr;
    IONotifier *sleepNotifier = nullptr;
    void *pendingSleepRef = nullptr;
    volatile uint32_t stopping = 0, running = 0;
    volatile uint32_t displayDark = 0, systemAsleep = 0, baldurMuted = 0;
    volatile uint32_t panelAsleep = 0;   // NativeGopDisplay's request: the glass is about to sleep
    bool parked = false;                 // screenLock: the worker has answered it
    bool configured = false, wide = false, recoveryPending = false;
    uint8_t bootFwVer = 0;
    baldurtouch::TouchWakeMachine wakeState{};
    uint32_t publishedWakes = ~0u, publishedReloads = ~0u, publishedSkips = ~0u;
    bool publishedAsleep = false;
    static void irqThread(void *context, wait_result_t);
    static void displayPowerChanged(void *, int state);
    static IOReturn sleepWakeEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t);
    IOWorkLoop *pollLoop = nullptr;
    IOTimerEventSource *pollTimer = nullptr;
    bool pollAdded = false;
    bool shouldSleep() const {
        return __atomic_load_n(&displayDark, __ATOMIC_ACQUIRE) != 0 ||
               __atomic_load_n(&systemAsleep, __ATOMIC_ACQUIRE) != 0 ||
               __atomic_load_n(&panelAsleep, __ATOMIC_ACQUIRE) != 0;
    }
    bool irqHwArmed() const { return interrupt.regs && (interrupt.regs[2] & sm8750irq::tlmm::kCfgEnable) != 0; }
    void ackPendingSleep();
    void ackPanelSleep();
    IOReturn panelSleep(bool asleep);
    bool checkFirmwareAlive();
    bool reloadCascadeFirmware();
    uint32_t serviceStep();
    void waitWorker(volatile uint32_t *event, uint32_t seen, uint32_t waitMs);
    static void pollTick(OSObject *owner, IOTimerEventSource *timer);
    uint64_t edges = 0;
    uint32_t badChecksums = 0;
    PatRotation rotation{};
    bool contactsDown = false;
    BaldurStylusHID *pen = nullptr;
    BaldurVirtualKbdHID *vkbd = nullptr;
    BaldurVkbdCtrlHID *vkbdCtrl = nullptr;
    baldurtouch::stylus::NtPen penCodec{};
    uint32_t penWanted = 0;
    uint8_t penApplied = 0;
    bool penKnown = false;
    uint8_t penReport[10] = {1};
    uint32_t penAngle = 0;
    IOBufferMemoryDescriptor *screenReportBuf = nullptr, *penReportBuf = nullptr;
    uint64_t halfCycleTicks = 2;
    uint64_t spiReadCount = 0, spiReadTotalUs = 0;
    uint32_t spiReadMaxUs = 0;
    uint64_t penFrames = 0;
    uint32_t penReleases = 0, penIdFrames = 0, penBadChecksums = 0;
    uint64_t lastBoostAbs = 0;
    uint64_t boostMinGapAbs = 0;
    bool boostConfigInit = false;

    void triggerInputBoost() {
        if (!boostConfigInit) {
            uint32_t gapMs = 32u;
            (void)PE_parse_boot_argn("baldur-touch-boost-ms", &gapMs, sizeof(gapMs));
            if (gapMs > 500u) gapMs = 500u;
            if (gapMs > 0u) {
                nanoseconds_to_absolutetime(uint64_t(gapMs) * 1000000ULL, &boostMinGapAbs);
            } else {
                boostMinGapAbs = 0;
            }
            boostConfigInit = true;
        }
        if (boostMinGapAbs > 0) {
            const uint64_t now = mach_absolute_time();
            if (lastBoostAbs != 0 && (now - lastBoostAbs) < boostMinGapAbs) return;
            lastBoostAbs = now;
        }
        sm8750_cpu_input_boost();
        sm8750_gpu_input_boost();
    }

    // Native multi-touch screen (TouchScreenHid.h, TouchNative.h) and dev-only injection
    bool injectEnabled = false;
    static constexpr uint32_t injectPeriodMs = 8;
    BaldurTouchScreenHID *screen = nullptr;
    IONotifier *eventPublished = nullptr;
    IOLock *screenLock = nullptr;
    baldurtouch::NativeRouter nativeRouter{};
    volatile uint32_t nativeSent = 0, nativeErrors = 0, nativeDropped = 0;
    const char *volatile nativeDriver = "none";
    volatile int32_t nativeDispInt = -1, nativeBuiltIn = -1, nativeCollection = -1, nativeUuidOnService = -1;
    volatile uint32_t nativePage = 0, nativeUsage = 0;
    char nativeUuid[40]{};
    uint64_t nativeDeferredStartMs = 0, nativeDeferredTryMs = 0;

    // Dev-only touch frame injection (allocated dynamically when baldur-touch-inject=1).
    IOLock *injectLock = nullptr;
    baldurtouch::InjectScript *injectNext = nullptr, *injectPlay = nullptr;
    volatile uint32_t injectPending = 0;
    uint32_t injectPlayed = 0, injectRefused = 0;
    char injectStatus[160] = "none";

    bool applyPenScan() { return applyPenScan(uint8_t(__atomic_load_n(&penWanted, __ATOMIC_ACQUIRE))); }
    bool applyPenScan(uint8_t wanted) {
        if (!penKnown) __atomic_store_n(&penApplied, baldurtouch::stylus::kPenTypeOff, __ATOMIC_RELAXED);
        const uint8_t current = __atomic_load_n(&penApplied, __ATOMIC_RELAXED);
        if (current && current != wanted) releasePen();
        // Stock nvt_enable_pen_mode sends the target 0x7f sub-command directly in one transaction.
        const bool ok = baldurtouch::stylus::scanModeCommand(wanted,
            [&](uint16_t command) { word(0x130950, command, 2); },
            [&]() { uint8_t value; read(0x130950, &value, 1); return value; },
            [](unsigned ms) { IOSleep(ms); });
        penKnown = true;
        const uint8_t applied = ok ? wanted : current;
        if (ok) __atomic_store_n(&penApplied, applied, __ATOMIC_RELAXED);
        setProperty("BaldurPenType", uint64_t(applied), 32);
        setProperty("BaldurPenScanError", !ok);
        if (!applied) releasePen();
        return ok;
    }
    bool releasePen() {
        if (!penReport[1] && !penReport[6] && !penReport[7] && !penReport[8] && !penReport[9]) return false;
        penReport[1] = 0; penReport[6] = penReport[7] = penReport[8] = penReport[9] = 0;
        sendPen();
        return true;
    }
    void sendPen() {
        if (!pen) return;
        if (penReport[1]) { triggerInputBoost(); }
        if (penReportBuf) {
            memcpy(penReportBuf->getBytesNoCopy(), penReport, sizeof(penReport));
            pen->handleReport(penReportBuf);
            return;
        }
        auto *data = IOBufferMemoryDescriptor::withBytes(penReport, sizeof(penReport), kIODirectionNone);
        if (data) { pen->handleReport(data); data->release(); }
    }
    static bool eventServicePublished(void *target, void *, IOService *service, IONotifier *);
    bool publishNative();
    void nativeDeferred(uint64_t now);
    void deliverNative(const baldurtouch::NativeOut &o);
    void publishNativeProps();
    void processContacts(const baldurtouch::InjectPoint *pts, unsigned count);
    void cancelAllTouches();
    void playInject();
    void kickWorker() {
        if (irqPin.ok) sm8750irq::kick(&irqPin.s->gen[irqPin.slot]);
        else if (pollAdded && pollTimer && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE))
            pollTimer->setTimeoutMS(1);
    }
    IOReturn requestRotation(uint64_t degrees);
    // Mode 0: bound both clock phases independently via inline cntvct_el0 (+1 tick guarantees >= halfCycleNs).
    static constexpr unsigned halfCycleNs = (500000000u + baldur::spiMaxHz - 1) / baldur::spiMaxHz;
    static inline uint64_t readCntvct() {
        uint64_t v;
        __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(v));
        return v;
    }
    void waitHalfCycle() const {
        __builtin_arm_dsb(0xf);
        const uint64_t start = readCntvct();
        while (readCntvct() - start < halfCycleTicks) {}
    }
    void begin() { bus[baldur::cs - baldur::miso].set(false); IODelay(2); }
    void end() { waitHalfCycle(); bus[baldur::cs - baldur::miso].set(true); IODelay(2); }

    // Physical input samples during the trim address byte, including idle CS.
    // Each bit corresponds to MISO, MOSI, CLK or CS in ascending pin order.
    unsigned seenHigh = 0, seenLow = 0, mismatched = 0;
    void sampleBus(unsigned expectedOutputs) {
        unsigned levels = 0;
        for (unsigned n = 0; n < 4; ++n) levels |= (bus[n].regs[1] & 1u) << n;
        seenHigh |= levels;
        seenLow |= ~levels & 0xf;
        mismatched |= (levels ^ expectedOutputs) & 0xe;
    }
    template<bool trace = false> uint8_t byte(uint8_t tx) {
        uint8_t rx = 0;
        for (unsigned i = 0; i < 8; ++i) {
            bus[baldur::mosi - baldur::miso].setRaw((tx & 0x80) != 0);
            waitHalfCycle();
            if (trace) sampleBus((tx & 0x80) ? 2 : 0);
            bus[baldur::clk - baldur::miso].setRaw(true);
            waitHalfCycle();
            if (trace) sampleBus((tx & 0x80) ? 6 : 4);
            rx = (rx << 1) | (bus[0].regs[1] & 1);
            bus[baldur::clk - baldur::miso].setRaw(false);
            tx <<= 1;
        }
        return rx;
    }
    void selectPage(uint32_t address) {
        begin(); byte(0xff); byte(address >> 15); byte(address >> 7); end();
    }
    void write(uint32_t addr, const uint8_t *data, unsigned size) {
        selectPage(addr);
        begin(); byte(0x80 | (addr & 0x7f));
        for (unsigned n = 0; n < size; ++n) byte(data[n]);
        end();
    }
    void word(uint32_t addr, uint32_t value, unsigned size = 1) {
        uint8_t data[4];
        for (unsigned i = 0; i < size; ++i) data[i] = value >> (8 * i);
        write(addr, data, size);
    }
    void read(uint32_t addr, uint8_t *data, unsigned size) {
        selectPage(addr);
        begin(); byte(addr & 0x7f); byte(0);
        for (unsigned n = 0; n < size; ++n) data[n] = byte(0);
        end();
    }
    static bool readFailed(const char *stage, const uint8_t *data, size_t length) {
        char hex[3 * 38 + 1]{};
        size_t used = 0;
        for (size_t n = 0; n < length && used + 3 < sizeof(hex); ++n)
            used += snprintf(hex + used, sizeof(hex) - used, "%02x ", data[n]);
        IOLog("BaldurTouch: %s failed, raw RX %s\n", stage, hex);
        return false;
    }
    void dumpPins() const {
        constexpr const char *names[] = {"MISO", "MOSI", "CLK", "CS"};
        for (unsigned n = 0; n < 4; ++n) bus[n].log(baldur::miso + n, names[n]);
        interrupt.log(baldur::irq, "IRQ");
        baldurtouch_int::Pin reset{};
        reset.open(baldur::panelReset, true);
        reset.log(baldur::panelReset, "panel RESET_N");
        OSSafeReleaseNULL(reset.map);
    }
    bool download(const uint8_t *image);
    bool report();
    void releaseBus();

public:
    void nativeStatus(char *out, size_t size);
    void injectStatusLine(char *out, size_t size);
    int injectWrite(const char *text, unsigned len);
    IOReturn setProperties(OSObject *properties) override;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2,
                                  void *p3, void *p4) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

namespace baldurtouch_int {

extern BaldurTouchHID *volatile gTouch;
void registerTouchSysctls(BaldurTouchHID *t, bool inject);
void unregisterTouchSysctls();

}  // namespace baldurtouch_int
