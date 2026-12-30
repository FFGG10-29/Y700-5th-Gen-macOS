// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750UsbHost: USB host mode and Type-C port manager entry point (IOService lifecycle, boot-args, and run orchestration).
// Subsystem implementations live in UsbHostPhy.cpp, UsbHostNub.cpp, UsbHostSession.cpp, and UsbHostRole.cpp.
#include "UsbHostInternal.h"

extern "C" {
volatile int32_t sm8750_usbhost_stage = 0;
}

namespace sm8750usbhost_impl {

Args gArgs;
uint64_t gHostDeadline;
IOService *gSelfService;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

static bool dtCompatibleHas(IORegistryEntry *entry, const char *needle)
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

static bool detectBaldur(IOService *provider = nullptr)
{
  if (bootArg("baldur-usbhost", 0) || bootArg("baldur-usb", 0) || bootArg("baldur-battery", 0)) return true;
  if (dtCompatibleHas(provider, "lenovo,baldur") || dtCompatibleHas(provider, "qcom,kaanapali")) return true;
  IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane);
  const bool hit = dtCompatibleHas(root, "lenovo,baldur") || dtCompatibleHas(root, "qcom,kaanapali");
  if (root) root->release();
  return hit;
}

void readArgs(IOService *provider)
{
  gArgs.level = bootArg("sm8750-usbhost", 0);
  gArgs.delay = bootArg("sm8750-usbhost-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.xhci = bootArg("sm8750-usbhost-xhci", 1);
  if (gArgs.xhci > 2) gArgs.xhci = 2;
  gArgs.qmp = bootArg("sm8750-usbhost-qmp", 1);
  gArgs.spmi = bootArg("sm8750-usbhost-spmi", 0);
  gArgs.watch = bootArg("sm8750-usbhost-watch", 300);
  if (gArgs.watch > 3600) gArgs.watch = 3600;
  gArgs.period = bootArg("sm8750-usbhost-period", 1000);
  if (gArgs.period < 100) gArgs.period = 100;
  if (gArgs.period > 60000) gArgs.period = 60000;
  gArgs.diagnosticSeconds = bootArg("sm8750-usbhost-diagnostic-seconds", 60);
  gArgs.back = bootArg("sm8750-usbhost-back", 0);
  if (gArgs.back > 3600) gArgs.back = 3600;
  gArgs.csr = bootArg("sm8750-usbhost-csr", 2);
  if (gArgs.csr > 2) gArgs.csr = 2;
  gArgs.utmi = bootArg("sm8750-usbhost-utmi", 1) != 0;
  gArgs.reset = bootArg("sm8750-usbhost-reset", 0) != 0;
  gArgs.smmu = bootArg("sm8750-usbhost-smmu", gArgs.level == 6 ? 2 : 1);
  if (gArgs.smmu > 2) gArgs.smmu = 2;
  gArgs.slots = bootArg("sm8750-usbhost-slots", 8);
  if (gArgs.slots < 1) gArgs.slots = 1;
  if (gArgs.slots > 255) gArgs.slots = 255;
  gArgs.attach = bootArg("sm8750-usbhost-attach", 1);
  if (gArgs.attach > 3) gArgs.attach = 1;
  gArgs.irq = bootArg("sm8750-usbhost-irq", 1) != 0;
  gArgs.probe = bootArg("sm8750-usbhost-probe", 1) != 0;
  gArgs.a2 = bootArg("sm8750-usbhost-a2", 0) != 0;
  gArgs.handoff = bootArg("sm8750-usbhost-handoff", 0);
  if (gArgs.handoff != 5 && gArgs.handoff != 6) gArgs.handoff = 0;
  gArgs.debounce = bootArg("sm8750-usbhost-debounce", 1000);
  if (gArgs.debounce > 10000) gArgs.debounce = 10000;
  gArgs.uor = bootArg("sm8750-usbhost-uor", 0);
  if (gArgs.uor > 2) gArgs.uor = 0;
  gArgs.baldur = detectBaldur(provider) ? 1u : 0u;
  gArgs.baldurPm = bootArg("baldur-usbhost-pm", 1) != 0;
  char portText[16] = {};
  gArgs.usbPort = -1;
  if (PE_parse_boot_arg_str("baldur-usb-port", portText, sizeof portText)) {
    if (portText[0] == '0' && !portText[1]) gArgs.usbPort = 0;
    else if (portText[0] == '1' && !portText[1]) gArgs.usbPort = 1;
  }
  char roleText[16] = {};
  gArgs.roleOverride = 0;
  if (PE_parse_boot_arg_str("sm8750-usb-role", roleText, sizeof roleText)) {
    if ((roleText[0] == '1' && !roleText[1]) || strcmp(roleText, "device") == 0) gArgs.roleOverride = 1;
    else if ((roleText[0] == '2' && !roleText[1]) || strcmp(roleText, "host") == 0) gArgs.roleOverride = 2;
  }
  if (gArgs.handoff && (gArgs.level == 3 || gArgs.level == 4)) {
    gArgs.smmu = bootArg("sm8750-usbhost-smmu", 2);
    if (gArgs.smmu > 2) gArgs.smmu = 2;
  }
}

uint32_t runLevel(uint32_t level) { return level >= 1 && level <= 6 ? level : 2; }

void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  baldur_log::vlogf("Sm8750UsbHost: ", fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  sm8750_usbhost_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

}  // namespace sm8750usbhost_impl

using namespace sm8750usbhost_impl;

class Sm8750UsbHost : public IOService {
  OSDeclareDefaultStructors(Sm8750UsbHost)
  IONotifier *fSleepNotifier = nullptr;
  void run();
  static void thread(void *self, wait_result_t);
  static IOReturn sleepWakeEntry(void *target, void *refCon, UInt32 messageType, IOService *provider, void *messageArgument,
                                 vm_size_t argSize);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
};

OSDefineMetaClassAndStructors(Sm8750UsbHost, IOService)

IOReturn Sm8750UsbHost::sleepWakeEntry(void *, void *, UInt32 messageType, IOService *, void *messageArgument, vm_size_t)
{
  if (!gBaldurPmLock) return kIOReturnSuccess;
  auto *pmNote = static_cast<IOPowerStateChangeNotification *>(messageArgument);
  HostPmCallbackAction act;
  switch (messageType) {
    case kIOMessageSystemWillSleep: {
      IOLockLock(gBaldurPmLock);
      act = gBaldurPm.onWillSleep(pmNote ? pmNote->powerRef : nullptr);
      IOLockUnlock(gBaldurPmLock);
      if (act.needAck && pmNote) pmNote->returnValue = BaldurHostSleep::kSleepAckUs;
      break;
    }
    case kIOMessageSystemWillNotSleep:
    case kIOMessageSystemHasPoweredOn: {
      IOLockLock(gBaldurPmLock);
      act = gBaldurPm.onWake();
      IOLockUnlock(gBaldurPmLock);
      break;
    }
    default:
      return kIOReturnSuccess;
  }
  if (act.staleRef) acknowledgeSleepWakeNotification(act.staleRef);
  if (act.kickWorker) {
    gBaldurPmWake.kick();
    gPortWake.kick();
  }
  return kIOReturnSuccess;
}

IOReturn Sm8750UsbHost::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                            void *param3, void *param4)
{
  if (functionName && functionName->isEqualTo(kPanicAction)) {
    __atomic_store_n(&gTrace.write.panicking, true, __ATOMIC_RELEASE);
    gTrace.mark(trace::kPanicked);
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo(kHaltRestartAction)) {
    gTrace.mark(trace::kHalted);
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

IOService *Sm8750UsbHost::probe(IOService *provider, SInt32 *score)
{
  readArgs(provider);
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750UsbHost::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: board=%s usb-port=%d role=%u sm8750-usbhost=%u handoff=%u delay=%u xhci=%u qmp=%u spmi=%u watch=%u period=%u (DWC3 %#llx, QMP %#llx)",
       gArgs.baldur ? "baldur(SM8850)" : "piano(SM8750)", gArgs.usbPort, gArgs.roleOverride,
       gArgs.level, gArgs.handoff, gArgs.delay, gArgs.xhci, gArgs.qmp, gArgs.spmi, gArgs.watch, gArgs.period, (unsigned long long)kXhci,
       (unsigned long long)kQmp);
  const uint32_t asked = gArgs.level;
  gArgs.level = runLevel(asked);
  if (gArgs.level != asked)
    note("sm8750-usbhost=%u: levels 1 to 6 exist (docs/drivers/usb-host.md section 8); running 2", asked);
  const uint32_t usb = bootArg("sm8750-usb", 0);
  if (gArgs.level >= 5 && usb >= 2) {
    note("Standalone host mode refused while Sm8750Dwc3 owns the controller");
    gArgs.level = 1;
  }
  if ((gArgs.level == 3 || gArgs.level == 4) && gArgs.handoff && usb >= 2 && !bootArg("sm8750-usb-handoff", 0)) {
    note("sm8750-usbhost-handoff=%u refused: Sm8750Dwc3 owns the controller (sm8750-usb=%u) without sm8750-usb-handoff=1: the decision only",
         gArgs.handoff, usb);
    gArgs.handoff = 0;
  }
  if (gArgs.level == 3 || gArgs.level == 4) {
    note("level %u: BaldurPower owns UCSI; handoff %u", gArgs.level, gArgs.handoff);
    if (gArgs.handoff && usb >= 2) {
      note("usb-a2b shared domain: Sm8750Dwc3 is the sole initializer; borrower waits for ready");
      if (gArgs.smmu != 2) { note("usb-a2b loan refused: requires shared S1"); gArgs.handoff = 0; }
    } else if (gArgs.handoff && gArgs.smmu) {
      stage(9, gArgs.smmu == 2 ? "SMMU: stream 0x40 through an identity-mapped write-back context bank" : "SMMU: stream 0x40 through a bypass bank");
      if (!smmuSetup(gArgs.smmu)) {
        stage(-9, "SMMU: no route for stream 0x40: the role switch is off");
        gArgs.handoff = 0;
      }
    }
  } else if (gArgs.level <= 2) {
    note("level %u: loads only, nothing written (the SPMI observer's read command is the only store)", gArgs.level);
  } else {
    note("level %u: %s; back=%u csr=%u utmi=%u reset=%u smmu=%u slots=%u%s", gArgs.level,
         gArgs.level == 5 ? "host mode with our own xHCI probe (writes the core, its glue and the xHCI; polled)"
                          : gArgs.a2 ? "host mode with our Sm8750XhciHost on Sm8750UsbHostNub (path A2: three overrides of the "
                                       "collection's AppleUSBXHCI)"
                                     : "host mode with Apple's AppleUSBXHCI on Sm8750UsbHostNub (path A1: no subclass)",
         gArgs.back, gArgs.csr, gArgs.utmi, gArgs.reset, gArgs.smmu, gArgs.slots, gArgs.level == 6 ? "" : "");
    if (gArgs.level == 6)
      note("level 6: attach=%u irq=%u probe=%u a2=%u (%s)", gArgs.attach, gArgs.irq, gArgs.probe, gArgs.a2,
           gArgs.a2 ? "our own subclass: slot 292 power on, slot 419 read64 low-high, slot 421 write64 high-low"
                    : "Apple's class itself, whose 64-bit write reaches a 4-byte helper in this collection");
    if (gArgs.smmu) {
      stage(9, gArgs.smmu == 2 ? "SMMU: stream 0x40 through an identity-mapped write-back context bank" : "SMMU: stream 0x40 through a bypass bank");
      if (!smmuSetup(gArgs.smmu)) {
        stage(-9, "SMMU: no route for stream 0x40: host mode not tried (sm8750-usbhost-smmu=0 leaves the SMMU as the firmware left it)");
        gArgs.level = 1;
      }
    } else {
      note("smmu: stream %#x left as the firmware left it (sm8750-usbhost-smmu=0)", sm8750hw::kUsbStream);
    }
  }
  if (gArgs.smmu == 2 && (!gArgs.baldur || gArgs.handoff)) smmudram::collectXnu(gDram);
  gSelfService = this;
  setProperty("sm8750-usbhost", gArgs.level, 32);
  if (gArgs.level == 3 || gArgs.level == 4) {
    setProperty(kPanicAction, 1000, 32);
    setProperty(kHaltRestartAction, 1000, 32);
    if (gArgs.baldur && gArgs.handoff == 6 && gArgs.baldurPm) {
      gBaldurPmLock = IOLockAlloc();
      if (gBaldurPmLock) {
        fSleepNotifier = registerSleepWakeInterest(&Sm8750UsbHost::sleepWakeEntry, this);
        if (!fSleepNotifier) {
          IOLockFree(gBaldurPmLock);
          gBaldurPmLock = nullptr;
        }
      }
      note("baldur pm (dual-role): sleep/wake recovery %s (baldur-usbhost-pm=%u)",
           fSleepNotifier ? "armed" : "unavailable", gArgs.baldurPm);
      publishBaldurPm(this, fSleepNotifier ? "armed-dual-role" : "unavailable", 0, 0);
    }
    registerService();
  } else if (gArgs.baldur && gArgs.level >= 5) {
    if (gArgs.level == 6 && !gArgs.back && gArgs.baldurPm) {
      gBaldurPmLock = IOLockAlloc();
      if (gBaldurPmLock) {
        fSleepNotifier = registerSleepWakeInterest(&Sm8750UsbHost::sleepWakeEntry, this);
        if (!fSleepNotifier) {
          IOLockFree(gBaldurPmLock);
          gBaldurPmLock = nullptr;
        }
      }
      note("baldur pm: sleep/wake recovery %s (baldur-usbhost-pm=%u)",
           fSleepNotifier ? "armed (teardown on WillSleep, restore on HasPoweredOn)" : "unavailable", gArgs.baldurPm);
      publishBaldurPm(this, fSleepNotifier ? "armed" : "unavailable", 0, 0);
    } else if (gArgs.level == 6 && !gArgs.back) {
      setProperty("sm8750-usbhost-pm", "disabled (baldur-usbhost-pm=0)");
    }
    registerService();
  }
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750UsbHost::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    return true;
  }
  thread_deallocate(t);
  return true;
}

void Sm8750UsbHost::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-usbhost");
  static_cast<Sm8750UsbHost *>(self)->run();
}

