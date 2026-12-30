// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro @ 2438556c77c90c22c7b76e57eb8b40c44b35f1af, package/NativeUfs/NativeUfs.cpp
// leozhang, 2026-11-18: video: dispose output surface references without stopping the task client
// SM8750 UFS: the store of the system disk on the macos partition. Hardware access is enabled by native-ufs-root=1.
#include <IOKit/IOService.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/crypto/sha2.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
/* Newer XNU keeps the kernel memory and map protection interfaces in these headers. */
#if __has_include(<vm/vm_kern_xnu.h>)
#include <vm/vm_kern_xnu.h>
#endif
#include <mach/mach_vm.h>
#include <sys/param.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <IOKit/IOBSD.h>
#include <sys/sysctl.h>
#include <sys/reboot.h>
#include <sys/mount.h>
#include <IOKit/IOMessage.h>
#include <sys/errno.h>

#include "../../common/block-io/DiskIdentity.h"
#include "../../common/privilege/CallerPrivilege.h"
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <stdarg.h>
#include <LogLine.h>
#include <BaldurUnitSeed.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <Sm8750PowerContract.h>   // UniXNU-piano: native-ufs-suspend=1 (RootPower.h)
#include "Baldur.h"
#include "BaldurSlotSwitch.h"
#include "UfsSleepClocks.h"
#include "RootDiagnostics.h"
#include "RootUnmap.h"
#include "TransferPoll.h"
#include "UfsAsyncQueue.h"
#include "UfsCpuQos.h"
#include "UfsReset.h"
#include "NativeUfsInternal.h"

extern "C" {
extern unsigned long gPhysBase, gPhysSize;
int sm8750_cpuidle_latency_hold (uint32_t max_exit_us);
void sm8750_cpuidle_latency_release (int handle);
void dcache_incoherent_io_flush64 (addr64_t pa, unsigned int count, unsigned int remaining, unsigned int *res);
void dcache_incoherent_io_store64 (addr64_t pa, unsigned int count, unsigned int remaining, unsigned int *res);
}

namespace nativeufs_internal {
UfsRootDiagnostics gRootDiagnostic;
bool gRootDiagnosticEnabled;
}
using namespace nativeufs_internal;

extern "C" {
volatile uint32_t native_ufs_probe_calls = 0;
volatile uint32_t native_ufs_matched = 0;
volatile uint32_t native_ufs_probe_requested = 0;
volatile uint32_t native_ufs_mapped = 0;
volatile uint32_t native_ufs_status = 0;
// Root start: 1 entered, 2 host up, 3 layout found; the last soft-failure reason (a static string), for the boot page.
volatile uint32_t native_ufs_root_step = 0;
const char *volatile native_ufs_root_failure = nullptr;
volatile uint32_t native_ufs_cap = 0;
volatile uint32_t native_ufs_version = 0;
volatile uint32_t native_ufs_hcs = 0;
volatile uint32_t native_ufs_hce = 0;
volatile uint32_t native_ufs_utrl_ready = 0;
volatile uint32_t native_ufs_uic_status = 0;
volatile uint32_t native_ufs_uic_result = 0;
}


namespace {
#include "RootTransportLayout.h"
}
OSDefineMetaClassAndStructors (NativeUfs, IOService)

static bool contains (const char *data, size_t length, const char *needle)
{
  size_t wanted = 0;
  while (needle[wanted]) {
    wanted++;
  }
  for (size_t at = 0; at + wanted <= length; at++) {
    size_t index = 0;
    while (index < wanted && data[at + index] == needle[index]) {
      index++;
    }
    if (index == wanted) {
      return true;
    }
  }
  return false;
}

IOService *NativeUfs::probe (IOService *provider, SInt32 *score)
{
  native_ufs_probe_calls = native_ufs_probe_calls + 1;
  if (OSDynamicCast (IOPlatformExpertDevice, provider)) {
    // Second personality (KernelConfigTables: IOMatchCategory NativeUfsRoot): attaches to the
    // root device, which starts before the platform expert publishes IOResources, so the
    // hardware probes run before the original AMFI (whose start panics without a PMGR).
    native_ufs_matched = 1;
    if (score) {
      *score = 500;
    }
    return this;
  }
  OSObject *property = provider->getProperty ("compatible");
  OSData *data = OSDynamicCast (OSData, property);
  OSString *string = OSDynamicCast (OSString, property);
  bool match = false;
  if (data) {
    const char *text = static_cast<const char *> (data->getBytesNoCopy ());
    match = text && contains (text, data->getLength (), "qcom,sm8750-ufshc");
  } else if (string) {
    const char *text = string->getCStringNoCopy ();
    match = text && contains (text, string->getLength (), "qcom,sm8750-ufshc");
  }
  if (!match) {
    return nullptr;
  }
  native_ufs_matched = 1;
  if (score) {
    *score = 1000;
  }
  return this;
}



