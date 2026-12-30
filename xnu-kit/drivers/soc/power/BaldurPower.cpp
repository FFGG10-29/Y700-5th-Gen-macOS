// SPDX-License-Identifier: BSD-2-Clause-Patent
// PMIC GLINK client for the Qualcomm OPLUS battery manager, UCSI PPM, and USBC_PAN port notifications.
// The ADSP service owns the DSP, transport, and charger-domain discovery.
#include "BaldurPowerInternal.h"
#include "BaldurPowerHid.h"

namespace baldurpower {

Runtime runtime;
Session session;
bool baldurMode;
bool baldurUcsi = true;
uint8_t baldurUcsiConnector = BALDUR_UCSI_CONNECTOR;
bool portEvents;
unsigned chargeLimit;
bool inputSuspend;
bool pdStop;
bool refreshNow;
uint64_t asleep;            // s2idle time; the charge model runs on awake time
uint32_t relinks;

namespace {

uint64_t relinkAt, relinkMs; // UCSI quarantine recovery

void wakeWorker() {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    refreshNow = true;
    signal();
    IOLockUnlock(lock);
}

void link(void *, int up) {
    IOLockLock(runtime.lock);
    if (runtime.up != bool(up)) { runtime.up = up; ++runtime.epoch; }
    signal();
    IOLockUnlock(runtime.lock);
}

void receive(void *, const uint8_t *bytes, uint32_t size) {
    if (!bytes || size < 12 || size > sizeof(Frame::bytes)) return;
    uint32_t owner = pbat_le32(bytes), generation = 1;
    if (baldurMode) {
        if (owner != PBM_OWNER && !(baldurUcsi && owner == SM8750_CONTRACT_OWNER) &&
            !(portEvents && owner == USBC_PAN_OWNER)) return;
    } else {
        if ((owner != PBM_OWNER && owner != SM8750_CONTRACT_OWNER &&
             !(portEvents && owner == USBC_PAN_OWNER) && owner != kPenHboostOwner) ||
            sm8750_qrtr_charger_pd(&generation) != pdUp) return;
    }
    IOLockLock(runtime.lock);
    if (runtime.up && runtime.count < slots) {
        Frame &f = runtime.inbox[(runtime.head + runtime.count++) % slots];
        f.epoch = runtime.epoch; f.pd = generation; f.size = size;
        memcpy(f.bytes, bytes, size);
    } else ++runtime.dropped;
    signal();
    IOLockUnlock(runtime.lock);
}

void reset(uint32_t epoch, uint32_t pd, bool ready) {
    ChargeModel model = session.model;
    BaldurStandardCharge standard = session.standard;
    // A new charger service generation cleared the firmware's own state; a
    // rebuilt channel only lost the replies in flight.
    if (pd != session.pd) { model.firmwareReset(); standard.firmwareReset(); }
    else { model.transportReset(); standard.transportReset(); }
    bzero(&session, sizeof(session));
    session.model = model;
    session.standard = standard;
    relinkAt = 0;
    session.epoch = epoch; session.pd = pd; session.ready = ready;
    if (baldurMode) {
        pagani_bm_init(&session.battery);
        session.battery.no_vendor = 1;
        sm8750_contract_init(&session.contract);
        sm8750_contract_link(&session.contract, ready && baldurUcsi);
        session.contract.connector = baldurUcsiConnector;
        session.port.enable = ready && portEvents;
    } else {
        baldur_battery_init(&session.battery);
        sm8750_contract_init(&session.contract);
        sm8750_contract_allow_firmware_pdos(&session.contract, 1);
        sm8750_contract_link(&session.contract, ready);
        session.contract.connector = BALDUR_UCSI_CONNECTOR;
        session.port.enable = ready && portEvents;
    }
    ++observationGeneration;
    session.subscribe = ready; session.firstQuery = true;
    flag("ChargerServiceReady", ready);
    flag("TelemetryValid", false);
    flag("ConnectorStatusKnown", false); flag("AdapterContractKnown", false);
    number("ChannelGeneration", epoch); number("ChargerGeneration", pd);
    number("BatteryFieldsValid", 0, 64);
    clearMeasurements(); connector(uptimeMs());
    flag("FirstQueryQueued", false); flag("FirstScalarReply", false);
    runtime.service->removeProperty("LastValidSampleUptimeMS");
    invalidate();
    IOLockLock(runtime.lock);
    const bool penChanged = penLink.bridge.onReset(pd, ready);
    IOLockUnlock(runtime.lock);
    if (penChanged) wakePen();
}

void dispatch(const Frame &f, uint64_t now) {
    if (f.epoch != session.epoch || f.pd != session.pd || !session.ready) return;
    if (pbat_le32(f.bytes) == kPenHboostOwner) {
        dispatchPen(f);
        return;
    }
    Sm8750ChargeContract &c = session.contract;
    if (pbat_le32(f.bytes) == USBC_PAN_OWNER) {
        if (usbc_pan_receive(&session.port, f.bytes, f.size) == UsbcPanNotified) {
            if (!baldurMode || baldurUcsi) sm8750_contract_refresh(&c);
            sm8750_port_publish(f.bytes, f.size);
        }
        return;
    }
    if (pbat_le32(f.bytes) == SM8750_CONTRACT_OWNER) {
        int change = sm8750_contract_receive(&c, now, f.bytes, f.size);
        if (change == 2 && c.valid && !(c.features & 16u) && c.pdos)
            c.pdo_origin = SM8750_CONTRACT_PDO_FIRMWARE;
        if (change == 2 || change < 0) connector(now);
    } else if (pbat_le32(f.bytes + 8) == BALDUR_READ_PDOS) {
        if (session.readingPdos) {
            session.readingPdos = false;
            if (c.stage == Sm8750ContractVerify && !c.wire)
                c.stage_pdos = baldur_source_pdos(f.bytes, f.size, c.stage_pdo);
        }
    } else {
        PbmState &b = session.battery;
        uint32_t responses = b.responses;
        const unsigned asked = b.in_flight ? b.cursor : PbmFields;
        int result = baldur_battery_receive(&b, f.bytes, f.size);
        if (asked < PbmFields && (result == PbmAnswer || result == PbmCycleDone) && pagani_bm_has(&b, asked))
            session.readAt[asked] = now;
        if (result == PbmEnabled) session.awaitingSubscription = false;
        // A sink on the port wants VBUS, or it is gone (qcom_battmgr notification 0x50/0x51).
        if (result == PbmNotified && (b.last_notification == PBM_NOTIFY_OTG_ENABLE || b.last_notification == PBM_NOTIFY_OTG_DISABLE))
            session.model.otgRequest = b.last_notification == PBM_NOTIFY_OTG_ENABLE;
        if (!responses && b.responses) {
            flag("FirstScalarReply", true); number("FirstReplyUptimeMS", now, 64);
            number("FirstReplyProperty", pbat_le32(f.bytes + 12)); number("FirstReplyResult", pbat_le32(f.bytes + 20));
        }
    }
}

void pump(uint64_t now) {
    Session &s = session;
    PbmState &b = s.battery;
    Sm8750ChargeContract &c = s.contract;
    uint8_t bytes[SM8750_CONTRACT_REQUEST_MAX];
    IOLockLock(runtime.lock);
    const bool recheck = pumpLink.recheck || refreshNow;
    const bool pumping = s.model.pumpWant.session || pumpLink.status.end == PumpStatus::Running;
    pumpLink.recheck = false;
    refreshNow = false;
    IOLockUnlock(runtime.lock);
    if (recheck) s.refresh = 0;
    if (portEvents) {
        uint8_t pending = s.port.pending;
        uint8_t enable = s.port.enable;
        unsigned n = usbc_pan_next(&s.port, bytes);
        if (n && sm8750_adsp_send(runtime.channel, bytes, n)) {
            s.port.in_flight = 0;
            s.port.pending = pending;
            s.port.enable = enable;
        }
    }
    if (s.subscribe) {
        unsigned size = pagani_bm_enable_request(bytes);
        if (sm8750_adsp_send(runtime.channel, bytes, size)) return;
        s.subscribe = false; s.awaitingSubscription = true; s.deadline = now + 1000;
    }
    if (s.awaitingSubscription) {
        if (now < s.deadline) return;
        s.awaitingSubscription = false;
    }
    if (now >= s.refresh || !pagani_bm_has(&b, PbmDesign) || !pagani_bm_has(&b, PbmFull)) {
        bool slow = now >= s.slowRefresh || !pagani_bm_has(&b, PbmDesign) || !pagani_bm_has(&b, PbmFull) || !s.cyclesKnown;
        pagani_bm_refresh(&b, slow);
        // Online, the cell supervisor counts in the vendor's COUNT_TIMELIMIT.
        const bool online = pagani_bm_has(&b, PbmUsbOnline) && b.value[PbmUsbOnline];
        if (baldurMode) {
            s.refresh = now + (online ? 3000 : 5000);
        } else {
            // Waiting for VBUS after the 9 V request, look every second.
            s.refresh = now + (pumping ? pumpPeriodMs : s.model.rising(facts(now)) ? 1000 : online ? cellPeriodMs : 5000);
        }
        if (slow) s.slowRefresh = now + 60000;
    }
    const bool useUcsi = !baldurMode || baldurUcsi;
    if (useUcsi && now >= s.contractRefresh) {
        sm8750_contract_refresh(&c); s.contractRefresh = now + 5000;
    }
    /* One UCSI transport timeout quarantines the contract until the link is
     * rebuilt. Rebuild it 30 s later, then at doubling intervals up to 8 min
     * while it keeps failing. */
    if (useUcsi && c.quarantined) {
        if (!relinkAt) {
            relinkMs = relinkMs ? (relinkMs * 2 < 480000 ? relinkMs * 2 : 480000) : 30000;
            relinkAt = now + relinkMs;
        }
        if (now >= relinkAt) {
            sm8750_contract_link(&c, true);
            c.connector = baldurMode ? baldurUcsiConnector : BALDUR_UCSI_CONNECTOR;
            ++relinks; relinkAt = 0;
        }
    } else if (useUcsi && sm8750_contract_status_fresh(&c, now)) relinkMs = 0;
    if (now >= s.deadline) {
        if (s.readingPdos) s.readingPdos = false;
        else if (pagani_bm_busy(&b)) pagani_bm_timeout(&b);
    }
    // Decide first, so what is published is what was decided on this cycle.
    const bool completed = b.cycles_done != s.completed;
    s.completed = b.cycles_done;
    if (baldurMode) standardCharge(now);
    else charge(now);
    if (completed) sample(now);
    /* If UCSI lacks GET_PDOS, read the board's source objects between two
     * agreeing connector-status replies. Keep the battery owner serialized. */
    bool verify = !baldurMode && c.stage == Sm8750ContractVerify && !c.wire && !c.in_flight && !(c.features & 16u);
    if (!verify) s.attemptedPdos = false;
    if (verify && !s.attemptedPdos && !pagani_bm_busy(&b)) {
        pbat_put32(bytes, PBM_OWNER); pbat_put32(bytes + 4, PBM_TYPE_REQUEST);
        pbat_put32(bytes + 8, BALDUR_READ_PDOS); pbat_put32(bytes + 12, 512);
        s.attemptedPdos = true;
        if (!sm8750_adsp_send(runtime.channel, bytes, 16)) {
            s.readingPdos = true; s.deadline = now + 1000;
        }
    }
    if (useUcsi && !s.readingPdos && (!verify || s.attemptedPdos)) {
        unsigned n = sm8750_contract_next(&c, now, bytes);
        if (n && sm8750_adsp_send(runtime.channel, bytes, n)) sm8750_contract_timeout(&c, now);
    }
    if (!s.readingPdos && (!verify || s.attemptedPdos)) {
        unsigned n = pagani_bm_next(&b, bytes);
        if (n) {
            if (sm8750_adsp_send(runtime.channel, bytes, n)) pagani_bm_timeout(&b);
            else {
                // The vendor kernel waits 2.5 s for the answer to a write.
                s.deadline = now + (b.set_in_flight ? 2500 : 1000);
                if (s.firstQuery) { s.firstQuery = false; flag("FirstQueryQueued", true); }
            }
        }
    }
}

void worker(void *, wait_result_t) {
    IOLockLock(runtime.lock);
    while (!runtime.registered) IOLockSleep(runtime.lock, &runtime.registered, THREAD_UNINT);
    bool registered = runtime.channel != nullptr;
    IOLockUnlock(runtime.lock);
    if (!registered) {
        // No callbacks are registered. The preparatory worker is the last lock user.
        IOLockFree(runtime.lock);
        bzero(&runtime, sizeof(runtime));
        return;
    }
    for (;;) {
        Frame packet;
        IOLockLock(runtime.lock);
        bool up = runtime.up;
        uint32_t epoch = runtime.epoch, dropped = runtime.dropped;
        IOLockUnlock(runtime.lock);
        uint32_t pd = 1;
        bool ready = baldurMode ? up : (sm8750_qrtr_charger_pd(&pd) == pdUp && up);
        if (session.epoch != epoch || session.pd != pd || session.ready != ready) {
            reset(epoch, pd, ready); flag("PMICChannelUp", up);
            if (baldurMode) IOLog("BaldurPower: baldur PMIC_RTR_SOCCP_APPS link %s (epoch %u)\n", up ? "UP" : "DOWN", epoch);
        }
        // Drain every queued reply before running deadline/refresh logic so an answer
        // received during or right after s2idle is never spuriously timed out.
        for (;;) {
            IOLockLock(runtime.lock);
            if (!runtime.count || runtime.epoch != epoch || runtime.up != up) {
                IOLockUnlock(runtime.lock);
                break;
            }
            packet = runtime.inbox[runtime.head];
            runtime.head = (runtime.head + 1) % slots;
            --runtime.count;
            IOLockUnlock(runtime.lock);
            if (ready) dispatch(packet, uptimeMs());
        }
        uint64_t now = uptimeMs();
        if (ready) pump(now);
        if (!baldurMode) {
            pumpPen(ready, now);
            feedPump(now);
        }
        if (!baldurMode || baldurUcsi) publishPresence();
        IOLockLock(runtime.lock);
        bool notifyUsbc = false;
        if (((!baldurMode && portEvents) || (baldurMode && baldurUcsi)) && runtime.epoch == session.epoch) {
            observation = sm8750_usbc_observe(&session.contract, true, ready, now);
            observation.generation = observationGeneration;
            observationPD = session.pd;
            baldurpower::UsbcWakeKey key = {
                observation.ready != 0,
                observation.valid != 0,
                session.pd,
                observation.generation,
                observation.ucsi_version,
                observation.connector,
                observation.status_bytes,
                {},
            };
            for (unsigned i = 0; i < 16; ++i) key.status[i] = observation.status[i];
            notifyUsbc = usbcWakeTracker.observe(key);
        }
        if (notifyUsbc) {
            IOLockUnlock(runtime.lock);
            usbcWake.notify();
            IOLockLock(runtime.lock);
        }
        if (!runtime.count && !runtime.wake) {
            uint64_t deadline;
            unsigned delay = !ready ? 1000 : session.contract.stage != Sm8750ContractIdle ? 100 : 1000;
            const uint32_t penWait = penLink.bridge.remainingTimeoutMs(now);
            if (penWait && penWait < delay) delay = penWait;
            const bool pumping = ready && (session.model.pumpWant.session || pumpLink.status.end == PumpStatus::Running);
            // A pump session's refresh comes on time, without DarkWake timer coalescing (timer_call.c).
            if (pumping && session.refresh > now && session.refresh - now < delay)
                delay = unsigned(session.refresh - now);
            uint64_t sleepStart = uptimeMs();
            clock_interval_to_deadline(delay, kMillisecondScale, &deadline);
            if (pumping || penWait) {
                assert_wait_deadline_with_leeway(reinterpret_cast<event_t>(&runtime.wake), THREAD_UNINT,
                                                 TIMEOUT_URGENCY_SYS_CRITICAL, deadline, 0);
                IOLockUnlock(runtime.lock);
                thread_block(THREAD_CONTINUE_NULL);
                IOLockLock(runtime.lock);
            } else {
                IOLockSleepDeadline(runtime.lock, &runtime.wake, deadline, THREAD_UNINT);
            }
            uint64_t wokeAt = uptimeMs();
            if (wokeAt > sleepStart + delay + 1500) {
                // mach_absolute_time advances across s2idle retention; shift active
                // command timestamps by the suspended interval so neither UCSI nor
                // battery queries falsely time out or quarantine across sleep.
                uint64_t slept = wokeAt - sleepStart;
                if (session.deadline) session.deadline += slept;
                asleep += slept;
                session.model.wake();
                Sm8750ChargeContract &c = session.contract;
                if (c.sent_ms) c.sent_ms += slept;
                if (c.command_ms) c.command_ms += slept;
                if (c.poll_ms) c.poll_ms += slept;
                if (c.notify_ms) c.notify_ms += slept;
                if (c.reset_ms) c.reset_ms += slept;
                if (ready && (!baldurMode || baldurUcsi) && c.quarantined) {
                    sm8750_contract_link(&c, true);
                    c.connector = baldurMode ? baldurUcsiConnector : BALDUR_UCSI_CONNECTOR;
                }
                session.refresh = 0;
                session.slowRefresh = 0;
                session.contractRefresh = 0;
            }
        }
        runtime.wake = false;
        IOLockUnlock(runtime.lock);
        if (dropped) number("DroppedMessages", dropped);
    }
}

bool start(IOService *service) {
    if (runtime.service) return false;
    runtime.lock = IOLockAlloc();
    if (!runtime.lock) return false;
    uint32_t events = baldurMode ? 0u : 1u;
    PE_parse_boot_argn("baldur-port-events", &events, sizeof(events));
    portEvents = events != 0;
    uint32_t ucsi = 1u;
    PE_parse_boot_argn("baldur-ucsi", &ucsi, sizeof(ucsi));
    baldurUcsi = ucsi != 0;
    uint32_t ucsiConn = BALDUR_UCSI_CONNECTOR;
    PE_parse_boot_argn("baldur-ucsi-connector", &ucsiConn, sizeof(ucsiConn));
    if (ucsiConn >= 1u && ucsiConn <= 127u) baldurUcsiConnector = uint8_t(ucsiConn);
    PE_parse_boot_argn("baldur-charge-limit", &chargeLimit, sizeof(chargeLimit));
    if (!ChargeModel::validLimit(chargeLimit)) chargeLimit = 0;
    runtime.service = service;
    session.model.fixedMv = BALDUR_FIXED_PD_MV;
    session.model.maxInputUA = BALDUR_PD_INPUT_MAX_UA;
    session.model.pumpSourceUA = BALDUR_PUMP_SOURCE_5V_UA;
    session.model.otgBoostMa = BALDUR_OTG_BOOST_MA;
    if (baldurMode) flag("BaldurBatteryMode", true);
    flag("ChargerServiceReady", false); flag("TelemetryValid", false); flag("PMICChannelUp", false);
    thread_t th;
    if (kernel_thread_start(worker, nullptr, &th) != KERN_SUCCESS) {
        IOLockFree(runtime.lock); bzero(&runtime, sizeof(runtime)); return false;
    }
    thread_deallocate(th);
    static const Sm8750AdspClient client = {link, receive};
    const char *chanName = baldurMode ? "PMIC_RTR_SOCCP_APPS" : BALDUR_PMIC_CHANNEL;
    const int initiator = baldurMode ? 1 : 0;
    Sm8750AdspChannel *ch = sm8750_adsp_channel(chanName, 1024, 8, initiator, &client, nullptr);
    if (baldurMode) IOLog("BaldurPower: baldur SoCCP battery mode started (ch=%s ok=%d)\n", chanName, ch ? 1 : 0);
    if (ch) service->retain();
    IOLockLock(runtime.lock);
    runtime.channel = ch; runtime.registered = true;
    IOLockWakeup(runtime.lock, &runtime.registered, true);
    IOLockUnlock(runtime.lock);
    if (!ch) return false;
    __atomic_store_n(&snapshotLock, runtime.lock, __ATOMIC_RELEASE);
    wakePump();   // a pump that attached before this start hands its report over now
    wakePen();    // a pen charger that attached before this start reads readiness now
    usbcWake.notify();
    service->registerService();
    return true;
}

}  // namespace

uint64_t uptimeMs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

void signal() {
    runtime.wake = true;
    IOLockWakeup(runtime.lock, &runtime.wake, true);
}

void flag(const char *key, bool value) {
    runtime.service->setProperty(key, value ? kOSBooleanTrue : kOSBooleanFalse);
}

void number(const char *key, uint64_t value, unsigned bits) {
    runtime.service->setProperty(key, value, bits);
}

}  // namespace baldurpower

