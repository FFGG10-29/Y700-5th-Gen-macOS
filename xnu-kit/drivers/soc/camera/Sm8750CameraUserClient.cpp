// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750CameraInternal.h"

using namespace sm8750camera;
using namespace cam_internal;

// ------------------------------------------------------------------------------------------------------- the user client
class Sm8750CameraUserClient : public IOUserClient {
  OSDeclareDefaultStructors(Sm8750CameraUserClient)

 public:
  bool initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties) override;
  IOReturn setProperties(OSObject *properties) override;
  IOReturn clientClose() override;
  void free() override;

 private:
  IOReturn liveMethod(uint32_t selector, IOExternalMethodArguments *a);
  IOReturn startLive(const Sm8750CameraLiveStartArgs &args);
  IOBufferMemoryDescriptor *ring_ = nullptr;
  task_t owningTask_ = nullptr;
  uint64_t token_ = 0;
  uint32_t antiBandingHz_ = 0;
  bool admin_ = false, closed_ = false;

 public:
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *dispatch, OSObject *target,
                          void *reference) override;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
};

OSDefineMetaClassAndStructors(Sm8750CameraUserClient, IOUserClient)

// An administrator or a client with the camera entitlement opens it.
bool Sm8750CameraUserClient::initWithTask(task_t owningTask, void *securityToken, UInt32 type, OSDictionary *properties)
{
  admin_ = clientHasPrivilege(securityToken, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
  if (type != 0) {
    note("camera open failed step=client-type type=%u", type);
    return false;
  }
  if (!admin_) {
    OSObject *e = IOUserClient::copyClientEntitlement(owningTask, "org.baldur.camera.client");
    const bool allowed = e == kOSBooleanTrue;
    if (e) e->release();
    if (!allowed) {
      note("camera open failed step=client-entitlement");
      return false;
    }
  }
  if (!admin_) note("abi2 entitled role user client");

  const bool initialized = IOUserClient::initWithTask(owningTask, securityToken, type, properties);
  if (initialized) owningTask_ = owningTask;
  else note("camera open failed step=client-init");
  return initialized;
}

IOReturn Sm8750CameraUserClient::setProperties(OSObject *properties)
{
  if (!gServeLock) return kIOReturnNotReady;
  // is_io_registry_entry_set_properties invokes setProperties() on any IORegistryEntry port; bind mutations to owningTask_.
  const task_t caller = current_task();
  IOLockLock(gServeLock);
  const bool callerOk = owningTask_ && caller == owningTask_;
  IOLockUnlock(gServeLock);
  if (!callerOk) return kIOReturnNotPrivileged;
  OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
  if (!dict || dict->getCount() != 1) return kIOReturnBadArgument;
  OSNumber *num = OSDynamicCast(OSNumber, dict->getObject("AntiBandingHz"));
  if (!num) return kIOReturnBadArgument;
  const uint64_t raw = num->unsigned64BitValue();
  if (raw > 60u || !validAntiBandingHz(uint32_t(raw))) return kIOReturnBadArgument;
  IOLockLock(gServeLock);
  IOReturn rc = kIOReturnSuccess;
  if (!owningTask_ || caller != owningTask_) rc = kIOReturnNotPrivileged;
  else if (closed_) rc = kIOReturnNotOpen;
  else if (token_) rc = kIOReturnBusy;
  else antiBandingHz_ = uint32_t(raw);
  IOLockUnlock(gServeLock);
  return rc;
}

IOReturn Sm8750CameraUserClient::clientClose()
{
  if (!gServeLock) return kIOReturnNotReady;
  IOLockLock(gServeLock);
  closed_ = true;
  IOReturn result = kIOReturnSuccess;
  if (token_ && token_ == gLiveToken && gLiveActive) {
    cancelLiveLocked();
    uint64_t deadline;
    clock_interval_to_deadline(4000, kMillisecondScale, &deadline);
    while (gLiveActive && token_ == gLiveToken)
      if (IOLockSleepDeadline(gServeLock, &gLiveStatus, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
        result = kIOReturnTimeout; break;
      }
  }
  IOLockUnlock(gServeLock);
  if (!isInactive()) terminate();
  return result;
}

void Sm8750CameraUserClient::free()
{
  if (ring_) ring_->release();
  IOUserClient::free();
}

IOReturn Sm8750CameraUserClient::startLive(const Sm8750CameraLiveStartArgs &args)
{
  if (args.version != kSm8750CameraLiveVersion || (args.sensor != kSm8750CameraRear && args.sensor != kSm8750CameraFront)) {
    note("abi2 start failed sensor=%u step=arguments version=%u result=%#x", args.sensor, args.version, kIOReturnBadArgument);
    return kIOReturnBadArgument;
  }
  IOLockLock(gServeLock);
  if (closed_ || token_ || gLiveActive || !gServing || gSuspended || gHardwareUnsafe) {
    note("abi2 start failed sensor=%u step=arbitration closed=%u token=%llu active=%u serving=%u suspended=%u unsafe=%u result=%#x",
         args.sensor, closed_, (unsigned long long)token_, gLiveActive, gServing, gSuspended, gHardwareUnsafe,
         kIOReturnBusy);
    IOLockUnlock(gServeLock);
    return kIOReturnBusy;
  }
  IOLockUnlock(gServeLock);

  const IOOptionBits options = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared);
  const uint64_t ringBytes = kSm8750CameraSlots * uint64_t(kSm8750CameraSlotBytes);
  // The ring is CPU copy transport, never a DMA target. Sharing supplies runtime
  // page alignment; an explicit alignment above page_size makes IOBMD physically
  // contiguous (16 KiB alignment did so on our 4 KiB-page kernel).
  auto *ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options,
                                                          ringBytes, 1);
  if (!ring || !ring->getBytesNoCopy()) {
    note("abi2 start failed sensor=%u step=%s bytes=%llu result=%#x", args.sensor, ring ? "ring-cpu-view" : "ring-alloc",
         (unsigned long long)ringBytes, kIOReturnNoMemory);
    if (ring) ring->release();
    return kIOReturnNoMemory;
  }
  // A new mapping can be read even before the first lease.
  memset(ring->getBytesNoCopy(), 0, ringBytes);
  IOLockLock(gServeLock);
  if (closed_ || token_ || gLiveActive || gSuspended || gHardwareUnsafe) {
    note("abi2 start failed sensor=%u step=publish-arbitration closed=%u token=%llu active=%u suspended=%u unsafe=%u result=%#x",
         args.sensor, closed_, (unsigned long long)token_, gLiveActive, gSuspended, gHardwareUnsafe, kIOReturnBusy);
    IOLockUnlock(gServeLock);
    ring->release();
    return kIOReturnBusy;
  }
  ring_ = ring;
  ring->retain();
  gLiveMemory = ring;
  token_ = ++gLiveToken;
  gLiveSensor = args.sensor;
  gLiveAntiBandingHz = antiBandingHz_;
  gLiveStatus = {};
  gLiveMissed = gLiveSlotFull = 0;
  gLiveStatus.version = kSm8750CameraLiveVersion;
  gLiveStatus.sensor = args.sensor;
  gLiveStatus.state = kSm8750CameraStarting;
  for (auto &state : gSlotState) state = slotFree;
  gLiveStop = false;
  gLiveActive = true;
  note("abi2 ring ready sensor=%u bytes=%llu alignment=runtime-page token=%llu", args.sensor, (unsigned long long)ringBytes,
       (unsigned long long)token_);
  IOLockWakeup(gServeLock, &gLiveActive, false);
  IOLockUnlock(gServeLock);
  return kIOReturnSuccess;
}

