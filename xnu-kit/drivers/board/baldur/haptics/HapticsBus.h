// SPDX-License-Identifier: BSD-2-Clause-Patent
// QUP1 SE6 (i2c@a98000, GPIO 56 SDA / 57 SCL) bus and reset pins (GPIO 216 Right / 215 Left)
// for the two AW86937 haptics controllers on TB-323FU (baldur).
#pragma once
#include <stdint.h>

namespace baldur_haptics {

class HapticsBus {
 public:
  enum Motor : unsigned { Right, Left, Motors };  // 0x5a, 0x5b (board _l/_r labels are swapped vs DT)
  static constexpr uint8_t kAddress[Motors] = {0x5au, 0x5bu};

  int open(bool change);
  bool awake(unsigned motor) const;
  void restart(unsigned motor);
  void quiet(unsigned motor);  // puts chip in reset immediately (single MMIO write; safe from any thread)
  int write(uint8_t address, const uint8_t *bytes, unsigned n);
  int read(uint8_t address, uint8_t reg, uint8_t *bytes, unsigned n);
  void wait(unsigned us);

 private:
  int transfer(uint8_t address, const uint8_t *out, unsigned outBytes, uint8_t *in, unsigned inBytes);
};

}  // namespace baldur_haptics
