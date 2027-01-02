// SPDX-License-Identifier: BSD-2-Clause-Patent
// What an SD card reports about itself, decoded from its registers (SD Physical Layer Simplified Specification 9.00). A 136-bit
// register is held as Linux's mmc core holds it (drivers/mmc/core/sd.c): word 0 has bits 127:96, word 3 bits 31:0.
#pragma once
#include <stdint.h>

namespace sm8750sdhc {

// Bits [start + size - 1 : start]; size 1..32.
inline uint32_t registerBits(const uint32_t r[4], unsigned start, unsigned size)
{
  uint64_t v = r[3 - start / 32];
  if (start / 32 < 3) v |= uint64_t(r[2 - start / 32]) << 32;
  return uint32_t((v >> (start % 32)) & (size == 32 ? 0xffffffffull : (1ull << size) - 1));
}

struct Csd {
  uint64_t blocks = 0;            // of 512 bytes
  bool blockAddressed = false;    // SDHC, SDXC and SDUC take block numbers; SDSC takes byte addresses
  bool ultraCapacity = false;     // CSD v3.0 (SDUC): requires CMD22 38-bit address extension before data transfers
  bool writeProtected = false;    // PERM_WRITE_PROTECT or TMP_WRITE_PROTECT
  bool switchClass = false;       // command class 10: CMD6
};

// Section 5.3: CSD v1.0 (SDSC), v2.0 (SDHC/SDXC up to 2 TiB), and v3.0 (SDUC > 2 TiB, 28-bit C_SIZE).
inline bool decodeCsd(const uint32_t r[4], Csd &csd)
{
  csd = Csd();
  const uint32_t version = registerBits(r, 126, 2);
  if (version == 0) {
    const uint64_t size = registerBits(r, 62, 12) + 1ull;
    const uint32_t shift = registerBits(r, 47, 3) + 2 + registerBits(r, 80, 4);
    if (shift < 9) return false;
    csd.blocks = size << (shift - 9);
  } else if (version == 1) {
    csd.blocks = (registerBits(r, 48, 22) + 1ull) << 10;
    csd.blockAddressed = true;
  } else if (version == 2) {
    csd.blocks = (registerBits(r, 48, 28) + 1ull) << 10;
    csd.blockAddressed = true;
    csd.ultraCapacity = true;
  } else {
    return false;
  }
  csd.writeProtected = registerBits(r, 12, 2) != 0;
  csd.switchClass = registerBits(r, 84, 12) & (1u << 10);
  return true;
}

// Section 5.2: the five characters of the product name, printable, trailing spaces removed.
inline void cidName(const uint32_t cid[4], char name[6])
{
  unsigned n = 0;
  for (unsigned i = 0; i < 5; ++i) {
    const char c = char(registerBits(cid, 96 - 8 * i, 8));
    name[i] = c >= 0x20 && c < 0x7f ? c : ' ';
    if (name[i] != ' ') n = i + 1;
  }
  name[n] = 0;
}

// Bus speed modes: the CMD6 function numbers of group 1 (section 4.3.10).
enum class Speed : uint8_t { sdr12 = 0, sdr25 = 1, sdr50 = 2, sdr104 = 3 };
constexpr uint32_t kSdr104Hz = 200000000, kUhsHz = 100000000, kHighSpeedHz = 50000000, kDefaultHz = 25000000, kIdentifyHz = 400000;

// The mode from CMD6's support bits (byte 13 of its status), as sd_update_bus_speed_mode picks it without DDR50.
// SDR104 targets 200 MHz with SDCC5 CMD19 DLL phase tuning and falls back cleanly to 100 MHz feedback-clock mode
// if the card or BH201 retimer does not yield a stable 200 MHz tuning window.
inline Speed pickUhs(uint8_t support, bool sdr50NeedsTuning)
{
  if (support & (1u << 3)) return Speed::sdr104;
  if ((support & (1u << 2)) && !sdr50NeedsTuning) return Speed::sdr50;
  if (support & (1u << 1)) return Speed::sdr25;
  return Speed::sdr12;
}
inline uint32_t uhsHz(Speed s, bool allow200Mhz = false)
{
  if (s == Speed::sdr104 && allow200Mhz) return kSdr104Hz;
  return s >= Speed::sdr50 ? kUhsHz : s == Speed::sdr25 ? kHighSpeedHz : kDefaultHz;
}

}  // namespace sm8750sdhc
