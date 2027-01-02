// SPDX-License-Identifier: BSD-2-Clause-Patent
// PMH0110 SID 3 GPIO 11 (SPMI 0x392) reset-pin state machine for BaldurRing.
// Only touches the five configuration registers in RingHw.h, and only writes either pinWanted(reg) or the exact
// value snapshotted at startup, with mandatory readback after every write and full rollback on failure.
#pragma once
#include "RingChip.h"
#include "RingHw.h"

namespace baldur_ring {

enum : int {
  kPinDead = -5,
  kPinKept = -85,
  kPinStrange = -17,
};

template <typename Bus>
class ResetPin {
  static constexpr PinReg kUp[] = {PinSupply, PinStrength, PinOut, PinMode, PinPull};
  static constexpr PinReg kDown[] = {PinOut, PinPull, PinMode, PinStrength, PinSupply};
  static constexpr unsigned kTries = 3;

  Bus &bus_;
  Pin found_;
  bool known_ = false, ours_ = false, open_ = false, up_ = false;
  uint32_t touched_ = 0;

  static constexpr uint32_t bit(PinReg reg) { return 1u << (reg - PinMode); }
  bool over() const { return late && late(); }

  int set(PinReg reg, uint8_t value)
  {
    if (value != pinWanted(reg) && value != found_.at(reg)) return kRefused;
    if (over()) return kLate;
    touched_ |= bit(reg);
    const bool sent = bus_.write(reg, value);
    if (over()) return kLate;
    uint8_t now = 0;
    const bool seen = bus_.read(reg, &now);
    failedAt = reg;
    says = now;
    if (!sent || !seen) return kPinDead;
    return now == value ? 0 : kPinKept;
  }

 public:
  bool (*asked)() = nullptr;
  bool (*late)() = nullptr;
  uint8_t failedAt = 0, says = 0;

  constexpr explicit ResetPin(Bus &bus) : bus_(bus) {}

  const Pin &found() const { return found_; }
  bool known() const { return known_; }
  bool ours() const { return ours_; }
  bool raised() const { return touched_ != 0; }
  bool up() const { return up_; }
  bool low() const { return !(touched_ & bit(PinOut)); }
  bool mayRaise() const { return known_ && ours_ && found_.holdsReset(); }

  bool read(Pin *p)
  {
    return bus_.read(PinType, &p->type) && bus_.read(PinSubtype, &p->subtype) &&
           bus_.read(PinStatus, &p->status) && bus_.read(PinMode, &p->mode) &&
           bus_.read(PinSupply, &p->supply) && bus_.read(PinPull, &p->pull) &&
           bus_.read(PinOut, &p->out) && bus_.read(PinStrength, &p->strength) &&
           bus_.read(PinEnable, &p->enable);
  }

  // Read-only survey at startup: writes nothing.
  bool look() { return known_ = bus_.find(&ours_) && read(&found_); }

  int raise()
  {
    if (!mayRaise()) return kPinStrange;
    if (over()) return kLate;
    if (!open_ && !(open_ = bus_.openOwn())) return kPinDead;
    Pin now;
    if (!read(&now)) return kPinDead;
    if (!now.sameSettings(found_)) return kPinStrange;
    int error = 0;
    for (const PinReg reg : kUp) {
      error = (asked && asked()) ? int(kStopped) : set(reg, uint8_t(pinWanted(reg)));
      if (error) break;
    }
    if (error) {
      const uint8_t at = failedAt, said = says;
      (void)restore();
      failedAt = at;
      says = said;
    }
    up_ = !error;
    return error;
  }

  int restore()
  {
    up_ = false;
    int error = 0;
    for (const PinReg reg : kDown) {
      if (!(touched_ & bit(reg))) continue;
      int now = 0;
      for (unsigned i = 0; i < kTries; ++i) {
        now = set(reg, uint8_t(found_.at(reg)));
        if (!now || now == kLate) break;
      }
      if (!now) touched_ &= ~bit(reg);
      else if (!error) error = now;
      if (now == kLate) return kLate;
    }
    return error;
  }
};

}  // namespace baldur_ring