namespace {

struct UfsHost {
  OSSharedPtr<IOMemoryMap> hcMap, smmuMap;
  uintptr_t hc;
  IOBufferMemoryDescriptor *dma;
  uint8_t *virt;
  uint64_t phys;
  uint32_t dmaBytes;
  IOLock *lock;   // the command slot pool's (RootCommands.h)
  bool ready;
  bool down = false;
  uintptr_t smmu = 0, cb = 0;
};
UfsHost gHost = { OSSharedPtr<IOMemoryMap> (), OSSharedPtr<IOMemoryMap> (), 0, nullptr, nullptr, 0, 0, nullptr, false };
// Command slots in use (1 to kSlots), for the log.
extern "C" volatile uint32_t native_ufs_slots = 0;

static IOReturn recordTransport (IOReturn result, uint32_t ocs)
{
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  gRootDiagnostic.ocs = ocs;
  if (result != kIOReturnSuccess && gRootDiagnosticEnabled) {
    // Read only the already mapped HC's status/registers used by this driver.
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
    gRootDiagnostic.doorbell = read32 (gHost.hc, 0x58);
    gRootDiagnostic.interrupt = read32 (gHost.hc, 0x20);
    gRootDiagnostic.list = uint64_t (read32 (gHost.hc, 0x50)) |
                          (uint64_t (read32 (gHost.hc, 0x54)) << 32);
    gRootDiagnostic.runStop = read32 (gHost.hc, 0x60);
    gRootDiagnostic.ahit = read32 (gHost.hc, 0x18);
    for (unsigned i = 0; i < 5; ++i) gRootDiagnostic.uic[i] = read32 (gHost.hc, 0x38 + 4 * i);
    if (gHost.smmu && gHost.cb) {
      gRootDiagnostic.gfsr = read32 (gHost.smmu, 0x48);
      gRootDiagnostic.gsyn = read32 (gHost.smmu, 0x54);
      gRootDiagnostic.fsr = read32 (gHost.cb, 0x58);
      gRootDiagnostic.fsyn = read32 (gHost.cb, 0x68);
      gRootDiagnostic.far = uint64_t (read32 (gHost.cb, 0x60)) |
                            (uint64_t (read32 (gHost.cb, 0x64)) << 32);
    }
  }
  return result;
}

static void cacheCivac (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// Device-owned cache lines must not be written back over DMA results. All
// callers use complete 64-byte lines from the dedicated page-aligned buffer.
static void cacheInvalidate (const void *start, size_t length)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  uintptr_t address = reinterpret_cast<uintptr_t> (start);
  for (uintptr_t end = address + length; address < end; address += 64) {
    __asm__ volatile ("dc ivac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void hostWrite (unsigned offset, uint32_t value)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gHost.hc, offset, value);
  __asm__ volatile ("dsb sy" ::: "memory");
}

#include "RootQueue.h"

// Completion interrupt, async engine, DMA cache, and CPU QoS hooks of RootCommands.h / RootPower.h; defined after them.
struct UfsSlot;
struct UfsPrd;
static uint64_t gDmaLimit = 0;
static bool hostInterruptMode (void);
static bool hostAsyncSubmit (const UfsSlot &slot, uint64_t deadline, UfsAsyncCallback cb, void *ctx);
static bool hostAsyncSubmitDirect (const UfsSlot &slot, uint64_t deadline);
static void hostAsyncWaitDirect (unsigned slotIndex, int *status, uint32_t *ocs, bool *live);
static void hostAsyncDisarmTimeout (void);
static bool hostAsyncDown (void);
static uint32_t hostOutstandingMask (void);
static uint64_t hostDmaAddress (const void *va);
static void hostDmaCleanPhys (const UfsPrd *prd, unsigned prds);
static void hostDmaCivacPhys (const UfsPrd *prd, unsigned prds);
static void hostDmaInvalPhys (const UfsPrd *prd, unsigned prds);
static void hostCpuQosBegin (void);
static void hostCpuQosEnd (void);
static void hostCpuQosQuiesce (void);
static void hostCpuQosResume (void);
static void hostAccountStoreOp (bool write, uint64_t t0);
// The error handler (after RootPower.h).
static bool hostAsyncRecovering (void);
static bool hostRecoverOwner (void);
static bool hostRecoverFault (const char *reason);
static bool hostRecoverRun (const char *reason);
static void hostRequeueLater (unsigned slotIndex);
static uint64_t hostMicros (uint64_t ticks)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds (ticks, &ns);
  return ns / 1000;
}
#include "RootCommands.h"

// UniXNU-piano: the power contract's UFS side (RootPower.h: native-ufs-suspend=1, native-ufs-ahit=MS) and its port.
static void hostPowerLog (const char *format, ...) __attribute__((format(printf, 1, 2)));
static void hostPowerLog (const char *format, ...)
{
  va_list ap;
  va_start (ap, format);
  baldur_log::vlogf ("NativeUfs: ", format, ap);
  va_end (ap);
}
// The root disk cannot come back: say so on the console first (the mailbox keeps it), then a panic rather than a system that hangs on
// its next file access.
static void hostPowerPanic (const char *text)
{
  baldur_log::logLine ("NativeUfs: ", text);
  IOSleep (200);
  panic ("NativeUfs: %s", text);
}
static bool hostPowerGateClocks (const char **why, uint32_t *gatedCount);
static bool hostPowerRestoreClocks (const char **why);
static bool hostPowerClocksUp (void);
#include "RootPower.h"

// ---- Completion interrupt and async queue --------------------------------------------------------------------------
// The controller's interrupt (GIC SPI 265, level high) with UTRCS and fatal error bits enabled (Linux ufshcd_intr /
// ufshcd_transfer_req_compl). Completions are reaped in primary IRQ context and callbacks delivered on a deferred
// thread_call; a fatal status or a missed deadline runs the error handler (hostRecoverRun) on its own thread_call.
extern "C" IOReturn armcpu_spi_attach (uint32_t, bool, void (*) (void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_set_enabled (uint32_t, bool);
constexpr uint32_t kUfsIrq = kUfsSpi + 32;
static volatile uint32_t gIrqCount = 0;
static bool gIrqMode = false;
extern "C" volatile uint64_t native_ufs_irq_sleeps = 0, native_ufs_irqs = 0;
extern "C" volatile uint32_t native_ufs_irq_mode = 0;

static IOSimpleLock *gIrqLock = nullptr;
static IOInterruptState gIrqSavedState = false;
static constexpr unsigned kDeliveryWorkers = 4;
static thread_call_t gDeliveryCalls[kDeliveryWorkers] = {};
static volatile uint32_t gDeliveryNext = 0;
static thread_call_t gTimeoutCall = nullptr;
static IOLock *gTimeoutLock = nullptr;
static thread_call_t gRecoverCall = nullptr;
static thread_call_t gRequeueCalls[kSlots] = {};   // a BUSY command's queue delay, per slot

// Per-slot direct primary-IRQ waiter state (zero thread_call hop for synchronous callers).
struct UfsDirectWait {
  volatile uint32_t done;
  int status;
  uint32_t ocs;
  bool live;
};
static UfsDirectWait gDirectWait[kSlots];

static UfsCpuQos gCpuQos;
static IOSimpleLock *gCpuQosLock = nullptr;
static thread_call_t gCpuQosCall = nullptr;

struct XnuCpuQosPort {
  uint64_t now () { return mach_absolute_time (); }
  uint64_t ticks (uint32_t us) {
    uint64_t abs = 0;
    clock_interval_to_absolutetime_interval (us, kMicrosecondScale, &abs);
    return abs;
  }
  int hold (uint32_t limitUs) { return sm8750_cpuidle_latency_hold (limitUs); }
  void release (int handle) { sm8750_cpuidle_latency_release (handle); }
  bool wanted () { return hostInterruptMode (); }
  void arm (uint64_t delayTicks) {
    if (gCpuQosCall) thread_call_enter_delayed (gCpuQosCall, mach_absolute_time () + delayTicks);
  }
  void cancel () {
    if (gCpuQosCall) thread_call_cancel (gCpuQosCall);
  }
  void lock () { IOSimpleLockLock (gCpuQosLock); }
  void unlock () { IOSimpleLockUnlock (gCpuQosLock); }
};
static XnuCpuQosPort gCpuQosPort;

static void hostCpuQosTimerFn (thread_call_param_t, thread_call_param_t)
{
  if (gCpuQosLock) ufsCpuQosTimer (gCpuQosPort, gCpuQos);
}
static void hostCpuQosBegin (void)
{
  if (gCpuQosLock) ufsCpuQosBegin (gCpuQosPort, gCpuQos);
}
static void hostCpuQosEnd (void)
{
  if (gCpuQosLock) ufsCpuQosEnd (gCpuQosPort, gCpuQos);
}
static void hostCpuQosQuiesce (void)
{
  if (gCpuQosLock) ufsCpuQosQuiesce (gCpuQosPort, gCpuQos);
}
static void hostCpuQosResume (void)
{
  if (gCpuQosLock) ufsCpuQosResume (gCpuQosPort, gCpuQos);
}

struct XnuUfsMmio {
  uint32_t read32 (unsigned offset) {
    const uint32_t v = ::read32 (gHost.hc, offset);
    // Match Linux arm64 readl() / __iormb() (arch/arm64/include/asm/io.h):
    // order subsequent Normal-NC UTRD OCS loads after Device-memory MMIO reads (UTRLDBR 0x58).
    __asm__ volatile ("dmb oshld" ::: "memory");
    return v;
  }
  void write32 (unsigned offset, uint32_t value) {
    __asm__ volatile ("dsb sy" ::: "memory");
    ::write32 (gHost.hc, offset, value);
    __asm__ volatile ("dsb sy" ::: "memory");
  }
};
static XnuUfsMmio gUfsMmio;
static UfsSdbQueue<XnuUfsMmio> gUfsQueue = { gUfsMmio };

struct XnuUfsAsyncPort {
  void lockIrq () { gIrqSavedState = IOSimpleLockLockDisableInterrupt (gIrqLock); }
  void unlockIrq () {
    const IOInterruptState s = gIrqSavedState;
    IOSimpleLockUnlockEnableInterrupt (gIrqLock, s);
  }
  uint64_t now () { return mach_absolute_time (); }
  uint32_t readOcs (unsigned slotIndex) {
    const UfsSlot &slot = gSlotGeom[slotIndex];
    if (!gListUncached) {
      cacheInvalidate (reinterpret_cast<const uint8_t *> (reinterpret_cast<uintptr_t> (slot.utrd) & ~uintptr_t (63)), 64);
    } else {
      __asm__ volatile ("dsb oshld" ::: "memory");
    }
    return *reinterpret_cast<volatile uint32_t *> (slot.utrd + 8) & 0xff;
  }
  void wakeDirect (unsigned slotIndex, int status, uint32_t ocs, bool live) {
    UfsDirectWait &w = gDirectWait[slotIndex];
    w.status = status;
    w.ocs = ocs;
    w.live = live;
    __atomic_store_n (&w.done, 1U, __ATOMIC_SEQ_CST);
    thread_wakeup_prim (reinterpret_cast<event_t> (&w), TRUE, THREAD_AWAKENED);
  }
  void scheduleDelivery (unsigned count) {
    if (!count) return;
    const unsigned n = count < kDeliveryWorkers ? count : kDeliveryWorkers;
    const uint32_t base = __atomic_fetch_add (&gDeliveryNext, n, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < n; ++i) {
      thread_call_t call = gDeliveryCalls[(base + i) % kDeliveryWorkers];
      if (call) thread_call_enter (call);
    }
  }
  void armTimeout (uint64_t deadline) {
    if (gTimeoutCall) thread_call_enter_delayed (gTimeoutCall, deadline);
  }
  void cancelTimeout () {
    if (gTimeoutCall) thread_call_cancel (gTimeoutCall);
  }
  void lockTimeout () { IOLockLock (gTimeoutLock); }
  void unlockTimeout () { IOLockUnlock (gTimeoutLock); }
  void scheduleRecovery () { if (gRecoverCall) thread_call_enter (gRecoverCall); }
  void prepareRequeue (unsigned slotIndex) { hostPrepareRequeue (slotIndex); }
};
static XnuUfsAsyncPort gUfsAsyncPort;
static UfsAsyncEngine<UfsSdbQueue<XnuUfsMmio>, XnuUfsAsyncPort> gAsyncEngine (gUfsQueue, gUfsAsyncPort);

static bool hostInterruptMode (void) { return gIrqMode && !hostRecoverOwner (); }
static bool hostAsyncSubmit (const UfsSlot &slot, uint64_t deadline, UfsAsyncCallback cb, void *ctx)
{
  return gAsyncEngine.submit (slot.index, slot.entry, deadline, cb, ctx);
}
static bool hostAsyncSubmitDirect (const UfsSlot &slot, uint64_t deadline)
{
  UfsDirectWait &w = gDirectWait[slot.index];
  w.status = kUfsAsyncIoError;
  w.ocs = kUfsOcsInvalid;
  w.live = false;
  __atomic_store_n (&w.done, 0U, __ATOMIC_SEQ_CST);
  return gAsyncEngine.submitDirect (slot.index, slot.entry, deadline);
}
static void hostAsyncWaitDirect (unsigned slotIndex, int *status, uint32_t *ocs, bool *live)
{
  UfsDirectWait &w = gDirectWait[slotIndex];
  while (!__atomic_load_n (&w.done, __ATOMIC_ACQUIRE)) {
    assert_wait (reinterpret_cast<event_t> (&w), THREAD_UNINT);
    if (__atomic_load_n (&w.done, __ATOMIC_ACQUIRE)) {
      clear_wait (current_thread (), THREAD_AWAKENED);
      break;
    }
    __atomic_fetch_add (&native_ufs_irq_sleeps, 1, __ATOMIC_RELAXED);
    thread_block (THREAD_CONTINUE_NULL);
  }
  *status = w.status;
  *ocs = w.ocs;
  *live = w.live;
}
static void hostAsyncDisarmTimeout (void) { if (gIrqLock && gTimeoutLock) gAsyncEngine.disarmTimeout (); }
static bool hostAsyncDown (void) { return gAsyncEngine.isDown (); }
static uint32_t hostOutstandingMask (void)
{
  return gAsyncEngine.outstandingMask () | __atomic_load_n (&gPolledOutstanding, __ATOMIC_ACQUIRE);
}

static void hostDeliverCompletions (thread_call_param_t, thread_call_param_t)
{
  gAsyncEngine.drainCompletions ();
}

static void hostTimeoutWatchdog (thread_call_param_t, thread_call_param_t)
{
  gAsyncEngine.checkTimeouts (mach_absolute_time ());
}

// ---- The error handler (Linux ufshcd_err_handler; UfsReset.h has the reset) ---------------------------------------------
static thread_t gRecoverOwner = nullptr;
static ufs_reset::Snapshot gLinkSnapshot;
extern "C" volatile uint64_t native_ufs_recoveries = 0, native_ufs_recover_failures = 0;
static bool hostAsyncRecovering (void) { return gAsyncEngine.isRecovering (); }
static bool hostRecoverOwner (void) { return gRecoverOwner && gRecoverOwner == current_thread (); }

struct XnuResetPort {
  UfsSlot slot;
  uint32_t read32 (unsigned offset) { return ::read32 (gHost.hc, offset); }
  void write32 (unsigned offset, uint32_t value) { hostWrite (offset, value); }
  void delayUs (unsigned us) { IODelay (us); }
  void sleepMs (unsigned ms) { IOSleep (ms); }
  bool waitRegister (unsigned offset, uint32_t mask, uint32_t value, unsigned ms) { return hostWaitRegister (offset, mask, value, ms); }
  // One UIC command: UCCS with a zero result, then `follow` (UPMS for a power mode change) with HCS.UPMCRS = PWR_LOCAL. 500 ms each:
  // Linux UIC_CMD_TIMEOUT_DEFAULT.
  bool uic (uint32_t command, uint32_t arg1, uint32_t arg3, uint32_t *value, uint32_t follow, const char **why)
  {
    if (!hostWaitRegister (0x30, 8, 8, 500)) { *why = "UIC not ready"; return false; }
    hostWrite (0x20, ufs_reset::kIsUccs | follow);
    hostWrite (0x94, arg1);
    hostWrite (0x98, 0);
    hostWrite (0x9c, arg3);
    hostWrite (0x90, command);
    bool done = hostWaitRegister (0x20, ufs_reset::kIsUccs, ufs_reset::kIsUccs, 500);
    const uint32_t result = ::read32 (gHost.hc, 0x98) & 0xff;
    if (done && !result && follow && !(::read32 (gHost.hc, 0x20) & kUfsFatalStatus)) done = hostWaitRegister (0x20, follow, follow, 500);
    const uint32_t is = ::read32 (gHost.hc, 0x20);
    if (value) *value = ::read32 (gHost.hc, 0x9c);
    hostWrite (0x20, ufs_reset::kIsUccs | follow);
    if (!done) { *why = "UIC command timed out"; return false; }
    if (result) { *why = "UIC command refused"; return false; }
    if (is & kUfsFatalStatus) { *why = "fatal status during a UIC command"; return false; }
    if (follow && ((::read32 (gHost.hc, 0x30) >> 8) & 7) != 1) { *why = "power mode change not PWR_LOCAL"; return false; }
    return true;
  }
  bool startQueue (const char **why) { return hostStartQueue (why); }
  bool nop (uint32_t timeoutUs) { return hostNopOn (slot, timeoutUs) == kIOReturnSuccess; }
  bool query (uint8_t opcode, uint8_t idn, uint32_t *value) { return hostQueryOn (slot, opcode, idn, value) == kIOReturnSuccess; }
  // The bring-up's timeout for these (START STOP UNIT).
  int scsi (uint8_t lun, const uint8_t *cdb, unsigned length, uint32_t *status)
  {
    const IOReturn r = hostScsiDir (slot, lun, cdb, length, 0, 0, 500000, status);
    return r == kIOReturnSuccess ? 0 : *status != 0xffff ? 1 : -1;
  }
  void failed (unsigned attempt, const char *step, const char *why)
  {
    hostPowerLog ("recover: host reset attempt %u of %u FAILED at %s: %s (IS %08x HCS %08x HCE %08x)", attempt, ufs_reset::kHostResets,
                  step, why, ::read32 (gHost.hc, 0x20), ::read32 (gHost.hc, 0x30), ::read32 (gHost.hc, 0x34));
  }
};

// Run by the thread that started the recovery (the engine's thread call, hostRecoverFault, the wake). Under gHost.lock throughout:
// one UIC command at a time, and a system sleep's link steps wait for it.
static bool hostRecoverRun (const char *reason)
{
  const uint64_t t0 = mach_absolute_time ();
  IOLockLock (gHost.lock);
  if (!hostPowerClocksUp ()) {
    // The controller went to sleep first: its clocks are off, so the wake runs this (hostResume).
    IOLockUnlock (gHost.lock);
    hostPowerLog ("recover: %s: the controller sleeps; the wake resets it", reason);
    return false;
  }
  const uint32_t is = read32 (gHost.hc, 0x20), hcs = read32 (gHost.hc, 0x30), db = read32 (gHost.hc, 0x58);
  uint32_t uec[5];
  for (unsigned i = 0; i < 5; ++i) uec[i] = read32 (gHost.hc, 0x38 + 4 * i);   // read clears them
  gRecoverOwner = current_thread ();
  const UfsSlot slot = hostRecoverySlot ();
  // With a single slot, its held command is saved around the handler's own commands.
  alignas (64) static uint8_t saved[32 + kUcdStride];
  if (gSlotPool.count == 1) { memcpy (saved, slot.utrd, 32); memcpy (saved + 32, slot.ucd, kUcdStride); }
  XnuResetPort port { slot };
  const char *step = "", *why = "";
  bool stopped = false;
  unsigned attempts = 0;
  const bool ok = ufs_reset::resetAndRestore (port, gLinkSnapshot, &step, &why, &stopped, &attempts);
  if (ok && gPower.ahitRuntime) hostWrite (0x18, gPower.ahitRuntime);
  if (gSlotPool.count == 1) {
    memcpy (slot.utrd, saved, 32);
    memcpy (slot.ucd, saved + 32, kUcdStride);
    if (!gListUncached) cacheCivac (slot.utrd, 32);
    cacheCivac (slot.ucd, kUcdStride);
  }
  gRecoverOwner = nullptr;
  IOLockUnlock (gHost.lock);
  if (!ok) {
    gHost.down = true;
    gHost.ready = false;
  }
  const unsigned rung = gAsyncEngine.finishRecovery (ok, stopped);
  __atomic_fetch_add (ok ? &native_ufs_recoveries : &native_ufs_recover_failures, 1, __ATOMIC_RELAXED);
  if (ok)
    hostPowerLog ("recover: %s (IS %08x HCS %08x DB %08x UIC errors %08x/%08x/%08x/%08x/%08x): host reset in %u attempt(s), %llu us; "
                  "%u commands rung again (%llu timeouts, %llu fatal so far)", reason, is, hcs, db, uec[0], uec[1], uec[2], uec[3], uec[4],
                  attempts, (unsigned long long) hostMicros (mach_absolute_time () - t0), rung,
                  (unsigned long long) gAsyncEngine.timeouts, (unsigned long long) gAsyncEngine.fatalCount);
  else
    hostPowerLog ("recover: %s (IS %08x HCS %08x DB %08x UIC errors %08x/%08x/%08x/%08x/%08x): NOT recovered after %u host resets "
                  "(%s: %s); the controller %s; every held command failed, the transport is down", reason, is, hcs, db, uec[0],
                  uec[1], uec[2], uec[3], uec[4], attempts, step, why, stopped ? "is stopped" : "did not stop");
  return ok;
}

static void hostRecoverCall (thread_call_param_t, thread_call_param_t)
{
  hostRecoverRun ("a fatal status or a command timeout");
}

// A fault found in thread context: this thread runs the recovery. With one already running, false only when the transport is down:
// the caller's next command is held by the engine until that recovery ends.
static bool hostRecoverFault (const char *reason)
{
  if (gAsyncEngine.startRecovery ()) return hostRecoverRun (reason);
  return !gHost.down && !gAsyncEngine.isDown ();
}

static void hostRequeueCall (thread_call_param_t slot, thread_call_param_t)
{
  hostStoreAsyncRetry (&gAsyncStoreReqs[reinterpret_cast<uintptr_t> (slot)]);
}
static void hostRequeueLater (unsigned slotIndex)
{
  uint64_t deadline = 0;
  clock_interval_to_deadline (kUfsQueueDelayMs, kMillisecondScale, &deadline);
  thread_call_enter_delayed (gRequeueCalls[slotIndex], deadline);
}

// native-ufs-perf=1: the link as the boot firmware left it, once after the bring-up.
static bool gPerf = false;

// UFSHCI UTRIACR (0x4C) interrupt aggregation: batches UTRCS interrupts under load.
static constexpr uint32_t kUfsRegUtriacr     = 0x4Cu;
static constexpr uint32_t kUtriacrEnable     = 1u << 31;
static constexpr uint32_t kUtriacrParamWrite = 1u << 24;
static constexpr uint32_t kUtriacrCtrTmrRst  = 1u << 16;
static bool gUfsIacrEnabled = false;

static void hostProgramIacr (void)
{
  uint32_t en = 1u, cnt = 8u, to = 3u; // default: 8 completions or 120 us (3 * 40 us)
  (void)PE_parse_boot_argn ("native-ufs-iacr", &en, sizeof (en));
  if (!en) {
    gUfsIacrEnabled = false;
    hostWrite (kUfsRegUtriacr, 0u);
    return;
  }
  (void)PE_parse_boot_argn ("native-ufs-iacr-cnt", &cnt, sizeof (cnt));
  (void)PE_parse_boot_argn ("native-ufs-iacr-to", &to, sizeof (to));
  if (cnt < 1u) cnt = 1u; else if (cnt > 31u) cnt = 31u;
  if (to < 1u) to = 1u; else if (to > 255u) to = 255u;
  const uint32_t val = kUtriacrEnable | kUtriacrParamWrite | ((cnt & 0x1Fu) << 8) | (to & 0xFFu);
  hostWrite (kUfsRegUtriacr, val);
  gUfsIacrEnabled = true;
  IOLog ("NativeUfs: UTRIACR enabled (cnt=%u, timeout=%u*%uus=%uus, reg=0x%08x)\n",
         cnt, to, 40u, to * 40u, val);
}

static void hostInterrupt (void *)
{
  __atomic_add_fetch (&gIrqCount, 1, __ATOMIC_RELEASE);
  __atomic_fetch_add (&native_ufs_irqs, 1, __ATOMIC_RELAXED);
  gAsyncEngine.handleInterrupt ();
  if (gUfsIacrEnabled) {
    hostWrite (kUfsRegUtriacr, kUtriacrEnable | kUtriacrCtrTmrRst);
  }
}

// Zero copy (RootCommands.h): a kernel page's physical address, if the storage stream can reach it (gDmaLimit, from the SMMU's
// bypass width and the controller's 64-bit addressing, set at bring-up; 0 until then, so no zero copy).
static uint64_t hostDmaAddress (const void *va)
{
  const uint64_t address = ml_vtophys (reinterpret_cast<vm_offset_t> (va));
  return address && address < gDmaLimit && gDmaLimit - address >= 4096 ? address : 0;
}
// Direction-appropriate cache maintenance over physical PRD ranges: translates DRAM pages via the
// kernel physical aperture (per 4 KiB page, never crossing a ptov_table boundary) with one final dsb sy,
// falling back to dcache_incoherent_io_{store,flush}64 for addresses outside [gPhysBase, gPhysBase + gPhysSize).
enum : unsigned { kDmaCacheClean = 0, kDmaCacheCivac = 1, kDmaCacheInval = 2 };
static void hostDmaCachePhys (const UfsPrd *prd, unsigned prds, unsigned op)
{
  const uint64_t physBase = static_cast<uint64_t> (gPhysBase);
  const uint64_t physSize = static_cast<uint64_t> (gPhysSize);
  if (op == kDmaCacheInval) __asm__ volatile ("dsb sy" ::: "memory");
  for (unsigned i = 0; i < prds; ++i) {
    const uint64_t basePa = prd[i].addr;
    const uint32_t len = prd[i].bytes;
    if (physSize && basePa >= physBase && len <= physSize && basePa - physBase <= physSize - len) {
      for (uint32_t off = 0; off < len; off += 4096) {
        const vm_offset_t va = ml_static_ptovirt (static_cast<vm_offset_t> (basePa + off));
        const uint32_t step = (len - off < 4096U) ? (len - off) : 4096U;
        uintptr_t addr = static_cast<uintptr_t> (va) & ~uintptr_t (63);
        const uintptr_t end = static_cast<uintptr_t> (va) + step;
        if (op == kDmaCacheClean) {
          for (; addr < end; addr += 64) __asm__ volatile ("dc cvac, %0" :: "r" (addr) : "memory");
        } else if (op == kDmaCacheCivac) {
          for (; addr < end; addr += 64) __asm__ volatile ("dc civac, %0" :: "r" (addr) : "memory");
        } else {
          for (; addr < end; addr += 64) __asm__ volatile ("dc ivac, %0" :: "r" (addr) : "memory");
        }
      }
    } else {
      unsigned int result = 0;
      if (op == kDmaCacheClean) dcache_incoherent_io_store64 (basePa, len, 0, &result);
      else dcache_incoherent_io_flush64 (basePa, len, 0, &result);
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}
static void hostDmaCleanPhys (const UfsPrd *prd, unsigned prds) { hostDmaCachePhys (prd, prds, kDmaCacheClean); }
static void hostDmaCivacPhys (const UfsPrd *prd, unsigned prds) { hostDmaCachePhys (prd, prds, kDmaCacheCivac); }
static void hostDmaInvalPhys (const UfsPrd *prd, unsigned prds) { hostDmaCachePhys (prd, prds, kDmaCacheInval); }
extern "C" void native_ufs_set_zero_copy (int on) { gZeroCopy = on != 0; }

static void hostEnableInterrupt (void)
{
  if (gIrqMode) return;
  if (!gIrqLock) gIrqLock = IOSimpleLockAlloc ();
  if (!gCpuQosLock) gCpuQosLock = IOSimpleLockAlloc ();
  if (!gCpuQosCall) gCpuQosCall = thread_call_allocate_with_priority (hostCpuQosTimerFn, nullptr, THREAD_CALL_PRIORITY_KERNEL);
  for (unsigned i = 0; i < kDeliveryWorkers; ++i) {
    if (!gDeliveryCalls[i]) {
      gDeliveryCalls[i] = thread_call_allocate_with_priority (hostDeliverCompletions, nullptr, THREAD_CALL_PRIORITY_KERNEL);
    }
  }
  if (!gTimeoutCall) gTimeoutCall = thread_call_allocate_with_priority (hostTimeoutWatchdog, nullptr, THREAD_CALL_PRIORITY_KERNEL);
  if (!gTimeoutLock) gTimeoutLock = IOLockAlloc ();
  if (!gRecoverCall) gRecoverCall = thread_call_allocate_with_priority (hostRecoverCall, nullptr, THREAD_CALL_PRIORITY_KERNEL);
  for (uintptr_t i = 0; i < kSlots; ++i)
    if (!gRequeueCalls[i])
      gRequeueCalls[i] = thread_call_allocate_with_priority (hostRequeueCall, reinterpret_cast<thread_call_param_t> (i),
                                                             THREAD_CALL_PRIORITY_KERNEL);
  if (!gIrqLock || !gTimeoutLock || !gCpuQosLock || !gCpuQosCall || !gTimeoutCall || !gRecoverCall) return;
  for (unsigned i = 0; i < kSlots; ++i) {
    if (!gRequeueCalls[i]) return;
  }
  for (unsigned i = 0; i < kDeliveryWorkers; ++i) {
    if (!gDeliveryCalls[i]) return;
  }
  gAsyncEngine.reset (gSlotPool.count);
  uint32_t readback = 0;
  uint64_t router = 0;
  if (armcpu_spi_attach (kUfsIrq, false, hostInterrupt, nullptr, &readback, &router) != kIOReturnSuccess) return;
  hostWrite (0x20, kUfsIrqUtrcs);
  hostProgramIacr ();
  gUfsQueue.enableInterrupts ();
  if (armcpu_spi_set_enabled (kUfsIrq, true) != kIOReturnSuccess) {
    gUfsQueue.maskInterrupts ();
    return;
  }
  gIrqMode = true;
  native_ufs_irq_mode = 1;
  IOLog ("NativeUfs: interrupt mode enabled (INTID %u, IE %08x, %u data slots + 1 recovery slot, %u delivery workers, cpu qos %u us)\n",
         kUfsIrq, kUfsIrqEnableMask, gSlotPool.poolCount (), kDeliveryWorkers, kUfsCpuQosLimitUs);
}

// The request list on a write-combined page of its own (RootTransportLayout.h): every entry serves a slot, and region A's slots use
// entries 0..n-1. With 32 entries and region A's 16 slots, region B adds slots 16..31. Any refusal (allocation, address beyond the
// stream's bypass width or 32 bits without 64-bit addressing, mapping) keeps region A's list and entries 0, 2, ...
static OSSharedPtr<IOMemoryMap> gListMap;
static IOBufferMemoryDescriptor *gListDma, *gRegionB;
extern "C" volatile uint32_t native_ufs_list_mode = 0;   // 0 list in region A (entry 2s), 1 own write-combined page, 2 also region B
static bool hostReachable (uint64_t phys, uint64_t bytes, bool wide)
{
  if (!wide && phys + bytes > 0x100000000ULL) return false;
  if (!gHost.smmu) return false;
  const uint32_t idr2 = read32 (gHost.smmu, 0x28);
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
    if (!bits || phys >= (1ULL << bits) || bytes > (1ULL << bits) - phys) return false;
  }
  return true;
}
static IOBufferMemoryDescriptor *hostContiguous (uint32_t bytes, IOOptionBits cache, bool wide, uint8_t **virt, uint64_t *phys)
{
  IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
    kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
    static_cast<IOOptionBits> (kIOMemoryMapperNone) | cache, bytes, 4096);
  if (!dma) return nullptr;
  IOByteCount contiguous = 0;
  *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
  *phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
  if (!*virt || !*phys || (*phys & 4095) || contiguous < bytes || !hostReachable (*phys, bytes, wide)) {
    dma->release ();
    return nullptr;
  }
  bzero (*virt, bytes);
  cacheCivac (*virt, bytes);
  return dma;
}
static void hostSlotsUpgrade (unsigned regionSlots, unsigned entries, bool wide)
{
  if (gListDma || regionSlots < 2 || entries < regionSlots) return;
  uint8_t *cached = nullptr; uint64_t listPhys = 0;
  IOBufferMemoryDescriptor *list = hostContiguous (4096, kIOMapWriteCombineCache, wide, &cached, &listPhys);
  if (!list) return;
  OSSharedPtr<IOMemoryMap> map (list->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
  uint8_t *listVirt = map ? reinterpret_cast<uint8_t *> (map->getVirtualAddress ()) : nullptr;
  if (!listVirt) { list->release (); return; }
  for (unsigned i = 0; i < 4096; ++i) listVirt[i] = 0;
  __asm__ volatile ("dsb sy" ::: "memory");
  gListDma = list; gListMap = map; gUtrlPhys = listPhys;
  for (unsigned e = 0; e < 32; ++e) gEntrySlot[e] = -1;
  for (unsigned s = 0; s < regionSlots; ++s)
    hostSlotGeometry (s, listVirt + 32 * s, s, gHost.virt + ufsSlotUcdOffset (s), gHost.phys + ufsSlotUcdOffset (s),
                      gHost.virt + ufsSlotDataOffset (s), gHost.phys + ufsSlotDataOffset (s));
  gListUncached = true;
  unsigned total = regionSlots;
  native_ufs_list_mode = 1;
  uint8_t *b = nullptr; uint64_t bPhys = 0;
  if (regionSlots == kRegionSlots && entries >= kSlots && (gRegionB = hostContiguous (kRegionBBytes, 0, wide, &b, &bPhys))) {
    for (unsigned k = 0; k < kRegionSlots; ++k)
      hostSlotGeometry (kRegionSlots + k, listVirt + 32 * (kRegionSlots + k), kRegionSlots + k, b + k * kUcdStride,
                        bPhys + k * kUcdStride, b + kRegionBDataOffset + k * kDataMax, bPhys + kRegionBDataOffset + k * kDataMax);
    total = kSlots;
    native_ufs_list_mode = 2;
  }
  hostSlotsInit (total, gHost.lock);
  native_ufs_slots = gSlotPool.count;
}

// Bring the live controller up for reading: map, SMMU pass-through for the UFS stream, take over
// the request list, wake the device from UFS-PowerDown and wait for LUN 0 to be ready.
// `why` receives a short reason on failure.
static bool ufsBusClocksOn (unsigned gdsc, unsigned axi, unsigned ahb, unsigned aggre)
{
  auto on = [](unsigned v) { return (v & 3) && (!(v & 0x80000000U) || (v & 2)); };
  return (gdsc & 0x80000000U) && on (axi) && on (ahb) && on (aggre);
}

static bool hostBringUp (const char **why)
{
  if (gHost.down) {
    *why = "transport down";
    return false;
  }
  if (gHost.ready) {
    return true;
  }
  if (!gSlotPrds) {
    *why = "slot PRDT allocation";
    return false;
  }
  // UniXNU-piano: never touch the controller with its power domain or bus clocks off (a stalled bus access hangs the CPU).
  {
    rootStage ("GCC power and clocks");
    OSSharedPtr<IOMemoryMap> gccMap;
    uintptr_t gcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gccMap);
    if (!gcc) {
      *why = "GCC map";
      return false;
    }
    uint32_t gdsc = read32 (gcc, GCC_UFS_PHY_GDSCR - 0x77000), axi = read32 (gcc, GCC_UFS_PHY_AXI_ENABLE - 0x77000);
    uint32_t ahb = read32 (gcc, GCC_UFS_PHY_AHB_ENABLE - 0x77000), aggre = read32 (gcc, GCC_AGGRE_UFS_PHY_AXI_ENABLE - 0x77000);
    IOLog ("NativeUfs: GCC gdsc=%08x axi=%08x ahb=%08x aggre=%08x\n", gdsc, axi, ahb, aggre);
    if (!ufsBusClocksOn (gdsc, axi, ahb, aggre)) {
      *why = "UFS power/clocks off after the firmware; cold initialization required";
      return false;
    }
  }
  rootStage ("controller map");
  gHost.hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, gHost.hcMap);
  if (!gHost.hc) {
    *why = "controller map";
    return false;
  }
  IOLog ("NativeUfs: HC cap=%08x ver=%08x hcs=%08x hce=%08x is=%08x\n", read32 (gHost.hc, 0x00), read32 (gHost.hc, 0x08),
         read32 (gHost.hc, 0x30), read32 (gHost.hc, 0x34), read32 (gHost.hc, 0x20));
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.cap = read32 (gHost.hc, 0x00);
    gRootDiagnostic.version = read32 (gHost.hc, 0x08);
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
  }
  rootStage ("DMA allocation");
  // All kSlots command slots when the region is physically contiguous and addressable, else slot 0's original layout alone. The
  // request list must also have entries for them (CAP.NUTRS, entries 0, 2, ...).
  const bool wide = read32 (gHost.hc, 0) & 0x01000000;
  const unsigned entries = (read32 (gHost.hc, 0) & 0x1f) + 1;
  unsigned slots = (entries + 1) / 2 < kRegionSlots ? (entries + 1) / 2 : kRegionSlots;
  gHost.lock = IOLockAlloc ();
  // Smaller regions keep the same layout for their first slots: 16, then 8, then 1.
  const uint32_t sizes[3] = { uint32_t (kDmaBytes), uint32_t (kDmaBytesEightSlots), uint32_t (kDmaBytesOneSlot) };
  const unsigned counts[3] = { kRegionSlots, 8, 1 };
  for (unsigned attempt = 0; attempt < 3 && !gHost.virt; ++attempt) {
    const uint32_t bytes = sizes[attempt];
    if (counts[attempt] > slots && counts[attempt] > 1) continue;
    IOLog ("NativeUfs: DMA attempt %u: %u bytes (slots %u, wide %d)\n", attempt, bytes, slots, wide);
    IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions (
      kernel_task, static_cast<IOOptionBits> (kIODirectionInOut) | static_cast<IOOptionBits> (kIOMemoryPhysicallyContiguous) |
      static_cast<IOOptionBits> (kIOMemoryMapperNone),
      bytes, 4096);
    if (!dma) continue;
    uint8_t *virt = static_cast<uint8_t *> (dma->getBytesNoCopy ());
    IOByteCount contiguous = 0;
    uint64_t phys = dma->getPhysicalSegment (0, &contiguous, kIOMemoryMapperNone);
    IOLog ("NativeUfs: DMA virt=%p phys=%llx contiguous=%llx\n", virt, (unsigned long long) phys, (unsigned long long) contiguous);
    gRootDiagnostic.dma = phys;
    gRootDiagnostic.contiguous = contiguous;
    if (!virt || !phys || (phys & 4095) || contiguous < bytes || (!wide && phys + bytes > 0x100000000ULL)) {
      dma->release ();
      continue;
    }
    gHost.dma = dma; gHost.virt = virt; gHost.phys = phys; gHost.dmaBytes = bytes;
  }
  if (!gHost.virt || !gHost.lock) {
    *why = !gHost.lock ? "dma buffer" : "DMA address/contiguity";
    return false;
  }
  const unsigned regionSlots = gHost.dmaBytes == kDmaBytes ? slots : gHost.dmaBytes == kDmaBytesEightSlots ? (slots < 8 ? slots : 8) : 1;
  IOLog ("NativeUfs: DMA region %u bytes, %u slots\n", gHost.dmaBytes, regionSlots);
  hostSlotGeometryRegionA (regionSlots);
  hostSlotsInit (regionSlots, gHost.lock);
  native_ufs_slots = gSlotPool.count;
  IOLog ("NativeUfs: slots initialised (%u)\n", gSlotPool.count);
  bzero (gHost.virt, gHost.dmaBytes);
  IOLog ("NativeUfs: DMA region cleared\n");
  cacheCivac (gHost.virt, gHost.dmaBytes);
  IOLog ("NativeUfs: DMA region cleaned to PoC\n");
  uint32_t report[3] = { 0, 0, 0 };
  rootStage ("SMMU and request list");
  if (!hostStopQueue (why)) return false;
  configureStorageStream (kUfsStream, gHost.smmuMap, report, gHost.phys, gHost.dmaBytes);
  gHost.smmu = gHost.smmuMap->getVirtualAddress ();
  uint32_t idr1 = read32 (gHost.smmu, 0x24);
  gHost.cb = gHost.smmu + ((1U << (((idr1 >> 28) & 7) + 1)) + (report[0] >> 16)) * 4096;
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.gfsrBefore = read32 (gHost.smmu, 0x48);
    gRootDiagnostic.fsrBefore = read32 (gHost.cb, 0x58);
    gRootDiagnostic.smmuId2 = read32 (gHost.smmu, 0x28);
    gRootDiagnostic.cba2r = read32 (gHost.smmu, 0x1800 + 4 * (report[0] >> 16));
  }
  {
    uint64_t limit = wide ? ~0ULL : 0x100000000ULL;
    const uint32_t idr2 = gHost.smmu ? read32 (gHost.smmu, 0x28) : 0;
    for (unsigned shift = 0; shift <= 8; shift += 4) {
      const unsigned bits = ufsSmmuAddressBits ((idr2 >> shift) & 15);
      const uint64_t width = bits ? (bits >= 64 ? ~0ULL : 1ULL << bits) : 0;
      if (width < limit) limit = width;
    }
    gDmaLimit = limit;
  }
  hostSlotsUpgrade (regionSlots, entries, wide);
  if (!hostStartQueue (why)) return false;
  rootStage ("NOP OUT");
  // NOP OUT proves the transport before touching the SCSI layer.
  if (hostNop () != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "NOP OUT";
    return false;
  }
  uint32_t power = 0;
  rootStage ("power mode query");
  if (hostQueryRead (0x03, 0x02, &power) != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "power mode query";
    return false;
  }
  gRootDiagnostic.power = power;
  if ((power & 0xff) != 0x11) {
    rootStage ("device wake");
    // START STOP UNIT, power condition ACTIVE, to the UFS Device well-known LU (as Linux resumes).
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0xd0, ssu, 6, false, 0, 500000, &scsi) != kIOReturnSuccess) {
      gHost.ready = false;
      *why = "wake (START STOP UNIT)";
      return false;
    }
    IOSleep (50);
  }
  rootStage ("LUN ready");
  for (unsigned attempt = 0; attempt < 20; attempt++) {
    uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {
      gHost.ready = true;
      // What a host reset restores (UfsReset.h): taken with the link as the boot firmware left it and AHIT 0 (hostWakeLink).
      XnuResetPort port { ufsSlot (0) };
      gLinkSnapshot = ufs_reset::take (port);
      IOLog ("NativeUfs: link snapshot for the error handler: %u of %u local and %u of %u device attributes\n",
             unsigned (__builtin_popcount (gLinkSnapshot.localOk)), ufs_reset::kLocals, unsigned (__builtin_popcount (gLinkSnapshot.peerOk)),
             ufs_reset::kPeers);
      hostEnableInterrupt ();
      // UniXNU-piano: native-ufs-ahit=MS, the runtime auto-hibernate timer (RootPower.h); without it AHIT stays 0 as hostWakeLink left it.
      uint32_t ahitMs = 0;
      if (PE_parse_boot_argn ("native-ufs-ahit", &ahitMs, sizeof (ahitMs))) hostAutoHibernateStart (ahitMs);
      return true;
    }
    if (gHost.down) break;
    IOSleep (10);
  }
  gHost.ready = false;
  *why = "LUN 0 not ready";
  return false;
}
}

