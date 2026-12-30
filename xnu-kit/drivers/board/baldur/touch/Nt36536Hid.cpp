// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID integration derived from BaldurTouch, copyright 2026 Leo Zhang and macOS-DroidVM contributors.
// Child HID devices (stylus, native touchscreen, zero-TCC virtual keyboard), native touch routing, injection, and sysctls.
#include "Nt36536Internal.h"

using namespace baldur;
using namespace baldurtouch;
using namespace baldurtouch_int;

namespace {

// Zero-TCC virtual 6KRO USB HID keyboard for baldur-osk floating virtual keyboard.
// Split into TWO HID devices (matching OPPO Pad Mini's zero-TCC architecture):
//   1. BaldurVirtualKbdHID (0x0627:0x0001, UsagePage 0x01 / Usage 0x06):
//      Pure standard 6KRO Boot Keyboard (Report ID 1). Never opened by userspace.
//      VID 0x0627 PID 0x0001 avoids macOS Keyboard Setup Assistant popups.
//   2. BaldurVkbdCtrlHID (0x1af4:0x4b42, UsagePage 0xFF00 / Usage 0x01):
//      Vendor-defined control HID with Feature Report ID 7: [7, mods, k0..k5].
//      Because UsagePage 0xFF00 is NOT a Keyboard, macOS allows non-root LaunchAgents
//      to call IOHIDDeviceOpen + IOHIDDeviceSetReport with ZERO Input Monitoring TCC!
constexpr uint8_t kBaldurVkbdDesc[] = {
    0x05, 0x01,       // Usage Page (Generic Desktop)
    0x09, 0x06,       // Usage (Keyboard)
    0xA1, 0x01,       // Collection (Application)
    0x85, 0x01,       //   Report ID (1) - Standard 6KRO Input
    0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,       //   Usage Minimum (Left Control)
    0x29, 0xE7,       //   Usage Maximum (Right GUI)
    0x15, 0x00,       //   Logical Minimum (0)
    0x25, 0x01,       //   Logical Maximum (1)
    0x75, 0x01,       //   Report Size (1)
    0x95, 0x08,       //   Report Count (8)
    0x81, 0x02,       //   Input (Data, Variable, Absolute)
    0x95, 0x01,       //   Report Count (1)
    0x75, 0x08,       //   Report Size (8)
    0x81, 0x01,       //   Input (Constant)
    0x95, 0x05,       //   Report Count (5)
    0x75, 0x01,       //   Report Size (1)
    0x05, 0x08,       //   Usage Page (LEDs)
    0x19, 0x01,       //   Usage Minimum (Num Lock)
    0x29, 0x05,       //   Usage Maximum (Kana)
    0x91, 0x02,       //   Output (Data, Variable, Absolute) - LEDs
    0x95, 0x01,       //   Report Count (1)
    0x75, 0x03,       //   Report Size (3)
    0x91, 0x01,       //   Output (Constant) - LED padding
    0x95, 0x06,       //   Report Count (6)
    0x75, 0x08,       //   Report Size (8)
    0x15, 0x00,       //   Logical Minimum (0)
    0x26, 0xFF, 0x00, //   Logical Maximum (255)
    0x05, 0x07,       //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,       //   Usage Minimum (0)
    0x2A, 0xFF, 0x00, //   Usage Maximum (255)
    0x81, 0x00,       //   Input (Data, Array)
    0xC0              // End Collection
};

constexpr uint8_t kBaldurVkbdCtrlDesc[] = {
    0x06, 0x00, 0xFF, // Usage Page (Vendor Defined 0xFF00)
    0x09, 0x01,       // Usage (1)
    0xA1, 0x01,       // Collection (Application)
    0x85, 0x07,       //   Report ID (7) - Zero-TCC Keyboard Inject
    0x09, 0x02,       //   Usage (2)
    0x15, 0x00,       //   Logical Minimum (0)
    0x26, 0xFF, 0x00, //   Logical Maximum (255)
    0x75, 0x08,       //   Report Size (8)
    0x95, 0x07,       //   Report Count (7) - mods + 6 keys
    0xB1, 0x02,       //   Feature (Data, Variable, Absolute)
    0xC0              // End Collection
};

struct sysctl_oid gOidTouchNative{}, gOidTouchInject{};
bool gRegisteredNative = false, gRegisteredInject = false;

int sysctlTouchNative(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    BaldurTouchHID *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
    if (!t) return ENOENT;
    char line[768];
    t->nativeStatus(line, sizeof(line));
    return SYSCTL_OUT(req, line, strlen(line) + 1);
}

int sysctlTouchInject(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    BaldurTouchHID *t = __atomic_load_n(&gTouch, __ATOMIC_ACQUIRE);
    if (!t) return ENOENT;
    char line[320];
    t->injectStatusLine(line, sizeof(line));
    int e = SYSCTL_OUT(req, line, strlen(line) + 1);
    if (e || !req->newptr) return e;
    const size_t len = req->newlen;
    if (!len || len >= kInjectMaxText) return EINVAL;
    char *text = static_cast<char *>(IOMallocZeroData(kInjectMaxText));
    if (!text) return ENOMEM;
    e = SYSCTL_IN(req, text, len);
    if (!e) e = t->injectWrite(text, unsigned(len));
    IOFreeData(text, kInjectMaxText);
    return e;
}

void registerOid(struct sysctl_oid &oid, const char *name, int kind,
                 int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *), const char *descr) {
    oid = {};
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = kind;
    oid.oid_name = name;
    oid.oid_handler = handler;
    oid.oid_fmt = "A";
    oid.oid_descr = descr;
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}

}  // namespace

