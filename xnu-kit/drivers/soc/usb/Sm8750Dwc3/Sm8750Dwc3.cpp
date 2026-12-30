// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Dwc3: a USB device-mode debug channel for native macOS on piano (SM8750) over the single USB-C port.
//
// The DWC3 core that the UEFI's debug fastboot used is taken over in device mode (no cold PHY bring-up: the firmware's
// power, clocks and PHY are assumed to still be on, and checked first) and enumerates as a composite device with two CDC-ACM
// functions, which the Mac's own CDC-ACM driver turns into /dev/cu.usbmodem* nodes:
//   port 0: the kernel console (the pstore-console ring of k27 0055/0058, else the message buffer) streamed live, with the
//           whole retained boot log replayed when the Mac opens the port, and a line-based kernel monitor (help, ioreg,
//           peek, reset, ...);
//   port 1: a byte pipe to user space, /dev/sm8750usb (sm8750-usb-shell=1), for a shell or `log stream` (docs);
//   with sm8750-usb-hid=1 a third port, input from the Mac into two HID devices; with sm8750-usb-net=1 a CDC-NCM network function
//   after the ports, whose macOS side is Sm8750UsbNet.cpp's IOEthernetController (an Ethernet link to the Mac).
// Apple's own device stack (IOUSBDeviceFamily, AppleUSBDeviceNCM) is not used: the macOS 27.0.1 VM kernel collection has no
// XDCI controller class to put under it (docs/drivers/usb-device-debug.md section 3).
//
// Default off. sm8750-usb=1 only reads (power, clocks, core, PHY, SMMU, repeater state into the console log); 2 takes the
// controller over; 3 also switches on GDSC/branch clocks it finds off. Every step is logged as "Sm8750Dwc3: ...".
// The USB thread's wait between passes follows the link (UsbIdle.h, docs/power-irq.md): 1 ms only while something moves, up to
// 250 ms with no host; sm8750-usb-irq=1 lets the core's interrupt (SPI 133) end a wait; sm8750-usb-idle=0 is the old 1 ms loop.
// System sleep: disconnect before the CPU freeze. On wake restore power, clocks, rails,
// repeater and M31 PHY, then rebuild the device controller and enumerate a new session.
// QSCRATCH remains guarded until the glue is clocked. USB host loans keep ownership.
// sm8750-usb-handoff=1 (default 0): Sm8750UsbHost may borrow the controller for host mode and give it back (UsbHandoff.h,
// docs/drivers/usb-host.md H3): released between passes on its ask (only while awake), the takeover run again on its reclaim.
// The cold start (UsbCold.h, docs/drivers/usb-device-debug.md section 17; sm8750-usb-cold=0|1|auto, default auto): before the takeover
// the USB thread reads the inherited state and, when it is not a running device controller (the normal power-on path, no ABL
// fastboot), brings the GDSC, clocks, rails (RPMh, under Sm8750Gpu's DRV-2 lock word), the eUSB2 repeater and the M31 PHY up from
// this driver's own tables; after RUN_STOP a link watch runs the cold start when no host resets the device within
// sm8750-usb-cold-wait seconds (at most 3 cold starts a boot). sm8750-usb-cold-sim=MASK first leaves the hardware as the normal path
// may (a test from ABL fastboot); the monitor's `usb cold [sim MASK]` does the same live.
// The role rule (C6, docs/forensics-2026-11-11.md section 7.6): no device register while GCTL reads another role, no xHCI register
// outside the host role. c2 and the takeover's gate leave the core in the device role (the xHCI halted, PRTCAPDIR, then the device
// soft reset; the block reset when that is not shown done); the gadget refuses outside the device role; coreRd/coreWr refuse too.
#include "Sm8750Dwc3Internal.h"

using namespace sm8750usb;
using namespace dwc3_internal;

extern "C" {
// Post-mortem breadcrumbs (also in the console log): the last takeover stage reached, negative when it failed there; the last cold
// start step (1..5 = c1..c5, 6 done), negative where its hard part failed.
volatile int32_t sm8750_dwc3_stage = 0;
volatile int32_t sm8750_dwc3_cold = 0;
}

namespace dwc3_internal {

Args gArgs;
IOLock *gLock;
volatile uint32_t gRoleSeen = 0xffu, gRoleRefused, gRoleRefusedFirst;
sm8750irq::Waiter gWake;
sm8750irq::SpiLine gIrqLine;
sm8750irq::MissGuard gIrqMiss = sm8750irq::missGuard(3);
volatile uint32_t gIrqTaken;   // entries that masked events: the thread tells an interrupt from a kick by it
bool gIrqMode;
UsbTier gTier = UsbTier::busy;
IOLock *gSleepLock;
UsbSleep gSleep;
uint32_t gSleepAsk = kAskNone, gSleepSeq, gSleepDone;
volatile uint32_t gColdAsk;
uint64_t gColdAskAtMs;
Ring gTx[kPorts], gRx1, gRx2, gNotes;   // gRx2: the input port's command bytes (sm8750-usb-hid=1)
volatile bool gHidReleaseWanted;        // the input port closed or the bus reset: the HID thread releases everything
Sm8750UsbHID *gHidDevice[2];             // keyboard, pointer (sm8750-usb-hid=1)
HidCounters gHid;
uint16_t gLines[kPorts];
bool gLive = true, gEcho = true;
volatile bool gAbort;
KernelHal gHal;
Gadget<KernelHal> gGadget;
bool gRunning;
unsigned gWedgeTotal;
uint64_t gWedgeSimAtMs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes, IOOptionBits cache)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | cache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}

void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  baldur_log::vlogf("Sm8750Dwc3: ", fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  sm8750_dwc3_stage = value;
  note("%s %s", value < 0 ? "FAILED at" : "stage", what);
}

uint64_t nowNs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns;
}

static bool roleAllows(uint32_t off)
{
  const uint32_t role = __atomic_load_n(&gRoleSeen, __ATOMIC_RELAXED);
  if ((dwc3::isDeviceReg(off) && role != dwc3::ROLE_DEVICE) || (dwc3::isXhciReg(off) && role != dwc3::ROLE_HOST)) {
    if (__atomic_fetch_add(&gRoleRefused, 1u, __ATOMIC_RELAXED) == 0) gRoleRefusedFirst = off;
    return false;
  }
  return true;
}

uint32_t coreRd(uint32_t off)
{
  if (!roleAllows(off)) return 0;
  const uint32_t v = rd32(gDwc.va + off);
  if (off == dwc3::GCTL) __atomic_store_n(&gRoleSeen, dwc3::roleOf(v), __ATOMIC_RELAXED);
  return v;
}

void coreWr(uint32_t off, uint32_t v)
{
  if (!roleAllows(off)) return;
  wr32(gDwc.va + off, v);
  if (off == dwc3::GCTL) __atomic_store_n(&gRoleSeen, dwc3::roleOf(v), __ATOMIC_RELAXED);
}

void usbKick() { gWake.kick(); }

bool ringAlloc(Ring &r, uint32_t size)
{
  r.buf = static_cast<uint8_t *>(IOMallocData(size));
  r.size = size;
  r.head = r.tail = 0;
  r.dropped = 0;
  return r.buf != nullptr;
}

namespace {

bool dtCompatibleHas(IORegistryEntry *entry, const char *needle)
{
  if (!entry) return false;
  OSData *compat = OSDynamicCast(OSData, entry->getProperty("compatible"));
  if (!compat) return false;
  const char *p = static_cast<const char *>(compat->getBytesNoCopy());
  const unsigned len = compat->getLength();
  if (!p || !len) return false;
  for (unsigned i = 0; i < len;) {
    const unsigned n = unsigned(strnlen(p + i, len - i));
    if (strcmp(p + i, needle) == 0) return true;
    i += n + 1;
  }
  return false;
}

bool detectBaldur(IOService *provider = nullptr)
{
  if (bootArg("baldur-usb", 0) || bootArg("baldur-usbhost", 0) || bootArg("baldur-battery", 0)) return true;
  if (dtCompatibleHas(provider, "lenovo,baldur") || dtCompatibleHas(provider, "qcom,kaanapali")) return true;
  IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane);
  const bool hit = dtCompatibleHas(root, "lenovo,baldur") || dtCompatibleHas(root, "qcom,kaanapali");
  if (root) root->release();
  return hit;
}

