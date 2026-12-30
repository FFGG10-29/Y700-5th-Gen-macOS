// SPDX-License-Identifier: BSD-2-Clause-Patent
// Level 6 Sm8750UsbHostNub (SPI 133 + secondary interrupter polling) and Apple xHCI controller attachment helpers.
#include "UsbHostInternal.h"

OSDefineMetaClassAndStructors(Sm8750UsbHostNub, IOService)

namespace sm8750usbhost_impl {

NubIrq gNubIrq;
Sm8750UsbHostNub *gNub;
IOService *gAppleXhci;

static void ensureRtMap()
{
  NubIrq &q = gNubIrq;
  if (q.rtVa) return;
  if (!q.rtMap) {
    if (IODeviceMemory *m = IODeviceMemory::withRange(kXhci, kXhciBytes)) {
      q.rtMap = m->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
      m->release();
    }
  }
  if (q.rtMap && q.rtMap->getVirtualAddress()) {
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(q.rtMap->getVirtualAddress());
    const uint32_t rts = rd32(uintptr_t(base) + 0x18u) & ~0x1fu;
    if (rts != 0u && rts + 0x80u <= kXhciBytes) q.rtVa = base + rts;
    const uint32_t ports = rd32(uintptr_t(base) + 0x4u) >> 24;
    const uint32_t first = (rd32(uintptr_t(base)) & 0xffu) + 0x400u;
    if (ports && ports <= 8u && first + ports * 0x10u <= kXhciBytes) {
      q.portVa = base + first;
      q.portCount = ports;
    }
  }
}

static bool rootPortConnected()
{
  const NubIrq &q = gNubIrq;
  if (!q.portVa) return true;
  for (uint32_t i = 0; i < q.portCount; ++i)
    if (rd32(uintptr_t(q.portVa) + i * 0x10u) & 1u) return true;
  return false;
}

static void nubDeliverSecondary()
{
  NubIrq &q = gNubIrq;
  if (__atomic_exchange_n(&q.secServing, 1u, __ATOMIC_ACQUIRE)) return;
  for (int i = 0; i < kNubSources - 1; ++i) {
    const IOInterruptAction action = q.sec[i].action;
    OSObject *const target = q.sec[i].target;
    void *const refcon = q.sec[i].refcon;
    IOService *const nub = q.sec[i].nub;
    if (q.sec[i].enabled && action && nub) {
      sm8750irq::bump(q.secCalls);
      action(target, refcon, nub, i + 1);
    }
  }
  __atomic_store_n(&q.secServing, 0u, __ATOMIC_RELEASE);
}

static void armSecPollMs(uint32_t ms)
{
  NubIrq &q = gNubIrq;
  if (!q.secPollCall || !__atomic_load_n(&q.secPollActive, __ATOMIC_ACQUIRE)) return;
  uint64_t deadline = 0;
  clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
  thread_call_enter_delayed(q.secPollCall, deadline);
}

static void nubSecPoll(thread_call_param_t, thread_call_param_t)
{
  NubIrq &q = gNubIrq;
  if (!__atomic_load_n(&q.secPollActive, __ATOMIC_ACQUIRE)) return;
  const bool hasSec = q.sec[0].action != nullptr || q.sec[1].action != nullptr;
  if (!hasSec && !gArgs.baldur) return;
  sm8750irq::bump(q.secPolls);
  const uint64_t curEntries = q.entries;
  bool busy = (curEntries != q.seenEntries);
  q.seenEntries = curEntries;
  bool iman0Pending = false;
  if (q.rtVa) {
    const uint32_t iman0 = rd32(uintptr_t(q.rtVa) + 0x20u);
    const uint32_t iman1 = rd32(uintptr_t(q.rtVa) + 0x40u);
    const uint32_t iman2 = rd32(uintptr_t(q.rtVa) + 0x60u);
    if ((iman1 | iman2) & 1u) busy = true;
    if ((iman0 & 1u) != 0u && q.src.live()) {
      iman0Pending = true;
      busy = true;
    }
  }
  const boolean_t was = ml_set_interrupts_enabled(FALSE);
  if (iman0Pending) {
    if (q.src.deliver()) sm8750irq::bump(q.missed0);
  }
  if (hasSec) nubDeliverSecondary();
  ml_set_interrupts_enabled(was);
  const uint64_t now = mach_absolute_time();
  if (busy) q.busyUntil = now + q.holdAbs;
  armSecPollMs((now < q.busyUntil) ? 4u : rootPortConnected() ? 20u : 100u);
}

static void startSecPoll()
{
  NubIrq &q = gNubIrq;
  ensureRtMap();
  if (!q.holdAbs) nanoseconds_to_absolutetime(250ull * 1000000ull, &q.holdAbs);
  if (!q.secPollCall) q.secPollCall = thread_call_allocate(nubSecPoll, nullptr);
  if (q.secPollCall) {
    q.busyUntil = mach_absolute_time() + q.holdAbs;
    __atomic_store_n(&q.secPollActive, true, __ATOMIC_RELEASE);
    armSecPollMs(4u);
  }
}

static void lineMask()
{
  NubIrq &q = gNubIrq;
  if (q.line.up && q.line.gicd) {
    wr32(q.line.gicd + sm8750irq::gicdIcenabler(q.line.id), sm8750irq::gicdBit(q.line.id));
    dsb();
  }
}

static void lineUnmask()
{
  NubIrq &q = gNubIrq;
  if (q.line.up && q.line.gicd && !q.line.tripped) {
    wr32(q.line.gicd + 0x100 + 4 * (q.line.id / 32), sm8750irq::gicdBit(q.line.id));
    dsb();
  }
}

static void nubSleep(unsigned ms) { IOSleep(ms); }

bool nubQuiesce(bool endSession)
{
  NubIrq &q = gNubIrq;
  lineMask();
  if (endSession) {
    __atomic_store_n(&q.secPollActive, false, __ATOMIC_RELEASE);
    if (q.secPollCall) {
      thread_call_cancel_wait(q.secPollCall);
      thread_call_cancel_wait(q.secPollCall);
    }
    for (int i = 0; i < kNubSources - 1; ++i) {
      q.sec[i].enabled = false;
      q.sec[i].action = nullptr;
      q.sec[i].target = nullptr;
      q.sec[i].refcon = nullptr;
      q.sec[i].nub = nullptr;
    }
  }
  return endSession ? q.src.close(nubSleep, 1000) : q.src.quiesce(nubSleep, 1000);
}

static void nubPrimary(void *)
{
  NubIrq &q = gNubIrq;
  sm8750irq::bump(q.entries);
  if (q.storm.stray(mach_absolute_time())) {
    const bool first = !q.line.tripped;
    q.line.disable();
    if (first) {
      q.polled = true;
      q.pollWake.kick();
    }
    return;
  }
  if (!q.src.deliver()) {
    sm8750irq::bump(q.strays);
    lineMask();
  } else {
    nubDeliverSecondary();
  }
}

static void nubPoll(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-usbhost-poll");
  NubIrq &q = gNubIrq;
  for (;;) {
    const uint32_t seen = q.pollWake.now();
    if (!q.polled || !q.src.live()) {
      q.pollWake.wait(seen, 60000);
      continue;
    }
    IOSleep(1);
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    const bool ran = q.src.deliver();
    ml_set_interrupts_enabled(was);
    if (ran) sm8750irq::bump(q.polls);
  }
}

static void startPollThread()
{
  NubIrq &q = gNubIrq;
  if (q.pollThread) return;
  thread_t t = nullptr;
  if (kernel_thread_start(nubPoll, nullptr, &t) == KERN_SUCCESS) {
    thread_deallocate(t);
    q.pollThread = true;
  } else {
    note("nub: no poll thread: a polled source would never be delivered");
  }
}

const char *nubPath()
{
  const NubIrq &q = gNubIrq;
  return !q.polled ? "SPI 133" : q.line.tripped ? "polled (SPI 133 stormed)" : gArgs.irq ? "polled (SPI 133 taken)" : "polled (sm8750-usbhost-irq=0)";
}

Sm8750UsbHostNub *makeNub()
{
  Sm8750UsbHostNub *nub = OSTypeAlloc(Sm8750UsbHostNub);
  IODeviceMemory *range = IODeviceMemory::withRange(kXhci, kXhciBytes);
  const OSObject *object = range;
  OSArray *ranges = range ? OSArray::withObjects(&object, 1) : nullptr;
  OSData *zero = OSData::withBytes("\0\0\0\0", 4);
  bool ok = nub && nub->init() && ranges && zero;
  if (ok) {
    nub->setDeviceMemory(ranges);
    nub->setName("usb-host0");
    nub->setProperty("bus-number", zero);
    nub->setProperty("sm8750-usbhost-nub", "DWC3 usb@a600000 xHCI window, SPI 133 (docs/drivers/usb-host.md H6)");
    ok = nub->attach(IOService::getPlatform());
  }
  OSSafeReleaseNULL(ranges);
  OSSafeReleaseNULL(range);
  OSSafeReleaseNULL(zero);
  if (!ok) OSSafeReleaseNULL(nub);
  return nub;
}

IOService *copyClient(IOService *nub)
{
  IOService *found = nullptr;
  if (OSIterator *it = nub->getClientIterator()) {
    while (OSObject *o = it->getNextObject())
      if ((found = OSDynamicCast(IOService, o))) {
        found->retain();
        break;
      }
    it->release();
  }
  return found;
}

unsigned usbDevices(uint32_t *vidPid)
{
  unsigned count = 0;
  OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
  OSIterator *devices = match ? IOService::getMatchingServices(match) : nullptr;
  while (OSObject *o = devices ? devices->getNextObject() : nullptr) {
    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
    bool ours = false;
    for (IORegistryEntry *parent = e; parent; parent = parent->getParentEntry(gIOServicePlane))
      if (parent == gNub) { ours = true; break; }
    if (!ours) continue;
    ++count;
    OSNumber *vendor = e ? OSDynamicCast(OSNumber, e->getProperty("idVendor")) : nullptr;
    OSNumber *product = e ? OSDynamicCast(OSNumber, e->getProperty("idProduct")) : nullptr;
    if (vendor && product) *vidPid = vendor->unsigned32BitValue() << 16 | (product->unsigned32BitValue() & 0xffffu);
  }
  OSSafeReleaseNULL(devices);
  OSSafeReleaseNULL(match);
  return count;
}

const char *controllerClass() { return gArgs.a2 ? "Sm8750XhciHost" : "AppleUSBXHCI"; }
const char *controllerKext() { return gArgs.a2 ? "org.baldur.driver.Sm8750XhciHost" : "com.apple.driver.usb.AppleUSBXHCI"; }

bool controllerClassPresent()
{
  const OSReturn loaded = OSKextLoadKextWithIdentifier(controllerKext());
  const OSSymbol *name = OSSymbol::withCString(controllerClass());
  const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
  if (name) name->release();
  note("%s: kext load %#x, class %s (instance size %u)%s", controllerClass(), loaded, meta ? "registered" : "NOT registered",
       meta ? meta->getClassSize() : 0,
       meta ? (gArgs.a2 ? " (path A2: our subclass of the collection's AppleUSBXHCI; 3976 = 0xf88 is the original's size)" : "")
            : (gArgs.a2 ? ": this collection has no Sm8750XhciHost (SM8750_USBHOST_A2=1 links it)"
                        : ": the host stack is not in this kernel collection (SM8750_USBHOST_STACK=1)"));
  return meta != nullptr;
}

IOService *attachDirect(Sm8750UsbHostNub *nub)
{
  OSObject *object = OSMetaClass::allocClassWithName(controllerClass());
  IOService *driver = OSDynamicCast(IOService, object);
  if (!driver) {
    note("attach: allocClassWithName(%s) gave %s: an abstract class?%s", controllerClass(), object ? "no IOService" : "nothing",
         gArgs.a2 ? " (our own subclass is concrete: a missing class means it is not in this collection)"
                  : " (A1 cannot work then; path A2 gives a concrete subclass: sm8750-usbhost-a2=1)");
    OSSafeReleaseNULL(object);
    return nullptr;
  }
  OSDictionary *table = OSDictionary::withCapacity(4);
  if (table) {
    const char *const pairs[3][2] = {{"IOClass", controllerClass()}, {"IOProviderClass", "Sm8750UsbHostNub"},
                                     {"CFBundleIdentifier", controllerKext()}};
    for (const auto &pair : pairs) {
      const OSSymbol *value = OSSymbol::withCStringNoCopy(pair[1]);
      if (value) {
        table->setObject(pair[0], value);
        value->release();
      }
    }
  }
  const bool initialised = driver->init(table);
  OSSafeReleaseNULL(table);
  bool started = false;
  if (initialised && driver->attach(nub)) {
    started = driver->start(nub);
    if (!started) driver->detach(nub);
  }
  note("attach: %s allocated (%u bytes), init %u, start %s", controllerClass(), driver->getMetaClass()->getClassSize(), initialised,
       started ? "true" : "FALSE");
  if (!started) {
    driver->release();
    return nullptr;
  }
  driver->registerService();
  return driver;
}

}  // namespace sm8750usbhost_impl

