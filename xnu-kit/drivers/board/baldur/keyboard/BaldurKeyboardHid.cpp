// SPDX-License-Identifier: GPL-2.0-only
// BaldurCoverHID child devices, HID input/touch delivery, property counters, and dev simulation/injection sysctls.
#include "BaldurKeyboardInternal.h"

namespace baldurkbd_int {

using baldurmt::surface;

BaldurCoverHID *devices[2];
volatile int32_t attachSim = -1;

namespace {

struct sysctl_oid gOidAttachSim{}, gOidInject{};
bool gAttachSimRegistered = false;
struct InjectFrame { uint8_t cmd, data[8]; };
IOLock *gInjectLock = nullptr;
InjectFrame gInjectRing[8]{};
unsigned gInjectHead = 0, gInjectTail = 0, gInjected = 0;
uint8_t gInjectKeys[9]{}, gInjectMedia[5]{};
volatile bool gHidOnline = false;

int sysctlAttachSim(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t value = __atomic_load_n(&attachSim, __ATOMIC_ACQUIRE);
    int err = sysctl_handle_int(nullptr, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value < -1 || value > 1) return EINVAL;
    __atomic_store_n(&attachSim, value, __ATOMIC_RELEASE);
    balduruart::notify();
    return 0;
}

int sysctlKeyboardInject(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!gInjectLock) return ENODEV;
    unsigned injected = 0;
    uint8_t k[9], m[5];
    IOLockLock(gInjectLock);
    injected = gInjected;
    memcpy(k, gInjectKeys, sizeof(k));
    memcpy(m, gInjectMedia, sizeof(m));
    IOLockUnlock(gInjectLock);
    const bool online = __atomic_load_n(&gHidOnline, __ATOMIC_ACQUIRE);
    char out[96];
    snprintf(out, sizeof(out),
             "online=%u injected=%u keys=%02x%02x%02x%02x%02x%02x%02x%02x%02x media=%02x%02x%02x%02x%02x",
             unsigned(online), injected,
             k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8],
             m[0], m[1], m[2], m[3], m[4]);
    int err = SYSCTL_OUT(req, out, strlen(out) + 1);
    if (err || !req->newptr) return err;
    if (!online) return ENODEV;
    if (req->newlen == 0 || req->newlen > 64) return EINVAL;
    char buf[65]{};
    err = SYSCTL_IN(req, buf, req->newlen);
    if (err) return err;
    size_t len = req->newlen;
    while (len && buf[len - 1] == '\0') --len;
    InjectFrame item{};
    if (!baldurwire::parseInjectReport(buf, len, item.cmd, item.data)) return EINVAL;
    IOLockLock(gInjectLock);
    if (gInjectTail - gInjectHead >= 8) { IOLockUnlock(gInjectLock); return EAGAIN; }
    gInjectRing[gInjectTail++ % 8] = item;
    IOLockUnlock(gInjectLock);
    balduruart::notify();
    return 0;
}

// Publish the output generation and its bit together, including concurrent HID callers.
uint64_t requestedCaps;

