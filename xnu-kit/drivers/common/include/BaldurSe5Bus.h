// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared ownership mutex for QUP1 SE5 I2C pins (i2c@a94000, GPIO 52 SDA / GPIO 53 SCL on TB-323FU / baldur).
// Sm8750Dp drives the USB-C SBU/USB2 analog switch (FSA4480 @ 0x43) on these pins, and BaldurRing drives the
// rear camera RGB light ring (AW22127 @ 0x6a) on the same two pins. Each bit-bangs open-drain I2C via TLMM and
// restores the pins after each burst: interleaving two transfers would corrupt both and snapshot/restore the
// wrong pin state. Both drivers therefore serialize pin access through one atomic owner word (`baldur_se5_owner`).
//
// `baldur_se5_owner` is defined by Sm8750Dp (org.baldur.driver.Sm8750Dp), which links ahead of BaldurRing;
// 0 = free, nonzero = holder's 4-byte ASCII tag. Waiters poll once per millisecond up to kWaitMs (1500 ms),
// well beyond any single burst, and touch nothing if ownership is not acquired. Thread context only.
#ifndef BALDUR_SE5_BUS_H
#define BALDUR_SE5_BUS_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
extern volatile uint32_t baldur_se5_owner;
#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
namespace baldurse5 {

constexpr uint32_t kTagDp = 0x44505357u;    // "DPSW"
constexpr uint32_t kTagRing = 0x52494e47u;  // "RING"
constexpr unsigned kWaitMs = 1500u;

struct Pin {
  uint32_t ctl = 0, io = 0;
  unsigned function() const { return (ctl >> 2) & 0xfu; }
  bool driven() const { return !function() && (ctl & (1u << 9)); }
  bool high() const { return (io & 1u) != 0; }
};

// Refuse to touch a pin owned by the island TLMM (eGPIO present without AP enable),
// muxed to an unexpected function (> 1; 0 = GPIO, 1 = qup1_se5), or actively driven as an output.
inline const char *pinRefused(const Pin &p)
{
  if ((p.ctl & (1u << 11)) && !(p.ctl & (1u << 12))) return "a pin belongs to the island TLMM: not touched";
  if (p.function() > 1u) return "a pin has another function: not touched";
  if (p.driven()) return "a pin is driven as an output: not touched";
  return nullptr;
}

template <class SleepMs>
inline bool own(uint32_t tag, SleepMs sleepMs, unsigned waitMs = kWaitMs)
{
  if (!tag) return false;
  for (unsigned waited = 0;; ++waited) {
    uint32_t holder = 0;
    if (__atomic_compare_exchange_n(&baldur_se5_owner, &holder, tag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
      return true;
    if (waited >= waitMs) return false;
    sleepMs(1u);
  }
}

inline void disown(uint32_t expectedTag = 0)
{
  if (expectedTag) {
    uint32_t holder = expectedTag;
    (void)__atomic_compare_exchange_n(&baldur_se5_owner, &holder, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  } else {
    __atomic_store_n(&baldur_se5_owner, 0u, __ATOMIC_RELEASE);
  }
}

inline uint32_t owner() { return __atomic_load_n(&baldur_se5_owner, __ATOMIC_ACQUIRE); }

// Acquire the SE5 lock and take a sm8750tlmm::I2cBus safely (verifying pin safety and idle-high bus lines).
// Returns nullptr on success, or an error string with the lock already released.
template <class Bus, class Timing, class SleepMs>
inline const char *take(Bus &bus, const Timing &timing, uint32_t tag, SleepMs sleepMs, unsigned waitMs = kWaitMs)
{
  if (!own(tag, sleepMs, waitMs)) return "the bus stays another driver's";
  bus.sda.snapshot();
  bus.scl.snapshot();
  const char *why = pinRefused({bus.sda.ctl, bus.sda.io});
  if (!why) why = pinRefused({bus.scl.ctl, bus.scl.io});
  if (!why) {
    bus.take(timing);
    if (bus.idle == 3u) return nullptr;
    bus.give();
    why = "a line of the bus does not go high";
  }
  disown(tag);
  return why;
}

template <class Bus>
inline void give(Bus &bus, uint32_t tag = 0)
{
  bus.give();
  disown(tag);
}

// Lightweight RAII lock guard for drivers (such as Sm8750Dp's FSA4480 helper) that manage their own TLMM pin muxing.
struct LockGuard {
  uint32_t tag = 0;
  bool locked = false;

  template <class SleepMs>
  LockGuard(uint32_t ownerTag, SleepMs sleepMs, unsigned waitMs = kWaitMs)
      : tag(ownerTag), locked(own(ownerTag, sleepMs, waitMs))
  {
  }
  ~LockGuard()
  {
    if (locked) disown(tag);
  }
  LockGuard(const LockGuard &) = delete;
  LockGuard &operator=(const LockGuard &) = delete;
  explicit operator bool() const { return locked; }
};

}  // namespace baldurse5
#endif
#endif
