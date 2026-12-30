// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reset trace (PMIC SDAM2 + PON log), Sm8750Dwc3 hand-off, live loan session, and H3/H4 Type-C port manager.
#include "UsbHostInternal.h"
#include <sys/sysctl.h>

SYSCTL_DECL(_kern);

namespace sm8750usbhost_impl {

// ---- the hand-off's trace across a reset (HostTrace.h): PMIC SDAM2, the PMIC's PON log, the next boot's report
trace::Writer<TraceStore> gTrace;
const char *gLoanEndReason = "none";
static uint8_t gPonPos = 0xff;
static thread_call_t gTraceTick;
uint64_t gTraceFastUntil;

static void traceArm()
{
  uint64_t deadline = 0;
  clock_interval_to_deadline(trace::kTickMs, kMillisecondScale, &deadline);
  thread_call_enter_delayed(gTraceTick, deadline);
}

static void traceTick(thread_call_param_t, thread_call_param_t)
{
  const uint64_t now = nowMs();
  gTrace.tick(now);
  if (gTrace.running() && (gTrace.step & trace::kStepMask) < trace::kDevice && now - gTrace.beginMs < 25500) traceArm();
}

void traceBegin(int vbus, bool diagnostic)
{
  gTrace.begin(nowMs(), vbus, diagnostic, gPonPos);
  gLoanEndReason = "none";
  gTraceFastUntil = 0;
  if (gTraceTick) traceArm();
}

void traceStep(trace::Step s) { gTrace.advance(s, nowMs()); }

void publishLoan(IOService *self, const char *result)
{
  char line[3 * trace::kLineMax];
  const size_t n = trace::loanLine(line, sizeof line, gTrace);
  snprintf(line + n, sizeof line - n, "; END %s; RETURN %s", gLoanEndReason, result);
  self->setProperty("sm8750-usbhost-last-loan", line);
}

void traceSample(const Xhci &x)
{
  using namespace trace;
  const uint64_t now = nowMs();
  for (unsigned i = 1; i <= x.maxPorts && i <= 16; ++i) {
    const uint32_t v = gHal.rd(portscAt(x, i));
    if (v & kPortCcs) gTrace.advance((v & kPortPr) ? kPortReset : (v & kPortPed) ? kPortEnabled : kPortConnect, now);
  }
  uint32_t vidPid = 0;
  if ((gTrace.step & kStepMask) >= kPortEnabled && usbDevices(&vidPid)) gTrace.advance(kDevice, now);
}

static void ponRead(trace::Previous &p, uint8_t *pushed, unsigned capacity)
{
  using namespace sm8750power;
  using namespace trace;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes))
    return;
  const Arbiter a = spmiArbiter(gIo);
  int apid[kPonMaxBlocks] = {-1, -1};
  unsigned mapped = 0;
  while (a.v7 && mapped < kPonMaxBlocks && mapped < sizeof baldurusb::ponLogPpids / sizeof baldurusb::ponLogPpids[0] &&
         (apid[mapped] = spmiFindApid(gIo, a, baldurusb::ponLogPpids[mapped]).apid) >= 0)
    ++mapped;
  uint8_t header[3];
  if (!mapped || spmiReadStable(gIo, apid[0], kPonCount, header, sizeof header) != ReadResult::ok) return;
  p.ponNow = ponPosition(header, mapped);
  p.ponBlocks = header[0] + 1u;
  const unsigned size = p.ponBlocks * kPonBlockBytes;
  if (p.ponNow < 0 || !p.outstanding() || p.bytes[2] >= size) return;
  const unsigned all = ponPushed(p.bytes[2], unsigned(p.ponNow), p.ponBlocks), n = all < capacity ? all : capacity;
  for (unsigned i = 0; i < n; ++i) {
    unsigned block = 0;
    uint8_t reg = 0;
    ponAt((p.bytes[2] + i) % size, block, reg);
    if (spmiRead(gIo, apid[block], reg, &pushed[i], 1) != ReadResult::ok) return;
  }
  p.ponRecords = pushed;
  p.ponRecordBytes = n;
}

