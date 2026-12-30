// SPDX-License-Identifier: BSD-2-Clause-Patent
// Levels 5 and 6 host switch, xHCI No-Op probe, Apple xHCI bring-up/watch/teardown, baldur s2idle PM loop, and hostSession.
#include "UsbHostInternal.h"

namespace sm8750usbhost_impl {

IOLock *gBaldurPmLock;
sm8750irq::Waiter gBaldurPmWake;
BaldurHostSleep gBaldurPm;

HostPolicy policy()
{
  HostPolicy p;
  p.coreSoftReset = gArgs.csr;
  p.utmiAsPipe = gArgs.utmi != 0;
  return p;
}

bool hostSwitchLogged(SwitchResult &sw)
{
  if (!gHostDeadline || nowMs() >= gHostDeadline) {
    stage(-10, "host switch refused without a live deadline");
    return false;
  }
  stage(10, "host switch: the device controller stopped, the glue (override off, UTMI as PIPE), soft reset, PRTCAPDIR host");
  sw = hostSwitch(gHal, policy());
  const CoreWords &f = sw.found, &n = sw.now;
  note("host switch: %s GSNPSID %08x GVERSION %08x; found GCTL %08x (PRTCAPDIR %u) DCTL %08x (run/stop %u, halted %u in %u us) GEVNTSIZ "
       "%08x, override %u of 3, UTMI as PIPE %u; DCTL.CSFTRST %s in %u us, GCTL soft reset %s",
       ipName(sw.gsnpsid), sw.gsnpsid, sw.gversion, f.gctl, prtcap(f.gctl), f.dctl, sw.wasRunning, sw.devHalted, sw.haltUs, f.gevntsiz,
       unsigned((f.qsHs & sm8750hw::kQsUtmiOtgVbusValid) != 0) + unsigned((f.qsHs & sm8750hw::kQsSwSessvldSel) != 0) +
           unsigned((f.qsSs & sm8750hw::kQsLane0PwrPresent) != 0),
       unsigned(utmiAsPipeBits(f.qsGeneral)), sw.csftrst ? "cleared" : "-", sw.csftrstUs, sw.gctlReset ? "pulsed 100 ms" : "not needed");
  note("host switch: now GCTL %08x (PRTCAPDIR %u) GSTS %08x (CURMOD %u after %u us) GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL %08x; "
       "QSCRATCH general %08x hs %08x ss %08x; %u stores (%u QSCRATCH, each after the clocks read on): %s",
       n.gctl, prtcap(n.gctl), n.gsts, n.gsts & 3u, sw.curmodUs, n.gusb2, n.gusb3, n.guctl, n.qsGeneral, n.qsHs, n.qsSs, sw.stores,
       sw.glueStores, sw.ok ? "host mode" : sw.why);
  note("host switch: as Linux's host: GCTL clock gating %s%s, GUCTL1 %08x (RESUME_OPMODE_HS_HOST %u), GUSB2PHYCFG SUSPHY %u ENBLSLPM %u",
       (n.gctl & kGctlDsblClkGtng) ? "off" : "ON", sw.clockGatingOff ? " (turned off here)" : "", n.guctl1,
       (n.guctl1 & kGuctl1ResumeOpmodeHsHost) != 0, (n.gusb2 & kGusb2PhySusphy) != 0, (n.gusb2 & kGusb2PhyEnblslpm) != 0);
  if (gSelfService) {
    char st[300];
    const uint32_t gsbus = load(sm8750hw::kDwc3 + kGsbusCfg0);
    const uint32_t gfladj = load(sm8750hw::kDwc3 + kGfladj);
    const uint32_t fsr = (gArgs.baldur && gSmmu.va && gBaldurIdentityTx.ready) ? smmuRd(gBaldurIdentityPlan.cb() + kCbFsr) : 0u;
    snprintf(st, sizeof st, "id=%08x/%08x GCTL=%08x GSTS=%08x U2=%08x U3=%08x GUCTL=%08x GUCTL1=%08x GFLADJ=%08x SBB0=%08x QS=%08x smmuFsr=%08x ok=%u",
             sw.gsnpsid, sw.gversion, n.gctl, n.gsts, n.gusb2, n.gusb3, n.guctl, n.guctl1, gfladj, gsbus, n.qsGeneral, fsr, sw.ok ? 1u : 0u);
    gSelfService->setProperty("baldur-usbhost-state", st);
  }
  if (!sw.ok) stage(-10, sw.why);
  return sw.ok;
}

bool xhciProbe(Probe &pr)
{
  stage(11, "xHCI capabilities");
  pr.x = readCaps(gHal);
  const Clocks clks = surveyClocks(load, gArgs.baldur != 0);
  const Xhci live = surveyXhci(clks, surveyCore(clks, load), 1, load);
  pr.x.protocolCount = live.protocolCount;
  for (unsigned i = 0; i < live.protocolCount; ++i) pr.x.protocols[i] = live.protocols[i];
  RingLayout l = ringLayout(pr.x, gArgs.slots);
  note("xHCI version %x.%02x, caplength %#x, %u slots (%u used), %u ports, %u scratchpad buffers, ERST max %u, AC64 %u CSZ %u PPC %u; "
       "doorbells %#x runtime %#x; protocols %u; region %#x bytes%s%s",
       pr.x.hciVersion >> 8, pr.x.hciVersion & 0xff, pr.x.capLength, pr.x.maxSlots, l.slots, pr.x.maxPorts, hcsScratchpads(pr.x.cap[2]),
       hcsErstMax(pr.x.cap[2]), pr.x.ac64, pr.x.csz, pr.x.ppc, pr.x.dbOff, pr.x.rtsOff, pr.x.protocolCount, l.bytes, l.error ? ": " : "",
       l.error ? l.error : "");
  if (l.error) {
    stage(-11, l.error);
    return false;
  }
  stage(12, "DMA region");
  if (!dmaAlloc(l.bytes)) {
    stage(-12, "no 64 KiB aligned contiguous DMA region");
    return false;
  }
  note("dma: %#x bytes at %#llx (%s), write-combined CPU mapping %p", gDma.bytes, (unsigned long long)gDma.bus,
       gDma.below4g ? "below 4 GiB: the 64-bit halves' order cannot matter" : "above 4 GiB: high halves first", gDma.va);
  pr.rings.l = l;
  pr.rings.bus = gDma.bus;
  stage(13, "xHCI halt and HCRST");
  const ResetResult rs = xhciReset(gHal, pr.x);
  note("xHCI reset: USBCMD %08x USBSTS %08x (was running %u; CNR %u us, halt %u us, HCRST + CNR %u us): %s", rs.usbcmd, rs.usbsts,
       rs.wasRunning, rs.cnrUs, rs.haltUs, rs.resetUs, rs.ok ? "ok" : rs.why);
  if (!rs.ok) {
    stage(-13, rs.why);
    return false;
  }
  stage(14, "xHCI rings: DCBAA, command ring, event ring, ERST, scratchpads");
  const InitResult in = xhciInit(gHal, pr.x, pr.rings);
  note("xHCI rings: DCBAAP %#llx CRCR %#llx ERSTBA %#llx ERDP %#llx CONFIG %08x PAGESIZE %08x USBSTS %08x: %s",
       (unsigned long long)in.dcbaap, (unsigned long long)in.crcr, (unsigned long long)in.erstba, (unsigned long long)in.erdp, in.config,
       in.pageSize, in.usbsts, in.ok ? "read back" : in.why);
  if (!in.ok) {
    stage(-14, in.why);
    return false;
  }
  stage(15, "root port power");
  const PortsResult ports = portsUp(gHal, pr.x);
  note("ports: %u, %u switched on (PPC %u)", ports.count, ports.powered, pr.x.ppc);
  stage(16, "run (RS 1, polled: no interrupt enabled)");
  const RunResult run = xhciRun(gHal, pr.x);
  note("xHCI run: USBCMD %08x USBSTS %08x after %u us: %s", run.usbcmd, run.usbsts, run.waitedUs, run.ok ? "running" : run.why);
  if (!run.ok) {
    stage(-16, run.why);
    return false;
  }
  pr.running = true;
  stage(17, "No-Op command");
  const NoopResult n = noop(gHal, pr.x, pr.rings);
  note("No-Op: event %08x %08x %08x %08x: type %u code %u for TRB %#llx (expected %#llx) after %u us, %u other events (ports %#x), "
       "USBSTS %08x: %s",
       n.completion.d[0], n.completion.d[1], n.completion.d[2], n.completion.d[3], n.completion.type(), n.completion.code(),
       (unsigned long long)n.completion.pointer(), (unsigned long long)n.trb, n.waitedUs, n.other, n.portEvents, n.usbsts,
       n.ok ? "PASS" : n.why);
  if (!n.ok) stage(-17, n.why);
  pr.noopOk = n.ok;
  return n.ok;
}

void protocolLines(Xhci &x)
{
  const Clocks clks = surveyClocks(load, gArgs.baldur != 0);
  const Xhci walk = surveyXhci(clks, surveyCore(clks, load), 1, load);
  x.protocolCount = walk.protocolCount;
  for (unsigned i = 0; i < walk.protocolCount; ++i) x.protocols[i] = walk.protocols[i];
  for (unsigned i = 0; i < x.protocolCount; ++i) {
    const Protocol &p = x.protocols[i];
    char lpm[96] = "";
    if (p.major == 2)
      snprintf(lpm, sizeof lpm, "; USB 2 LPM: HLC %u BLC %u (Linux: hardware LPM off)", (p.ports & kProtoHlc) != 0,
               (p.ports & kProtoBlc) != 0);
    note("xHCI protocol USB %x.%02x ports %u..%u: dword 2 %08x%s", p.major, p.minor, p.portOffset,
         p.portCount ? p.portOffset + p.portCount - 1 : p.portOffset, p.ports, lpm);
  }
  if (!walk.walked) note("xHCI protocols: not walked (%s)", walk.why);
}

void portLine(const Xhci &x, unsigned port, uint32_t v, const char *what)
{
  note("port %u (USB %u)%s%s PORTSC %08x: connected %u enabled %u power %u reset %u over-current %u, link state %u, speed %s, changes %03x",
       port, portMajor(x, port), *what ? " " : "", what, v, (v & kPortCcs) != 0, (v & kPortPed) != 0, (v & kPortPp) != 0, (v & kPortPr) != 0,
       (v & kPortOca) != 0, portLinkState(v), speedName(portSpeed(v)), (v & kPortChangeBits) >> 17);
}

void portsReport(Probe &pr, char *summaryOut, size_t size)
{
  stage(18, "root ports: connection (and, with sm8750-usbhost-reset=1, a USB 2 port reset)");
  size_t used = 0;
  summaryOut[0] = 0;
  const unsigned count = pr.x.maxPorts < 16 ? pr.x.maxPorts : 16;
  for (unsigned i = 1; i <= count; ++i) {
    const uint32_t v = gHal.rd(portscAt(pr.x, i));
    portLine(pr.x, i, v, "");
    const char *state = (v & kPortCcs) ? "connected" : "-";
    if ((v & kPortCcs) && gArgs.reset && portMajor(pr.x, i) == 2) {
      const PortResetResult r = portReset(gHal, pr.x, i);
      note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
           r.ok ? speedName(portSpeed(r.after)) : "", r.ok ? " speed" : "");
      state = r.ok ? speedName(portSpeed(r.after)) : "reset failed";
    } else {
      portAck(gHal, pr.x, i, v);
    }
    if (used < size) used += size_t(snprintf(summaryOut + used, size - used, "%s%u:%s", i > 1 ? " " : "", i, state));
  }
  uint32_t ports = 0;
  const unsigned events = drainEvents(gHal, pr.x, pr.rings, &ports);
  if (events) note("events: %u more (port status changes for ports %#x), acknowledged", events, ports);
}