void readArgs(IOService *provider = nullptr)
{
  gArgs.baldur = detectBaldur(provider);
  gArgs.level = bootArg("sm8750-usb", 0);
  if (!gArgs.level && bootArg("baldur-usb", 0)) gArgs.level = 2;
  gArgs.phy = bootArg("sm8750-usb-phy", 0);
  gArgs.smmu = bootArg("sm8750-usb-smmu",
      bootArg("sm8750-usb-handoff", 0) && bootArg("sm8750-usbhost-handoff", 0) == 6 ? 2 : 1);
  gArgs.utmi = bootArg("sm8750-usb-utmi", 1);
  gArgs.delay = bootArg("sm8750-usb-delay", 0);
  gArgs.shell = bootArg("sm8750-usb-shell", 0);
  gArgs.poke = bootArg("sm8750-usb-poke", 0);
  gArgs.replay = bootArg("sm8750-usb-replay", 1);
  gArgs.phyread = bootArg("sm8750-usb-phyread", 1);
  gArgs.spmi = bootArg("sm8750-usb-spmi", 1);
  gArgs.pid = bootArg("sm8750-usb-pid", kProduct) & 0xffff;
  gArgs.trace = bootArg("sm8750-usb-trace", 400);
  gArgs.hid = bootArg("sm8750-usb-hid", 0);
  gArgs.hidHold = bootArg("sm8750-usb-hid-hold", 3000);
  gArgs.net = bootArg("sm8750-usb-net", 0);
  gArgs.netTxFlow = bootArg("sm8750-usb-net-txflow", 0);
  gArgs.netFifo = bootArg("sm8750-usb-net-fifo", 1);
  gArgs.ss = bootArg("sm8750-usb-ss", 0);
  gArgs.irq = bootArg("sm8750-usb-irq", gArgs.ss ? 1 : 0);
  gArgs.idle = bootArg("sm8750-usb-idle", 1);
  gArgs.handoff = bootArg("sm8750-usb-handoff", 0);
  if (!gArgs.idle) gArgs.irq = 0;   // the old loop is the old loop
  char text[16] = {};
  const bool given = PE_parse_boot_arg_str("sm8750-usb-cold", text, sizeof text);
  gArgs.cold = cold::parseMode(text, given, &gArgs.coldKnown);
  gArgs.coldSteps = bootArg("sm8750-usb-cold-steps", cold::kStepsDefault) & cold::kStepsAll;
  gArgs.coldSim = bootArg("sm8750-usb-cold-sim", 0) & cold::kSimAll;
  gArgs.coldWait = bootArg("sm8750-usb-cold-wait", cold::kWatchDefaultS);
  if (gArgs.coldWait > 3600) gArgs.coldWait = 3600;
  gArgs.wedgeSim = bootArg("sm8750-usb-wedge-sim", 0);
  char portText[16] = {};
  gArgs.usbPort = -1;
  if (PE_parse_boot_arg_str("baldur-usb-port", portText, sizeof portText)) {
    if (portText[0] == '0' && !portText[1]) gArgs.usbPort = 0;
    else if (portText[0] == '1' && !portText[1]) gArgs.usbPort = 1;
  }
}

uint32_t gLastDsts = ~0u;
unsigned &gWedgeRow = gGadget.recoveryRow;
bool &gWedgeGaveUp = gGadget.recoveryGaveUp;

// coldStart: UsbCold.h's c1..c5 first (power, stop, rails, repeater, M31 PHY), instead of trusting what the firmware left.
bool takeover(bool coldStart, bool restored = false, bool prepared = false)
{
  using namespace dwc3;
  using namespace sm8750hw;
  stage(10, "takeover: power and clocks");
  if (coldStart) {
    stage(11, "takeover: cold start (sm8750-usb-cold: power, stop, rails, repeater, M31 PHY)");
    ColdHal h;
    gColdRan = true;
    ++gWatch.colds;
    if (prepared) cold::finishColdStart(h, gArgs.coldSteps, gColdLast, gArgs.baldur);
    else gColdLast = coldMap() ? cold::coldStart(h, gArgs.coldSteps, gArgs.baldur) : cold::Result{};
    if (!gColdLast.ok() || !coldMap()) { stage(-11, "takeover: the cold start (its 'cold cN FAILED' line names the step)"); return false; }
    gCoreClocked = true;
    gSnpsId = 0;   // read again below
  } else {
    // The glue's clocks as GCC reads them now (a test hook or a hand-off may have changed them since the probe).
    gCoreClocked = glueClocked();
    if (!gCoreClocked && gArgs.level >= 3) gCoreClocked = enableClocks();
  }
  if (!gCoreClocked) { stage(-10, "takeover: the core is not powered/clocked (sm8750-usb=3 switches GDSC and clocks on)"); return false; }
  if (!gSnpsId) probeCore();
  const uint32_t ip = gSnpsId >> 16;
  if (ip != 0x5533 && ip != 0x3331 && ip != 0x3332) { stage(-11, "takeover: GSNPSID is not a DWC_usb3x core"); return false; }
  const bool dwc31 = ip != 0x5533;
  // Port p uses IN endpoints 2p+1 and 2p+2 (EP0 IN is the first): two ports need 5, the input port 7. The network function uses 7
  // and 8 whatever the port count: 9 (piano: 16).
  const uint32_t inEps = (gHal.rd(GHWPARAMS3) >> 18) & 0x1fu;
  const unsigned wanted = gArgs.hid ? 3 : 2, ports = inEps >= 2 * wanted + 1 ? wanted : inEps >= 5 ? 2 : 1;
  bool net = gArgs.net != 0 && inEps >= kNetInEndpoints;
  note("core %s, %u IN endpoints: %u ACM port(s)%s%s", dwc31 ? "DWC_usb31/32" : "DWC_usb3", inEps, ports,
       gArgs.hid && ports < 3 ? " (no input port: it needs 7 IN endpoints)" : gArgs.hid ? " (port 2: baldur input)" : "",
       net ? " + the CDC-NCM network function (interfaces after the ports, endpoints 7 and 8)" :
       gArgs.net ? " (no network function: it needs 9 IN endpoints)" : "");
  stage(12, "takeover: halt");
  {   // The role rule's gate (UsbCold.h ensureDevice), before the first device register, in every mode: a core that does not read
      // the device role (a boot path that ran it as a host, a hand-off not given back, sm8750-usb-cold=0) gets the xHCI halted and
      // the switch first; one that still does not is left alone (C6's order hung the system).
    ColdHal h;
    cold::RoleSwitch rs;
    if (!coldMap() || !cold::ensureDevice(h, rs)) {
      stage(-12, "takeover: the device role (the 'takeover: role:' line says why; no device register was touched)");
      return false;
    }
  }
  if (gHal.rd(DCTL) & DCTL_RUN_STOP) note("the firmware left RUN_STOP set (DSTS %08x)", gHal.rd(DSTS));
  gGadget.bind(&gHal, ports, uint16_t(gArgs.pid), gArgs.trace, net);
  if (!gGadget.halt(100)) note("no halt within 100 ms (DSTS %08x): continuing with the soft reset", gHal.rd(DSTS));
  stage(13, "takeover: DMA memory");
  if (!dmaAlloc()) { stage(-13, "takeover: DMA memory"); return false; }
  if (gArgs.phy && !coldStart && !restored) {   // the cold start's c5 did it
    stage(14, "takeover: M31 eUSB2 PHY init");
    phyInit();
  }
  bool ssActive = false;
  if (gArgs.ss) {
    stage(15, "takeover: QMP USB3 SuperSpeed PHY v8");
    ssActive = startSuperSpeedPhy();
    gGadget.setSuperSpeed(ssActive);
  } else if (gArgs.utmi) {
    stage(15, "takeover: UTMI clock select");
    selectUtmi();
    gGadget.setSuperSpeed(false);
  }
  stage(16, "takeover: core soft reset");
  uint32_t waited = 0;
  if (!gGadget.softReset(dwc31, &waited)) {
    note("DCTL %08x after %u us", gHal.rd(DCTL), waited);
    stage(-16, "takeover: core soft reset");
    return false;
  }
  note("soft reset done in %u us: GCTL %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x DSTS %08x", waited, gHal.rd(GCTL), gHal.rd(GUSB2PHYCFG),
       gHal.rd(GUSB3PIPECTL), gHal.rd(DSTS));
  // IN endpoint n sends from TX FIFO n: their sizes after the reset (the input port's endpoints 5 and 6 use FIFOs 5 and 6).
  note("TX FIFOs after the reset: %08x %08x %08x %08x %08x %08x %08x %08x", gHal.rd(GTXFIFOSIZ0), gHal.rd(GTXFIFOSIZ0 + 4),
       gHal.rd(GTXFIFOSIZ0 + 8), gHal.rd(GTXFIFOSIZ0 + 12), gHal.rd(GTXFIFOSIZ0 + 16), gHal.rd(GTXFIFOSIZ0 + 20), gHal.rd(GTXFIFOSIZ0 + 24),
       gHal.rd(GTXFIFOSIZ0 + 28));
  // The network function: its IN endpoints' TX FIFOs (7, 8) and the ports' are laid out after EP0's (TxFifoPlan.h), as the reset
  // values of FIFOs past the firmware's own are not known. Without sm8750-usb-net no FIFO is written; sm8750-usb-net-fifo=0 keeps the
  // reset's sizes (a first-run experiment: is it the plan or the function).
  if (net && !gArgs.netFifo) note("net: sm8750-usb-net-fifo=0: the TX FIFOs stay as the reset left them");
  if (net && gArgs.netFifo) {
    uint8_t packets[TxFifoPlan::kMax] = {};
    for (unsigned p = 0; p < ports; ++p) {
      packets[notifyEp(p)] = 1;
      packets[bulkEp(p)] = 4;
    }
    packets[kNetNotifyEp] = 1;
    packets[kNetBulkEp] = ssActive ? 16 : 12;
    const uint32_t fifo0 = gHal.rd(GTXFIFOSIZ0);
    const TxFifoPlan plan = planTxFifos(packets, TxFifoPlan::kMax, fifo0,
                                        txFifoRamWords(gHal.rd(GHWPARAMS1), gHal.rd(GHWPARAMS6), gHal.rd(GHWPARAMS7)),
                                        txFifoWordBytes(gHal.rd(GHWPARAMS0), gHal.rd(GHWPARAMS6), ip == 0x3332), dwc31);
    if (plan.error) {
      note("net: TX FIFO plan: %s (FIFO 0 %08x, RAM %u words of %u bytes): the network function is left out", plan.error, fifo0, plan.ram,
           plan.wordBytes);
      net = false;
      gGadget.bind(&gHal, ports, uint16_t(gArgs.pid), gArgs.trace, false);
    } else {
      gGadget.setTxFifoPlan(plan);
      note("net: TX FIFO plan: words %u..%u of %u (%u bytes each): 1 %08x 2 %08x 3 %08x 4 %08x 5 %08x 6 %08x 7 %08x 8 %08x", plan.begin, plan.end,
           plan.ram, plan.wordBytes, plan.value[1], plan.value[2], plan.value[3], plan.value[4], plan.value[5], plan.value[6], plan.value[7],
           plan.value[8]);
    }
  }
  stage(17, "takeover: device mode, event buffer, EP0");
  if (!gGadget.init()) { stage(-17, "takeover: endpoint commands"); return false; }
  if (net)
    note("net: TX FIFOs now: %08x %08x %08x %08x %08x %08x %08x %08x %08x", gHal.rd(GTXFIFOSIZ0), gHal.rd(GTXFIFOSIZ0 + 4), gHal.rd(GTXFIFOSIZ0 + 8),
         gHal.rd(GTXFIFOSIZ0 + 12), gHal.rd(GTXFIFOSIZ0 + 16), gHal.rd(GTXFIFOSIZ0 + 20), gHal.rd(GTXFIFOSIZ0 + 24), gHal.rd(GTXFIFOSIZ0 + 28),
         gHal.rd(GTXFIFOSIZ0 + 32));
  stage(18, "takeover: VBUS/session override");
  baldurSelectUsbPort(gArgs.usbPort);
  if (!sessionValid(true)) note("QSCRATCH readback differs (continuing)");
  stage(19, "takeover: run");
  // From here on the host may be enumerating: notes only through the note thread.
  if (!gGadget.run(50)) {
    gHal.note("DSTS %08x: the core did not leave halt within 50 ms", gHal.rd(DSTS));
    return false;
  }
  sm8750_dwc3_stage = 20;
  gHal.note("stage 20 running: DCFG %08x DCTL %08x DSTS %08x GEVNTCOUNT %08x; waiting for the Mac (VID:PID %04x:%04x)", gHal.rd(DCFG),
            gHal.rd(DCTL), gHal.rd(DSTS), gHal.rd(GEVNTCOUNT), kVendor, gArgs.pid);
  if (gRoleRefused)
    gHal.note("role rule: %u core accesses refused so far (the first at %#x): a path reached a device register outside the device role "
              "(or the xHCI outside the host role); report this line", gRoleRefused, gRoleRefusedFirst);
  return true;
}

