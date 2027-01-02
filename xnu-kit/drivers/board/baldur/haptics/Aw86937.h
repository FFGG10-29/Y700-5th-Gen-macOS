// SPDX-License-Identifier: BSD-2-Clause-Patent
// Awinic AW86937 LRA haptics driver chip (170 Hz, TB-323FU / baldur): plays short counter-braked RAM waveforms.
// One register write triggers playback and the chip halts automatically; loop count is always 0 (play once),
// boost is capped at 8500 mV (0x0f), gain <= 0x80, and continuous modes (RTP, CONT) are never selected.
// Pure C++ without IOKit: host tests execute this header directly against a chip model.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace baldur_aw {

// Limits from live-fdt.dtb (haptic_hv_l@5A, haptic_hv_r@5B).
constexpr uint32_t kBoostMv = 8500u;  // aw8693x_bst_vol_default
constexpr uint32_t kRatedMv = 1000u;  // aw8693x_cont_lra_vrms
constexpr uint8_t kBoostCode = uint8_t((kBoostMv - 6000u) / 250u + 5u);
constexpr uint8_t kFullGain = 0x80u;
static_assert(kBoostCode == 0x0fu, "8.5 V boost code");

enum Register : uint8_t {
  kReset = 0x00,
  kEvents = 0x02,
  kEventMask = 0x03,
  kPlay1 = 0x06,
  kPlay2 = 0x07,
  kPlay3 = 0x08,
  kPlay4 = 0x09,
  kWave1 = 0x0a,
  kWave2 = 0x0b,
  kLoops = 0x12,
  kCont1 = 0x18,
  kCont5 = 0x1c,
  kCont10 = 0x21,
  kBaseHigh = 0x2d,
  kBaseLow = 0x2e,
  kState = 0x3f,
  kMemoryAddress = 0x40,
  kMemory = 0x42,
  kSystem3 = 0x45,
  kSystem4 = 0x46,
  kPwm1 = 0x48,
  kPwm3 = 0x4a,
  kPwm4 = 0x4b,
  kBattery = 0x4c,
  kDetect1 = 0x4d,
  kDetect2 = 0x4e,
  kUnderVoltage = 0x56,
  kId = 0x57,
  kRevision = 0x59,
  kLock = 0x5e,
  kAnalog10 = 0x6f,
  kAnalog11 = 0x70,
  kAnalog13 = 0x72,
  kAnalog18 = 0x77,
  kAnalog24 = 0x7d,
};

constexpr uint16_t kChip = 0x9370u;
constexpr uint8_t kBoostBits = 0x7fu, kBoostOn = 1u << 5;
constexpr uint8_t kModeBits = 0x03u, kStopMode = 3u, kBrakeBoost = 1u << 2, kAutoBoost = 1u << 4;
constexpr uint8_t kGo = 1u, kMemoryOpen = 1u << 2, kStandby = 1u << 5;
constexpr uint8_t kFaults = 0xa6u;  // over-temp, over-current, UVLO, boost short
constexpr uint8_t kBase = 0x08u;    // RAM waveform table base 0x0800

enum Error : int {
  kOk = 0,
  kNoChip = -19,
  kNotKept = -84,
  kStillPlaying = -110,
  kFaulty = -5,
};

// 24 kHz sample rate, 141 samples/period = 170.2 Hz; drive cycle followed by inverted braking cycle.
constexpr unsigned kPeriod = 141u, kPeak = 120u;
struct Shape {
  unsigned drive, counter;
  unsigned strength;  // counter-braking amplitude in 64ths
  constexpr unsigned length() const { return drive + counter; }
};
constexpr Shape kShapes[] = {
    {141u, 141u, 48u},  // wave 1: key click (~11.8 ms)
    {212u, 140u, 61u},  // wave 2: long press (~14.7 ms)
};
constexpr unsigned kWaves = sizeof(kShapes) / sizeof(*kShapes);
constexpr unsigned kHeader = 1u + 4u * kWaves;
constexpr unsigned kLongestUs =
    (kShapes[0].length() > kShapes[1].length() ? kShapes[0] : kShapes[1]).length() * 1000u / 24u;
static_assert(kLongestUs <= 20000u, "waveform must finish within 20 ms");

struct Bank {
  uint8_t bytes[kHeader + kShapes[0].length() + kShapes[1].length()];
  uint32_t heatUs[kWaves];
};