void portWatch(Probe &pr, uint32_t seconds)
{
  if (!seconds) return;
  stage(19, "port watch (plug and unplug now)");
  const unsigned count = pr.x.maxPorts < 16 ? pr.x.maxPorts : 16;
  uint32_t last[16] = {};
  for (unsigned i = 1; i <= count; ++i) last[i - 1] = gHal.rd(portscAt(pr.x, i)) & ~kPortChangeBits;
  const uint64_t start = nowMs(), end = gHostDeadline ? gHostDeadline : start + uint64_t(seconds) * 1000;
  unsigned changes = 0;
  while (nowMs() < end) {
    IOSleep(gArgs.period);
    uint32_t ports = 0;
    drainEvents(gHal, pr.x, pr.rings, &ports);
    for (unsigned i = 1; i <= count; ++i) {
      const uint32_t v = gHal.rd(portscAt(pr.x, i));
      if ((v & ~kPortChangeBits) == last[i - 1] && !(v & kPortChangeBits)) continue;
      const uint64_t at = nowMs() - start;
      char what[32];
      snprintf(what, sizeof what, "+%llu.%01llu s:", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
      if ((v & ~kPortChangeBits) != last[i - 1]) {
        ++changes;
        portLine(pr.x, i, v, what);
      }
      last[i - 1] = v & ~kPortChangeBits;
      if ((v & kPortCcs) && !(v & kPortPed) && (v & kPortCsc) && gArgs.reset && portMajor(pr.x, i) == 2) {
        const PortResetResult r = portReset(gHal, pr.x, i);
        note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
             r.ok ? speedName(portSpeed(r.after)) : "");
        last[i - 1] = gHal.rd(portscAt(pr.x, i)) & ~kPortChangeBits;
      } else {
        portAck(gHal, pr.x, i, v);
      }
    }
  }
  note("port watch done: %u changes in %u s; USBSTS %08x", changes, seconds, gHal.rd(xhciAt(pr.x).op + kOpUsbSts));
}

