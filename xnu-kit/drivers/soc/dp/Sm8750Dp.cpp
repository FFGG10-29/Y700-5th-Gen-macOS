// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8850 (kaanapali / baldur) DisplayPort Alt Mode driver with legacy SM8750 port-state fallback.
// Gated behind boot-arg `baldur-dp=1..4` (0/absent preserves legacy behavior and exits cleanly under
// `baldur-skip-legacy=1` so default boot and USB OTG are never impacted).
//
// Bring-up ladder:
//   baldur-dp=1 : Read-only hardware survey (GCC, TCSR, DISPCC, QMP v8, MDSS/DPU13, clock-gated DP0, FSA4480)
//   baldur-dp=2 : FSA4480 SBU (USB2 retained) + QMP v8 DP AUX + DISPCC AUX + DP AUX DPCD/EDID probe
//   baldur-dp=3 : Full QMP v8 DP PLL (qmp_v6_n4_dp_serdes_tbl, PLL_IVCO=0x07) + LINK/PIXEL0 + link training
//                 + DP mainlink MSA/TU + optional DP P0 checkerboard TPG (`baldur-dp-tpg=1`)
//   baldur-dp=4 : Full Level 3 + DPU 13.0 INTF0/CTL1/LM2/DMA0 external scanout (isolated from panel CTL0/INTF1/2)
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <BaldurSe5Bus.h>
#include <Sm8750AdspContract.h>
#include <Sm8750BitI2c.h>
#include <Sm8750SmmuLock.h>
#include <stdint.h>
#include <string.h>
#include "../display/NativeGopDisplay/BeamPacer.h"   // the scan position NativeGopDisplay asks for
#include "BaldurDpClock.h"
#include "BaldurDpDirect.h"
#include "BaldurDpEngine.h"
#include "BaldurDpSleep.h"
#include "BaldurDpSmmu.h"
#include "BaldurDpSound.h"

extern "C" task_t kernel_task;
extern "C" void flush_dcache64(addr64_t address, unsigned bytes, int physical);
extern "C" unsigned int ml_phys_read_word_64(addr64_t paddr);
// Shared QUP1 SE5 I2C GPIO 52/53 ownership word (BaldurSe5Bus.h; shared with BaldurRing).
extern "C" volatile uint32_t baldur_se5_owner = 0;

SYSCTL_DECL(_machdep);

namespace {

using baldurdp::BaldurDpDisplayInfo;
using baldurdp::BaldurDpModeRequest;
using sm8750dp::PortEvent;
using sm8750dp::PortState;
using sm8750dp::baldur::BaldurDpEngine;
using sm8750dp::baldur::DisplaySubscription;
using sm8750dp::baldur::EngineLevel;
using sm8750dp::baldur::EngineStatus;
using sm8750dp::baldur::Fsa4480Snapshot;
using sm8750dp::baldur::PhyDumpSnapshot;
using sm8750dp::baldur::PortQueue;
using sm8750dp::baldur::ScanoutConfig;
using sm8750dp::baldur::SurveySnapshot;
using sm8750i2c::BitI2c;
using sm8750i2c::I2c;

// Gunyah EL2 requires ISV=1 (no pre/post-index writeback) on any trapped MMIO load/store.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off)
{
  uint32_t v = 0;
  volatile uint8_t *addr = base + off;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
  return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v)
{
  volatile uint8_t *addr = base + off;
  __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
}

void busyDelayUs(unsigned us)
{
  if (!us) return;
  uint64_t interval = 0;
  nanoseconds_to_absolutetime(uint64_t(us) * 1000ULL, &interval);
  const uint64_t start = mach_absolute_time();
  while (mach_absolute_time() - start < interval) __asm__ volatile("yield");
}

void bitI2cDelayUs(void *, unsigned us) { busyDelayUs(us); }

struct MmRegion {
  IOMemoryMap *map = nullptr;
  volatile uint8_t *va = nullptr;
  uint32_t size = 0;

  bool open(uint64_t phys, uint32_t bytes)
  {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
    if (!mem) return false;
    map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!map) return false;
    va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    size = bytes;
    return va != nullptr;
  }

  void close()
  {
    OSSafeReleaseNULL(map);
    va = nullptr;
    size = 0;
  }

  uint32_t rd(uint32_t off) const { return (va && off + 4u <= size) ? mmioRd32(va, off) : 0u; }
  void wr(uint32_t off, uint32_t v) const
  {
    if (va && off + 4u <= size) mmioWr32(va, off, v);
  }
};

// Burst-muxed TLMM GPIO pin matching BaldurBacklight's safe GENI-shared open-drain I2C discipline:
// pins are only muxed to GPIO for the duration of a single I2C transaction and restored immediately.
struct TlmmPin {
  IOMemoryMap *map = nullptr;
  volatile uint8_t *va = nullptr;
  uint32_t original = 0, output = 0, released = 0;
  bool owned = false;

  bool acquire(unsigned gpio)
  {
    IODeviceMemory *mem = IODeviceMemory::withRange(sm8750dp::baldur::kTlmm + uint64_t(gpio) * sm8750dp::baldur::kTlmmStride, 4096);
    if (!mem) return false;
    map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!map) return false;
    va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    if (!va) {
      OSSafeReleaseNULL(map);
      return false;
    }
    original = mmioRd32(va, 0);
    output = mmioRd32(va, 4) & 2u;
    // Refuse if eGPIO is owned by another subsystem without AP enable.
    if ((original & (1u << 11)) && !(original & (1u << 12))) {
      OSSafeReleaseNULL(map);
      va = nullptr;
      return false;
    }
    released = (original & ~0x23fu) | 3u; // GPIO func 0, input, internal pull-up
    owned = true;
    return true;
  }

  void mux()
  {
    if (!owned) return;
    mmioWr32(va, 4, 0u);
    mmioWr32(va, 0, released);
  }

  void restore()
  {
    if (!owned) return;
    mmioWr32(va, 0, released);
    mmioWr32(va, 4, output);
    mmioWr32(va, 0, original);
  }

  void drive(bool release) { mmioWr32(va, 0, release ? released : (released | (1u << 9))); }
  bool sample() const { return (mmioRd32(va, 4) & 1u) != 0; }

  void close()
  {
    if (owned) {
      restore();
      owned = false;
    }
    OSSafeReleaseNULL(map);
    va = nullptr;
  }
};

struct BaldurKernelHal {
  MmRegion gcc, tcsr, dispcc, qmp, dp, mdss, vbif, smmu;
  TlmmPin sda, scl;
  BitI2c i2c;
  bool i2cReady = false;
  bool smmuReady = false;
  const uint64_t *directTableVa = nullptr;
  uint64_t directTablePa = 0;
  uint64_t directTableBytes = 0;

  void setDirectTableView(const uint64_t *va, uint64_t pa, uint64_t bytes)
  {
    directTableVa = va;
    directTablePa = pa;
    directTableBytes = bytes;
  }

  bool init()
  {
    namespace b = sm8750dp::baldur;
    if (!gcc.open(b::kGcc, b::kGccBytes)) return false;
    if (!tcsr.open(b::kTcsr, b::kTcsrBytes)) return false;
    if (!dispcc.open(b::kDispCc, b::kDispCcBytes)) return false;
    if (!qmp.open(b::kQmp, b::kQmpBytes)) return false;
    // Contiguous 16 KiB window covering DP AHB (+0x0000), AUX (+0x0200), LINK (+0x1000), P0 (+0x2000).
    if (!dp.open(b::kDpAhb, 0x4000u)) return false;
    if (!mdss.open(b::kMdss, b::kMdssBytes)) return false;
    if (!vbif.open(b::kVbif, b::kVbifBytes)) return false;
    smmuReady = smmu.open(b::kAppsSmmu, b::kAppsSmmuBytes);

    if (sda.acquire(b::kFsa4480SdaGpio) && scl.acquire(b::kFsa4480SclGpio)) {
      i2c.configure({this,
                     [](void *ctx, bool rel) { static_cast<BaldurKernelHal *>(ctx)->sda.drive(rel); },
                     [](void *ctx, bool rel) { static_cast<BaldurKernelHal *>(ctx)->scl.drive(rel); },
                     [](void *ctx) { return static_cast<BaldurKernelHal *>(ctx)->sda.sample(); },
                     [](void *ctx) { return static_cast<BaldurKernelHal *>(ctx)->scl.sample(); },
                     bitI2cDelayUs},
                    5u, 2000u);
      i2cReady = true;
    }
    return true;
  }

  void close()
  {
    setDirectTableView(nullptr, 0, 0);
    i2cReady = false;
    smmuReady = false;
    sda.close();
    scl.close();
    smmu.close();
    vbif.close();
    mdss.close();
    dp.close();
    qmp.close();
    dispcc.close();
    tcsr.close();
    gcc.close();
  }