void ledOutput(unsigned value) {
    uint64_t old = capsRequest(), next;
    do { next = ((old >> 1) + 1) * 2 + ((value >> 1) & 1); }
    while (!__atomic_compare_exchange_n(&requestedCaps, &old, next, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
    balduruart::notify();
}

void publishCoverAttached(bool attached) {
    session.owner->setProperty("CoverConnected", attached ? kOSBooleanTrue : kOSBooleanFalse);
    session.owner->setProperty("baldur-keyboard-attached", attached ? kOSBooleanTrue : kOSBooleanFalse);
    session.owner->messageClients(kIOMessageServicePropertyChange, const_cast<char *>("baldur-keyboard-attached"));
}

void deliverKey(const uint8_t *data, unsigned length) {
    if (!devices[0]) return;
    sm8750_cpu_input_boost();
    sm8750_gpu_input_boost();
    auto *r = IOBufferMemoryDescriptor::withBytes(data, length, kIODirectionNone);
    if (r && devices[0]->handleReport(r) == kIOReturnSuccess) ++session.reports;
    else ++session.failedReports;
    if (r) r->release();
}

}  // namespace

void registerAttachSimSysctl() {
    if (gAttachSimRegistered) return;
    gOidAttachSim = {};
    gOidAttachSim.oid_parent = &sysctl__machdep_children;
    gOidAttachSim.oid_number = OID_AUTO;
    gOidAttachSim.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gOidAttachSim.oid_name = "baldur_keyboard_attach_sim";
    gOidAttachSim.oid_handler = sysctlAttachSim;
    gOidAttachSim.oid_fmt = "I";
    gOidAttachSim.oid_descr = "DEV ONLY (baldur-keyboard-sim=1): cover attach override (-1 hardware, 0 detached, 1 attached)";
    gOidAttachSim.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gOidAttachSim);
    gInjectLock = IOLockAlloc();
    if (gInjectLock) {
        gOidInject = {};
        gOidInject.oid_parent = &sysctl__machdep_children;
        gOidInject.oid_number = OID_AUTO;
        gOidInject.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gOidInject.oid_name = "baldur_keyboard_inject";
        gOidInject.oid_handler = sysctlKeyboardInject;
        gOidInject.oid_fmt = "A";
        gOidInject.oid_descr = "DEV ONLY (baldur-keyboard-sim=1): inject raw cover report hex (<cmd> <bytes>)";
        gOidInject.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gOidInject);
    }
    gAttachSimRegistered = true;
}

uint64_t capsRequest() { return __atomic_load_n(&requestedCaps, __ATOMIC_ACQUIRE); }

void phase(const char *name) {
    session.owner->setProperty("CoverPhase", name);
}

void setCoverAttached(bool attached) {
    if (session.attach.setHardware(attached)) publishCoverAttached(session.attach.published);
}

void syncAttachSim() {
    const int sim = __atomic_load_n(&attachSim, __ATOMIC_ACQUIRE);
    if (sim == session.attach.overrideState) return;
    session.attach.setOverride(sim);
    if (sim >= 0) session.owner->setProperty("CoverAttachSim", uint64_t(sim), 32);
    else session.owner->removeProperty("CoverAttachSim");
    if (session.attach.consumeChange()) publishCoverAttached(session.attach.published);
}

void count(const char *name, uint64_t v) { session.owner->setProperty(name, v, 64); }