// ------------------------------------------------------------------------------- the core's interrupt (sm8750-usb-irq=1)
void coreInterrupt(void *)
{
  using namespace dwc3;
  const uint32_t size = rd32(gDwc.va + GEVNTSIZ), count = rd32(gDwc.va + GEVNTCOUNT);
  if (dwc3IrqAction(count, size) == IrqAction::mask) {
    wr32(gDwc.va + GEVNTSIZ, size | GEVNTSIZ_INTMASK);
    dsb();
    __atomic_add_fetch(&gIrqTaken, 1, __ATOMIC_RELEASE);
    gWake.kick();
    return;
  }
  if (gIrqLine.stray()) {
    wr32(gDwc.va + GEVNTSIZ, size | GEVNTSIZ_INTMASK);
    dsb();
    gWake.kick();
  }
}

bool attachCoreInterrupt()
{
  const uint32_t id = sm8750irq::intid(sm8750irq::kSpiDwc3);
  const IOReturn r = gIrqLine.attach(id, false, coreInterrupt, nullptr);
  const uint32_t rb = gIrqLine.readback;
  gHal.note("irq: SPI %u (INTID %u, level) %s (%#x): readback %#x (group 1 %u, enabled %u, edge %u, priority %#x), router %#llx; %s",
            sm8750irq::kSpiDwc3, id, r == kIOReturnSuccess ? "attached" : "NOT attached", r, rb, rb & 1, (rb >> 1) & 1, (rb >> 2) & 1,
            (rb >> 8) & 0xff, (unsigned long long)gIrqLine.router,
            r == kIOReturnSuccess ? "events wake the USB thread (periods: busy 10 ms, port open 20 ms, configured 200 ms, no host 1 s)"
                                  : "polled instead");
  return r == kIOReturnSuccess;
}

void irqOff(const char *why)
{
  gIrqMode = false;
  gHal.wr(dwc3::GEVNTSIZ, dwc3::GEVNTSIZ_INTMASK | Layout::kEventBytes);
  gHal.barrier();
  gHal.note("irq: off (%s): %llu handled, %llu strays, %u missed; polled from now on", why, (unsigned long long)gIrqLine.count(),
            (unsigned long long)gIrqLine.strays, gIrqMiss.total);
}

// The USB thread's side of a system sleep, at the top of each pass: carries out an off or an on asked by setPowerState (UsbSleep.h)
// and writes what QSCRATCH writes were recorded once awake and clocked. Returns whether the pass may touch the core.
void replayQscratch()
{
  IOLockLock(gSleepLock);
  // QSCRATCH writes recorded while asleep or unclocked (a takeover cut by a sleep): written once awake with the glue clocked.
  uint32_t offset[UsbSleep::kRecorded], value[UsbSleep::kRecorded];
  unsigned replay = 0;
  if (gSleep.state() == SleepState::awake && gSleep.recorded() && glueClocked()) {
    replay = gSleep.recorded();
    for (unsigned i = 0; i < replay; ++i) {
      offset[i] = gSleep.recordedOffset(i);
      value[i] = gSleep.recordedValue(i);
    }
    gSleep.replayed();
  }
  IOLockUnlock(gSleepLock);
  for (unsigned i = 0; i < replay; ++i) {
    wr32(gQs.va + offset[i], value[i]);
    dsb();
    gHal.note("QSCRATCH %#x = %08x replayed before reconnect", offset[i], value[i]);
  }
}

bool gResumeReady = true;

struct SleepPowerHal {
  uint32_t gcc(uint32_t off) { return dwc3_internal::gcc(off); }
  void gccWrite(uint32_t off, uint32_t v) { dwc3_internal::gccWrite(off, v); }
  uint32_t tcsrUsb2() { return rd32(gTcsrUsb2.va); }
  void tcsrUsb2Write(uint32_t v) { wr32(gTcsrUsb2.va, v); dsb(); }
  uint32_t tcsrUsb3() { return rd32(gTcsrUsb3.va); }
  void tcsrUsb3Write(uint32_t v) { wr32(gTcsrUsb3.va, v); dsb(); }
  void udelay(unsigned us) { IODelay(us); }
};