namespace {
#include "RootLayout.h"

}

namespace {
static void hostAccountStoreOp (bool write, uint64_t t0)
{
  storeAccount (write ? &native_ufs_store_wr_ops : &native_ufs_store_rd_ops,
                write ? &native_ufs_store_wr_ticks : &native_ufs_store_rd_ticks, t0);
}
}

namespace nativeufs_internal {
bool hostIsReady () { return gHost.ready; }
bool hostIsDown () { return gHost.down; }
bool hostIsTransportBlocked () { return !gHost.ready || gHost.down || hostAsyncDown (); }
bool hostIsZeroCopy () { return gZeroCopy; }
uint64_t hostDmaLimit () { return gDmaLimit; }
uint32_t hostReadHc32 (unsigned offset) { return read32 (gHost.hc, offset); }
uint32_t hostXferMaxBlocks () { return static_cast<uint32_t> (kXferMax / 4096); }
bool hostAllowedDataBounds (uint64_t *first, uint64_t *last)
{
  if (!gAllowedData.first) return false;
  *first = gAllowedData.first;
  *last = gAllowedData.last;
  return true;
}
bool hostAllowedDataFits (uint64_t blocks) { return gAllowedData.fits (blocks); }
uint64_t hostStoreRegionFirst () { return gStoreRegionFirst; }
uint64_t hostStoreRegionBlocks () { return gStoreRegionBlocks; }
void hostSetStoreRegion (uint64_t first, uint64_t blocks) { gStoreRegionFirst = first; gStoreRegionBlocks = blocks; }
uint64_t hostStoreUnmapFloor () { return gStoreUnmapFloor; }
void hostSetStoreUnmapFloor (uint64_t floor) { gStoreUnmapFloor = floor; }
uint64_t hostAllowedDiagFirst () { return gAllowedDiag.first; }
void hostSetAllowedDiag (uint64_t first, uint64_t last) { gAllowedDiag = { first, last }; }
IOReturn bridgeRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst) { return hostRead4k (lun, lba, blocks, dst); }
IOReturn bridgeWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua) { return hostWrite4k (lun, lba, blocks, src, fua); }
IOReturn bridgeStoreSubmitAsync (bool write, bool fua, uint64_t lba, uint32_t blocks, void *buf,
                                 void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  return hostStoreSubmitAsync (write, fua, lba, blocks, buf, cb, ctx);
}
int bridgeStoreSubmitPagesBatchAsync (bool write, bool fua, uint64_t lba, uint32_t blocks,
                                      IOMemoryDescriptor *md, uint64_t baseOffset,
                                      void (*cb) (void *ctx, int ok, bool live), void *ctx)
{
  struct Segments {
    IOMemoryDescriptor *md;
    uint64_t operator() (uint64_t at, uint64_t *length) {
      IOByteCount seg = 0;
      const addr64_t addr = md->getPhysicalSegment (at, &seg, kIOMemoryMapperNone);
      *length = seg;
      return addr;
    }
  } segments = { md };
  return hostStoreSubmitPagesBatchAsync (write, fua, lba, blocks, segments, baseOffset, cb, ctx);
}
IOReturn bridgeSyncCache () { return hostSyncCache (); }
IOReturn bridgeSyncCacheLun (uint8_t lun) { return hostSyncCacheLun (lun); }
IOReturn bridgeScsiReadShort (uint8_t lun, const uint8_t *cdb, unsigned length, uint32_t maxBytes,
                              void *dst, uint32_t *actual, uint32_t *scsi)
{
  return hostScsiReadShort (lun, cdb, length, maxBytes, dst, actual, scsi);
}
IOReturn bridgeUnmap4k (uint64_t lba, uint32_t blocks, uint32_t *scsi) { return hostUnmap4k (lba, blocks, scsi); }
int bridgeDmeGet (uint32_t attribute, uint32_t selector, uint32_t *value)
{
  if (!gHost.ready || !value) return 0;
  IOLockLock (gHost.lock);
  int ok = 0;
  *value = 0xffffffffU;
  if (!gHostHeld && hostWaitRegister (0x30, 1U << 3, 1U << 3)) {
    hostWrite (0x20, 1U << 10);
    hostWrite (0x94, (attribute << 16) | (selector & 0xffff));
    hostWrite (0x98, 0);
    hostWrite (0x9c, 0);
    hostWrite (0x90, 0x01);
    if (hostWaitRegister (0x20, 1U << 10, 1U << 10)) {
      const uint32_t code = read32 (gHost.hc, 0x98) & 0xff;
      if (!code) { *value = read32 (gHost.hc, 0x9c); ok = 1; }
      else *value = 0xffff0000U | code;
      hostWrite (0x20, 1U << 10);
    }
  }
  IOLockUnlock (gHost.lock);
  return ok;
}
void bridgeSlotStats (uint32_t *slots, uint32_t *peak, uint64_t *waits)
{
  *slots = gSlotPool.count; *peak = gSlotPool.peak; *waits = gSlotPool.waits;
}
void bridgePerfSnapshot (uint64_t out[6])
{
  if (!out) return;
  out[0] = __atomic_load_n (&gAsyncEngine.completions, __ATOMIC_RELAXED);
  out[1] = __atomic_load_n (&gAsyncEngine.devTicks, __ATOMIC_RELAXED);
  out[2] = __atomic_load_n (&gAsyncEngine.irq2cbCount, __ATOMIC_RELAXED);
  out[3] = __atomic_load_n (&gAsyncEngine.irq2cbTicks, __ATOMIC_RELAXED);
  out[4] = __atomic_load_n (&gCpuQos.holds, __ATOMIC_RELAXED);
  uint64_t held = __atomic_load_n (&gCpuQos.heldTicks, __ATOMIC_RELAXED);
  if (gCpuQosLock) {
    IOSimpleLockLock (gCpuQosLock);
    held = gCpuQos.heldTicks;
    if (gCpuQos.handle >= 0) {
      const uint64_t now = mach_absolute_time ();
      if (now > gCpuQos.since) held += now - gCpuQos.since;
    }
    IOSimpleLockUnlock (gCpuQosLock);
  }
  out[5] = held;
}
bool bridgeLun4GptWriteArm (const baldur_slot::Lun4WriteRanges &ranges) { return hostLun4GptWriteArm (ranges); }
void bridgeLun4GptWriteDisarm () { hostLun4GptWriteDisarm (); }
IOReturn bridgeWriteLun4Gpt4k (uint64_t lba, uint32_t blocks, const void *src) { return hostWriteLun4Gpt4k (lba, blocks, src); }
IOReturn bridgeQueryReadAttr (uint8_t idn, uint32_t *value) { return hostQueryReadAttr (idn, value); }
bool bridgeRestartStorageReady ()
{
  if (!gHost.ready || gHost.down || hostAsyncDown () || hostAsyncRecovering () ||
      gPower.state != UfsPower::On || !gSlotLock || !IOLockTryLock (gSlotLock)) return false;
  const bool idle = !gHostHeld && gSlotPool.isIdle () && !gSlotWaitHead && !hostOutstandingMask ();
  IOLockUnlock (gSlotLock);
  return idle;
}
int bridgeRunFaultTest ()
{
  if (!gHost.ready || gHost.down || !gIrqMode || gPower.state != UfsPower::On) return EIO;
  hostHoldSet (true);
  uint32_t waited = 0;
  if (!hostDrain (kDrainMs, &waited)) {
    hostHoldSet (false);
    return EBUSY;
  }
  hostPowerLog ("fault test: queue drained in %u ms; host reset (machdep.native_ufs_fault_test, native-ufs-fault-test=1)", waited);
  const bool ok = hostRecoverFault ("test");
  hostHoldSet (false);
  return ok ? 0 : EIO;
}
uint32_t bridgeCrc32 (const uint8_t *data, size_t length, bool zeroChecksumField) { return rootCrc32 (data, length, zeroChecksumField); }
bool bridgeRangeFitsRead10 (uint64_t lba, uint64_t blocks) { return ufsRangeFitsRead10 (lba, blocks); }
}  // namespace nativeufs_internal