using namespace sm8750usbhost_impl;

IOReturn Sm8750UsbHostNub::getInterruptType(int source, int *interruptType)
{
  if (source < 0 || source >= kNubSources || !interruptType) return kIOReturnNoInterrupt;
  *interruptType = (source == 0) ? kIOInterruptTypeLevel : kIOInterruptTypeEdge;
  return kIOReturnSuccess;
}

IOReturn Sm8750UsbHostNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon)
{
  NubIrq &q = gNubIrq;
  if (source < 0 || source >= kNubSources || !handler) return kIOReturnNoInterrupt;
  if (source != 0) {
    NubSecSrc &s = q.sec[source - 1];
    if (s.action) return kIOReturnNoResources;
    s.target = target;
    s.refcon = refCon;
    s.nub = this;
    s.enabled = false;
    __asm__ volatile("dmb ish" ::: "memory");
    s.action = handler;
    sm8750irq::bump(q.secRegs);
    startSecPoll();
    if (q.logged < 12) {
      q.logged++;
      note("nub: interrupt %d registered (edge, secondary poll 4/20 ms) by %s", source,
           target ? target->getMetaClass()->getClassName() : "?");
    }
    return kIOReturnSuccess;
  }
  if (q.src.registered()) return kIOReturnNoResources;
  if (gArgs.irq && !q.lineTried) {
    q.lineTried = true;
    uint64_t window = 0;
    nanoseconds_to_absolutetime(100 * 1000 * 1000ull, &window);
    q.storm = sm8750irq::stormGuard(window, 20000);
    const IOReturn r = q.line.attach(sm8750irq::intid(sm8750hw::kDwc3Spi), false, nubPrimary, nullptr);
    if (r == kIOReturnSuccess)
      note("nub: SPI %u (INTID %u, level) attached, readback %#x router %#llx; masked until enabled", sm8750hw::kDwc3Spi, q.line.id,
           q.line.readback, (unsigned long long)q.line.router);
    else
      note("nub: SPI %u not attached (%#x: taken by Sm8750Dwc3's sm8750-usb-irq=1?): polled every 1 ms", sm8750hw::kDwc3Spi, r);
  }
  lineMask();
  q.polled = !q.line.live();
  startPollThread();
  if (!q.src.install(target, handler, refCon, this)) return kIOReturnNoResources;
  if (gArgs.baldur) startSecPoll();
  if (q.logged < 12) {
    q.logged++;
    note("nub: interrupt 0 registered (%llu, %llu unregistered) by %s: %s", (unsigned long long)q.src.registers,
         (unsigned long long)q.src.unregisters, target ? target->getMetaClass()->getClassName() : "?", nubPath());
  }
  return kIOReturnSuccess;
}