bool sleepStep()
{
  using namespace dwc3;
  IOLockLock(gSleepLock);
  const uint32_t ask = gSleepAsk, seq = gSleepSeq;
  gSleepAsk = kAskNone;
  if (ask == kAskOff) {
    const SleepOff o = gSleep.off(true, gGadget.configured(), gIrqMode);
    const uint32_t n = gSleep.sleeps();
    IOLockUnlock(gSleepLock);
    if (o.maskIrq && gResumeReady) {
      gHal.wr(GEVNTSIZ, GEVNTSIZ_INTMASK | Layout::kEventBytes);
      gHal.barrier();
    }
    if (o.halt && gResumeReady) {
      const bool halted = gGadget.sleepDisconnect();
      __atomic_store_n(&gDomainConfigured, 0u, __ATOMIC_RELEASE);
      __atomic_store_n(&gDomainNet, 0u, __ATOMIC_RELEASE);
      dsb();
      SleepPowerResult down;
      if (halted) {
        SleepPowerHal ph;
        down = sleepPowerDown(ph, gArgs.baldur);
      } else {
        gHal.note("sleep %u: halt timed out (DSTS %08x DCTL %08x GEVNTCOUNT %08x): clocks left on",
                  n, gHal.rd(DSTS), gHal.rd(DCTL), gHal.rd(GEVNTCOUNT));
      }
      gHal.note("sleep %u: disconnected; endpoints and NCM session retired; halt %u; clocks off %u (%u gated) gdsc collapsed %u (%u/%u)",
                n, halted, down.clocksOff, down.branchesGated, down.gdscCollapsed, down.gdscsCollapsed, kSleepGdscCount);
    }
    IOLockLock(gSleepLock);
    gSleepDone = seq;
    IOLockWakeup(gSleepLock, &gSleepDone, false);
  } else if (ask == kAskOn) {
    // Restore the device-owned hardware once per PM wake, before any device MMIO.
    // The host-loan path has gRunning=false and is handled by setPowerState itself.
    IOLockUnlock(gSleepLock);
    SleepPowerHal ph;
    const SleepWakeResult wake = sleepPowerUp(ph, gArgs.baldur);
    ColdHal h;
    const uint32_t steps = cold::kStepsDefault | (wake.usb30WasCollapsed ? cold::kStepBcr : 0u);
    const cold::Result restored = (wake.ok() && coldMap()) ? cold::coldStart(h, steps, gArgs.baldur) : cold::Result{};
    const bool powered = glueClocked();
    IOLockLock(gSleepLock);
    const SleepOn o = gSleep.on(powered);
    const uint32_t n = gSleep.wakes();
    IOLockUnlock(gSleepLock);
    gSnpsId = 0;
    // Reuse the existing DMA allocation and SMMU domain; never allocate another
    // identity table on resume or overwrite another client's stream mapping.
    const bool domain = restored.ok() && restored.rptInit && restored.phyInit && powered &&
                        (gArgs.smmu == 2 ? identityVerify() : smmuSetup());
    gResumeReady = o.touch && restored.ok() && restored.rptInit && restored.phyInit && domain;
    if (gResumeReady) {
      replayQscratch();
      gResumeReady = takeover(false, true);
    }
    if (!gResumeReady) {
      IOLockLock(gSleepLock);
      gSleep.restoreFailed();
      IOLockUnlock(gSleepLock);
    }
    gHal.note("wake %u: USB restore %s; clocks %u repeater %u PHY %u domain %u; new enumeration required",
              n, gResumeReady ? "ready" : "failed", powered, restored.rptInit, restored.phyInit, domain);
    // The wake rebuilt the gadget (takeover: fresh trace budgets), so the controller recovery's test hook is armed here.
    if (gResumeReady && gArgs.wedgeSim == n) {
      gWedgeSimAtMs = nowNs() / 1000000 + 5000;
      gHal.note("wake %u: sm8750-usb-wedge-sim=%u: the gadget is marked wedged in 5 s (the controller recovery's test hook)", n,
                gArgs.wedgeSim);
    }
    IOLockLock(gSleepLock);
  }
  const bool usable = gResumeReady && gSleep.coreUsable();
  IOLockUnlock(gSleepLock);
  if (usable) replayQscratch();
  return usable;
}

// Before the takeover: a system sleep that came first (sm8750-usb-delay) is waited out.
void waitAwake()
{
  IOLockLock(gSleepLock);
  if (!gSleep.takeoverMayRun()) note("takeover: waiting for the wake (a system sleep came first)");
  while (!gSleep.takeoverMayRun()) IOLockSleep(gSleepLock, &gSleep, THREAD_UNINT);
  IOLockUnlock(gSleepLock);
}

// ------------------------------------------------------------------------------- the hand-off to Sm8750UsbHost (sm8750-usb-handoff=1)
volatile uint32_t gHandoffState = kHoOff, gHandoffAsk = kAskState;
IOLock *gHandoffLock;   // an ask and the USB thread's taking of a release: a cancel finds the release either pending or releasing
uint32_t gHandoffReleases, gHandoffReclaims;

void handoffSet(uint32_t state)
{
  __atomic_store_n(&gHandoffState, state, __ATOMIC_RELEASE);
  thread_wakeup((event_t)&gHandoffState);
}
uint32_t handoffTake() { return __atomic_exchange_n(&gHandoffAsk, uint32_t(kAskState), __ATOMIC_ACQ_REL); }

uint8_t gRptFound[cold::kRptTuneCount];
bool gRptSaved;

bool repeaterTuning(bool host)
{
  using namespace sm8750hw;
  int r = 0;
  if (host) {
    gRptSaved = true;
    for (unsigned i = 0; i < cold::kRptTuneCount && gRptSaved; ++i)
      gRptSaved = !coldSpmiRead(kRepeaterPpid, cold::kRptTune[i].reg, &gRptFound[i]);
    for (unsigned i = 0; i < cold::kRptTuneCount && gRptSaved && !r; ++i)
      r = coldSpmiWrite(kRepeaterPpid, cold::kRptTune[i].reg, cold::kRptTune[i].value);
  } else if (gRptSaved) {
    for (unsigned i = 0; i < cold::kRptTuneCount; ++i) {
      const int w = coldSpmiWrite(kRepeaterPpid, cold::kRptTune[i].reg, gRptFound[i]);
      if (!r) r = w;
    }
  }
  char now[64] = "", found[64] = "";
  size_t n = 0, f = 0;
  bool ok = (host ? gRptSaved : true) && !r;
  for (unsigned i = 0; i < cold::kRptTuneCount; ++i) {
    uint8_t v = 0xff;
    const bool read = !coldSpmiRead(kRepeaterPpid, cold::kRptTune[i].reg, &v);
    const uint8_t want = host ? cold::kRptTune[i].value : gRptFound[i];
    if (gRptSaved && (!read || v != want)) ok = false;
    if (n < sizeof now) n += size_t(snprintf(now + n, sizeof now - n, " %02x:%02x", cold::kRptTune[i].reg, v));
    if (f < sizeof found) f += size_t(snprintf(found + f, sizeof found - f, " %02x:%02x", cold::kRptTune[i].reg, gRptFound[i]));
  }
  uint8_t status = 0xff;
  (void)coldSpmiRead(kRepeaterPpid, kRepeaterStatus, &status);
  note("hand-off: eUSB2 repeater %s tuning:%s (%s; found%s), status %02x", host ? "board" : "found", now,
       !gRptSaved ? "NOT saved: nothing written" : ok ? "read back" : "NOT confirmed", found, status);
  if (!host) gRptSaved = false;
  return ok;
}

bool repeaterMode(bool host)
{
  using namespace sm8750hw;
  if (gArgs.baldur) {
    uint8_t en = 0xff, st = 0xff;
    const bool read = !coldSpmiRead(kRepeaterPpid, kRepeaterEnable, &en) && !coldSpmiRead(kRepeaterPpid, kRepeaterStatus, &st);
    int r = 0;
    if (!read || !(en & kRptEnable)) r = coldSpmiWrite(kRepeaterPpid, kRepeaterEnable, kRptEnable);
    (void)coldSpmiRead(kRepeaterPpid, kRepeaterEnable, &en);
    (void)coldSpmiRead(kRepeaterPpid, kRepeaterStatus, &st);
    note("hand-off: SM8850 repeater %s mode: EN_CTL1 %02x status %02x (0xe8/0xed untouched, write %d)",
         host ? "host" : "device", en, st, r);
    return !r && (en & kRptEnable) != 0;
  }
  const bool tuned = repeaterTuning(host);
  const uint8_t value = host ? kRptClk19p2 : 0;
  int r = coldSpmiWrite(kRepeaterPpid, kRptForceEn5, value);
  if (!r) r = coldSpmiWrite(kRepeaterPpid, kRptForceVal5, value);
  uint8_t en = 0xff, val = 0xff;
  const bool read = !coldSpmiRead(kRepeaterPpid, kRptForceEn5, &en) && !coldSpmiRead(kRepeaterPpid, kRptForceVal5, &val);
  const bool ok = !r && read && en == value && val == value;
  note("hand-off: eUSB2 repeater %s mode: FORCE_EN_5 %02x FORCE_VAL_5 %02x (%s, write %d)", host ? "host" : "device", en, val,
       ok ? "read back" : "NOT confirmed", r);
  return ok && tuned;
}

