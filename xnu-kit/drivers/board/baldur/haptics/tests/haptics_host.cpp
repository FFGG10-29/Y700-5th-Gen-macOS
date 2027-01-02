// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurHaptics:
//   - AW86937 waveform bank accuracy, counter-braking physics, thermal Budget limiter
//   - AW86937 Chip<Bus> register protocol (8.5 V cap, <= 0x80 gain, RAM-only single-shot mode,
//     settings lock/unlock, RAM readback verification, check() power-loss detection, fault reporting,
//     stop()/standby recovery, and transfer failure injection)
//   - GENI I2C FIFO state machine (GeniI2c.c: prepare, write, read, buffered read/write, timeout cancel->abort, recover)
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "Aw86937.h"
extern "C" {
#include "GeniI2c.h"
}

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      std::exit(1);                                                            \
    }                                                                          \
  } while (0)

namespace {

using namespace baldur_aw;

uint64_t gNowUs = 1000000ull;

struct Played {
  uint64_t at;
  uint8_t address, wave, gain;
};

struct AwModel {
  uint8_t reg[128] = {};
  uint8_t memory[0x2000] = {};
  unsigned pointer = 0;
  bool stuck = false;
  bool deaf = false;
  uint64_t busyUntil = 0;
  std::vector<Played> played;

  AwModel() { resetState(); }

  void resetState()
  {
    std::memset(reg, 0, sizeof(reg));
    std::memset(memory, 0xa5, sizeof(memory));
    reg[kId] = 0x93;
    reg[kId + 1] = 0x70;
    reg[kRevision] = 0x01;
    reg[kPlay1] = 0x1f;
    reg[kPlay2] = 0x80;
    reg[kLoops] = 0xf0;
    reg[kEvents] = 0x20;
    busyUntil = 0;
    pointer = 0;
  }

  bool playing() const { return gNowUs < busyUntil; }

  void put(uint8_t addr, uint8_t r, uint8_t v)
  {
    CHECK(r < 128u);
    if (r == kReset) {
      if (v == 0xaa) resetState();
      return;
    }
    if (r == kMemory) {
      CHECK((reg[kSystem3] & kMemoryOpen) != 0);
      CHECK(pointer < sizeof(memory));
      memory[pointer++] = v;
      return;
    }
    if (r >= kUnderVoltage && r != kLock && r != kUnderVoltage + 1) CHECK(reg[kLock] == 0x7d);
    reg[r] = v;
    if (r == kMemoryAddress + 1) pointer = unsigned(reg[kMemoryAddress] << 8 | v);
    if (r == kSystem3 && (v & kStandby) && !stuck) busyUntil = 0;
    if (r != kPlay4 || !(v & kGo)) return;
    const uint8_t mode = reg[kPlay3] & kModeBits;
    if (mode == kStopMode) {
      if (!stuck) busyUntil = 0;
      return;
    }
    // Enforce hardware safety invariants on every playback trigger
    CHECK(mode == 0);                                       // RAM mode only (never RTP/CONT)
    CHECK(!(reg[kSystem3] & kMemoryOpen) && !reg[kLock]);   // RAM closed and analog regs locked
    CHECK((reg[kPlay1] & 0x1fu) <= kBoostCode);             // <= 8.5 V boost
    CHECK(reg[kPlay2] <= kFullGain);                        // <= 0x80 gain
    CHECK(!(reg[kLoops] & 0xf0u) && !reg[kWave2]);          // play once, no chained wave
    const uint8_t wave = reg[kWave1];
    CHECK(wave >= 1u && wave <= kWaves);
    const uint8_t *entry = memory + (reg[kBaseHigh] << 8 | reg[kBaseLow]) + 1u + 4u * (wave - 1u);
    const unsigned begin = unsigned(entry[0] << 8 | entry[1]);
    const unsigned end = unsigned(entry[2] << 8 | entry[3]);
    CHECK(begin > 0x800u && end > begin && end < 0x1000u);
    busyUntil = stuck ? ~0ull : gNowUs + uint64_t(end - begin + 1u) * 1000u / 24u;
    played.push_back({gNowUs, addr, wave, reg[kPlay2]});
  }