namespace baldurtouch_int {

BaldurTouchHID *volatile gTouch = nullptr;

bool panelDisplayUuid(char *out, size_t size) {
    bool found = false;
    OSDictionary *match = IOService::serviceMatching("NativeGopDisplay");
    if (!match) return false;
    if (OSIterator *it = IOService::getMatchingServices(match)) {
        while (OSObject *o = it->getNextObject()) {
            IOService *svc = OSDynamicCast(IOService, o);
            if (!svc) continue;
            const OSString *u = OSDynamicCast(OSString, svc->getProperty("IOMFBUUID"));
            if (u && screenUuidValid(u->getCStringNoCopy())) {
                strlcpy(out, u->getCStringNoCopy(), size);
                found = true;
                break;
            }
        }
        it->release();
    }
    match->release();
    return found;
}

void registerTouchSysctls(BaldurTouchHID *t, bool inject) {
    __atomic_store_n(&gTouch, t, __ATOMIC_RELEASE);
    if (!gRegisteredNative) {
        registerOid(gOidTouchNative, "baldur_touch_native",
                    int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchNative,
                    "BaldurTouch native touch screen status");
        gRegisteredNative = true;
    }
    if (inject && !gRegisteredInject) {
        registerOid(gOidTouchInject, "baldur_touch_inject",
                    int(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlTouchInject,
                    "DEV ONLY (baldur-touch-inject=1): root writes a keyframe touch script");
        gRegisteredInject = true;
    }
}

void unregisterTouchSysctls() {
    __atomic_store_n(&gTouch, nullptr, __ATOMIC_RELEASE);
    if (gRegisteredInject) { sysctl_unregister_oid(&gOidTouchInject); gRegisteredInject = false; }
    if (gRegisteredNative) { sysctl_unregister_oid(&gOidTouchNative); gRegisteredNative = false; }
}

}  // namespace baldurtouch_int

OSDefineMetaClassAndStructors(BaldurStylusHID, IOHIDDevice)

IOReturn BaldurStylusHID::newReportDescriptor(IOMemoryDescriptor **d) const {
    const auto &desc = baldurtouch::stylus::kPenDescriptor;
    *d = IOBufferMemoryDescriptor::withBytes(desc.bytes, desc.length, kIODirectionNone);
    return *d ? kIOReturnSuccess : kIOReturnNoMemory;
}

OSDefineMetaClassAndStructors(BaldurTouchScreenHID, IOHIDDevice)

IOReturn BaldurTouchScreenHID::newReportDescriptor(IOMemoryDescriptor **d) const {
    *d = IOBufferMemoryDescriptor::withBytes(kScreenDescriptor.bytes,
                 kScreenDescriptor.length, kIODirectionNone);
    return *d ? kIOReturnSuccess : kIOReturnNoMemory;
}

OSDefineMetaClassAndStructors(BaldurVirtualKbdHID, IOHIDDevice)

bool BaldurVirtualKbdHID::start(IOService *provider) {
    emitLock = IOLockAlloc();
    if (!emitLock) return false;
    setProperty("HIDDefaultBehavior", kOSBooleanTrue);
    setProperty("CountryCode", static_cast<unsigned long long>(0), 32);
    return IOHIDDevice::start(provider);
}

void BaldurVirtualKbdHID::stop(IOService *provider) {
    IOHIDDevice::stop(provider);
    if (emitLock) { IOLockFree(emitLock); emitLock = nullptr; }
}

IOReturn BaldurVirtualKbdHID::newReportDescriptor(IOMemoryDescriptor **d) const {
    *d = IOBufferMemoryDescriptor::withBytes(kBaldurVkbdDesc, sizeof(kBaldurVkbdDesc), kIODirectionNone);
    return *d ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn BaldurVirtualKbdHID::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) {
    (void)options;
    return (report && reportType == kIOHIDReportTypeOutput) ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn BaldurVirtualKbdHID::emitKeyState(uint8_t mods, const uint8_t keys[6]) {
    if (!emitLock) return kIOReturnNotReady;
    uint8_t buf[9] = { 1u, mods, 0u, keys[0], keys[1], keys[2], keys[3], keys[4], keys[5] };
    IOBufferMemoryDescriptor *rep = IOBufferMemoryDescriptor::withBytes(buf, sizeof(buf), kIODirectionNone);
    if (!rep) return kIOReturnNoMemory;
    IOLockLock(emitLock);
    IOReturn rc = handleReport(rep, kIOHIDReportTypeInput, 0);
    uint32_t n = ++sentCount;
    IOLockUnlock(emitLock);
    rep->release();
    if (n <= 12 || rc != kIOReturnSuccess) {
        IOLog("BaldurVkbd: emit #%u mods=0x%02x k0=0x%02x rc=0x%x\n", n, mods, keys[0], rc);
    }
    return rc;
}

OSDefineMetaClassAndStructors(BaldurVkbdCtrlHID, IOHIDDevice)

bool BaldurVkbdCtrlHID::start(IOService *provider) {
    setProperty("HIDDefaultBehavior", kOSBooleanTrue);
    return IOHIDDevice::start(provider);
}

IOReturn BaldurVkbdCtrlHID::newReportDescriptor(IOMemoryDescriptor **d) const {
    *d = IOBufferMemoryDescriptor::withBytes(kBaldurVkbdCtrlDesc, sizeof(kBaldurVkbdCtrlDesc), kIODirectionNone);
    return *d ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn BaldurVkbdCtrlHID::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) {
    if (reportType == kIOHIDReportTypeFeature && (options & 0xffu) == 7u && report && targetKbd) {
        uint8_t raw[8]{};
        IOByteCount len = report->getLength();
        if (len > sizeof(raw)) len = sizeof(raw);
        report->readBytes(0, raw, len);
        const uint8_t *payload = (len >= 8 && raw[0] == 7u) ? (raw + 1) : raw;
        const size_t avail = (len >= 8 && raw[0] == 7u) ? (len - 1) : len;
        uint8_t mods = avail >= 1 ? payload[0] : 0u;
        uint8_t keys[6]{};
        for (size_t i = 0; i < 6; ++i) keys[i] = (avail > 1 + i) ? payload[1 + i] : 0u;
        uint32_t n = __atomic_add_fetch(&rxCount, 1u, __ATOMIC_RELAXED);
        if (n <= 12) {
            IOLog("BaldurVkbdCtrl: setReport #%u len=%u mods=0x%02x k0=0x%02x\n", n, unsigned(len), mods, keys[0]);
        }
        return targetKbd->emitKeyState(mods, keys);
    }
    IOLog("BaldurVkbdCtrl: ignored setReport type=%u opt=0x%x\n", unsigned(reportType), unsigned(options));
    return kIOReturnUnsupported;
}

void BaldurTouchHID::publishNativeProps() {
    char uuid[40]{};
    bool published = false;
    if (screenLock) {
        IOLockLock(screenLock);
        strlcpy(uuid, nativeUuid, sizeof(uuid));
        published = screen != nullptr;
        IOLockUnlock(screenLock);
    }
    setProperty("BaldurTouchNativePublished", published);
    setProperty("BaldurTouchNativeDriver", nativeDriver);
    setProperty("BaldurTouchNativeDisplayUUID", uuid[0] ? uuid : "none");
    setProperty("BaldurTouchNativeUUIDOnService", uint64_t(nativeUuidOnService >= 0 ? nativeUuidOnService : 0), 32);
    setProperty("BaldurTouchNativeDisplayIntegrated", nativeDispInt == 1);
    setProperty("BaldurTouchNativeBuiltIn", nativeBuiltIn == 1);
    setProperty("BaldurTouchNativeCollectionDispatch", nativeCollection == 1);
    setProperty("BaldurTouchNativeReports", uint64_t(nativeRouter.reports), 64);
    setProperty("BaldurTouchNativeSent", uint64_t(__atomic_load_n(&nativeSent, __ATOMIC_RELAXED)), 64);
    setProperty("BaldurTouchNativeErrors", uint64_t(__atomic_load_n(&nativeErrors, __ATOMIC_RELAXED)), 64);
    setProperty("BaldurTouchNativeDowns", uint64_t(nativeRouter.downs), 64);
    setProperty("BaldurTouchNativeUps", uint64_t(nativeRouter.ups), 64);
    setProperty("BaldurTouchNativeCancels", uint64_t(nativeRouter.cancels), 64);
    setProperty("BaldurTouchNativePalms", uint64_t(nativeRouter.palms), 64);
    setProperty("BaldurTouchNativeMaxFingers", uint64_t(nativeRouter.maxFingers), 64);
    setProperty("BaldurTouchInjectEnabled", injectEnabled);
    if (injectEnabled) {
        setProperty("BaldurTouchInjectPlayed", uint64_t(injectPlayed), 64);
        setProperty("BaldurTouchInjectRefused", uint64_t(injectRefused), 64);
        setProperty("BaldurTouchInjectStatus", injectStatus);
    }
}

bool BaldurTouchHID::eventServicePublished(void *target, void *, IOService *service, IONotifier *) {
    auto *self = static_cast<BaldurTouchHID *>(target);
    for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider()) {
        if (OSDynamicCast(BaldurTouchScreenHID, provider)) {
            auto flag = [service](const char *key) {
                const OSObject *o = service->getProperty(key);
                return o == kOSBooleanTrue ? 1 : o == kOSBooleanFalse ? 0 : -1;
            };
            self->nativeDriver = service->getMetaClass()->getClassName();
            self->nativeDispInt = flag("DisplayIntegrated");
            self->nativeBuiltIn = flag("Built-In");
            const OSDictionary *dig = OSDynamicCast(OSDictionary, service->getProperty("Digitizer"));
            const OSObject *cd = dig ? dig->getObject("collectionDispatch") : nullptr;
            self->nativeCollection = cd == kOSBooleanTrue ? 1 : cd == kOSBooleanFalse ? 0 : -1;
            const OSNumber *pg = OSDynamicCast(OSNumber, service->getProperty("PrimaryUsagePage"));
            const OSNumber *us = OSDynamicCast(OSNumber, service->getProperty("PrimaryUsage"));
            self->nativePage = pg ? pg->unsigned32BitValue() : 0;
            self->nativeUsage = us ? us->unsigned32BitValue() : 0;
            // Attach displayUUID to the event service in first-publish, before WindowServer/BackBoard reads it.
            const char *loggedUuid = "none";
            if (OSString *uuid = OSDynamicCast(OSString, provider->getProperty("displayUUID"))) {
                service->setProperty("displayUUID", uuid);
                if (OSDynamicCast(OSString, service->getProperty("displayUUID"))) {
                    self->nativeUuidOnService = 1;
                    loggedUuid = uuid->getCStringNoCopy();
                } else {
                    self->nativeUuidOnService = 0;
                }
            } else {
                self->nativeUuidOnService = 0;
            }
            self->publishNativeProps();
            IOLog("BaldurTouch: native event service %s: DisplayIntegrated=%d Built-In=%d collectionDispatch=%d "
                  "usage=%#x/%#x displayUUID=%s\n",
                  self->nativeDriver, self->nativeDispInt, self->nativeBuiltIn, self->nativeCollection,
                  self->nativePage, self->nativeUsage, loggedUuid);
            break;
        }
    }
    return true;
}

bool BaldurTouchHID::publishNative() {
    char uuid[40]{};
    IOLockLock(screenLock);
    strlcpy(uuid, nativeUuid, sizeof(uuid));
    IOLockUnlock(screenLock);

    auto *s = new BaldurTouchScreenHID;
    if (!s || !s->init()) {
        OSSafeReleaseNULL(s);
        IOLog("BaldurTouch: native screen init failed\n");
        return false;
    }
    s->setProperty("Built-In", true);
    s->setProperty("DisplayIntegrated", true);
    s->setProperty("DigitizerCollectionDispatch", true);
    if (uuid[0]) s->setProperty("displayUUID", uuid);
    if (!s->attach(this)) {
        OSSafeReleaseNULL(s);
        IOLog("BaldurTouch: native screen attach failed\n");
        return false;
    }
    if (!s->start(this)) {
        s->detach(this);
        OSSafeReleaseNULL(s);
        IOLog("BaldurTouch: native screen start failed\n");
        return false;
    }
    s->registerService();
    nativeReset(nativeRouter);
    IOLockLock(screenLock);
    screen = s;
    IOLockUnlock(screenLock);
    publishNativeProps();
    IOLog("BaldurTouch: native touch screen published (%u-byte descriptor, displayUUID=%s)\n",
          kScreenDescriptor.length, uuid[0] ? uuid : "none");
    return true;
}

void BaldurTouchHID::nativeDeferred(uint64_t now) {
    if (now - nativeDeferredTryMs < 500) return;
    nativeDeferredTryMs = now;
    char uuid[40]{};
    if (panelDisplayUuid(uuid, sizeof(uuid))) {
        IOLockLock(screenLock);
        strlcpy(nativeUuid, uuid, sizeof(uuid));
        IOLockUnlock(screenLock);
        IOLog("BaldurTouch: native displayUUID found after %llu ms\n",
              (unsigned long long)(now - nativeDeferredStartMs));
    } else if (now - nativeDeferredStartMs < 60000) {
        return;
    } else {
        IOLog("BaldurTouch: no NativeGopDisplay IOMFBUUID after 60 s; publishing native touch screen without displayUUID\n");
    }
    nativeDeferredStartMs = 0;
    publishNative();
}

void BaldurTouchHID::nativeStatus(char *out, size_t size) {
    char uuid[40]{};
    bool published = false;
    if (screenLock) {
        IOLockLock(screenLock);
        strlcpy(uuid, nativeUuid, sizeof(uuid));
        published = screen != nullptr;
        IOLockUnlock(screenLock);
    }
    snprintf(out, size,
             "published=%u driver=%s dispint=%d builtin=%d collection=%d usage=%#x/%#x "
             "uuid=%s uuidservice=%d deferred=%u reports=%u sent=%u errors=%u dropped=%u "
             "downs=%u ups=%u cancels=%u palms=%u full=%u maxfingers=%u "
             "phase=%u wakes=%u reloads=%u skips=%u drained=%u "
             "irqlive=%u irqarmed=%u irqlatched=%u gpiolvl=%u intrcfg=%#x edges=%llu badcsum=%u "
             "pentype=%u penframes=%llu penrel=%u penf0=%u penbad=%u",
             published ? 1u : 0u, nativeDriver, nativeDispInt, nativeBuiltIn, nativeCollection,
             nativePage, nativeUsage, uuid[0] ? uuid : "none", nativeUuidOnService,
             nativeDeferredStartMs ? 1u : 0u, nativeRouter.reports,
             __atomic_load_n(&nativeSent, __ATOMIC_RELAXED), __atomic_load_n(&nativeErrors, __ATOMIC_RELAXED),
             __atomic_load_n(&nativeDropped, __ATOMIC_RELAXED), nativeRouter.downs, nativeRouter.ups,
             nativeRouter.cancels, nativeRouter.palms, nativeRouter.full, nativeRouter.maxFingers,
             unsigned(wakeState.phase), wakeState.wakes, wakeState.reloads,
             wakeState.aliveSkips, wakeState.drainedFrames,
             irqPin.live() ? 1u : 0u, irqHwArmed() ? 1u : 0u,
             (irqPin.ok && irqPin.latched()) ? 1u : 0u,
             interrupt.regs ? (interrupt.regs[1] & 1u) : 0u,
             interrupt.regs ? interrupt.regs[2] : 0u,
             (unsigned long long)edges, badChecksums,
             unsigned(__atomic_load_n(&penApplied, __ATOMIC_RELAXED)),
             (unsigned long long)__atomic_load_n(&penFrames, __ATOMIC_RELAXED),
             __atomic_load_n(&penReleases, __ATOMIC_RELAXED),
             __atomic_load_n(&penIdFrames, __ATOMIC_RELAXED),
             __atomic_load_n(&penBadChecksums, __ATOMIC_RELAXED));
}

void BaldurTouchHID::injectStatusLine(char *out, size_t size) {
    snprintf(out, size, "inject=%u period_ms=%u played=%u refused=%u last=\"%s\"",
             injectEnabled ? 1u : 0u, injectPeriodMs, injectPlayed, injectRefused, injectStatus);
}

int BaldurTouchHID::injectWrite(const char *text, unsigned len) {
    if (!injectEnabled || !injectLock || !injectNext || !irqPin.ok) return ENOTSUP;
    IOLockLock(injectLock);
    const unsigned err = injectParse(text, len, baldurtouchboard::panel_width, baldurtouchboard::panel_height, *injectNext);
    if (!err) __atomic_store_n(&injectPending, 1u, __ATOMIC_RELEASE);
    const unsigned segments = injectNext->count, ms = injectNext->totalMs;
    IOLockUnlock(injectLock);
    if (err) {
        snprintf(injectStatus, sizeof(injectStatus), "parse error at char %u", err);
        return EINVAL;
    }
    IOLog("BaldurTouch: inject queued %u segments (%u ms)\n", segments, ms);
    kickWorker();
    return 0;
}

void BaldurTouchHID::deliverNative(const NativeOut &o) {
    for (unsigned i = 0; i < o.count; ++i) {
        IOBufferMemoryDescriptor *owned = nullptr;
        IOBufferMemoryDescriptor *report = screenReportBuf;
        if (report) {
            memcpy(report->getBytesNoCopy(), o.report[i], kScreenReportBytes);
        } else {
            report = owned = IOBufferMemoryDescriptor::withBytes(o.report[i], kScreenReportBytes, kIODirectionNone);
        }
        BaldurTouchScreenHID *target = nullptr;
        if (screenLock) {
            IOLockLock(screenLock);
            target = screen;
            if (target) target->retain();
            IOLockUnlock(screenLock);
        }
        const IOReturn rc = !report ? kIOReturnNoMemory : target ? target->handleReport(report) : kIOReturnOffline;
        if (target) target->release();
        OSSafeReleaseNULL(owned);
        if (rc == kIOReturnOffline) {
            __atomic_add_fetch(&nativeDropped, 1u, __ATOMIC_RELAXED);
            continue;
        }
        __atomic_add_fetch(&nativeSent, 1u, __ATOMIC_RELAXED);
        if (rc != kIOReturnSuccess && __atomic_add_fetch(&nativeErrors, 1u, __ATOMIC_RELAXED) <= 5)
            IOLog("BaldurTouch: native handleReport %#x\n", rc);
    }
    if (o.noteCount) publishNativeProps();
}

void BaldurTouchHID::cancelAllTouches() {
    contactsDown = false;
    if (!screen) return;
    NativeOut no;
    nativeCancel(nativeRouter, no);
    deliverNative(no);
}

void BaldurTouchHID::processContacts(const InjectPoint *pts, unsigned count) {
    if (__atomic_load_n(&baldurMuted, __ATOMIC_ACQUIRE)) return;
    unsigned mask = 0;
    NativeContact nc[10];
    unsigned outCount = 0;
    for (unsigned i = 0; i < count && outCount < 10; ++i) {
        const unsigned id = pts[i].id;
        if (!id || id > 10 || (mask & (1u << (id - 1)))) continue;
        mask |= 1u << (id - 1);
        nc[outCount++] = NativeContact{uint8_t(id), pts[i].palm, pts[i].px, pts[i].py};
    }
    contactsDown = outCount != 0;
    if (outCount) { triggerInputBoost(); }
    if (!screen) return;
    NativeOut no;
    nativeUpdate(nativeRouter, nc, outCount, width, height, no);
    deliverNative(no);
}

void BaldurTouchHID::playInject() {
    IOLockLock(injectLock);
    *injectPlay = *injectNext;
    __atomic_store_n(&injectPending, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(injectLock);

    const char *why = (shouldSleep() || wakeState.asleep()) ? "display asleep"
                    : (recoveryPending || wakeState.reloading()) ? "firmware recovery pending"
                    : wakeState.phase != baldurtouch::WakePhase::Active ? "touch wake state not active"
                    : (irqPin.live() && !irqHwArmed()) ? "touch GPIO162 interrupt not armed"
                    : !screen ? "native touch screen not published"
                    : contactsDown ? "a finger is on the panel"
                    : !nativeIdle(nativeRouter) ? "a touch is active" : nullptr;
    if (why) {
        ++injectRefused;
        snprintf(injectStatus, sizeof(injectStatus), "refused %u: %s", injectRefused, why);
        publishNativeProps();
        IOLog("BaldurTouch: inject %s\n", injectStatus);
        return;
    }

    const InjectScript &sc = *injectPlay;
    const uint32_t downsBefore = nativeRouter.downs, upsBefore = nativeRouter.ups;
    const uint32_t cancelsBefore = nativeRouter.cancels;
    const uint32_t sentBefore = __atomic_load_n(&nativeSent, __ATOMIC_RELAXED);
    const uint64_t t0 = nowMs();
    uint32_t frames = 0;
    InjectPoint pts[kInjectMaxContacts], first[kInjectMaxContacts];
    unsigned firstCount = 0;
    uint64_t moveAbs = 0;
    for (uint32_t t = 0;; t += injectPeriodMs) {
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) break;
        if (t > sc.totalMs) t = sc.totalMs;
        const unsigned n = injectAt(sc, t, pts);
        if (!frames) {
            firstCount = n;
            memcpy(first, pts, sizeof(InjectPoint) * n);
        } else if (!moveAbs && n && n == firstCount) {
            for (unsigned j = 0; j < n; ++j)
                if (pts[j].px != first[j].px || pts[j].py != first[j].py) { moveAbs = mach_absolute_time(); break; }
        }
        processContacts(pts, n);
        ++frames;
        if (t >= sc.totalMs) break;
        // Pace synthetic keyframes to script timestamps (lenzhang/UniXNU-xiaomipad8pro@ba3f4c8).
        const uint64_t due = t0 + t + injectPeriodMs, cur = nowMs();
        if (due > cur) IOSleep(uint32_t(due - cur));
    }
    // Ensure every injected finger lifts cleanly after the final segment (lenzhang/UniXNU-xiaomipad8pro@ba3f4c8).
    for (unsigned k = 0; k < 4 && (contactsDown || !nativeIdle(nativeRouter)); ++k) {
        if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) break;
        IOSleep(injectPeriodMs);
        processContacts(nullptr, 0);
        ++frames;
    }
    ++injectPlayed;
    // move_abs: mach_absolute_time() just before the first frame whose contacts moved from the script's first frame went to HID
    // (0: nothing moved), the start of a touch-to-display latency sample (userland/bench touchlat).
    snprintf(injectStatus, sizeof(injectStatus),
             "played %u: %u frames in %llu ms; reports=%u downs=%u ups=%u cancels=%u move_abs=%llu",
             injectPlayed, frames, (unsigned long long)(nowMs() - t0),
             __atomic_load_n(&nativeSent, __ATOMIC_RELAXED) - sentBefore,
             nativeRouter.downs - downsBefore, nativeRouter.ups - upsBefore, nativeRouter.cancels - cancelsBefore,
             (unsigned long long)moveAbs);
    publishNativeProps();
    IOLog("BaldurTouch: inject %s\n", injectStatus);
}