// ---- System sleep: the power tree (UniXNU-piano, native-ufs-suspend=1; RootPower.h has the sequence) ----------------------------
// native-ufs-suspend=1 joins NativeUfs to the power tree once the macos partition is found (startRoot), so IOPMrootDomain takes it
// to off before a system sleep and back on after; the Data disk (NativeRamBlock) joins as its power child, so it is held and synced
// before the link goes down and released after the link is back. 0 (the default): not in the power tree at all, as before.
static uint32_t gPowerArg = 0;
// native-ufs-gdsc-sleep=1 (default 0): after gating the 9 GCC UFS branch clocks in Hibern8, also gate tcsr_ufs_clkref_en
// and collapse gcc_ufs_mem_phy_gdsc / gcc_ufs_phy_gdsc (with RETAIN_FF_ENABLE preserved) so VDD_CX can collapse.
static uint32_t gGdscSleepArg = 0;
// native-ufs-suspend-cancel=1 (default 0): a suspend NativeUfs had to abort for a state the system
// must not sleep in (RootPower.h ufsCancelWanted: the Data store not synced, I/O in flight, the cache not synced, a link that cannot
// enter Hibern8) asks the kernel to cancel the whole sleep (sm8750power::cancelSystemSleep; honoured by k27 0064 with
// sm8750-sleep-cancel=1, else refused and the sleep goes on with UFS up, as before).
static uint32_t gCancelArg = 0;
static uint32_t gCancels = 0, gCancelRefusals = 0;
// native-ufs-suspend-abort-test=N (a test's switch, default 0): suspend N is aborted as "I/O in flight" before anything is held or
// touched (no hold, no drain, no sync, no UIC command), so an unattended run proves the cancel path with the link never in Hibern8.
static uint32_t gAbortTest = 0;
static volatile int gPowerJoin = 0;   // 0 root start still running, 1 joined, -1 not taking part
static void rootDecide (int outcome)
{
  if (__atomic_load_n (&gRootOutcome, __ATOMIC_ACQUIRE)) return;
  if (gPowerJoin == 0) gPowerJoin = -1;
  __atomic_store_n (&gRootOutcome, outcome, __ATOMIC_RELEASE);
  IOService::publishResource ("NativeUfsRoot", outcome > 0 ? kOSBooleanTrue : kOSBooleanFalse);
}
static NativeUfs *gPowerOwner = nullptr;
// UEFI's UFS clocks and power domains, read only, for the log: NativeUfs holds none of them and never writes GCC (GccUfs.h).
static OSSharedPtr<IOMemoryMap> gPowerGccMap, gPowerPhyGdscMap, gPowerTcsrMap;
static uintptr_t gPowerGcc = 0, gPowerPhyGdsc = 0, gPowerTcsr = 0;
static ufs_sleep_clocks::State gPowerClockState;