  uint8_t take(uint8_t r)
  {
    CHECK(r < 128u);
    if (r == kMemory) {
      CHECK(pointer < sizeof(memory));
      return memory[pointer++];
    }
    if (r == kState) return playing() ? 7u : 0u;
    const uint8_t v = reg[r];
    if (r == kEvents) reg[r] = 0;
    return v;
  }
};

struct FakeBus {
  AwModel motors[2];
  int failAt = -1;
  int transfers = 0;

  AwModel *target(uint8_t addr)
  {
    CHECK(addr == 0x5au || addr == 0x5bu);
    return &motors[addr - 0x5au];
  }

  int write(uint8_t addr, const uint8_t *bytes, unsigned n)
  {
    AwModel *m = target(addr);
    if (transfers++ == failAt || m->deaf) return -5;
    for (unsigned i = 1u; i < n; ++i)
      m->put(addr, bytes[0] == kMemory ? uint8_t(kMemory) : uint8_t(bytes[0] + i - 1u), bytes[i]);
    return 0;
  }

  int read(uint8_t addr, uint8_t reg, uint8_t *bytes, unsigned n)
  {
    AwModel *m = target(addr);
    if (transfers++ == failAt || m->deaf) return -5;
    for (unsigned i = 0u; i < n; ++i)
      bytes[i] = m->take(reg == kMemory ? uint8_t(kMemory) : uint8_t(reg + i));
    return 0;
  }

