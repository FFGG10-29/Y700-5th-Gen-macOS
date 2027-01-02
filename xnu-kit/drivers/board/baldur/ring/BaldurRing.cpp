// SPDX-License-Identifier: BSD-2-Clause-Patent
// Rear camera RGB light ring driver for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur).
// Hardware: Awinic AW22127 @ I2C 0x6a on QUP1 SE5 (GPIO 52 SDA / GPIO 53 SCL, serialized with Sm8750Dp FSA4480
// via BaldurSe5Bus.h) and reset pin PMH0110 SID 3 GPIO 11 (SPMI PPID 0x392, XPU-gated via Sm8850Spmi.h).
//
// Opt-in boot argument `baldur-ring`:
//   0 or absent  declines in start() and touches nothing
//   1            read-only survey of reset pin 0x392 and AW22127 @ 0x6a; zero writes to PMIC or chip
//   2            dark on start; exposes IOService properties (root / console user):
//                  BaldurRingMode (0..5), BaldurRingColour (0xRRGGBB), BaldurRingOnlyOnCable (bool)
//   3            brief self-test followed by level 2
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <Sm8750DisplayFollow.h>
#include "../../../common/privilege/CallerPrivilege.h"
#include "RingPin.h"
#include "RingPolicy.h"
#include "RingSpmi.h"
#include "RingWire.h"

#define BR_LOG(format, ...) IOLog("BaldurRing: " format "\n", ##__VA_ARGS__)

namespace {

using namespace baldur_ring;

constexpr uint64_t kPage = 4096u;
constexpr uint32_t kLines = 60u, kGapMs = 200u, kWakeMs = 10u;
constexpr uint32_t kBusMs = 1000u, kWorkMs = 1300u, kDarkMs = 1500u;
constexpr unsigned kDarkTries = 3u;

struct MmioWindow {
  uint64_t pa = 0, bytes = 0;
  IOMemoryMap *map = nullptr;
  volatile uint32_t *va = nullptr;

  bool open(uint64_t at, uint64_t len)
  {
    if (map) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(at, len);
    map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mem);
    if (!map) return false;
    va = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    pa = at;
    bytes = len;
    return va != nullptr;
  }
  void close()
  {
    OSSafeReleaseNULL(map);
    va = nullptr;
    pa = 0;
    bytes = 0;
  }
};

// SM8850 SPMI v8 arbiter windows (kMaxPeripherals = 8192) for sm8850spmi::Peripheral.
struct SpmiArbiter {
  MmioWindow win[5];

  bool openTables()
  {
    return win[0].open(sm8850spmi::kCore, kPage) &&
           win[1].open(sm8850spmi::kMap, sm8850spmi::kMaxPeripherals * sizeof(uint32_t)) &&
           win[2].open(sm8850spmi::kBus0Owner, sm8850spmi::kMaxPeripherals * sizeof(uint32_t));
  }
  void close()
  {
    for (MmioWindow &w : win) w.close();
  }
  MmioWindow *find(uint64_t at)
  {
    for (MmioWindow &w : win)
      if (w.va && at >= w.pa && at - w.pa < w.bytes) return &w;
    return nullptr;
  }
  static bool map(void *ctx, uint64_t at)
  {
    auto *self = static_cast<SpmiArbiter *>(ctx);
    if (self->find(at)) return true;
    for (unsigned i = 3; i < 5; ++i) {
      if (self->win[i].va) continue;
      return self->win[i].open(at & ~(kPage - 1u), kPage);
    }
    return false;
  }
  static uint32_t read(void *ctx, uint64_t at)
  {
    MmioWindow *w = static_cast<SpmiArbiter *>(ctx)->find(at);
    if (!w) return 0xffffffffu;
    return w->va[(at - w->pa) / 4u];
  }
  static void write(void *ctx, uint64_t at, uint32_t value)
  {
    MmioWindow *w = static_cast<SpmiArbiter *>(ctx)->find(at);
    if (!w) return;
    w->va[(at - w->pa) / 4u] = value;
    __builtin_arm_dsb(0xf);
  }
  static void delay(void *, unsigned us) { IODelay(us); }
  sm8850spmi::Io io() { return {this, map, read, write, delay}; }
};

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000u;
}

