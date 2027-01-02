// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dual AW86937 LRA haptics driver for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur).
// Hardware: 2x AW86937 @ I2C 0x5a (Right) / 0x5b (Left) on QUP1 SE6 (0xa98000, GPIO 56/57),
// reset pins GPIO 216 (Right) / 215 (Left), safe additive GCC 0x52008 vote lock.
//
// Opt-in boot argument `baldur-haptics`:
//   0 or absent  declines in start() and touches nothing
//   1            read-only survey (pins, clocks, bus, chip ID if already awake; zero motor writes)
//   2            full setup + click control via IOService properties (root / console user):
//                  BaldurClick (1 = key, 2 = long press), BaldurHapticStrength (0..3)
// Optional `baldur-haptics-test=1` with level 2 plays 4 brief test clicks at start.
#include "BaldurHaptics.h"
#include "Aw86937.h"
#include "HapticsBus.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include "../../../common/privilege/CallerPrivilege.h"

#define BH_LOG(format, ...) IOLog("BaldurHaptics: " format "\n", ##__VA_ARGS__)

namespace {

using namespace baldur_aw;
using baldur_haptics::HapticsBus;

constexpr uint32_t kMaxStrength = 3u, kKinds = 2u, kTestClick = 0x100u;
struct Click {
  uint8_t wave, gain;
};
constexpr Click kClicks[kKinds][kMaxStrength + 1u] = {
    {{1u, 0x00u}, {1u, 0x28u}, {1u, 0x38u}, {1u, 0x50u}},
    {{2u, 0x00u}, {2u, 0x40u}, {2u, 0x60u}, {2u, 0x80u}},
};
constexpr uint32_t kStaleUs = 20000u;
constexpr uint32_t kSettleMs = 22u, kLimitMs = 60u;
static_assert(kLongestUs < kSettleMs * 1000u, "waveform completes before settle poll");
constexpr unsigned kRepairs = 3u;
const char *const kName[HapticsBus::Motors] = {"right", "left"};

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000u;
}

template <typename T>
T atomicGet(const T &v)
{
  return __atomic_load_n(&v, __ATOMIC_ACQUIRE);
}

}  // namespace

class BaldurHaptics : public IOService {
  OSDeclareDefaultStructors(BaldurHaptics)

 public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setProperties(OSObject *properties) override;

  static BaldurHaptics *gSelf;
  bool enqueueClick(uint32_t kind);

 private:
  HapticsBus bus_;
  Chip<HapticsBus> chips_[HapticsBus::Motors] = {
      {bus_, HapticsBus::kAddress[HapticsBus::Right]},
      {bus_, HapticsBus::kAddress[HapticsBus::Left]},
  };
  bool ready_[HapticsBus::Motors] = {};
  unsigned repaired_[HapticsBus::Motors] = {};
  Budget budget_;

  IOLock *lock_ = nullptr;
  IONotifier *powerNotifier_ = nullptr;
  uint32_t level_ = 0, strength_ = 2u, wish_ = 0, open_ = 0, closing_ = 0;
  uint64_t wishAt_ = 0;
  struct {
    uint32_t played, stale, refused, us, mostUs;
  } count_ = {};

  static void threadEntry(void *arg, wait_result_t)
  {
    auto *self = static_cast<BaldurHaptics *>(arg);
    self->worker();
    if (self->level_ >= 2u) self->silence();
    (void)thread_terminate(current_thread());
  }

  static IOReturn powerMessage(void *target, void *, UInt32 message, IOService *, void *, vm_size_t)
  {
    auto *self = static_cast<BaldurHaptics *>(target);
    if (message == kIOMessageSystemWillPowerOff || message == kIOMessageSystemWillRestart ||
        message == kIOMessageSystemPagingOff) {
      __atomic_store_n(&self->closing_, 1u, __ATOMIC_RELEASE);
      self->silence();
      IOLockLock(self->lock_);
      IOLockWakeup(self->lock_, &self->wish_, true);
      IOLockUnlock(self->lock_);
    }
    return kIOReturnSuccess;
  }

  void silence()
  {
    __atomic_store_n(&open_, 0u, __ATOMIC_RELEASE);
    for (unsigned m = 0; m < HapticsBus::Motors; ++m) bus_.quiet(m);
  }

