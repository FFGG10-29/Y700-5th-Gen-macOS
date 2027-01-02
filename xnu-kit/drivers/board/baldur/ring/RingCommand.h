// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mailbox command encoders for the AW22127 rear camera light ring (pure data in, bytes out; no kernel calls).
#pragma once
#include "RingHw.h"

namespace baldur_ring {

struct Colour {
  uint8_t r, g, b;
};
constexpr Colour colourOf(uint32_t rgb) { return {uint8_t(rgb >> 16), uint8_t(rgb >> 8), uint8_t(rgb)}; }

struct Fade {
  uint16_t ms;
  uint8_t from, to;
};

constexpr unsigned kMostFades = 4;
constexpr unsigned kMostColours = 9;
constexpr unsigned kLeastMs = 100;

class Command {
 public:
  static constexpr unsigned kMost = 21 + kLeds + kMostFades * 7;
  static_assert(kMost >= 21 + kMostColours * 3);

  uint8_t bytes[kMost] = {};
  unsigned length = 0;
  CurrentStep current = currentFor(kCap);

  bool fades(Colour colour, const Fade *steps, unsigned count)
  {
    length = 0;
    if (!steps || !count || count > kMostFades) return false;
    for (unsigned i = 0; i < count; ++i)
      if (steps[i].ms < kLeastMs) return false;
    const uint8_t head[] = {0x00, 0x80, 0x01, 0x01, 0x07, 0x00, 0x00, 0x01, 0x01, 0, 0,
                            0,    0x01, kLeds, uint8_t(count), 0, 0, 0, 0, 0, 0};
    for (uint8_t b : head) add(b);
    for (unsigned led = 0; led < kLeds; ++led) add(uint8_t(led));
    for (unsigned i = 0; i < count; ++i) {
      add16(steps[i].ms);
      add(steps[i].from);
      add(steps[i].to);
      add(colour, 255);
    }
    return true;
  }

  bool turning(uint16_t ms, const uint32_t *colours, unsigned count, uint8_t level)
  {
    return ring(2, 0x40, ms, ms, 0, colours, count, level);
  }

  bool changing(uint16_t ms, const uint32_t *colours, unsigned count, uint8_t level)
  {
    return ring(1, ms, 0x666, ms, 1, colours, count, level);
  }

  bool same(const Command &other) const
  {
    if (length != other.length || current.code != other.current.code) return false;
    for (unsigned i = 0; i < length; ++i)
      if (bytes[i] != other.bytes[i]) return false;
    return true;
  }

 private:
  void add(uint8_t byte) { bytes[length++] = byte; }
  void add16(uint16_t word)
  {
    add(uint8_t(word >> 8));
    add(uint8_t(word));
  }
  void add(Colour c, uint8_t level)
  {
    const uint8_t parts[] = {c.r, c.g, c.b};
    for (uint8_t part : parts) add(uint8_t((part * level + 254u) / 255u));
  }
  bool ring(uint8_t way, uint16_t pace, uint16_t time, uint16_t ms, uint8_t oneAfterAnother,
            const uint32_t *colours, unsigned count, uint8_t level)
  {
    length = 0;
    if (!colours || !count || count > kMostColours || ms < kLeastMs) return false;
    const uint8_t head[] = {0x00, 0x80, 0x00, 0x01, 0x04, 0x00, 0x00, way, 0, 0};
    for (uint8_t b : head) add(b);
    add16(pace);
    add16(time);
    add(oneAfterAnother);
    add(kLeds);
    add(1);
    add(uint8_t(count));
    for (unsigned i = 0; i < 3; ++i) add(0);
    for (unsigned i = 0; i < count; ++i) add(colourOf(colours[i]), level);
    return true;
  }
};

}  // namespace baldur_ring