class BaldurPower : public IOService {
    OSDeclareDefaultStructors(BaldurPower)
public:
    void stop(IOService *provider) override {
        // The worker returns to 5 V and drops its sleep assertion on its next decision.
        __atomic_store_n(&baldurpower::pdStop, true, __ATOMIC_RELAXED);
        IOService::stop(provider);
    }
    IOReturn setProperties(OSObject *properties) override {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnBadArgument;
        OSObject *limitObj = dict->getObject("baldur-charge-limit");
        OSObject *suspendObj = dict->getObject("baldur-input-suspend");
        OSNumber *limit = OSDynamicCast(OSNumber, limitObj), *suspend = OSDynamicCast(OSNumber, suspendObj);
        baldurpower::ControlRequest r;
        r.limit = limitObj; r.limitNumber = limit; r.limitValue = limit ? limit->unsigned64BitValue() : 0;
        r.suspend = suspendObj; r.suspendNumber = suspend; r.suspendValue = suspend ? suspend->unsigned64BitValue() : 0;
        switch (baldurpower::judgeControls(r, callerPrivilege(current_task()))) {
        case baldurpower::ControlAnswer::NotPrivileged: return kIOReturnNotPrivileged;
        case baldurpower::ControlAnswer::BadArgument: return kIOReturnBadArgument;
        case baldurpower::ControlAnswer::Apply: break;
        }
        if (r.limit) __atomic_store_n(&baldurpower::chargeLimit, unsigned(r.limitValue), __ATOMIC_RELAXED);
        if (r.suspend) __atomic_store_n(&baldurpower::inputSuspend, r.suspendValue != 0, __ATOMIC_RELAXED);
        baldurpower::wakeWorker();
        return kIOReturnSuccess;
    }
    bool start(IOService *provider) override {
        uint32_t baldurSkip = 0, baldurBat = 0;
        const bool hasBaldurBat = PE_parse_boot_argn("baldur-battery", &baldurBat, sizeof(baldurBat)) && baldurBat;
        if (hasBaldurBat) {
            baldurpower::baldurMode = true;
        } else if (PE_parse_boot_argn("baldur-skip-legacy", &baldurSkip, sizeof(baldurSkip)) && baldurSkip) {
            return false;
        }
        if (!IOService::start(provider) || !baldurpower::start(this)) return false;
        sm8750_hid::publish<BaldurPowerHidService>(this, baldurpower::kBatteryHidSensors);
        return true;
    }
};
OSDefineMetaClassAndStructors(BaldurPower, IOService)