IOReturn Sm8750CameraUserClient::liveMethod(uint32_t selector, IOExternalMethodArguments *a)
{
  if (selector == kSm8750CameraLiveStart) {
    if (!a->structureInput || a->structureInputSize != sizeof(Sm8750CameraLiveStartArgs) || a->structureOutputSize) {
      note("abi2 start failed step=method-layout input=%u output=%u result=%#x", a->structureInputSize, a->structureOutputSize,
           kIOReturnBadArgument);
      return kIOReturnBadArgument;
    }
    Sm8750CameraLiveStartArgs args;
    memcpy(&args, a->structureInput, sizeof args);
    return startLive(args);
  }
  Sm8750CameraLiveReleaseArgs release = {};
  if (selector == kSm8750CameraLiveRelease) {
    if (!a->structureInput || a->structureInputSize != sizeof release || a->structureOutputSize)
      return kIOReturnBadArgument;
    memcpy(&release, a->structureInput, sizeof release);
    if (release.version != kSm8750CameraLiveVersion || release.slot >= kSm8750CameraSlots) return kIOReturnBadArgument;
  } else {
    const size_t size = selector == kSm8750CameraLiveWait ? sizeof(Sm8750CameraLiveFrame) : sizeof(Sm8750CameraLiveStatus);
    if (a->structureInputSize || !a->structureOutput || a->structureOutputSize != size) return kIOReturnBadArgument;
  }

  IOLockLock(gServeLock);
  IOReturn rc = kIOReturnNotOpen;
  if (closed_ || !token_ || token_ != gLiveToken) {
    IOLockUnlock(gServeLock);
    return rc;
  }
  switch (selector) {
  case kSm8750CameraLiveStop: {
    cancelLiveLocked();
    uint64_t deadline;
    clock_interval_to_deadline(4000, kMillisecondScale, &deadline);
    while (gLiveActive && token_ == gLiveToken) {
      if (IOLockSleepDeadline(gServeLock, &gLiveStatus, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    }
    rc = token_ != gLiveToken ? kIOReturnNotOpen : gLiveActive ? kIOReturnTimeout : kIOReturnSuccess;
    if (!rc) memcpy(a->structureOutput, &gLiveStatus, sizeof gLiveStatus);
    break;
  }
  case kSm8750CameraLiveInfo:
    memcpy(a->structureOutput, &gLiveStatus, sizeof gLiveStatus);
    rc = kIOReturnSuccess;
    break;
  case kSm8750CameraLiveWait: {
    uint64_t deadline;
    clock_interval_to_deadline(250, kMillisecondScale, &deadline);
    while (!closed_ && gLiveActive && !gLiveStop && token_ == gLiveToken) {
      const unsigned best = leaseOldest(gSlotState, gSlots);
      if (best < kSm8750CameraSlots) {
        memcpy(a->structureOutput, &gSlots[best], sizeof(Sm8750CameraLiveFrame));
        rc = kIOReturnSuccess;
        break;
      }
      const auto wake = IOLockSleepDeadline(gServeLock, &gLiveStatus, deadline, THREAD_ABORTSAFE);
      if (wake != THREAD_AWAKENED) {
        rc = wake == THREAD_TIMED_OUT ? kIOReturnTimeout : kIOReturnAborted;
        break;
      }
    }
    break;
  }
  case kSm8750CameraLiveRelease:
    rc = kIOReturnBadArgument;
    if (releaseLease(gSlotState, gSlots, release)) rc = kIOReturnSuccess;
    break;
  default: rc = kIOReturnUnsupported; break;
  }
  IOLockUnlock(gServeLock);
  return rc;
}

IOReturn Sm8750CameraUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *,
                                                void *)
{
  if (!a || a->scalarInputCount || a->scalarOutputCount || !gServeLock) {
    note("camera method failed selector=%u step=method-arguments result=%#x", selector, kIOReturnBadArgument);
    return kIOReturnBadArgument;
  }
  if (selector >= kSm8750CameraLiveStart && selector <= kSm8750CameraLiveRelease) return liveMethod(selector, a);
  return kIOReturnUnsupported;
}

IOReturn Sm8750CameraUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
  if (!gServeLock) return kIOReturnNotReady;
  IOLockLock(gServeLock);
  IOBufferMemoryDescriptor *buffer = nullptr;
  if (!closed_) {
    if (type == kSm8750CameraMemoryRing) buffer = ring_;
  }
  if (buffer) buffer->retain();
  IOLockUnlock(gServeLock);
  if (!buffer) {
    note("camera map failed type=%u step=memory-descriptor result=%#x", type, kIOReturnBadArgument);
    return kIOReturnBadArgument;
  }
  *memory = buffer;
  *options = kIOMapReadOnly;
  return kIOReturnSuccess;
}
