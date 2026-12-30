// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Sm8750Sensors level-4 streams, watched service conditions, and native IOHIDEventService ALS publisher.
#include "Sm8750SensorsInternal.h"

namespace sm8750sensors_int {

SsEngine *gEngine;
int gStreamPort[SS_STREAMS] = {-1, -1};
Sm8750QrtrServer gStreamServer[SS_STREAMS];
IOService *gSelf;
const char *gLightWhy = "?", *gAccelWhy = "?";

namespace {

Sm8750AlsService *gAlsService;
bool gAlsFailed;

uint64_t ssNow(void *) { return nowMs(); }
int ssSend(void *, int stream, const uint8_t *data, uint32_t length)
{
  const Sm8750QrtrServer &s = gStreamServer[stream];
  if (gStreamPort[stream] < 0 || !s.up) return -1;
  return sm8750_qrtr_send(gStreamPort[stream], s.node, s.port, data, length) ? -1 : 0;
}
void ssTrace(void *, const char *line) { note("%s", line); }   // the engine limits its own lines
void ssPublish(void *, const SsOutputs *o)
{
  const bool valid = o->light_valid && !o->light_fault;
  // the values first, the sequence last: a consumer that sees the new sequence reads the new values
  gSelf->setProperty("sm8750-sensors-lux", uint64_t(o->lux), 32);
  gSelf->setProperty("sm8750-sensors-edge", ps_edge_name(o->edge));
  gSelf->setProperty("sm8750-sensors-light-valid", bool(o->light_valid));
  gSelf->setProperty("sm8750-sensors-light-fault", bool(o->light_fault));
  gSelf->setProperty("sm8750-sensors-light-session", uint64_t(o->light_session), 32);
  if (OSDictionary *d = OSDictionary::withCapacity(5)) {
    const char *keys[] = {"lux", "session", "seq"};
    const uint64_t values[] = {o->lux, o->light_session, o->seq};
    for (unsigned i = 0; i < 3u; ++i) {
      if (OSNumber *n = OSNumber::withNumber(values[i], 64)) { d->setObject(keys[i], n); n->release(); }
    }
    d->setObject("valid", o->light_valid ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("fault", o->light_fault ? kOSBooleanTrue : kOSBooleanFalse);
    gSelf->setProperty("sm8750-sensors-light", d);
    d->release();
  }
  if (gAlsService && (o->changed & (SS_OUT_LIGHT_STATE | SS_OUT_LUX))) {
    if (valid) gAlsService->publishReading(o->lux);
    else gAlsService->clearReading();
  }
  gSelf->setProperty("sm8750-sensors-seq", o->seq, 64);
  if (o->changed & SS_OUT_EDGE) gSelf->messageClients(kIOMessageServicePropertyChange);   // sm8750-rotated's interest notification
}
void ssClosePort(void *, int stream)
{
  if (gStreamPort[stream] < 0) return;
  sm8750_qrtr_close(gStreamPort[stream]);   // DEL_CLIENT: the hub drops this client's requests
  note("%s: QRTR port %d closed", ss_stream_name(stream), gStreamPort[stream]);
  gStreamPort[stream] = -1;
  gStreamServer[stream] = Sm8750QrtrServer{};
}

// The services whose properties are the streams' conditions, found by class:
// looked up every 2 s for 2 minutes, then every 30 s; retained once found. Their property-change messages (NativeGopDisplay's
// sm8750-display-power, BaldurKeyboard's cover) wake the main thread at once; the properties are read on each of its passes.
struct Watched {
  const char *cls;
  IOService *service;
  uint64_t next;
  unsigned lookups;
  IONotifier *interest;
};
Watched gDisplay = {"NativeGopDisplay", nullptr, 0, 0, nullptr}, gKeyboard = {"BaldurKeyboard", nullptr, 0, 0, nullptr};

// Runs in the sender's context (NativeGopDisplay's gated power change, BaldurKeyboard's thread): only wakes the main thread.
IOReturn conditionChanged(void *, void *, UInt32 type, IOService *, void *, vm_size_t)
{
  if (type == kIOMessageServicePropertyChange) wake(&gMainEvents, kEvConditions);
  return kIOReturnSuccess;
}

IOService *watched(Watched &w, uint64_t now)
{
  if (w.service || now < w.next) return w.service;
  w.next = now + (++w.lookups < 60 ? 2000 : 30000);
  OSDictionary *matching = IOService::serviceMatching(w.cls);
  w.service = matching ? IOService::copyMatchingService(matching) : nullptr;
  OSSafeReleaseNULL(matching);
  if (!w.service) {
    IOService *provider = gSelf->getProvider();
    OSIterator *it = provider ? provider->getChildIterator(gIOServicePlane) : nullptr;
    while (OSObject *o = it ? it->getNextObject() : nullptr)
      if (o->metaCast(w.cls) && (w.service = OSDynamicCast(IOService, o))) {
        w.service->retain();
        break;
      }
    OSSafeReleaseNULL(it);
  }
  if (w.service) {
    w.interest = w.service->registerInterest(gIOGeneralInterest, conditionChanged, nullptr, nullptr);
    note("streams: found %s (its properties are conditions of the streams%s)", w.cls, w.interest ? ", its changes wake the thread" : "");
  }
  return w.service;
}

// A number or boolean property of a watched service: its value, or fallback when absent.
int64_t property(IOService *s, const char *key, int64_t fallback)
{
  OSObject *o = s ? s->copyProperty(key) : nullptr;
  int64_t v = fallback;
  if (OSNumber *n = OSDynamicCast(OSNumber, o)) v = int64_t(n->unsigned64BitValue());
  else if (OSBoolean *b = OSDynamicCast(OSBoolean, o)) v = b->isTrue() ? 1 : 0;
  OSSafeReleaseNULL(o);
  return v;
}

}  // namespace

const SsOps kSsOps = {nullptr, ssNow, ssSend, scMayRequest, scResult, ssTrace, ssPublish, ssClosePort};

void stopAlsService()
{
  if (!gAlsService) return;
  gAlsService->clearReading();
  gAlsService->terminate();
  OSSafeReleaseNULL(gAlsService);
}

void syncAlsService()
{
  if (gArgs.als == 0 || gEngine->off) {
    stopAlsService();
    return;
  }
  if (gAlsService || gAlsFailed || !gEngine->ch[SS_LIGHT].found) return;
  const ScSensor &s = gClient->sensor[SC_LIGHT];
  const char *vendor = s.attr == SC_ATTR_READ && s.attrs.vendor[0] ? s.attrs.vendor : "Qualcomm";
  const char *product = s.attr == SC_ATTR_READ && s.attrs.name[0] ? s.attrs.name : "Ambient Light Sensor";
  Sm8750AlsService *als = OSTypeAlloc(Sm8750AlsService);
  if (!als || !als->configure(vendor, product) || !als->attach(gSelf)) {
    OSSafeReleaseNULL(als);
    gAlsFailed = true;
    note("light: failed to configure native IOHIDEventService");
    return;
  }
  if (!als->start(gSelf)) {
    als->detach(gSelf);
    OSSafeReleaseNULL(als);
    gAlsFailed = true;
    note("light: failed to start native IOHIDEventService");
    return;
  }
  gAlsService = als;
  note("light: native IOHIDEventService ready (vendor=%s product=%s)", vendor, product);
}

// A stream's own port, following service 400 like the list's; the engine starts the stream afresh on it.
void openStreamPort(int stream)
{
  gStreamServer[stream] = Sm8750QrtrServer{};
  gStreamPort[stream] = sm8750_qrtr_open(PS_QMI_SNS, SM8750_QRTR_ANY, &kSnsClient, const_cast<uint32_t *>(&kSources[1 + stream]));
  note("%s: QRTR port %d for service %#x (its own QMI client)", ss_stream_name(stream), gStreamPort[stream], PS_QMI_SNS);
  if (gStreamPort[stream] >= 0) ss_port_opened(gEngine, stream);
}

SsConditions readConditions(uint64_t now)
{
  SsConditions c;
  IOService *display = watched(gDisplay, now), *keyboard = watched(gKeyboard, now);
  c.display = int(property(display, "sm8750-display-power", -1));   // unknown (not yet published) counts as on
  c.lid = -1;   // BaldurKeyboard reports attachment; display power gates the light stream.
  c.attached = property(keyboard, "CoverConnected", 0) == 1;
  if (!gArgs.als) {
    c.light_consumer = 0;
    gLightWhy = "sm8750-sensors-als=0";
  } else if (gAlsService && gAlsService->isOpen()) {
    c.light_consumer = 1;
    gLightWhy = "IOHIDEventService client";
  } else {
    c.light_consumer = 0;
    gLightWhy = gAlsService ? "no HID client" : "no ALS service yet";
  }
  // The accelerometer: sm8750-rotated reads the edge (sm8750-rotate>=1) unless it tests with its own edges (sm8750-rotate-test=1).
  c.accel_consumer = gArgs.rotate >= 2 || (gArgs.rotate == 1 && gArgs.rotateAgent >= 1 && gArgs.rotateTest != 1);
  c.accel_with_cover = gArgs.accelCover;
  gAccelWhy = gArgs.rotate == 0 ? "sm8750-sensors-rotate=0" : gArgs.rotate >= 2 ? "sm8750-sensors-rotate=2"
              : c.accel_consumer ? "sm8750-rotated" : "no rotation agent (sm8750-rotate=0 or sm8750-rotate-test=1)";
  static int lastDisplay = -2, lastLid = -2, lastAttached = -2, lastWanted = -1;
  const int wanted = ss_accel_wanted(&c);
  if (gArgs.conditionTrace && (c.display != lastDisplay || c.lid != lastLid || c.attached != lastAttached || wanted != lastWanted)) {
    note("conditions: display=%d lid=%d attached=%d consumer=%d accel=%s (%s) bench-cover=%d", c.display, c.lid, c.attached,
         c.accel_consumer, wanted ? "wanted" : "off", wanted ? "display on/cover permitted" : ss_accel_blocker(&c),
         c.accel_with_cover);
    lastDisplay = c.display; lastLid = c.lid; lastAttached = c.attached; lastWanted = wanted;
  }
  return c;
}

}  // namespace sm8750sensors_int

OSDefineMetaClassAndStructors(Sm8750AlsService, IOHIDEventService)

bool Sm8750AlsService::configure(const char *vendor, const char *product)
{
  if (!init()) return false;
  workLoop_ = IOWorkLoop::workLoop();
  transport_ = OSString::withCString("SSC");
  manufacturer_ = OSString::withCString(vendor);
  product_ = OSString::withCString(product);
  OSDictionary *pair = OSDictionary::withCapacity(2);
  OSNumber *page = OSNumber::withNumber(65280ull, 32);
  OSNumber *usage = OSNumber::withNumber(4ull, 32);
  if (pair && page && usage &&
      pair->setObject("DeviceUsagePage", page) &&
      pair->setObject("DeviceUsage", usage)) {
    const OSObject *entry = pair;
    usagePairs_ = OSArray::withObjects(&entry, 1, 1);
  }
  OSSafeReleaseNULL(usage);
  OSSafeReleaseNULL(page);
  OSSafeReleaseNULL(pair);
  return workLoop_ && transport_ && manufacturer_ && product_ && usagePairs_;
}

void Sm8750AlsService::free()
{
  OSSafeReleaseNULL(usagePairs_);
  OSSafeReleaseNULL(product_);
  OSSafeReleaseNULL(manufacturer_);
  OSSafeReleaseNULL(transport_);
  OSSafeReleaseNULL(workLoop_);
  IOHIDEventService::free();
}

IOWorkLoop *Sm8750AlsService::getWorkLoop() const { return workLoop_; }
OSString *Sm8750AlsService::getTransport() { return transport_; }
OSString *Sm8750AlsService::getManufacturer() { return manufacturer_; }
OSString *Sm8750AlsService::getProduct() { return product_; }
OSArray *Sm8750AlsService::getDeviceUsagePairs() { return usagePairs_; }
UInt32 Sm8750AlsService::getPrimaryUsagePage() { return 65280u; }
UInt32 Sm8750AlsService::getPrimaryUsage() { return 4u; }

bool Sm8750AlsService::handleStart(IOService *provider)
{
  if (!IOHIDEventService::handleStart(provider)) return false;
  setProperty("HIDServiceSupport", kOSBooleanTrue);
  setProperty("Built-In", kOSBooleanTrue);
  return true;
}

IOReturn Sm8750AlsService::copyAction(OSObject *owner, void *arg0, void *, void *, void *)
{
  auto *self = static_cast<Sm8750AlsService *>(owner);
  auto **out = static_cast<IOHIDEvent **>(arg0);
  *out = self->hasSample_ ? IOHIDEvent::ambientLightSensorEvent(mach_absolute_time(), self->lux_) : nullptr;
  return kIOReturnSuccess;
}

IOHIDEvent *Sm8750AlsService::copyCurrentEvent()
{
  IOHIDEvent *ev = nullptr;
  workLoop_->runAction(&Sm8750AlsService::copyAction, this, &ev);
  return ev;
}

IOHIDEvent *Sm8750AlsService::copyEvent(IOHIDEventType type, IOHIDEvent *, IOOptionBits)
{
  return type == kIOHIDEventTypeAmbientLightSensor ? copyCurrentEvent() : nullptr;
}

IOHIDEvent *Sm8750AlsService::copyMatchingEvent(OSDictionary *)
{
  return copyCurrentEvent();
}

IOReturn Sm8750AlsService::publishAction(OSObject *owner, void *arg0, void *, void *, void *)
{
  auto *self = static_cast<Sm8750AlsService *>(owner);
  if (self->isInactive()) return kIOReturnOffline;
  const uint32_t lux = uint32_t(uintptr_t(arg0));
  self->lux_ = lux;
  self->hasSample_ = true;
  self->setProperty("CurrentLuxValue", uint64_t(lux), 32);
  if (IOHIDEvent *ev = IOHIDEvent::ambientLightSensorEvent(mach_absolute_time(), lux)) {
    self->dispatchEvent(ev, 0);
    ev->release();
  }
  return kIOReturnSuccess;
}

void Sm8750AlsService::publishReading(uint32_t lux)
{
  workLoop_->runAction(&Sm8750AlsService::publishAction, this, reinterpret_cast<void *>(uintptr_t(lux)));
}

IOReturn Sm8750AlsService::clearAction(OSObject *owner, void *, void *, void *, void *)
{
  auto *self = static_cast<Sm8750AlsService *>(owner);
  if (self->hasSample_) {
    self->hasSample_ = false;
    self->removeProperty("CurrentLuxValue");
  }
  return kIOReturnSuccess;
}

void Sm8750AlsService::clearReading()
{
  workLoop_->runAction(&Sm8750AlsService::clearAction, this);
}
