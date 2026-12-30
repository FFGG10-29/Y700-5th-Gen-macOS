// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID integration derived from BaldurTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
// Origin: lenzhang/UniXNU-xiaomipad8pro@ba3f4c833e93e47a319d8a6668f6b2baf06d4311 (native touch screen and injection).
// Register sequence references drivers/input/touchscreen/nt36536 (linux-sm8750
// 658c139dd9f3f51acd019545febb65f7a7956be2) and the XN242 cascade SRAM layout in
// linux0922/UniXNU-baldur@5d1f305549cb2c5376f583e08a628546efca064b.
#include "Nt36536Internal.h"

using namespace baldur;
using namespace baldurtouch;
using namespace baldurtouch_int;

static_assert(baldur::width == baldurtouchboard::panel_width && baldur::height == baldurtouchboard::panel_height,
              "NT36536 sensor axes must match board.toml panel active size");

namespace baldurtouch_int {

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

}  // namespace baldurtouch_int

namespace {

sm8750display::Follow gDisplay;

uint32_t bootArgU32(const char *name, uint32_t fallback) {
    uint32_t value = fallback;
    return PE_parse_boot_argn(name, &value, sizeof(value)) ? value : fallback;
}

}  // namespace

OSDefineMetaClassAndStructors(BaldurTouchHID, IOService)

