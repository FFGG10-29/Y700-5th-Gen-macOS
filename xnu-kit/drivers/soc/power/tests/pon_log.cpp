// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for PonLog.h (PMK8850 SDAM 0x7400/0x7500 58-entry ring decoder).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "PonLog.h"

using namespace baldur_pon;

#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);        \
      std::exit(1);                                                            \
    }                                                                          \
  } while (0)

struct Chip {
  uint8_t ring[kBytes] = {};
  unsigned cursor;

  explicit Chip(unsigned at, unsigned banks = kBanks) : cursor(at), numBanks(banks)
  {
    // Poison unused second bank when testing 1-bank rings to ensure decoder never reads past bank 0.
    if (numBanks < kBanks)
      std::memset(ring + ringBytes(numBanks), 0xaa, kBytes - ringBytes(numBanks));
  }

  unsigned numBanks;

  void put(uint8_t state, uint8_t event, unsigned data)
  {
    const unsigned size = ringBytes(numBanks);
    const uint8_t raw[4] = {state, event, uint8_t(data >> 8), uint8_t(data)};
    for (uint8_t b : raw) {
      ring[cursor] = b;
      cursor = (cursor + 1u) % size;
    }
  }

  void rise(unsigned trig)
  {
    put(5, 3, 55);
    put(5, 1, trig);
    put(1, 13, 0);
    put(1, 15, 0);
    put(1, 8, 0);
    put(3, 14, 0);
  }
  void hard()
  {
    put(4, 6, 0x0084);
    put(4, 7, 7);
    rise(0x0085);
  }
  void warm()
  {
    put(4, 6, 0x11c4);
    put(4, 7, 1);
    put(7, 15, 0);
    put(7, 8, 1);
    put(3, 14, 0);
  }
  void lost()
  {
    put(0, 9, 0x0400);
    put(0, 10, 0);
    put(0, 0x10, 0x0440);
    put(0, 4, 0);
    rise(0x0640);
  }

  Summary now() const { return summary(ring, cursor, numBanks); }

  std::string text() const
  {
    std::string all;
    for (unsigned back = ringEntries(numBanks); back-- > 0;) {
      char one[40];
      word(entry(ring, cursor, back, numBanks), one, sizeof(one), std::snprintf);
      if (*one) {
        all += one;
        all += ' ';
      }
    }
    return all;
  }
};

int main()
{
  static_assert(kEntries == 58u, "PMK8850 SDAM ring holds 58 entries");
  static_assert(bankCount(0) == 1u && bankCount(1) == 2u && bankCount(2) == 0u, "1..kBanks valid");
  static_assert(ringBytes(1) == 117u && ringBytes(2) == 234u && ringBytes(0) == 0u && ringBytes(3) == 0u);
  static_assert(ringEntries(1) == 29u && ringEntries(2) == 58u);

  // 2-bank header validation
  CHECK(next(1, 0x4b, 0) == 0 && next(1, 0xbf, 0) == 116 &&
        next(1, 0x4b, 1) == 117 && next(1, 0xbf, 1) == 233);
  // 1-bank header validation (header[0] == 0 -> 1 active bank, bank 0 valid, bank 1 invalid)
  CHECK(next(0, 0x4b, 0) == 0 && next(0, 0xbf, 0) == 116 && next(0, 0x4b, 1) < 0);
  // Out-of-range banks (>= kBanks), reg, or bank index rejected
  CHECK(next(2, 0x4b, 0) < 0 && next(kBanks, 0x4b, 0) < 0 && next(1, 0x4a, 0) < 0 &&
        next(1, 0xc0, 0) < 0 && next(1, 0x4b, 2) < 0 && next(0xff, 0xff, 0xff) < 0);

  // 1-bank ring wrap-around & decode test (with bank 1 poisoned)
  for (unsigned at = 0; at < kBankBytes; ++at) {
    Chip c(at, 1u);
    CHECK(!c.now().used && !c.now().resetType && !c.now().trigger && c.text().empty());
    c.hard();
    CHECK(c.now().used == 8u && c.now().starts == 1u && c.now().resetType == kHard &&
          c.now().trigger == 0x0085u && !c.now().supplyLost);
    CHECK(c.text() == "reset:ps-hold type:hard start:hard-reset up ");
    c.lost();
    CHECK(c.now().resetType == kHard && c.now().trigger == kSmpl &&
          c.now().supplyLost == 1u && c.now().starts == 2u);
    unsigned lost = 1;
    for (; c.now().resetType && lost < 100u; ++lost) c.lost();
    CHECK(lost == 3u && c.now().supplyLost >= 2u && c.now().used == ringEntries(1u));
  }

  for (unsigned at = 0; at < kBytes; ++at) {
    Chip c(at);
    CHECK(!c.now().used && !c.now().resetType && !c.now().trigger && c.text().empty());
    c.hard();
    CHECK(c.now().used == 8u && c.now().starts == 1u && c.now().resetType == kHard &&
          c.now().trigger == 0x0085u && !c.now().supplyLost);
    CHECK(c.text() == "reset:ps-hold type:hard start:hard-reset up ");

    c.lost();
    CHECK(c.now().resetType == kHard && c.now().trigger == kSmpl &&
          c.now().supplyLost == 1u && c.now().starts == 2u);
    CHECK(c.text() ==
          "reset:ps-hold type:hard start:hard-reset up fault0:0400 fault1:0440(low-supply) start:supply-back up ");

    unsigned lost = 1;
    for (; c.now().resetType && lost < 100u; ++lost) c.lost();
    CHECK(lost == 6u && c.now().supplyLost >= 5u && c.now().used == kEntries);

    c.hard();
    CHECK(c.now().resetType == kHard && !c.now().supplyLost);
    c.warm();
    CHECK(c.now().resetType == kWarm && c.now().trigger == 0x0085u);
    c.lost();
    CHECK(c.now().resetType == kWarm && c.now().supplyLost == 1u);
  }

  char one[40];
  word({4, 7, 0, 4}, one, sizeof(one), std::snprintf);
  CHECK(std::strcmp(one, "type:off") == 0);
  word({5, 1, 0x71, 0xc2}, one, sizeof(one), std::snprintf);
  CHECK(std::strcmp(one, "start:charger") == 0);
  word({5, 1, 0x12, 0x34}, one, sizeof(one), std::snprintf);
  CHECK(std::strcmp(one, "start:1234") == 0);
  word({0, 0x1c, 0xff, 0xff}, one, sizeof(one), std::snprintf);
  CHECK(std::strcmp(one, "fault13:ffff(low-supply)") == 0);
  std::puts("pon-log: all host tests passed");
  return 0;
}