void traceBoot(IOService *self)
{
  using namespace trace;
  Previous p;
  bool read = true;
  for (unsigned i = 0; i < kBytes && read; ++i)
    read = !sm8750_sdam_read8(baldurusb::traceSdamPpid, uint8_t(baldurusb::traceSdamOffset + i), &p.bytes[i]);
  uint8_t pushed[kPonReportBytes];
  ponRead(p, pushed, sizeof pushed);
  gPonPos = p.ponNow < 0 ? 0xff : uint8_t(p.ponNow);
  if (!read) {
    note("trace: SDAM2 %#x..%#x does not read: no trace this boot", baldurusb::traceSdamOffset, baldurusb::traceSdamOffset + kBytes - 1);
    return;
  }
  char line[kLineMax + 1];
  reportLine(line, sizeof line, p);
  note("%s", line);
  if (ponLine(line, sizeof line, p)) note("%s", line);
  if (p.outstanding()) {
    char text[2 * kLineMax];
    const size_t n = describe(text, sizeof text, p);
    if (n + 2 < sizeof text) {
      text[n] = ';';
      text[n + 1] = ' ';
      describePon(text + n + 2, sizeof text - n - 2, p);
    }
    self->setProperty("sm8750-usbhost-last-reset", text);
    self->setProperty("sm8750-usbhost-last-step", p.bytes[0], 8);
  }
  for (unsigned i = 0; i < kBytes; ++i) (void)sm8750_sdam_write8(baldurusb::traceSdamPpid, uint8_t(baldurusb::traceSdamOffset + i), 0);
  gTraceTick = thread_call_allocate(traceTick, nullptr);
}

// ------------------------------------------------------------------------------------- levels 3 and 4: the port manager (H3/H4)
struct RelayMessage {
  uint32_t length;
  uint8_t kind;
  uint8_t data[SM8750_USBC_MAX_MESSAGE];
};
constexpr unsigned kRelayRing = 8;
struct RelayRx {
  IOSimpleLock *lock;
  RelayMessage ring[kRelayRing];
  unsigned head, count, dropped;
  volatile uint32_t ready, generation, stateMoves;
};
static RelayRx gRx;
sm8750irq::Waiter gPortWake;

static void rxPush(uint8_t kind, const uint8_t *data, uint32_t length)
{
  if (!gRx.lock || length > SM8750_USBC_MAX_MESSAGE) return;
  IOSimpleLockLock(gRx.lock);
  if (gRx.count < kRelayRing) {
    RelayMessage &m = gRx.ring[(gRx.head + gRx.count) % kRelayRing];
    m.kind = kind;
    m.length = length;
    memcpy(m.data, data, length);
    gRx.count++;
  } else {
    gRx.dropped++;
  }
  IOSimpleLockUnlock(gRx.lock);
  gPortWake.kick();
}

static bool rxPop(RelayMessage &out)
{
  IOSimpleLockLock(gRx.lock);
  const bool any = gRx.count != 0;
  if (any) {
    out = gRx.ring[gRx.head];
    gRx.head = (gRx.head + 1) % kRelayRing;
    gRx.count--;
  }
  IOSimpleLockUnlock(gRx.lock);
  return any;
}

static void usbcWake(void *) { gPortWake.kick(); }

static void portEvent(void *, const Sm8750PortEvent *e)
{
  rxPush(1, e->data, e->length < SM8750_PORT_EVENT_MAX ? e->length : SM8750_PORT_EVENT_MAX);
}

static void portWait(uint32_t seen, uint64_t deadline)
{
  if (deadline) {
    const uint64_t now = nowMs();
    gPortWake.wait(seen, deadline > now ? uint32_t(deadline - now < 600000 ? deadline - now : 600000) : 1);
    return;
  }
  assert_wait((event_t)(uintptr_t)&gPortWake.gen, THREAD_UNINT);
  if (gPortWake.now() != seen) clear_wait(current_thread(), THREAD_AWAKENED);
  else thread_block(THREAD_CONTINUE_NULL);
}

// ---- Sm8750Dwc3 (UsbHandoff.h)
static IOService *gDwc3;

static void dwc3Find()
{
  if (!gDwc3) {
    if (OSDictionary *match = IOService::serviceMatching("Sm8750Dwc3")) {
      gDwc3 = IOService::copyMatchingService(match);
      match->release();
    }
  }
}

static uint32_t dwc3Ask(uint32_t ask, uint32_t waitMs)
{
  dwc3Find();
  if (!gDwc3) return sm8750usb::kHoOff;
  uint32_t state = sm8750usb::kHoOff;
  const IOReturn r = gDwc3->callPlatformFunction(sm8750usb::kHandoffFunction, false, reinterpret_cast<void *>(uintptr_t(ask)), &state,
                                                 reinterpret_cast<void *>(uintptr_t(waitMs)), nullptr);
  return r == kIOReturnSuccess ? state : uint32_t(sm8750usb::kHoOff);
}

