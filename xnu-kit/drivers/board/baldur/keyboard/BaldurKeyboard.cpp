// SPDX-License-Identifier: GPL-2.0-only
// Pogo attach, echo/reply, version, LEDs and report formats follow the Baldur
// Linux keyboard driver at 658c139dd9f3f51acd019545febb65f7a7956be2.
// The standard IOHIDDevice publication/report pattern follows BaldurKeyboard
// (UniXNU-xiaomipad8pro 3365412ecd7bfe63fd7a7c83e309a25c8bec6119).
#include "BaldurKeyboardInternal.h"

namespace baldurkbd_int {

Session session;

namespace {

volatile uint32_t sleepWant, sleepDone;

void frame(const uint8_t *f) {
    const unsigned cmd = f[3], n = f[4]; const uint8_t *d = f + 5;
    Pending &p = session.pending;
    if (f[1] == baldurwire::host && f[2] == baldurwire::cover) {
        ++session.hostFrames;
        if (p.command == cmd && p.crc == (unsigned(d[n]) << 8 | d[n + 1])) {
            if (!p.echo) ++session.echoes;
            p.echo = true;
        } else ++session.unmatchedHost;
        return;
    }
    if (f[1] != baldurwire::cover || f[2] != baldurwire::host) return;
    ++session.frames; session.lastRx = balduruart::milliseconds();
    const bool matches = p.command && cmd == unsigned(p.command) + 1 && n && d[0] == p.sub;
    auto touchpad = [](int v) {
        if (v < 0) return;
        if (session.touchpadState >= 0 && v != session.touchpadState) ++session.touchpadChanges;
        if (v == 1) releaseTouch();
        session.touchpadState = v;
    };
    if (cmd == 0x2f && n >= 3 && d[1] == 2) {
        const int v = baldurwire::touchpadDisabled(d, n);
        if (d[0] == 1 && v >= 0 && session.touchpadAtSync < 0) session.touchpadAtSync = v;
        if (d[0] == 5) session.heartbeatLength = n;
        touchpad(v);
    }
    if (cmd == 0x39 || cmd == 0x3b) {
        if (cmd == 0x39) {
            ++session.passthroughFrames;
            if (n && d[0] == 8) ++session.versionFrames;
        } else {
            ++session.generalFrames;
            const int v = baldurwire::touchpadStatus(d, n);
            if (v >= 0) { ++session.touchpadReports; session.touchpadPolicy.onUserToggle(v); touchpad(v); }
        }
        const bool lcdState = cmd == 0x3b && n == 4 && d[0] == 2 && d[1] == 2;
        if (lcdState && d[2] == 0 && d[3] == 1) ++session.awakeFrames;
        // Record only the control header and the documented LCD result.
        // The worker publishes the snapshots after releasing the serial bus.
        if (session.traceTransfers && session.receipts < sizeof(session.control) / sizeof(session.control[0])) {
            auto &r = session.control[session.receipts++];
            r.powerCycle = session.powerCycles; r.powerMs = unsigned(session.lastRx - session.powerOn);
            r.command = cmd; r.sub = n ? int(d[0]) : -1; r.length = n;
            r.state = lcdState ? int(d[2]) : -1; r.result = lcdState ? int(d[3]) : -1;
            r.lastCommand = session.lastCommand; r.txId = r.lastCommand ? session.txAttempts : 0;
            r.txMs = r.lastCommand ? unsigned(session.lastRx - session.txStarted) : 0;
            r.waiting = p.command; r.matched = matches;
        }
    } else if (cmd != 0x2f && cmd != 1 && cmd != 2 && cmd != 3) ++session.otherFrames;
    if (matches) {
        if (!p.reply) ++session.replies;
        p.reply = true; p.length = n; memcpy(p.payload, d, n);
    }
    if (cmd == 0x2f && n >= 3 && d[1] == 2 && (d[0] == 1 || d[0] == 5)) {
        ++session.syncs;
        if (!session.synced) {
            session.synced = true; setCoverAttached(true);
            count("CoverSyncUptimeMS", session.lastRx);
            if (!session.charger.ready) session.owner->setProperty("CoverControlPhase", "waiting for ADSP charger domain");
            // Publish before processing the next frame in the same RX completion.
            if (!session.online && !publishHids()) phase("HID publication failed");
        }
        if (d[0] == 1 && session.heartbeat) {
            session.restarted = true; session.heartbeat = false;
            session.awaitHeartbeat = session.awaitChange = false; releaseInput();
        }
        if (d[0] == 5) {
            session.heartbeat = true; ++session.heartbeats; session.capsSeen = d[2] & 1;
            if (session.awaitHeartbeat || (session.awaitChange && session.capsSeen == session.sent.target)) {
                const CapsReceipt r = {session.sent.tx, session.sent.generation, session.heartbeats, session.capsSeen};
                if (session.awaitHeartbeat) { session.fresh = r; session.awaitHeartbeat = false; }
                if (session.awaitChange && session.capsSeen == session.sent.target) {
                    session.changed = r; session.awaitChange = false;
                }
            }
            if (devices[1] && baldurmt::shouldReleaseOnHeartbeat(devices[1]->pad.delivered, session.touchRxErr,
                                                                session.lastTouchRx, session.lastRx))
                releaseInput();
        }
        return;
    }
    if (!session.online) { if (cmd == 3) ++session.touchOffline; return; }
    if (cmd == 1 && n >= 8) {
        if (!session.keys.applyKeyboard(d, session.hallClosed)) return;
        ++session.keyPackets;
        sendKeys();
    } else if (cmd == 2 && n >= 4) {
        if (!session.keys.applyConsumer(d, session.hallClosed)) return;
        ++session.keyPackets;
        sendKeys();
    } else if (cmd == 3) {
        if (!touchEnabled()) { ++session.touchOffline; return; }
        auto publish = [](const baldurwire::Contacts &next) {
            devices[1]->pad.publish(next, deliverTouch);
        };
        if (devices[1]->pad.raw.update(d, n, publish)) {
            ++session.touchPackets;
            session.lastTouchRx = session.lastRx;
            session.touchRxErr = false;
        } else {
            ++session.touchRejected; session.rejectedTouchLength = n;
            memcpy(session.rejectedTouch, d, n);
        }
    }
}

void drain() {
    uint8_t scratch[256]; unsigned n;
    while ((n = balduruart::read(scratch, sizeof(scratch))) != 0) {
        session.rxBytes += n;
        for (unsigned i = 0; i < n; ++i) {
            if (session.traceTransfers && session.pending.command) session.pending.observe(scratch[i]);
            const unsigned errBefore = session.parser.crcErrors + session.parser.badTail;
            if (session.parser.push(scratch[i])) frame(session.parser.frame);
            else if (session.parser.crcErrors + session.parser.badTail != errBefore &&
                     devices[1] && devices[1]->pad.delivered.occupied())
                session.touchRxErr = true;
        }
    }
}

enum class Result { okay, tx, echo, reply, unavailable };
Result transfer(uint8_t cmd, const uint8_t *data, unsigned n, bool reply, const CapsTransfer *caps = nullptr) {
    if (session.restarted || !session.synced || !baldurcharger::stillReady(session.charger)) return Result::unavailable;
    if (caps) {
        session.sent = *caps;
        session.awaitHeartbeat = session.awaitChange = false;
    }
    Pending &p = session.pending;
    p = {}; p.command = cmd; p.sub = data[0];
    const unsigned bytes = baldurwire::emit(p.wire, cmd, data, n, p.crc);
    const bool firstVersion = session.traceTransfers && cmd == 0x38 && !session.versionObserved;
    const bool led = cmd == 0x20 && data[0] == 0x0d;
    const bool sampleLed = session.traceTransfers && led && !session.ledObserved;
    const bool observe = firstVersion || sampleLed;
    if (observe) {
        if (firstVersion) session.versionObserved = true;
        p.size = bytes;
        for (unsigned i = 1, prefix = 0; i < bytes; ++i) {
            while (prefix && p.wire[i] != p.wire[prefix]) prefix = p.failure[prefix - 1];
            if (p.wire[i] == p.wire[prefix]) ++prefix;
            p.failure[i] = uint8_t(prefix);
        }
    }
    const unsigned before = session.rxBytes;
    balduruart::TxObservation snapshot = {};
    const auto rxIrqBefore = observe ? balduruart::rxIrqs() : balduruart::RxIrqObservation{};
    session.lastCommand = cmd; session.txStarted = balduruart::milliseconds();
    if (cmd == 0x38 && !session.owner->getProperty("FirstControlUptimeMS")) count("FirstControlUptimeMS", session.txStarted);
    ++session.txAttempts;
    const uint64_t request = session.traceTransfers ? capsRequest() : 0;
    const unsigned startHeartbeat = session.heartbeats;
    const int startBit = session.heartbeat ? int(session.capsSeen) : -1;
    bool txDone = bytes && balduruart::send(p.wire, bytes, drain, observe ? &snapshot : nullptr);
    if (txDone) ++session.txCompleted;
    if (led && txDone && !session.restarted) {
        session.awaitHeartbeat = true;
        session.awaitChange = session.sent.previous >= 0 && session.sent.previous != int(session.sent.target);
    }
    const unsigned during = session.rxBytes - before;
    auto finish = [&](Result result) {
        p.command = 0;
        if (!led) {
            if (result == Result::tx) ++session.controlTxFailures;
            if (result == Result::echo) ++session.controlEchoTimeouts;
            if (result == Result::reply) ++session.controlReplyTimeouts;
        }
        if (!session.traceTransfers) return result;
        char line[256], key[48];
        if (session.txAttempts <= 8) {
            snprintf(key, sizeof(key), "CoverTX%u", session.txAttempts);
            snprintf(line, sizeof(line), "power=%u +%ums cmd=%#x sub=%#x rc=%u rx=%u echo=%u reply=%u led-gen=%llu target=%u source=%s heartbeat=%u/%d",
                     session.powerCycles, unsigned(session.txStarted - session.powerOn), cmd, data[0], unsigned(result),
                     session.rxBytes - before, p.echo, p.reply, (unsigned long long)(led ? session.sent.generation : request >> 1),
                     led ? unsigned(session.sent.target) : unsigned(request & 1), led ? (session.sent.output ? "HID" : "heartbeat") : "none",
                     startHeartbeat, startBit);
            session.owner->setProperty(key, line);
        }
        if (firstVersion || (sampleLed && result == Result::okay)) {
            if (sampleLed) session.ledObserved = true;
            auto store = [&](const char *field) {
                snprintf(key, sizeof(key), "%s%s", firstVersion ? "FirstVersion" : "FirstLedEcho", field);
                session.owner->setProperty(key, line);
            };
            snprintf(line, sizeof(line), "rc=%u requested=%u wrote=%u done=%u us=%u irq-before=%#x irq-done=%#x status=%#x cmd=%#x gp=%u fifo=%#x ios=%#x",
                     unsigned(result), bytes, snapshot.bytes, snapshot.done, snapshot.elapsedUs, snapshot.irqAfterClear, snapshot.irqAtEnd,
                     snapshot.geniStatus, snapshot.command, snapshot.gpLength, snapshot.fifo, snapshot.ios);
            store("TX");
            snprintf(line, sizeof(line), "TX2=%#x RX3=%#x DIR83=%#x SUP85=%#x dir-io=%x/%x/%x macro=%#x out=%#x cfg=%#x word=%u pack=%#x/%#x",
                     snapshot.txCtl, snapshot.rxCtl, snapshot.directionCtl, snapshot.supplyCtl, snapshot.directionBefore,
                     snapshot.directionHigh, snapshot.directionLow, snapshot.ioMacro, snapshot.outputControl, snapshot.txCfg,
                     snapshot.wordLength, snapshot.pack0, snapshot.pack1);
            store("Pins");
            snprintf(line, sizeof(line), "dma-status=%#x dma-done=%u len-in=%u line-done=%u gp=%u", snapshot.dmaStatus,
                     snapshot.dmaDone, snapshot.dmaLenIn, snapshot.done, snapshot.gpLength);
            store("DMA");
            snprintf(line, sizeof(line), "high-to-cmd=%u high-to-dma=%u done-to-low=%u first=%u last=%u max-gap=%u us TX2-low/high/edges=%u/%u/%u RX3-low/high/edges=%u/%u/%u",
                     snapshot.highToCmdUs, snapshot.highToDmaUs, snapshot.doneToLowUs, snapshot.padFirstUs,
                     snapshot.padLastUs, snapshot.padMaxGapUs, snapshot.txPad.low, snapshot.txPad.high,
                     snapshot.txPad.changes, snapshot.rxPad.low, snapshot.rxPad.high, snapshot.rxPad.changes);
            store("PadActivity");
            snprintf(line, sizeof(line), "DIR83-input-low/high/edges=%u/%u/%u output-latch-low=%u ctl-first/last/changes=%#x/%#x/%u",
                     snapshot.directionPad.low, snapshot.directionPad.high, snapshot.directionPad.changes,
                     snapshot.directionLatchLow, snapshot.dirConfigs.first, snapshot.dirConfigs.last, snapshot.dirConfigs.changes);
            store("Direction");
            snprintf(line, sizeof(line), "SUP85-input-low/high/edges=%u/%u/%u output-latch-low=%u ctl-first/last/changes=%#x/%#x/%u",
                     snapshot.supplyPad.low, snapshot.supplyPad.high, snapshot.supplyPad.changes,
                     snapshot.supplyLatchLow, snapshot.supplyConfigs.first, snapshot.supplyConfigs.last, snapshot.supplyConfigs.changes);
            store("Supply");
            const auto irq = balduruart::rxIrqs();
            snprintf(line, sizeof(line), "force-default=%#x clk-ctrl-ro=%#x cgc=%#x loopback=%#x manual-rfr=%#x s-irq-en=%#x errors-before/after=%#x/%#x new-error-reads=%u new-overrun-reads=%u",
                     snapshot.forceDefault, snapshot.clkCtrlRo, snapshot.cgc, snapshot.loopback, snapshot.manualRfr,
                     snapshot.sIrqEnable, rxIrqBefore.errorBits, irq.errorBits, irq.errorReads - rxIrqBefore.errorReads,
                     irq.overrunReads - rxIrqBefore.overrunReads);
            store("Engine");
            snprintf(line, sizeof(line), "rx-during-tx=%u rx-through-completion=%u expected-wire-prefix=%u/%u echo=%u reply=%u",
                     during, session.rxBytes - before, p.longest, bytes, p.echo, p.reply);
            store("RX");
        }
        return result;
    };
    if (!txDone) return finish(Result::tx);
    const uint64_t echoEnd = balduruart::milliseconds() + 50;
    uint64_t replyEnd = 0;
    for (;;) {
        unsigned seen = balduruart::generation(); drain();
        const uint64_t now = balduruart::milliseconds();
        if (p.echo) {
            if (!reply || p.reply) return finish(Result::okay);
            if (!replyEnd) replyEnd = now + 100;
            if (now >= replyEnd) return finish(Result::reply);
            balduruart::wait(seen, unsigned(replyEnd - now));
        } else {
            if (now >= echoEnd) return finish(Result::echo);
            balduruart::wait(seen, unsigned(echoEnd - now));
        }
    }
}

bool version(char (&text)[65]) {
    const uint8_t query[] = {8, 1, 1};
    Result res = transfer(0x38, query, sizeof(query), true);
    const auto &p = session.pending;
    if (res != Result::okay || p.length < 3 || p.payload[1] < 2 || p.payload[1] - 1u > p.length - 2) {
        return false;
    }
    const unsigned chars = p.payload[1] - 1;
    if (chars > 64) return false;
    for (unsigned i = 0; i < chars; ++i) {
        const char c = char(p.payload[i + 2]); if (c < 32 || c > 126) return false; text[i] = c;
    }
    text[chars] = 0; return true;
}

bool awake(unsigned attempts = 3) {
    const uint8_t payload[] = {2, 1, 0};
    for (unsigned i = 0; i < attempts; ++i) {
        Result r = transfer(0x3a, payload, sizeof(payload), true);
        if (r == Result::reply && i + 1 < attempts) continue;
        const auto &p = session.pending;
        return r == Result::okay && p.length >= 4 && p.payload[2] == 0 && p.payload[3] == 1;
    }
    return false;
}

// The cover reports a touchpad switch in its sync and heartbeat packets and
// takes 0x3a/0x11 to set it (vendor pogo_keyboard_set_touch_status). macOS has
// no control for it, so each control session starts by switching the touchpad
// on; a later change reported by the cover is left alone.
void switchTouchpadOn() {
    const int before = session.touchpadState;
    const Result r = transfer(0x3a, baldurwire::touchpadOn, sizeof(baldurwire::touchpadOn), true);
    if (r == Result::unavailable) return;
    session.touchpadOnSent = true;
    const auto &p = session.pending;
    char line[128];
    snprintf(line, sizeof(line), "rc=%u ack=%d before=%d uptime=%llu junk=%u touch-headers=%u", unsigned(r),
             r == Result::okay && p.length >= 3 ? int(p.payload[2]) : -1, before, (unsigned long long)balduruart::milliseconds(),
             session.parser.junk, session.parser.touchHeaders);
    session.owner->setProperty("CoverTouchpadOn", line);
}

void clearControls(const char *state) {
    session.knownVersion = session.knownAwake = session.businessEcho = false;
    session.awaitHeartbeat = session.awaitChange = false; session.touchpadOnSent = false;
    session.sent = {}; session.echoed = {}; session.fresh = {}; session.changed = {};
    session.owner->setProperty("CoverControlReady", kOSBooleanFalse);
    session.owner->setProperty("CoverAwakeConfirmed", kOSBooleanFalse);
    session.owner->removeProperty("CoverFirmware");
    session.owner->removeProperty("FirstControlUptimeMS");
    session.owner->removeProperty("BusinessTransportReadyUptimeMS");
    session.owner->removeProperty("BusinessTransportReadyTX");
    session.owner->removeProperty("ControlReadyUptimeMS");
    session.owner->removeProperty("InitialVersionConfirmed");
    session.owner->removeProperty("InitialAwakeConfirmed");
    session.owner->removeProperty("CoverTouchpadOn");
    session.owner->setProperty("CoverControlPhase", state);
}

void queryControls(bool afterBusinessEcho = false) {
    char fw[65] = {};
    bool identified = session.knownVersion || version(fw);
    const bool awakeConfirmed = session.knownAwake || awake(afterBusinessEcho ? 1 : 3);
    // Preserve the initial handshake on a newly confirmed awake transition.
    if (!afterBusinessEcho && !identified && awakeConfirmed) identified = version(fw);
    if (session.restarted || !baldurcharger::stillReady(session.charger)) return;
    if (identified && !session.knownVersion) session.owner->setProperty("CoverFirmware", fw);
    session.knownVersion = identified; session.knownAwake = awakeConfirmed;
    if (!afterBusinessEcho) {
        session.owner->setProperty("InitialVersionConfirmed", identified ? kOSBooleanTrue : kOSBooleanFalse);
        session.owner->setProperty("InitialAwakeConfirmed", awakeConfirmed ? kOSBooleanTrue : kOSBooleanFalse);
    }
    if (identified && awakeConfirmed) count("ControlReadyUptimeMS", balduruart::milliseconds());
    session.owner->setProperty("CoverAwakeConfirmed", awakeConfirmed ? kOSBooleanTrue : kOSBooleanFalse);
    session.owner->setProperty("CoverControlReady", (identified && awakeConfirmed) ? kOSBooleanTrue : kOSBooleanFalse);
    const char *control = identified ? (awakeConfirmed ? "ready" : "awake acknowledgment missing") :
        (awakeConfirmed ? "version response missing" : "version and awake responses missing");
    session.owner->setProperty("CoverControlPhase", control);
}

bool leds(uint64_t generation, bool target, bool output) {
    const CapsTransfer caps = {session.txAttempts + 1, generation, session.heartbeats, target, output, session.heartbeat ? int(session.capsSeen) : -1};
    const uint8_t command[] = {0x0d, 4, uint8_t(target), 0, 0, 0};
    Result result = transfer(0x20, command, sizeof(command), false, &caps);
    if (result == Result::unavailable) return false;
    if (result == Result::okay) {
        ++session.ledEchoes; session.echoed = session.sent;
        // The charger domain admits requests. This independent business echo
        // establishes that the shared data line is returning host frames.
        if (!session.businessEcho && !session.restarted && baldurcharger::stillReady(session.charger)) {
            session.businessEcho = true;
            count("BusinessTransportReadyUptimeMS", balduruart::milliseconds());
            count("BusinessTransportReadyTX", session.sent.tx);
            if (!session.knownVersion || !session.knownAwake) queryControls(true);
        }
    } else ++session.ledFailures;
    return true;
}

void worker(void *, wait_result_t) {
    session.touchpadState = session.touchpadAtSync = -1;
    if (!balduruart::setupPins()) { phase("connector registers unavailable"); return; }
    setCoverAttached(false);
    session.owner->setProperty("ChargerReady", kOSBooleanFalse);
    bool watching = baldurcharger::subscribe();
    session.owner->setProperty("ChargerSubscription", watching ? kOSBooleanTrue : kOSBooleanFalse);
    clearControls("disconnected");
    session.owner->setProperty("CoverSupplyEnabled", kOSBooleanFalse);
    int lastHall = -1;
    baldurwire::AttachSense sense;
    uint64_t seenLeds = 0;
    bool lastSense = false, senseKnown = false;
    bool powered = false, handshakeAttempted = false;
    uint64_t poweredAt = 0, lastStats = 0, lastLed = 0, rxBefore = 0, nextSample = 0;
    phase("waiting for unpowered attach sense");
    for (;;) {
        unsigned seen = balduruart::generation(); uint64_t now = balduruart::milliseconds();
        if (__atomic_load_n(&sleepWant, __ATOMIC_ACQUIRE)) {
            if (powered) {
                releaseInput();
                balduruart::power(false); session.owner->setProperty("CoverSupplyEnabled", kOSBooleanFalse);
                if (!balduruart::stop()) phase("DMA quiescence unconfirmed; reset at the next attach");
                powered = false; senseKnown = false; sense.reset();
            }
            __atomic_store_n(&sleepDone, 1u, __ATOMIC_RELEASE);
            balduruart::wait(seen, 200); continue;
        }
        syncAttachSim();
        drainInject();
        int hall = balduruart::hallOpen();
        if (hall >= 0 && hall != lastHall) {
            lastHall = hall;
            sense.evidence();
            session.hallClosed = !hall;
            if (!hall) releaseInput();
            count("baldur-keyboard-hall", unsigned(hall));
            session.owner->messageClients(kIOMessageServicePropertyChange, const_cast<char *>("baldur-keyboard-hall"));
            IOLog("BaldurKeyboard: hall %s\n", hall ? "open" : "closed");
        }
        if (baldurcharger::refresh(session.charger)) {
            handshakeAttempted = false;
            clearControls(session.charger.ready ? "waiting for cover sync" : "waiting for ADSP charger domain");
            session.owner->setProperty("ChargerReady", session.charger.ready ? kOSBooleanTrue : kOSBooleanFalse);
            count("ChargerStateSequence", session.charger.sequence); count("ChargerGeneration", session.charger.generation);
            count("ChargerStateUptimeMS", session.charger.uptimeMs);
        }
        if (!powered) {
            if (now < nextSample) { balduruart::wait(seen, unsigned(nextSample - now)); continue; }
            const bool low = balduruart::detected();
            if (!senseKnown || low != lastSense) {
                session.owner->setProperty("UnpoweredDetectLow", low ? kOSBooleanTrue : kOSBooleanFalse);
                lastSense = low; senseKnown = true;
            }
            nextSample = now + sense.periodMs();
            const auto event = sense.sample(low);
            if (event == baldurwire::AttachSense::detach && session.online) {
                removeHids();
                setCoverAttached(false);
                session.touchpadPolicy.onDisconnect();
                clearControls("disconnected");
            }
            if (event == baldurwire::AttachSense::attach) {
                ++session.powerCycles; phase("configuring SE0");
                if (!balduruart::start(session.owner)) {
                    balduruart::stop(); sense.failed();
                    phase("UART setup failed; tried again when the cover is reattached or the hall sensor changes");
                    counts(); continue;
                }
                session.parser.reset(); session.synced = session.heartbeat = session.restarted = false;
                session.pending = {}; session.lastRx = poweredAt = balduruart::milliseconds(); rxBefore = session.rxBytes;
                session.powerOn = poweredAt; session.lastCommand = 0;
                session.touchpadState = session.touchpadAtSync = -1;
                session.lastTouchRx = 0; session.touchRxErr = false;
                handshakeAttempted = false; powered = true;
                balduruart::power(true); session.owner->setProperty("CoverSupplyEnabled", kOSBooleanTrue); phase("powered, receiving sync");
                continue;
            }
            balduruart::wait(seen, unsigned(nextSample - now)); continue;
        }
        syncTouchMode();
        drain(); now = balduruart::milliseconds();
        if (session.restarted) {
            session.restarted = false; handshakeAttempted = false; clearControls("waiting for ADSP charger domain");
        }
        if (session.synced && !handshakeAttempted && session.charger.ready) {
            handshakeAttempted = true;
            clearControls("querying cover"); queryControls();
            lastLed = 0;
            counts(); now = balduruart::milliseconds();
        }
        if (session.online && session.charger.ready && !session.restarted) {
            const uint64_t request = capsRequest();
            const uint64_t generation = request >> 1;
            const bool caps = request & 1;
            if (generation != seenLeds || (session.heartbeat && session.capsSeen != caps && now - lastLed >= 1000)) {
                if (leds(generation, caps, generation != seenLeds)) { seenLeds = generation; lastLed = now; }
            }
            // A confirmed awake exchange proves the line carries host frames; respect an explicit user disable.
            if (session.touchpadPolicy.shouldAutoEnable(session.knownAwake, session.touchpadOnSent)) {
                switchTouchpadOn(); counts();
            }
        }
        now = balduruart::milliseconds();
        // POGO_KB_GRACE_MS and POGO_KB_SILENCE_MS of the Linux driver (oneplus-pogo-keyboard.c, after the vendor's pogo_keyboard).
        if (now - poweredAt >= 2000 && now - session.lastRx >= 500) {
            if (session.online) removeHids();
            setCoverAttached(false); session.touchpadPolicy.onDisconnect(); clearControls("disconnected");
            balduruart::power(false); session.owner->setProperty("CoverSupplyEnabled", kOSBooleanFalse);
            powered = false; senseKnown = false;
            if (!balduruart::stop()) {
                sense.failed(); phase("DMA quiescence unconfirmed; reset at the next attach"); counts(); continue;
            }
            sense.poweredOff();
            count("RXBytesLastPowerCycle", session.rxBytes - rxBefore); counts();
            phase("waiting for unpowered attach sense"); continue;
        }
        if (now - lastStats >= 1000) { counts(); lastStats = now; }
        balduruart::wait(seen, 50);
    }
}

}  // namespace

}  // namespace baldurkbd_int