namespace {
static void ufsMmioWrite (uintptr_t base, uint32_t off, uint32_t v)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (base, off, v);
  __asm__ volatile ("dsb sy" ::: "memory");
}
static ufs_sleep_clocks::Io hostPowerClockIo (void)
{
  return {
    nullptr, gPowerGcc != 0, gPowerPhyGdsc != 0, gPowerTcsr != 0,
    [] (void *, uint32_t off) { return read32 (gPowerGcc, off); },
    [] (void *, uint32_t off, uint32_t v) { ufsMmioWrite (gPowerGcc, off, v); },
    [] (void *, uint32_t off) { return read32 (gPowerPhyGdsc, off); },
    [] (void *, uint32_t off, uint32_t v) { ufsMmioWrite (gPowerPhyGdsc, off, v); },
    [] (void *) { return read32 (gPowerTcsr, TCSR_UFS_CLKREF_OFF); },
    [] (void *, uint32_t v) { ufsMmioWrite (gPowerTcsr, TCSR_UFS_CLKREF_OFF, v); },
    [] (void *, uint32_t us) { IODelay (us); },
  };
}
static bool hostPowerGateClocks (const char **why, uint32_t *gatedCount)
{
  const bool ok = ufs_sleep_clocks::gate (hostPowerClockIo (), gPowerClockState, gGdscSleepArg == 1, why);
  *gatedCount = ok ? ufs_sleep_clocks::gatedCount (gPowerClockState) : 0;
  if (!ok) IOLog ("NativeUfs: clock gate failed on %s (reg=%08x): %s\n", gPowerClockState.failedName, gPowerClockState.failedReg, why && *why ? *why : "error");
  return ok;
}
static bool hostPowerRestoreClocks (const char **why)
{
  const bool ok = ufs_sleep_clocks::ungate (hostPowerClockIo (), gPowerClockState, why);
  if (!ok) IOLog ("NativeUfs: clock restore failed on %s (reg=%08x): %s\n", gPowerClockState.failedName, gPowerClockState.failedReg, why && *why ? *why : "error");
  return ok;
}
static bool hostPowerClocksUp (void)
{
  return !gPowerClockState.active && !gPowerClockState.gatedMask && !gPowerClockState.memPhyCollapsed && !gPowerClockState.phyGdscCollapsed;
}
}