void counts() {
    balduruart::publishDma(session.owner);
    count("CoverPowerCycles", session.powerCycles); count("RxBytes", session.rxBytes); count("ValidFrames", session.frames); count("CrcErrors", session.parser.crcErrors);
    count("TXAttempts", session.txAttempts); count("TXCompleted", session.txCompleted);
    count("HostAddressFrames", session.hostFrames); count("UnmatchedHostFrames", session.unmatchedHost);
    count("RemoteVersionFrames", session.versionFrames); count("RemoteAwakeFrames", session.awakeFrames);
    count("RemoteGeneralFrames", session.generalFrames); count("RemotePassthroughFrames", session.passthroughFrames);
    count("RemoteOtherFrames", session.otherFrames);
    count("BadTrailers", session.parser.badTail); count("SyncPackets", session.syncs); count("Heartbeats", session.heartbeats);
    count("ControlTXFailures", session.controlTxFailures); count("ControlEchoTimeouts", session.controlEchoTimeouts);
    count("ControlReplyTimeouts", session.controlReplyTimeouts);
    count("CommandEchoes", session.echoes); count("CommandReplies", session.replies); count("KeyboardReports", session.keyPackets);
    count("TouchpadHeaders", session.parser.touchHeaders);
    count("RxJunkBytes", session.parser.junk);
    if (session.parser.junk) {
        uint8_t tail[16]; const unsigned kept = session.parser.junk < 16 ? session.parser.junk : 16;
        for (unsigned i = 0; i < kept; ++i) tail[i] = session.parser.junkTail[(session.parser.junk - kept + i) % 16];
        session.owner->setProperty("RxJunkTail", tail, kept);
    }
    auto state = [&](const char *name, int v) { if (v >= 0) count(name, unsigned(v)); else session.owner->removeProperty(name); };
    state("CoverTouchpadDisabled", session.touchpadState); state("CoverTouchpadDisabledAtSync", session.touchpadAtSync);
    count("CoverTouchpadStateChanges", session.touchpadChanges); count("CoverTouchpadStatusReports", session.touchpadReports);
    session.owner->setProperty("UserDisabledTouchpad", session.touchpadPolicy.userDisabled ? kOSBooleanTrue : kOSBooleanFalse);
    count("CoverHeartbeatLength", session.heartbeatLength);
    count("TouchpadCrcErrors", session.parser.touchCrcErrors); count("TouchpadBadTrailers", session.parser.touchBadTail);
    count("TouchpadOfflineFrames", session.touchOffline); count("TouchpadRejectedFrames", session.touchRejected);
    count("TouchpadDelivered", session.touchDelivered); count("TouchpadDeliveryFailures", session.touchFailures);
    count("TouchpadFeatureGets", __atomic_load_n(&session.featureGets, __ATOMIC_RELAXED));
    count("TouchpadFeatureSets", __atomic_load_n(&session.featureSets, __ATOMIC_RELAXED));
    count("TouchpadFeatureFailures", __atomic_load_n(&session.featureFailures, __ATOMIC_RELAXED));
    if (session.touchRejected) session.owner->setProperty("TouchpadLastRejectedPayload", session.rejectedTouch, session.rejectedTouchLength);
    count("TouchpadReports", session.touchPackets); count("DeliveredHIDReports", session.reports);
    count("CapsLedEchoes", session.ledEchoes); count("CapsLedFailures", session.ledFailures);
    count("FailedHIDReports", session.failedReports); count("UARTInterrupts", balduruart::irqCount());
    const uint64_t request = capsRequest();
    count("CapsRequestGeneration", request >> 1); count("CapsRequested", request & 1);
    char caps[144];
    auto publishTransfer = [&](const char *name, const CapsTransfer &c) {
        snprintf(caps, sizeof(caps), "tx=%u gen=%llu target=%u source=%s prior-heartbeat=%u prior-bit=%d",
                 c.tx, (unsigned long long)c.generation, c.target, c.output ? "HID" : "heartbeat", c.heartbeat, c.previous);
        if (c.tx) session.owner->setProperty(name, caps); else session.owner->removeProperty(name);
    };
    auto publishReceipt = [&](const char *name, const CapsReceipt &r) {
        snprintf(caps, sizeof(caps), "tx=%u gen=%llu heartbeat=%u bit=%u", r.tx, (unsigned long long)r.generation, r.heartbeat, r.value);
        if (r.tx) session.owner->setProperty(name, caps); else session.owner->removeProperty(name);
    };
    publishTransfer("CapsSent", session.sent); publishTransfer("CapsEcho", session.echoed);
    publishReceipt("CapsHeartbeatAfterTX", session.fresh); publishReceipt("CapsHeartbeatChange", session.changed);
    if (session.heartbeat) count("CapsHeartbeatBit", session.capsSeen);
    else session.owner->removeProperty("CapsHeartbeatBit");
    const auto irq = balduruart::rxIrqs();
    count("RxIRQStatusBits", irq.statusBits); count("RxIRQErrorBits", irq.errorBits);
    count("RxIRQErrorReads", irq.errorReads); count("RxFIFOOverrunReads", irq.overrunReads);
    while (session.publishedReceipts < session.receipts) {
        const auto &r = session.control[session.publishedReceipts++];
        char key[32], line[224];
        snprintf(key, sizeof(key), "ControlRX%u", session.publishedReceipts);
        snprintf(line, sizeof(line), "power=%u +%ums cmd=%#x sub=%d len=%u state=%d result=%d last-tx=%u/%#x +%ums pending=%#x matched=%u",
                 r.powerCycle, r.powerMs, r.command, r.sub, r.length, r.state, r.result,
                 r.txId, r.lastCommand, r.txMs, r.waiting, r.matched);
        session.owner->setProperty(key, line);
    }
}

