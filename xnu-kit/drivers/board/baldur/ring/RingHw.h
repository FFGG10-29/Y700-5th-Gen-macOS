// SPDX-License-Identifier: BSD-2-Clause-Patent
// Rear camera light ring on TB-323FU (baldur): nine RGB LEDs behind an Awinic AW22127 @ I2C 0x6a (QUP1 SE5,
// GPIO 52 SDA / GPIO 53 SCL) with reset pin PMH0110 SID 3 GPIO 11 (SPMI PPID 0x392).
//
// The AW22127 runs its factory MCU program out of internal flash and accepts mailbox commands on page 0.
// Flash programming lives on other pages; this driver knows only page 0 and rejects every other page and
// every current step above kCap (10 mA).
#pragma once
#include <stdint.h>

namespace baldur_ring {

constexpr uint8_t kAddress = 0x6a;   // live-fdt.dtb: aw22xxx_led@6a on i2c@a94000
constexpr uint8_t kChipId = 0x27;
constexpr unsigned kLeds = 9;

enum Reg : uint8_t {
  Id = 0x00,
  SoftReset = 0x01,
  Enable = 0x02,       // bit 0: chip enabled
  Processor = 0x04,    // 1 stopped, 3 running, 7 running + mailbox byte ready
  Task = 0x05,         // 1 prepare command, 0x80 execute, 0 idle
  Mailbox = 0x06,
  InterruptOn = 0x09,
  Current = 0x0b,      // per-colour LED current cap; write takes effect only while Enable bit 0 is set
  Pst = 0x0c,          // cleared before each command
  Page = 0xff,
};

// Chip current steps in ascending order (mA, register code).
struct CurrentStep {
  uint8_t milliamps, code;
};
constexpr CurrentStep kCurrents[] = {
    {2, 0x08}, {3, 0x00}, {4, 0x09}, {6, 0x01}, {9, 0x02},
    {10, 0x0b}, {15, 0x03}, {20, 0x0c}, {30, 0x04},
};
constexpr unsigned kMostEver = 30;  // vendor upper bound on this tablet
constexpr unsigned kCap = 10;       // hard driver ceiling (<= 10 mA)
static_assert(kCap <= kMostEver && kCap >= kCurrents[0].milliamps);

// Largest step <= min(milliamps, kCap), and at least the smallest valid step.
constexpr CurrentStep currentFor(unsigned milliamps)
{
  CurrentStep best = kCurrents[0];
  for (const CurrentStep &step : kCurrents)
    if (step.milliamps <= milliamps && step.milliamps <= kCap) best = step;
  return best;
}
static_assert(currentFor(1000).milliamps == kCap && currentFor(0).milliamps == 2 && currentFor(5).milliamps == 4);

// Strict register/value allowlist: nothing outside page 0 and <= kCap current may ever be sent.
constexpr bool allowed(uint8_t reg, uint8_t value)
{
  switch (reg) {
  case SoftReset: return value == 0x55;
  case Enable: return value <= 1;
  case Processor: return value == 1 || value == 3 || value == 7;
  case Task: return value <= 1 || value == 0x80;
  case Mailbox: return true;
  case InterruptOn: return value == 1;
  case Current:
    for (const CurrentStep &step : kCurrents)
      if (step.code == value) return step.milliamps <= kCap;
    return false;
  case Pst: return value == 0;
  case Page: return value == 0;
  default: return false;
  }
}

// Reset pin: PMH0110 SID 3 GPIO 11 (pinctrl@8800, led_reset_ctrl_default) -> PPID 0x392.
constexpr uint16_t kResetPin = uint16_t(3u << 8 | (0x88u + 11u - 1u));
static_assert(kResetPin == 0x392u);

enum PinReg : uint8_t {
  PinType = 0x04,
  PinSubtype = 0x05,
  PinStatus = 0x10,    // bit 0: pin input level (valid when input buffer enabled)
  PinMode = 0x40,      // 0 input, 1 output, 2 both, 3 analog
  PinSupply = 0x41,    // power-source select
  PinPull = 0x42,      // 0..3 up, 4 down, 5 none
  PinOut = 0x44,       // bit 7: level; bits 3:0: source (0 = register)
  PinStrength = 0x45,  // bits 1:0: 1 low, 2 medium, 3 high; bits 5:4: 0 push-pull
  PinEnable = 0x46,    // bit 7: peripheral enable (read-only here)
};
constexpr uint8_t kPinType = 0x10;
constexpr uint8_t kPinSubtype = 0x12;  // LV GPIO, two supplies
constexpr uint8_t kPinHigh = 0x80;
constexpr uint8_t kPinOn = 0x80;

// led_reset_ctrl_default: output high, power-source 1, bias-disable (5), medium drive strength (2).
constexpr int pinWanted(uint8_t reg)
{
  switch (reg) {
  case PinMode: return 1;
  case PinSupply: return 1;
  case PinPull: return 5;
  case PinOut: return kPinHigh;
  case PinStrength: return 2;
  default: return -1;
  }
}

struct Pin {
  uint8_t type = 0, subtype = 0, status = 0, mode = 0, supply = 0, pull = 0, out = 0, strength = 0, enable = 0;

  bool high() const { return (enable & kPinOn) && (mode == 1 ? (out & kPinHigh) != 0 : (status & 1) != 0); }

  // States from which this driver may raise the pin: an enabled LV GPIO (0x10.0x12) that is currently low,
  // either configured as input with output register 0 or as a register-driven output driving low.
  bool holdsReset() const
  {
    if (type != kPinType || subtype != kPinSubtype || !(enable & kPinOn) || high()) return false;
    return mode == 0 ? !out : (mode == 1 || mode == 2) && !(out & 0x8f);
  }

  int at(uint8_t reg) const
  {
    switch (reg) {
    case PinMode: return mode;
    case PinSupply: return supply;
    case PinPull: return pull;
    case PinOut: return out;
    case PinStrength: return strength;
    default: return -1;
    }
  }

  bool sameSettings(const Pin &o) const
  {
    return type == o.type && subtype == o.subtype && mode == o.mode && supply == o.supply && pull == o.pull &&
           out == o.out && strength == o.strength && enable == o.enable;
  }
};

}  // namespace baldur_ring