  bool setUp(unsigned m)
  {
    if (atomicGet(closing_)) return false;
    bus_.restart(m);
    const int error = chips_[m].prepare();
    if (error || atomicGet(closing_)) bus_.quiet(m);
    const bool ok = !error && !atomicGet(closing_);
    if (error) {
      BH_LOG("%s motor (%#x): setup failed (%d), id=%#x events=%#x; held in reset",
             kName[m], chips_[m].address, error, chips_[m].id, chips_[m].events);
    }
    return ok;
  }

  void repair(unsigned m, const char *why, int error)
  {
    bus_.quiet(m);
    ready_[m] = false;
    if (atomicGet(closing_)) return;
    BH_LOG("%s motor: %s (%d, events=%#x); in reset", kName[m], why, error, chips_[m].events);
    if (++repaired_[m] <= kRepairs) ready_[m] = setUp(m);
    else BH_LOG("%s motor: disabled until next boot", kName[m]);
  }

  void play(uint32_t wish, uint64_t asked)
  {
    const unsigned which = wish >= kTestClick ? (wish & 3u) : 3u;
    const uint32_t strength = atomicGet(strength_);
    const Click click = wish == (kTestClick | 7u) ? Click{2u, 0x60u}
                        : wish >= kTestClick      ? Click{1u, 0x50u}
                                                  : kClicks[wish - 1u][strength];
    if (!click.gain) return;
    const uint64_t now = nowUs();
    if (now - asked > kStaleUs) {
      ++count_.stale;
      return;
    }
    if (!budget_.spend(now, heat(click.wave, click.gain))) {
      if (++count_.refused == 1u) BH_LOG("thermal budget reached: throttling clicks");
      return;
    }
    bool going[HapticsBus::Motors] = {};
    int error = 0;
    for (unsigned m = 0; m < HapticsBus::Motors; ++m) {
      if (!ready_[m] || !(which & (1u << m))) continue;
      if ((error = chips_[m].check())) repair(m, "settings lost", error);
      else if ((error = chips_[m].choose(click.wave, click.gain))) repair(m, "choose failed", error);
      else going[m] = true;
    }
    for (unsigned m = 0; m < HapticsBus::Motors; ++m) {
      if (going[m] && (error = chips_[m].go())) {
        going[m] = false;
        repair(m, "go failed", error);
      }
    }
    if (!going[0] && !going[1]) return;
    const uint64_t began = nowUs();
    const uint32_t took = uint32_t(began - asked);
    count_.us += took;
    if (took > count_.mostUs) count_.mostUs = took;
    if (++count_.played % 200u == 0u || count_.played == 20u) {
      const uint32_t n = count_.played == 20u ? 20u : count_.played == 200u ? 180u : 200u;
      BH_LOG("%u clicks: avg %u us (max %u); dropped: %u stale, %u thermal",
             count_.played, count_.us / n, count_.mostUs, count_.stale, count_.refused);
      count_.us = count_.mostUs = 0;
    }
    IOSleep(kSettleMs);
    for (unsigned m = 0; m < HapticsBus::Motors; ++m) {
      if (!going[m]) continue;
      bool rests = false;
      while (!(error = chips_[m].resting(&rests)) && !rests && nowUs() - began < kLimitMs * 1000u) IOSleep(2);
      if (error || !rests) {
        error = error ? error : chips_[m].stop();
        repair(m, "did not stop in time", error);
      } else if ((error = chips_[m].faults())) {
        repair(m, "reported hardware fault", error);
      }
    }
  }

  void look()
  {
    for (unsigned m = 0; m < HapticsBus::Motors; ++m) {
      if (!bus_.awake(m)) {
        BH_LOG("%s motor (%#x): held in reset, not queried", kName[m], chips_[m].address);
        continue;
      }
      const int error = chips_[m].identify();
      BH_LOG("%s motor (%#x): id=%#x rev=%#x (%d)%s", kName[m], chips_[m].address, chips_[m].id,
             chips_[m].revision, error, error ? "" : " AW86937");
    }
  }

  void serve()
  {
    for (;;) {
      IOLockLock(lock_);
      while (!wish_ && !atomicGet(closing_)) IOLockSleep(lock_, &wish_, THREAD_UNINT);
      const uint32_t wish = wish_;
      const uint64_t asked = wishAt_;
      wish_ = 0;
      IOLockUnlock(lock_);
      if (atomicGet(closing_)) return;
      play(wish, asked);
      if (!ready_[0] && !ready_[1]) {
        BH_LOG("no motors remaining; stopping");
        return;
      }
    }
  }