IOReturn BaldurTouchHID::requestRotation(uint64_t degrees) {
    if (degrees > 270 || !pat_valid(degrees)) return kIOReturnBadArgument;
    lockForArbitration();
    bool published = setProperty(PAT_PROPERTY, degrees, 32);
    if (published) pat_request(&rotation, degrees);
    unlockForArbitration();
    return published ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn BaldurTouchHID::setProperties(OSObject *properties) {
    auto *dict = OSDynamicCast(OSDictionary, properties);
    if (dict && dict->getObject("BaldurPenType")) {
        auto *type = OSDynamicCast(OSNumber, dict->getObject("BaldurPenType"));
        if (!type || dict->getCount() != 1) return kIOReturnBadArgument;
        const uint64_t v = type->unsigned64BitValue();
        if (v > baldurtouch::stylus::kPenTypeMax) return kIOReturnBadArgument;
        if (callerPrivilege(current_task()) == CallerPrivilege::None) return kIOReturnNotPrivileged;
        __atomic_store_n(&penWanted, uint32_t(v), __ATOMIC_RELEASE);
        kickWorker();
        return kIOReturnSuccess;
    }
    auto *value = dict ? dict->getObject(PAT_PROPERTY) : nullptr;
    if (!value) return IOService::setProperties(properties);
    auto *number = OSDynamicCast(OSNumber, value);
    if (!number || dict->getCount() != 1) return kIOReturnBadArgument;
    if (callerPrivilege(current_task()) == CallerPrivilege::None) return kIOReturnNotPrivileged;
    return requestRotation(number->unsigned64BitValue());
}

IOReturn BaldurTouchHID::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2,
                                             void *p3, void *p4) {
    if (name && name->isEqualTo(PAT_FUNCTION)) return requestRotation(reinterpret_cast<uintptr_t>(p1));
    if (name && name->isEqualTo(baldurtouch::kFunctionPanel)) return panelSleep(p1 == nullptr);
    if (name && name->isEqualTo("BaldurTouchMute")) {
        const uint32_t m = reinterpret_cast<uintptr_t>(p1) != 0 ? 1u : 0u;
        __atomic_store_n(&baldurMuted, m, __ATOMIC_RELEASE);
        if (m) cancelAllTouches();
        setProperty("baldur-touch-muted", m != 0);
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

void BaldurTouchHID::displayPowerChanged(void *, int state) {
    const uint32_t dark = state == sm8750display::kOff ? 1u : 0u;
    BaldurTouchHID *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
    if (!t || __atomic_load_n(&t->stopping, __ATOMIC_ACQUIRE)) return;
    if (__atomic_exchange_n(&t->displayDark, dark, __ATOMIC_ACQ_REL) != dark)
        t->kickWorker();
}

IOReturn BaldurTouchHID::sleepWakeEntry(void *target, void *, UInt32 type, IOService *, void *argument, vm_size_t) {
    auto *self = static_cast<BaldurTouchHID *>(target);
    auto *note = static_cast<IOPowerStateChangeNotification *>(argument);
    if (__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE)) return kIOReturnSuccess;
    switch (type) {
    case kIOMessageSystemWillSleep:
        __atomic_store_n(&self->systemAsleep, 1u, __ATOMIC_RELEASE);
        if ((self->irqPin.ok || self->pollAdded) && self->screenLock && note && note->powerRef) {
            IOLockLock(self->screenLock);
            void *stale = self->pendingSleepRef;
            self->pendingSleepRef = note->powerRef;
            IOLockUnlock(self->screenLock);
            if (stale) acknowledgeSleepWakeNotification(stale);
            // BaldurPump.cpp kSleepAckUs: allow up to 5 s for the worker to park SPI before s2idle.
            note->returnValue = 5000000;
        }
        self->kickWorker();
        break;
    case kIOMessageSystemWillNotSleep:
    case kIOMessageSystemHasPoweredOn:
        __atomic_store_n(&self->systemAsleep, 0u, __ATOMIC_RELEASE);
        self->kickWorker();
        break;
    default:
        break;
    }
    return kIOReturnSuccess;
}

void BaldurTouchHID::ackPendingSleep() {
    if (!screenLock) return;
    IOLockLock(screenLock);
    void *ref = pendingSleepRef;
    pendingSleepRef = nullptr;
    IOLockUnlock(screenLock);
    if (ref) acknowledgeSleepWakeNotification(ref);
}

// The worker's side of panelSleep: the last word on the bus is the vendor's "deep sleep" host command.
void BaldurTouchHID::ackPanelSleep() {
    if (!screenLock || !__atomic_load_n(&panelAsleep, __ATOMIC_ACQUIRE)) return;
    IOLockLock(screenLock);
    const bool first = !parked;
    IOLockUnlock(screenLock);
    if (!first) return;
    word(0x130950, 0x11);
    IOLockLock(screenLock);
    parked = true;
    IOLockWakeup(screenLock, &parked, false);
    IOLockUnlock(screenLock);
}

// The glass and this controller are one chip: nothing may be on its bus while the glass goes to sleep and starts from its reset. The
// firmware is gone after that, and TouchWakeMachine loads it again as after every display sleep.
IOReturn BaldurTouchHID::panelSleep(bool asleep) {
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || !screenLock || !(irqPin.ok || pollAdded)) return kIOReturnNotReady;
    if (!asleep) {
        __atomic_store_n(&panelAsleep, 0u, __ATOMIC_RELEASE);
        kickWorker();
        return kIOReturnSuccess;
    }
    AbsoluteTime deadline;
    clock_interval_to_deadline(baldurtouch::kPanelParkMs, kMillisecondScale, &deadline);
    IOLockLock(screenLock);
    parked = false;
    __atomic_store_n(&panelAsleep, 1u, __ATOMIC_RELEASE);
    IOLockUnlock(screenLock);
    kickWorker();
    IOLockLock(screenLock);
    int result = THREAD_AWAKENED;
    while (!parked && result != THREAD_TIMED_OUT) result = IOLockSleepDeadline(screenLock, &parked, deadline, THREAD_UNINT);
    const bool done = parked;
    IOLockUnlock(screenLock);
    if (done) return kIOReturnSuccess;
    __atomic_store_n(&panelAsleep, 0u, __ATOMIC_RELEASE);
    kickWorker();
    return kIOReturnTimeout;
}