bool handoffRelease()
{
  using namespace dwc3;
  gRunning = false;
  const bool halted = gGadget.halt(100);
  if (!halted) {
    note("usb-a2b release REFUSED: device did not halt; host cannot borrow");
    handoffSet(kHoUnsafe);
    return false;
  }
  __atomic_store_n(&gDomainConfigured, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gDomainNet, 0u, __ATOMIC_RELEASE);
  if (gLines[kPortConsole] & 1) consoleClosed();
  IOLockLock(gLock);
  for (uint16_t &line : gLines) line = 0;
  IOLockUnlock(gLock);
  gHal.wr(GEVNTSIZ, GEVNTSIZ_INTMASK | Layout::kEventBytes);
  gHal.barrier();
  if (gIrqMode) irqOff("the controller is handed to Sm8750UsbHost");
  gHandoffReleases++;
  gHal.note("hand-off: released to Sm8750UsbHost (%u): DCTL %08x DSTS %08x (%s); the console keeps its log for the replay", gHandoffReleases,
            gHal.rd(DCTL), gHal.rd(DSTS), halted ? "halted" : "NOT halted within 100 ms");
  __atomic_store_n(&gRoleSeen, 0xffu, __ATOMIC_RELAXED);   // Sm8750UsbHost changes the role: not known until GCTL is read again
  repeaterMode(true);
  handoffSet(kHoReleased);
  return true;
}

// Parked (released, or a takeover that failed): waits for a reclaim; returns once a takeover after one went through. gRunning is
// false meanwhile, so a system sleep is answered by setPowerState itself without touching the core (UsbSleep.h's early state).
void handoffPark()
{
  for (;;) {
    const uint32_t seen = gWake.now();
    const uint32_t ask = handoffTake();
    if (handoffDecide(__atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE), ask) == HandoffDo::reclaim) {
      gHandoffReclaims++;
      waitAwake();   // a system sleep while the controller was lent: the takeover waits for the wake
      if (!glueClocked()) {
        note("hand-off: reclaim %u: the core's power domain or clocks read off: no takeover (idle until asked again)", gHandoffReclaims);
        handoffSet(kHoFailed);
        continue;
      }
      note("hand-off: reclaim %u: the core is back from Sm8750UsbHost: the takeover again", gHandoffReclaims);
      repeaterMode(false);
      gCoreClocked = true;
      gWatch.disarm();   // the controller has two users now: no cold start behind Sm8750UsbHost's back
      if (gArgs.smmu == 2 && gDomain.borrow()) {
        // A DMA fault while the controller was lent: reported and cleared as Linux's arm_smmu_context_fault does
        // (drivers/iommu/arm/arm-smmu/arm-smmu.c), so the domain verifies again for the device role.
        using namespace sm8750usbhost;
        const uint32_t cb = gIdentity.cb(), fsr = smmuRead(cb + kCbFsr);
        if (fsr & kFsrFaults) {
          note("hand-off: reclaim %u: SMMU context fault during the loan: FSR %08x FAR %08x%08x FSYNR0 %08x (cleared)", gHandoffReclaims,
               fsr, smmuRead(cb + kCbFar + 4), smmuRead(cb + kCbFar), smmuRead(cb + kCbFsynr0));
          wr32(gSmmu.va + cb + kCbFsr, fsr & kFsrFaults);
          dsb();
        }
      }
      if ((gArgs.smmu != 2 || identityVerify()) && takeover(false)) {
        gRunning = true;
        handoffSet(kHoDevice);
        return;
      }
      note("hand-off: the takeover after the reclaim failed: idle until asked again");
      handoffSet(kHoFailed);
      continue;
    }
    gWake.wait(seen, 60000);   // a kick (the ask) ends it
  }
}

// A takeover that failed: more cold starts (sm8750-usb-cold=1|auto), kRetryMs apart, while the boot's budget (kColdTries) lasts. True
// once one went through.
bool takeoverRetry(bool coldStart, bool prepared = false)
{
  bool ok = takeover(coldStart, false, prepared);
  while (!ok && gArgs.cold != cold::Mode::inherited && gWatch.colds < cold::kColdTries) {
    note("takeover failed: a cold start in %u ms (cold start %u of at most %u this boot)", cold::kRetryMs, gWatch.colds + 1, cold::kColdTries);
    IOSleep(cold::kRetryMs);
    waitAwake();
    ok = takeover(true);
  }
  return ok;
}

// The link watch's or the monitor's cold start, on the USB thread between passes (awake, not lent): the device controller stopped (a
// host sees a detach), the test hook if asked, the state read and reported, the cold start and the takeover. False: no takeover went
// through (the caller stops touching the core).
bool coldRestart(uint32_t sim, const char *why)
{
  note("cold restart (%s): the device controller stopped, then%s the cold start and the takeover", why, sim ? " the test hook," : "");
  if (gIrqMode) irqOff("a cold restart: polled from now on");
  if (glueClocked()) {
    gGadget.halt(100);
    gHal.wr(dwc3::GEVNTSIZ, dwc3::GEVNTSIZ_INTMASK | Layout::kEventBytes);
    gHal.barrier();
  }
  if (gLines[kPortConsole] & 1) consoleClosed();   // the next session resumes behind what had not reached the Mac
  IOLockLock(gLock);
  for (uint16_t &line : gLines) line = 0;   // every port closed: the Mac opens them again after it enumerates
  IOLockUnlock(gLock);
  (void)coldDecide(sim);
  const bool ok = takeoverRetry(true);
  gWatch.restarted(nowNs() / 1000000);
  return ok;
}

// The gadget is wedged (an endpoint command that never completed, or EP0 recovered again and again without a completed transfer): the
// reference's controller error recovery, on the USB thread between passes, awake only (a sleep's kept state polls until the freeze and
// is left alone). True: an attempt ran (the caller starts the pass afresh); false: the budget is spent (the core is left alone).
bool wedgeRecover()
{
  using namespace dwc3;
  if (!gGadget.recoveryAllowed()) {
    if (!gWedgeGaveUp) {
      gWedgeGaveUp = true;
      gHal.note("wedge: %u recoveries in a row without a host configuring the device: given up; the controller is left as it is (DSTS %08x "
                "DCTL %08x)", gWedgeRow, gHal.rd(DSTS), gHal.rd(DCTL));
    }
    return false;
  }
  ++gWedgeRow;
  ++gWedgeTotal;
  if (gIrqMode) irqOff("a controller recovery: polled from now on");
  const bool dwc31 = (gSnpsId >> 16) != 0x5533;
  gHal.note("wedge recovery %u (%u in a row, at most %u): %s: RUN_STOP off, DCTL.CSFTRST, the device side again, RUN_STOP on; the Mac sees a "
            "detach and enumerates afresh", gWedgeTotal, gWedgeRow, kWedgeTries, gGadget.wedgeReason());
  uint32_t waited = 0;
  const bool ok = gGadget.recover(dwc31, &waited);
  gHal.note("wedge recovery %u: %s (soft reset %u us; DCTL %08x DSTS %08x GEVNTCOUNT %08x; recoveries %u, wedges %u)", gWedgeTotal,
            ok ? "soft reset done, running: waiting for the Mac" : "the soft reset or the restart did not go through; tried again in 1 s",
            waited, gHal.rd(DCTL), gHal.rd(DSTS), gHal.rd(GEVNTCOUNT), gGadget.stats.recoveries, gGadget.stats.wedges);
  if (!ok) IOSleep(1000);
  return true;
}

// The monitor's ask, once its reply had time to go out (0.5 s). True with the mask when it is due.
bool coldAskDue(uint64_t nowMs, uint32_t *sim)
{
  const uint32_t ask = __atomic_load_n(&gColdAsk, __ATOMIC_ACQUIRE);
  if (!(ask & 0x80000000u) || nowMs < gColdAskAtMs) return false;
  __atomic_store_n(&gColdAsk, 0u, __ATOMIC_RELEASE);
  *sim = ask & cold::kSimAll;
  return true;
}