static void powerClockLine (const char *when)
{
  if (!gPowerGcc) return;
  const auto r = [] (unsigned offset) { return read32 (gPowerGcc, offset - 0x77000); };
  baldur_log::logf ("NativeUfs: ",
                   "%s: UFS clocks/GDSCs (gated %u, gdsc-sleep=%u): GDSC %08x/%08x, PHY GDSC %08x/%08x, AXI %08x, "
                   "AHB %08x, UniPro %08x, ICE %08x, TX symbol 0 %08x, RX symbol 0/1 %08x/%08x, PHY aux %08x, aggre AXI %08x", when,
                   ufs_sleep_clocks::gatedCount (gPowerClockState), gGdscSleepArg == 1 ? 1u : 0u,
                   r (GCC_UFS_PHY_GDSCR), r (GCC_UFS_PHY_GDSCR + 4),
                   gPowerPhyGdsc ? read32 (gPowerPhyGdsc, 0) : 0, gPowerPhyGdsc ? read32 (gPowerPhyGdsc, 4) : 0,
                   r (GCC_UFS_PHY_AXI_ENABLE), r (GCC_UFS_PHY_AHB_ENABLE),
                   r (GCC_UFS_PHY_UNIPRO_CORE_ENABLE), r (GCC_UFS_PHY_ICE_CORE_ENABLE), r (GCC_UFS_PHY_TX_SYMBOL0_ENABLE),
                   r (GCC_UFS_PHY_RX_SYMBOL0_ENABLE), r (GCC_UFS_PHY_RX_SYMBOL1_ENABLE), r (GCC_UFS_PHY_PHY_AUX_ENABLE),
                   r (GCC_AGGRE_UFS_PHY_AXI_ENABLE));
}