bool hostEnd(Probe *pr, const SwitchResult &sw, bool back)
{
  if (pr && pr->x.sane) {
    const StopResult st = xhciStop(gHal, pr->x);
    note("xHCI stop: halted and reset: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
    if (!st.ok) { stage(-20, "xHCI stop unconfirmed: device reclaim forbidden"); return false; }
    pr->running = false;
  }
  if (!back) {
    note("host mode kept (sm8750-usbhost-back=0): the core stays in the host role until the next boot");
    return true;
  }
  stage(20, "back to device mode (sm8750-usbhost-back)");
  const BackResult b = backToDevice(gHal, sw, policy());
  note("back: GCTL %08x (PRTCAPDIR %u) GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL %08x QSCRATCH hs %08x ss %08x; GCTL soft reset %u, "
       "override restored %u; %u stores: %s",
       b.now.gctl, prtcap(b.now.gctl), b.now.gusb2, b.now.gusb3, b.now.guctl, b.now.qsHs, b.now.qsSs, b.gctlReset, b.overrideRestored,
       b.stores, b.ok ? "device role (Sm8750Dwc3's takeover programs the rest)" : b.why);
  note("back: GUCTL1 %08x (found %08x), GCTL clock gating %s (found %s)", b.now.guctl1, sw.found.guctl1,
       (b.now.gctl & kGctlDsblClkGtng) ? "off" : "on", (sw.found.gctl & kGctlDsblClkGtng) ? "off" : "on");
  if (!b.ok) stage(-20, b.why);
  return b.ok;
}

AppleState appleState(const Xhci &x, bool scanDevices)
{
  AppleState s = {};
  const XhciAt at = xhciAt(x);
  s.usbcmd = load(at.op + kOpUsbCmd);
  s.usbsts = load(at.op + kOpUsbSts);
  for (unsigned i = 0; i < 4 && i < x.maxPorts; ++i) s.portsc[i] = load(portscAt(x, i + 1));
  for (unsigned i = 0; i < 2 && i < x.maxPorts; ++i) {
    s.pmsc[i] = load(portscAt(x, i + 1) + kPortPmsc);
    s.hlpmc[i] = load(portscAt(x, i + 1) + kPortHlpmc);
  }
  s.dcbaap = rd64(gHal, at.op + kOpDcbaap);
  s.erstba = rd64(gHal, at.rt + kRtIr0 + kIrErstba);
  s.erdp = rd64(gHal, at.rt + kRtIr0 + kIrErdp) & ~0xfull;
  s.mfindex = load(at.rt + kRtMfindex);
  s.iman = load(at.rt + kRtIr0 + kIrIman);
  s.power = gAppleXhci ? uint32_t(gAppleXhci->getPowerState()) : ~0u;
  const bool anyConnected = ((s.portsc[0] | s.portsc[1]) & kPortCcs) != 0;
  if (scanDevices || shouldScanUsbDevices(anyConnected, 0u)) {
    s.devices = usbDevices(&s.vidPid);
  }
  return s;
}

void appleLine(const char *when, const AppleState &s)
{
  const NubIrq &q = gNubIrq;
  note("Apple xHCI %s: USBCMD %08x USBSTS %08x IMAN %08x MFINDEX %04x PORTSC %08x %08x ERDP %#llx; power state %d; "
       "USB devices %u (last %04x:%04x)", when, s.usbcmd, s.usbsts, s.iman, s.mfindex, s.portsc[0], s.portsc[1],
       (unsigned long long)s.erdp, int(s.power), s.devices, s.vidPid >> 16, s.vidPid & 0xffff);
  note("Apple xHCI %s: DCBAAP %#llx ERSTBA %#llx (%s); interrupt %s: %llu entries %llu strays %llu polls %llu delivered, %llu enables "
       "(%llu refused) %llu disables, %llu registered %llu unregistered",
       when, (unsigned long long)s.dcbaap, (unsigned long long)s.erstba,
       ((s.dcbaap | s.erstba | s.erdp) >> 32) ? "64-bit addresses: the write order matters" : "below 4 GiB",
       q.src.registers ? nubPath() : "not registered", (unsigned long long)q.entries, (unsigned long long)q.strays,
       (unsigned long long)q.polls, (unsigned long long)q.src.delivered, (unsigned long long)q.src.enables,
       (unsigned long long)q.src.refused, (unsigned long long)q.src.disables, (unsigned long long)q.src.registers,
       (unsigned long long)q.src.unregisters);
  note("Apple xHCI %s: PORTPMSC %08x %08x (hardware LPM %u %u, L1S %u %u) PORTHLPMC %08x %08x", when, s.pmsc[0], s.pmsc[1],
       (s.pmsc[0] & kPmscHle) != 0, (s.pmsc[1] & kPmscHle) != 0, s.pmsc[0] & kPmscL1sMask, s.pmsc[1] & kPmscL1sMask, s.hlpmc[0],
       s.hlpmc[1]);
}

void applePmLine(const char *when)
{
  if (!gAppleXhci) return;
  IORegistryEntry *link = gAppleXhci->getParentEntry(gIOPowerPlane);
  IOService *parent = link ? OSDynamicCast(IOService, link->getParentEntry(gIOPowerPlane)) : nullptr;
  note("Apple xHCI %s: power state %u, power plane %s, parent %s (power state %ld)", when, unsigned(gAppleXhci->getPowerState()),
       gAppleXhci->inPlane(gIOPowerPlane) ? "yes" : "NO", parent ? parent->getName() : "-",
       parent ? long(parent->getPowerState()) : -1L);
}

bool appleUp()
{
  gNubIrq.src.open();
  for (int i = 0; i < kNubSources - 1; ++i) {
    gNubIrq.sec[i].enabled = false;
    gNubIrq.sec[i].action = nullptr;
    gNubIrq.sec[i].target = nullptr;
    gNubIrq.sec[i].refcon = nullptr;
    gNubIrq.sec[i].nub = nullptr;
  }
  gNubIrq.storm.count = 0;
  gNubIrq.storm.start = 0;
  gNubIrq.logged = 0;
  stage(30, "the host stack's gate resource Sm8750UsbHostStack (IOUSBHostFamily's and IOUSBMassStorageDriver's resource personalities)");
  IOService::publishResource(kStackGate);
  IOService *resources = nullptr;
  const char *const names[2] = {"AppleUSBHostResources", "AppleUSBHostResourcesTypeC"};
  for (unsigned i = 0; i < 2 && !resources; ++i) {
    OSDictionary *match = IOService::serviceMatching(names[i]);
    resources = match ? IOService::waitForMatchingService(match, (i ? 1ull : 10ull) * kSecondScale) : nullptr;
    OSSafeReleaseNULL(match);
  }
  note("stack: %s %s", resources ? resources->getMetaClass()->getClassName() : "AppleUSBHostResources",
       resources ? "up (IOUSBHostFamily loaded through the gate)" :
                   "not up within 11 s (no IOUSBHostFamily in this kernel collection: SM8750_USBHOST_STACK=1, or its personality's gate)");
  const bool resourcesReady = resources != nullptr;
  OSSafeReleaseNULL(resources);
  if (!resourcesReady || !controllerClassPresent()) return false;
  const OSObject *cable = IOService::getResourceService()->getProperty("AppleUSBCableType");
  const OSString *cableName = OSDynamicCast(OSString, cable);
  note("stack: resource AppleUSBCableType %s", cableName ? cableName->getCStringNoCopy() : cable ? "(not a string)" : "(none)");
  const bool present = controllerClassPresent();
  stage(31, "Sm8750UsbHostNub: usb-host0, the core's first 32 KiB, bus-number 0, interrupt source 0");
  gNub = makeNub();
  if (!gNub) {
    stage(-31, "the nub could not be made or attached");
    return false;
  }
  gNub->setProperty("UsbHostControllerUSB2LPMPolicy", uint64_t(0), 32);
  note("nub: %s attached to the platform expert (memory %#llx + %#x, interrupt 0 = %s)", gNub->getName(), (unsigned long long)kXhci,
       kXhciBytes, gArgs.irq ? "SPI 133 through ArmCpu, polled if Sm8750Dwc3 has it" : "polled (sm8750-usbhost-irq=0)");
  char what[160] = "nub only (sm8750-usbhost-attach=0)";
  if (gArgs.attach == 1)
    snprintf(what, sizeof what, "%s through its personality (registerService)", controllerClass());
  else if (gArgs.attach == 2)
    snprintf(what, sizeof what, "%s allocated by name, init/attach/start (no personality)", controllerClass());
  else if (gArgs.attach == 3)
    snprintf(what, sizeof what, "%s through its personality, then allocated by name if no client matched (one boot answers both)",
             controllerClass());
  stage(32, what);
  if (gArgs.attach == 0) {
    note("attach: none (sm8750-usbhost-attach=0): the nub is not registered");
  } else if (!present) {
    note("attach: skipped: no %s class", controllerClass());
  } else if (gArgs.attach == 2) {
    gAppleXhci = attachDirect(gNub);
  } else {
    gNub->registerService();
    for (unsigned i = 0; i < 100 && !gAppleXhci; ++i) {
      IOSleep(100);
      gAppleXhci = copyClient(gNub);
    }
    note("attach: %s", gAppleXhci ? "a client on the nub" :
         gArgs.attach == 3 ? "no client within 10 s (the personality did not match, or its start failed): allocating the class by "
                             "name now (sm8750-usbhost-attach=3)"
                           : "no client within 10 s (the personality did not match, or its start failed: "
                             "sm8750-usbhost-attach=2 logs the allocation and start)");
    if (!gAppleXhci && gArgs.attach == 3) note("attach: no direct fallback while asynchronous matching may still own the nub");
  }
  if (gAppleXhci)
    note("attach: client %s, power state %u", gAppleXhci->getMetaClass()->getClassName(), unsigned(gAppleXhci->getPowerState()));
  if (!gAppleXhci) return false;
  return strcmp(gAppleXhci->getMetaClass()->getClassName(), controllerClass()) == 0;
}

static volatile uint32_t gAppleStarted;
static void appleStartThread(void *, wait_result_t)
{
  const bool ok = appleUp();
  __atomic_store_n(&gAppleStarted, ok ? 1u : 2u, __ATOMIC_RELEASE);
}

int appleUpBounded(uint64_t deadline, const Xhci &x)
{
  __atomic_store_n(&gAppleStarted, 0u, __ATOMIC_RELEASE);
  thread_t t = nullptr;
  if (kernel_thread_start(appleStartThread, nullptr, &t) != KERN_SUCCESS) return 0;
  thread_deallocate(t);
  const uint64_t local = nowMs() + 25000;
  const uint64_t end = deadline < local ? deadline : local;
  while (!__atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE) && nowMs() < end) {
    IOSleep(10);
    traceSample(x);
  }
  const uint32_t result = __atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE);
  return result == 1 ? 1 : result == 2 ? 0 : -1;
}

