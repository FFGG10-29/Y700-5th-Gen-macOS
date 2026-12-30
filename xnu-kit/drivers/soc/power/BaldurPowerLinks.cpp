// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurPower cross-driver links: USB-C observation/wake, charge pump sync, pen charger hboost bridge, and presence resource.
#include "BaldurPowerInternal.h"

namespace baldurpower {

IOLock *snapshotLock;
Sm8750UsbcObservation observation;
uint32_t observationGeneration;
uint32_t observationPD;
PumpLinkState pumpLink;
PenLinkState penLink;
UsbcWakeSlot usbcWake;
UsbcWakeTracker usbcWakeTracker;

extern "C" void sm8750_usbc_observation(Sm8750UsbcObservation *out) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    *out = {};
    if (!lock) return;
    uint32_t pd = 1;
    if (!baldurMode && sm8750_qrtr_charger_pd(&pd) != pdUp) return;
    IOLockLock(lock);
    if (runtime.up && (baldurMode || pd == observationPD)) *out = observation;
    IOLockUnlock(lock);
}

// Every field, so a change of any reaches the other side: a field added to ChargePump.h is added here too.
void wakePump() {
    __atomic_add_fetch(&pumpLink.calls, 1, __ATOMIC_SEQ_CST);
    void (*wake)(void *) = __atomic_load_n(&pumpLink.wake, __ATOMIC_SEQ_CST);
    void *ctx = __atomic_load_n(&pumpLink.ctx, __ATOMIC_SEQ_CST);
    if (wake) wake(ctx);
    __atomic_sub_fetch(&pumpLink.calls, 1, __ATOMIC_SEQ_CST);
}

extern "C" bool baldur_power_pump_attach(void (*wake)(void *), void *ctx) {
    if (!wake || __atomic_load_n(&pumpLink.wake, __ATOMIC_SEQ_CST)) return false;
    __atomic_store_n(&pumpLink.ctx, ctx, __ATOMIC_SEQ_CST);
    __atomic_store_n(&pumpLink.wake, wake, __ATOMIC_SEQ_CST);
    return true;
}

extern "C" void baldur_power_pump_detach(void) {
    __atomic_store_n(&pumpLink.wake, nullptr, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&pumpLink.calls, __ATOMIC_SEQ_CST)) IODelay(10);
}

void wakePen() {
    __atomic_add_fetch(&penLink.calls, 1, __ATOMIC_SEQ_CST);
    void (*wake)(void *) = __atomic_load_n(&penLink.wake, __ATOMIC_SEQ_CST);
    void *ctx = __atomic_load_n(&penLink.ctx, __ATOMIC_SEQ_CST);
    if (wake) wake(ctx);
    __atomic_sub_fetch(&penLink.calls, 1, __ATOMIC_SEQ_CST);
}

extern "C" bool baldur_power_pen_attach(void (*wake)(void *), void *ctx) {
    if (!wake || __atomic_load_n(&penLink.wake, __ATOMIC_SEQ_CST)) return false;
    __atomic_store_n(&penLink.ctx, ctx, __ATOMIC_SEQ_CST);
    __atomic_store_n(&penLink.wake, wake, __ATOMIC_SEQ_CST);
    return true;
}

extern "C" void baldur_power_pen_detach(void) {
    __atomic_store_n(&penLink.wake, nullptr, __ATOMIC_SEQ_CST);
    // Drain any in-progress wake callback using the same 10 us spin as baldur_power_pump_detach (BaldurPower.cpp).
    while (__atomic_load_n(&penLink.calls, __ATOMIC_SEQ_CST)) IODelay(10);
}

extern "C" bool sm8750_usbc_wake_attach(void (*wake)(void *), void *ctx) {
    return usbcWake.attach(wake, ctx);
}

extern "C" void baldur_power_pump_sync(const PumpStatus *status, bool recheck, PumpFeed *out) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    *out = {};
    out->gaugeAgeMs = UINT32_MAX;
    if (!lock) return;
    const uint64_t now = uptimeMs();
    IOLockLock(lock);
    // A changed report or the session's request runs the model at once (a refresh cycle, then a decision).
    if (recheck || *status != pumpLink.status) {
        pumpLink.recheck = true;
        signal();
    }
    pumpLink.status = *status;
    *out = pumpLink.feed;
    if (out->gaugeKnown)
        out->gaugeAgeMs = now - pumpLink.gaugeAt < UINT32_MAX ? uint32_t(now - pumpLink.gaugeAt) : UINT32_MAX;
    IOLockUnlock(lock);
}

