// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable KTZ8868 dual-lamp power policy, synchronous I2C apply/retry, and sleep readback formatting.
#pragma once

#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace baldurbacklight {

constexpr unsigned kBaldurMinCode12 = 16u;
constexpr unsigned kBaldurMaxCode12 = 4095u;
constexpr unsigned kBaldurDefaultCode12 = 2047u;

// Maximum HDR brightness headroom relative to SDR white in 16.16 fixed-point (1.0 = no HDR boost).
// CoreBrightness reads EDRPotentialHeadroom once when attaching; without it macOS assumes 2.0,
// raising panel drive level up to 2x and dimming SDR white proportionally (which fails to cancel
// on uncalibrated drive curves, brightening SDR white ~2.3x whenever HDR content appears).
constexpr uint32_t kEdrPotentialHeadroomFixed = 1u << 16;

// Awinic AW99706A (baldur) uses linear DC current dimming (dim-mode=1, 12-bit 0..4095).
// CoreBrightness already applies a perceptual curve when producing 16.16 fixed-point nits,
// so map nits linearly to [kBaldurMinCode12, kBaldurMaxCode12] and never turn the panel dark
// at 0 nits (display-off is handled separately via BaldurBacklightDisplay).
inline unsigned baldurNitsToCode12(uint32_t nitsFixed, uint32_t maxNitsFixed)
{
    if (maxNitsFixed == 0u || nitsFixed == 0u) return kBaldurMinCode12;
    if (nitsFixed >= maxNitsFixed) return kBaldurMaxCode12;
    const uint64_t scaled = (uint64_t(nitsFixed) * uint64_t(kBaldurMaxCode12) + uint64_t(maxNitsFixed) / 2u) /
                            uint64_t(maxNitsFixed);
    if (scaled < kBaldurMinCode12) return kBaldurMinCode12;
    if (scaled > kBaldurMaxCode12) return kBaldurMaxCode12;
    return unsigned(scaled);
}

inline uint32_t baldurCode12ToNits(unsigned code12, uint32_t maxNitsFixed)
{
    if (code12 == 0u || maxNitsFixed == 0u) return 0u;
    if (code12 >= kBaldurMaxCode12) return maxNitsFixed;
    return uint32_t((uint64_t(code12) * uint64_t(maxNitsFixed) + kBaldurMaxCode12 / 2u) / kBaldurMaxCode12);
}

// Opt-in ambient light auto-brightness controller for AW99706A (12-bit linear 16..4095).
// Consumes permille targets (0..1000, -1 to leave automatic mode) published by Sm8750Sensors
// (AutoLight.c) via callPlatformFunction("BaldurBacklightAmbient"), while keeping the macOS
// Control Center slider active as a persistent user trim offset.
inline unsigned baldurPermilleToCode12(uint32_t permille)
{
    const uint32_t p = permille > 1000u ? 1000u : permille;
    const unsigned span = kBaldurMaxCode12 - kBaldurMinCode12;
    return kBaldurMinCode12 + unsigned((uint64_t(p) * uint64_t(span) + 500u) / 1000u);
}

struct AmbientController {
    bool allowed = false;     // baldur-backlight-auto=1 boot-arg
    bool userManual = false;  // setProperties("baldur-backlight-auto", 0)
    bool haveTarget = false;
    bool automatic = false;
    uint32_t permille = 0;
    uint32_t lux = 0;
    uint32_t targets = 0;
    int32_t trimCode12 = 0;
    unsigned pendingUserCode12 = 0;

    void configure(bool enableAuto)
    {
        allowed = enableAuto;
        userManual = false;
        haveTarget = false;
        automatic = false;
        permille = 0;
        lux = 0;
        targets = 0;
        trimCode12 = 0;
        pendingUserCode12 = 0;
    }

    bool requested() const { return allowed && !userManual; }