constexpr Bank makeBank()
{
  Bank bank = {};
  unsigned at = kHeader;
  bank.bytes[0] = uint8_t(0x80u | kWaves);
  for (unsigned w = 0; w < kWaves; ++w) {
    const Shape &shape = kShapes[w];
    const unsigned begin = kBase * 256u + at;
    const unsigned end = begin + shape.length() - 1u;
    const uint8_t entry[4] = {
        uint8_t(begin >> 8), uint8_t(begin), uint8_t(end >> 8), uint8_t(end),
    };
    for (unsigned i = 0; i < 4u; ++i) bank.bytes[1u + 4u * w + i] = entry[i];
    // Integer sine recurrence: s(n+1) = 2*cos(w)*s(n) - s(n-1), scaled by 2^30.
    constexpr int64_t kTwoCos = 2145351833ll, kSinus = 47831818ll;
    int64_t before = -kSinus * kPeak, now = 0;
    uint64_t squares = 0;
    for (unsigned i = 0; i < shape.length(); ++i) {
      int64_t sample = now;
      if (i >= shape.drive) sample = -sample * int64_t(shape.strength) / 64;
      const int64_t rounded =
          (sample + (sample < 0 ? -(int64_t(1) << 29) : (int64_t(1) << 29))) / (int64_t(1) << 30);
      bank.bytes[at++] = uint8_t(rounded);
      squares += uint64_t(rounded * rounded);
      const int64_t next = ((kTwoCos * (now >> 8)) >> 22) - before;
      before = now;
      now = next;
    }
    bank.heatUs[w] =
        uint32_t(squares * (kBoostMv * kBoostMv / 1000u) / (128u * 128u) / (kRatedMv * kRatedMv / 1000u) * 1000u / 24u);
  }
  return bank;
}
inline constexpr Bank kBank = makeBank();

// Thermal equivalent duration at rated voltage (microseconds).
constexpr uint32_t heat(unsigned wave, uint8_t gain)
{
  return uint32_t(uint64_t(kBank.heatUs[wave - 1u]) * gain * gain / (kFullGain * kFullGain));
}

// Token-bucket thermal limiter: replenishes 1:1 with elapsed time up to 3 s rated-voltage equivalent.
struct Budget {
  static constexpr uint64_t kMost = 3000000ull;
  uint64_t left = kMost, since = 0;

  bool spend(uint64_t nowUs, uint32_t cost)
  {
    if (nowUs > since) {
      left += nowUs - since;
      if (left > kMost) left = kMost;
    }
    since = nowUs;
    if (left < cost) return false;
    left -= cost;
    return true;
  }
};

template <typename Bus>
class Chip {
 public:
  uint8_t address = 0, revision = 0, events = 0;
  uint16_t id = 0;

  constexpr Chip(Bus &b, uint8_t a) : address(a), bus(b) {}

  int identify()
  {
    uint8_t bytes[3] = {};
    const int error = bus.read(address, kId, bytes, 3u);
    if (error) return error;
    id = uint16_t(bytes[0] << 8 | bytes[1]);
    revision = bytes[2];
    return id == kChip ? kOk : kNoChip;
  }

  int prepare()
  {
    armedWave = armedGain = 0;
    int error = identify();
    if (error) return error;
    if ((error = set(kReset, 0xaau))) return error;
    bus.wait(3000u);
    if ((error = identify()) || (error = stop())) return error;
    if ((error = settings()) || (error = fillMemory()) || (error = arm())) return error;
    return bus.read(address, kEvents, &events, 1u);
  }

  int check()
  {
    uint8_t now[6] = {};
    const int error = bus.read(address, kPlay1, now, 6u);
    if (error) return error;
    const bool kept = (now[0] & kBoostBits) == (kBoostOn | kBoostCode) && now[1] == armedGain &&
                      armedGain <= kFullGain && (now[2] & (kModeBits | kBrakeBoost | kAutoBoost)) == kAutoBoost &&
                      now[4] == armedWave && !now[5];
    return kept && armedWave ? kOk : kNotKept;
  }

  int choose(uint8_t wave, uint8_t gain)
  {
    if (wave < 1u || wave > kWaves || gain > kFullGain) return kNotKept;
    int error = gain == armedGain ? kOk : set(kPlay2, gain);
    if (error) return error;
    armedGain = gain;
    if (wave != armedWave) error = set(kWave1, wave);
    if (!error) armedWave = wave;
    return error;
  }

  int go() { return set(kPlay4, kGo); }

  int resting(bool *yes)
  {
    uint8_t state = 0;
    const int error = bus.read(address, kState, &state, 1u);
    *yes = !error && !(state & 0x0fu);
    return error;
  }

  int faults()
  {
    const int error = bus.read(address, kEvents, &events, 1u);
    return error ? error : (events & kFaults) ? kFaulty : kOk;
  }