void Sm8750UsbHost::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  if (gArgs.level == 3 || gArgs.level == 4) traceBoot(this);
  stage(1, "Type-C: the PMIC's Type-C block and the eUSB2 repeater over SPMI (read only)");
  if (gArgs.spmi) gSpmi.up = spmiUp();
  else note("spmi: skipped (sm8750-usbhost-spmi=0%s)", bootArg("sm8750-power", 0) ? ", the default with sm8750-power set" : "");
  Typec t = readTypec();
  TypecView v = decodeTypec(t);
  reportTypec(t, v);
  reportRepeater();

  note("SBU mux: %s at i2c%u address %#x", baldurusb::muxName, baldurusb::muxBus, baldurusb::muxAddress);

  stage(3, "GCC: the USB power domains and clocks (read only)");
  Clocks c = surveyClocks(load, gArgs.baldur != 0);
  reportClocks(c);

  stage(4, "DWC3: role, PHY and glue words; xHCI capability words (only if powered and clocked)");
  Core k = surveyCore(c, load);
  reportCore(k);
  const Xhci x = surveyXhci(c, k, gArgs.xhci, load);
  reportXhci(x);

  stage(5, "QMP combo PHY: the Type-C mux and PCS words (only if powered and clocked)");
  Qmp q = surveyQmp(c, gArgs.qmp != 0, load);
  reportQmp(q, c);

  const Orientation o = orientation(v, q);
  note("orientation: PMIC %s, PHY %s: %s", orientationName(o.pmic), orientationName(o.qmp),
       !o.known ? "no cable (nothing to compare)" : o.agree ? "the witnesses agree" : "the witnesses DISAGREE");
  RoleInput in;
  in.typecValid = t.ok;
  in.typec = v;
  const RoleDecision r = decideRole(in);
  note("role: the policy would choose %s: %s (%s)", roleName(r.role), r.why,
       gArgs.level >= 5 ? "levels 5 and 6 take the host role whatever the cable says" : "level 1 changes nothing");
  char line[240];
  summary(v, t.ok, c, k, q, r, line, sizeof line);
  setProperty("sm8750-usbhost-survey", line);
  note("summary: %s", line);
  {
    char lockLine[360];
    sm8750spmi::format(lockLine, sizeof lockLine);
    note("%s", lockLine);
  }

  if (gArgs.level == 5 || gArgs.level == 6) {
    char host[200];
    hostSession(host, sizeof host);
    setProperty("sm8750-usbhost-host", host);
    note("host summary: %s", host);
  }
  if (gArgs.level == 3 || gArgs.level == 4) {
    unmapRegion(gCore);
    unmapRegion(gCnfg);
    unmapRegion(gObsv);
    portManager(this);
  }

  if (gArgs.level == 2 && gArgs.watch) {
    stage(6, "watch: the port, the orientation line, the core's role and the PHY's mux, re-read (read only)");
    const uint64_t start = nowMs(), end = start + uint64_t(gArgs.watch) * 1000;
    unsigned changes = 0, samples = 0;
    char last[240];
    strlcpy(last, line, sizeof last);
    while (nowMs() < end) {
      IOSleep(gArgs.period);
      t = readTypec();
      v = decodeTypec(t);
      c = surveyClocks(load, gArgs.baldur != 0);
      k = surveyCore(c, load);
      q = surveyQmp(c, gArgs.qmp != 0, load);
      in.typecValid = t.ok;
      in.typec = v;
      summary(v, t.ok, c, k, q, decideRole(in), line, sizeof line);
      ++samples;
      if (strcmp(line, last) != 0) {
        ++changes;
        const uint64_t at = nowMs() - start;
        note("change +%llu.%01llu s: %s", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100), line);
        if (t.ok) note("change: Type-C snk %02x src %02x misc %02x sm_status %02x mode %02x", t.snk, t.src, t.misc, t.smStatus, t.mode);
        strlcpy(last, line, sizeof last);
      }
    }
    note("watch done: %u samples, %u changes in %u s", samples, changes, gArgs.watch);
  }
  stage(7, "done");
  note("done: %llu MMIO loads, %llu MMIO stores; %u pages mapped, %u map failures", (unsigned long long)gLoads, (unsigned long long)gStores,
       gPageCount, gMapFailures);
  unmapAll();
  unmapRegion(gCore);
  unmapRegion(gCnfg);
  unmapRegion(gObsv);
}