// The UART worker owns both snapshots and the preallocated input descriptor.
// Advance the HID snapshot only when handleReport has consumed this frame.
bool deliverTouch(const baldurwire::Contacts &last, const baldurwire::Contacts &now) {
    auto *h = devices[1];
    if (!h) return false;
    if (now.occupied()) { sm8750_cpu_input_boost(); sm8750_gpu_input_boost(); }
    const uint64_t nowMs = balduruart::milliseconds();
    const uint64_t elapsed = session.touchClock.next(nowMs >= session.touchEpoch ? nowMs - session.touchEpoch : 0);
    baldurmt::InputReport r;
    r.encode(last, now, surface, elapsed);
    h->input->setLength(r.length);
    if (h->input->writeBytes(0, r.bytes, r.length) != r.length ||
        h->handleReport(h->input) != kIOReturnSuccess) {
        ++session.touchFailures;
        ++session.failedReports;
        return false;
    }
    ++session.touchDelivered;
    ++session.reports;
    return true;
}

void releaseTouch() {
    session.touchRxErr = false;
    if (devices[1]) devices[1]->pad.release(deliverTouch);
}

void syncTouchMode() {
    auto *h = devices[1];
    if (!h) return;
    IOLockLock(h->featureLock);
    unsigned generation = h->modeGeneration;
    IOLockUnlock(h->featureLock);
    if (generation != h->observedGeneration) {
        h->observedGeneration = generation;
        releaseTouch();
    }
}

bool touchEnabled() {
    auto *h = devices[1];
    if (!h || !session.synced || session.hallClosed || session.touchpadState == 1) return false;
    IOLockLock(h->featureLock);
    bool enabled = !h->closed && h->pad.features.enabled && h->observedGeneration == h->modeGeneration;
    IOLockUnlock(h->featureLock);
    return enabled;
}

void sendKeys() {
    uint8_t k[9], m[5]; session.keys.reports(k, m);
    if (memcmp(k, session.lastKeys, sizeof(k))) { deliverKey(k, sizeof(k)); memcpy(session.lastKeys, k, sizeof(k)); }
    if (memcmp(m, session.lastMedia, sizeof(m))) { deliverKey(m, sizeof(m)); memcpy(session.lastMedia, m, sizeof(m)); }
    if (gInjectLock) {
        IOLockLock(gInjectLock);
        memcpy(gInjectKeys, k, sizeof(k));
        memcpy(gInjectMedia, m, sizeof(m));
        IOLockUnlock(gInjectLock);
    }
}

void drainInject() {
    if (!gInjectLock) return;
    for (;;) {
        InjectFrame item{};
        IOLockLock(gInjectLock);
        if (gInjectHead == gInjectTail) { IOLockUnlock(gInjectLock); break; }
        item = gInjectRing[gInjectHead++ % 8];
        IOLockUnlock(gInjectLock);
        if (!session.online) continue;
        if (item.cmd == 1) { ++session.keyPackets; session.keys.keyboard(item.data); sendKeys(); }
        else if (item.cmd == 2) { ++session.keyPackets; session.keys.consumer(item.data); sendKeys(); }
        IOLockLock(gInjectLock);
        ++gInjected;
        IOLockUnlock(gInjectLock);
    }
}

void releaseInput() {
    session.keys.release(); sendKeys();
    releaseTouch();
}

void removeHids() {
    releaseInput();
    if (auto *h = devices[1]) {
        IOLockLock(h->featureLock);
        h->closed = true;
        IOLockUnlock(h->featureLock);
    }
    for (auto &h : devices) if (h) { h->terminate(kIOServiceSynchronous); h->release(); h = nullptr; }
    session.online = false;
    __atomic_store_n(&gHidOnline, false, __ATOMIC_RELEASE);
}

bool publishHids() {
    for (unsigned i = 0; i < 2; ++i) {
        BaldurCoverHID *h = new BaldurCoverHID;
        if (!h || !h->init()) { if (h) h->release(); removeHids(); return false; }
        h->trackpad = i != 0;
        if (h->trackpad) {
            h->featureLock = IOLockAlloc();
            h->input = IOBufferMemoryDescriptor::withCapacity(sizeof(baldurmt::InputReport::bytes), kIODirectionNone);
            if (!h->featureLock || !h->input) { h->release(); removeHids(); return false; }
            session.touchEpoch = balduruart::milliseconds();
            session.touchClock.reset();
            session.lastTouchRx = 0;
            session.touchRxErr = false;
        }
        // The removable trackpad follows 613's TrackpadEmbedded=false and
        // DefaultMultitouchProperties["MT Built-In"]=false.
        h->setProperty("Built-In", i ? kOSBooleanFalse : kOSBooleanTrue);
        if (!h->attach(session.owner)) { h->release(); removeHids(); return false; }
        if (!h->start(session.owner)) { h->detach(session.owner); h->release(); removeHids(); return false; }
        devices[i] = h;
    }
    session.online = true; ++session.attachments;
    __atomic_store_n(&gHidOnline, true, __ATOMIC_RELEASE);
    count("CoverAttachments", session.attachments);
    phase("HID published"); return true;
}

}  // namespace baldurkbd_int