void usbThread(void *prepared, wait_result_t)
{
  if (gArgs.handoff) handoffSet(kHoStarting);
  if (gArgs.delay) {
    note("waiting %u s (sm8750-usb-delay)", gArgs.delay);
    for (uint32_t s = 0; s < gArgs.delay; ++s) {   // the log cursor follows the writer meanwhile (a step < cap - 64 KiB a sync)
      IOSleep(1000);
      logSync();
    }
  }
  waitAwake();
  // The inherited state read (after the test hook, sm8750-usb-cold-sim) and the decision (sm8750-usb-cold), then the takeover.
  const bool finishPrepared = prepared && !gArgs.coldSim;
  if (!takeoverRetry(finishPrepared || coldDecide(gArgs.coldSim), finishPrepared)) {
    if (!gArgs.handoff) {
      note("takeover failed; the controller is left as it is. Rebuild the RAM image without sm8750-usb to drop this driver.");
      return;
    }
    note("takeover failed; the controller is left as it is; parked for a hand-off (sm8750-usb-handoff=1)");
    handoffSet(kHoFailed);
    handoffPark();
  }
  if (gArgs.handoff) handoffSet(kHoDevice);
  gRunning = true;
  if (gArgs.cold == cold::Mode::inherited || !gArgs.coldWait) {
    gHal.note("cold: no link watch (%s)", gArgs.cold == cold::Mode::inherited ? "sm8750-usb-cold=0" : "sm8750-usb-cold-wait=0");
  } else {
    gWatch.arm(gArgs.coldWait * 1000, nowNs() / 1000000);
    gHal.note("cold: link watch: no bus reset from a host within %u s: a cold start (the wait doubles; at most %u cold starts this boot, %u "
              "so far)", gArgs.coldWait, cold::kColdTries, gWatch.colds);
  }
  gIrqMode = gArgs.irq && attachCoreInterrupt();
  if (!gArgs.idle) gHal.note("wait: 1 ms after every quiet pass (sm8750-usb-idle=0, the old loop)");
  else if (!gIrqMode)
    gHal.note("wait: polled, adaptive (busy %u ms, port open %u ms, configured %u ms, no host %u ms)%s", kPolledPeriods.busy, kPolledPeriods.open,
              kPolledPeriods.attached, kPolledPeriods.idle, gArgs.irq ? "" : "; sm8750-usb-irq=1 for the core's interrupt");
  uint64_t lastReport = nowNs();
  const uint64_t begin = lastReport / 1000000;
  uint64_t lastActivity = begin, lastEvent = begin;
  sm8750irq::WakeStats wakes = sm8750irq::wakeStats(sm8750irq::wakeLogMs());
  uint32_t passes[4] = {};
  bool kicked = false;
  for (;;) {
    const uint32_t seen = gWake.now();   // before the pass: a kick during it ends the wait at once
    if (!sleepStep()) {   // a system sleep without a host kept, or the glue unclocked at the wake: the core is not touched
      gWake.wait(seen, 1000);
      continue;
    }
    // The monitor's `usb cold` and the link watch (sm8750-usb-cold=1|auto): a cold start, only while awake. A host seen once ends the
    // watch for the boot; a cold start that does not go through leaves the core alone from then on (parked, as a failed takeover).
    if (gSleep.state() == SleepState::awake) {
      const uint64_t ms = nowNs() / 1000000;
      uint32_t sim = 0;
      const char *why = nullptr;
      if (coldAskDue(ms, &sim)) {
        why = "asked on the console";
      } else if (gWatch.armed) {
        const cold::WatchDo d = gWatch.step(ms, gGadget.stats.resets != 0 || gGadget.stats.connects != 0);
        if (d == cold::WatchDo::coldStart) why = "no bus reset from a host since the last run (the link watch)";
        if (d == cold::WatchDo::giveUp)
          gHal.note("cold: link watch: still no host after %u cold starts: given up for this boot (DSTS %08x)", gWatch.colds, gHal.rd(dwc3::DSTS));
        if (!gWatch.armed && gWatch.hostSeen && d == cold::WatchDo::nothing)
          gHal.note("cold: link watch: a host reset the device: the watch ends (%u cold starts this boot)", gWatch.colds);
      }
      if (why) {
        const bool ok = coldRestart(sim, why);
        lastReport = nowNs();
        lastActivity = lastEvent = lastReport / 1000000;
        if (!ok) {
          gRunning = false;
          if (!gArgs.handoff) {
            note("cold restart: no takeover went through; the controller is left as it is for the rest of the boot");
            return;
          }
          note("cold restart: no takeover went through; parked for a hand-off (sm8750-usb-handoff=1)");
          handoffSet(kHoFailed);
          handoffPark();
        }
        continue;
      }
    }
    // The hand-off (sm8750-usb-handoff=1): a release only while awake (not in a sleep's kept state); an ask it cannot act on is dropped.
    if (gArgs.handoff && __atomic_load_n(&gHandoffAsk, __ATOMIC_ACQUIRE) != kAskState) {
      IOLockLock(gHandoffLock);
      const uint32_t ask = handoffTake();
      const bool release = gSleep.state() == SleepState::awake &&
                           handoffDecide(__atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE), ask) == HandoffDo::release;
      if (release) handoffSet(kHoReleasing);
      IOLockUnlock(gHandoffLock);
      if (release) {
        if (!handoffRelease()) { handoffPark(); continue; }
        handoffPark();
        gIrqMode = false;   // after a hand-off the thread polls (the line may be Apple's xHCI's by then)
        lastReport = nowNs();
        lastActivity = lastEvent = lastReport / 1000000;
        continue;
      }
    }
    const bool kept = gSleep.state() == SleepState::kept;   // until the freeze: polled, the interrupt left masked
    const unsigned events = gGadget.poll();
    const bool moved = logPump();
    gGadget.pump();
    gGadget.tick();
    if (gSleep.state() == SleepState::awake) {   // the controller recovery (USB-WEDGE.md) and its test hook
      if (gWedgeSimAtMs && nowNs() / 1000000 >= gWedgeSimAtMs) {
        gWedgeSimAtMs = 0;
        gGadget.markWedged("simulated: sm8750-usb-wedge-sim, as a timed-out endpoint command", gArgs.wedgeSim);
      }
      if (gGadget.wedged() && wedgeRecover()) {
        lastReport = nowNs();
        lastActivity = lastEvent = lastReport / 1000000;
        continue;
      }
    }
    if (gWedgeRow && gGadget.configured()) {
      gHal.note("wedge: the Mac configured the device again after recovery %u (%u this boot): the count starts over", gWedgeTotal,
                gGadget.stats.recoveries);
      gWedgeRow = 0;
      gWedgeGaveUp = false;
    }
    const uint32_t configured = gGadget.configured() ? 1u : 0u;
    const uint32_t net = gGadget.netLinkUp() ? 1u : 0u;
    const uint32_t old = __atomic_exchange_n(&gDomainConfigured, configured, __ATOMIC_ACQ_REL);
    const uint32_t oldNet = __atomic_exchange_n(&gDomainNet, net, __ATOMIC_ACQ_REL);
    if (gArgs.smmu == 2 && (configured != old || net != oldNet))
      note("usb-a2b gadget CDC configured %u network %u reclaim %u domain-valid %u", configured, net, gHandoffReclaims, identityVerify());
    const uint64_t ns = nowNs();
    if (ns - lastReport > 1000000000ull) {   // DSTS once a second while it changes (link state before the first reset)
      lastReport = ns;
      const uint32_t dsts = gHal.rd(dwc3::DSTS);
      // Ignore the frame number and COREIDLE: COREIDLE follows the console's own traffic, so it made a line a second, and with it
      // more traffic, for as long as the console streamed (desk1: 5000 of these lines in 20 minutes).
      constexpr uint32_t kNoise = 0x3fff8u | dwc3::DSTS_COREIDLE;
      if ((dsts & ~kNoise) != (gLastDsts & ~kNoise))
        gHal.note("DSTS %08x (link state %u, connected speed %u), %u events so far", dsts, dwc3::dstsLinkState(dsts), dsts & 7u,
             gGadget.stats.events);
      gLastDsts = dsts;
    }
    if (!gArgs.idle) {   // the old loop, for the A/B
      if (!events) IOSleep(1);
      continue;
    }
    const uint64_t now = ns / 1000000;
    if (events) lastEvent = now;
    if (events || moved || kicked) lastActivity = now;
    kicked = false;
    if (events) continue;   // as before: more may have come meanwhile
    if (gIrqMode && !gIrqLine.live()) irqOff("storm: the line stayed up with nothing to mask; disabled at the GIC");
    UsbActivity a{};
    a.configured = gGadget.configured();
    a.netUp = gGadget.netLinkUp();
    a.ep0Active = gGadget.ep0Active();
    for (unsigned p = 0; p < gGadget.ports(); ++p)
      if (gLines[p] & 1) {
        a.portOpen = true;
        if (gTx[p].used() && !gGadget.inBusy(p)) a.txPending = true;
      }
    a.linkState = dwc3::dstsLinkState(gHal.rd(dwc3::DSTS));
    a.sinceActivityMs = now - lastActivity;
    a.sinceEventMs = now - lastEvent;
    gTier = usbTier(a);
    ++passes[unsigned(gTier)];
    const uint32_t period = periodMs(gTier, gIrqMode && !kept ? kIrqPeriods : kPolledPeriods);
    if (gIrqMode && !kept) {   // unmask: events already pending raise the line at once
      gHal.wr(dwc3::GEVNTSIZ, Layout::kEventBytes);
      gHal.barrier();
    }
    const uint32_t taken = __atomic_load_n(&gIrqTaken, __ATOMIC_ACQUIRE);
    const bool woke = gWake.wait(seen, period);
    const bool byIrq = __atomic_load_n(&gIrqTaken, __ATOMIC_ACQUIRE) != taken;
    kicked = woke && !byIrq;
    wakes.count(byIrq ? sm8750irq::Woke::irq : woke ? sm8750irq::Woke::kick : sm8750irq::Woke::timeout);
    if (gIrqMode) {
      if (byIrq) {
        gIrqMiss.delivered();
      } else if (!woke && (gHal.rd(dwc3::GEVNTCOUNT) & 0xffffu) && !(gHal.rd(dwc3::GEVNTSIZ) & dwc3::GEVNTSIZ_INTMASK) &&
                 gIrqMiss.miss()) {
        irqOff("events pending with the line unmasked after 3 waits in a row: no interrupt arrives");
      }
    }
    sm8750irq::WakeStats::Window w;
    if (wakes.due(nowNs() / 1000000, &w)) {
      gHal.note("idle: %u wakeups in %u s, irq %u (kick %u, timer %u; passes busy %u open %u configured %u no-host %u; %s; link state %u, "
                "configuration %u; SPI 133 count %llu)", w.wakeups, w.seconds, w.irqs, w.kicks, w.timeouts, passes[0], passes[1], passes[2],
                passes[3], gIrqMode ? "interrupt" : "polled", a.linkState, gGadget.stats.configuration, (unsigned long long)gIrqLine.count());
      for (uint32_t &n : passes) n = 0;
    }
  }
}

}  // namespace

}  // namespace dwc3_internal

