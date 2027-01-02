// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standard qcom_battmgr charge-limit (bypass) and input-suspend controller for
// baldurMode (Lenovo SM8850 PMIC_RTR_SOCCP_APPS, no_vendor = 1).
//
// Strictly uses only standard Qualcomm battery/USB properties allowed across
// all layouts in BatteryBattmgr.c:
//   - PBM_OP_BATTERY_SET (0x31), PbmPropChargeControlLimit (10): battery FCC (uA)
//   - PBM_OP_USB_SET     (0x33), PbmPropUsbInputLimit      (5) : USB ICL (uA)
// No Oplus vendor opcodes or charge-pump levers are ever emitted.
#pragma once
#include <stdint.h>
#include "protocol/BatteryBattmgr.h"

namespace baldurpower {

struct StandardFacts {
    bool online = false;
    bool full = false;
    bool capacityKnown = false;
    uint32_t capacity = 0;       // hundredths of a percent (0..10000)
    bool fccKnown = false;
    uint32_t fccUA = 0;
    bool fccMaxKnown = false;
    uint32_t fccMaxUA = 0;
    unsigned limit = 0;          // 0 or 55..100 (%)
    bool inputSuspend = false;   // baldur-input-suspend
    bool stop = false;           // driver stop / shutdown: restore defaults
};

struct StandardWrite {
    enum class Kind : uint8_t { Fcc = 0, Icl = 1 };
    bool valid = false;
    Kind kind = Kind::Fcc;
    bool hold = false;
    uint32_t opcode = 0;
    uint32_t property = 0;
    uint32_t value = 0;
};

struct BaldurStandardCharge {
    static constexpr unsigned kLimitMin = 55;
    static constexpr unsigned kLimitMax = 100;
    static constexpr unsigned kLimitDelta = 5;
    // On Lenovo TB-323FU (Kaanapali SoCCP), writing 0 uA to BATT_CHG_CTRL_LIM drops USB PD
    // to 5 V and can latch the charger firmware in "Not charging" even after restoring FCC.
    // 100 mA keeps the 9 V PD contract alive while holding pack current near zero.
    static constexpr uint32_t kHoldFccUA = 100000u;
    static constexpr uint32_t kLiftVote = 0xffffffffu;
    static constexpr uint64_t kRetryMs = 4000;

    bool held = false;
    bool fccTouched = false;
    uint32_t fccSavedUA = 0;
    bool iclTouched = false;
    bool inputSuspended = false;
    bool inFlight = false;
    StandardWrite pending = {};
    uint64_t retryAt[2] = {};
    int32_t lastResult = 0;
    uint32_t lastOpcode = 0, lastProperty = 0, lastValue = 0;

    static bool validLimit(unsigned n) { return n == 0 || (n >= kLimitMin && n <= kLimitMax); }

    uint32_t holdFccUA(const StandardFacts &f) const {
        if (f.fccMaxKnown && f.fccMaxUA > 0 && f.fccMaxUA < kHoldFccUA) return f.fccMaxUA;
        return kHoldFccUA;
    }

    uint32_t restoreFccUA(const StandardFacts &f) const {
        if (f.fccMaxKnown && f.fccMaxUA > 0) return f.fccMaxUA;
        if (fccSavedUA > 0) return fccSavedUA;
        return kLiftVote;
    }

    // Hold a CPU PM assertion while actively charging on AC so s2idle cannot stall
    // overnight charging; release once full, held at the charge limit, suspended, or unplugged.
    bool wantKeepAwake(const StandardFacts &f) const {
        return !f.stop && !f.inputSuspend && f.online && !held && !f.full;
    }

    void transportReset() {
        inFlight = false;
    }

    void firmwareReset() {
        inFlight = false;
        held = false;
        fccTouched = false;
        iclTouched = false;
        inputSuspended = false;
        retryAt[0] = retryAt[1] = 0;
    }

    void ack(int32_t result, uint64_t now) {
        if (!inFlight) return;
        const StandardWrite w = pending;
        inFlight = false;
        lastResult = result;
        lastOpcode = w.opcode;
        lastProperty = w.property;
        lastValue = w.value;
        if (result == 0) {
            if (w.kind == StandardWrite::Kind::Fcc) {
                fccTouched = w.hold;
            } else {
                inputSuspended = w.hold;
                iclTouched = inputSuspended;
            }
        } else {
            retryAt[unsigned(w.kind)] = now + kRetryMs;
        }
    }

    StandardWrite decide(const StandardFacts &f, uint64_t now) {
        if (inFlight) return {};
        auto ready = [&](StandardWrite::Kind k) { return now >= retryAt[unsigned(k)]; };

        if (!fccTouched) {
            if (f.fccMaxKnown && f.fccMaxUA > 0) fccSavedUA = f.fccMaxUA;
            else if (f.fccKnown && f.fccUA > 0) fccSavedUA = f.fccUA;
        }

        if (f.stop) {
            held = false;
            if (iclTouched && ready(StandardWrite::Kind::Icl)) {
                return issue(StandardWrite::Kind::Icl, false, PBM_OP_USB_SET, PbmPropUsbInputLimit, kLiftVote);
            }
            if (fccTouched && ready(StandardWrite::Kind::Fcc)) {
                return issue(StandardWrite::Kind::Fcc, false, PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, restoreFccUA(f));
            }
            return {};
        }

        // 1. Standard USB input suspend (baldur-input-suspend).
        if (f.inputSuspend && f.online) {
            if (!inputSuspended && ready(StandardWrite::Kind::Icl)) {
                return issue(StandardWrite::Kind::Icl, true, PBM_OP_USB_SET, PbmPropUsbInputLimit, 0);
            }
        } else if (iclTouched && ready(StandardWrite::Kind::Icl)) {
            return issue(StandardWrite::Kind::Icl, false, PBM_OP_USB_SET, PbmPropUsbInputLimit, kLiftVote);
        }

        // 2. Standard charge limit with 5% hysteresis (baldur-charge-limit).
        if (!f.online) {
            held = false;
        } else if (f.capacityKnown) {
            held = validLimit(f.limit) && f.limit != 0 && f.limit < kLimitMax &&
                (f.capacity >= f.limit * 100u ||
                 (held && f.capacity >= (f.limit - kLimitDelta) * 100u));
        }

        if (f.online && held) {
            const uint32_t holdUA = holdFccUA(f);
            const bool needHold = !fccTouched || (f.fccKnown && f.fccUA != holdUA);
            if (needHold && ready(StandardWrite::Kind::Fcc)) {
                return issue(StandardWrite::Kind::Fcc, true, PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, holdUA);
            }
        } else if ((fccTouched || (f.online && f.fccKnown && f.fccUA == 0)) && ready(StandardWrite::Kind::Fcc)) {
            return issue(StandardWrite::Kind::Fcc, false, PBM_OP_BATTERY_SET, PbmPropChargeControlLimit, restoreFccUA(f));
        }

        return {};
    }

private:
    StandardWrite issue(StandardWrite::Kind k, bool hold, uint32_t op, uint32_t prop, uint32_t val) {
        pending = {true, k, hold, op, prop, val};
        inFlight = true;
        return pending;
    }
};

} // namespace baldurpower
