// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// Sm8750Camera: the front and rear cameras of the TB-323FU (SM8850) as a live RAW10 stream behind a UserClient. baldur-camera=1
// enables it; without the boot argument the driver declines in probe() and maps nothing.
#include "Sm8750CameraInternal.h"

using namespace sm8750camera;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage or step reached, negative when it failed there.
volatile int32_t sm8750_camera_stage = 0;
}

namespace {

// ------------------------------------------------------------------------------------------------ the camera thread's stack
// XNU's kernel threads have 16 KiB of stack (KERNEL_STACK_SIZE; the exception vector's check is SP within kstackptr - 0x4000).
// The sequence's objects overflow it, so they live in static slots (gSessionStorage, gStreamStorage); the least free stack
// seen at a log line or before an IOKit mapping is logged at the end of every run, and a mapping with less than kStackWarn left
// says so first (the line a further overflow would leave in the mailbox).
constexpr vm_offset_t kStackBytes = 16384, kStackWarn = 6144;
thread_t gThread;                    // the camera thread (the only one measured)
vm_offset_t gStackStart, gStackLeast = kStackBytes;
int32_t gStackLeastAt;               // sm8750_camera_stage when the least was seen
bool gStackWarned;

}  // namespace

namespace cam_internal {

IOLock *gServeLock;
bool gServing;

// gServeLock protects leases, the worker's reference, and PM/start arbitration.
// The DMA target is never mapped to userspace. Each connection gets different
// memory, so a mapping retained after close cannot see a later session.

LiveSlotState gSlotState[kSm8750CameraSlots];
Sm8750CameraLiveFrame gSlots[kSm8750CameraSlots];
Sm8750CameraLiveStatus gLiveStatus;
// Under gServeLock, cleared with gLiveStatus; only the stop line reports them (the ABI's status is unchanged): the frames the
// hardware did not write (liveFrame/livePaced `missing`) and the frames dropped with all three slots taken.
uint64_t gLiveMissed, gLiveSlotFull;
IOBufferMemoryDescriptor *gLiveMemory;
uint64_t gLiveToken;
bool gLiveActive, gLiveStop, gSuspended, gHardwareUnsafe;
uint32_t gLiveSensor, gLiveAntiBandingHz;

void cancelLiveLocked()
{
  gLiveStop = true;
  IOLockWakeup(gServeLock, &gLiveStatus, false);
}

vm_offset_t stackMark()
{
  if (!gThread || current_thread() != gThread) return kStackBytes;
  const vm_offset_t left = ml_stack_remaining();
  if (left < gStackLeast) {
    gStackLeast = left;
    gStackLeastAt = sm8750_camera_stage;
  }
  return left;
}

// Before an IOKit mapping or allocation (several KiB of XNU's VM path below the caller): the margin, and a line when it is short.
void stackCheck(const char *what)
{
  const vm_offset_t left = stackMark();
  if (left >= kStackWarn || gStackWarned) return;
  gStackWarned = true;
  note("stack: only %lu bytes of the thread's stack left before %s at step %d (an overflow would follow as a panic)",
       (unsigned long)left, what, sm8750_camera_stage);
}

void note(const char *fmt, ...)
{
  stackMark();
  va_list ap;
  va_start(ap, fmt);
  baldur_log::vlogf("Sm8750Camera: ", fmt, ap);
  va_end(ap);
}

}  // namespace cam_internal

using namespace cam_internal;