  int stop()
  {
    bool still = false;
    armedWave = 0;
    int error = change(kPlay3, kModeBits, kStopMode);
    if (!error) error = go();
    for (unsigned i = 0; !error && i < 8u; ++i) {
      if ((error = resting(&still)) || still) return error;
      bus.wait(2000u);
    }
    if (error) return error;
    if ((error = change(kSystem3, kStandby, kStandby)) || (error = change(kSystem3, kStandby, 0u)) ||
        (error = resting(&still)))
      return error;
    return still ? kOk : kStillPlaying;
  }

  int arm()
  {
    int error = change(kPlay3, kModeBits | kBrakeBoost | kAutoBoost, kAutoBoost);
    if (!error) error = change(kPlay1, kBoostBits, kBoostOn | kBoostCode);
    if (!error) error = set(kPlay2, 0u);
    if (!error) error = set(kWave1, 1u);
    if (!error) error = set(kWave2, 0u);
    if (!error) error = change(kLoops, 0xf0u, 0u);
    if (error) return error;
    armedWave = 1u;
    armedGain = 0u;
    uint8_t loops = 0xffu;
    if ((error = bus.read(address, kLoops, &loops, 1u))) return error;
    return (loops & 0xf0u) ? kNotKept : check();
  }

 private:
  Bus &bus;
  uint8_t armedWave = 0, armedGain = 0;

  int set(uint8_t reg, uint8_t value)
  {
    const uint8_t bytes[2] = {reg, value};
    return bus.write(address, bytes, 2u);
  }

  int change(uint8_t reg, uint8_t mask, uint8_t value)
  {
    uint8_t now = 0;
    const int error = bus.read(address, reg, &now, 1u);
    return error ? error : set(reg, uint8_t((now & ~mask) | value));
  }

  struct Setting {
    uint8_t reg, mask, value;
  };

  int settings()
  {
    static constexpr Setting kPlain[] = {
        {kEventMask, 0xffu, 0xffu},
        {kSystem4, 0x61u, 0x41u},
        {kCont1, 0x80u, 0x00u},
        {kCont5, 0x0fu, 0x08u},
        {kCont10, 0xffu, 0x04u},
        {kPwm1, 0x80u, 0x00u},
        {kPwm3, 0xffu, 0x80u | 0x3fu},
        {kPwm4, 0xffu, 0x32u},
        {kDetect1, 0x70u, 0x30u},
        {kDetect2, 0x07u, 0x02u},
        {kBattery, 0x40u, 0x00u},
    };
    static constexpr Setting kAnalog[] = {
        {kUnderVoltage, 0x03u, 0x00u},
        {kAnalog10, 0xffu, 0x1cu},
        {kAnalog11, 0xffu, 0x0eu},
        {kAnalog13, 0xffu, 0x03u},
        {kAnalog18, 0xffu, 0x80u},
        {kAnalog24, 0xffu, 0x41u},
    };
    int error = kOk;
    for (const Setting &s : kPlain)
      if (!error) error = s.mask == 0xffu ? set(s.reg, s.value) : change(s.reg, s.mask, s.value);
    if (error || (error = set(kLock, 0x7du))) return error;
    for (const Setting &s : kAnalog)
      if (!error) error = s.mask == 0xffu ? set(s.reg, s.value) : change(s.reg, s.mask, s.value);
    const int locked = set(kLock, 0x00u);
    return error ? error : locked;
  }

  int fillMemory()
  {
    constexpr unsigned kPiece = 32u;
    int error = change(kSystem3, kMemoryOpen, kMemoryOpen);
    if (error) return error;
    bus.wait(2000u);
    static constexpr uint8_t kStart[3] = {kMemoryAddress, kBase, 0u};
    error = change(kBaseHigh, 0x1fu, kBase);
    if (!error) error = set(kBaseLow, 0u);
    if (!error) error = bus.write(address, kStart, 3u);
    for (unsigned at = 0; !error && at < sizeof(kBank.bytes); at += kPiece) {
      uint8_t bytes[1u + kPiece] = {kMemory};
      unsigned n = 0;
      for (; n < kPiece && at + n < sizeof(kBank.bytes); ++n) bytes[1u + n] = kBank.bytes[at + n];
      error = bus.write(address, bytes, 1u + n);
    }
    if (!error) error = bus.write(address, kStart, 3u);
    for (unsigned at = 0; !error && at < sizeof(kBank.bytes); at += kPiece) {
      uint8_t bytes[kPiece] = {};
      const unsigned n =
          sizeof(kBank.bytes) - at < kPiece ? unsigned(sizeof(kBank.bytes) - at) : kPiece;
      error = bus.read(address, kMemory, bytes, n);
      for (unsigned i = 0; !error && i < n; ++i)
        if (bytes[i] != kBank.bytes[at + i]) error = kNotKept;
    }
    const int closed = change(kSystem3, kMemoryOpen, 0u);
    return error ? error : closed;
  }
};

}  // namespace baldur_aw
