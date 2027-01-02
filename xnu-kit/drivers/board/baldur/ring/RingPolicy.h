// SPDX-License-Identifier: BSD-2-Clause-Patent
// Visual policy for BaldurRing: maps user choice + tablet state (display/sleep/battery/temperature) to a Look.
// Pure C++; no kernel calls.
#pragma once
#include "RingCommand.h"

namespace baldur_ring {

enum class Mode : uint8_t { Off, One, Battery, Heat, Cycle, Turn };
constexpr unsigned kModes = 6;
constexpr const char *kModeName[kModes] = {
    "off", "one colour", "battery", "temperature", "slow colour cycle", "rotating colours",
};

struct Choice {
  Mode mode = Mode::Off;
  uint32_t colour = 0xffffffu;
  bool onlyOnCable = false;
};

struct World {
  bool lit = true, asleep = false, closing = false;
  int percent = -1;
  bool charging = false, cable = false;
  int32_t deci = -1000;  // tenths of a degree C; <= -1000 means unknown
};

enum class Kind : uint8_t { Dark, Steady, Breathing, Changing, Turning };
constexpr const char *kKindName[] = {"dark", "steady", "breathing", "changing colours", "turning colours"};

struct Look {
  Kind kind = Kind::Dark;
  uint32_t colour = 0;
  bool operator==(const Look &o) const { return kind == o.kind && colour == o.colour; }
};

// Half of full scale at 10 mA max -> ~5 mA mean per channel at peak brightness.
constexpr uint8_t kLevel = 128;
constexpr uint8_t kLow = 12;

constexpr int kChargeFrom[] = {16, 36, 66, 90};
constexpr int kChargeBack = 1;
constexpr uint32_t kChargeColour[] = {0xff0000u, 0xff5000u, 0xffb000u, 0x80ff00u, 0x00ff00u};

constexpr int kHeatFrom[] = {280, 320, 360, 400, 440};
constexpr int kHeatBack = 10;
constexpr uint32_t kHeatColour[] = {0x0000ffu, 0x00c0ffu, 0x00ff40u, 0xffc000u, 0xff5000u, 0xff0000u};

template <unsigned N>
constexpr unsigned bandOf(int value, const int (&from)[N], int back, unsigned before)
{
  unsigned band = 0;
  while (band < N && value >= from[band] - (before != ~0u && before > band ? back : 0)) ++band;
  return band;
}

class Policy {
  unsigned charge_ = ~0u, heat_ = ~0u;

 public:
  constexpr Policy() = default;
  Look look(const Choice &c, const World &w)
  {
    if (w.closing || w.asleep || c.mode == Mode::Off || (c.onlyOnCable && !w.cable)) return {};
    if (!w.lit && !(c.mode == Mode::Battery && w.charging)) return {};
    switch (c.mode) {
    case Mode::One:
      return c.colour ? Look{Kind::Steady, c.colour & 0xffffffu} : Look{};
    case Mode::Battery:
      if (w.percent < 0) return {};
      charge_ = bandOf(w.percent, kChargeFrom, kChargeBack, charge_);
      return {w.charging ? Kind::Breathing : Kind::Steady, kChargeColour[charge_]};
    case Mode::Heat:
      if (w.deci <= -1000) return {};
      heat_ = bandOf(w.deci, kHeatFrom, kHeatBack, heat_);
      return {Kind::Steady, kHeatColour[heat_]};
    case Mode::Cycle: return {Kind::Changing, 0};
    case Mode::Turn: return {Kind::Turning, 0};
    default: return {};
    }
  }
};

inline bool commandFor(const Look &look, Command *out)
{
  static constexpr Fade kSteady[] = {{500, kLevel, kLevel}};
  static constexpr Fade kBreath[] = {{2000, kLow, kLevel}, {400, kLevel, kLevel}, {2000, kLevel, kLow}, {400, kLow, kLow}};
  static constexpr uint32_t kWheel[] = {
      0xff0000u, 0xff6000u, 0xc0c000u, 0x20ff00u, 0x00ff80u, 0x00a0ffu, 0x0010ffu, 0x8000ffu, 0xff0080u,
  };
  static constexpr uint32_t kSlow[] = {0xff0000u, 0xffa000u, 0x00ff00u, 0x00c0ffu, 0x0000ffu, 0xc000ffu};
  switch (look.kind) {
  case Kind::Steady: return out->fades(colourOf(look.colour), kSteady, 1);
  case Kind::Breathing: return out->fades(colourOf(look.colour), kBreath, 4);
  case Kind::Changing: return out->changing(3000, kSlow, 6, kLevel);
  case Kind::Turning: return out->turning(3000, kWheel, 9, kLevel);
  default: return false;
  }
}

}  // namespace baldur_ring