void appleWatchBegin(const Xhci &x, AppleWatch &w)
{
  stage(33, "watch of Apple's xHCI (registers from our side, interrupt counts, IOUSBHostDevice services)");
  w.last = appleState(x);
  if (gArgs.baldur) {
    const bool anyConnected = ((w.last.portsc[0] | w.last.portsc[1]) & kPortCcs) != 0;
    baldurSetWfiHold(anyConnected);
  }
  appleLine("+0 s", w.last);
  applePmLine("+0 s");
  if (gSelfService) {
    char live[240];
    snprintf(live, sizeof live, "host live | %s %s | USBCMD %08x USBSTS %08x | PORTSC %08x %08x | USB devices %u (last %04x:%04x) | irq %s",
             controllerClass(), gAppleXhci ? "attached" : "not attached", w.last.usbcmd, w.last.usbsts, w.last.portsc[0], w.last.portsc[1],
             w.last.devices, w.last.vidPid >> 16, w.last.vidPid & 0xffff, gNubIrq.src.registers ? nubPath() : "-");
    gSelfService->setProperty("sm8750-usbhost-host", live);
  }
  w.start = w.lastLine = nowMs();
}

void publishBaldurPm(IOService *self, const char *detail, unsigned devices, uint32_t vidPid)
{
  if (!self) return;
  HostPmState st = HostPmState::idle;
  uint32_t sleeps = 0, wakes = 0, tdOk = 0, tdFail = 0, rsOk = 0, rsFail = 0;
  uint64_t downMs = 0, upMs = 0;
  bool smmuRestored = false;
  if (gBaldurPmLock) {
    IOLockLock(gBaldurPmLock);
    st = gBaldurPm.state;
    sleeps = gBaldurPm.sleeps;
    wakes = gBaldurPm.wakes;
    tdOk = gBaldurPm.teardownOk;
    tdFail = gBaldurPm.teardownFail;
    rsOk = gBaldurPm.restoreOk;
    rsFail = gBaldurPm.restoreFail;
    downMs = gBaldurPm.lastDownMs;
    upMs = gBaldurPm.lastUpMs;
    smmuRestored = gBaldurPm.lastSmmuRestored;
    IOLockUnlock(gBaldurPmLock);
  }
  char buf[260];
  snprintf(buf, sizeof buf,
           "state=%s (%s) sleeps=%u (ok=%u fail=%u last=%llums) wakes=%u (ok=%u fail=%u last=%llums smmu=%s) devs=%u (%04x:%04x) g30=%u",
           hostPmStateName(st), detail ? detail : "-", sleeps, tdOk, tdFail, (unsigned long long)downMs,
           wakes, rsOk, rsFail, (unsigned long long)upMs, smmuRestored ? "restored" : "intact",
           devices, vidPid >> 16, vidPid & 0xffffu, gBaldurUsbPort);
  self->setProperty("sm8750-usbhost-pm", buf);
}

