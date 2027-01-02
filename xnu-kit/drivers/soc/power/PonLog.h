// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only decoder for the PMK8850 power-on / reset / fault ring ("PON log"): 58 four-byte entries kept across
// restarts in SDAM blocks 0x7400 and 0x7500 (PPID 0x074 and 0x075, live-fdt.dtb: qcom,pmic-pon-log).
//
// Two 117-byte banks form a 234-byte ring buffer; each entry is {state, event, data_hi, data_lo}.
// This file performs zero hardware I/O and zero SPMI writes — it only decodes bytes read from the observer channels.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace baldur_pon {

constexpr uint16_t kFirstPpid = 0x074u;  // PMK8850 SID 0, SDAM 0x7400 & 0x7500
constexpr unsigned kBanks = 2u;
constexpr unsigned kFirst = 0x4bu;
constexpr unsigned kBankBytes = 117u;
constexpr unsigned kBytes = kBanks * kBankBytes;
constexpr unsigned kEntries = kBytes / 4u;  // 58 entries
constexpr uint8_t kBanksReg = 0x45u, kNextReg = 0x46u, kBankReg = 0x47u;

enum Event : uint8_t {
  kTrigger = 1,
  kResetTrigger = 6,
  kResetType = 7,
  kFault = 9,
  kFault3 = 10,
  kStarted = 14,
  kFirstSid = 0x10,
  kLastSid = 0x1c,
};

enum Type : uint8_t {
  kWarm = 1,
  kShutdown = 4,
  kHard = 7,
};

constexpr uint16_t kSmpl = 0x0640u;  // automatic restart after brief supply loss
constexpr uint8_t kUvlo = 1u << 6;   // low-supply UVLO bit in fault low byte

struct Entry {
  uint8_t state, event, hi, lo;
  uint16_t data() const { return uint16_t((uint16_t(hi) << 8) | lo); }
  bool unused() const { return !(state | event | hi | lo); }
};

// Active bank count (1..kBanks) from header register 0x45 (`num_banks - 1`), or 0 if invalid.
constexpr unsigned bankCount(uint8_t banks)
{
  return banks < kBanks ? unsigned(banks) + 1u : 0u;
}

constexpr unsigned ringBytes(unsigned numBanks)
{
  return (numBanks >= 1u && numBanks <= kBanks) ? numBanks * kBankBytes : 0u;
}

constexpr unsigned ringEntries(unsigned numBanks)
{
  return ringBytes(numBanks) / 4u;
}

// Next write cursor inside the active ring (0 .. numBanks * kBankBytes - 1), or -1 if header registers are invalid.
constexpr int next(uint8_t banks, uint8_t reg, uint8_t bank)
{
  const unsigned count = bankCount(banks);
  return (!count || reg < kFirst || reg >= kFirst + kBankBytes || bank >= count)
             ? -1
             : int(bank * kBankBytes + reg - kFirst);
}

// Entry indexed backwards from `next`: back = 0 is newest, ringEntries(numBanks) - 1 is oldest.
inline Entry entry(const uint8_t (&ring)[kBytes], unsigned nextPos, unsigned back, unsigned numBanks = kBanks)
{
  const unsigned size = ringBytes(numBanks);
  if (!size || back >= size / 4u) return {0, 0, 0, 0};
  uint8_t b[4] = {};
  for (unsigned i = 0; i < 4u; ++i)
    b[i] = ring[(nextPos + 2u * size - 4u * (back + 1u) + i) % size];
  return {b[0], b[1], b[2], b[3]};
}

struct Summary {
  unsigned used;        // non-zero entries present in ring
  unsigned starts;      // boots that reached kStarted
  unsigned supplyLost;  // SMPL restarts since most recent recorded reset type
  uint8_t resetType;    // newest kResetType (0 if none left in ring)
  uint16_t trigger;     // newest kTrigger (0 if none left)
};

inline Summary summary(const uint8_t (&ring)[kBytes], unsigned nextPos, unsigned numBanks = kBanks)
{
  Summary s = {};
  const unsigned entries = ringEntries(numBanks);
  for (unsigned back = 0; back < entries; ++back) {
    const Entry e = entry(ring, nextPos, back, numBanks);
    s.used += !e.unused();
    s.starts += (e.event == kStarted);
    if (e.event == kResetType && !s.resetType) s.resetType = e.lo;
    if (e.event == kTrigger && !s.trigger) s.trigger = e.data();
    if (e.event == kTrigger && e.data() == kSmpl && !s.resetType) ++s.supplyLost;
  }
  return s;
}

inline const char *type(uint8_t t)
{
  return t == kHard ? "hard" : t == kWarm ? "warm" : t == kShutdown ? "off" : "unknown";
}

inline const char *trigger(uint16_t data, bool reset)
{
  switch (data) {
  case 0x0084u: return "ps-hold";
  case 0x0085u: return reset ? "software" : "hard-reset";
  case 0x0087u: return "power-key";
  case 0x0621u: return "clock";
  case kSmpl: return "supply-back";
  case 0x18c0u: return "cable";
  case 0x71c2u:
  case 0x81c2u: return "charger";
  default: return nullptr;
  }
}

// Format one significant entry as a token; leaves out[0] == '\0' for routine boilerplate entries.
template <typename Print>
inline void word(const Entry &e, char *out, size_t size, Print print)
{
  if (!out || !size) return;
  out[0] = '\0';
  if (e.event == kTrigger || e.event == kResetTrigger) {
    const char *name = trigger(e.data(), e.event == kResetTrigger);
    if (name) print(out, size, "%s:%s", e.event == kTrigger ? "start" : "reset", name);
    else print(out, size, "%s:%04x", e.event == kTrigger ? "start" : "reset", e.data());
  } else if (e.event == kResetType) {
    print(out, size, "type:%s", type(e.lo));
  } else if (e.event == kFault || (e.event >= kFirstSid && e.event <= kLastSid)) {
    const unsigned sid = e.event == kFault ? 0u : unsigned(e.event - kFirstSid + 1u);
    if (e.data()) print(out, size, "fault%u:%04x%s", sid, e.data(), (e.lo & kUvlo) ? "(low-supply)" : "");
  } else if (e.event == kStarted) {
    print(out, size, "up");
  }
}

}  // namespace baldur_pon