using namespace baldurkbd_int;

class BaldurKeyboard : public IOService {
    OSDeclareDefaultStructors(BaldurKeyboard);
public:
    bool start(IOService *provider) override {
        uint32_t baldurSkip = 0;
        if (PE_parse_boot_argn("baldur-skip-legacy", &baldurSkip, sizeof(baldurSkip)) && baldurSkip) return false;
        if (!IOService::start(provider) || coverSession().owner) return false;
        uint32_t trace = 0, sim = 0;
        coverSession().traceTransfers = PE_parse_boot_argn("baldur-keyboard-trace", &trace, sizeof(trace)) && trace == 1;
        if (PE_parse_boot_argn("baldur-keyboard-sim", &sim, sizeof(sim)) && sim == 1) registerAttachSimSysctl();
        coverSession().owner = this; thread_t t = THREAD_NULL;
        if (kernel_thread_start(worker, nullptr, &t) != KERN_SUCCESS) { coverSession().owner = nullptr; return false; }
        thread_deallocate(t); retain();
        static IOPMPowerState states[2] = {
            {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
            {kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
        };
        PMinit();
        if (auto *plat = IOService::getPlatform()) plat->PMRegisterDevice(provider, this);
        if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) changePowerStateTo(1);
        registerService(); return true;
    }
    IOReturn setPowerState(unsigned long state, IOService *) override {
        if (state == 0) {
            __atomic_store_n(&sleepDone, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&sleepWant, 1u, __ATOMIC_RELEASE);
            balduruart::notify();
            bool ack = false;
            for (unsigned i = 0; i < 50; ++i) {
                if (__atomic_load_n(&sleepDone, __ATOMIC_ACQUIRE)) { ack = true; break; }
                IOSleep(10);
            }
            IOLog("BaldurKeyboard: sleep %s\n", ack ? "parked" : "timeout");
        } else {
            __atomic_store_n(&attachSim, -1, __ATOMIC_RELEASE);
            __atomic_store_n(&sleepWant, 0u, __ATOMIC_RELEASE);
            balduruart::notify();
            IOLog("BaldurKeyboard: wake\n");
        }
        return kIOPMAckImplied;
    }
};
OSDefineMetaClassAndStructors(BaldurKeyboard, IOService)