bool baldurSleepWanted()
{
  if (!gBaldurPmLock) return false;
  IOLockLock(gBaldurPmLock);
  const bool w = gBaldurPm.sleepWanted;
  IOLockUnlock(gBaldurPmLock);
  return w;
}

void appleTick(const Xhci &x, AppleWatch &w)
{
  const AppleState s = appleState(x, shouldScanUsbDevices(false, w.last.devices));
  if (gArgs.baldur) {
    const bool anyConnected = ((s.portsc[0] | s.portsc[1]) & kPortCcs) != 0;
    baldurSetWfiHold(anyConnected);
    if (gArgs.usbPort < 0) {
      if (anyConnected || baldurGadgetLinkActive()) {
        gBaldurEmptyTicks = 0;
      } else if (++gBaldurEmptyTicks >= 15u) {
        gBaldurEmptyTicks = 0;
        baldurSetUsbPort(gBaldurUsbPort ^ 1u);
      }
    }
  }
  const AppleState &last = w.last;
  const bool changed = s.usbcmd != last.usbcmd || (s.usbsts & ~kUsbStsEint) != (last.usbsts & ~kUsbStsEint) || s.portsc[0] != last.portsc[0] ||
                       s.portsc[1] != last.portsc[1] || s.dcbaap != last.dcbaap || s.erstba != last.erstba || s.power != last.power ||
                       s.devices != last.devices || s.vidPid != last.vidPid ||
                       (((s.pmsc[0] ^ last.pmsc[0]) | (s.pmsc[1] ^ last.pmsc[1])) & ~kPmscL1sMask) != 0;
  if (changed || nowMs() - w.lastLine >= 30000) {
    char when[32];
    const uint64_t at = nowMs() - w.start;
    snprintf(when, sizeof when, "+%llu.%01llu s", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
    appleLine(when, s);
    if (s.power != last.power) applePmLine(when);
    if (gSelfService) {
      const uint32_t fsr = (gArgs.baldur && gSmmu.va && gBaldurIdentityTx.ready) ? smmuRd(gBaldurIdentityPlan.cb() + kCbFsr) : 0u;
      const uint32_t iman1 = gNubIrq.rtVa ? rd32(uintptr_t(gNubIrq.rtVa) + 0x40u) : 0u;
      const uint32_t iman2 = gNubIrq.rtVa ? rd32(uintptr_t(gNubIrq.rtVa) + 0x60u) : 0u;
      char live[360];
      snprintf(live, sizeof live, "host live %s | %s %s | USBCMD %08x USBSTS %08x | PORTSC %08x %08x | USB devices %u (last %04x:%04x) | irq %s (%llu sec=%llu/%llu reg=%llu m0=%llu iman=%x/%x/%x) | g30=%u FSR %08x",
               when, controllerClass(), gAppleXhci ? "attached" : "not attached", s.usbcmd, s.usbsts, s.portsc[0], s.portsc[1],
               s.devices, s.vidPid >> 16, s.vidPid & 0xffff, gNubIrq.src.registers ? nubPath() : "-", (unsigned long long)gNubIrq.entries,
               (unsigned long long)gNubIrq.secCalls, (unsigned long long)gNubIrq.secPolls, (unsigned long long)gNubIrq.secRegs,
               (unsigned long long)gNubIrq.missed0, s.iman, iman1, iman2, gBaldurUsbPort, fsr);
      gSelfService->setProperty("sm8750-usbhost-host", live);
    }
    w.lastLine = nowMs();
  }
  w.last = s;
}

static volatile uint32_t gAppleTerminated;
static sm8750irq::Waiter gAppleTermWake;
static void appleTerminate(void *arg, wait_result_t)
{
  auto *nub = static_cast<Sm8750UsbHostNub *>(arg);
  const bool ok = nub->terminate(kIOServiceSynchronous);
  __atomic_store_n(&gAppleTerminated, ok ? 1u : 2u, __ATOMIC_RELEASE);
  gAppleTermWake.kick();
  nub->release();
}

bool appleDown(const Xhci &x)
{
  const auto closed = [](bool ok) {
    if (!nubQuiesce(true)) {
      note("usb-a2b interrupt delivery drain unconfirmed; controller held");
      return false;
    }
    return ok;
  };
  if (gNub) {
    __atomic_store_n(&gAppleTerminated, 0u, __ATOMIC_RELEASE);
    const uint32_t termSeen = gAppleTermWake.now();
    thread_t thread = nullptr;
    gNub->retain();
    if (kernel_thread_start(appleTerminate, gNub, &thread) != KERN_SUCCESS) { gNub->release(); return closed(false); }
    thread_deallocate(thread);
    const uint64_t end = nowMs() + 5000;
    while (!__atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE)) {
      const uint64_t cur = nowMs();
      if (cur >= end) break;
      const uint32_t rem = uint32_t(end - cur);
      gAppleTermWake.wait(termSeen, rem > 500u ? 500u : rem);
    }
    if (__atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE) != 1) {
      note("usb-a2b Apple termination unconfirmed; controller/DMA held for boot guard");
      return closed(false);
    }
    note("usb-a2b nub terminated: Apple stop completed");
    OSSafeReleaseNULL(gNub);
  }
  baldurSetWfiHold(false);
  if (!closed(true)) return false;
  OSSafeReleaseNULL(gAppleXhci);
  const StopResult st = xhciStop(gHal, x);
  note("xHCI stop: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
  return st.ok;
}