template <typename T>
T atomicGet(const T &v)
{
  return __atomic_load_n(&v, __ATOMIC_ACQUIRE);
}

const char *reason(int error)
{
  switch (error) {
  case 0: return "no error";
  case kRefused: return "disallowed register or current (> 10 mA)";
  case kStopped: return "system sleep or restart";
  case kNotTaken: return "chip did not take setting";
  case kStranger: return "not an AW22127";
  case kBusy: return "SE5 bus busy or line held";
  case kLate: return "power-management deadline expired";
  case kPinDead: return "SPMI PMIC did not answer or XPU gate refused";
  case kPinKept: return "reset pin did not read back as written";
  case kPinStrange: return "reset pin state changed unexpectedly";
  case kNoAnswer: return "I2C NACK";
  case kClockHeld: return "I2C clock stretch timeout";
  default: return "transfer failed";
  }
}

void readBatteryProps(World &w)
{
  OSDictionary *match = IOService::serviceMatching("AppleSmartBattery");
  if (!match) return;
  IOService *bat = IOService::copyMatchingService(match);
  match->release();
  if (!bat) return;
  if (OSObject *o = bat->copyProperty("CurrentCapacity")) {
    if (OSNumber *n = OSDynamicCast(OSNumber, o)) {
      const uint32_t pct = n->unsigned32BitValue();
      w.percent = pct > 100u ? 100 : int(pct);
    }
    o->release();
  }
  if (OSObject *o = bat->copyProperty("IsCharging")) {
    if (OSBoolean *b = OSDynamicCast(OSBoolean, o)) w.charging = b->isTrue();
    o->release();
  }
  if (OSObject *o = bat->copyProperty("ExternalConnected")) {
    if (OSBoolean *b = OSDynamicCast(OSBoolean, o)) w.cable = b->isTrue();
    o->release();
  }
  if (OSObject *o = bat->copyProperty("Temperature")) {
    if (OSNumber *n = OSDynamicCast(OSNumber, o)) {
      // AppleSmartBattery reports deci-Kelvin (e.g. 3000 = 26.85 C); convert to tenths of deg C.
      const int32_t dk = int32_t(n->unsigned32BitValue());
      if (dk > 2000 && dk < 4000) w.deci = dk - 2732;
    }
    o->release();
  }
  bat->release();
}

}  // namespace

class BaldurRing : public IOService {
  OSDeclareDefaultStructors(BaldurRing)

 public:
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setProperties(OSObject *properties) override;

 private:
  SpmiArbiter arbiter_;
  RingWire wire_;
  Chip<RingWire> chip_{wire_};
  Policy policy_;
  SpmiPinBus pmic_;
  ResetPin<SpmiPinBus> pin_{pmic_};
  sm8750display::Follow display_;
  IONotifier *powerNotifier_ = nullptr;

  IOLock *lock_ = nullptr;
  Choice choice_;
  uint32_t level_ = 0;
  uint32_t wish_ = 0, served_ = 0;
  uint32_t open_ = 0, lines_ = 0, sent_ = 0;
  uint32_t hurry_ = 0;
  uint64_t until_ = 0;
  bool held_ = false, asleep_ = false, closing_ = false, over_ = false;
  Look shown_;
  Command running_;

  static BaldurRing *gSelf;

  static bool hurryFn() { return gSelf && atomicGet(gSelf->hurry_) != 0; }
  static bool pinLateFn()
  {
    if (!gSelf) return false;
    const uint64_t u = atomicGet(gSelf->until_);
    return u != 0 && nowMs() >= u;
  }
  static bool busLateFn()
  {
    if (!gSelf) return false;
    const uint64_t u = atomicGet(gSelf->until_);
    return u != 0 && nowMs() + (kWorkMs - kBusMs) >= u;
  }
  static void displayChanged(void *ctx, int)
  {
    auto *self = static_cast<BaldurRing *>(ctx);
    if (!atomicGet(self->open_)) return;
    IOLockLock(self->lock_);
    if (self->choice_.mode != Mode::Off) self->wishLocked();
    IOLockUnlock(self->lock_);
  }
  static IOReturn powerMessage(void *target, void *, UInt32 message, IOService *, void *, vm_size_t)
  {
    return static_cast<BaldurRing *>(target)->onPowerMessage(message);
  }
  static void threadEntry(void *arg, wait_result_t)
  {
    static_cast<BaldurRing *>(arg)->work();
    (void)thread_terminate(current_thread());
  }