  void wait(unsigned us) { gNowUs += us; }
};

void testWaveformsAndBraking()
{
  unsigned at = kHeader;
  CHECK(kBank.bytes[0] == (0x80u | kWaves));
  for (unsigned w = 0; w < kWaves; ++w) {
    const Shape &s = kShapes[w];
    double squares = 0;
    for (unsigned i = 0; i < s.length(); ++i) {
      const double pure = kPeak * std::sin(2.0 * M_PI * i / kPeriod) * (i < s.drive ? 1.0 : -double(s.strength) / 64.0);
      const int8_t val = int8_t(kBank.bytes[at++]);
      CHECK(std::fabs(pure - val) <= 0.51);
      squares += double(val) * double(val);
    }
    // Wave ends near zero (no audible click/pop artifact)
    CHECK(std::abs(int8_t(kBank.bytes[at - 1])) < 16);
    const double volts = 8.5 / 128.0;
    const double rated = squares * volts * volts / 1.0 / 24.0 * 1000.0;
    CHECK(std::fabs(rated - kBank.heatUs[w]) < rated * 0.01);
  }
  CHECK(at == sizeof(kBank.bytes));

  // Verify counter-braking damps >75% of 170 Hz Q=12 resonant ring by end of wave 1
  const double w0 = 2.0 * M_PI * 170.0;
  const double dt = 1.0 / 24000.0 / 8.0;
  double x = 0, v = 0, most = 0, atEnd = 0;
  for (unsigned i = 0; i < 8u * kShapes[0].length(); ++i) {
    const double u = int8_t(kBank.bytes[kHeader + i / 8u]) / 120.0;
    v += (u * w0 * w0 - w0 / 12.0 * v - w0 * w0 * x) * dt;
    x += v * dt;
    atEnd = std::hypot(x, v / w0);
    if (atEnd > most) most = atEnd;
  }
  CHECK(most > 0.0 && atEnd < 0.25 * most);
}

void testThermalBudget()
{
  Budget b;
  const uint32_t strongCost = heat(2u, kFullGain);
  const uint32_t keyCost = heat(1u, 0x38u);
  CHECK(strongCost > keyCost && keyCost > 0);

  // Fast typing (14 keys/sec at medium gain) must never exhaust thermal budget
  uint64_t t = 1000000ull;
  for (unsigned i = 0; i < 1000u; ++i) {
    CHECK(b.spend(t, keyCost));
    t += 71428ull;  // ~14 Hz
  }

  // Burst of max-strength wave 2 clicks must eventually be throttled
  Budget burst;
  unsigned accepted = 0, refused = 0;
  uint64_t bt = 1000000ull;
  for (unsigned i = 0; i < 200u; ++i) {
    if (burst.spend(bt, strongCost)) ++accepted;
    else ++refused;
    bt += 25000ull;  // 40 Hz continuous max strength
  }
  CHECK(accepted > 0 && refused > 0);
}

void testAw86937Protocol()
{
  FakeBus bus;
  Chip<FakeBus> right(bus, 0x5au), left(bus, 0x5bu);

  // Prepare both motors
  CHECK(right.prepare() == kOk && right.id == kChip && right.revision == 1u);
  CHECK(left.prepare() == kOk && left.id == kChip && left.revision == 1u);
  CHECK(right.check() == kOk && left.check() == kOk);

  // Invalid wave / gain > 0x80 rejected
  CHECK(right.choose(0u, 0x40u) == kNotKept);
  CHECK(right.choose(3u, 0x40u) == kNotKept);
  CHECK(right.choose(1u, 0x81u) == kNotKept);

  // Valid key click plays and settles within kLongestUs
  CHECK(right.choose(1u, 0x38u) == kOk);
  CHECK(right.go() == kOk);
  bool rests = true;
  CHECK(right.resting(&rests) == kOk && !rests);
  bus.wait(22000u);
  CHECK(right.resting(&rests) == kOk && rests);
  CHECK(right.faults() == kOk);
  CHECK(bus.motors[0].played.size() == 1u && bus.motors[0].played[0].wave == 1u && bus.motors[0].played[0].gain == 0x38u);

  // Power loss (chip forgets registers) is caught by check()
  bus.motors[1].resetState();
  CHECK(left.check() == kNotKept);
  CHECK(left.prepare() == kOk && left.check() == kOk);

  // Hardware fault flags detected and cleared on read
  bus.motors[0].reg[kEvents] = 0x04u;
  CHECK(right.faults() == kFaulty && right.events == 0x04u);
  CHECK(right.faults() == kOk);

  // Stuck motor: stop() detects inability to rest and returns kStillPlaying
  bus.motors[0].stuck = true;
  CHECK(right.choose(2u, 0x60u) == kOk && right.go() == kOk);
  CHECK(right.stop() == kStillPlaying);

  // Unstuck motor stops cleanly
  bus.motors[0].stuck = false;
  CHECK(right.stop() == kOk);

  // Wrong chip ID rejected
  bus.motors[1].reg[kId] = 0x12u;
  CHECK(left.identify() == kNoChip);

  // Single transfer failure at every step of prepare() fails cleanly without corrupting invariants
  FakeBus probe;
  Chip<FakeBus> pchip(probe, 0x5au);
  CHECK(pchip.prepare() == kOk);
  const int totalXfers = probe.transfers;
  CHECK(totalXfers > 20);
  for (int f = 0; f < totalXfers; ++f) {
    FakeBus fb;
    fb.failAt = f;
    Chip<FakeBus> fc(fb, 0x5au);
    CHECK(fc.prepare() != kOk);
  }
}

// ---- Simulated GENI I2C engine for GeniI2c.c ----
struct FakeGeni {
  uint32_t fw = GENI_PROTO_I2C << 8;
  uint32_t ifDisable = 0;
  uint32_t clkCfg = 0x21u;
  uint32_t scl = 0x00502c16u;
  uint32_t status = 0;
  uint32_t irqStatus = 0;
  uint32_t irqEn = 0;
  uint32_t seIrqEn = 0;
  uint32_t txLen = 0, rxLen = 0;
  uint32_t cmd0 = 0;
  std::vector<uint32_t> txFifo;
  std::vector<uint32_t> rxFifo;

  static uint32_t rd(void *ctx, uint32_t reg)
  {
    auto *g = static_cast<FakeGeni *>(ctx);
    switch (reg) {
    case GENI_FW_REVISION: return g->fw;
    case GENI_IF_DISABLE: return g->ifDisable;
    case GENI_CLK_CFG: return g->clkCfg;
    case GENI_SCL_COUNTERS: return g->scl;
    case GENI_STATUS: return g->status;
    case GENI_M_IRQ_STATUS: return g->irqStatus;
    case GENI_SE_IRQ_EN: return g->seIrqEn;
    case GENI_HW_PARAM_0:
    case GENI_HW_PARAM_1: return 16u << 16;
    case GENI_TX_FIFO_STATUS: return 0u;
    case GENI_RX_FIFO_STATUS: return uint32_t(g->rxFifo.size());
    case GENI_RX_FIFO: {
      if (g->rxFifo.empty()) return 0u;
      const uint32_t w = g->rxFifo.front();
      g->rxFifo.erase(g->rxFifo.begin());
      return w;
    }
    default: return 0u;
    }
  }