void appleStack(const Xhci &x, uint32_t seconds)
{
  appleUp();
  AppleWatch w;
  appleWatchBegin(x, w);
  const uint64_t end = gHostDeadline ? gHostDeadline : w.start + uint64_t(seconds) * 1000;
  while (nowMs() < end) {
    IOSleep(gArgs.period);
    appleTick(x, w);
  }
}

bool baldurSwitchHost(SwitchResult &sw)
{
  if (hostSwitchLogged(sw)) return true;
  if (gArgs.baldur && gArgs.utmi && !sw.csftrst) {
    using namespace sm8750hw;
    const uint64_t cfg = kQscratch + kQsGeneralCfg;
    store(cfg, load(cfg) | kQsPipeUtmiClkDis);
    IODelay(100);
    store(cfg, load(cfg) & ~(kQsPipeUtmiClkSel | kQsPipe3PhystatusSw));
    IODelay(100);
    store(cfg, load(cfg) & ~kQsPipeUtmiClkDis);
    IODelay(1000);
    gArgs.utmi = 0;
    return hostSwitchLogged(sw);
  }
  return false;
}

bool baldurStartHardware(SwitchResult &sw, Xhci &x, bool isWake, bool *smmuRestored)
{
  gHostDeadline = nowMs() + 365ull * 86400ull * 1000ull;
  if (isWake && !baldurVerifyOrRestoreSmmu(smmuRestored)) return false;
  baldurPrepHostPhy();
  if (!baldurSwitchHost(sw)) return false;
  x = readCaps(gHal);
  if (!x.sane) {
    stage(-11, "the capability words are not an xHCI's");
    return false;
  }
  if (gArgs.probe) {
    Probe pr;
    const bool ok = xhciProbe(pr);
    note("baldur %s probe: %s", isWake ? "wake" : "boot", ok ? "PASS" : pr.running ? "FAIL" : "not reached");
    if (pr.running) {
      const StopResult st = xhciStop(gHal, pr.x);
      note("xHCI stop before %s: halted and reset: USBSTS %08x: %s", gArgs.a2 ? "our subclass of Apple's driver" : "Apple's driver",
           st.usbsts, st.ok ? "ok" : st.why);
    }
  }
  baldurSetWfiHold(true);
  if (!appleUp()) {
    (void)appleDown(x);
    return false;
  }
  return true;
}