  uint32_t rdGcc(uint32_t off) const { return gcc.rd(off); }
  void wrGcc(uint32_t off, uint32_t v) const { gcc.wr(off, v); }
  uint32_t rdTcsr(uint32_t off) const { return tcsr.rd(off); }
  void wrTcsr(uint32_t off, uint32_t v) const { tcsr.wr(off, v); }
  uint32_t rdDispCc(uint32_t off) const { return dispcc.rd(off); }
  void wrDispCc(uint32_t off, uint32_t v) const { dispcc.wr(off, v); }
  uint32_t rdQmp(uint32_t off) const { return qmp.rd(off); }
  void wrQmp(uint32_t off, uint32_t v) const { qmp.wr(off, v); }
  uint32_t rdDpAhb(uint32_t off) const { return dp.rd(off); }
  void wrDpAhb(uint32_t off, uint32_t v) const { dp.wr(off, v); }
  uint32_t rdDpAux(uint32_t off) const { return dp.rd(0x0200u + off); }
  void wrDpAux(uint32_t off, uint32_t v) const { dp.wr(0x0200u + off, v); }
  uint32_t rdDpLink(uint32_t off) const { return dp.rd(0x1000u + off); }
  void wrDpLink(uint32_t off, uint32_t v) const { dp.wr(0x1000u + off, v); }
  uint32_t rdDpP0(uint32_t off) const { return dp.rd(0x2000u + off); }
  void wrDpP0(uint32_t off, uint32_t v) const { dp.wr(0x2000u + off, v); }
  uint32_t rdMdss(uint32_t off) const { return mdss.rd(off); }
  void wrMdss(uint32_t off, uint32_t v) const { mdss.wr(off, v); }
  uint32_t rdVbif(uint32_t off) const { return vbif.rd(off); }
  void wrVbif(uint32_t off, uint32_t v) const { vbif.wr(off, v); }
  bool hasSmmu() const { return smmuReady; }
  bool readSmmu(uint32_t off, uint32_t &word) const
  {
    if (!smmuReady || !smmu.va || off + 4u > smmu.size) return false;
    word = mmioRd32(smmu.va, off);
    return true;
  }
  bool readSmmuPte(uint64_t phys, uint64_t &desc) const
  {
    if ((phys & 7u) || phys > UINT64_MAX - 8u) return false;
    if (directTableVa && directTableBytes && phys >= directTablePa &&
        phys - directTablePa <= directTableBytes - 8u) {
#if defined(__aarch64__)
      __asm__ volatile("dsb ld" ::: "memory");
#endif
      desc = directTableVa[(phys - directTablePa) / 8u];
      return true;
    }
    // Managed DRAM pages cannot be reliably mapped through IODeviceMemory::withRange().
    // Use XNU's physical-address word reader for external SMMU page-table walks.
    const uint32_t lo = ml_phys_read_word_64(phys);
    const uint32_t hi = ml_phys_read_word_64(phys + 4u);
    desc = uint64_t(lo) | (uint64_t(hi) << 32);
    return true;
  }
  bool displayAccessible() const
  {
    using namespace sm8750dp::baldur;
    ClockGates g{};
    g.dispMdssGdsc = rdDispCc(kCcMdssGdsc);
    g.dispAhb = rdDispCc(kCcAhb);
    return g.canAccessMdss();
  }
  uint32_t rdSmmu(uint32_t off) const { return smmuReady ? smmu.rd(off) : 0u; }
  void wrSmmu(uint32_t off, uint32_t v) const
  {
    if (smmuReady) smmu.wr(off, v);
  }
  bool smmuLock() const { return sm8750AppsSmmuAcquire(0x4450534Du); }
  void smmuUnlock() const { sm8750AppsSmmuRelease(); }

  bool i2cReadReg(uint8_t addr, uint8_t reg, uint8_t &val)
  {
    if (!i2cReady) return false;
    baldurse5::LockGuard se5Guard(baldurse5::kTagDp, [](unsigned ms) { IOSleep(ms); });
    if (!se5Guard) return false;
    sda.mux();
    scl.mux();
    busyDelayUs(12);
    const I2c rc = i2c.writeRead(addr, &reg, 1u, &val, 1u);
    sda.restore();
    scl.restore();
    return rc == I2c::ok;
  }

  bool i2cWriteReg(uint8_t addr, uint8_t reg, uint8_t val)
  {
    if (!i2cReady) return false;
    baldurse5::LockGuard se5Guard(baldurse5::kTagDp, [](unsigned ms) { IOSleep(ms); });
    if (!se5Guard) return false;
    const uint8_t buf[2] = {reg, val};
    sda.mux();
    scl.mux();
    busyDelayUs(12);
    const I2c rc = i2c.write(addr, buf, 2u);
    sda.restore();
    scl.restore();
    return rc == I2c::ok;
  }

  void delayUs(unsigned us) { busyDelayUs(us); }
};

volatile uint32_t gBaldurDpDirectLevel = 1u;
volatile uint32_t gBaldurDpClockEnabled = 1u;
struct sysctl_oid gBaldurDpDirectOid{};
struct sysctl_oid gBaldurDpClockOid{};
bool gBaldurDpSysctlsRegistered = false;

int baldurDpDirectSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *request)
{
  int value = int(__atomic_load_n(&gBaldurDpDirectLevel, __ATOMIC_RELAXED));
  const int error = sysctl_handle_int(oidp, &value, 0, request);
  if (error || !request->newptr) return error;
  if (value < 0 || value > 2) return EINVAL;
  __atomic_store_n(&gBaldurDpDirectLevel, uint32_t(value), __ATOMIC_RELAXED);
  return 0;
}

int baldurDpClockSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *request)
{
  int value = int(__atomic_load_n(&gBaldurDpClockEnabled, __ATOMIC_RELAXED));
  const int error = sysctl_handle_int(oidp, &value, 0, request);
  if (error || !request->newptr) return error;
  if (value < 0 || value > 1) return EINVAL;
  __atomic_store_n(&gBaldurDpClockEnabled, uint32_t(value), __ATOMIC_RELAXED);
  return 0;
}

void registerBaldurDpSysctls()
{
  if (gBaldurDpSysctlsRegistered) return;
  gBaldurDpSysctlsRegistered = true;

  bzero(&gBaldurDpDirectOid, sizeof(gBaldurDpDirectOid));
  gBaldurDpDirectOid.oid_parent = &sysctl__machdep_children;
  gBaldurDpDirectOid.oid_number = OID_AUTO;
  gBaldurDpDirectOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gBaldurDpDirectOid.oid_name = "baldur_dp_direct";
  gBaldurDpDirectOid.oid_handler = baldurDpDirectSysctl;
  gBaldurDpDirectOid.oid_fmt = "I";
  gBaldurDpDirectOid.oid_descr = "Sm8750Dp: 0=memcpy, 1=zero-copy direct scanout, 2=direct+cache clean";
  gBaldurDpDirectOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gBaldurDpDirectOid);

  bzero(&gBaldurDpClockOid, sizeof(gBaldurDpClockOid));
  gBaldurDpClockOid.oid_parent = &sysctl__machdep_children;
  gBaldurDpClockOid.oid_number = OID_AUTO;
  gBaldurDpClockOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gBaldurDpClockOid.oid_name = "baldur_dp_clock";
  gBaldurDpClockOid.oid_handler = baldurDpClockSysctl;
  gBaldurDpClockOid.oid_fmt = "I";
  gBaldurDpClockOid.oid_descr = "Sm8750Dp: 1=INTF0 line-counter VBlank pacing, 0=timer only";
  gBaldurDpClockOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gBaldurDpClockOid);
}

void cleanDirectTableCache(const baldur_dp_direct::Table &tbl, uint32_t offset, uint32_t bytes)
{
  const uint8_t *at = reinterpret_cast<const uint8_t *>(tbl.word) + offset;
  for (uint32_t i = 0; i < bytes; i += 64u) __asm__ volatile("dc cvac, %0" : : "r"(at + i) : "memory");
  __asm__ volatile("dsb sy" : : : "memory");
}

// Optional DP audio bridge into BaldurAudio via IOService::callPlatformFunction (zero link-time
// dependency on BaldurAudio; only invoked when opted in via boot-arg `baldur-dp-audio=1`).
IOService *findBaldurAudioService()
{
  OSDictionary *match = IOService::serviceMatching("BaldurAudio");
  if (!match) return nullptr;
  IOService *found = nullptr;
  if (OSIterator *it = IOService::getMatchingServices(match)) {
    while (OSObject *o = it->getNextObject()) {
      if (IOService *svc = OSDynamicCast(IOService, o)) {
        svc->retain();
        found = svc;
        break;
      }
    }
    it->release();
  }
  match->release();
  return found;
}

bool dpAudioSinkOpen(void *, const char *name, const char *maker, uint32_t product)
{
  IOService *audio = findBaldurAudioService();
  if (!audio) return false;
  uint32_t accepted = 0;
  const IOReturn rc = audio->callPlatformFunction(
      "BaldurDpAudioOn", false,
      const_cast<char *>(name), const_cast<char *>(maker),
      reinterpret_cast<void *>(uintptr_t(product)), &accepted);
  audio->release();
  return rc == kIOReturnSuccess && accepted != 0u;
}

bool dpAudioSinkClose(void *, bool leaves, uint32_t ms)
{
  IOService *audio = findBaldurAudioService();
  if (!audio) return true;
  uint32_t closed = 0;
  const IOReturn rc = audio->callPlatformFunction(
      "BaldurDpAudioOff", false,
      reinterpret_cast<void *>(uintptr_t(leaves ? 1u : 0u)),
      reinterpret_cast<void *>(uintptr_t(ms)), &closed, nullptr);
  audio->release();
  return rc == kIOReturnSuccess ? (closed != 0u) : true;
}

}  // namespace

// Lightweight POD exported through callPlatformFunction("BaldurDpGetState") for display consumers.
struct BaldurDpPublicState {
  uint32_t level;
  uint32_t status;
  uint32_t hpd;
  uint32_t altMode;
  uint32_t lanes;
  uint32_t rateKhz;
  uint32_t modeWidth;
  uint32_t modeHeight;
  uint32_t modePixelHz;
  uint32_t modeCount;
  uint32_t edidBytes;
};

class Sm8750Dp : public IOService {
  OSDeclareDefaultStructors(Sm8750Dp)

  PortState ports[sm8750dp::kPorts]{};
  bool baldurMode = false;
  uint32_t baldurLevel = 0;
  bool baldurTpg = false;
  bool baldurRgb10 = false;
  uint32_t serviceId = 0;
  uint32_t nextOwnerId = 0;

  BaldurKernelHal hal{};
  BaldurDpEngine<BaldurKernelHal> engine{};
  bool engineAttached = false;

  IOLock *queueLock = nullptr;
  IOLock *workLock = nullptr;
  IOLock *directLock = nullptr;  // Lock order: directLock -> workLock -> queueLock.
  thread_call_t workCall = nullptr;
  IONotifier *sleepNotifier = nullptr;
  sm8750dp::baldur::BaldurDpSleep sleepPm{};
  bool lastLinkActive = false;
  PortQueue portQueue{};
  uint32_t totalEvents = 0, droppedEvents = 0;
  bool initialSurveyPending = false;
  volatile uint32_t cachedFramePeriodNs = 0;

  // Zero-copy direct scan-out state (protected by directLock).
  baldur_dp_direct::Table directTable{};
  IOBufferMemoryDescriptor *directTableMem = nullptr;
  uint64_t *directPages = nullptr;
  baldur_dp_direct::Windows directWindows{};
  IOMemoryDescriptor *directHeld[baldur_dp_direct::kWindows]{};
  baldur_dp_direct::Latch directLatch{};
  bool directLatchPending = false;
  bool directBad = false;
  int directPendingWindow = -1;
  int directShown = -1;
  uint32_t directMapped = 0;
  uint32_t directFaultsSeen = 0;

  // External display consumer subscription (protected by queueLock, ALWAYS delivered outside workLock & queueLock).
  DisplaySubscription subscription{};
  bool displayCatchupPending = false;

