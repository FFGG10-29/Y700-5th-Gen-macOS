// SPDX-License-Identifier: BSD-2-Clause-Patent
// QUP1 SE6 (i2c@a98000, GPIO 56/57) + reset GPIO 216/215 hardware bus for BaldurHaptics.
// Safe GCC 0x52008 vote RMW: shared with PCIe/Wi-Fi (bits 0..6), audio amps (bit 26), and wrapper clocks
// (bits 18..21). Bits are only ever added under interrupts-off with readback verification so concurrent
// writers can never have their bits clobbered or our bits silently lost.
#include "HapticsBus.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <machine/machine_routines.h>
extern "C" {
#include "GeniI2c.h"
}

using baldur_haptics::HapticsBus;
#define BH_LOG(format, ...) IOLog("BaldurHaptics: " format "\n", ##__VA_ARGS__)

namespace {

constexpr uint64_t kEnginePa = 0x00a98000ull;
constexpr uint64_t kGccPa = 0x00100000ull;
constexpr uint64_t kPinsPa = 0x0f100000ull;

constexpr uint32_t kVotePage = 0x52000u, kVoteAt = 0x8u;
constexpr uint32_t kVotes = (1u << 18) | (1u << 19) | (1u << 20) | (1u << 21) | (1u << 28);
constexpr uint32_t kSharedPage = 0x23000u, kEnginePage = 0x18000u;
constexpr uint32_t kShared[4] = {0x15cu, 0x148u, 0x140u, 0x144u};  // wrap1 core_2x, core, m_axi, s_ahb
constexpr uint32_t kBranch = 0x644u, kSource = 0x654u, kOff = 1u << 31;

constexpr unsigned kData = 56u, kClock = 57u;
constexpr unsigned kResetPin[HapticsBus::Motors] = {216u, 215u};
constexpr uint32_t kPull = 3u, kFunction = 0xfu << 2, kDrive = 7u << 6, kOutput = 1u << 9;
constexpr uint32_t kIsland = 1u << 11, kFromIsland = 1u << 12, kI2cPull = 1u << 13;

constexpr uint32_t kForceDefault = 0x20u, kOutputControl = 0x24u, kClockGating = 0x28u;
constexpr uint32_t kClockSelect = 0x7cu, kGsiEvents = 0xe18u, kDmaClockGating = 0xe30u;
// 400 kHz from 19.2 MHz: divider 2, SCL high 5, low 11, cycle 22.
constexpr uint32_t kClockConfig = (2u << 4) | 1u;
constexpr uint32_t kSclCounters = (5u << 20) | (11u << 10) | 22u;

volatile uint32_t *gVote, *gShared, *gGcc, *gEngine, *gData, *gClock, *gReset[HapticsBus::Motors];
GeniI2c gBus;

inline uint32_t rd(const volatile uint32_t *base, uint32_t offset)
{
  const uint32_t value = base[offset / 4u];
  __asm__ volatile("dmb oshld" ::: "memory");
  return value;
}

inline void wr(volatile uint32_t *base, uint32_t offset, uint32_t value)
{
  __asm__ volatile("dmb oshst" ::: "memory");
  base[offset / 4u] = value;
  __asm__ volatile("dsb osh" ::: "memory");
}

volatile uint32_t *mapRange(uint64_t physical, uint64_t bytes)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(physical, bytes);
  IOMemoryMap *mapped = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (memory) memory->release();
  return mapped ? reinterpret_cast<volatile uint32_t *>(mapped->getVirtualAddress()) : nullptr;
}

bool voted() { return (rd(gVote, kVoteAt) & kVotes) == kVotes; }

bool branchOn(const volatile uint32_t *page, uint32_t offset, uint32_t name)
{
  for (unsigned us = 0; us < 10000u && (rd(page, offset) & kOff); ++us) IODelay(1);
  const uint32_t value = rd(page, offset);
  if (value & kOff) BH_LOG("clock branch %#x stays off (%#x)", name + offset, value);
  return !(value & kOff);
}