IOReturn Sm8750UsbHostNub::unregisterInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source < 0 || source >= kNubSources) return kIOReturnNoInterrupt;
  if (source != 0) {
    NubSecSrc &s = q.sec[source - 1];
    s.enabled = false;
    __asm__ volatile("dmb ish" ::: "memory");
    s.action = nullptr;
    s.target = nullptr;
    s.refcon = nullptr;
    s.nub = nullptr;
    __asm__ volatile("dmb ish" ::: "memory");
    for (uint32_t spin = 0; spin < 5000000u && __atomic_load_n(&q.secServing, __ATOMIC_ACQUIRE); ++spin)
      __asm__ volatile("yield" ::: "memory");
    return kIOReturnSuccess;
  }
  if (q.src.foreign(this)) return kIOReturnSuccess;
  lineMask();
  return q.src.remove(this, nubSleep, 1000) ? kIOReturnSuccess : kIOReturnBusy;
}

IOReturn Sm8750UsbHostNub::enableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source < 0 || source >= kNubSources) return kIOReturnNoInterrupt;
  if (source != 0) {
    q.sec[source - 1].enabled = true;
    return kIOReturnSuccess;
  }
  if (!q.src.enable(this)) return q.src.registered() ? kIOReturnNotReady : kIOReturnNoInterrupt;
  if (q.polled) q.pollWake.kick();
  else lineUnmask();
  return kIOReturnSuccess;
}

IOReturn Sm8750UsbHostNub::disableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source < 0 || source >= kNubSources) return kIOReturnNoInterrupt;
  if (source != 0) {
    q.sec[source - 1].enabled = false;
    return kIOReturnSuccess;
  }
  if (q.src.foreign(this)) return kIOReturnSuccess;
  q.src.disable(this);
  lineMask();
  return kIOReturnSuccess;
}