void NativeUfs::joinPower (void)
{
  gPowerGcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gPowerGccMap);
  gPowerPhyGdsc = mapPhys (GCC_BASE + GCC_UFS_MEM_PHY_GDSCR, 0x1000, gPowerPhyGdscMap);
  if (gGdscSleepArg == 1) gPowerTcsr = mapPhys (TCSR_UFS_CLKREF_PAGE, 0x1000, gPowerTcsrMap);
  const IOReturn r = sm8750power::join (this);
  if (r != kIOReturnSuccess) {
    IOLog ("NativeUfs: power: native-ufs-suspend=1 but registerPowerDriver failed (%#x): no part in a system sleep\n", r);
    PMstop ();
    gPowerJoin = -1;
    return;
  }
  fPowerJoined = true;
  gPowerOwner = this;
  __atomic_store_n (&gPowerJoin, 1, __ATOMIC_RELEASE);   // after gPowerOwner: native_ufs_power_parent reads them in that order
  IOLog ("NativeUfs: power: native-ufs-suspend=1: in the power tree; a system sleep holds and drains the queue, syncs the cache, "
         "turns auto-hibernate off and puts the link into Hibern8; any failure first undoes it and %s\n",
         gCancelArg ? "the kernel is asked to cancel the sleep (native-ufs-suspend-cancel=1)" : "the sleep goes on with UFS up");
  powerClockLine ("power");
}