// UsbNet.h: Sm8750UsbNet.cpp's queues wake the USB thread.
void sm8750net::usbKick() { gWake.kick(); }

// ------------------------------------------------------------------------------------------------------------- the service
class Sm8750Dwc3 : public IOService {
  OSDeclareDefaultStructors(Sm8750Dwc3)
public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
};

OSDefineMetaClassAndStructors(Sm8750Dwc3, IOService)

// "sm8750-usb-handoff" (UsbHandoff.h): param1 the ask, param2 uint32_t * for the state after, param3 the wait in ms (at most 5000).
// Unsupported without sm8750-usb-handoff=1 (the controller stays Sm8750Dwc3's).
IOReturn Sm8750Dwc3::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                         void *param4)
{
  if (functionName && functionName->isEqualTo(kDomainFunction)) {
    auto *info = static_cast<DomainInfo *>(param1);
    if (!info || info->version != 1 || gArgs.smmu != 2) return kIOReturnUnsupported;
    info->state = uint32_t(gDomain.state);
    if (gDomain.borrow()) info->fsr = smmuRead(gIdentity.cb() + sm8750usbhost::kCbFsr);
    info->slot = gIdentity.slot; info->bank = gIdentity.bank; info->asid = gIdentity.asid; info->table = gIdentityPa;
    info->configured = __atomic_load_n(&gDomainConfigured, __ATOMIC_ACQUIRE) != 0;
    info->net = __atomic_load_n(&gDomainNet, __ATOMIC_ACQUIRE) != 0;
    return identityVerify() ? kIOReturnSuccess : kIOReturnNotReady;
  }
  if (!functionName || !functionName->isEqualTo(kHandoffFunction))
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
  uint32_t *state = static_cast<uint32_t *>(param2);
  if (!gArgs.handoff || gArgs.level < 2) {
    if (state) *state = kHoOff;
    return kIOReturnUnsupported;
  }
  const uint32_t ask = uint32_t(uintptr_t(param1));
  uint32_t waitMs = uint32_t(uintptr_t(param3));
  if (waitMs > 5000) waitMs = 5000;
  // Only an ask the thread can act on now is left for it: a release asked while the takeover still runs, or during a system sleep,
  // is not kept for later (the caller may have changed its mind by then, and nobody would reclaim). "state" and "cancel" withdraw a
  // pending ask; a release the thread already took is waited out on a cancel, so the caller sees released or unsafe and acts on it.
  IOLockLock(gHandoffLock);
  if (ask == kAskState || ask == kAskCancel) __atomic_store_n(&gHandoffAsk, uint32_t(kAskState), __ATOMIC_RELEASE);
  const bool awake = gSleep.state() == SleepState::awake;
  const uint32_t now = __atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE);
  bool wait = ask == kAskCancel && now == kHoReleasing;
  if ((ask != kAskRelease || awake) && handoffDecide(now, ask) != HandoffDo::nothing) {
    if (ask == kAskReclaim) handoffSet(kHoReclaiming);
    __atomic_store_n(&gHandoffAsk, ask, __ATOMIC_RELEASE);
    gWake.kick();
    wait = true;
  }
  IOLockUnlock(gHandoffLock);
  if (!wait) {
    if (state) *state = __atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE);
    return kIOReturnSuccess;
  }
  const uint64_t until = nowNs() + uint64_t(waitMs) * 1000000ull;
  for (;;) {
    const uint32_t s = __atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE);
    if (handoffSettled(ask, s) || nowNs() >= until) break;
    assert_wait_timeout((event_t)&gHandoffState, THREAD_UNINT, 10, kMillisecondScale);
    if (__atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE) != s) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
  }
  if (state) *state = __atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE);
  return kIOReturnSuccess;
}