  static void wr(void *ctx, uint32_t reg, uint32_t val)
  {
    auto *g = static_cast<FakeGeni *>(ctx);
    switch (reg) {
    case GENI_M_IRQ_CLEAR: g->irqStatus &= ~val; break;
    case GENI_M_IRQ_EN: g->irqEn = val; break;
    case GENI_SE_IRQ_EN: g->seIrqEn = val; break;
    case GENI_TX_LEN: g->txLen = val; break;
    case GENI_RX_LEN: g->rxLen = val; break;
    case GENI_TX_FIFO: g->txFifo.push_back(val); break;
    case GENI_M_CMD0:
      g->cmd0 = val;
      g->status = GENI_M_CMD_ACTIVE;
      break;
    case GENI_M_CMD_CTRL:
      if (val & GENI_CMD_CTRL_CANCEL) {
        g->status = 0;
        g->irqStatus |= GENI_M_CMD_CANCEL;
      } else if (val & GENI_CMD_CTRL_ABORT) {
        g->status = 0;
        g->irqStatus |= GENI_M_CMD_ABORT;
      }
      break;
    default: break;
    }
  }
};

void testGeniI2cStateMachine()
{
  FakeGeni hw;
  GeniI2c g;
  const GeniIo io = {FakeGeni::rd, FakeGeni::wr, &hw};

  // Reject wrong protocol
  hw.fw = 2u << 8;  // UART
  CHECK(geni_i2c_prepare(&g, &io, 0x5au, nullptr) == -1);
  hw.fw = GENI_PROTO_I2C << 8;

  // Prepare succeeds
  uint32_t cfg = 0;
  CHECK(geni_i2c_prepare(&g, &io, 0x5au, &cfg) == 0);
  CHECK((cfg >> 24) == GENI_PROTO_I2C);

  // Buffered write of 6 bytes (2 FIFO words)
  const uint8_t payload[6] = {0x42, 0x11, 0x22, 0x33, 0x44, 0x55};
  CHECK(geni_i2c_start_write_buffer(&g, payload, sizeof(payload)) == 0);
  CHECK(geni_i2c_busy(&g));
  hw.irqStatus = GENI_M_TX_WATERMARK;
  CHECK(geni_i2c_poll(&g) == GeniPending);
  CHECK(hw.txFifo.size() == 2u);
  CHECK(hw.txFifo[0] == 0x33221142u && hw.txFifo[1] == 0x00005544u);
  hw.irqStatus = GENI_M_CMD_DONE;
  CHECK(geni_i2c_poll(&g) == GeniDone);
  CHECK(!geni_i2c_busy(&g) && g.done == 1u);

  // Buffered read of 3 bytes (chip ID + rev)
  const uint8_t cmd = kId;
  uint8_t out[3] = {};
  CHECK(geni_i2c_start_read_buffer(&g, &cmd, 1u, out, sizeof(out)) == 0);
  hw.irqStatus = GENI_M_TX_WATERMARK | GENI_M_CMD_DONE;
  CHECK(geni_i2c_poll(&g) == GeniPending);  // transitioned to read phase
  hw.rxFifo.push_back(0x00017093u);
  hw.irqStatus = GENI_M_RX_LAST | GENI_M_CMD_DONE;
  CHECK(geni_i2c_poll(&g) == GeniDone);
  CHECK(out[0] == 0x93u && out[1] == 0x70u && out[2] == 0x01u);

  // Timeout -> Cancel -> Abort -> GeniFailed
  CHECK(geni_i2c_start_write(&g, kReset, 0xaau) == 0);
  CHECK(geni_i2c_timeout(&g) == GeniPending && g.phase == GeniCancelling);
  hw.irqStatus = 0;  // cancel not acknowledged -> escalate to abort
  CHECK(geni_i2c_timeout(&g) == GeniPending && g.phase == GeniAborting);
  CHECK(geni_i2c_timeout(&g) == GeniFailed && g.error == GeniErrTimeout && !geni_i2c_busy(&g));

  // Recovery clears stuck state cleanly
  CHECK(geni_i2c_start_read(&g, kId) == 0);
  geni_i2c_recover(&g, nullptr);
  CHECK(!geni_i2c_busy(&g));
}

}  // namespace

int main()
{
  testWaveformsAndBraking();
  testThermalBudget();
  testAw86937Protocol();
  testGeniI2cStateMachine();
  std::puts("baldur-haptics: all host tests passed");
  return 0;
}