IOReturn NativeUfs::setPowerState (unsigned long state, IOService *)
{
  if (!fPowerJoined) return kIOPMAckImplied;
  if (state != sm8750power::kOff) {
    fPowerSeenOn = true;   // IOKit's initial change is to on (the root domain supplies it): nothing to undo then
    hostResume ();
  } else if (!fPowerSeenOn) {
    IOLog ("NativeUfs: power: an off before the first on (not a system sleep): ignored\n");
  } else if (gAbortTest && gPower.state == UfsPower::On && gPower.suspends + 1 == gAbortTest) {
    ++gPower.suspends;
    ++gPower.aborts;
    gPower.abortKind = UfsAbort::InFlight;
    gPower.lastStep = "test";
    gPower.lastWhy = "native-ufs-suspend-abort-test";
    IOLog ("NativeUfs: power: suspend %u ABORTED by native-ufs-suspend-abort-test=%u (as I/O in flight; nothing held or touched)\n",
           gPower.suspends, gAbortTest);
    cancelSleep ();
  } else if (hostSuspend ()) {
    powerClockLine ("suspended");
  } else if (gPower.state != UfsPower::Failed && ufsCancelWanted (gPower.abortKind)) {
    cancelSleep ();
  }
  return kIOPMAckImplied;
}

// The abort just made is one a sleep must not happen in (ufsCancelWanted): native-ufs-suspend-cancel=1 asks the kernel to cancel it.
void NativeUfs::cancelSleep (void)
{
  if (!gCancelArg) {
    IOLog ("NativeUfs: power: suspend %u aborted (%s): a sleep that should not happen; native-ufs-suspend-cancel=1 would ask the "
           "kernel to cancel it\n", gPower.suspends, ufsAbortName (gPower.abortKind));
  } else {
    char why[96];
    snprintf (why, sizeof (why), "%s (%s: %s)", ufsAbortName (gPower.abortKind), gPower.lastStep, gPower.lastWhy);
    const IOReturn r = sm8750power::cancelSystemSleep ("NativeUfs", why);
    if (r == kIOReturnSuccess) ++gCancels;
    else ++gCancelRefusals;
    baldur_log::logf ("NativeUfs: ",
                     "power: suspend %u aborted (%s): asked the kernel to cancel this sleep (native-ufs-suspend-cancel=1): %s "
                     "(%u cancelled, %u refused)", gPower.suspends, why,
                     r == kIOReturnSuccess ? "cancelled, nothing is suspended" : r == kIOReturnUnsupported ?
                     "refused (sm8750-sleep-cancel=0, no sm8750-sleep, or a kernel before k27 0064): the sleep goes on with UFS up" :
                     r == kIOReturnNotReady ? "no system sleep in progress" : "too late", gCancels, gCancelRefusals);
  }
}

// For NativeRamBlock, which asks once NativeUfsRoot is published: the power parent of the Data disk; nullptr when native-ufs-suspend
// is off or the join failed: the Data disk then takes no part either.
extern "C" IOService *native_ufs_power_parent (void)
{
  return __atomic_load_n (&gPowerJoin, __ATOMIC_ACQUIRE) == 1 ? gPowerOwner : nullptr;
}

// From a power child's off (NativeRamBlock: its store's cache sync failed): the next suspend leaves the link up and says who.
extern "C" void native_ufs_power_veto (const char *who)
{
  __atomic_store_n (&gPowerVeto, who ? who : "a power child", __ATOMIC_RELEASE);
}



bool NativeUfs::start (IOService *provider)
{
  unsigned rootMode = 0;
  PE_parse_boot_argn ("native-ufs-root", &rootMode, sizeof (rootMode));
  if (!PE_parse_boot_argn ("native-ufs-suspend", &gPowerArg, sizeof (gPowerArg)) || gPowerArg != 1) gPowerArg = 0;
  if (!PE_parse_boot_argn ("native-ufs-gdsc-sleep", &gGdscSleepArg, sizeof (gGdscSleepArg)) || gGdscSleepArg != 1) gGdscSleepArg = 0;
  if (!PE_parse_boot_argn ("native-ufs-suspend-cancel", &gCancelArg, sizeof (gCancelArg)) || gCancelArg != 1) gCancelArg = 0;
  if (!PE_parse_boot_argn ("native-ufs-suspend-abort-test", &gAbortTest, sizeof (gAbortTest))) gAbortTest = 0;
  if (!gPowerArg) gPowerJoin = -1;
  if (!rootMode) rootDecide (-1);
  IOLog ("NativeUfs: start on %s root=%u system-part=%s\n", provider ? provider->getName () : "?", rootMode, kMacosName);
  // Default: match for observability only, never touch the controller. Hardware work runs once,
  // from the root-device personality; the ufshc nub match stays observation-only.
  if (!rootMode || !OSDynamicCast (IOPlatformExpertDevice, provider)) {
    return false;
  }
  if (!gScratch) {
    gScratch = static_cast<uint8_t *> (IOMallocAligned (kDataMax, 4096));
    if (!gScratch) {
      native_ufs_root_failure = "scratch allocation";
      rootDecide (-1);
      return false;
    }
    bzero (gScratch, kDataMax);
  }
  if (!gSlotPrds) {
    gSlotPrds = static_cast<UfsPrd (*)[kMaxPrds]> (IOMallocZero (kSlots * kMaxPrds * sizeof (UfsPrd)));
    if (!gSlotPrds) {
      native_ufs_root_failure = "slot PRDT allocation";
      rootDecide (-1);
      return false;
    }
  }
  if (!gSlotSwitchLock) {
    gSlotSwitchLock = IOLockAlloc ();
    if (!gSlotSwitchLock) {
      native_ufs_root_failure = "slot-switch lock allocation";
      rootDecide (-1);
      return false;
    }
  }
  uint32_t perf = 0;
  PE_parse_boot_argn ("native-ufs-perf", &perf, sizeof (perf));
  gPerf = perf == 1;
  unsigned diagnostic = 0;
  PE_parse_boot_argn ("native-ufs-diagnostics", &diagnostic, sizeof (diagnostic));
  gRootDiagnosticEnabled = diagnostic == 1;
  const bool started = startRoot (provider);
  rootDecide (started ? 1 : -1);
  uint32_t faultTest = 0;
  if (started && PE_parse_boot_argn ("native-ufs-fault-test", &faultTest, sizeof (faultTest)) && faultTest == 1) registerFaultTest ();
  return started;
}

// /chosen baldur-unit-seed, before rootDecide publishes NativeUfsRoot: what the radios derive this tablet's addresses from.
static void publishUnitSeed (const StoreLayout &layout)
{
  uint8_t seed[baldurunit::kSeedBytes];
  bool ok = baldurunit::seedFromGuid (layout.macosGuid, seed);
  if (ok) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath ("/chosen", gIODTPlane);
    ok = chosen && chosen->setProperty (baldurunit::kSeedProperty, seed, sizeof (seed));
    OSSafeReleaseNULL (chosen);
  }
  IOLog ("NativeUfs: per-tablet address seed %s\n", ok ? "published" : "unavailable (the radios keep the image's placeholders)");
}

// Bring the controller up and find the macos partition, which holds the system disk's store (NativeRamBlock opens it and serves the
// disk). Soft-fails (logs; the store never opens).
bool NativeUfs::startRoot (IOService *provider)
{
  const char *why = "";
  native_ufs_root_step = 1;
  if (!hostBringUp (&why)) {
    rootDiagnosticFailure (why);
    IOLog ("NativeUfs: bring-up failed: %s\n", why);
    return false;
  }
  native_ufs_root_step = 2;
  if (gPerf) perfLinkLine ();
  StoreLayout layout;
  if (!findStoreLayout (&layout, &why)) {
    rootDiagnosticFailure (why);
    IOLog ("NativeUfs: system disk partition: %s\n", why);
    return false;
  }
  publishUnitSeed (layout);
  native_ufs_root_step = 3;
  gAllowedData = layout.macos;
  gStoreGeometry = { layout.gptEntriesLba, layout.gptHeaderCrc, layout.gptEntriesCrc, layout.gptEntryCount };
  if (!IOService::start (provider)) {
    rootDiagnosticFailure ("IOService start failed");
    return false;
  }
  __atomic_store_n (&gLayoutReady, true, __ATOMIC_RELEASE);
  IOLog ("NativeUfs: system disk partition %s: LBA %llu..%llu\n", kMacosName, layout.macos.first, layout.macos.last);
  registerBaldurDiag ();
  if (gPowerArg) joinPower ();   // UniXNU-piano: native-ufs-suspend=1
  setProperty ("baldur-slot-a-status", "idle");
  registerService ();            // expose NativeUfs to IOServiceMatching("NativeUfs") for root-only baldur-force-slot-a
  return true;
}

void NativeUfs::stop (IOService *provider)
{
  hostCpuQosQuiesce ();
  hostAsyncDisarmTimeout ();
  if (fPowerJoined) {
    PMstop ();
    fPowerJoined = false;
  }
  IOService::stop (provider);
}