namespace {

void reportStack()
{
  note("stack: %lu of %lu bytes free at the thread's start, the least %lu at step %d (logging and IOKit mappings measured)",
       (unsigned long)gStackStart, (unsigned long)kStackBytes, (unsigned long)gStackLeast, gStackLeastAt);
}

void stage(int32_t value, const char *what)
{
  sm8750_camera_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

IOLock *gSequenceLock;   // held while a sequence runs: a power transition waits for its power-down

// The one camera thread's hardware ops, session and stream: static, off its 16 KiB stack (see stackMark), built anew for each run.
Ops gOps;
alignas(Session<Ops>) unsigned char gSessionStorage[sizeof(Session<Ops>)];
alignas(Stream<Ops>) unsigned char gStreamStorage[sizeof(Stream<Ops>)];
static_assert(__is_trivially_destructible(Session<Ops>) && __is_trivially_destructible(Stream<Ops>));

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750Camera : public IOService {
  OSDeclareDefaultStructors(Sm8750Camera)
  void run();
  void serveLive(uint32_t sensor, uint32_t antiBandingHz);
  void serve();
  static void thread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(Sm8750Camera, IOService)

IOService *Sm8750Camera::probe(IOService *provider, SInt32 *score)
{
  uint32_t enabled = 0;
  if (!PE_parse_boot_argn("baldur-camera", &enabled, sizeof enabled) || !enabled) return nullptr;
  if (!OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750Camera::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: Sm8750CameraUserClient live ABI 2");
  setProperty("IOUserClientClass", "Sm8750CameraUserClient");
  gSequenceLock = IOLockAlloc();
  gServeLock = IOLockAlloc();
  thread_t t = nullptr;
  if (!gSequenceLock || !gServeLock || kernel_thread_start(&Sm8750Camera::thread, this, &t) != KERN_SUCCESS) {
    if (gSequenceLock) IOLockFree(gSequenceLock);
    if (gServeLock) IOLockFree(gServeLock);
    gSequenceLock = gServeLock = nullptr;
    stage(-1, "no lock or no thread; nothing done");
    return true;
  }
  thread_deallocate(t);
  sm8750power::join(this);   // setPowerState(kOff) waits for a running sequence's power-down
  registerService();
  return true;
}

void Sm8750Camera::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-camera");
  gThread = current_thread();
  gStackStart = ml_stack_remaining();
  gStackLeast = gStackStart;
  static_cast<Sm8750Camera *>(self)->run();
  reportStack();
}

void Sm8750Camera::run()
{
  // Default to on-demand DMA allocation on capture so boot never grabs a 32 MiB contiguous
  // low-2GiB block away from USB SMMU/xHCI; pass baldur-camera-no-reserve=0 to opt into early reserve.
  uint32_t noReserve = 1;
  PE_parse_boot_argn("baldur-camera-no-reserve", &noReserve, sizeof noReserve);
  if (noReserve) note("skipping early DMA reserve (baldur-camera-no-reserve=%u); allocate on capture", noReserve);
  else if (!gOps.reserveDma()) note("early DMA reserve unavailable; allocate on capture");
  serve();
}

// One live stream (ABI 2): power the sensor, stream into the two targets, hand frames to the client ring, power down.
void Sm8750Camera::serveLive(uint32_t sensor, uint32_t antiBandingHz)
{
  IOLockLock(gSequenceLock);
  IOLockLock(gServeLock);
  const bool cancelled = gLiveStop || gSuspended;
  IOLockUnlock(gServeLock);
  const StreamResult *result = nullptr;
  if (!cancelled) {
    note("abi2 worker start sensor=%u antiBandingHz=%u", sensor, antiBandingHz);
    auto *session = ::new (static_cast<void *>(gSessionStorage)) Session<Ops>(gOps, sensor == kSm8750CameraRear ? Sensor::rear : Sensor::front);
    auto *stream = ::new (static_cast<void *>(gStreamStorage)) Stream<Ops>(gOps, *session, antiBandingHz);
    result = &stream->run();
  } else {
    note("abi2 worker cancelled before hardware sensor=%u", sensor);
  }
  IOLockLock(gServeLock);
  gLiveStatus.cleanOff = !result || result->cleanOff;
  gLiveStatus.failedStep = result ? uint32_t(result->failedStep) : 0;
  gLiveStatus.guardFault = result && result->guardFault;
  gLiveStatus.smmuFault = result ? result->fault.fsr & iova::kFsrFaults : 0;
  gLiveStatus.aeSamples = result ? result->aeCount : 0;
  gLiveStatus.state = !result || result->ok ? kSm8750CameraStopped : kSm8750CameraFailed;
  if (!gLiveStatus.cleanOff || gLiveStatus.smmuFault) gHardwareUnsafe = true;
  note("abi2 live stopped sensor=%u state=%u clean=%u guard=%u smmu=%#x frames=%llu drops=%llu paced=%llu ae=%u failedStep=%d "
       "sof=%u bufdone=%u missed=%llu slotfull=%llu",
       sensor, gLiveStatus.state, gLiveStatus.cleanOff, gLiveStatus.guardFault, gLiveStatus.smmuFault,
       (unsigned long long)gLiveStatus.produced, (unsigned long long)gLiveStatus.dropped,
       (unsigned long long)gLiveStatus.paced, gLiveStatus.aeSamples, int(gLiveStatus.failedStep),
       result ? result->sof : 0u, result ? result->frames : 0u, (unsigned long long)gLiveMissed,
       (unsigned long long)gLiveSlotFull);
  IOBufferMemoryDescriptor *mem = gLiveMemory;
  gLiveMemory = nullptr;
  gLiveActive = false;
  IOLockWakeup(gServeLock, &gLiveStatus, false);
  IOLockUnlock(gServeLock);
  IOLockUnlock(gSequenceLock);
  mem->release();
}

// The camera thread waits for a client's live stream and runs it; everything is powered down between streams.
void Sm8750Camera::serve()
{
  IOLockLock(gServeLock);
  gServing = true;
  IOLockUnlock(gServeLock);
  stage(7, "ready for live streams (Sm8750CameraUserClient)");
  for (;;) {
    IOLockLock(gServeLock);
    while (!gLiveActive) IOLockSleep(gServeLock, &gLiveActive, THREAD_UNINT);
    const uint32_t sensor = gLiveSensor;
    const uint32_t antiBandingHz = gLiveAntiBandingHz;
    IOLockUnlock(gServeLock);
    serveLive(sensor, antiBandingHz);
  }
}

// Block new capture requests and signal live cancellation before waiting for the hardware sequence.
IOReturn Sm8750Camera::setPowerState(unsigned long state, IOService *)
{
  const bool off = state == sm8750power::kOff;
  if (gServeLock) {
    IOLockLock(gServeLock);
    gSuspended = off;
    if (off && gLiveActive) cancelLiveLocked();
    IOLockUnlock(gServeLock);
  }
  if (off && gSequenceLock) {
    IOLockLock(gSequenceLock);
    IOLockUnlock(gSequenceLock);
  }
  return sm8750power::kAckNow;
}