// Both execution paths serialize SPI transfers on their sole worker through TouchWakeMachine.
uint32_t BaldurTouchHID::serviceStep() {
    struct Ops {
        BaldurTouchHID *self;
        void onSleep() {
            if (self->irqPin.ok) self->irqPin.mask();
            self->releasePen();
            self->cancelAllTouches();
            self->ackPanelSleep();
            self->ackPendingSleep();
        }
        void syncPenAndUuid() {
            if (self->nativeDeferredStartMs) self->nativeDeferred(nowMs());
            uint32_t want = __atomic_load_n(&self->penWanted, __ATOMIC_ACQUIRE);
            const uint8_t applied = __atomic_load_n(&self->penApplied, __ATOMIC_RELAXED);
            if (!self->penKnown || want != applied) {
                if (!self->applyPenScan(uint8_t(want))) {
                    const uint32_t current = __atomic_load_n(&self->penApplied, __ATOMIC_RELAXED);
                    __atomic_compare_exchange_n(&self->penWanted, &want, current, false,
                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
                }
            }
        }
        bool checkFirmwareAlive() { return self->checkFirmwareAlive(); }
        bool reloadFirmware() { return self->reloadCascadeFirmware(); }
        bool irqLatched() { return self->irqPin.latched(); }
        void maskAndClearIrq() {
            self->irqPin.mask();
            self->irqPin.clear();
        }
        void armIrq() {
            if (self->irqPin.live()) self->irqPin.arm();
        }
        bool readFrame() {
            ++self->edges;
            return self->report();
        }
    } ops{this};

    if (recoveryPending) wakeState.requestRecovery();
    const uint32_t waitMs = wakeState.step(ops, shouldSleep(), irqPin.live(), nativeDeferredStartMs != 0);
    recoveryPending = wakeState.forceReload;
    const bool asleepNow = wakeState.asleep();
    if (asleepNow != publishedAsleep || wakeState.wakes != publishedWakes ||
        wakeState.reloads != publishedReloads || wakeState.aliveSkips != publishedSkips) {
        publishedAsleep = asleepNow;
        publishedWakes = wakeState.wakes;
        publishedReloads = wakeState.reloads;
        publishedSkips = wakeState.aliveSkips;
        setProperty("TouchDisplayAsleep", asleepNow);
        setProperty("TouchWakeCount", uint64_t(wakeState.wakes), 32);
        setProperty("TouchWakeReloads", uint64_t(wakeState.reloads), 32);
        setProperty("TouchWakeAliveSkips", uint64_t(wakeState.aliveSkips), 32);
        setProperty("TouchIrqLive", irqPin.live());
        setProperty("TouchIrqArmed", irqHwArmed());
    }
    return waitMs;
}

void BaldurTouchHID::pollTick(OSObject *owner, IOTimerEventSource *timer) {
    auto *dev = static_cast<BaldurTouchHID *>(owner);
    if (__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE)) return;
    const uint32_t waitMs = dev->serviceStep();
    if (!__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE) && !dev->shouldSleep()) {
        const uint32_t nextMs = dev->wakeState.forceReload ? waitMs : baldurtouch::kDrainYieldMs;
        timer->setTimeoutMS(nextMs ? nextMs : baldurtouch::kDrainYieldMs);
    }
}