  static IOReturn sleepWakeEntry(void *target, void *, UInt32 messageType, IOService *,
                                 void *messageArgument, vm_size_t)
  {
    auto *self = static_cast<Sm8750Dp *>(target);
    if (!self || !self->baldurMode || !self->queueLock) return kIOReturnSuccess;
    auto *pmNote = static_cast<IOPowerStateChangeNotification *>(messageArgument);
    sm8750dp::baldur::DpPmCallbackAction act{};
    bool kick = false;
    switch (messageType) {
      case kIOMessageSystemWillSleep:
      case kIOMessageSystemWillPowerOff:
      case kIOMessageSystemWillRestart:
        IOLockLock(self->queueLock);
        act = self->sleepPm.onWillSleep(pmNote ? pmNote->powerRef : nullptr, self->lastLinkActive);
        kick = act.kickWorker;
        IOLockUnlock(self->queueLock);
        if (act.needAck && pmNote) pmNote->returnValue = sm8750dp::baldur::BaldurDpSleep::kSleepAckUs;
        break;
      case kIOMessageSystemWillNotSleep:
      case kIOMessageSystemHasPoweredOn:
        IOLockLock(self->queueLock);
        act = self->sleepPm.onWake();
        // Drain any hotplug, initial survey, or display catchup queued while sleeping.
        kick = act.kickWorker || self->portQueue.pending() || self->initialSurveyPending || self->displayCatchupPending;
        IOLockUnlock(self->queueLock);
        break;
      default:
        return kIOReturnSuccess;
    }
    if (act.staleRef) acknowledgeSleepWakeNotification(act.staleRef);
    if (kick && self->workCall) thread_call_enter(self->workCall);
    return kIOReturnSuccess;
  }

  // Non-blocking callback invoked by BaldurPower (Sm8750AdspContract.h rule 2: never sleep/MMIO here).
  static void event(void *ctx, const Sm8750PortEvent *raw)
  {
    auto *self = static_cast<Sm8750Dp *>(ctx);
    if (!self || !raw) return;

    if (!self->baldurMode) {
      const PortEvent e = sm8750dp::decodePortEvent(raw->data, raw->length);
      if (!e.valid) return;
      auto &state = self->ports[e.port];
      sm8750dp::portStep(state, e);
      const auto plan = sm8750dp::plugPlan(state);
      self->setProperty("HPD", state.hpd ? kOSBooleanTrue : kOSBooleanFalse);
      self->setProperty("AltMode", state.dp ? kOSBooleanTrue : kOSBooleanFalse);
      self->setProperty("LaneCount", plan.lanes, 32);
      self->setProperty("Orientation", state.orientation, 32);
      const auto mux = sm8750dp::wcdPlan(state.dp, plan.usb3, state.orientation);
      self->setProperty("SBUPlanValid", (mux.valid && (!state.dp || plan.drive)) ? kOSBooleanTrue : kOSBooleanFalse);
      return;
    }

    if (raw->length > sm8750dp::kNotifyBytes) return;
    const PortEvent ev = sm8750dp::decodePortEvent(raw->data, raw->length);
    if (!ev.valid) return;
    IOLockLock(self->queueLock);
    const bool dispatchNow = self->sleepPm.notePortEvent(ev);
    bool pushed = false;
    if (dispatchNow) {
      pushed = self->portQueue.push(ev);
      self->totalEvents = self->portQueue.received;
      self->droppedEvents = self->portQueue.dropped;
    }
    IOLockUnlock(self->queueLock);

    if (pushed && self->workCall) thread_call_enter(self->workCall);
  }

  static void workerEntry(thread_call_param_t p0, thread_call_param_t)
  {
    auto *self = static_cast<Sm8750Dp *>(p0);
    if (self) self->processPendingWork();
  }

  void notifyDisplayIfChanged(bool forceCatchup)
  {
    DisplaySubscription::Notice notice{};
    IOLockLock(workLock);
    const uint32_t gen = engine.generation();
    const uint8_t state = engine.displayState();
    IOLockLock(queueLock);
    notice = subscription.capture(gen, state, forceCatchup && state != baldurdp::kDisconnected);
    IOLockUnlock(queueLock);
    IOLockUnlock(workLock);

    subscription.deliver(notice);
  }

  void processPendingWork()
  {
    if (!engineAttached || !workLock || !queueLock) return;

    for (;;) {
      bool doSleepTeardown = false;
      bool doResume = false;
      bool doSurvey = false;
      bool doCatchup = false;
      PortEvent ev{};
      PortEvent resumeEv{};
      bool reprobe = false;
      bool hasItem = false;

      IOLockLock(queueLock);
      if (sleepPm.takeTeardown()) {
        doSleepTeardown = true;
      } else if (sleepPm.sleeping) {
        // Parked asleep: defer normal port events until kIOMessageSystemHasPoweredOn.
      } else if (sleepPm.takeResume(resumeEv)) {
        doResume = true;
      } else if (initialSurveyPending) {
        doSurvey = true;
        initialSurveyPending = false;
      } else if (portQueue.pending()) {
        hasItem = true;
      } else if (displayCatchupPending) {
        doCatchup = true;
        displayCatchupPending = false;
      }
      IOLockUnlock(queueLock);

      if (!doSleepTeardown && !doResume && !doSurvey && !hasItem && !doCatchup) break;

      if (doSleepTeardown) {
        directReleaseWindows(true);
        IOLockLock(workLock);
        IOLog("Sm8750Dp(baldur): system will sleep -> tearing down active DP link\n");
        engine.forceDisconnect();
        engine.markDirectSmmuNeedsVerify();
        __atomic_store_n(&cachedFramePeriodNs, 0u, __ATOMIC_RELEASE);
        IOLockLock(queueLock);
        lastLinkActive = false;
        void *ackRef = sleepPm.finishTeardown();
        IOLockUnlock(queueLock);
        publishState();
        IOLockUnlock(workLock);
        notifyDisplayIfChanged(false);
        if (ackRef) acknowledgeSleepWakeNotification(ackRef);
        continue;
      }

      if (doResume) {
        IOLockLock(workLock);
        engine.markDirectSmmuNeedsVerify();
        IOLockUnlock(workLock);
        IOLockLock(queueLock);
        const bool pushed = portQueue.push(resumeEv);
        if (pushed) {
          totalEvents = portQueue.received;
          droppedEvents = portQueue.dropped;
        }
        IOLockUnlock(queueLock);
        IOLog("Sm8750Dp(baldur): system woke -> scheduling DP link retrain & SMMU re-verify (port=%u pin=%u orient=%u)\n",
              resumeEv.port, resumeEv.pin, resumeEv.orientation);
        continue;
      }

      if (doSurvey) {
        IOLockLock(workLock);
        const SurveySnapshot s = engine.survey();
        IOLog("Sm8750Dp(baldur): L%u survey mdss_gdsc=%u int2=%u ahb=%u mdp=%u(rcg=0x%x pll0=L:0x%x/u:0x%x/%ukHz) "
              "aux=%u link=%u pxl0=%u qmp_gdsc=%u qmp_aux=%u ref=%u mdss_rev=0x%x ctl0_intf=0x%x pp0=0x%x i1=cfg2:0x%x/mux:0x%x "
              "dp_ver=0x%x vig0_op=0x%x vig1_xy=0x%x lm1_op=0x%x vbif=0x%x/0x%x/m:0x%x/q:0x%x "
              "smmu=%u(smr%u:0x%x/s2:0x%x/cb%u/cbar:0x%x/sctlr:0x%x/fsr:0x%x/far:0x%llx) fsa=%u(id=0x%02x en=0x%02x sel=0x%02x)\n",
              baldurLevel,
              s.gates.mdssGdscOn(), s.gates.int2GdscOn(), s.gates.mdssAhbOn(), s.gates.mdssMdpOn(),
              s.mdpRcgCfg, s.pll0LVal, s.pll0UserCtl, s.mdpClkKhz,
              s.gates.dpAuxOn(), s.gates.dpLinkOn(), s.gates.dpPixel0On(),
              s.gates.usb3PhyGdscOn(), s.gates.usb3PhyAuxOn(), s.gates.usb3ClkrefOn(),
              s.mdssHwRev, s.ctl0IntfActive, s.pp0PpbFifo, s.intf1Cfg2, s.intf1Mux, s.dpHwVersion,
              s.vig0OpMode, s.vig1OutXy, s.lm1OpMode,
              s.vbifRdLim0, s.vbifRdLim1, s.vbifMem0, s.vbifQosRp0,
              s.smmu.valid, s.smmu.smrIdx, s.smmu.smr, s.smmu.s2cr, s.smmu.bank,
              s.smmu.cbar, s.smmu.sctlr, s.smmu.fsr, static_cast<unsigned long long>(s.smmu.far),
              s.fsa.ok, s.fsa.deviceId, s.fsa.enable, s.fsa.select);
        publishState();
        IOLockUnlock(workLock);
        continue;
      }

      if (hasItem) {
        IOLockLock(workLock);
        if (engine.busy()) {
          // Defer queued port events until Commit/Abort finishes the active mode transaction.
          IOLockUnlock(workLock);
          break;
        }
        IOLockLock(queueLock);
        const bool popped = portQueue.pop(ev, reprobe);
        IOLockUnlock(queueLock);
        if (!popped) {
          IOLockUnlock(workLock);
          continue;
        }
        if (reprobe) {
          IOLockUnlock(workLock);
          directReleaseWindows(true);
          IOLockLock(workLock);
          engine.forceDisconnect();
          engine.markDirectSmmuNeedsVerify();
        }
        const EngineStatus st = engine.handlePortEvent(ev);
        if (st == EngineStatus::Idle) {
          engine.markDirectSmmuNeedsVerify();
          __atomic_store_n(&cachedFramePeriodNs, 0u, __ATOMIC_RELEASE);
        } else if (st == EngineStatus::StreamingDpu && engine.activeMode().refresh16_16) {
          const uint64_t periodNs = (1000000000ull << 16) / engine.activeMode().refresh16_16;
          __atomic_store_n(&cachedFramePeriodNs, uint32_t(periodNs), __ATOMIC_RELEASE);
        }
        IOLockLock(queueLock);
        portQueue.processed();
        lastLinkActive = (st != EngineStatus::Idle && st != EngineStatus::SurveyOnly);
        IOLockUnlock(queueLock);
        const auto &caps = engine.receiverCaps();
        const auto &la = engine.lastActiveStream();
        const auto &td = engine.trainDiag();
        IOLog("Sm8750Dp(baldur): port=%u svid=0x%04x mux=%u orient=%u pin=%u hpd=%u irq=%u -> %s "
              "(gen=%u link=%ukHz x%u modes=%u hp=%u edid=%u phy=%u stm=%u caps=0x%02x/%ukHz/x%u dual_lm=%u wide=%u)\n",
              ev.port, ev.svid, ev.mux, ev.orientation, ev.pin, ev.hpd, ev.irq,
              sm8750dp::baldur::engineStatusName(st),
              engine.generation(), engine.activeLink().rateKhz, engine.activeLink().lanes,
              unsigned(engine.modes().count),
              unsigned(engine.lastHotplugStatus()), unsigned(engine.lastEdidStatus()),
              unsigned(engine.lastPhyStage()), unsigned(engine.lastStreamStage()),
              caps.revision, caps.maxRateKhz, caps.maxLanes,
              engine.dualLmActive(), engine.wideBusActive());
        if (st == EngineStatus::TrainFailed || (td.retries > 0 && (st == EngineStatus::StreamingDpu || st == EngineStatus::StreamingTpg))) {
          IOLog("Sm8750Dp(baldur): train d0=%u/%u(0x%02x->0x%02x) att=%u ret=%u fb=%u pat=%u tps1=%u cr=%u eq=%u "
                "sw=%u pe=%u r=%u->%ukHz/x%u aux_err=%u(%u) f=%02x%02x%02x%02x%02x%02x l=%02x%02x%02x%02x%02x%02x\n",
                td.d0Attempted, td.d0Ok, td.d0Before, td.d0After,
                td.attempts, td.retries, td.eqFallback, td.lastPattern, td.tps1Ready,
                td.crEverPassed, td.sawEq, td.lastSwing, td.lastPre,
                td.firstRateKhz, td.lastRateKhz, td.lastLanes,
                td.auxErrors, td.lastAuxStatus,
                td.firstStatus[0], td.firstStatus[1], td.firstStatus[2],
                td.firstStatus[3], td.firstStatus[4], td.firstStatus[5],
                td.lastStatus[0], td.lastStatus[1], td.lastStatus[2],
                td.lastStatus[3], td.lastStatus[4], td.lastStatus[5]);
        }
        const auto &pd = engine.phyDump();
        if (pd.valid && (st == EngineStatus::TrainFailed || st == EngineStatus::StreamingDpu || st == EngineStatus::StreamingTpg)) {
          char phyBuf[768];
          formatPhyDump(pd, phyBuf, sizeof(phyBuf));
          IOLog("Sm8750Dp(baldur): phy %s\n", phyBuf);
        }
        if (st == EngineStatus::StreamingDpu || st == EngineStatus::StreamingTpg) {
          IOLog("Sm8750Dp(baldur): stream %ux%u@%uHz fb=0x%x(%ux%u/%u) link=%ukHz/x%u dual_lm=%u wide=%u tpg=%u ml_rdy=%u "
                "ml=0x%x p0_10=0x%x tu=0x%x vb=0x%x vb2=0x%x pxl0=0x%x/%x/%x ldiv=0x%x dp_sel=0x%x "
                "pp=0x%x/0x%x i0=0x%x/mux:0x%x/st:0x%x/fc:%u(+%u/50ms)/lc:%u ur=%u(y=%u) vs=%u "
                "ctl1=fl:0x%x/m:0x%x dma=0x%x/0x%x smmu=cb%u/sctlr:0x%x/fsr:0x%x/far:0x%llx/rec:%u\n",
                la.modeW, la.modeH, la.modePixelHz, la.fbIova, la.fbW, la.fbH, la.fbStride,
                la.linkRateKhz, la.lanes, la.dualLm, la.wideBus, la.tpg, la.mainlinkReady,
                la.dpMainlinkCtrl, la.dpP0TimingEn, la.tuReg, la.vbReg, la.vb2Reg,
                la.pxl0Cfg, la.pxl0M, la.pxl0N, la.linkDiv, la.dpPhySel,
                la.pp2PpbFifo, la.pp3PpbFifo, la.intf0Cfg2, la.intf0Mux,
                la.intf0Status, la.intf0FrameCount, la.intf0FrameDelta, la.intf0LineCount,
                la.intf0Underrun, la.intf0UrLine, la.intf0Vsync, la.ctl1Flush, la.ctl1Master,
                la.dma0CurAddr, la.dma1CurAddr,
                la.smmu.bank, la.smmu.sctlr, la.smmu.fsr, static_cast<unsigned long long>(la.smmu.far),
                la.smmuRecovered);
        }
        publishState();
        IOLockUnlock(workLock);
        if (st == EngineStatus::Idle) directReleaseWindows(true);
        notifyDisplayIfChanged(false);
        continue;
      }

      if (doCatchup) {
        notifyDisplayIfChanged(true);
      }
    }
  }