IOService *Sm8750Dwc3::probe(IOService *provider, SInt32 *score)
{
  readArgs(provider);
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Dwc3::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: board=%s usb-port=%d sm8750-usb=%u phy=%u smmu=%u utmi=%u delay=%u shell=%u hid=%u net=%u irq=%u idle=%u (DWC3 %#llx, SMMU stream %#x, %s)",
       gArgs.baldur ? "baldur(SM8850)" : "piano(SM8750)", gArgs.usbPort,
       gArgs.level, gArgs.phy, gArgs.smmu, gArgs.utmi, gArgs.delay, gArgs.shell, gArgs.hid, gArgs.net, gArgs.irq, gArgs.idle,
       sm8750hw::kDwc3, sm8750hw::kUsbStream, gArgs.irq ? "interrupt, else polled" : gArgs.idle ? "polled, adaptive" : "polled every 1 ms");
  note("start: controller recovery (USB-WEDGE.md): EP0 left with SET STALL; a command that does not complete -> RUN_STOP off, DCTL.CSFTRST, "
       "the device side again (at most %u in a row); sm8750-usb-wedge-sim=%u", kWedgeTries, gArgs.wedgeSim);
  note("start: sm8750-usb-cold=%s%s steps=%#x sim=%#x wait=%u s (the cold start, UsbCold.h: %s)", cold::modeName(gArgs.cold),
       gArgs.coldKnown ? "" : " (an unknown value: auto)", gArgs.coldSteps, gArgs.coldSim, gArgs.coldWait,
       gArgs.cold == cold::Mode::inherited ? "never; the inherited state only, as before" : gArgs.cold == cold::Mode::always ? "always" :
       "when the inherited state is not a running device controller, or no host comes");
  if (gArgs.coldSim && gArgs.level < 2) note("sm8750-usb-cold-sim needs sm8750-usb=2: no test hook");
  if (gArgs.hid && gArgs.level < 2) note("sm8750-usb-hid needs sm8750-usb=2: no HID input");
  if (gArgs.net && gArgs.level < 2) note("sm8750-usb-net needs sm8750-usb=2: no network function");
  setProperty("sm8750-usb", gArgs.level, 32);
  gLock = IOLockAlloc();
  gSleepLock = IOLockAlloc();   // the sleep guard: QSCRATCH writes (the takeover, a monitor poke) and setPowerState
  gHandoffLock = IOLockAlloc();
  gSleep = UsbSleep(false);   // CPU suspend cannot preserve a live host USB session
  if (!gLock || !gSleepLock || !gHandoffLock) return false;
  stage(1, "probe: GCC and TCSR (read only)");
  if (!probeClocks()) { stage(-1, "probe: GCC map"); return true; }
  if (gCoreClocked) {
    stage(2, "probe: DWC3 core and QSCRATCH (read only)");
    probeCore();
    if (gArgs.phyread) {
      IOSleep(20);
      stage(3, "probe: M31 PHY (read only)");
      probePhy();
    }
  }
  if (gArgs.spmi) {
    IOSleep(20);
    stage(4, "probe: eUSB2 repeater over SPMI (read only)");
    probeRepeater();
  }
  logInit();
  if (gArgs.level < 2) {
    if (gArgs.smmu) {
      IOSleep(20);
      stage(5, "probe: SMMU (read only)");
      probeSmmu();
    }
    // What the cold start would find (read only; at level 2 the USB thread reads it again before its decision).
    if (coldMap()) {
      ColdHal h;
      cold::report(h, cold::inspect(h, gArgs.spmi != 0, false, gArgs.baldur), gArgs.cold, gArgs.spmi != 0, gArgs.baldur);
    }
    stage(9, "probe done (sm8750-usb=1: nothing written)");
    setProperty("sm8750-usb-stage", uint64_t(uint32_t(sm8750_dwc3_stage)), 32);
    return true;
  }
  // The SMMU write happens here, on the matching thread right after NativeUfs's (piano's other SMMU user), not later from
  // another thread (ShengUfs's note: the stream-match registers were not safe to touch later).
  const bool prepare = cold::prepareIdentityAtBoot(gCoreClocked, gArgs.smmu, gArgs.cold);
  if (prepare) {
    ColdHal h;
    if (!coldMap() || !cold::prepareColdStart(h, gArgs.coldSteps, gColdLast, gArgs.baldur) || !glueClocked()) {
      stage(-6, "shared domain: could not prepare a clocked and stopped USB device");
      return true;
    }
    gCoreClocked = true;
  }
  if (gArgs.smmu) {
    IOSleep(20);
    stage(6, gArgs.smmu == 2 ? "SMMU: shared SID 0x40 identity domain" : "SMMU: stream 0x40 bypass");
    if (gArgs.smmu == 2) {
      if (!identitySetup()) {
        // Only this owner may use the known gadget bypass as a failed-prepare
        // fallback, with DMA halted and the attempted S1 transaction unwound.
        // Borrowers see failed/held forever and cannot enter host mode.
        if (!gIdentityQuiesced || gIdentityTx.held || !smmuSetup()) {
          stage(-6, "shared domain failed and gadget fallback unconfirmed; held for boot guard");
          return true;
        }
        gArgs.smmu = 1;
        note("usb-a2b domain unavailable: verified gadget bypass restored; host loan disabled");
      }
    } else if (!smmuSetup()) { stage(-6, "SMMU: stream 0x40 bypass (sm8750-usb-smmu=0 skips it)"); return true; }
  }
  if (!ringAlloc(gTx[0], 256 * 1024) || !ringAlloc(gTx[1], 64 * 1024) || !ringAlloc(gRx1, 64 * 1024)) { stage(-7, "ring buffers"); return true; }
  thread_t thread = nullptr;
  if (ringAlloc(gNotes, 64 * 1024) && kernel_thread_start(noteThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  else gNotes.buf = nullptr;   // notes stay synchronous
  if (kernel_thread_start(monitorThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  if (gArgs.shell && kernel_thread_start(shellThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
  // sm8750-usb-hid=1: the keyboard and the pointer (as BaldurButtons publishes its device: from start), their command thread, and so the
  // third port. Without the rings or the thread the device keeps its two ports.
  if (gArgs.hid) {
    stage(7, "HID input: keyboard and pointer (sm8750-usb-hid=1)");
    if (!ringAlloc(gTx[kPortInput], 4096) || !ringAlloc(gRx2, 16 * 1024) ||
        kernel_thread_start(hidThread, nullptr, &thread) != KERN_SUCCESS) {
      note("hid: no rings or thread: the input port is left out");
      gArgs.hid = 0;
    } else {
      thread_deallocate(thread);
      if (!publishHid(this)) note("hid: the devices are not there; the input port answers \"err hid\"");
      registerService();
    }
  }
  // sm8750-usb-net=1: the queues now (the USB thread uses them from its first enumeration), the Ethernet controller from a thread
  // once IOBSD is up (Sm8750UsbNet.cpp), under this service, registered as for the HID devices. Without them the device keeps its
  // ACM-only shape.
  if (gArgs.net) {
    if (!sm8750net::init(&gGadget.netStats, gArgs.netTxFlow == 1) || !sm8750net::startThread(this)) {
      note("net: no queues or thread: the network function is left out");
      gArgs.net = 0;
    } else {
      if (!gArgs.hid) registerService();   // the HID path registered it already
      note("net: CDC-NCM network function requested (sm8750-usb-net=1): MAC %02x:%02x:%02x:%02x:%02x:%02x here, %02x:%02x:%02x:%02x:%02x:%02x "
           "on the Mac", kNetDeviceMac[0], kNetDeviceMac[1], kNetDeviceMac[2], kNetDeviceMac[3], kNetDeviceMac[4], kNetDeviceMac[5],
           kNetHostMac[0], kNetHostMac[1], kNetHostMac[2], kNetHostMac[3], kNetHostMac[4], kNetHostMac[5]);
    }
  }
  // sm8750-usb-handoff=1: registered so Sm8750UsbHost finds this service by class for its platform function (UsbHandoff.h).
  if (gArgs.handoff) {
    note("hand-off: sm8750-usb-handoff=1: Sm8750UsbHost may borrow the controller for host mode (released and reclaimed on its ask)");
    if (!gArgs.hid && !gArgs.net) registerService();   // the HID and network paths registered it already
  }
  if (kernel_thread_start(usbThread, prepare ? &gColdLast : nullptr, &thread) != KERN_SUCCESS) { stage(-8, "USB thread"); return true; }
  thread_deallocate(thread);
  note("system sleep: in the power tree (%#x): disconnect before freeze; full hardware restore and new enumeration on wake",
       sm8750power::join(this));
  return true;
}

// Off is serialized on the USB thread; on requests one complete hardware restore.
IOReturn Sm8750Dwc3::setPowerState(unsigned long state, IOService *)
{
  if (!gSleepLock) return sm8750power::kAckNow;
  IOLockLock(gSleepLock);
  if (state == sm8750power::kOff) {
    if (!gRunning) {
      gSleep.off(false, false, false);
      IOLockUnlock(gSleepLock);
      note("sleep: gRunning=0 (handoff %u): skipping USB power-down; runs after wake",
           __atomic_load_n(&gHandoffState, __ATOMIC_ACQUIRE));
      return sm8750power::kAckNow;
    }
    gSleepAsk = kAskOff;
    const uint32_t seq = ++gSleepSeq;
    IOLockUnlock(gSleepLock);
    usbKick();
    IOLockLock(gSleepLock);
    uint64_t deadline = 0;
    clock_interval_to_deadline(500, kMillisecondScale, &deadline);
    while (gSleepDone != seq && IOLockSleepDeadline(gSleepLock, &gSleepDone, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
    }
    const bool done = gSleepDone == seq;
    IOLockUnlock(gSleepLock);
    if (!done) note("sleep: the USB thread did not answer within 500 ms (it acts at its next pass)");
    return sm8750power::kAckNow;
  }
  if (gSleep.state() == SleepState::awake) {   // the power tree's first on
    IOLockUnlock(gSleepLock);
    return sm8750power::kAckNow;
  }
  if (!gRunning) {   // asleep before the takeover: it may run now
    gSleep.on(true);
    IOLockWakeup(gSleepLock, &gSleep, false);
    IOLockUnlock(gSleepLock);
    return sm8750power::kAckNow;
  }
  gSleepAsk = kAskOn;
  ++gSleepSeq;
  IOLockUnlock(gSleepLock);
  usbKick();
  return sm8750power::kAckNow;
}