void BaldurTouchHID::waitWorker(volatile uint32_t *event, uint32_t seen, uint32_t waitMs) {
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) ||
        sm8750irq::generation(event) != seen ||
        (!shouldSleep() && irqHwArmed() && irqPin.latched()) ||
        (injectEnabled && __atomic_load_n(&injectPending, __ATOMIC_ACQUIRE)))
        return;
    const uint32_t clampedMs = waitMs ? waitMs : 1u;
    // Sm8750Irq.h waitFor: 1/8 leeway on intervals >= 20 ms for kernel timer coalescing.
    const uint32_t leewayMs = clampedMs >= baldurtouch::kFallbackPollMs ? clampedMs / 8u : 0u;
    uint64_t waitAbs = 0, leewayAbs = 0;
    nanoseconds_to_absolutetime(uint64_t(clampedMs) * 1000000ULL, &waitAbs);
    nanoseconds_to_absolutetime(uint64_t(leewayMs) * 1000000ULL, &leewayAbs);
    assert_wait_deadline_with_leeway(reinterpret_cast<event_t>(const_cast<uint32_t *>(event)), THREAD_UNINT,
                                     leewayMs ? TIMEOUT_URGENCY_SYS_NORMAL | TIMEOUT_URGENCY_LEEWAY
                                              : TIMEOUT_URGENCY_SYS_NORMAL,
                                     mach_absolute_time() + waitAbs, leewayAbs);
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) ||
        sm8750irq::generation(event) != seen ||
        (!shouldSleep() && irqHwArmed() && irqPin.latched()) ||
        (injectEnabled && __atomic_load_n(&injectPending, __ATOMIC_ACQUIRE))) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
}