  static void formatPhyDump(const PhyDumpSnapshot &pd, char *buf, size_t cap)
  {
    if (!pd.valid) {
      snprintf(buf, cap,
               "boot=%u(m:%x/r:%x/pd:%x/tc:%x/ov:%x|c:%x/pd:%x/m:%x/st:%x|cmn:%x/cr:%x)",
               pd.bootValid, pd.bootComMode, pd.bootComSwReset, pd.bootComPd, pd.bootComTypec, pd.bootComOvrd,
               pd.bootPhyCfg, pd.bootPhyPd, pd.bootPhyMode, pd.bootPhySt, pd.bootSdCmn, pd.bootSdCReady);
      return;
    }
    snprintf(buf, cap,
             "boot=%u(%x/%x/%x/%x/%x|%x/%x/%x/%x|%x/%x) pre=%u(%x/%x/%x/%x/%x/%x) "
             "p#%u o=%u pin=%u %u/x%u tps1=%u pk=%u/%u "
             "com=%x/%x/%x/%x/%x/%x phy=%x/%x/%x/%x/%x/%x/%x sd=%x/%x/%x/%x "
             "txA=%x/%x/%x/%x/%x txB=%x/%x/%x/%x/%x "
             "cc=lr:%x/%x ld:%x lc:%x/%x pr:%x/%x ref:%x "
             "dp=ml:%x st:%x cfg:%x lm:%x rdy:%x phy:%x clk:%x/%x",
             pd.bootValid, pd.bootComMode, pd.bootComSwReset, pd.bootComPd, pd.bootComTypec, pd.bootComOvrd,
             pd.bootPhyCfg, pd.bootPhyPd, pd.bootPhyMode, pd.bootPhySt, pd.bootSdCmn, pd.bootSdCReady,
             pd.preValid, pd.preComMode, pd.preComPd, pd.preComOvrd, pd.prePhyPd, pd.preTxABias, pd.preTxBBias,
             pd.plugCount, pd.orientation, pd.pin, pd.rateKhz, pd.lanes, pd.tps1Ready,
             pd.linkRcgParkOk, pd.pixel0RcgParkOk,
             pd.comMode, pd.comSwReset, pd.comPd, pd.comSwi, pd.comTypec, pd.comOvrd,
             pd.phyCfg, pd.phyCfg1, pd.phyPd, pd.phyMode, pd.phyVcoDiv, pd.phySt, pd.phySpare0,
             pd.sdCmn, pd.sdCReady, pd.sdResetSm, pd.sdBiasEn,
             pd.txADrv, pd.txAEmp, pd.txABias, pd.txAHz, pd.txAPol,
             pd.txBDrv, pd.txBEmp, pd.txBBias, pd.txBHz, pd.txBPol,
             pd.ccLinkRcgCmd, pd.ccLinkRcgCfg, pd.ccLinkDiv, pd.ccLinkCbcr, pd.ccLinkIntfCbcr,
             pd.ccPxlRcgCmd, pd.ccPxlRcgCfg, pd.tcsrUsb3Ref,
             pd.dpMlCtrl, pd.dpStateCtrl, pd.dpCfgCtrl, pd.dpLaneMap, pd.dpMlReady,
             pd.dpAhbPhyCtrl, pd.dpAhbClkCtrl, pd.dpAhbClkActive);
  }

  void setStrProperty(const char *key, const char *val)
  {
    OSString *s = OSString::withCString(val);
    if (s) {
      setProperty(key, s);
      s->release();
    }
  }