  void worker()
  {
    BH_LOG("level %u, strength %u", level_, strength_);
    const int error = bus_.open(level_ >= 2u);
    if (error) {
      BH_LOG("bus open failed (%d); disabled", error);
      return;
    }
    if (level_ < 2u) {
      look();
      return;
    }
    powerNotifier_ = IOService::getPMRootDomain() ? registerPrioritySleepWakeInterest(powerMessage, this) : nullptr;
    for (unsigned m = 0; m < HapticsBus::Motors; ++m) {
      if ((ready_[m] = setUp(m)))
        BH_LOG("%s motor (%#x): AW86937 rev %#x ready (<= %u mV)", kName[m], chips_[m].address,
               chips_[m].revision, kBoostMv);
    }
    if (!ready_[0] && !ready_[1]) return;
    uint32_t test = 0;
    if (PE_parse_boot_argn("baldur-haptics-test", &test, sizeof(test)) && test) {
      BH_LOG("self-test: right, left, both, both strong");
      static constexpr uint32_t kSteps[] = {1u, 2u, 3u, 7u};
      for (uint32_t step : kSteps) {
        play(kTestClick | step, nowUs());
        IOSleep(500);
      }
    }
    setProperty("BaldurHapticStrength", strength_, 32);
    __atomic_store_n(&open_, atomicGet(closing_) ? 0u : 1u, __ATOMIC_RELEASE);
    BH_LOG("ready");
    serve();
  }
};

OSDefineMetaClassAndStructors(BaldurHaptics, IOService)
BaldurHaptics *BaldurHaptics::gSelf = nullptr;

bool BaldurHaptics::enqueueClick(uint32_t kind)
{
  if (kind < 1u || kind > kKinds || !atomicGet(strength_) || !atomicGet(open_)) return false;
  IOLockLock(lock_);
  wish_ = kind;
  wishAt_ = nowUs();
  IOLockWakeup(lock_, &wish_, true);
  IOLockUnlock(lock_);
  return true;
}

extern "C" bool baldur_haptics_click(uint32_t kind)
{
  BaldurHaptics *self = __atomic_load_n(&BaldurHaptics::gSelf, __ATOMIC_ACQUIRE);
  return self ? self->enqueueClick(kind) : false;
}

bool BaldurHaptics::start(IOService *provider)
{
  if (!PE_parse_boot_argn("baldur-haptics", &level_, sizeof(level_)) || !level_ || level_ > 2u) return false;
  if (!IOService::start(provider)) return false;
  lock_ = IOLockAlloc();
  if (!lock_) {
    IOService::stop(provider);
    return false;
  }
  __atomic_store_n(&gSelf, this, __ATOMIC_RELEASE);
  retain();
  thread_t th = nullptr;
  if (kernel_thread_start(threadEntry, this, &th) != KERN_SUCCESS) {
    __atomic_store_n(&gSelf, static_cast<BaldurHaptics *>(nullptr), __ATOMIC_RELEASE);
    IOLockFree(lock_);
    lock_ = nullptr;
    release();
    IOService::stop(provider);
    return false;
  }
  thread_deallocate(th);
  registerService();
  return true;
}

void BaldurHaptics::stop(IOService *provider)
{
  __atomic_store_n(&closing_, 1u, __ATOMIC_RELEASE);
  silence();
  IOService::stop(provider);
}

IOReturn BaldurHaptics::setProperties(OSObject *properties)
{
  if (callerPrivilege(current_task()) == CallerPrivilege::None) return kIOReturnNotPrivileged;
  OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
  if (!dict) return kIOReturnBadArgument;
  if (OSNumber *kind = OSDynamicCast(OSNumber, dict->getObject("BaldurClick"))) {
    if (!atomicGet(strength_)) return kIOReturnSuccess;
    return enqueueClick(kind->unsigned32BitValue()) ? kIOReturnSuccess : kIOReturnNotReady;
  }
  if (OSNumber *strength = OSDynamicCast(OSNumber, dict->getObject("BaldurHapticStrength"))) {
    const uint32_t value = strength->unsigned32BitValue();
    if (value > kMaxStrength) return kIOReturnBadArgument;
    __atomic_store_n(&strength_, value, __ATOMIC_RELEASE);
    setProperty("BaldurHapticStrength", value, 32);
    return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
}
