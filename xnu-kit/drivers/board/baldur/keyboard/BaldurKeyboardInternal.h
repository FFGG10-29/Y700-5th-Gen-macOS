// SPDX-License-Identifier: GPL-2.0-only
// Internal declarations shared across BaldurKeyboard translation units.
#pragma once

#include "KeyState.h"
#include "CoverAttach.h"
#include "TrackpadFeatures.h"
#include "KeyboardBoard.h"
#include <IOKit/IOLocks.h>
#include "HidReports.h"
#include "KeyboardUart.h"
#include "ChargerService.h"
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern "C" void sm8750_cpu_input_boost(void);
extern "C" void sm8750_gpu_input_boost(void);

namespace baldurkbd_int {

struct Pending {
    uint8_t command, sub, payload[255];
    unsigned length;
    uint16_t crc;
    bool echo, reply;
    uint8_t wire[32], failure[32];
    unsigned size, matched, longest;
    void observe(uint8_t byte) {
        if (!size) return;
        while (matched && wire[matched] != byte) matched = failure[matched - 1];
        if (wire[matched] == byte) ++matched;
        if (matched > longest) longest = matched;
        if (matched == size) matched = failure[matched - 1];
    }
};

struct ControlReceipt {
    unsigned powerCycle, powerMs, txId, txMs;
    unsigned command, length, lastCommand, waiting, matched;
    int sub, state, result;
};

struct CapsTransfer {
    unsigned tx;
    uint64_t generation;
    unsigned heartbeat;
    bool target, output;
    int previous;
};

struct CapsReceipt {
    unsigned tx;
    uint64_t generation;
    unsigned heartbeat;
    bool value;
};

struct Session {
    IOService *owner;
    baldurwire::Parser parser;
    baldurwire::KeyState keys;
    bool hallClosed, touchRxErr;
    uint64_t touchEpoch, lastTouchRx;
    baldurmt::FrameClock touchClock;
    unsigned featureGets, featureSets, featureFailures;
    uint8_t lastKeys[9], lastMedia[5];
    Pending pending;
    bool synced, heartbeat, restarted, online, capsSeen;
    unsigned frames, syncs, heartbeats, keyPackets, touchPackets, reports, echoes, replies, attachments;
    unsigned rxBytes, failedReports, ledEchoes, ledFailures, powerCycles;
    unsigned touchOffline, touchRejected, touchDelivered, touchFailures;
    uint8_t rejectedTouch[255];
    unsigned rejectedTouchLength;
    unsigned hostFrames, unmatchedHost, passthroughFrames, versionFrames, generalFrames, awakeFrames, otherFrames, txAttempts, txCompleted;
    ControlReceipt control[6];
    unsigned receipts, publishedReceipts, lastCommand;
    uint64_t powerOn, txStarted;
    bool traceTransfers, versionObserved, ledObserved;
    bool knownVersion, knownAwake, businessEcho;
    unsigned controlTxFailures, controlEchoTimeouts, controlReplyTimeouts;
    baldurcharger::State charger;
    CapsTransfer sent, echoed;
    CapsReceipt fresh, changed;
    bool awaitHeartbeat, awaitChange;
    uint64_t lastRx;
    // The cover's touchpad switch: last reported byte, the byte in this power
    // cycle's sync, -1 while unknown; changes and 0x3b/0x0c reports seen.
    int touchpadState, touchpadAtSync;
    unsigned touchpadChanges, touchpadReports, heartbeatLength;
    bool touchpadOnSent;
    baldurwire::AttachState attach;
    baldurwire::TouchpadPolicy touchpadPolicy;
};

extern Session session;
inline Session &coverSession() { return session; }

}  // namespace baldurkbd_int

class BaldurCoverHID : public IOHIDDevice {
    OSDeclareDefaultStructors(BaldurCoverHID);
public:
    bool trackpad;
    IOLock *featureLock = nullptr;
    IOBufferMemoryDescriptor *input = nullptr;
    baldurmt::Trackpad pad{};
    bool closed = false;
    unsigned modeGeneration = 0, observedGeneration = 0;

    void free() override;
    IOReturn feature(IOMemoryDescriptor *report, IOOptionBits options, bool write);
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **desc) const override;
    OSString *newTransportString() const override { return OSString::withCString(trackpad ? "USB" : "Serial"); }
    OSString *newManufacturerString() const override { return OSString::withCString("OnePlus"); }
    OSString *newProductString() const override { return OSString::withCString(trackpad ? "OnePlus Pad 2 Pro Keyboard Touchpad" : "OnePlus Pad 2 Pro Keyboard"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(trackpad ? 0x05ac : 0x22d9, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(trackpad ? 0x0265 : 0x3869, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x880000u + unsigned(trackpad), 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(1, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(trackpad ? 2 : 6, 32); }
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override;
};

namespace baldurkbd_int {

extern BaldurCoverHID *devices[2];
extern volatile int32_t attachSim;

void registerAttachSimSysctl();
uint64_t capsRequest();
void phase(const char *name);
void setCoverAttached(bool attached);
void syncAttachSim();
void count(const char *name, uint64_t v);
void counts();
bool deliverTouch(const baldurwire::Contacts &last, const baldurwire::Contacts &now);
void releaseTouch();
void syncTouchMode();
bool touchEnabled();
void sendKeys();
void drainInject();
void releaseInput();
void removeHids();
bool publishHids();

}  // namespace baldurkbd_int
