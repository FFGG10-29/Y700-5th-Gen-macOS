// SPDX-License-Identifier: BSD-2-Clause-Patent
// Event-driven UCSI observation wake slot and change tracker shared between BaldurPower and Sm8750UsbHost, and the USB-C presence
// word BaldurPower publishes for Sm8750Dwc3.
#pragma once
#include <stdint.h>
#ifdef KERNEL
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <kern/sched_prim.h>
#endif

namespace baldurpower {

// The port as UCSI last confirmed it, in one word BaldurPower's worker alone writes (on IOResources as kResource): bits 1:0 the
// state, bits 31:2 the detaches, each a port read empty after a partner or after not knowing. Known: a committed connector status
// stands (no failure, link change or change indication since). Sm8750Dwc3 ends its session at a detach, as Linux's dwc3-qcom does
// when the role leaves device; a refresh or a repeated status changes nothing.
struct UsbcPort;

struct UsbcPresence {
    static constexpr const char *kResource = "BaldurUsbcPresence";
    static constexpr const char *kResource2 = "BaldurUsbcPresence2";
    static constexpr uint32_t kUnknown = 0, kEmpty = 1, kPartner = 2;

    static uint32_t next(uint32_t word, bool known, bool connected)
    {
        const uint32_t state = !known ? kUnknown : connected ? kPartner : kEmpty;
        return ((word & ~3u) + (state == kEmpty && (word & 3u) != kEmpty ? 4u : 0u)) | state;
    }
    static uint32_t detaches(uint32_t word) { return word >> 2; }
    static bool empty(uint32_t word) { return (word & 3u) == kEmpty; }

    struct PhysicalPair {
        bool port1Valid = false, port1Connected = false;
        bool port2Valid = false, port2Connected = false;
    };

    // Map primary (c.connector) and sibling snapshots to physical connector 1 (BaldurUsbcPresence)
    // and physical connector 2 (BaldurUsbcPresence2), preserving connector=1 default and swapping
    // when baldur-ucsi-connector=2 is configured.
    static PhysicalPair mapPhysical(uint8_t primaryConnector,
                                    bool primaryValid, bool primaryConnected,
                                    bool otherValid, bool otherConnected)
    {
        if (primaryConnector == 2)
            return {otherValid, otherConnected, primaryValid, primaryConnected};
        return {primaryValid, primaryConnected, otherValid, otherConnected};
    }

#ifdef KERNEL
    static inline bool read(uint32_t *word, uint8_t connector = 1);
#endif
};

struct UsbcPort {
    uint32_t word;
    volatile uint32_t *waiter;

#ifdef KERNEL
    static UsbcPort *findPort(uint8_t connector = 1)
    {
        if (connector == 2) {
            static UsbcPort *published2;
            UsbcPort *p = __atomic_load_n(&published2, __ATOMIC_ACQUIRE);
            if (!p)
                if (OSData *d = OSDynamicCast(OSData, IOService::getResourceService()->getProperty(UsbcPresence::kResource2)))
                    if (d->getLength() == sizeof(UsbcPort)) {
                        p = static_cast<UsbcPort *>(const_cast<void *>(d->getBytesNoCopy()));
                        __atomic_store_n(&published2, p, __ATOMIC_RELEASE);
                    }
            return p;
        }
        static UsbcPort *published;
        UsbcPort *p = __atomic_load_n(&published, __ATOMIC_ACQUIRE);
        if (!p)
            if (OSData *d = OSDynamicCast(OSData, IOService::getResourceService()->getProperty(UsbcPresence::kResource)))
                if (d->getLength() == sizeof(UsbcPort)) {
                    p = static_cast<UsbcPort *>(const_cast<void *>(d->getBytesNoCopy()));
                    __atomic_store_n(&published, p, __ATOMIC_RELEASE);
                }
        return p;
    }
    static UsbcPort *find() { return findPort(1); }
    uint32_t read() const { return __atomic_load_n(&word, __ATOMIC_ACQUIRE); }
    // Register wake counter word before reading so attach/detach transitions never miss a wakeup.
    void follow(volatile uint32_t *wake) { __atomic_store_n(&waiter, wake, __ATOMIC_SEQ_CST); }
    void publish(uint32_t nextWord)
    {
        const uint32_t prev = __atomic_load_n(&word, __ATOMIC_RELAXED);
        __atomic_store_n(&word, nextWord, __ATOMIC_SEQ_CST);
        if (nextWord != prev)
            if (volatile uint32_t *w = __atomic_load_n(&waiter, __ATOMIC_SEQ_CST)) {
                __atomic_add_fetch(w, 1u, __ATOMIC_RELEASE);
                thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(w)));
            }
    }
#endif
};

#ifdef KERNEL
inline bool UsbcPresence::read(uint32_t *word, uint8_t connector)
{
    UsbcPort *p = UsbcPort::findPort(connector);
    *word = p ? p->read() : 0u;
    return p != nullptr;
}
#endif

struct UsbcWakeKey {
    bool ready = false;
    bool valid = false;
    uint32_t pd = 0;
    uint32_t generation = 0;
    uint16_t ucsiVersion = 0;
    uint8_t connector = 0;
    uint8_t statusBytes = 0;
    uint8_t status[16] = {};

    bool operator==(const UsbcWakeKey &o) const
    {
        if (ready != o.ready || valid != o.valid || pd != o.pd || generation != o.generation ||
            ucsiVersion != o.ucsiVersion || connector != o.connector || statusBytes != o.statusBytes)
            return false;
        for (unsigned i = 0; i < 16; ++i)
            if (status[i] != o.status[i]) return false;
        return true;
    }
    bool operator!=(const UsbcWakeKey &o) const { return !(*this == o); }
};

struct UsbcWakeTracker {
    bool initialized = false;
    UsbcWakeKey last{};

    bool observe(const UsbcWakeKey &next)
    {
        if (!initialized || next != last) {
            initialized = true;
            last = next;
            return true;
        }
        return false;
    }
};

struct UsbcWakeSlot {
    uint32_t claimed = 0;
    void (*wake)(void *) = nullptr;
    void *ctx = nullptr;

    bool attach(void (*fn)(void *), void *arg)
    {
        if (!fn) return false;
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&claimed, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            return false;
        ctx = arg;
        __atomic_store_n(&wake, fn, __ATOMIC_RELEASE);
        return true;
    }

    void notify()
    {
        void (*fn)(void *) = __atomic_load_n(&wake, __ATOMIC_ACQUIRE);
        if (fn) fn(ctx);
    }
};

}  // namespace baldurpower