// Additive-only RMW on shared GCC 0x52008 under interrupts-off, verified by readback.
bool clocksOn()
{
  for (unsigned attempt = 0; attempt < 8u && !voted(); ++attempt) {
    const boolean_t were = ml_set_interrupts_enabled(FALSE);
    wr(gVote, kVoteAt, rd(gVote, kVoteAt) | kVotes);
    (void)ml_set_interrupts_enabled(were);
    IODelay(10);
  }
  if (!voted()) {
    BH_LOG("GCC 0x52008 clock vote not taken (%#x)", rd(gVote, kVoteAt));
    return false;
  }
  for (uint32_t branch : kShared)
    if (!branchOn(gShared, branch, kSharedPage)) return false;
  return branchOn(gGcc, kBranch, kEnginePage);
}

bool isCrystal(uint32_t config) { return !(config & 0x3700u) && (config & 0x1fu) <= 1u; }

int crystalLevel(uint32_t *config, uint32_t *levels)
{
  *config = rd(gGcc, kSource + 4u);
  *levels = rd(gGcc, kSource + 0x14u);
  if (*levels & 1u) {
    for (int level = 0; level < 8; ++level)
      if (isCrystal(rd(gGcc, kSource + 0x1cu + 4u * uint32_t(level)))) return level;
    return -1;
  }
  if (isCrystal(*config)) return 0;
  wr(gGcc, kSource + 4u, (*config & ~(0x371fu | (1u << 20))) | 1u);
  wr(gGcc, kSource, rd(gGcc, kSource) | 1u);
  for (unsigned us = 0; us < 5000u && (rd(gGcc, kSource) & 1u); ++us) IODelay(1);
  return !(rd(gGcc, kSource) & 1u) && isCrystal(rd(gGcc, kSource + 4u)) ? 0 : -1;
}

uint32_t engineRead(void *, uint32_t reg) { return rd(gEngine, reg); }
void engineWrite(void *, uint32_t reg, uint32_t value) { wr(gEngine, reg, value); }

int openEngine()
{
  const uint32_t firmware = rd(gEngine, GENI_FW_REVISION);
  const uint32_t fused = rd(gEngine, GENI_IF_DISABLE);
  const uint32_t status = rd(gEngine, GENI_STATUS);
  const uint32_t clock = rd(gEngine, GENI_CLK_CFG);
  const uint32_t counters = rd(gEngine, GENI_SCL_COUNTERS);
  BH_LOG("i2c@a98000: fw=%#x disable=%#x status=%#x clk=%#x scl=%#x", firmware, fused, status, clock, counters);
  if (((firmware >> 8) & 0xffu) != GENI_PROTO_I2C) return -19;
  if (status & GENI_M_CMD_ACTIVE) return -16;
  if (fused & 1u) return -95;
  if (!(clock & 1u) || !counters) {
    uint32_t config = 0, levels = 0;
    const int level = crystalLevel(&config, &levels);
    if (level < 0) {
      BH_LOG("no 19.2 MHz clock level (src=%#x levels=%#x)", config, levels);
      return -5;
    }
    wr(gEngine, kClockGating, rd(gEngine, kClockGating) | 0x7fu);
    wr(gEngine, kDmaClockGating, rd(gEngine, kDmaClockGating) | 0xfu);
    wr(gEngine, kOutputControl, 0x7fu);
    wr(gEngine, kForceDefault, 1u);
    wr(gEngine, kClockSelect, uint32_t(level));
    wr(gEngine, GENI_CLK_CFG, kClockConfig);
    wr(gEngine, GENI_SCL_COUNTERS, kSclCounters);
  }
  wr(gEngine, kGsiEvents, 0u);
  const GeniIo io = {engineRead, engineWrite, nullptr};
  return geni_i2c_prepare(&gBus, &io, 0u, nullptr) ? -6 : 0;
}

}  // namespace