OSDefineMetaClassAndStructors(BaldurCoverHID, IOHIDDevice)

void BaldurCoverHID::free() {
    if (featureLock) IOLockFree(featureLock);
    if (input) input->release();
    IOHIDDevice::free();
}

IOReturn BaldurCoverHID::feature(IOMemoryDescriptor *report, IOOptionBits options, bool write) {
    using namespace baldurkbd_int;
    __atomic_add_fetch(write ? &coverSession().featureSets : &coverSession().featureGets, 1u, __ATOMIC_RELAXED);
    IOReturn result = kIOReturnUnsupported;
    IOLockLock(featureLock);
    if (closed) result = kIOReturnOffline;
    else if (!report) result = kIOReturnBadArgument;
    else {
        const auto length = report->getLength();
        if (write) {
            uint8_t bytes[2];
            bool enabled = pad.features.enabled;
            if (length == 0 || length > sizeof(bytes) ||
                report->readBytes(0, bytes, length) != length)
                result = kIOReturnBadArgument;
            else if (pad.features.set(options, bytes, length, baldurmt::surface)) {
                if (enabled != pad.features.enabled) {
                    ++modeGeneration;
                    balduruart::notify();
                }
                result = kIOReturnSuccess;
            }
        } else {
            baldurmt::FeatureReport reply;
            auto status = pad.features.get(options, baldurmt::surface, length, reply);
            if (status == baldurmt::GetResult::shortBuffer) result = kIOReturnNoSpace;
            if (status == baldurmt::GetResult::success) {
                auto *buffer = OSDynamicCast(IOBufferMemoryDescriptor, report);
                if (!buffer && length != reply.length) result = kIOReturnBadArgument;
                else if (report->writeBytes(0, reply.bytes, reply.length) != reply.length)
                    result = kIOReturnError;
                else {
                    if (buffer) buffer->setLength(reply.length);
                    result = kIOReturnSuccess;
                }
            }
        }
    }
    IOLockUnlock(featureLock);
    if (result != kIOReturnSuccess)
        __atomic_add_fetch(&coverSession().featureFailures, 1u, __ATOMIC_RELAXED);
    return result;
}

IOReturn BaldurCoverHID::getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) {
    if (trackpad && type == kIOHIDReportTypeFeature) return feature(report, options, false);
    return IOHIDDevice::getReport(report, type, options);
}

IOReturn BaldurCoverHID::newReportDescriptor(IOMemoryDescriptor **desc) const {
    using baldurkbd::kKeyboardDescriptor;
    using baldurmt::kTrackpadDescriptor;
    const uint8_t *data = trackpad ? kTrackpadDescriptor : kKeyboardDescriptor;
    *desc = IOBufferMemoryDescriptor::withBytes(data, trackpad ? sizeof(kTrackpadDescriptor) : sizeof(kKeyboardDescriptor), kIODirectionNone);
    return *desc ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn BaldurCoverHID::setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) {
    using namespace baldurkbd_int;
    if (trackpad) {
        if (type == kIOHIDReportTypeFeature) return feature(report, options, true);
        return kIOReturnUnsupported;
    }
    if (type != kIOHIDReportTypeOutput || !report) return kIOReturnUnsupported;
    uint8_t data[2] = {};
    const auto n = report->readBytes(0, data, sizeof(data));
    if (n == 2 && data[0] == 5) ledOutput(data[1]);
    else if (n == 1 && (options & 255) == 5) ledOutput(data[0]);
    else return kIOReturnUnsupported;
    return kIOReturnSuccess;
}