extern "C" void baldur_power_pump_power(const PumpPower *power) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    pumpLink.power = *power;
    IOLockUnlock(lock);
}

extern "C" uint32_t baldur_power_pen_hboost_request(uint8_t code) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    if (!lock) return 0;
    IOLockLock(lock);
    const uint32_t seq = penLink.bridge.submit(code);
    signal();
    IOLockUnlock(lock);
    return seq;
}

extern "C" void baldur_power_pen_hboost_state(PenHboostState *out) {
    IOLock *lock = __atomic_load_n(&snapshotLock, __ATOMIC_ACQUIRE);
    *out = {};
    if (!lock) return;
    IOLockLock(lock);
    *out = penLink.bridge.snapshot();
    IOLockUnlock(lock);
}

void dispatchPen(const Frame &f) {
    uint32_t retCode = 0;
    if (!decodePenHboostResp(f.bytes, f.size, &retCode)) return;
    IOLockLock(runtime.lock);
    const bool notify = penLink.bridge.onReply(retCode);
    IOLockUnlock(runtime.lock);
    if (notify) wakePen();
}

/* The pump's side of each pass: the model's want and the gauge as the
 * Linux pump driver reads it through qcom_battmgr (capacity truncated to a
 * percent, the temperature rounded to 0.1 C; no voltage, an impossible
 * capacity or the firmware's invalid current is no reading). A changed want
 * wakes the pump thread, outside the lock. */
void feedPump(uint64_t now) {
    const PbmState &b = session.battery;
    const int32_t *v = b.value;
    auto has = [&](int field) { return pagani_bm_has(&b, field) != 0; };
    PumpFeed feed = {};
    feed.want = session.model.pumpWant;
    feed.gaugeKnown = session.ready && has(PbmCapacity) && has(PbmVoltage) && has(PbmCurrent) &&
        has(PbmTemperature) && v[PbmVoltage] > 0 && v[PbmCapacity] >= 0 && v[PbmCapacity] <= 10000 &&
        v[PbmCurrent] != INT32_MIN;
    uint64_t at = now;
    if (feed.gaugeKnown) {
        const int32_t t = v[PbmTemperature];   // 0.01 C
        feed.soc = v[PbmCapacity] / 100;
        feed.temp = t >= 0 ? (t + 5) / 10 : (t - 5) / 10;
        feed.mv = v[PbmVoltage] / 1000;
        feed.ma = int32_t(-int64_t(v[PbmCurrent]) / 1000);   // the firmware reports discharge positive
        const int gauge[] = {PbmCapacity, PbmVoltage, PbmCurrent, PbmTemperature};
        for (int g : gauge) if (session.readAt[g] < at) at = session.readAt[g];
    }
    IOLockLock(runtime.lock);
    const bool changed = feed.want != pumpLink.feed.want;
    pumpLink.feed = feed;
    pumpLink.gaugeAt = at;
    IOLockUnlock(runtime.lock);
    if (changed) wakePump();
}

// The port for Sm8750Dwc3 (UsbcPresence), after each pass: a committed status stands until a failure, a link change or a change
// indication invalidates it, so a refresh or a repeated reply leaves the word as it is.
void publishPresence() {
    static uint32_t *word;
    if (!word) {
        const uint32_t unknown = 0;
        OSData *d = OSData::withBytes(&unknown, sizeof unknown);
        if (!d) return;
        word = static_cast<uint32_t *>(const_cast<void *>(d->getBytesNoCopy()));
        IOService::publishResource(UsbcPresence::kResource, d);
        d->release();
    }
    const Sm8750ChargeContract &c = session.contract;
    __atomic_store_n(word, UsbcPresence::next(*word, c.status_valid, c.connected), __ATOMIC_RELEASE);
}

void pumpPen(bool ready, uint64_t now) {
    IOLockLock(runtime.lock);
    const PenHboostBridge::Action act = penLink.bridge.nextAction(ready, now);
    IOLockUnlock(runtime.lock);
    bool notify = act.notify;
    if (act.send) {
        uint8_t bytes[kPenHboostMsgBytes];
        encodePenHboostReq(bytes, act.code);
        const int rc = sm8750_adsp_send(runtime.channel, bytes, sizeof bytes);
        if (rc) {
            IOLockLock(runtime.lock);
            if (penLink.bridge.onSendResult(act.seq, act.code, rc)) notify = true;
            IOLockUnlock(runtime.lock);
        }
    }
    if (notify) wakePen();
}

}  // namespace baldurpower