void baldurAppleLoop(Xhci &x, SwitchResult &sw)
{
  AppleWatch w;
  bool watchReady = false;
  unsigned lastWakeDevs = ~0u;
  IOLockLock(gBaldurPmLock);
  const bool startedRunning = (gBaldurPm.state == HostPmState::running);
  IOLockUnlock(gBaldurPmLock);
  if (startedRunning) {
    appleWatchBegin(x, w);
    watchReady = true;
    publishBaldurPm(gSelfService, "boot-up", w.last.devices, w.last.vidPid);
  }
  while (nowMs() < gHostDeadline) {
    const uint32_t seen = gBaldurPmWake.now();
    if (gNub && __atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE) == 1u) {
      IOLockLock(gBaldurPmLock);
      const bool wasStuck = (gBaldurPm.state == HostPmState::stuck);
      IOLockUnlock(gBaldurPmLock);
      if (wasStuck) {
        note("baldur pm: late nub termination finished; releasing old nub");
        OSSafeReleaseNULL(gNub);
        (void)nubQuiesce(true);
        OSSafeReleaseNULL(gAppleXhci);
        (void)xhciStop(gHal, x);
        IOLockLock(gBaldurPmLock);
        gBaldurPm.resolveStuck(true);
        IOLockUnlock(gBaldurPmLock);
      }
    }
    IOLockLock(gBaldurPmLock);
    const HostPmStep step = gBaldurPm.nextStep();
    IOLockUnlock(gBaldurPmLock);
    if (step == HostPmStep::teardown) {
      const uint64_t t0 = nowMs();
      note("baldur pm: system will sleep -> tearing down xHCI host session cleanly");
      const bool downOk = appleDown(x);
      const uint64_t downMs = nowMs() - t0;
      const bool nubGone = (gNub == nullptr);
      IOLockLock(gBaldurPmLock);
      void *ref = gBaldurPm.finishTeardown(downOk, downMs, nubGone);
      const uint32_t sleepNo = gBaldurPm.sleeps;
      IOLockUnlock(gBaldurPmLock);
      watchReady = false;
      publishBaldurPm(gSelfService, downOk ? "asleep" : "teardown-warn", 0, 0);
      note("baldur pm: sleep #%u teardown %s in %llu ms (nub=%s); acknowledging sleep",
           sleepNo, downOk ? "ok" : "WARN", (unsigned long long)downMs, nubGone ? "gone" : "held");
      if (ref) acknowledgeSleepWakeNotification(ref);
      continue;
    }
    if (step == HostPmStep::restore) {
      const uint64_t t0 = nowMs();
      note("baldur pm: system woke -> restoring SM8850 USB host (SMMU + PHY + DWC3 + %s)", controllerClass());
      gBaldurEmptyTicks = 0;
      bool smmuRestored = false;
      const bool upOk = baldurStartHardware(sw, x, true, &smmuRestored);
      const uint64_t upMs = nowMs() - t0;
      IOLockLock(gBaldurPmLock);
      void *ref = gBaldurPm.finishRestore(upOk, upMs, smmuRestored);
      const uint32_t wakeNo = gBaldurPm.wakes, retriesLeft = gBaldurPm.retriesLeft;
      IOLockUnlock(gBaldurPmLock);
      if (ref) acknowledgeSleepWakeNotification(ref);
      if (upOk) {
        appleWatchBegin(x, w);
        watchReady = true;
        lastWakeDevs = w.last.devices;
        publishBaldurPm(gSelfService, "restored", w.last.devices, w.last.vidPid);
        note("baldur pm: wake #%u restored in %llu ms (%s attached, g30=%u, smmu=%s)",
             wakeNo, (unsigned long long)upMs, controllerClass(), gBaldurUsbPort, smmuRestored ? "restored" : "intact");
      } else {
        watchReady = false;
        publishBaldurPm(gSelfService, "restore-failed", 0, 0);
        note("baldur pm: wake #%u restore FAILED after %llu ms (retries left %u)",
             wakeNo, (unsigned long long)upMs, retriesLeft);
      }
      continue;
    }
    if (step == HostPmStep::retryWait) {
      gBaldurPmWake.wait(seen, 2000);
      IOLockLock(gBaldurPmLock);
      const bool doRetry = gBaldurPm.beginRetry();
      IOLockUnlock(gBaldurPmLock);
      if (doRetry) {
        const uint64_t t0 = nowMs();
        note("baldur pm: retrying SM8850 USB host restore");
        gBaldurEmptyTicks = 0;
        bool smmuRestored = false;
        const bool upOk = baldurStartHardware(sw, x, true, &smmuRestored);
        const uint64_t upMs = nowMs() - t0;
        IOLockLock(gBaldurPmLock);
        void *ref = gBaldurPm.finishRestore(upOk, upMs, smmuRestored);
        const uint32_t wakeNo = gBaldurPm.wakes;
        IOLockUnlock(gBaldurPmLock);
        if (ref) acknowledgeSleepWakeNotification(ref);
        if (upOk) {
          appleWatchBegin(x, w);
          watchReady = true;
          lastWakeDevs = w.last.devices;
          publishBaldurPm(gSelfService, "retry-ok", w.last.devices, w.last.vidPid);
          note("baldur pm: wake #%u retry restored in %llu ms", wakeNo, (unsigned long long)upMs);
        } else {
          publishBaldurPm(gSelfService, "retry-failed", 0, 0);
        }
      }
      continue;
    }
    if (step == HostPmStep::park) {
      gBaldurPmWake.wait(seen, 60000);
      continue;
    }
    uint32_t pollMs = gArgs.period;
    if (watchReady) {
      const HostPollPolicyInput pIn = {
        gArgs.period,
        ((w.last.portsc[0] | w.last.portsc[1]) & kPortCcs) != 0,
        w.last.devices,
        gArgs.usbPort < 0,
        nowMs() - w.start,
      };
      pollMs = computeHostPollPeriodMs(pIn);
    }
    gBaldurPmWake.wait(seen, pollMs);
    if (baldurSleepWanted()) continue;
    if (watchReady) {
      appleTick(x, w);
      if (w.last.devices != lastWakeDevs) {
        lastWakeDevs = w.last.devices;
        publishBaldurPm(gSelfService, "live", w.last.devices, w.last.vidPid);
      }
    }
  }
}