    static unsigned clamp12(int64_t v)
    {
        if (v < int64_t(kBaldurMinCode12)) return kBaldurMinCode12;
        if (v > int64_t(kBaldurMaxCode12)) return kBaldurMaxCode12;
        return unsigned(v);
    }

    unsigned code12() const
    {
        const unsigned base = baldurPermilleToCode12(haveTarget ? permille : 0u);
        return clamp12(int64_t(base) + int64_t(trimCode12));
    }

    // Receive BaldurBacklightAmbient(permille, source, lux). Returns true when caller should apply code12().
    bool onAmbientTarget(int32_t nextPermille, uint32_t nextLux)
    {
        if (!allowed) return false;
        if (nextPermille < 0) {
            haveTarget = false;
            automatic = false;
            return false;
        }
        permille = nextPermille > 1000 ? 1000u : uint32_t(nextPermille);
        lux = nextLux;
        ++targets;
        if (userManual) return false;
        haveTarget = true;
        automatic = true;
        if (pendingUserCode12 != 0u) {
            const unsigned base = baldurPermilleToCode12(permille);
            trimCode12 = int32_t(pendingUserCode12) - int32_t(base);
            pendingUserCode12 = 0u;
        }
        return true;
    }

    // User moved brightness slider while auto-brightness is requested: preserve automatic mode
    // and record the difference as a persistent curve trim.
    void onUserSlider(unsigned userCode12)
    {
        if (!requested()) return;
        const unsigned clamped = clamp12(int64_t(userCode12));
        if (!haveTarget) {
            pendingUserCode12 = clamped;
            return;
        }
        pendingUserCode12 = 0u;
        trimCode12 = int32_t(clamped) - int32_t(baldurPermilleToCode12(permille));
    }

    // Runtime toggle via setProperties("baldur-backlight-auto", 0|1).
    // Returns true when automatic mode immediately resumes with a cached target to apply.
    bool setAutomatic(bool on)
    {
        if (!allowed) return false;
        userManual = !on;
        if (!on) {
            automatic = false;
            pendingUserCode12 = 0u;
            return false;
        }
        if (!haveTarget) return false;
        automatic = true;
        return true;
    }
};

struct LampState {
    unsigned code = 0;
    uint8_t control = 0;
    uint8_t sinks = 0;

    bool on() const { return (control & 1u) != 0u && (sinks & 0x40u) != 0u && (sinks & 0x3fu) != 0u; }
    bool fullyOff() const { return code == 0u && control == 0u && sinks == 0u; }
};

struct PolicyState {
    bool ready = false;
    bool displayPower = false;
    bool systemAwake = true;
    unsigned target = 0;
    uint64_t seq = 0;
    uint64_t appliedSeq = 0;
    uint32_t sleepSeq = 0;

    bool wantOn() const { return ready && systemAwake && displayPower && target != 0u; }
    unsigned wantCode() const { return wantOn() ? target : 0u; }
};

template <class Io>
inline bool readLampState(Io &io, unsigned i, LampState &s)
{
    uint8_t lo = 0, hi = 0;
    if (!io.read(i, 0x01u, s.control) || !io.read(i, 0x08u, s.sinks) ||
        !io.read(i, 0x04u, lo) || !io.read(i, 0x05u, hi)) {
        return false;
    }
    s.code = (unsigned(hi) << 3) | (lo & 7u);
    return true;
}

