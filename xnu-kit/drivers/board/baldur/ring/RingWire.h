// SPDX-License-Identifier: BSD-2-Clause-Patent
// QUP1 SE5 software open-drain I2C wire for BaldurRing: GPIO 52 (SDA) and GPIO 53 (SCL) on SM8850 TLMM 0x0f100000.
// Serialized with Sm8750Dp's FSA4480 accesses via BaldurSe5Bus.h (baldur_se5_owner / kTagRing).
// Pins are burst-muxed for at most kTogether (8) register writes and restored immediately afterwards.
#pragma once
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <BaldurSe5Bus.h>
#include <Sm8750BitI2c.h>
#include "RingChip.h"

namespace baldur_ring {

enum : int {
  kNoWindow = -12,
  kBusy = -16,
  kNoAnswer = -6,
  kClockHeld = -110,
};

class RingWire {
  static constexpr uint64_t kTlmm = 0x0f100000ull;
  static constexpr uint64_t kPinStride = 0x1000ull;
  static constexpr unsigned kDataPin = 52u, kClockPin = 53u;
  static constexpr unsigned kHalfUs = 5u, kStretchUs = 2000u;
  static constexpr unsigned kTries = 40u, kQuietLooks = 30u;
  static constexpr uint32_t kPullUp = 3u, kPullAndFunction = 0x3fu, kDriver = 1u << 9;

  IOMemoryMap *map_[2] = {};
  volatile uint32_t *reg_[2] = {};
  uint32_t config_[2] = {}, output_[2] = {};
  uint64_t taken_ = 0;
  sm8750i2c::BitI2c i2c_;

  static uint64_t nowUs()
  {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000u;
  }
  bool over() const { return late && late(); }

  static uint32_t rd(volatile uint32_t *base, unsigned word) { return base[word]; }
  static void wr(volatile uint32_t *base, unsigned word, uint32_t val)
  {
    base[word] = val;
    __builtin_arm_dsb(0xf);
  }

  uint32_t released(unsigned i) const
  {
    uint32_t ctl = (config_[i] & ~(kPullAndFunction | kDriver)) | kPullUp;
    if (ctl & (1u << 11)) ctl |= (1u << 12);
    return ctl;
  }
  void drive(unsigned i, bool release) { wr(reg_[i], 0, released(i) | (release ? 0u : kDriver)); }
  bool level(unsigned i) const { return (rd(reg_[i], 1) & 1u) != 0; }

  bool quiet() const
  {
    for (unsigned i = 0; i < kQuietLooks; ++i) {
      if (!level(0) || !level(1)) return false;
      IODelay(10);
    }
    return true;
  }

  static int mapError(sm8750i2c::I2c r)
  {
    switch (r) {
    case sm8750i2c::I2c::ok: return 0;
    case sm8750i2c::I2c::nackAddress:
    case sm8750i2c::I2c::nackData: return kNoAnswer;
    case sm8750i2c::I2c::stretchTimeout: return kClockHeld;
    case sm8750i2c::I2c::busBusy: return kBusy;
    }
    return -5;
  }

  int begin()
  {
    for (unsigned tries = 0; tries < kTries || (late && stop()); ++tries) {
      if (over()) return kLate;
      if (!baldurse5::own(baldurse5::kTagRing, [](unsigned ms) { IOSleep(ms); }, 20u)) continue;
      taken_ = nowUs();
      if (over()) {
        baldurse5::disown(baldurse5::kTagRing);
        return kLate;
      }
      const uint32_t c0 = rd(reg_[0], 0), i0 = rd(reg_[0], 1);
      const uint32_t c1 = rd(reg_[1], 0), i1 = rd(reg_[1], 1);
      if (baldurse5::pinRefused({c0, i0}) || baldurse5::pinRefused({c1, i1})) {
        baldurse5::disown(baldurse5::kTagRing);
        return kBusy;
      }
      if (quiet()) {
        config_[0] = c0;
        output_[0] = i0;
        config_[1] = c1;
        output_[1] = i1;
        for (unsigned i = 0; i < 2; ++i) {
          wr(reg_[i], 0, released(i));
          wr(reg_[i], 1, 0u);
        }
        IODelay(20);
        return 0;
      }
      baldurse5::disown(baldurse5::kTagRing);
      IOSleep(5);
    }
    return kBusy;
  }

  void end()
  {
    for (unsigned i = 0; i < 2; ++i) {
      wr(reg_[i], 0, released(i));
      wr(reg_[i], 1, output_[i] & 2u);
      wr(reg_[i], 0, config_[i]);
    }
    const uint64_t us = nowUs() - taken_;
    baldurse5::disown(baldurse5::kTagRing);
    if (us > longestUs) longestUs = uint32_t(us);
  }

 public:
  bool (*asked)() = nullptr;
  bool (*late)() = nullptr;
  uint32_t longestUs = 0;

  bool open()
  {
    const unsigned pins[2] = {kDataPin, kClockPin};
    for (unsigned i = 0; i < 2; ++i) {
      IODeviceMemory *mem = IODeviceMemory::withRange(kTlmm + pins[i] * kPinStride, kPinStride);
      map_[i] = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
      OSSafeReleaseNULL(mem);
      if (!map_[i]) {
        close();
        return false;
      }
      reg_[i] = reinterpret_cast<volatile uint32_t *>(map_[i]->getVirtualAddress());
    }
    i2c_.configure({this,
                    [](void *ctx, bool rel) { static_cast<RingWire *>(ctx)->drive(0, rel); },
                    [](void *ctx, bool rel) { static_cast<RingWire *>(ctx)->drive(1, rel); },
                    [](void *ctx) { return static_cast<RingWire *>(ctx)->level(0); },
                    [](void *ctx) { return static_cast<RingWire *>(ctx)->level(1); },
                    [](void *, unsigned us) { IODelay(us); }},
                   kHalfUs, kStretchUs);
    return true;
  }

  void close()
  {
    for (unsigned i = 0; i < 2; ++i) {
      OSSafeReleaseNULL(map_[i]);
      reg_[i] = nullptr;
    }
  }

  int write(const Pair *pairs, unsigned count)
  {
    int error = begin();
    if (error) return error;
    for (unsigned i = 0; i < count && !error; ++i) {
      if (over()) {
        error = kLate;
        break;
      }
      const uint8_t buf[2] = {pairs[i].reg, pairs[i].value};
      error = mapError(i2c_.write(kAddress, buf, 2u));
    }
    end();
    IOSleep(1);
    return error;
  }

  int read(uint8_t reg, uint8_t *value)
  {
    int error = begin();
    if (error) return error;
    error = mapError(i2c_.writeRead(kAddress, &reg, 1u, value, 1u));
    end();
    return error;
  }

  void pause(unsigned us)
  {
    if (us < 1000u) IODelay(us);
    else IOSleep((us + 999u) / 1000u);
  }

  bool stop() const { return asked && asked(); }
};

}  // namespace baldur_ring