int HapticsBus::open(bool change)
{
  gData = mapRange(kPinsPa + kData * 0x1000ull, 0x1000ull);
  gClock = mapRange(kPinsPa + kClock * 0x1000ull, 0x1000ull);
  for (unsigned m = 0; m < Motors; ++m) gReset[m] = mapRange(kPinsPa + kResetPin[m] * 0x1000ull, 0x1000ull);
  gVote = mapRange(kGccPa + kVotePage, 0x1000ull);
  gShared = mapRange(kGccPa + kSharedPage, 0x1000ull);
  gGcc = mapRange(kGccPa + kEnginePage, 0x1000ull);
  if (!gData || !gClock || !gReset[Right] || !gReset[Left] || !gVote || !gShared || !gGcc) return -12;
  BH_LOG("pins: sda=%#x/%u scl=%#x/%u rstR=%#x/%u rstL=%#x/%u votes=%#x",
         rd(gData, 0), rd(gData, 4) & 1u, rd(gClock, 0), rd(gClock, 4) & 1u,
         rd(gReset[Right], 0), rd(gReset[Right], 4) & 1u, rd(gReset[Left], 0), rd(gReset[Left], 4) & 1u,
         rd(gVote, kVoteAt));
  volatile uint32_t *const wires[] = {gData, gClock};
  for (volatile uint32_t *pin : wires) {
    const uint32_t now = rd(pin, 0);
    const uint32_t wanted = (now & ~(kPull | kFunction | kDrive | kOutput)) | kPull | (1u << 2) | kI2cPull;
    if (now != wanted && (change || !(now & kFunction))) wr(pin, 0, wanted);
  }
  if (!clocksOn()) return -110;
  if (!(gEngine = mapRange(kEnginePa, 0x4000ull))) return -12;
  return openEngine();
}

bool HapticsBus::awake(unsigned motor) const { return motor < Motors && gReset[motor] && (rd(gReset[motor], 4) & 1u); }

void HapticsBus::quiet(unsigned motor)
{
  if (motor >= Motors) return;
  volatile uint32_t *pin = gReset[motor];
  if (!pin) return;
  wr(pin, 4, 0u);
  uint32_t setting = (rd(pin, 0) & ~(kPull | kFunction | kDrive)) | kPull | kOutput;
  if (setting & kIsland) setting |= kFromIsland;
  wr(pin, 0, setting);
}

void HapticsBus::restart(unsigned motor)
{
  if (motor >= Motors || !gReset[motor]) return;
  quiet(motor);
  IOSleep(2);
  wr(gReset[motor], 4, 2u);
  IOSleep(10);
}

int HapticsBus::write(uint8_t address, const uint8_t *bytes, unsigned n)
{
  return transfer(address, bytes, n, nullptr, 0u);
}

int HapticsBus::read(uint8_t address, uint8_t reg, uint8_t *bytes, unsigned n)
{
  return transfer(address, &reg, 1u, bytes, n);
}

void HapticsBus::wait(unsigned us)
{
  if (us < 1000u) IODelay(us);
  else IOSleep((us + 999u) / 1000u);
}

int HapticsBus::transfer(uint8_t address, const uint8_t *out, unsigned outBytes, uint8_t *in, unsigned inBytes)
{
  static unsigned complaints;
  if (!voted() && !clocksOn()) return -110;
  gBus.address = address;
  const int rc = inBytes ? geni_i2c_start_read_buffer(&gBus, out, outBytes, in, inBytes)
                         : geni_i2c_start_write_buffer(&gBus, out, outBytes);
  if (rc) return -16;
  int result = GeniPending;
  for (unsigned stage = 0; stage < 3u && result == GeniPending; ++stage) {
    for (unsigned step = 0; step < 500u && result == GeniPending; ++step) {
      result = geni_i2c_poll(&gBus);
      if (result == GeniPending) IODelay(10);
    }
    if (result == GeniPending) result = geni_i2c_timeout(&gBus);
  }
  if (result == GeniDone) return 0;
  uint32_t late = rd(gEngine, GENI_M_IRQ_STATUS);
  for (unsigned i = 0; i < 50u && !((late | gBus.error_status) & GENI_M_CMD_DONE); ++i) {
    IODelay(20);
    late |= rd(gEngine, GENI_M_IRQ_STATUS);
  }
  wr(gEngine, GENI_M_IRQ_CLEAR, 0xffffffffu);
  if (complaints++ < 12u)
    BH_LOG("i2c %#x reg %#x failed: err=%u status=%#x late=%#x", address, out[0], gBus.error, gBus.error_status, late);
  return gBus.error == GeniErrTimeout ? -110 : -5;
}