  void wishLocked()
  {
    ++wish_;
    IOLockWakeup(lock_, &wish_, false);
  }

  World worldLocked() const
  {
    World w;
    w.lit = display_.state() != sm8750display::kOff;
    w.asleep = asleep_;
    w.closing = closing_;
    return w;
  }

  int wakeChip()
  {
    int error = pin_.raised() ? pin_.restore() : 0;
    if (!error) error = pin_.raise();
    if (error) return error;
    IOSleep(kWakeMs);
    return chip_.identify();
  }

  int dark()
  {
    const int error = chip_.on ? chip_.dark() : 0;
    if (!pin_.raised()) return error;
    const int pinErr = pin_.restore();
    if (pin_.low()) chip_.on = false;
    if (pinErr) return pinErr;
    return error == kLate ? 0 : error;
  }

  int apply(const Look &look, uint32_t *tookMs)
  {
    const uint64_t from = nowMs();
    int error = 0;
    Command command;
    if (!commandFor(look, &command)) {
      error = dark();
      running_.length = 0;
    } else if (!chip_.on || !command.same(running_)) {
      if (held_ && !pin_.up()) error = wakeChip();
      if (!error) error = chip_.show(command);
      running_ = command;
      if (!error) ++sent_;
      if (error == kStopped || error == kLate) {
        running_.length = 0;
        const int off = dark();
        error = off ? off : int(kStopped);
      }
    }
    *tookMs = uint32_t(nowMs() - from);
    if (!error) shown_ = look;
    if (error == kStopped || error == kLate) shown_ = {};
    return error;
  }

  void ended()
  {
    IOLockLock(lock_);
    over_ = true;
    IOLockWakeup(lock_, &served_, false);
    IOLockUnlock(lock_);
  }

  void failOver(const char *what, int error)
  {
    int off = 0;
    for (unsigned i = 0; (chip_.on || pin_.raised()) && off != kLate && i < kDarkTries; ++i) {
      if (i) IOSleep(20);
      off = dark();
    }
    BR_LOG("STOPPED %s: %s (%d); ring=%s%s", what, reason(error), error,
           chip_.on ? "UNKNOWN" : "dark",
           pin_.raised() ? ", reset pin NOT restored" : held_ ? ", reset pin restored" : "");
    __atomic_store_n(&open_, 0u, __ATOMIC_RELEASE);
    ended();
    setProperty("BaldurRingReady", false);
  }

  int tellChip(const char *when)
  {
    const int error = chip_.identify();
    if (error && error != kStranger) {
      BR_LOG("%s: no chip at 0x%02x: %s (%d)", when, kAddress, reason(error), error);
      return error;
    }
    BR_LOG("%s: chip 0x%02x at 0x%02x (%s)", when, chip_.id, kAddress, error ? "NOT AW22127" : "AW22127");
    State s = {};
    const int looked = error ? error : chip_.look(&s);
    if (!looked) {
      BR_LOG("%s: en=%02x proc=%02x task=%02x irq=%02x cur=%02x pst=%02x",
             when, s.enable, s.processor, s.task, s.interruptOn, s.current, s.pst);
      chip_.on = (s.enable & 1u) != 0;
    }
    return looked;
  }

