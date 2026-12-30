// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750Dwc3Internal.h"

using namespace sm8750usb;
using namespace dwc3_internal;

// ---------------------------------------------------------------------------------------------- HID input (sm8750-usb-hid=1)
// A keyboard (+ consumer keys) and a relative pointer for macOS, fed by the Mac's commands on port 2 (HidInput.h). The class is the
// pattern of BaldurButtons's BaldurButtonsHID and BaldurKeyboard's BaldurKeyboardHID (the IOHIDDevice subclass proven on this kernel
// collection, vtable checked at link time; UPSTREAM); the report descriptors are BaldurKeyboard's (HidDescriptors.h: kind 0 the
// keyboard, 1 the pointer), so the reports are the cover's. Own product ID and names; nothing typed is ever logged, only counts.
namespace {
constexpr uint32_t kHidProductId = 0x5055;   // 'PU'; vendor 0x1AF4 as BaldurButtons/BaldurKeyboard (tooling/k27/kext/Sm8750Dwc3.json)
const char *const kHidProducts[2] = {"Baldur USB Keyboard", "Baldur USB Pointer"};
inline const sm8750_hid::DeviceInfo &hidShape(uint8_t kind) { return sm8750_hid::deviceInfo(sm8750_hid::Kind(kind)); }
}  // namespace

class Sm8750UsbHID : public IOHIDDevice {
  OSDeclareDefaultStructors(Sm8750UsbHID)

public:
  uint8_t fKind = 0;

  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override
  {
    *descriptor = IOBufferMemoryDescriptor::withBytes(hidShape(fKind).descriptor, hidShape(fKind).descriptorBytes, kIODirectionNone);
    return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
  }
  OSString *newTransportString() const override { return OSString::withCString("USB"); }
  OSString *newManufacturerString() const override { return OSString::withCString("UniXNU"); }
  OSString *newProductString() const override { return OSString::withCString(kHidProducts[fKind]); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(sm8750_hid::kVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(kHidProductId, 32); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x50550000u | fKind, 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(hidShape(fKind).usagePage, 32); }
  OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(hidShape(fKind).usage, 32); }
  // The keyboard's LED report (Caps Lock and the rest): taken and dropped, so macOS sees no error.
  IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options) override
  {
    return report && reportType == kIOHIDReportTypeOutput && fKind == 0 ? kIOReturnSuccess : kIOReturnUnsupported;
  }
};

OSDefineMetaClassAndStructors(Sm8750UsbHID, IOHIDDevice)

namespace dwc3_internal {

namespace {
IONotifier *gHidPublished;

bool hidSend(uint8_t kind, const uint8_t *bytes, unsigned length)
{
  Sm8750UsbHID *hid = gHidDevice[kind];
  if (!hid) return false;
  IOBufferMemoryDescriptor *report = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionNone);
  const IOReturn rc = report ? hid->handleReport(report) : kIOReturnNoMemory;
  OSSafeReleaseNULL(report);
  if (rc != kIOReturnSuccess && ++gHid.sendErrors <= 5) {
    char line[96];
    snprintf(line, sizeof line, "hid: %s handleReport %#x", kHidProducts[kind], rc);
    noteLater(line);
  }
  return rc == kIOReturnSuccess;
}

void hidReleaseAll()
{
  const uint8_t keyboard[kKeyboardReportBytes] = {kReportKeyboard}, consumer[kConsumerReportBytes] = {kReportConsumer};
  const uint8_t pointer[kPointerReportBytes] = {};
  hidSend(0, keyboard, sizeof keyboard);
  hidSend(0, consumer, sizeof consumer);
  hidSend(1, pointer, sizeof pointer);
}

// One reply line to the Mac (port 2), dropped while the Mac does not have the port open. Never carries what was sent.
void hidReply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void hidReply(const char *fmt, ...)
{
  char line[96];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof line - 1, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n > int(sizeof line) - 2) n = int(sizeof line) - 2;
  line[n++] = '\n';
  IOLockLock(gLock);
  if (gLines[kPortInput] & 1) gTx[kPortInput].put(reinterpret_cast<const uint8_t *>(line), uint32_t(n));
  IOLockUnlock(gLock);
  usbKick();
}

void hidCounts(const char *why)
{
  char line[200];
  snprintf(line, sizeof line, "hid: %s: %u commands (keyboard %u, consumer %u, pointer %u), %u releases, %u auto-releases, %u bad lines, "
           "%u send errors", why, gHid.commands, gHid.keyboard, gHid.consumer, gHid.pointer, gHid.releases, gHid.autoReleases, gHid.errors,
           gHid.sendErrors);
  noteLater(line);
}

bool hidEventServicePublished(void *, void *, IOService *service, IONotifier *)
{
  for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider())
    if (Sm8750UsbHID *hid = OSDynamicCast(Sm8750UsbHID, provider)) {
      note("hid: event service %s published on %s: macOS has it", service->getMetaClass()->getClassName(), kHidProducts[hid->fKind]);
      break;
    }
  return true;
}
}  // namespace

