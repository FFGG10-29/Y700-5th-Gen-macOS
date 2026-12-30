// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurPower telemetry publishing, UCSI connector status, and OPLUS/standard charge model supervision.
#include "BaldurPowerInternal.h"

namespace baldurpower {

namespace {

bool usbDecided;            // the model has decided on the USB fields: its online stands for the source
IOPMDriverAssertionID awake; // held while the AP supervises a charge

void field(const char *name, int f, bool isSigned = false) {
    const PbmState &b = session.battery;
    if (!pagani_bm_has(&b, f)) { runtime.service->removeProperty(name); return; }
    if (isSigned) number(name, (uint64_t)(int64_t)b.value[f], 64);
    else number(name, (uint32_t)b.value[f]);
}

const struct { const char *name; int id; bool signedValue; } measurements[] = {
    {"PackCapacityHundredthPercent", PbmCapacity, false},
    {"PackVoltageUV", PbmVoltage, false},
    {"PackDischargeCurrentUA", PbmCurrent, true},
    {"PackChargeCounterUAH", PbmChargeCounter, false},
    {"PackTemperatureCentiC", PbmTemperature, true},
    {"BatteryStatus", PbmStatus, false},
    {"BatteryHealth", PbmHealth, false},
    {"ChargeType", PbmChargeType, false},
    {"ChargingEnabled", PbmChargeEnable, false},
    {"ExternalOnline", PbmUsbOnline, false},
    {"VBUSMicrovolts", PbmUsbVoltage, false},
    {"IBUSMicroamps", PbmUsbCurrent, true},
    {"USBCurrentMaxUA", PbmUsbCurrentMax, false},
    {"USBInputLimitRaw", PbmUsbInputLimit, false},
    {"USBType", PbmUsbType, false},
    {"USBAdapterType", PbmUsbAdapter, false},
    {"USBRealType", PbmUsbRealType, false},
    {"FirmwareChargeLimitUA", PbmChargeLimit, false},
    {"PPSStatusRaw", PbmUsbPpsStatus, false},
    {"PPSGrantMA", PbmUsbPpsMax, false},
};

// USB property 33, the PPS source's status as PD reports it: output voltage in 20 mV (bits 15:0) and current in
// 50 mA (bits 23:16), all ones when the source does not report it.
void ppsStatus(const PbmState &b) {
    const uint32_t raw = uint32_t(b.value[PbmUsbPpsStatus]);
    const bool known = pagani_bm_has(&b, PbmUsbPpsStatus) && raw;
    if (known && (raw & 0xffff) != 0xffff) number("PPSSourceMV", (raw & 0xffff) * 20);
    else runtime.service->removeProperty("PPSSourceMV");
    if (known && ((raw >> 16) & 0xff) != 0xff) number("PPSSourceMA", ((raw >> 16) & 0xff) * 50);
    else runtime.service->removeProperty("PPSSourceMA");
}

void applied(OSDictionary *d, const char *key, Lever lever) {
    const Levers::Applied &a = session.model.levers.applied[lever];
    if (!a.known) return;
    if (OSNumber *n = OSNumber::withNumber(a.value, 32)) { d->setObject(key, n); n->release(); }
}

void telemetry(uint64_t clock) {
    const ChargeModel &m = session.model;
    OSDictionary *d = OSDictionary::withCapacity(32);
    if (!d) return;
    auto put = [&](const char *key, uint64_t value) {
        if (OSNumber *n = OSNumber::withNumber(value, 64)) { d->setObject(key, n); n->release(); }
    };
    put("Path", m.supply.path);
    put("PathReason", m.supply.reason);
    put("CellPhase", m.cell.phase);
    d->setObject("Held", m.held ? kOSBooleanTrue : kOSBooleanFalse);
    applied(d, "ChargeEnable", ChgEn); applied(d, "FloatMV", Fv); applied(d, "ChargeUA", Fcc);
    applied(d, "FullPara", FullPara); applied(d, "SetFull", SetFull);
    applied(d, "InputLimitUA", Icl); applied(d, "PDOMV", Pdo); applied(d, "QCMV", Qc);
    applied(d, "PPSEnable", PpsEn); applied(d, "PPSMV", PpsMv); applied(d, "PPSMA", PpsMa);
    applied(d, "FastchgAllow", FastAllow); applied(d, "PPSModeInit", CpInit); applied(d, "PPSBypass", Mos);
    const PumpWant &want = m.pumpWant;
    put("PumpKind", want.kind);
    if (want.ppsLimitMa) {
        put("PPSMinMV", want.ppsMinMv); put("PPSMaxMV", want.ppsMaxMv); put("PPSLimitMA", want.ppsLimitMa);
    }
    put("BackoffMS", m.supply.backoffUntil > clock ? m.supply.backoffUntil - clock : 0);
    put("Rearms", m.cell.rearms);
    put("PumpOpenTimeouts", m.pumpOpenTimeouts);
    put("PumpCloseTimeouts", m.pumpCloseTimeouts);
    put("PPSRevertRefusals", m.ppsRevertRefusals);
    put("LastWriteOpcode", leverAddress[m.last.lever].opcode);
    put("LastWriteProperty", leverAddress[m.last.lever].property);
    put("LastWriteValue", m.last.value);
    put("LastWriteResult", uint32_t(m.lastResult));
    put("UCSITimeouts", session.contract.timeouts);
    put("UCSIRelinks", relinks);
    d->setObject("UCSIQuarantined", session.contract.quarantined ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("OTGRequest", m.otgRequest ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("OTGVbus", m.otgVbus ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("OTGSourceDetection", m.otgReady ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("InputSuspendRequested", __atomic_load_n(&inputSuspend, __ATOMIC_RELAXED) ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("InputSuspended", m.supply.suspended ? kOSBooleanTrue : kOSBooleanFalse);
    runtime.service->setProperty("ChargeModel", d);
    d->release();
}

/* Hold the system awake while the AP supervises a charge: asleep, nothing
 * ends it at full or follows the temperature regions. A CPU assertion makes
 * IOPMrootDomain cancel any sleep transition (checkSystemCanSleep:
 * kPMCPUAssertion), lid sleep included, and stay in dark wake instead. A
 * computer port, a full or held battery do not need it. */
void keepAwake(bool want) {
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (!root || want == (awake != 0)) return;
    if (want) awake = root->createPMAssertion(kIOPMDriverAssertionCPUBit, kIOPMDriverAssertionLevelOn,
                                              runtime.service, "org.baldur.driver.BaldurPower.charging");
    else { root->releasePMAssertion(awake); awake = 0; }
}

}  // namespace

void clearMeasurements() {
    for (const auto &f : measurements) runtime.service->removeProperty(f.name);
    runtime.service->removeProperty("NetChargeCurrentUA");
    runtime.service->removeProperty("PPSSourceMV"); runtime.service->removeProperty("PPSSourceMA");
}

void connector(uint64_t now) {
    Sm8750ChargeContract &c = session.contract;
    bool status = sm8750_contract_status_fresh(&c, now);
    bool known = sm8750_contract_fresh(&c, now);
    flag("ConnectorStatusKnown", status); flag("AdapterContractKnown", known);
    number("SourcePDOOrigin", c.pdo_origin); number("UCSIStage", c.stage); number("UCSIError", (uint32_t)c.last_error);
    number("UCSITimeouts", c.timeouts); number("UCSIReadReplies", c.read_replies);
    number("UCSIStatusUptimeMS", c.updated_ms, 64);
    if (status) {
        flag("USBConnected", c.connected); flag("USBSink", c.connected && c.sink);
        number("USBPowerOperationMode", (c.status_flags >> 16) & 7);
        number("ActiveRDO", c.rdo);
    } else {
        const char *keys[] = {"USBConnected", "USBSink", "USBPowerOperationMode", "ActiveRDO"};
        for (const char *key : keys)
            runtime.service->removeProperty(key);
    }
    if (known) {
        number("ContractMillivolts", c.mv); number("ContractMilliamps", c.ma);
        number("ContractPDOPosition", c.object);
    } else {
        runtime.service->removeProperty("ContractMillivolts"); runtime.service->removeProperty("ContractMilliamps");
        runtime.service->removeProperty("ContractPDOPosition");
    }
    if (status && c.pdos)
        runtime.service->setProperty("SourcePDOs", c.source_pdo, c.pdos * sizeof(c.source_pdo[0]));
    else runtime.service->removeProperty("SourcePDOs");
}

void sample(uint64_t now) {
    PbmState &b = session.battery;
    number("BatteryFieldsValid", b.valid, 64); number("RefreshCycles", b.cycles_done);
    number("BatteryReplies", b.responses); number("BatteryErrors", b.errors);
    number("BatteryTimeouts", b.timeouts); number("IgnoredBatteryMessages", b.ignored);
    flag("NotificationAcknowledged", b.enabled); number("Notifications", b.notifications);
    for (const auto &f : measurements) field(f.name, f.id, f.signedValue);
    if (pagani_bm_has(&b, PbmCurrent)) {
        const int64_t netUa = -(int64_t)b.value[PbmCurrent];
        number("NetChargeCurrentUA", (uint64_t)netUa, 64);
    } else runtime.service->removeProperty("NetChargeCurrentUA");
    ppsStatus(b);
    connector(now);
    number("BatteryLayout", b.layout);
    if (pagani_bm_has(&b, PbmProbe12)) number("Probe12", (uint64_t)(int64_t)b.value[PbmProbe12], 64);
    if (pagani_bm_has(&b, PbmProbe13)) number("Probe13", (uint64_t)(int64_t)b.value[PbmProbe13], 64);
    ChargeView view;
    if (baldurMode) {
        view.enabled = !session.standard.held && !session.standard.inputSuspended;
    } else {
        const ChargeModel &m = session.model;
        const Levers::Applied &enable = m.levers.applied[ChgEn];
        const uint64_t clock = now - asleep;
        // A source the model holds through its reset stays online until it has been without power for 3 s.
        view.modelKnown = usbDecided;
        view.online = m.online && !m.unpowered(clock);
        view.holding = m.holdSince && !m.unpowered(clock);
        static_assert(uint8_t(Supply::Base) == PathBase && uint8_t(Supply::Fixed9) == PathFixed9 &&
                      uint8_t(Supply::Pump) == PathPump && uint8_t(Supply::Pps) == PathPps &&
                      uint8_t(Supply::Qc9) == PathQc9, "ChargePath matches Supply::Path");
        view.path = m.online ? ChargePath(m.supply.path) : PathBase;
        view.svooc = m.online && m.supply.pump.evidence;
        view.pump = m.online && (m.supply.path == Supply::Pump || m.supply.path == Supply::Pps);
        if (view.pump) {
            IOLockLock(runtime.lock);
            view.pumpMv = pumpLink.power.vbusMv; view.pumpMa = pumpLink.power.ibusMa; view.pumpW = pumpLink.power.ratedW;
            IOLockUnlock(runtime.lock);
        }
        view.supervised = m.online && m.cell.phase != Cell::Off;
        view.full = m.full();
        view.enabled = enable.known ? enable.value == 1 : !pagani_bm_has(&b, PbmChargeEnable) || b.value[PbmChargeEnable];
        view.raised = m.raised(facts(now));
        view.mv = m.supply.raisedMv(m.fixedMv); view.ma = m.supply.lockedUA / 1000;
    }
    bool valid = publish(runtime.service, b, session.contract, view, now);
    flag("TelemetryValid", valid);
    number("LastRefreshUptimeMS", now, 64);
    if (valid) {
        number("LastValidSampleUptimeMS", now, 64);
    }
}

Facts facts(uint64_t now) {
    const PbmState &b = session.battery;
    const Sm8750ChargeContract &c = session.contract;
    const int32_t *v = b.value;
    auto has = [&](int field) { return pagani_bm_has(&b, field) != 0; };
    Facts f;
    Session &s = session;
    if (has(PbmCycles) && v[PbmCycles] >= 0) { s.cycles = v[PbmCycles]; s.cyclesKnown = true; }
    if (has(PbmAuth) && has(PbmHmac)) { s.auth = v[PbmAuth]; s.hmac = v[PbmHmac]; s.authKnown = true; }
    // qcom_battmgr_buck_read: no voltage, an impossible capacity or the
    // firmware's invalid current is no sample.
    f.battery.known = has(PbmVoltage) && has(PbmCurrent) && has(PbmTemperature) && has(PbmCapacity) &&
        s.cyclesKnown && s.authKnown &&
        v[PbmVoltage] > 0 && v[PbmCapacity] >= 0 && v[PbmCapacity] <= 10000 && v[PbmCurrent] != INT32_MIN;
    f.battery.mv = v[PbmVoltage] / 1000;
    f.battery.ma = -v[PbmCurrent] / 1000;            // the firmware reports discharge positive
    f.battery.temp = v[PbmTemperature] / 10;         // 0.01 C
    f.battery.capacity = uint32_t(v[PbmCapacity]);
    f.battery.cycles = s.cycles;
    f.battery.qualified = s.auth == 1 && s.hmac == 1;
    f.battery.enableKnown = has(PbmChargeEnable); f.battery.enable = uint32_t(v[PbmChargeEnable]);
    f.battery.fccKnown = has(PbmChargeLimit); f.battery.fccUA = uint32_t(v[PbmChargeLimit]);
    f.battery.fccMaxKnown = has(PbmChargeLimitMax) && v[PbmChargeLimitMax] > 0;
    f.battery.fccMaxUA = uint32_t(v[PbmChargeLimitMax]);
    f.usb.known = has(PbmUsbOnline) && has(PbmUsbVoltage) && has(PbmUsbAdapter) && has(PbmUsbInputLimit);
    f.usb.online = v[PbmUsbOnline] != 0;
    f.usb.vbusUV = uint32_t(v[PbmUsbVoltage]);
    f.usb.adapterType = uint32_t(v[PbmUsbAdapter]);
    f.usb.iclUA = uint32_t(v[PbmUsbInputLimit]);
    f.usb.ibusKnown = has(PbmUsbCurrent); f.usb.ibusUA = v[PbmUsbCurrent];
    f.usb.realKnown = has(PbmUsbRealType); f.usb.realType = uint32_t(v[PbmUsbRealType]);
    f.usb.cidKnown = has(PbmUsbCid); f.usb.cid = uint32_t(v[PbmUsbCid]);
    f.usb.maxKnown = has(PbmUsbCurrentMax) && v[PbmUsbCurrentMax] > 0; f.usb.maxUA = uint32_t(v[PbmUsbCurrentMax]);
    f.usb.ppsMaxKnown = has(PbmUsbPpsMax);
    f.usb.ppsMaxMa = v[PbmUsbPpsMax] > 0 ? uint32_t(v[PbmUsbPpsMax]) : 0;
    IOLockLock(runtime.lock);
    f.pump = pumpLink.status;
    IOLockUnlock(runtime.lock);
    f.port.known = sm8750_contract_status_fresh(&c, now);
    if (f.port.known) {
        f.port.connected = c.connected; f.port.sink = c.sink; f.port.pd = c.pd;
        f.port.pdos = c.pdos < 7 ? c.pdos : 7;
        for (unsigned i = 0; i < f.port.pdos; ++i) f.port.pdo[i] = c.source_pdo[i];
    }
    f.limit = __atomic_load_n(&chargeLimit, __ATOMIC_RELAXED);
    f.stop = __atomic_load_n(&pdStop, __ATOMIC_RELAXED);
    f.inputSuspend = __atomic_load_n(&inputSuspend, __ATOMIC_RELAXED);
    return f;
}

/* One decision per finished battery manager cycle, never with a write in
 * flight, and only on a cycle that started after the last write ended. */
void charge(uint64_t now) {
    Session &s = session;
    PbmState &b = s.battery;
    ChargeModel &m = s.model;
    const uint64_t clock = now - asleep;
    if (b.last_set_done != s.setDone) {
        s.setDone = b.last_set_done;
        const PbmSet &w = b.last_set;
        const LeverAddress &a = leverAddress[m.levers.pending.lever];
        const bool ours = m.levers.inFlight && w.tag == m.levers.pending.lever + 1 &&
            w.opcode == a.opcode && w.property == a.property && w.value == m.levers.pending.value;
        if (ours) m.ack(b.last_set_result, clock);
        s.decideAfter = b.cycles_done + (b.refresh_wanted ? 2 : 1);
    }
    if (m.levers.inFlight || b.queued || b.set_in_flight || s.readingPdos ||
        b.cycles_done == s.decided || b.cycles_done < s.decideAfter) return;
    s.decided = b.cycles_done;
    const Facts f = facts(now);
    const Write w = m.decide(f, clock);
    if (f.usb.known) usbDecided = true;
    if (w.valid) {
        const LeverAddress &a = leverAddress[w.lever];
        if (pagani_bm_set(&b, a.opcode, a.property, w.value, w.lever + 1u)) m.ack(-1, clock);
    }
    keepAwake(!f.stop && !f.inputSuspend && m.online && !m.unpowered(clock) && !m.computerPort(f) && !m.full() && !m.held);
    telemetry(clock);
}

void standardCharge(uint64_t now) {
    Session &s = session;
    PbmState &b = s.battery;
    BaldurStandardCharge &sc = s.standard;
    const uint64_t clock = now - asleep;
    if (b.last_set_done != s.setDone) {
        s.setDone = b.last_set_done;
        const PbmSet &w = b.last_set;
        const bool ours = sc.inFlight && w.tag == 0x100u + unsigned(sc.pending.kind) &&
            w.opcode == sc.pending.opcode && w.property == sc.pending.property && w.value == sc.pending.value;
        if (ours) sc.ack(b.last_set_result, clock);
        s.decideAfter = b.cycles_done + (b.refresh_wanted ? 2 : 1);
    }
    if (sc.inFlight || b.queued || b.set_in_flight ||
        b.cycles_done == s.decided || b.cycles_done < s.decideAfter) return;
    s.decided = b.cycles_done;
    auto has = [&](int field) { return pagani_bm_has(&b, field) != 0; };
    StandardFacts sf = {};
    sf.online = has(PbmUsbOnline) && b.value[PbmUsbOnline] != 0;
    sf.capacityKnown = has(PbmCapacity) && b.value[PbmCapacity] >= 0 && b.value[PbmCapacity] <= 10000;
    sf.capacity = sf.capacityKnown ? uint32_t(b.value[PbmCapacity]) : 0;
    sf.fccKnown = has(PbmChargeLimit) && b.value[PbmChargeLimit] >= 0;
    sf.fccUA = sf.fccKnown ? uint32_t(b.value[PbmChargeLimit]) : 0;
    sf.fccMaxKnown = has(PbmChargeLimitMax) && b.value[PbmChargeLimitMax] > 0;
    sf.fccMaxUA = sf.fccMaxKnown ? uint32_t(b.value[PbmChargeLimitMax]) : 0;
    sf.limit = __atomic_load_n(&chargeLimit, __ATOMIC_RELAXED);
    sf.inputSuspend = __atomic_load_n(&inputSuspend, __ATOMIC_RELAXED);
    sf.stop = __atomic_load_n(&pdStop, __ATOMIC_RELAXED);
    const StandardWrite w = sc.decide(sf, clock);
    if (w.valid) {
        if (pagani_bm_set(&b, w.opcode, w.property, w.value, 0x100u + unsigned(w.kind)))
            sc.ack(-1, clock);
    }
    number("ChargeLimitPercent", sf.limit);
    flag("ChargeLimitHeld", sc.held);
    flag("InputSuspended", sc.inputSuspended);
    if (sc.lastOpcode) {
        number("StandardLastWriteOpcode", sc.lastOpcode);
        number("StandardLastWriteProperty", sc.lastProperty);
        number("StandardLastWriteValue", sc.lastValue);
        number("StandardLastWriteResult", uint32_t(sc.lastResult));
    }
}

}  // namespace baldurpower