  int wake()
  {
    const bool known = pin_.look();
    const Pin &p = pin_.found();
    if (known) {
      BR_LOG("reset pin 0x%03x: %s type=%02x.%02x mode=%02x sup=%02x pull=%02x out=%02x str=%02x en=%02x st=%02x owner=%u",
             kResetPin, p.high() ? "high" : "low", p.type, p.subtype, p.mode, p.supply, p.pull, p.out,
             p.strength, p.enable, p.status, pmic_.pmic.owner);
    } else {
      BR_LOG("reset pin 0x%03x unreadable (%s)", kResetPin, pmic_.lastError ? pmic_.lastError : "error");
    }
    int error = tellChip("as found");
    if (error != kNoAnswer || !known || p.high()) return error;
    if (!pin_.mayRaise()) {
      BR_LOG("chip in reset and reset pin not owned/eligible (owner=%u type=%02x.%02x); left untouched",
             pmic_.pmic.owner, p.type, p.subtype);
      return error;
    }
    if (level_ < 2u) {
      BR_LOG("level 1 read-only survey: chip in reset; level 2 would raise 0x%03x", kResetPin);
      return error;
    }
    held_ = true;
    error = pin_.raise();
    if (error) {
      BR_LOG("reset pin raise refused/failed: %s (%d, pmic=%s)", reason(error), error,
             pmic_.lastError ? pmic_.lastError : "ok");
      return error;
    }
    IOSleep(kWakeMs);
    return tellChip("out of reset");
  }

  IOReturn onPowerMessage(UInt32 message)
  {
    const bool leaving = message == kIOMessageSystemWillPowerOff ||
                         message == kIOMessageSystemWillRestart ||
                         message == kIOMessageSystemPagingOff;
    if (!leaving && message != kIOMessageSystemWillSleep &&
        message != kIOMessageSystemWillNotSleep && message != kIOMessageSystemHasPoweredOn)
      return kIOReturnSuccess;
    IOLockLock(lock_);
    if (leaving) closing_ = true;
    else asleep_ = (message == kIOMessageSystemWillSleep);
    const bool hurried = closing_ || asleep_;
    const uint64_t now = nowMs();
    if (!hurried) __atomic_store_n(&until_, uint64_t(0), __ATOMIC_RELEASE);
    else if (!until_) __atomic_store_n(&until_, now + kWorkMs, __ATOMIC_RELEASE);
    __atomic_store_n(&hurry_, hurried ? 1u : 0u, __ATOMIC_RELEASE);
    wishLocked();
    const uint32_t mine = wish_;
    if (hurried) {
      const uint64_t end = until_ + (kDarkMs - kWorkMs);
      uint64_t deadline = 0;
      clock_interval_to_deadline(end > now ? uint32_t(end - now) : 0u, 1000000u, &deadline);
      bool late = false;
      while (!over_ && int32_t(served_ - mine) < 0 && !late)
        late = IOLockSleepDeadline(lock_, &served_, deadline, THREAD_UNINT) == THREAD_TIMED_OUT;
      if (late) BR_LOG("timed out waiting %u ms to darken before %s", kDarkMs, leaving ? "restart" : "sleep");
    }
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
  }