// The commands, off the USB thread: what handleReport costs never delays EP0 or the console.
void hidThread(void *, wait_result_t)
{
  LineAssembler lines;
  baldurbacklight::KeyWatch brightness;
  bool keys = false, consumer = false, buttons = false;
  uint64_t last = nowNs(), reported = 0;
  uint32_t reportedCommands = 0;
  for (;;) {
    uint8_t buf[256];
    IOLockLock(gLock);
    if (!gRx2.used() && !gHidReleaseWanted) {
      // 100 ms only while something is held (the auto-release); commands and a closed port wake the thread themselves, so
      // otherwise it sleeps (it used to wake 10 times a second for nothing; docs/power-irq.md).
      const uint32_t waitMs = keys || consumer || buttons ? 100 : gHid.commands != reportedCommands ? 1000 : 60000;
      uint64_t deadline = 0;
      clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
      IOLockSleepDeadline(gLock, &gRx2, deadline, THREAD_UNINT);
    }
    const uint32_t n = gRx2.get(buf, sizeof buf);
    const bool release = gHidReleaseWanted;
    gHidReleaseWanted = false;
    IOLockUnlock(gLock);
    if (n) usbKick();   // room for the input port's next bulk OUT transfer
    if (release) {
      if (keys || consumer || buttons) { hidReleaseAll(); ++gHid.releases; }
      keys = consumer = buttons = false;
      lines = LineAssembler();
      hidCounts("port closed");
    }
    for (uint32_t i = 0; i < n; ++i) {
      const int r = lines.push(char(buf[i]));
      if (r < 0) { ++gHid.errors; hidReply("err long"); }
      if (r <= 0) continue;
      const HidCommand c = parseHidCommand(lines.line());
      last = nowNs();
      bool sent = true;
      switch (c.op) {
      case HidOp::keyboard: sent = hidSend(0, c.report, c.bytes); keys = c.keysDown; ++gHid.keyboard; break;
      case HidOp::consumer: sent = hidSend(0, c.report, c.bytes); consumer = c.keysDown; ++gHid.consumer; break;
      case HidOp::pointer: sent = hidSend(1, c.report, c.bytes); buttons = c.keysDown; ++gHid.pointer; break;
      case HidOp::release: hidReleaseAll(); keys = consumer = buttons = false; ++gHid.releases; break;
      case HidOp::status:
        hidReply("status keyboard %u pointer %u commands %u errors %u", gHidDevice[0] != nullptr, gHidDevice[1] != nullptr, gHid.commands,
                 gHid.errors + gHid.sendErrors);
        continue;
      default:
        ++gHid.errors;
        hidReply("err %s", c.error ? c.error : "?");
        continue;
      }
      // baldur-backlight-keys=1: the brightness usages and Right Ctrl + 1/2 also step the panel backlight (BaldurBacklightClient.h);
      // the reports went to macOS as always.
      if (baldurbacklight::keysEnabled()) {
        if (c.op == HidOp::release) brightness = baldurbacklight::KeyWatch();
        baldurbacklight::step(c.op == HidOp::consumer ? brightness.consumer(uint16_t(c.report[1] | c.report[2] << 8))
                             : c.op == HidOp::keyboard ? brightness.keyboard(c.report) : 0, "the Mac's keyboard (Sm8750Dwc3 HID)");
      }
      ++gHid.commands;
      if (sent) hidReply("ok %u", gHid.commands);
      else hidReply("err hid");
    }
    const uint64_t now = nowNs();
    if ((keys || consumer || buttons) && now - last > uint64_t(gArgs.hidHold) * 1000000ull) {
      hidReleaseAll();
      keys = consumer = buttons = false;
      ++gHid.autoReleases;
      hidCounts("held past sm8750-usb-hid-hold, released");
    }
    if (gHid.commands != reportedCommands && now - reported > 10000000000ull) {   // counts only, at most every 10 s
      reported = now;
      reportedCommands = gHid.commands;
      hidCounts("activity");
    }
  }
}

// Both devices under the Sm8750Dwc3 service, as BaldurButtons and BaldurKeyboard attach and start theirs.
bool publishHid(IOService *owner)
{
  for (uint8_t k = 0; k < 2; ++k) {
    Sm8750UsbHID *hid = OSTypeAlloc(Sm8750UsbHID);
    if (hid) hid->fKind = k;
    if (!hid || !hid->init(nullptr)) {
      OSSafeReleaseNULL(hid);
      note("hid: %s: init failed", kHidProducts[k]);
      return false;
    }
    hid->setProperty(kIOHIDBuiltInKey, true);
    if (!hid->attach(owner)) {
      OSSafeReleaseNULL(hid);
      note("hid: %s: attach failed", kHidProducts[k]);
      return false;
    }
    if (!hid->start(owner)) {
      hid->detach(owner);
      OSSafeReleaseNULL(hid);
      note("hid: %s: IOHIDDevice::start failed", kHidProducts[k]);
      return false;
    }
    gHidDevice[k] = hid;
    note("hid: %s: vendor %#x product %#x, usage %#x/%#x, %u-byte descriptor (BaldurKeyboard's), registry ID %#llx", kHidProducts[k],
         sm8750_hid::kVendorId, kHidProductId, hidShape(k).usagePage, hidShape(k).usage, hidShape(k).descriptorBytes,
         hid->getRegistryEntryID());
  }
  if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
    gHidPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching, hidEventServicePublished, nullptr, nullptr);
    matching->release();
  }
  return true;
}

}  // namespace dwc3_internal