static bool sharedDomain(bool baseline)
{
  dwc3Find();
  sm8750usb::DomainInfo info;
  const bool ok = gDwc3 && gDwc3->callPlatformFunction(sm8750usb::kDomainFunction, false, &info, nullptr, nullptr, nullptr) == kIOReturnSuccess;
  note("usb-a2b borrower domain %s bank %u ASID %u CDC %u net %u baseline-required %u", ok ? "ready" : "NOT ready",
       info.bank, info.asid, info.configured, info.net, baseline);
  note("usb-a2b domain fault raw %08x fault_bits %08x", info.fsr, info.fsr & kFsrFaults);
  return ok && (!baseline || (info.configured && info.net));
}

bool baldurGadgetLinkActive()
{
  if (!gDwc3) return false;
  sm8750usb::DomainInfo info = {};
  if (gDwc3->callPlatformFunction(sm8750usb::kDomainFunction, false, &info, nullptr, nullptr, nullptr) == kIOReturnSuccess)
    return info.configured || info.net;
  return false;
}

static volatile uint32_t gLoanRequest;
static uint64_t gLoanRequestAt;

static int loanSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gLoanRequest, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 1 || !gArgs.handoff || (!gArgs.diagnosticSeconds || gArgs.diagnosticSeconds > 3600) || !bootArg("sm8750-usbhost-test-loan", 0)) return EINVAL;
  __atomic_store_n(&gLoanRequestAt, nowMs() + 2000, __ATOMIC_RELEASE);
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gLoanRequest, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return EBUSY;
  gPortWake.kick();
  return 0;
}

static struct sysctl_oid gLoanOid;
static void registerLoanSysctl()
{
  gLoanOid.oid_parent = &sysctl__kern_children;
  gLoanOid.oid_number = OID_AUTO;
  gLoanOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gLoanOid.oid_name = "sm8750_usbhost_loan";
  gLoanOid.oid_handler = loanSysctl;
  gLoanOid.oid_fmt = "I";
  gLoanOid.oid_descr = "Request one bounded USB diagnostic loan";
  gLoanOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gLoanOid);
}

static ControllerLoan gLoan;
static bool gReturnSafe = true;
static const char *gLoanFailure = "none";

static void loanFailure(const char *step)
{
  gLoanFailure = step;
  note("usb-a2d loan FAIL step=%s stage=%d now-ms=%llu deadline-ms=%llu [Sm8750UsbLoanA2d]", step,
       sm8750_usbhost_stage, (unsigned long long)nowMs(), (unsigned long long)gLoan.deadline);
}

// ---- the live host session (the switch's "host")
struct LiveHost {
  bool active = false;
  SwitchResult sw;
  Probe pr;
  Xhci x;
  AppleWatch apple;
  uint64_t nextPoll = 0, start = 0;
  uint32_t last[16] = {};
  unsigned changes = 0, sessions = 0;
};
static LiveHost gLive;