template <class Io, class SleepMs>
inline bool applyLamps(Io &io, SleepMs &&sleepMs, unsigned code, bool on, uint8_t kSinks, LampState out[2])
{
    LampState initial[2]{};
    if (!readLampState(io, 0u, initial[0]) || !readLampState(io, 1u, initial[1])) {
        return false;
    }
    bool ok = true;
    bool transition[2];
    for (unsigned i = 0; i < 2; ++i) {
        transition[i] = on ? !initial[i].on() : (initial[i].control & 1u) != 0u;
    }
    auto writeSel = [&](uint8_t reg, uint8_t value, const bool selected[2]) {
        for (unsigned i = 0; i < 2; ++i) {
            if (selected[i] && !io.write(i, reg, value)) {
                ok = false;
            }
        }
    };
    if (on && (transition[0] || transition[1])) {
        const uint8_t setup[][2] = {
            {0x02u, 0xb3u}, {0x03u, 0xebu}, {0x11u, 0x76u}, {0x15u, 0xf8u}, {0x08u, uint8_t(0x40u | kSinks)},
        };
        for (const auto &setting : setup) {
            writeSel(setting[0], setting[1], transition);
            if (!ok) return false;
        }
    }
    if (!on && (transition[0] || transition[1])) {
        writeSel(0x01u, 0u, transition);
        if (!ok) return false;
        sleepMs(9u);
    }
    const unsigned actual = on ? code : 0u;
    bool changed[2];
    for (unsigned i = 0; i < 2; ++i) {
        changed[i] = transition[i] || initial[i].code != actual;
    }
    writeSel(0x04u, uint8_t(actual & 7u), changed);
    if (!ok) return false;
    writeSel(0x05u, uint8_t(actual >> 3), changed);
    if (!ok) return false;
    if (on && (transition[0] || transition[1])) {
        sleepMs(15u);
        writeSel(0x01u, 1u, transition);
    }
    if (!on) {
        const bool enabled[2] = {initial[0].sinks != 0u, initial[1].sinks != 0u};
        writeSel(0x08u, 0u, enabled);
    }
    bool complete = ok;
    for (unsigned i = 0; i < 2; ++i) {
        if (!readLampState(io, i, out[i])) {
            complete = false;
            continue;
        }
        const uint8_t expectedSinks = on ? (transition[i] ? uint8_t(0x40u | kSinks) : initial[i].sinks) : 0u;
        if (out[i].code != actual || bool(out[i].control & 1u) != on ||
            (!on && out[i].control != 0u) || out[i].sinks != expectedSinks) {
            complete = false;
        }
    }
    return complete;
}

template <class Io, class SleepMs, class NextDesired, class OnApplied>
inline bool syncLamps(Io &io, SleepMs &&sleepMs, uint8_t kSinks, NextDesired &&nextDesired,
                      OnApplied &&onApplied, LampState readback[2], unsigned maxRetries = 2u)
{
    bool lastOk = false;
    for (;;) {
        bool ready = false, on = false;
        unsigned code = 0;
        uint64_t seq = 0;
        nextDesired(ready, code, on, seq);
        if (!ready) {
            return false;
        }
        bool done = false;
        for (unsigned attempt = 0u; attempt <= maxRetries; ++attempt) {
            done = applyLamps(io, sleepMs, code, on, kSinks, readback);
            if (done) {
                break;
            }
            bool r2 = false, on2 = false;
            unsigned c2 = 0;
            uint64_t seq2 = 0;
            nextDesired(r2, c2, on2, seq2);
            if (!r2 || seq2 != seq) {
                break;
            }
        }
        onApplied(seq, done, code, on, readback);
        lastOk = done;

        bool rNext = false, onNext = false;
        unsigned cNext = 0;
        uint64_t seqNext = 0;
        nextDesired(rNext, cNext, onNext, seqNext);
        if (!rNext || seqNext == seq) {
            break;
        }
    }
    return lastOk;
}

inline void formatSleepLine(char *buf, size_t cap, uint32_t sleepSeq, bool readOk, const LampState s[2])
{
    if (!buf || !cap) return;
    const bool off = readOk && s[0].fullyOff() && s[1].fullyOff();
    snprintf(buf, cap,
             "BaldurBacklight: sleep #%u: lamps %s (code %u/%u, control 0x%x/0x%x, sinks 0x%x/0x%x)",
             sleepSeq, off ? "off" : "ON",
             s[0].code, s[1].code,
             unsigned(s[0].control), unsigned(s[1].control),
             unsigned(s[0].sinks), unsigned(s[1].sinks));
}

}  // namespace baldurbacklight