  void serve()
  {
    for (;;) {
      IOLockLock(lock_);
      while (served_ == wish_) {
        if (choice_.mode == Mode::Battery || choice_.mode == Mode::Heat ||
            (choice_.mode != Mode::Off && choice_.onlyOnCable)) {
          uint64_t deadline = 0;
          clock_interval_to_deadline(20000u, 1000000u, &deadline);
          if (IOLockSleepDeadline(lock_, &wish_, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
        } else {
          IOLockSleep(lock_, &wish_, THREAD_UNINT);
        }
      }
      const uint32_t wish = wish_;
      const Choice choice = choice_;
      World world = worldLocked();
      IOLockUnlock(lock_);

      if (choice.mode == Mode::Battery || choice.mode == Mode::Heat || choice.onlyOnCable)
        readBatteryProps(world);

      const Look look = policy_.look(choice, world);
      const Look before = shown_;
      uint32_t ms = 0;
      const int error = apply(look, &ms);
      if (error && error != kStopped && error != kLate) return failOver(kModeName[unsigned(choice.mode)], error);
      const bool changed = !(before == shown_);
      if (changed && ++lines_ <= kLines) {
        BR_LOG("%s -> %s %06x (%u ms)", kModeName[unsigned(choice.mode)],
               kKindName[unsigned(shown_.kind)], shown_.colour, ms);
      }
      IOLockLock(lock_);
      served_ = wish;
      IOLockWakeup(lock_, &served_, false);
      const bool last = world.closing;
      over_ = over_ || last;
      IOLockUnlock(lock_);
      if (last) return;
      if (changed && !hurryFn()) IOSleep(kGapMs);
    }
  }

  void work()
  {
    BR_LOG("level %u (cap %u mA)", level_, currentFor(kCap).milliamps);
    if (!arbiter_.openTables() || !wire_.open()) {
      BR_LOG("failed to map SPMI arbiter or TLMM GPIO 52/53");
      return ended();
    }
    pmic_.setIo(arbiter_.io());
    if (level_ < 2u) {
      (void)wake();
      wire_.close();
      arbiter_.close();
      return ended();
    }
    wire_.asked = pin_.asked = hurryFn;
    wire_.late = busLateFn;
    pin_.late = pinLateFn;
    if (!IOService::getPMRootDomain() ||
        !(powerNotifier_ = registerPrioritySleepWakeInterest(powerMessage, this))) {
      BR_LOG("sleep/wake interest unavailable; ring left untouched");
      return ended();
    }
    const int error = wake();
    if (error && !pin_.raised()) return ended();
    if (error) return failOver("at start", error);
    const int off = dark();
    if (off) return failOver("at start", off);
    display_.start(displayChanged, this);
    setProperty("BaldurRingMode", unsigned(choice_.mode), 32);
    setProperty("BaldurRingColour", choice_.colour, 32);
    setProperty("BaldurRingOnlyOnCable", choice_.onlyOnCable);
    setProperty("BaldurRingReady", true);
    __atomic_store_n(&open_, 1u, __ATOMIC_RELEASE);
    BR_LOG("ready (cap <= %u mA)", currentFor(kCap).milliamps);
    serve();
  }
};

OSDefineMetaClassAndStructors(BaldurRing, IOService)
BaldurRing *BaldurRing::gSelf = nullptr;

bool BaldurRing::start(IOService *provider)
{
  if (!PE_parse_boot_argn("baldur-ring", &level_, sizeof(level_)) || !level_ || level_ > 3u) return false;
  if (!IOService::start(provider)) return false;
  lock_ = IOLockAlloc();
  if (!lock_) {
    IOService::stop(provider);
    return false;
  }
  gSelf = this;
  retain();
  thread_t th = nullptr;
  if (kernel_thread_start(threadEntry, this, &th) != KERN_SUCCESS) {
    gSelf = nullptr;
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

void BaldurRing::stop(IOService *provider)
{
  IOService::stop(provider);
}

IOReturn BaldurRing::setProperties(OSObject *properties)
{
  if (callerPrivilege(current_task()) == CallerPrivilege::None) return kIOReturnNotPrivileged;
  OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
  if (!dict) return kIOReturnBadArgument;
  OSObject *const mode = dict->getObject("BaldurRingMode");
  OSObject *const colour = dict->getObject("BaldurRingColour");
  OSObject *const cable = dict->getObject("BaldurRingOnlyOnCable");
  if (!mode && !colour && !cable) return kIOReturnUnsupported;
  OSNumber *const modeNum = OSDynamicCast(OSNumber, mode);
  OSNumber *const colourNum = OSDynamicCast(OSNumber, colour);
  OSBoolean *const cableFlag = OSDynamicCast(OSBoolean, cable);
  if ((mode && !(modeNum && modeNum->unsigned64BitValue() < kModes)) ||
      (colour && !(colourNum && colourNum->unsigned64BitValue() <= 0xffffffu)) ||
      (cable && !cableFlag))
    return kIOReturnBadArgument;
  if (!atomicGet(open_)) return kIOReturnNotReady;
  IOLockLock(lock_);
  if (modeNum) choice_.mode = Mode(modeNum->unsigned8BitValue());
  if (colourNum) choice_.colour = colourNum->unsigned32BitValue();
  if (cableFlag) choice_.onlyOnCable = cableFlag->isTrue();
  const Choice now = choice_;
  wishLocked();
  IOLockUnlock(lock_);
  setProperty("BaldurRingMode", unsigned(now.mode), 32);
  setProperty("BaldurRingColour", now.colour, 32);
  setProperty("BaldurRingOnlyOnCable", now.onlyOnCable);
  return kIOReturnSuccess;
}