  void publishState()
  {
    if (!engineAttached) return;
    const auto &st = engine.portState();
    const auto &s = engine.lastSurvey();
    const auto &f = engine.lastFsa();
    const auto link = engine.activeLink();
    const auto &mode = engine.activeMode();
    const auto plan = sm8750dp::baldur::fsa4480Plan(st.dp, st.pin, st.orientation);
    const auto pin = sm8750dp::pinInfo(st.pin);

    setProperty("BaldurDpLevel", baldurLevel, 32);
    setProperty("BaldurDpTpg", baldurTpg ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BaldurDpRgb10", baldurRgb10 ? kOSBooleanTrue : kOSBooleanFalse);
    const uint32_t activeBpc = engine.activeFormat() == baldurdp::kRgb10 ? 10u
                             : engine.activeFormat() == baldurdp::kRgb8 ? 8u : 0u;
    setProperty("BaldurDpActiveBpc", activeBpc, 32);
    setStrProperty("BaldurDpState", sm8750dp::baldur::engineStatusName(engine.status()));
    setProperty("HPD", st.hpd ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("AltMode", st.dp ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("LaneCount", st.dp && pin.supported ? pin.lanes : 0u, 32);
    setProperty("Orientation", st.orientation, 32);
    setProperty("PinAssignment", st.pin, 32);
    setProperty("PortEvents", totalEvents, 32);
    setProperty("PortEventsDropped", droppedEvents, 32);
    setProperty("SBUPlanValid", plan.valid ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BaldurDpModeCount", uint32_t(engine.modes().count), 32);
    setProperty("BaldurDpEdidBytes", engine.edidLength(), 32);
    setProperty("BaldurDpHwVersion", engine.dpHwVersion(), 32);
    setProperty("BaldurDpDpuActive", engine.dpuActive() ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BaldurDpDualLm", engine.dualLmActive() ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BaldurDpWideBus", engine.wideBusActive() ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BaldurDpTpgActive", engine.tpgActive() ? kOSBooleanTrue : kOSBooleanFalse);
    {
      char pmBuf[128];
      IOLockLock(queueLock);
      snprintf(pmBuf, sizeof(pmBuf), "sleeping=%u sleeps=%u wakes=%u teardowns=%u resumes=%u",
               sleepPm.sleeping ? 1u : 0u, sleepPm.sleeps, sleepPm.wakes,
               sleepPm.teardowns, sleepPm.resumes);
      IOLockUnlock(queueLock);
      setStrProperty("BaldurDpPm", pmBuf);
    }

    char buf[768];
    const auto &caps = engine.receiverCaps();
    const auto &td = engine.trainDiag();
    if (td.valid || td.d0Attempted || td.auxErrors) {
      snprintf(buf, sizeof(buf),
               "gen=%u idx=%u hp=%u edid=%u phy=%u stm=%u s6=0x%x q=%u caps=0x%02x/%ukHz/x%u enh=%u eq=%u ds=%u dual_lm=%u wide=%u "
               "d0=%u(0x%02x->0x%02x) tr=att:%u/ret:%u/fb:%u/pat:%u/tps1:%u/cr:%u/eq:%u/sw:%u/pe:%u/r:%u->%u/x%u/aux:%u(%u) "
               "f:%02x%02x%02x%02x%02x%02x l:%02x%02x%02x%02x%02x%02x",
               engine.generation(), engine.activeModeIndex(),
               unsigned(engine.lastHotplugStatus()), unsigned(engine.lastEdidStatus()),
               unsigned(engine.lastPhyStage()), unsigned(engine.lastStreamStage()),
               engine.lastStm6Flags(), engine.quarantined() ? 1u : 0u,
               caps.revision, caps.maxRateKhz, caps.maxLanes,
               caps.enhancedFraming, unsigned(caps.eqPattern), unsigned(caps.downstream),
               engine.dualLmActive(), engine.wideBusActive(),
               td.d0Ok, td.d0Before, td.d0After,
               td.attempts, td.retries, td.eqFallback, td.lastPattern, td.tps1Ready,
               td.crEverPassed, td.sawEq, td.lastSwing, td.lastPre,
               td.firstRateKhz, td.lastRateKhz, td.lastLanes,
               td.auxErrors, td.lastAuxStatus,
               td.firstStatus[0], td.firstStatus[1], td.firstStatus[2],
               td.firstStatus[3], td.firstStatus[4], td.firstStatus[5],
               td.lastStatus[0], td.lastStatus[1], td.lastStatus[2],
               td.lastStatus[3], td.lastStatus[4], td.lastStatus[5]);
    } else {
      snprintf(buf, sizeof(buf),
               "gen=%u idx=%u hp=%u edid=%u phy=%u stm=%u caps=0x%02x/%ukHz/x%u enh=%u eq=%u ds=%u dual_lm=%u wide=%u",
               engine.generation(), engine.activeModeIndex(),
               unsigned(engine.lastHotplugStatus()), unsigned(engine.lastEdidStatus()),
               unsigned(engine.lastPhyStage()), unsigned(engine.lastStreamStage()),
               caps.revision, caps.maxRateKhz, caps.maxLanes,
               caps.enhancedFraming, unsigned(caps.eqPattern), unsigned(caps.downstream),
               engine.dualLmActive(), engine.wideBusActive());
    }
    setStrProperty("BaldurDpDetail", buf);

    const auto &pd = engine.phyDump();
    if (pd.bootValid || pd.valid) {
      formatPhyDump(pd, buf, sizeof(buf));
      setStrProperty("BaldurDpPhyDump", buf);
    }

    snprintf(buf, sizeof(buf),
             "mdss_gdsc=%u int2=%u ahb=%u mdp=%u(rcg=0x%x/L:0x%x/a:0x%x/u:0x%x/%ukHz) aux=%u link=%u pxl0=%u "
             "qmp_gdsc=%u qmp_aux=%u ref=%u mdss_rev=0x%x dp_sel=0x%x ctl0_intf=0x%x ctl1_intf=0x%x pp0=0x%x "
             "i1=0x%x/mux:0x%x dp_ver=0x%x vig0=0x%x/%u/0x%x/0x%x/op:0x%x vig1_xy=0x%x lm1_op=0x%x "
             "vbif=0x%x/0x%x/0x%x/0x%x smmu=%u(smr%u:0x%x/s2:0x%x/cb%u/cbar:0x%x/sctlr:0x%x/tcr:0x%x/tt:0x%llx/fsr:0x%x/far:0x%llx)",
             s.gates.mdssGdscOn(), s.gates.int2GdscOn(), s.gates.mdssAhbOn(), s.gates.mdssMdpOn(),
             s.mdpRcgCfg, s.pll0LVal, s.pll0AlphaVal, s.pll0UserCtl, s.mdpClkKhz,
             s.gates.dpAuxOn(), s.gates.dpLinkOn(), s.gates.dpPixel0On(),
             s.gates.usb3PhyGdscOn(), s.gates.usb3PhyAuxOn(), s.gates.usb3ClkrefOn(),
             s.mdssHwRev, s.mdpDpPhyIntfSel, s.ctl0IntfActive, s.ctl1IntfActive, s.pp0PpbFifo,
             s.intf1Cfg2, s.intf1Mux, s.dpHwVersion,
             s.vig0Addr, s.vig0Stride, s.vig0Format, s.vig0Unpack, s.vig0OpMode,
             s.vig1OutXy, s.lm1OpMode, s.vbifRdLim0, s.vbifRdLim1, s.vbifMem0, s.vbifQosRp0,
             s.smmu.valid, s.smmu.smrIdx, s.smmu.smr, s.smmu.s2cr, s.smmu.bank,
             s.smmu.cbar, s.smmu.sctlr, s.smmu.tcr, static_cast<unsigned long long>(s.smmu.ttbr0),
             s.smmu.fsr, static_cast<unsigned long long>(s.smmu.far));
    setStrProperty("BaldurDpSurvey", buf);

    const auto &la = engine.lastActiveStream();
    if (la.valid) {
      snprintf(buf, sizeof(buf),
               "%ux%u@%uHz fb=0x%x(%ux%u/%u) %ukHz/x%u dual=%u wide=%u tpg=%u ml=%u(0x%x) p0_10=0x%x tu=0x%x vb=0x%x vb2=0x%x "
               "pxl0=0x%x/%x/%x ldiv=0x%x sel=0x%x pp=0x%x/0x%x i0=0x%x/mux:0x%x/0x%x/%u(+%u)/%u ur=%u(y=%u) vs=%u "
               "ctl1=0x%x/m:0x%x dma=0x%x/0x%x smmu=cb%u/sctlr:0x%x/fsr:0x%x/far:0x%llx/rec:%u",
               la.modeW, la.modeH, la.modePixelHz, la.fbIova, la.fbW, la.fbH, la.fbStride,
               la.linkRateKhz, la.lanes, la.dualLm, la.wideBus, la.tpg, la.mainlinkReady, la.dpMainlinkCtrl, la.dpP0TimingEn,
               la.tuReg, la.vbReg, la.vb2Reg, la.pxl0Cfg, la.pxl0M, la.pxl0N, la.linkDiv, la.dpPhySel,
               la.pp2PpbFifo, la.pp3PpbFifo, la.intf0Cfg2, la.intf0Mux,
               la.intf0Status, la.intf0FrameCount, la.intf0FrameDelta, la.intf0LineCount,
               la.intf0Underrun, la.intf0UrLine, la.intf0Vsync, la.ctl1Flush, la.ctl1Master,
               la.dma0CurAddr, la.dma1CurAddr,
               la.smmu.bank, la.smmu.sctlr, la.smmu.fsr, static_cast<unsigned long long>(la.smmu.far),
               la.smmuRecovered);
      setStrProperty("BaldurDpLastActive", buf);
    }

    snprintf(buf, sizeof(buf), "ok=%u id=0x%02x en=0x%02x sel=0x%02x st=0x%02x",
             f.ok, f.deviceId, f.enable, f.select, f.status1);
    setStrProperty("BaldurDpFsa4480", buf);

    if (link.lanes) {
      snprintf(buf, sizeof(buf), "%ukHz x%u", link.rateKhz, link.lanes);
    } else {
      snprintf(buf, sizeof(buf), "none");
    }
    setStrProperty("BaldurDpLink", buf);

    if (mode.pixelHz) {
      snprintf(buf, sizeof(buf), "%ux%u@%u.%02uHz (%uHz)",
               mode.horizontal.active, mode.vertical.active,
               mode.refresh16_16 >> 16, ((mode.refresh16_16 & 0xffffu) * 100u) >> 16,
               mode.pixelHz);
    } else {
      snprintf(buf, sizeof(buf), "none");
    }
    setStrProperty("BaldurDpMode", buf);

    {
      const auto &sm = engine.directSmmu();
      snprintf(buf, sizeof(buf),
               "level=%u active=%u bank=%u asid=%u pa=%u mapped=%u faults=%u reprog=%u bad=%u why=%s",
               directLevel(), sm.active() ? 1u : 0u, sm.bank, sm.asid, sm.paBits, directMapped,
               engine.directFaults(), sm.reprograms, directBad ? 1u : 0u,
               sm.why ? sm.why : "ok");
      setStrProperty("BaldurDpDirect", buf);
      setProperty("BaldurDpClock", __atomic_load_n(&gBaldurDpClockEnabled, __ATOMIC_RELAXED), 32);
      const auto &snd = engine.sound();
      snprintf(buf, sizeof(buf), "mode=%u offer=%u on=%u known=%u",
               unsigned(snd.mode), snd.offer.enough() ? 1u : 0u,
               snd.on ? 1u : 0u, snd.known ? 1u : 0u);
      setStrProperty("BaldurDpAudio", buf);
    }

    if (engine.edidLength() > 0) {
      OSData *edidData = OSData::withBytes(engine.edidRaw(), engine.edidLength());
      if (edidData) {
        setProperty("BaldurDpEdid", edidData);
        edidData->release();
      }
    } else {
      removeProperty("BaldurDpEdid");
    }
  }

 public:
  bool start(IOService *provider) override
  {
    uint32_t dpArg = 0;
    PE_parse_boot_argn("baldur-dp", &dpArg, sizeof(dpArg));
    if (dpArg == 0) {
      uint32_t baldurSkip = 0;
      if (PE_parse_boot_argn("baldur-skip-legacy", &baldurSkip, sizeof(baldurSkip)) && baldurSkip) return false;
      if (!IOService::start(provider)) return false;
      static const Sm8750PortClient legacyClient = {event};
      if (sm8750_port_events(&legacyClient, this) < 0) return false;
      retain(); // PortEvents has no unregister API; callback owner is resident.
      registerService();
      return true;
    }

    if (!IOService::start(provider)) return false;

    baldurMode = true;
    baldurLevel = dpArg > 4u ? 4u : dpArg;
    static uint32_t nextServiceId = 0;
    serviceId = __atomic_add_fetch(&nextServiceId, 1u, __ATOMIC_RELAXED);
    if (!serviceId) serviceId = __atomic_add_fetch(&nextServiceId, 1u, __ATOMIC_RELAXED);
    uint32_t tpgArg = 0, maxWArg = 0, rgb10Arg = 0;
    uint32_t directArg = 1u, clockArg = 1u, audioArg = 0u, audioProbeArg = 0u;
    PE_parse_boot_argn("baldur-dp-tpg", &tpgArg, sizeof(tpgArg));
    PE_parse_boot_argn("baldur-dp-max-w", &maxWArg, sizeof(maxWArg));
    PE_parse_boot_argn("baldur-dp-rgb10", &rgb10Arg, sizeof(rgb10Arg));
    PE_parse_boot_argn("baldur-dp-direct", &directArg, sizeof(directArg));
    PE_parse_boot_argn("baldur-dp-clock", &clockArg, sizeof(clockArg));
    PE_parse_boot_argn("baldur-dp-audio", &audioArg, sizeof(audioArg));
    PE_parse_boot_argn("baldur-dp-audio-probe", &audioProbeArg, sizeof(audioProbeArg));
    baldurTpg = (tpgArg != 0);
    baldurRgb10 = (rgb10Arg != 0);
    if (directArg > 2u) directArg = 0u;
    __atomic_store_n(&gBaldurDpDirectLevel, directArg, __ATOMIC_RELAXED);
    __atomic_store_n(&gBaldurDpClockEnabled, clockArg ? 1u : 0u, __ATOMIC_RELAXED);

    ScanoutConfig scanCfg{};
    uint32_t fbIova = 0, fbW = 0, fbH = 0, fbStride = 0;
    if (PE_parse_boot_argn("baldur-dp-fb", &fbIova, sizeof(fbIova)) && fbIova) scanCfg.fbIova = fbIova;
    if (PE_parse_boot_argn("baldur-dp-fb-w", &fbW, sizeof(fbW))) scanCfg.fbWidth = fbW;
    if (PE_parse_boot_argn("baldur-dp-fb-h", &fbH, sizeof(fbH))) scanCfg.fbHeight = fbH;
    if (PE_parse_boot_argn("baldur-dp-fb-stride", &fbStride, sizeof(fbStride))) scanCfg.fbStride = fbStride;

    if (!hal.init()) {
      IOLog("Sm8750Dp(baldur): failed to map SM8850 MMIO windows\n");
      hal.close();
      return false;
    }

    queueLock = IOLockAlloc();
    workLock = IOLockAlloc();
    directLock = IOLockAlloc();
    workCall = thread_call_allocate(workerEntry, this);
    if (!queueLock || !workLock || !directLock || !workCall) {
      IOLog("Sm8750Dp(baldur): failed to allocate worker resources\n");
      cleanupResources();
      return false;
    }

    engine.attach(hal);
    engineAttached = true;
    engine.setLevel(static_cast<EngineLevel>(baldurLevel));
    engine.setTpg(baldurTpg);
    engine.setRgb10(baldurRgb10);
    engine.setMaxWidth(maxWArg);
    engine.setScanoutConfig(scanCfg);
    if (baldurLevel >= 4u && !baldurTpg && directArg >= 1u) {
      if (initDirectTable()) {
        hal.setDirectTableView(directTable.word, directTable.pa,
                               uint64_t(baldur_dp_direct::kTablePages) * baldur_dp_direct::kPage);
        engine.setDirectTablePa(directTable.pa);
        engine.setDirectEnabled(true);
        IOLog("Sm8750Dp(baldur): direct scan-out table at %#llx (%u x %u MiB windows, level=%u)\n",
              static_cast<unsigned long long>(directTable.pa),
              baldur_dp_direct::kWindows, baldur_dp_direct::kWindowBytes >> 20, directArg);
      } else {
        IOLog("Sm8750Dp(baldur): direct scan-out table alloc failed; falling back to memcpy\n");
      }
    }
    if (audioArg >= 1u) {
      const auto aMode = audioProbeArg ? sm8750dp::baldur::DpAudioMode::ProbeOnly
                                       : sm8750dp::baldur::DpAudioMode::Active;
      engine.setAudioMode(aMode);
      engine.setAudioSink({nullptr, dpAudioSinkOpen, dpAudioSinkClose});
      IOLog("Sm8750Dp(baldur): DP audio opted in (baldur-dp-audio=%u, probe=%u)\n",
            audioArg, audioProbeArg ? 1u : 0u);
    } else {
      engine.setAudioMode(sm8750dp::baldur::DpAudioMode::Off);
    }
    registerBaldurDpSysctls();
    initialSurveyPending = true;

    static const Sm8750PortClient baldurClient = {event};
    const int regRc = sm8750_port_events(&baldurClient, this);
    if (regRc < 0) {
      IOLog("Sm8750Dp(baldur): sm8750_port_events registration returned %d (continuing with survey only)\n", regRc);
    } else {
      retain(); // PortEvents has no unregister API; callback owner is resident.
    }

    sleepNotifier = registerSleepWakeInterest(&Sm8750Dp::sleepWakeEntry, this);
    IOLog("Sm8750Dp(baldur): S2idle sleep/wake handler %s\n", sleepNotifier ? "armed" : "unavailable");

    __atomic_store_n(&sInstance, this, __ATOMIC_RELEASE);
    publishState();
    registerService();
    thread_call_enter(workCall);
    return true;
  }

  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                void *param1, void *param2, void *param3, void *param4) override
  {
    // The beam's position on INTF param2, for NativeGopDisplay's copies: once per frame, so no workLock (a link training holds it
    // for long). MDSS is only read while its GDSC and AHB clock are up; the one write turns INTF_FRAME_COUNT / INTF_LINE_COUNT on.
    if (baldurMode && functionName && engineAttached && param1 && functionName->isEqualTo(gopbeam::kFnScanLine)) {
      using namespace sm8750dp::baldur;
      auto *out = static_cast<gopbeam::ScanLine *>(param1);
      *out = {};
      const uintptr_t which = reinterpret_cast<uintptr_t>(param2);
      if (which != gopbeam::kIntfDp && which != gopbeam::kIntfPanel) return kIOReturnBadArgument;
      ClockGates g{};
      g.dispMdssGdsc = hal.rdDispCc(kCcMdssGdsc);
      g.dispAhb = hal.rdDispCc(kCcAhb);
      if (!g.canAccessMdss()) return kIOReturnNotReady;
      const uint32_t intf = which == gopbeam::kIntfPanel ? kIntf1 : kIntf0;
      if (!(hal.rdMdss(intf + kIntfTimingEn) & 1u)) return kIOReturnNotReady;
      if (which == gopbeam::kIntfPanel && (hal.rdMdss(intf + kIntfCountEn) & 3u) != 3u) hal.wrMdss(intf + kIntfCountEn, 0x3u);
      const uint32_t hTotal = hal.rdMdss(intf + kIntfHsyncCtl) >> 16;
      if (!hTotal) return kIOReturnNotReady;
      const uint32_t end = hal.rdMdss(intf + kIntfDispVEndF0) + 1u;
      out->vTotal = hal.rdMdss(intf + kIntfVsyncPeriodF0) / hTotal;
      out->vStart = hal.rdMdss(intf + kIntfDispVStartF0) / hTotal;
      out->vActive = end / hTotal > out->vStart ? end / hTotal - out->vStart : 0u;
      for (unsigned i = 0; i < 4; ++i) {   // the pair from one frame
        out->frame = hal.rdMdss(intf + kIntfFrameCount);
        out->line = hal.rdMdss(intf + kIntfLineCount) & 0xffffu;
        if (hal.rdMdss(intf + kIntfFrameCount) == out->frame) {
          out->valid = 1;
          break;
        }
      }
      return out->valid ? kIOReturnSuccess : kIOReturnNotReady;
    }
    if (baldurMode && functionName && engineAttached && param1 && param2 &&
        functionName->isEqualTo("BaldurDpRefresh")) {
      return queryRefreshNs(static_cast<uint64_t *>(param1), static_cast<uint64_t *>(param2))
          ? kIOReturnSuccess
          : kIOReturnNotReady;
    }
    if (baldurMode && functionName && engineAttached && directLock && workLock) {
      if (functionName->isEqualTo(baldur_dp_direct::kFnDirectShow) && param1) {
        auto *req = static_cast<baldur_dp_direct::DirectShowRequest *>(param1);
        req->outcome = directShowSurface(static_cast<IOMemoryDescriptor *>(req->memory),
                                         req->offset, req->stride, req->width, req->height,
                                         req->cleanCache != 0);
        return req->outcome == baldur_dp_direct::kDirectShown ? kIOReturnSuccess : kIOReturnNotReady;
      }
      if (functionName->isEqualTo(baldur_dp_direct::kFnDirectLatched) && param1) {
        *static_cast<uint32_t *>(param1) = directCheckLatched() ? 1u : 0u;
        return kIOReturnSuccess;
      }
      if (functionName->isEqualTo(baldur_dp_direct::kFnDirectRelease)) {
        directReleaseWindows(true);
        return kIOReturnSuccess;
      }
      if (functionName->isEqualTo(baldur_dp_direct::kFnDirectStatus) && param1) {
        auto *st = static_cast<baldur_dp_direct::DirectStatus *>(param1);
        IOLockLock(directLock);
        IOLockLock(workLock);
        const auto &sm = engine.directSmmu();
        st->level = directLevel();
        st->active = sm.active() && !directBad ? 1u : 0u;
        st->bank = sm.bank;
        st->asid = sm.asid;
        st->mapped = directMapped;
        st->faults = engine.directFaults();
        st->reprograms = sm.reprograms;
        st->why = sm.why;
        IOLockUnlock(workLock);
        IOLockUnlock(directLock);
        return kIOReturnSuccess;
      }
    }
    if (baldurMode && functionName && engineAttached && workLock) {
      if (functionName->isEqualTo("BaldurDpGetState") && param1) {
        IOLockLock(workLock);
        auto *out = static_cast<BaldurDpPublicState *>(param1);
        out->level = baldurLevel;
        out->status = static_cast<uint32_t>(engine.status());
        out->hpd = engine.portState().hpd ? 1u : 0u;
        out->altMode = engine.portState().dp ? 1u : 0u;
        out->lanes = engine.activeLink().lanes;
        out->rateKhz = engine.activeLink().rateKhz;
        out->modeWidth = engine.activeMode().horizontal.active;
        out->modeHeight = engine.activeMode().vertical.active;
        out->modePixelHz = engine.activeMode().pixelHz;
        out->modeCount = uint32_t(engine.modes().count);
        out->edidBytes = engine.edidLength();
        IOLockUnlock(workLock);
        return kIOReturnSuccess;
      }
      if (functionName->isEqualTo(baldurdp::kFnRegisterDisplay) && param1) {
        auto *reg = static_cast<baldurdp::Registration *>(param1);
        const uintptr_t length = reinterpret_cast<uintptr_t>(param2);
        if (reg->callback) {
          IOLockLock(workLock);
          uint32_t ownerId = ++nextOwnerId;
          if (!ownerId) ownerId = ++nextOwnerId;
          const bool ok = engine.registerDisplay(*reg, length, serviceId, ownerId);
          if (ok) {
            IOLockLock(queueLock);
            subscription.callback = reg->callback;
            subscription.context = reg->context;
            subscription.generation = 0;
            subscription.state = baldurdp::kDisconnected;
            displayCatchupPending = true;
            IOLockUnlock(queueLock);
          }
          IOLockUnlock(workLock);
          if (ok && workCall) thread_call_enter(workCall);
          return ok ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        IOLockLock(workLock);
        const bool owns = engine.ownerMatches(reg->ownerId) && !engine.busy();
        if (owns) {
          IOLockLock(queueLock);
          subscription.detach();
          displayCatchupPending = false;
          IOLockUnlock(queueLock);
        }
        IOLockUnlock(workLock);
        if (!owns) return kIOReturnBadArgument;
        while (!subscription.drained()) IOSleep(1);
        IOLockLock(workLock);
        const bool ok = engine.unregisterDisplay(*reg, length);
        if (ok) publishState();
        IOLockUnlock(workLock);
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
      }
      if (functionName->isEqualTo(baldurdp::kFnGetDisplayInfo) && param1) {
        auto *info = static_cast<BaldurDpDisplayInfo *>(param1);
        const uintptr_t length = reinterpret_cast<uintptr_t>(param2);
        const uint32_t ownerId = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param3));
        auto *preferredOut = static_cast<uint32_t *>(param4);
        IOLockLock(workLock);
        IOLockLock(queueLock);
        const bool pending = portQueue.pending();
        IOLockUnlock(queueLock);
        if (engine.busy() || pending) {
          IOLockUnlock(workLock);
          return kIOReturnBusy;
        }
        const bool ok = engine.populateDisplayInfo(*info, length, ownerId);
        if (ok && preferredOut) *preferredOut = engine.preferredIndex();
        IOLockUnlock(workLock);
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
      }
      if (functionName->isEqualTo(baldurdp::kFnSetMode) && param1 && param3) {
        const auto *req = static_cast<const BaldurDpModeRequest *>(param1);
        const uintptr_t reqLen = reinterpret_cast<uintptr_t>(param2);
        auto *ticket = static_cast<baldurdp::Transaction *>(param3);
        const uintptr_t ticketLen = reinterpret_cast<uintptr_t>(param4);
        IOLockLock(workLock);
        if (ticketLen == sizeof(*ticket) && ticket->eventSequence) {
          IOLockLock(queueLock);
          const bool checkIrq = portQueue.canCheckIrq(ticket->eventSequence);
          const uint32_t irqVer = portQueue.irqVersion();
          IOLockUnlock(queueLock);
          if (checkIrq) {
            const bool healthy = engine.healthyIrq();
            IOLockLock(queueLock);
            portQueue.checkedIrq(ticket->eventSequence, irqVer, healthy);
            IOLockUnlock(queueLock);
          }
        }
        engine.setDirectEnabled(directLevel() >= 1u);
        const bool ok = engine.applyModeRequest(*req, reqLen, *ticket, ticketLen, portQueue);
        if (!ok) {
          const auto &sm = engine.directSmmu();
          IOLog("Sm8750Dp(baldur): setMode rejected op=%u idx=%u fmt=%u gen=%u(cur=%u) why=%s direct=%u(active=%u bank=%u pa=%u idr2=0x%x tcr2=0x%x why=%s)\n",
                req->operation, req->modeIndex, req->format, req->generation, engine.generation(),
                engine.lastPrepareError() ? engine.lastPrepareError() : "unknown",
                directLevel(), sm.active() ? 1u : 0u, sm.bank, sm.paBits, sm.idr2, sm.programmedTcr2,
                sm.why ? sm.why : "ok");
        }
        bool needDrain = false;
        if (!engine.busy()) {
          IOLockLock(queueLock);
          needDrain = portQueue.pending();
          IOLockUnlock(queueLock);
        }
        if (ok && (req->operation == baldurdp::kCommit || req->operation == baldurdp::kAbort ||
                   req->operation == baldurdp::kDiscard)) {
          if (req->operation == baldurdp::kCommit && engine.activeMode().refresh16_16) {
            const uint64_t periodNs = (1000000000ull << 16) / engine.activeMode().refresh16_16;
            __atomic_store_n(&cachedFramePeriodNs, uint32_t(periodNs), __ATOMIC_RELEASE);
          }
          const auto &la = engine.lastActiveStream();
          IOLog("Sm8750Dp(baldur): setMode op=%u idx=%u->%u fmt=%u fb=0x%x(%ux%u/%u) active=%ux%u@%uHz dual=%u wide=%u "
                "fc+%u ur=%u(y=%u) mux=0x%x pp=0x%x/0x%x dma=0x%x/0x%x smmu=cb%u/sctlr:0x%x/fsr:0x%x/far:0x%llx/rec:%u\n",
                req->operation, req->modeIndex, engine.activeModeIndex(), req->format,
                engine.scanoutConfig().fbIova, engine.scanoutConfig().fbWidth,
                engine.scanoutConfig().fbHeight, engine.scanoutConfig().fbStride,
                engine.activeMode().horizontal.active, engine.activeMode().vertical.active,
                engine.activeMode().pixelHz, engine.dualLmActive(), engine.wideBusActive(),
                la.intf0FrameDelta, la.intf0Underrun, la.intf0UrLine, la.intf0Mux,
                la.pp2PpbFifo, la.pp3PpbFifo, la.dma0CurAddr, la.dma1CurAddr,
                la.smmu.bank, la.smmu.sctlr, la.smmu.fsr, static_cast<unsigned long long>(la.smmu.far),
                la.smmuRecovered);
          publishState();
        }
        IOLockUnlock(workLock);
        if (needDrain && workCall) thread_call_enter(workCall);
        return ok ? kIOReturnSuccess : kIOReturnNotReady;
      }
      if (functionName->isEqualTo("BaldurDpRegisterAudioSink") && param1) {
        const auto *sink = static_cast<const sm8750dp::baldur::DpSoundSink *>(param1);
        IOLockLock(workLock);
        engine.setAudioSink(*sink);
        IOLockUnlock(workLock);
        return kIOReturnSuccess;
      }
      if (functionName->isEqualTo("BaldurDpResurvey")) {
        IOLockLock(queueLock);
        initialSurveyPending = true;
        IOLockUnlock(queueLock);
        if (workCall) thread_call_enter(workCall);
        return kIOReturnSuccess;
      }
    }
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
  }

  void stop(IOService *provider) override
  {
    if (sleepNotifier) {
      sleepNotifier->remove();
      sleepNotifier = nullptr;
    }
    if (workCall) {
      thread_call_cancel_wait(workCall);
    }
    if (baldurMode && engineAttached && workLock && queueLock) {
      __atomic_store_n(&sInstance, nullptr, __ATOMIC_RELEASE);
      directReleaseWindows(true);
      IOLockLock(workLock);
      const uint32_t gen = engine.generation();
      IOLockLock(queueLock);
      const auto stopNotice = subscription.capture(gen, baldurdp::kStopped, true);
      subscription.detach();
      displayCatchupPending = false;
      IOLockUnlock(queueLock);
      IOLockUnlock(workLock);
      subscription.deliver(stopNotice);
      while (!subscription.drained()) IOSleep(1);
      IOLockLock(workLock);
      engine.teardownHardware(true);
      IOLockUnlock(workLock);
    }
    IOService::stop(provider);
  }

  // Direct scan-out & line-counter refresh helpers (used by both callPlatformFunction and C ABI).
  static Sm8750Dp *instance() { return __atomic_load_n(&sInstance, __ATOMIC_ACQUIRE); }

  unsigned directLevel() const
  {
    return directTableMem ? __atomic_load_n(&gBaldurDpDirectLevel, __ATOMIC_RELAXED) : 0u;
  }

  bool queryRefreshNs(uint64_t *sinceNs, uint64_t *leftNs) const
  {
    using namespace sm8750dp::baldur;
    if (!sinceNs || !leftNs || !__atomic_load_n(&gBaldurDpClockEnabled, __ATOMIC_RELAXED)) return false;
    const uint32_t period = __atomic_load_n(&cachedFramePeriodNs, __ATOMIC_ACQUIRE);
    if (!period) return false;
    ClockGates g{};
    g.dispMdssGdsc = hal.rdDispCc(kCcMdssGdsc);
    g.dispAhb = hal.rdDispCc(kCcAhb);
    if (!g.canAccessMdss() || !(hal.rdMdss(kIntf0 + kIntfTimingEn) & 1u)) return false;
    const uint32_t hTotal = hal.rdMdss(kIntf0 + kIntfHsyncCtl) >> 16;
    if (!hTotal) return false;
    const uint32_t vTotal = hal.rdMdss(kIntf0 + kIntfVsyncPeriodF0) / hTotal;
    const uint32_t line = hal.rdMdss(kIntf0 + kIntfLineCount) & 0xffffu;
    return baldur_dp_clock::placeFromLine(line, vTotal, period, sinceNs, leftNs);
  }

  int directShowSurface(IOMemoryDescriptor *memory, uint64_t offset, uint64_t stride,
                        uint32_t width, uint32_t height, bool clean)
  {
    using namespace baldur_dp_direct;
    if (!directTableMem || !directLock || !workLock || !memory) return kDirectOff;
    if (!directLevel()) return kDirectOff;

    IOLockLock(directLock);
    IOLockLock(workLock);
    uint64_t far = 0;
    uint32_t fsr = 0, fsynr = 0;
    if (engine.pollDirectSmmuFault(&far, &fsr, &fsynr)) {
      IOLog("Sm8750Dp(baldur): direct SMMU fault far=%#llx fsr=%#x fsynr=%#x -> fallback to memcpy\n",
            static_cast<unsigned long long>(far), fsr, fsynr);
    }
    const bool smmuUp = engine.directSmmuActive();
    const uint32_t paBits = engine.directSmmu().paBits ? engine.directSmmu().paBits : 36u;
    const uint32_t faultsNow = engine.directFaults();
    if (!directBad && faultsNow != directFaultsSeen) {
      directFaultsSeen = faultsNow;
      directGiveUpLocked("the SMMU refused an access");
    }
    if (!smmuUp || directBad) {
      IOLockUnlock(workLock);
      IOLockUnlock(directLock);
      return kDirectOff;
    }
    (void)directSettledLocked();
    IOLockUnlock(workLock);

    const uint64_t used = offset + stride * height;
    const int w = directMapIntoLocked(memory, used, paBits);
    int got = w == -1 ? kDirectNoWindow : w < 0 ? kDirectNoPages : kDirectShown;
    if (got == kDirectShown && clean) {
      for (uint64_t at = offset; at < used;) {
        IOByteCount segLen = 0;
        const addr64_t pa = memory->getPhysicalSegment(at, &segLen, kIOMemoryMapperNone);
        if (!pa || !segLen) {
          got = kDirectNoPages;
          break;
        }
        if (segLen > used - at) segLen = used - at;
        flush_dcache64(pa, unsigned(segLen), 1);
        at += segLen;
      }
    }
    if (got == kDirectShown) {
      IOLockLock(workLock);
      const uint32_t iova = Windows::iova(unsigned(w), offset);
      uint32_t frame = 0;
      if (engine.directShow(iova, uint32_t(stride), frame)) {
        directLatch.flushed(frame, iova);
        directLatchPending = true;
        directPendingWindow = w;
        directWindows.busy |= 1u << unsigned(w);
      } else {
        got = kDirectGone;
      }
      IOLockUnlock(workLock);
    }
    IOLockUnlock(directLock);
    return got;
  }

  bool directCheckLatched()
  {
    if (!directLock || !workLock) return true;
    IOLockLock(directLock);
    IOLockLock(workLock);
    const bool done = !engine.dpuActive() || directSettledLocked();
    IOLockUnlock(workLock);
    IOLockUnlock(directLock);
    return done;
  }

  void directMarkFailed(const char *why)
  {
    if (!directLock || !workLock) return;
    IOLockLock(directLock);
    IOLockLock(workLock);
    directGiveUpLocked(why);
    uint32_t frame = 0;
    (void)engine.directRestoreCopyFrame(frame);
    IOLockUnlock(workLock);
    IOLockUnlock(directLock);
  }

  void directReleaseWindows(bool resetBad)
  {
    if (!directTableMem || !directLock) return;
    IOLockLock(directLock);
    for (unsigned w = 0; w < baldur_dp_direct::kWindows; ++w) {
      if (directHeld[w]) (void)directEmptyWindowLocked(w);
    }
    directWindows = {};
    directLatchPending = false;
    directShown = directPendingWindow = -1;
    if (resetBad) directBad = false;
    IOLockUnlock(directLock);
  }

  void directCounts(uint32_t *mappedOut, uint32_t *faultsOut)
  {
    if (mappedOut) *mappedOut = directMapped;
    if (faultsOut) *faultsOut = engineAttached ? engine.directFaults() : 0u;
  }

  const char *directWhy() const
  {
    return engineAttached ? engine.directSmmu().why : "not started";
  }

 private:
  static inline Sm8750Dp *sInstance = nullptr;

  bool initDirectTable()
  {
    using namespace baldur_dp_direct;
    const uint32_t bytes = kTablePages * kPage;
    IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
        bytes, 0xffffff000ull);
    if (!m || m->prepare() != kIOReturnSuccess) {
      OSSafeReleaseNULL(m);
      return false;
    }
    IOByteCount length = 0;
    const addr64_t pa = m->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    directPages = static_cast<uint64_t *>(IOMallocData(kPagesPerWindow * sizeof(uint64_t)));
    if (!pa || (pa & 0xfffu) || length < bytes || !m->getBytesNoCopy() || !directPages) {
      if (directPages) {
        IOFreeData(directPages, kPagesPerWindow * sizeof(uint64_t));
        directPages = nullptr;
      }
      m->complete();
      m->release();
      return false;
    }
    directTable = {static_cast<uint64_t *>(m->getBytesNoCopy()), pa};
    directTable.build();
    cleanDirectTableCache(directTable, 0, bytes);
    directTableMem = m;
    directShown = directPendingWindow = -1;
    return true;
  }

  // Must be called under directLock AND workLock.
  bool directSettledLocked()
  {
    if (!directLatchPending) return true;
    uint32_t frame = 0, reading = 0;
    bool flushClear = false;
    if (!engine.directLatchState(frame, flushClear, reading)) return true;
    if (!directLatch.done(frame, flushClear, reading)) return false;
    directLatchPending = false;
    directWindows.busy = directPendingWindow >= 0 ? (1u << unsigned(directPendingWindow)) : 0u;
    directShown = directPendingWindow;
    return true;
  }

  // Must be called under directLock AND workLock.
  void directGiveUpLocked(const char *why)
  {
    if (directBad) return;
    directBad = true;
    directLatchPending = false;
    for (unsigned w = 0; w < baldur_dp_direct::kWindows; ++w) {
      if (directWindows.slot[w].key) directWindows.busy |= 1u << w;
    }
    uint32_t e0 = 0, e1 = 0;
    engine.directPipeErrors(e0, e1);
    IOLog("Sm8750Dp(baldur): direct scan-out disabled for this plug: %s (pipe err %#x %#x)\n",
          why ? why : "unknown", e0, e1);
  }

  // Must be called under directLock (acquires workLock internally for TLB invalidation).
  bool directEmptyWindowLocked(unsigned w)
  {
    (void)directTable.fill(w, nullptr, 0);
    uint32_t offset = 0, bytes = 0;
    baldur_dp_direct::Table::filled(w, &offset, &bytes);
    cleanDirectTableCache(directTable, offset, bytes);
    bool gone = true;
    IOLockLock(workLock);
    if (engine.directSmmuActive()) gone = engine.directInvalidateTlb();
    if (!gone) directGiveUpLocked("SMMU TLB invalidation timed out");
    IOLockUnlock(workLock);
    if (gone && directHeld[w]) {
      directHeld[w]->complete();
      directHeld[w]->release();
      directHeld[w] = nullptr;
    }
    directWindows.slot[w] = {};
    return gone;
  }

  // Must be called under directLock.
  int directMapIntoLocked(IOMemoryDescriptor *memory, uint64_t used, uint32_t paBits)
  {
    using namespace baldur_dp_direct;
    int w = directWindows.find(memory);
    if (w >= 0 && uint64_t(directWindows.slot[w].pages) * kPage >= used) {
      directWindows.touch(unsigned(w));
      return w;
    }
    if (w >= 0 && ((directWindows.busy >> unsigned(w)) & 1u)) return -1;
    if (w < 0 && (w = directWindows.pick()) < 0) return -1;

    uint32_t n = 0;
    const bool keep = directHeld[w] == memory;
    if (!keep && memory->prepare() != kIOReturnSuccess) return -2;
    for (uint64_t at = 0; at < used;) {
      IOByteCount segLen = 0;
      const addr64_t pa = memory->getPhysicalSegment(at, &segLen, kIOMemoryMapperNone);
      if (!pa || !segLen || (pa & (kPage - 1u)) || pa + segLen < pa || ((pa + segLen - 1u) >> paBits) ||
          ((segLen & (kPage - 1u)) && at + segLen < used))
        break;
      for (uint64_t p = 0; p < segLen && n < kPagesPerWindow; p += kPage) directPages[n++] = pa + p;
      at += segLen;
      if (at < used && n == kPagesPerWindow) break;
    }
    if (uint64_t(n) * kPage < used) {
      if (!keep) memory->complete();
      return -2;
    }
    if (directHeld[w] && !keep && !directEmptyWindowLocked(unsigned(w))) {
      memory->complete();
      return -2;
    }
    if (!keep) {
      memory->retain();
      directHeld[w] = memory;
    }
    (void)directTable.fill(unsigned(w), directPages, n);
    uint32_t offset = 0, bytes = 0;
    Table::filled(unsigned(w), &offset, &bytes);
    cleanDirectTableCache(directTable, offset, bytes);
    IOLockLock(workLock);
    const bool tlbOk = engine.directInvalidateTlb();
    if (!tlbOk) directGiveUpLocked("SMMU TLB invalidation timed out");
    IOLockUnlock(workLock);
    if (!tlbOk) return -2;
    directWindows.take(unsigned(w), memory, n);
    ++directMapped;
    return w;
  }

  void cleanupResources()
  {
    if (sleepNotifier) {
      sleepNotifier->remove();
      sleepNotifier = nullptr;
    }
    if (workCall) {
      thread_call_cancel(workCall);
      thread_call_free(workCall);
      workCall = nullptr;
    }
    engineAttached = false;
    if (directPages) {
      IOFreeData(directPages, baldur_dp_direct::kPagesPerWindow * sizeof(uint64_t));
      directPages = nullptr;
    }
    hal.setDirectTableView(nullptr, 0, 0);
    if (directTableMem) {
      directTableMem->complete();
      directTableMem->release();
      directTableMem = nullptr;
    }
    if (directLock) {
      IOLockFree(directLock);
      directLock = nullptr;
    }
    if (workLock) {
      IOLockFree(workLock);
      workLock = nullptr;
    }
    if (queueLock) {
      IOLockFree(queueLock);
      queueLock = nullptr;
    }
    hal.close();
  }
};

OSDefineMetaClassAndStructors(Sm8750Dp, IOService)

extern "C" unsigned baldur_dp_direct_level(void)
{
  auto *dp = Sm8750Dp::instance();
  return dp ? dp->directLevel() : 0u;
}
extern "C" int baldur_dp_direct_show(void *memory, uint64_t offset, uint64_t stride,
                                     uint32_t width, uint32_t height, bool clean)
{
  auto *dp = Sm8750Dp::instance();
  return dp ? dp->directShowSurface(static_cast<IOMemoryDescriptor *>(memory), offset, stride, width, height, clean)
            : baldur_dp_direct::kDirectOff;
}
extern "C" bool baldur_dp_direct_latched(void)
{
  auto *dp = Sm8750Dp::instance();
  return !dp || dp->directCheckLatched();
}
extern "C" void baldur_dp_direct_failed(const char *why)
{
  if (auto *dp = Sm8750Dp::instance()) dp->directMarkFailed(why);
}
extern "C" void baldur_dp_direct_release(void)
{
  if (auto *dp = Sm8750Dp::instance()) dp->directReleaseWindows(true);
}
extern "C" void baldur_dp_direct_counts(uint32_t *mapped, uint32_t *faults)
{
  if (auto *dp = Sm8750Dp::instance()) dp->directCounts(mapped, faults);
  else {
    if (mapped) *mapped = 0;
    if (faults) *faults = 0;
  }
}
extern "C" const char *baldur_dp_direct_why(void)
{
  auto *dp = Sm8750Dp::instance();
  return dp ? dp->directWhy() : "not started";
}
extern "C" bool baldur_dp_refresh(uint64_t *sinceNs, uint64_t *leftNs)
{
  auto *dp = Sm8750Dp::instance();
  return dp && dp->queryRefreshNs(sinceNs, leftNs);
}
