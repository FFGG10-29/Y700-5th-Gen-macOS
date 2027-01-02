// SPDX-License-Identifier: BSD-2-Clause-Patent
// SPMI v8 XPU-gated bus adapter for BaldurRing's reset pin (PMH0110 SID 3 GPIO 11, PPID 0x392).
// Wraps sm8850spmi::Peripheral (Sm8850Spmi.h) so BOTH the kext and host tests execute the exact same
// AGENTS.md Rule 3 safety checks:
//   - Max peripherals = 8192 (bus0 + bus1 <= 8192, never hardcoded < 2048)
//   - Before ANY write: verify chnl_owner == 0 (EE 0), perform read-only ExtReadL on chnls + 0x200 * apid
//     confirming TYPE/SUBTYPE matches obsrvr + 0x20 * apid AND equals expected 0x10.0x12.
#pragma once
#include <Sm8850Spmi.h>
#include "RingHw.h"

namespace baldur_ring {

class SpmiPinBus {
 public:
  sm8850spmi::Peripheral pmic;
  const char *lastError = nullptr;
  int last = 0;

  constexpr SpmiPinBus() = default;
  void setIo(const sm8850spmi::Io &io) { io_ = io; }

  // Read-only discovery on bus 0 (observer channel only).
  bool find(bool *ours)
  {
    *ours = false;
    lastError = pmic.open(io_, kResetPin);
    if (lastError) {
      last = -19;
      return false;
    }
    *ours = (pmic.owner == 0);
    last = 0;
    return true;
  }

  // XPU write gate: verifies owner == 0, expected TYPE/SUBTYPE == 0x10.0x12, and chnl TYPE/SUBTYPE == obsv TYPE/SUBTYPE.
  bool openOwn()
  {
    if (pmic.type != kPinType || pmic.subtype != kPinSubtype) {
      lastError = "unexpected peripheral TYPE/SUBTYPE on observer channel";
      last = -17;
      return false;
    }
    lastError = pmic.allowWrites();
    if (lastError) {
      last = -13;
      return false;
    }
    last = 0;
    return true;
  }

  bool read(uint8_t reg, uint8_t *value)
  {
    if (!pmic.read(reg, value, 1u)) {
      last = -5;
      return false;
    }
    return true;
  }

  bool write(uint8_t reg, uint8_t value)
  {
    if (!pmic.writable() || pmic.type != kPinType || pmic.subtype != kPinSubtype) {
      last = -13;
      return false;
    }
    if (!pmic.write(reg, value)) {
      last = -5;
      return false;
    }
    return true;
  }

 private:
  sm8850spmi::Io io_ = {};
};

}  // namespace baldur_ring