static bool liveUp(LiveHost &h)
{
  h.sessions++;
  gReturnSafe = true;
  if (gLoan.deadline && nowMs() >= gLoan.deadline) { loanFailure("loan-deadline"); return false; }
  if (gArgs.baldur && baldurSleepWanted()) { loanFailure("sleep-pending"); return false; }
  if (gArgs.handoff == 6) {
    if (!sharedDomain(false)) { loanFailure("shared-domain"); return false; }
    if (!controllerClassPresent()) { loanFailure("apple-class"); return false; }
  }
  note("hand-off: host session %u: %s", h.sessions, gArgs.handoff == 6 ? "the switch, then Apple's xHCI on the nub" : "the switch, then our xHCI probe");
  if (gArgs.baldur) {
    if (gArgs.usbPort >= 0) baldurSetUsbPort(uint32_t(gArgs.usbPort));
    gBaldurEmptyTicks = 0;
    baldurPrepHostPhy();
    baldurSetWfiHold(true);
  }
  gHostDeadline = gLoan.deadline ? gLoan.deadline : nowMs() + 25000;
  traceStep(trace::kSwitch);
  const bool switched = gArgs.baldur ? baldurSwitchHost(h.sw) : hostSwitchLogged(h.sw);
  if (!switched) {
    if (gArgs.baldur) baldurSetWfiHold(false);
    loanFailure("dwc3-role-switch");
    if (h.sw.stores) gReturnSafe = hostEnd(nullptr, h.sw, true);
    return false;
  }
  if (gArgs.handoff == 6) {
    h.x = readCaps(gHal);
    if (!h.x.sane) {
      stage(-11, "the capability words are not an xHCI's");
      loanFailure("xhci-capabilities");
      if (gArgs.baldur) baldurSetWfiHold(false);
      gReturnSafe = hostEnd(nullptr, h.sw, true);
      return false;
    }
    protocolLines(h.x);
    if (gArgs.probe) {
      Probe pr;
      traceStep(trace::kProbe);
      bool ok = xhciProbe(pr);
      if (pr.running) {
        const StopResult st = xhciStop(gHal, pr.x);
        note("xHCI stop before Apple's driver: halted and reset: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
        if (!st.ok) { if (gArgs.baldur) baldurSetWfiHold(false); loanFailure("h5-stop"); gReturnSafe = false; return false; }
        pr.running = false;
        traceStep(trace::kProbeStopped);
      }
      if (!ok) {
        loanFailure("h5-probe");
        if (gArgs.baldur) baldurSetWfiHold(false);
        gReturnSafe = hostEnd(&pr, h.sw, true);
        return false;
      }
    }
    traceStep(trace::kApple);
    const int started = nowMs() >= gHostDeadline ? 0 : appleUpBounded(gHostDeadline, h.x);
    if (started != 1) {
      loanFailure(started < 0 ? "apple-start-unconfirmed" : "apple-start");
      if (gArgs.baldur) baldurSetWfiHold(false);
      if (started < 0) { gReturnSafe = false; note("usb-a2b Apple start unconfirmed; held for boot guard"); }
      else gReturnSafe = appleDown(h.x) && hostEnd(nullptr, h.sw, true);
      return false;
    }
    const XhciAt at = xhciAt(h.x);
    const uint64_t readyEnd = nowMs() + 1000;
    while ((gHal.rd(at.op + kOpUsbSts) & kUsbStsHalted) && nowMs() < readyEnd && nowMs() < gHostDeadline) IOSleep(10);
    bool portsPowered = h.x.maxPorts != 0;
    for (unsigned i = 1; i <= h.x.maxPorts; ++i) {
      const uint32_t port = gHal.rd(portscAt(h.x, i));
      portsPowered &= !h.x.ppc || (port & kPortPp);
      portLine(h.x, i, port, "Apple root port:");
    }
    const uint32_t cmd = gHal.rd(at.op + kOpUsbCmd), sts = gHal.rd(at.op + kOpUsbSts);
    const char *notReady = !(cmd & kUsbCmdRun) ? "apple-run" : (sts & kUsbStsHalted) ? "apple-halted" :
                          !portsPowered ? "apple-root-power" : nowMs() >= gHostDeadline ? "apple-ready-deadline" : nullptr;
    if (notReady) {
      note("usb-a2d Apple ready USBCMD %08x USBSTS %08x ports %u PPC %u powered %u", cmd, sts, h.x.maxPorts, h.x.ppc, portsPowered);
      loanFailure(notReady);
      if (gArgs.baldur) baldurSetWfiHold(false);
      gReturnSafe = appleDown(h.x) && hostEnd(nullptr, h.sw, true);
      return false;
    }
    const AppleDmaReadback dma = appleDmaReadback(gHal, h.x);
    const char *dmaFailure = dma.failure(gDram);
    note("usb-a2d Apple DMA readable-covered %u DCBAAP %#llx ERSTBA %#llx ERDP %#llx CRCR-raw %#llx (pointer read-as-zero; not an address) [Sm8750UsbDmaReadbackA2d]",
         !dmaFailure, (unsigned long long)dma.dcbaap, (unsigned long long)dma.erstba, (unsigned long long)dma.erdp, (unsigned long long)dma.crcr);
    if (dmaFailure) {
      loanFailure(dmaFailure);
      if (gArgs.baldur) baldurSetWfiHold(false);
      gReturnSafe = appleDown(h.x) && hostEnd(nullptr, h.sw, true);
      return false;
    }
    traceStep(trace::kAppleUp);
    gTraceFastUntil = nowMs() + 10000;
    appleWatchBegin(h.x, h.apple);
  } else {
    h.pr = Probe();
    if (!xhciProbe(h.pr)) {
      loanFailure("h5-probe");
      if (gArgs.baldur) baldurSetWfiHold(false);
      gReturnSafe = hostEnd(&h.pr, h.sw, true);
      return false;
    }
    char ports[96];
    portsReport(h.pr, ports, sizeof ports);
    note("hand-off: host ports %s", ports);
    h.x = h.pr.x;
    const unsigned count = h.x.maxPorts < 16 ? h.x.maxPorts : 16;
    for (unsigned i = 1; i <= count; ++i) h.last[i - 1] = gHal.rd(portscAt(h.x, i)) & ~kPortChangeBits;
  }
  h.active = true;
  gLoan.started();
  if (gArgs.baldur && gArgs.handoff == 6 && gArgs.baldurPm && gBaldurPmLock) {
    IOLockLock(gBaldurPmLock);
    gBaldurPm.beginStart();
    void *ref = gBaldurPm.finishStart(true);
    IOLockUnlock(gBaldurPmLock);
    if (ref) acknowledgeSleepWakeNotification(ref);
    publishBaldurPm(gSelfService, "host-loan-up", 0, 0);
  }
  note("usb-a2b loan HOST deadline-ms %llu root-port-up", (unsigned long long)gLoan.deadline);
  h.start = nowMs();
  h.nextPoll = h.start + gArgs.period;
  h.changes = 0;
  return true;
}

static void livePoll(LiveHost &h)
{
  if (gArgs.handoff == 6) {
    appleTick(h.x, h.apple);
    return;
  }
  uint32_t ports = 0;
  drainEvents(gHal, h.pr.x, h.pr.rings, &ports);
  const unsigned count = h.x.maxPorts < 16 ? h.x.maxPorts : 16;
  for (unsigned i = 1; i <= count; ++i) {
    const uint32_t v = gHal.rd(portscAt(h.x, i));
    if ((v & ~kPortChangeBits) == h.last[i - 1] && !(v & kPortChangeBits)) continue;
    const uint64_t at = nowMs() - h.start;
    char what[32];
    snprintf(what, sizeof what, "+%llu.%01llu s:", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
    if ((v & ~kPortChangeBits) != h.last[i - 1]) {
      ++h.changes;
      portLine(h.x, i, v, what);
    }
    h.last[i - 1] = v & ~kPortChangeBits;
    if ((v & kPortCcs) && !(v & kPortPed) && (v & kPortCsc) && gArgs.reset && portMajor(h.x, i) == 2) {
      const PortResetResult r = portReset(gHal, h.x, i);
      note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
           r.ok ? speedName(portSpeed(r.after)) : "");
      h.last[i - 1] = gHal.rd(portscAt(h.x, i)) & ~kPortChangeBits;
    } else {
      portAck(gHal, h.x, i, v);
    }
  }
}

static bool liveDown(LiveHost &h)
{
  if (!h.active) return true;
  h.active = false;
  traceStep(trace::kReturn);
  note("hand-off: host session %u ends after %llu s (%u port changes): back to device mode", h.sessions,
       (unsigned long long)((nowMs() - h.start) / 1000), h.changes);
  if (gArgs.handoff == 6) {
    appleLine("at the end", appleState(h.x));
    applePmLine("at the end");
    gReturnSafe = appleDown(h.x) && hostEnd(nullptr, h.sw, true);
  } else {
    gReturnSafe = hostEnd(&h.pr, h.sw, true);
  }
  if (gArgs.baldur) {
    baldurSetWfiHold(false);
    if (gBaldurPmLock) {
      IOLockLock(gBaldurPmLock);
      if (!gBaldurPm.sleepWanted) gBaldurPm.state = HostPmState::idle;
      IOLockUnlock(gBaldurPmLock);
    }
  }
  return gReturnSafe;
}

// ---- the published view
static const char *orientationWord(unsigned o) { return o == 1 ? "normal" : o == 2 ? "reverse" : "-"; }

static void publishPort(IOService *self, bool ucsiOn, const PortWitnesses &w, const PortView &v,
                        const RoleSwitch &rs, char *line, size_t size)
{
  using namespace sm8750ucsi;
  char ucsi[200];
  if (!ucsiOn) snprintf(ucsi, sizeof ucsi, "off (level 3: port notifications only)");
  else snprintf(ucsi, sizeof ucsi, "BaldurPower: %s", w.ucsiReady ? "fresh" : "waiting/stale");
  self->setProperty("sm8750-usbhost-ucsi", ucsi);
  char port[220];
  if (!v.known) snprintf(port, sizeof port, "unknown (no witness yet)");
  else if (!v.connected) snprintf(port, sizeof port, "nothing attached");
  else
    snprintf(port, sizeof port, "%s%s%s, %s, %s", w.ucsiReady ? partnerTypeName(w.ucsi.partnerType) : "a partner",
             w.ucsiReady && (w.ucsi.partnerFlags & kPartnerFlagUsb) ? " (USB)" : "", w.ucsiReady && (w.ucsi.partnerFlags & kPartnerFlagAltMode) ? " (alt mode)" : "",
             v.vbus == 1 ? "we source VBUS" : v.vbus == 0 ? "we sink" : "power direction unknown",
             w.ucsiReady ? powerModeName(w.ucsi.powerMode) : w.panSeen ? muxName(w.pan.mux) : "-");
  self->setProperty("sm8750-usbhost-port", port);
  char orient[160];
  snprintf(orient, sizeof orient, "%s (UCSI %s, port notification %s, PMIC %s)%s", orientationWord(v.orientation),
           !w.ucsiReady ? "-" : w.ucsiVersion >= kV2_0 ? orientationWord(v.ucsiO) : "- (1.x)", orientationWord(v.panO),
           orientationWord(v.pmicO), v.orientationKnown && !v.agree ? ": the witnesses DISAGREE" : "");
  self->setProperty("sm8750-usbhost-orientation", orient);
  self->setProperty("sm8750-usbhost-role", roleName(v.role.role));
  self->setProperty("sm8750-usbhost-role-why", v.role.why);
  self->setProperty("sm8750-usbhost-vbus", v.vbus == 1 ? "source" : v.vbus == 0 ? "sink" : "-");
  char hand[120];
  if (!rs.enabled)
    snprintf(hand, sizeof hand, "off (sm8750-usbhost-handoff=0)%s", v.role.role == Role::host ? ": would switch to host" : "");
  else
    snprintf(hand, sizeof hand, "%s: controller %s, %u to host, %u to device, %u failed", gArgs.handoff == 6 ? "Apple's xHCI" : "our probe",
             roleName(rs.current), rs.toHost, rs.toDevice, rs.failures);
  self->setProperty("sm8750-usbhost-handoff", hand);
  snprintf(line, size, "ucsi %s | port %s | orientation %s%s | vbus %s | role %s | hand-off %s",
           !ucsiOn ? "off" : w.ucsiReady ? "shared fresh" : "shared waiting/stale",
           !v.known ? "?" : !v.connected ? "empty" : w.ucsiReady ? partnerTypeName(w.ucsi.partnerType) : "connected",
           orientationWord(v.orientation), v.orientationKnown && !v.agree ? " (DISAGREE)" : "",
           v.vbus == 1 ? "source" : v.vbus == 0 ? "sink" : "-", roleName(v.role.role), !rs.enabled ? "off" : roleName(rs.current));
  self->setProperty("sm8750-usbhost-summary", line);
}

void portManager(IOService *self)
{
  using namespace sm8750ucsi;
  const bool ucsiOn = gArgs.level == 4;
  stage(40, "port manager: BaldurPower port events and shared connector status");
  gRx.lock = IOSimpleLockAlloc();
  if (!gRx.lock) return;
  static const Sm8750PortClient portClient = {portEvent};
  const int portSlot = sm8750_port_events(&portClient, nullptr);
  note("port events: slot %d, %u seen", portSlot, sm8750_port_seen());
  const uint32_t usbLevel = bootArg("sm8750-usb", 0);
  const bool dwc3Owns = usbLevel >= 2;
  RoleSwitch rs;
  rs.enabled = gArgs.handoff != 0;
  rs.debounceMs = gArgs.debounce;
  PortWitnesses w;
  PortView v;
  PortSession session;
  bool ready = false;
  uint32_t panLogged = 0;
  uint8_t lastPan[3] = {0xff, 0xff, 0xff};
  char line[400], lastLine[400] = "";
  if (gArgs.handoff == 6) {
    if (!controllerClassPresent()) { stage(-40, "A2 class unavailable before release"); return; }
  }
  if (ucsiOn) sm8750_usbc_wake_attach(usbcWake, nullptr);
  if (gArgs.handoff && bootArg("sm8750-usbhost-test-loan", 0)) registerLoanSysctl();
  Sm8750UsbcObservation previous = {};
  if (gArgs.uor) note("ucsi: SET_UOR disabled: Sm8750Power owns the mailbox");
  stage(41, "port manager: running (event-driven)");
  bool first = true;
  for (;;) {
    const uint32_t seen = gPortWake.now();
    const uint64_t now = nowMs();
    bool viewDirty = first;
    first = false;
    RelayMessage msg;
    while (rxPop(msg)) {
      const PortNotification p = decodePort(msg.data, msg.length);
      if (!p.ok || p.port != 0) continue;
      w.panSeen = true;
      w.pan = p;
      viewDirty = true;
      if ((p.orientation != lastPan[0] || p.mux != lastPan[1] || uint8_t(p.svid) != lastPan[2]) || panLogged < 4) {
        panLogged++;
        note("port: notification: port %u, orientation %u (%s), mux %u (%s), SVID %#06x%s, %u bytes", p.port, p.orientation,
             portOrientation(p.orientation) == 0 ? "normal" : portOrientation(p.orientation) == 1 ? "reverse" : "none", p.mux, muxName(p.mux),
             p.svid, p.svid == kSvidDp ? " (DisplayPort: B8)" : "", msg.length);
        lastPan[0] = p.orientation;
        lastPan[1] = p.mux;
        lastPan[2] = uint8_t(p.svid);
      }
    }
    if (ucsiOn) {
      Sm8750UsbcObservation observed = {};
      sm8750_usbc_observation(&observed);
      const bool fresh = observePort(w, observed, now);
      if (fresh != ready || observed.generation != previous.generation || observed.seq != previous.seq) {
        if (observed.generation != previous.generation) w.panSeen = false;
        ready = fresh;
        viewDirty = true;
        note("usb-a2c UCSI shared fresh %u owned %u ready %u gen %u seq %u connector %u connected %u provider %u partner %u [Sm8750UsbUcsiSharedA2c]",
             fresh, observed.owned, observed.ready, observed.generation, observed.seq, observed.connector,
             w.ucsi.connected, w.ucsi.provider, w.ucsi.partnerType);
      }
      previous = observed;
    }
    if (viewDirty) {
      const PortView nv = portView(w);
      if (nv.role.role != v.role.role || nv.connected != v.connected || nv.known != v.known)
        note("role: %s: %s%s", roleName(nv.role.role), nv.role.why,
             !rs.enabled && nv.role.role == Role::host ? " (would switch to host: sm8750-usbhost-handoff=0)" : "");
      v = nv;
      publishPort(self, ucsiOn, w, v, rs, line, sizeof line);
      if (strcmp(line, lastLine)) {
        note("port: %s", line);
        strlcpy(lastLine, line, sizeof lastLine);
      }
    }
    uint32_t presence = 0;
    const bool published = ucsiOn && baldurpower::UsbcPresence::read(&presence);
    const bool detached = session.follow(ready, v, published ? &presence : nullptr);
    if (detached) {
      rs.detached(now);
      note("USB-C detach %u (UCSI)%s", session.detaches, gLive.active ? ": the host session ends" : "");
    }
    const bool connected = session.connected && !detached;
    bool pmSleepWanted = false;
    if (gBaldurPmLock) {
      IOLockLock(gBaldurPmLock);
      const HostPmStep pmStep = gBaldurPm.nextStep();
      pmSleepWanted = gBaldurPm.sleepWanted;
      IOLockUnlock(gBaldurPmLock);
      if (pmStep == HostPmStep::teardown && gLive.active) {
        const uint64_t t0 = nowMs();
        note("baldur pm (dual-role): system will sleep -> returning controller to Sm8750Dwc3");
        const bool stopped = liveDown(gLive);
        const bool reclaimed = stopped && dwc3Ask(sm8750usb::kAskReclaim, 5000) == sm8750usb::kHoDevice;
        const uint64_t downMs = nowMs() - t0;
        gLoan.returned(stopped, stopped, reclaimed);
        if (reclaimed) gTrace.end();
        rs.done(SwitchAction::toDevice, reclaimed);
        IOLockLock(gBaldurPmLock);
        void *ref = gBaldurPm.finishTeardown(stopped && reclaimed, downMs, gNub == nullptr);
        IOLockUnlock(gBaldurPmLock);
        publishBaldurPm(self, reclaimed ? "asleep" : "teardown-warn", 0, 0);
        if (ref) acknowledgeSleepWakeNotification(ref);
      } else if (pmStep == HostPmStep::restore) {
        IOLockLock(gBaldurPmLock);
        void *ref = gBaldurPm.finishRestore(true, 0, false);
        gBaldurPm.state = HostPmState::idle;
        IOLockUnlock(gBaldurPmLock);
        if (ref) acknowledgeSleepWakeNotification(ref);
        publishBaldurPm(self, "woke-idle", 0, 0);
      }
    }
    bool diagnostic = __atomic_load_n(&gLoanRequest, __ATOMIC_ACQUIRE) == 1;
    SwitchAction a = rs.step(session.host ? Role::host : Role::device, connected, now);
    if (bootArg("sm8750-usbhost-test-loan", 0)) a = SwitchAction::none;
    if (diagnostic && ready && w.ucsiReady && gLoan.phase == LoanPhase::idle && nowMs() >= __atomic_load_n(&gLoanRequestAt, __ATOMIC_ACQUIRE)) a = SwitchAction::toHost;
    bool present = false;
    LoanEnd ended = LoanEnd::none;
    if (gLive.active) {
      for (unsigned i = 1; i <= gLive.x.maxPorts; ++i) present |= (gHal.rd(portscAt(gLive.x, i)) & kPortCcs) != 0;
      ended = gLoan.end(nowMs(), connected, session.host, present);
      if (ended != LoanEnd::none) {
        gLoanEndReason = loanEndName(ended);
        note("usb-a2b loan END reason %s present %u", gLoanEndReason, present);
        a = SwitchAction::toDevice;
      } else if (gLoan.diagnostic) a = SwitchAction::none;
    }
    if (gArgs.roleOverride == 1) {
      a = gLive.active ? SwitchAction::toDevice : SwitchAction::none;
    } else if (gArgs.roleOverride == 2 && !pmSleepWanted) {
      if (!gLive.active && rs.enabled && dwc3Owns) a = SwitchAction::toHost;
      else if (gLive.active) a = SwitchAction::none;
    }
    if (pmSleepWanted && a == SwitchAction::toHost) a = SwitchAction::none;
    if (a == SwitchAction::toHost) {
      if (!dwc3Owns || !sharedDomain(diagnostic)) {
        rs.defer(nowMs() + 2000);
      } else if (gLoan.begin(nowMs(), gArgs.diagnosticSeconds <= 3600 ? gArgs.diagnosticSeconds * 1000 : 0, diagnostic)) {
        note("usb-a2b loan BEGIN budget-s %u diagnostic %u VBUS-witness %d", diagnostic ? gArgs.diagnosticSeconds : 0, diagnostic, v.vbus);
        __atomic_store_n(&gLoanRequest, 2u, __ATOMIC_RELEASE);
        traceBegin(v.vbus, diagnostic);
        traceStep(trace::kRelease);
        uint32_t st = dwc3Ask(sm8750usb::kAskRelease, 2000);
        if (st == sm8750usb::kHoDevice || st == sm8750usb::kHoReleasing) st = dwc3Ask(sm8750usb::kAskCancel, 5000);
        const bool free = sm8750usb::handoffCoreFree(true, st);
        note("hand-off: release: %s", sm8750usb::handoffStateName(st));
        gLoanFailure = "none";
        if (!free) loanFailure("gadget-release");
        else traceStep(trace::kReleased);
        const bool ok = free && liveUp(gLive);
        if (!ok) {
          gLoan.returning();
          bool reclaimed = st == sm8750usb::kHoDevice;
          if ((free && gReturnSafe) || st == sm8750usb::kHoUnsafe)
            reclaimed = dwc3Ask(sm8750usb::kAskReclaim, 5000) == sm8750usb::kHoDevice;
          gLoan.returned(gReturnSafe, gReturnSafe, reclaimed);
          if (gLoan.phase == LoanPhase::device) gTrace.end();
          note("usb-a2b loan FAILED return %s step=%s", gLoan.phase == LoanPhase::device ? "device" : "HELD for boot guard", gLoanFailure);
          publishLoan(self, gLoan.phase == LoanPhase::device ? "device after a failed start" : "held for the boot guard");
        }
        rs.done(a, ok);
      }
    } else if (a == SwitchAction::toDevice && gLoan.returning()) {
      const bool stopped = liveDown(gLive);
      const bool reclaimed = stopped && dwc3Ask(sm8750usb::kAskReclaim, 5000) == sm8750usb::kHoDevice;
      gLoan.returned(stopped, stopped, reclaimed);
      if (reclaimed) gTrace.end();
      rs.done(a, reclaimed);
      if (loanEndBars(ended)) rs.failedThisConnection = true;
      note("usb-a2b loan RETURN %s domain-pinned %u", reclaimed ? "device" : "FAILED held for boot guard", sharedDomain(false));
      publishLoan(self, reclaimed ? "device" : "held for the boot guard");
    }
    if (!connected && !diagnostic) gLoan.disconnected();
    if (gLive.active && nowMs() >= gLive.nextPoll) {
      livePoll(gLive);
      gLive.nextPoll = nowMs() + gArgs.period;
    }
    const bool fast = gLive.active && nowMs() < gTraceFastUntil && (gTrace.step & trace::kStepMask) < trace::kDevice;
    if (fast) traceSample(gLive.x);
    uint64_t deadline = 0;
    const auto earliest = [&deadline](uint64_t t) { if (t && (!deadline || t < deadline)) deadline = t; };
    earliest(rs.deadline());
    if (gLive.active) { earliest(gLive.nextPoll); earliest(gLoan.deadline); }
    if (fast) earliest(nowMs() + 20);
    if (diagnostic && gLoan.phase == LoanPhase::idle) {
      const uint64_t at = __atomic_load_n(&gLoanRequestAt, __ATOMIC_ACQUIRE);
      earliest(at > nowMs() ? at : nowMs() + 2000);
    }
    portWait(seen, deadline);
  }
}

}  // namespace sm8750usbhost_impl
