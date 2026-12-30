// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal declarations shared across BaldurPower translation units.
#pragma once

#include "PowerSource.h"
#include "BaldurPowerBoard.h"
#include "Sm8750AdspContract.h"
#include "UsbcObservation.h"
#include "PortEvents.h"
#include "UsbcPan.h"
#include "ChargeModel.h"
#include "BaldurStandardCharge.h"
#include "ChargeControls.h"
#include "PumpLink.h"
#include "PenLink.h"
#include "UsbcWake.h"
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>

namespace baldurpower {

constexpr uint32_t pdUp = 0x1fffffff;
constexpr unsigned slots = 32;
// While a pump session is wanted or closing the battery manager is read this often: the session takes the gauge
// on its 250 ms tick (sc8547a's attach work) and counts a reading older than 1 s as failed.
constexpr uint64_t pumpPeriodMs = 250;

struct Frame {
    uint32_t epoch, pd, size;
    uint8_t bytes[SM8750_CONTRACT_REQUEST_MAX];
};

struct Runtime {
    IOService *service;
    Sm8750AdspChannel *channel;
    IOLock *lock;
    bool registered, up, wake;
    uint32_t epoch, head, count, dropped;
    Frame inbox[slots];
};

// The charge pump driver's side (PumpLink.h). The wake-up is set without a lock, so the pump can attach before this
// driver starts; the rest is under runtime.lock.
struct PumpLinkState {
    void (*wake)(void *);
    void *ctx;
    uint32_t calls;                // wake calls in progress
    PumpStatus status;             // the session's last report: Facts::pump
    bool recheck;                  // a report changed or asked for a model run
    PumpFeed feed;                 // what the pump gets back
    uint64_t gaugeAt;              // when the oldest of the feed's gauge values was read
    PumpPower power;
};

// The pen charger driver's side (PenLink.h). Wake callback uses lock-free atomics like pumpLink;
// bridge state lives under runtime.lock and is driven solely by worker().
struct PenLinkState {
    void (*wake)(void *);
    void *ctx;
    uint32_t calls;
    PenHboostBridge bridge;
};

struct Session {
    uint32_t epoch, pd, completed, decided, decideAfter, setDone;
    // The slow fields are read once a minute; the last good value stands.
    bool cyclesKnown, authKnown;
    int32_t cycles, auth, hmac;
    bool ready, subscribe, awaitingSubscription, readingPdos, attemptedPdos, firstQuery;
    uint64_t deadline, refresh, slowRefresh, contractRefresh;
    uint64_t readAt[PbmFields];    // when each battery manager field was last answered
    PbmState battery;
    Sm8750ChargeContract contract;
    UsbcPanState port;
    ChargeModel model;
    BaldurStandardCharge standard;
};

// Core runtime & session (BaldurPower.cpp)
extern Runtime runtime;
extern Session session;
extern bool baldurMode;
extern bool baldurUcsi;
extern uint8_t baldurUcsiConnector;
extern bool portEvents;
extern unsigned chargeLimit;
extern bool inputSuspend;
extern bool pdStop;
extern bool refreshNow;
extern uint64_t asleep;
extern uint32_t relinks;

uint64_t uptimeMs();
void signal();
void flag(const char *key, bool value);
void number(const char *key, uint64_t value, unsigned bits = 32);

// Cross-driver links & USBC observation (BaldurPowerLinks.cpp)
extern IOLock *snapshotLock;
extern Sm8750UsbcObservation observation;
extern uint32_t observationGeneration;
extern uint32_t observationPD;
extern PumpLinkState pumpLink;
extern PenLinkState penLink;
extern UsbcWakeSlot usbcWake;
extern UsbcWakeTracker usbcWakeTracker;

void wakePump();
void wakePen();
void dispatchPen(const Frame &f);
void feedPump(uint64_t now);
void publishPresence();
void pumpPen(bool ready, uint64_t now);

// Charge model & telemetry (BaldurPowerCharge.cpp)
void clearMeasurements();
void connector(uint64_t now);
void sample(uint64_t now);
Facts facts(uint64_t now);
void charge(uint64_t now);
void standardCharge(uint64_t now);

}  // namespace baldurpower