void hostSession(char *line, size_t size)
{
  const uint32_t session = gArgs.back;
  if (gArgs.baldur && gArgs.level == 6 && !session && gArgs.baldurPm && gBaldurPmLock) {
    for (;;) {
      const uint32_t seen = gBaldurPmWake.now();
      IOLockLock(gBaldurPmLock);
      const bool okStart = gBaldurPm.beginStart();
      IOLockUnlock(gBaldurPmLock);
      if (okStart) break;
      publishBaldurPm(gSelfService, "waiting-wake", 0, 0);
      gBaldurPmWake.wait(seen, 60000);
    }
    SwitchResult sw;
    Xhci x;
    const bool upOk = baldurStartHardware(sw, x, false, nullptr);
    IOLockLock(gBaldurPmLock);
    void *ref = gBaldurPm.finishStart(upOk);
    const bool wantSleep = gBaldurPm.sleepWanted;
    IOLockUnlock(gBaldurPmLock);
    if (ref) acknowledgeSleepWakeNotification(ref);
    if (!upOk && !wantSleep) {
      publishBaldurPm(gSelfService, "boot-failed", 0, 0);
      snprintf(line, size, "baldur boot start FAILED (%s)", sw.ok ? "xHCI/Apple attach failed" : sw.why);
      return;
    }
    baldurAppleLoop(x, sw);
    uint32_t vidPid = 0;
    const unsigned devices = usbDevices(&vidPid);
    snprintf(line, size, "baldur host ended | %s %s | USB devices %u (last %04x:%04x)",
             controllerClass(), gAppleXhci ? "attached" : "not attached", devices, vidPid >> 16, vidPid & 0xffff);
    return;
  }
  if (gArgs.baldur && !session) {
    gHostDeadline = nowMs() + 365ull * 86400ull * 1000ull;
    baldurPrepHostPhy();
  } else {
    gHostDeadline = session ? nowMs() + uint64_t(session) * 1000 : 0;
  }
  SwitchResult sw;
  if (!baldurSwitchHost(sw)) {
    snprintf(line, size, "switch FAILED (%s)", sw.why);
    if (gArgs.back && sw.stores) hostEnd(nullptr, sw, true);
    return;
  }
  if (gArgs.level == 5) {
    Probe pr;
    const bool ok = xhciProbe(pr);
    char ports[96] = "-";
    if (pr.running) {
      portsReport(pr, ports, sizeof ports);
      portWatch(pr, session);
    }
    hostEnd(&pr, sw, gArgs.back != 0);
    snprintf(line, size, "switch ok | No-Op %s | ports %s | smmu %s | dma %s | %s", ok ? "PASS" : pr.running ? "FAIL" : "not reached",
             ports, gArgs.smmu == 2 ? "identity" : gArgs.smmu ? "bypass" : "untouched", !gDma.va ? "none" : gDma.below4g ? "<4G" : ">4G",
             gArgs.back ? "back to device" : "host kept");
    return;
  }
  const Xhci x = readCaps(gHal);
  if (!x.sane) {
    stage(-11, "the capability words are not an xHCI's");
    snprintf(line, size, "switch ok | xHCI capability words not sane");
    if (gArgs.back) hostEnd(nullptr, sw, true);
    return;
  }
  const char *probe = "skipped";
  if (gArgs.probe) {
    Probe pr;
    probe = xhciProbe(pr) ? "PASS" : pr.running ? "FAIL" : "not reached";
    if (pr.running) {
      const StopResult st = xhciStop(gHal, pr.x);
      note("xHCI stop before %s: halted and reset: USBSTS %08x: %s", gArgs.a2 ? "our subclass of Apple's driver" : "Apple's driver",
           st.usbsts, st.ok ? "ok" : st.why);
    }
  }
  appleStack(x, session);
  uint32_t vidPid = 0;
  const unsigned devices = usbDevices(&vidPid);
  snprintf(line, size, "switch ok | probe %s | nub %s | %s %s | USB devices %u (last %04x:%04x) | interrupt %s | %s", probe,
           gNub ? "up" : "none", controllerClass(), gAppleXhci ? "attached" : "not attached", devices, vidPid >> 16,
           vidPid & 0xffff, gNubIrq.src.registers ? nubPath() : "-",
           gArgs.back ? "back to device" : "host kept");
  if (gArgs.back) {
    appleDown(x);
    hostEnd(nullptr, sw, true);
  }
}

}  // namespace sm8750usbhost_impl