// The shared primary handler masks GPIO162; this thread owns all SPI transfers.
void BaldurTouchHID::irqThread(void *context, wait_result_t) {
    auto *dev = static_cast<BaldurTouchHID *>(context);
    auto *event = &dev->irqPin.s->gen[dev->irqPin.slot];
    while (!__atomic_load_n(&dev->stopping, __ATOMIC_ACQUIRE)) {
        const uint32_t seen = sm8750irq::generation(event);
        const uint32_t waitMs = dev->serviceStep();
        if (dev->injectEnabled && __atomic_load_n(&dev->injectPending, __ATOMIC_ACQUIRE)) {
            dev->playInject();
            continue;
        }
        dev->waitWorker(event, seen, waitMs);
    }
    dev->irqPin.mask();
    dev->ackPendingSleep();
    __atomic_store_n(&dev->running, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void BaldurTouchHID::releaseBus() {
    unregisterTouchSysctls();
    __atomic_store_n(&stopping, 1u, __ATOMIC_RELEASE);
    if (sleepNotifier) {
        sleepNotifier->remove();
        sleepNotifier = nullptr;
    }
    if (pollAdded) {
        pollTimer->cancelTimeout();
        pollLoop->removeEventSource(pollTimer);
        pollAdded = false;
    }
    OSSafeReleaseNULL(pollTimer);
    OSSafeReleaseNULL(pollLoop);
    if (irqPin.ok) {
        sm8750irq::kick(&irqPin.s->gen[irqPin.slot]);
        while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) IOSleep(1);
        irqPin.mask();
        // The shared dispatcher retains its slot storage for the life of the kernel.
        __atomic_store_n(&irqPin.s->gpio1[irqPin.slot], 0u, __ATOMIC_RELEASE);
        irqPin.ok = false;
    }
    ackPendingSleep();
    OSSafeReleaseNULL(firmware);
    if (eventPublished) { eventPublished->remove(); eventPublished = nullptr; }
    if (screen) {
        cancelAllTouches();
        IOLockLock(screenLock);
        BaldurTouchScreenHID *old = screen;
        screen = nullptr;
        IOLockUnlock(screenLock);
        if (old) { old->terminate(kIOServiceSynchronous); old->release(); }
    }
    OSSafeReleaseNULL(screenReportBuf);
    OSSafeReleaseNULL(penReportBuf);
    if (screenLock) { IOLockFree(screenLock); screenLock = nullptr; }
    if (injectLock) { IOLockFree(injectLock); injectLock = nullptr; }
    if (injectNext) { IOFreeData(injectNext, sizeof(InjectScript)); injectNext = nullptr; }
    if (injectPlay) { IOFreeData(injectPlay, sizeof(InjectScript)); injectPlay = nullptr; }
    if (vkbd) { vkbd->terminate(kIOServiceSynchronous); vkbd->release(); vkbd = nullptr; }
    if (pen) { releasePen(); pen->terminate(kIOServiceSynchronous); pen->release(); pen = nullptr; }
    if (configured) {
        interrupt.regs[2] = interrupt.intr;
        interrupt.regs[0] = interrupt.control;
        for (auto &pin : bus) { pin.regs[2] = pin.intr; pin.regs[1] = pin.output; pin.regs[0] = pin.control; }
        configured = false;
    }
    OSSafeReleaseNULL(interrupt.map);
    for (auto &pin : bus) OSSafeReleaseNULL(pin.map);
}

bool BaldurTouchHID::start(IOService *provider) {
    if (bootArgU32("baldur-skip-legacy", 0) && !bootArgU32("baldur-touch", 0)) return false;
    injectEnabled = bootArgU32("baldur-touch-inject", 0) != 0;
    uint64_t cntfrq = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    halfCycleTicks = cntfrq ? (cntfrq * halfCycleNs + 999999999ULL) / 1000000000ULL + 1 : 2;
    screenReportBuf = IOBufferMemoryDescriptor::withCapacity(kScreenReportBytes, kIODirectionNone);
    if (screenReportBuf) screenReportBuf->setLength(kScreenReportBytes);
    penReportBuf = IOBufferMemoryDescriptor::withCapacity(sizeof(penReport), kIODirectionNone);
    if (penReportBuf) penReportBuf->setLength(sizeof(penReport));

    firmware = loadImage();
    if (!firmware) { IOLog("BaldurTouch: missing or invalid %s\n", firmwarePath); return false; }
    bool ready = interrupt.open(irq);
    for (unsigned i = 0; ready && i < 4; ++i) ready = bus[i].open(miso + i);
    if (ready) {
        configured = true;
        // Claim the GPIO mux as inputs, preload CS inactive first, then enable outputs.
        for (unsigned i = 0; i < 4; ++i) {
            bus[i].configure(i % 2 ? 1 : 2, false);
            // GPIO48..51 carry SPI, never an interrupt in this driver.
            bus[i].regs[2] = bus[i].intr & ~0x81u;
        }
        __builtin_arm_dsb(0xf);
        bus[cs - miso].set(true); bus[clk - miso].set(false); bus[mosi - miso].set(false);
        bus[cs - miso].configure(1, true);
        bus[clk - miso].configure(2, true);
        bus[mosi - miso].configure(1, true);
        interrupt.configure(0, false);
        __builtin_arm_dsb(0xf);
        ready = interrupt.hasDirection(false);
        for (unsigned i = 0; i < 4; ++i) ready &= bus[i].hasDirection(i != 0);
        if (ready) ready = download(static_cast<const uint8_t *>(firmware->getBytesNoCopy()));
        else IOLog("BaldurTouch: GPIO mux/direction readback failed\n");
    }
    if (!ready) { dumpPins(); releaseBus(); IOLog("BaldurTouch: controller startup failed\n"); return false; }
    interrupt.regs[2] = (interrupt.intr & ~0x1fu) | 0x16;
    interrupt.regs[3] = 0;
    nativeReset(nativeRouter);
    setProperty(PAT_PROPERTY, 0ULL, 32);
    setProperty("Built-In", true);
    if (!IOService::start(provider)) { releaseBus(); return false; }
    pen = new BaldurStylusHID;
    if (!pen || !pen->init()) { OSSafeReleaseNULL(pen); releaseBus(); IOService::stop(provider); return false; }
    if (!pen->attach(this)) { OSSafeReleaseNULL(pen); releaseBus(); IOService::stop(provider); return false; }
    if (!pen->start(this)) { pen->detach(this); OSSafeReleaseNULL(pen); releaseBus(); IOService::stop(provider); return false; }
    pen->registerService();

    vkbd = new BaldurVirtualKbdHID;
    if (vkbd && vkbd->init() && vkbd->attach(this)) {
        if (vkbd->start(this)) {
            vkbd->registerService();
            vkbdCtrl = new BaldurVkbdCtrlHID;
            if (vkbdCtrl && vkbdCtrl->init() && vkbdCtrl->attach(this)) {
                vkbdCtrl->setTargetKeyboard(vkbd);
                if (vkbdCtrl->start(this)) {
                    vkbdCtrl->registerService();
                    IOLog("BaldurTouch: virtual keyboard (0x0627:0x0001) + Vendor 0xFF00 ctrl (0x1af4:0x4b42) published\n");
                } else {
                    vkbdCtrl->detach(this);
                    OSSafeReleaseNULL(vkbdCtrl);
                }
            } else {
                OSSafeReleaseNULL(vkbdCtrl);
            }
        } else {
            vkbd->detach(this);
            OSSafeReleaseNULL(vkbd);
        }
    } else {
        OSSafeReleaseNULL(vkbd);
    }

    screenLock = IOLockAlloc();
    if (!screenLock) { releaseBus(); IOService::stop(provider); return false; }
    if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
        eventPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching,
                                                            eventServicePublished, this, nullptr);
        matching->release();
    }
    if (panelDisplayUuid(nativeUuid, sizeof(nativeUuid))) {
        publishNative();
    } else {
        nativeDeferredStartMs = nowMs();
        nativeDeferredTryMs = nativeDeferredStartMs;
        publishNativeProps();
        IOLog("BaldurTouch: waiting for NativeGopDisplay IOMFBUUID before publishing native touch screen\n");
    }

    if (injectEnabled) {
        injectLock = IOLockAlloc();
        injectNext = static_cast<InjectScript *>(IOMallocZeroData(sizeof(InjectScript)));
        injectPlay = static_cast<InjectScript *>(IOMallocZeroData(sizeof(InjectScript)));
        if (!injectLock || !injectNext || !injectPlay) {
            injectEnabled = false;
            IOLog("BaldurTouch: dev injection allocation failed\n");
        }
    }

    char why[160]{};
    const bool irqOk = irqPin.open("BaldurTouch", irq, reinterpret_cast<uintptr_t>(interrupt.regs),
                                   sm8750irq::tlmm::Trigger::rising, why, sizeof why, false);
    IOLog("BaldurTouch: IRQ GPIO%u open=%u live=%u cfg=%#x lvl=%u (%s)\n",
          irq, irqOk ? 1u : 0u, irqPin.live() ? 1u : 0u,
          interrupt.regs ? interrupt.regs[2] : 0u,
          interrupt.regs ? (interrupt.regs[1] & 1u) : 0u,
          irqOk ? "rising" : why);
    registerTouchSysctls(this, irqOk && injectEnabled);
    gDisplay.start(&BaldurTouchHID::displayPowerChanged, nullptr);
    __atomic_store_n(&displayDark, gDisplay.dark() ? 1u : 0u, __ATOMIC_RELEASE);
    sleepNotifier = registerSleepWakeInterest(&BaldurTouchHID::sleepWakeEntry, this);
    if (!irqOk) {
        IOLog("BaldurTouch: IRQ setup failed: %s; falling back to 2 ms polling\n", why);
        // open() leaves the pin masked with raw-status latching enabled.
        pollLoop = IOWorkLoop::workLoop();
        pollTimer = IOTimerEventSource::timerEventSource(this, pollTick);
        pollAdded = pollLoop && pollTimer && pollLoop->addEventSource(pollTimer) == kIOReturnSuccess;
        if (!pollAdded) {
            IOLog("BaldurTouch: polling worker setup failed\n");
            releaseBus(); IOService::stop(provider); return false;
        }
        pollTimer->setTimeoutMS(baldurtouch::kDrainYieldMs);
        registerService();
        return true;
    }
    thread_t worker = nullptr;
    running = 1;
    if (kernel_thread_start(irqThread, this, &worker) != KERN_SUCCESS) {
        running = 0;
        releaseBus(); IOService::stop(provider); return false;
    }
    thread_deallocate(worker);
    registerService();
    return true;
}

void BaldurTouchHID::stop(IOService *provider) {
    releaseBus();
    IOService::stop(provider);
}
