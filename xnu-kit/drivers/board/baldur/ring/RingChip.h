// SPDX-License-Identifier: BSD-2-Clause-Patent
// AW22127 protocol layer behind an abstract Wire (portable; no kernel headers).
// Enforces RingHw.h's register/value allowlist (<= 10 mA, page 0 only) and reads back Current and Enable.
#pragma once
#include "RingCommand.h"

namespace baldur_ring {

enum : int {
  kRefused = -1,
  kNotTaken = -84,
  kStopped = -4,
  kStranger = -19,
  kLate = -62,
};

struct Pair {
  uint8_t reg, value;
};
constexpr unsigned kTogether = 8;

struct State {
  uint8_t enable, processor, task, interruptOn, current, pst;
};

template <typename Wire>
class Chip {
  Wire &wire_;
  Pair waiting_[kTogether] = {};
  unsigned count_ = 0;
  int error_ = 0;

  void put(uint8_t reg, uint8_t value)
  {
    if (error_) return;
    if (!allowed(reg, value)) {
      error_ = kRefused;
      return;
    }
    waiting_[count_++] = {reg, value};
    if (count_ == kTogether) send();
  }
  int send()
  {
    const unsigned count = count_;
    count_ = 0;
    if (!error_ && count) error_ = wire_.write(waiting_, count);
    return error_;
  }
  void begin()
  {
    count_ = 0;
    error_ = 0;
  }

 public:
  uint8_t id = 0;
  bool on = false;

  constexpr explicit Chip(Wire &wire) : wire_(wire) {}

  int identify()
  {
    const int error = wire_.read(Id, &id);
    return error ? error : id == kChipId ? 0 : kStranger;
  }

  int look(State *s)
  {
    int error = wire_.read(Enable, &s->enable);
    if (!error) error = wire_.read(Processor, &s->processor);
    if (!error) error = wire_.read(Task, &s->task);
    if (!error) error = wire_.read(InterruptOn, &s->interruptOn);
    if (!error) error = wire_.read(Current, &s->current);
    if (!error) error = wire_.read(Pst, &s->pst);
    return error;
  }

  int show(const Command &command)
  {
    if (!command.length || command.length > Command::kMost) return kRefused;
    if (!allowed(Current, command.current.code)) return kRefused;
    begin();
    const bool worked = on;
    on = true;
    put(Page, 0);
    put(Enable, 1);
    if (send()) return error_;
    if (!worked) wire_.pause(3000);
    put(Current, command.current.code);
    if (send()) return error_;
    uint8_t now = 0;
    if ((error_ = wire_.read(Current, &now))) return error_;
    if (now != command.current.code) return kNotTaken;
    put(Pst, 0);
    put(Task, 1);
    put(Processor, 1);
    put(InterruptOn, 1);
    put(Processor, 3);
    put(Mailbox, command.bytes[0]);
    if (send()) return error_;
    for (unsigned i = 1; i < command.length && !error_; ++i) {
      if (count_ == 0 && wire_.stop()) return kStopped;
      put(Processor, 7);
      put(Mailbox, command.bytes[i]);
    }
    if (send()) return error_;
    put(Processor, 7);
    put(Task, 0x80);
    if (send()) return error_;
    if ((error_ = wire_.read(Enable, &now))) return error_;
    return (now & 1) ? 0 : kNotTaken;
  }

  int dark()
  {
    begin();
    put(Page, 0);
    put(Task, 0);
    put(Processor, 1);
    put(Enable, 0);
    if (send()) return error_;
    uint8_t now = 1;
    if ((error_ = wire_.read(Enable, &now))) return error_;
    if (now & 1) return kNotTaken;
    on = false;
    put(SoftReset, 0x55);
    return send();
  }
};
static_assert(kTogether % 2 == 0);

}  // namespace baldur_ring
