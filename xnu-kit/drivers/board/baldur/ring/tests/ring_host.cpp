// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurRing:
//   - AW22127 register allowlist & <= 10 mA current clamp (RingHw.h, RingChip.h)
//   - Mailbox command encoder & visual policy (RingCommand.h, RingPolicy.h)
//   - SM8850 SPMI v8 XPU safety gate on PMH0110 SID 3 GPIO 11 (PPID 0x392) via Sm8850Spmi.h + RingSpmi.h + RingPin.h:
//       * max peripherals = 8192 (Bus0 = 2048 + Bus1, never hardcoded < 2048)
//       * rejects writes when chnl_owner != 0 (EE 0)
//       * rejects writes when chnls + 0x200*apid TYPE/SUBTYPE mismatches obsrvr + 0x20*apid
//       * rejects writes when TYPE/SUBTYPE != 0x10.0x12
//       * verifies raise/readback/rollback/restore sequence
//   - BaldurSe5Bus.h shared QUP1 SE5 mutex (GPIO 52/53) ownership, contention, and pinRefused() checks.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <BaldurSe5Bus.h>
#include "RingChip.h"
#include "RingCommand.h"
#include "RingHw.h"
#include "RingPin.h"
#include "RingPolicy.h"
#include "RingSpmi.h"

volatile uint32_t baldur_se5_owner = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      std::exit(1);                                                            \
    }                                                                          \
  } while (0)

namespace {

using namespace baldur_ring;

// ---- Simulated SM8850 SPMI v8 arbiter (supports up to 8192 peripherals) ----
struct FakeArbiter {
  uint32_t version = 0x80050000u;
  uint32_t bus0Count = 2048u;
  uint32_t bus1Count = 2048u;
  uint32_t apid = 1500u;
  uint16_t ppid = kResetPin;  // 0x392
  uint32_t owner = 0u;
  uint8_t regs[256] = {};
  uint8_t chnlTypeOverride = 0;
  uint8_t chnlSubtypeOverride = 0;
  bool useChnlOverride = false;
  bool denyChnlMap = false;
  bool denyObsvMap = false;
  bool chnlReadFails = false;
  int failWriteAt = -1;
  int writeCount = 0;
  uint64_t chnlBase = 0, obsvBase = 0;
  uint32_t lastObsvData = 0, lastChnlData = 0;
  uint32_t lastObsvStatus = 0, lastChnlStatus = 0;
  uint32_t chnlWdata0 = 0;
  std::vector<std::pair<uint8_t, uint8_t>> writes;

  FakeArbiter()
  {
    regs[PinType] = kPinType;
    regs[PinSubtype] = kPinSubtype;
    regs[PinEnable] = kPinOn;
    regs[PinMode] = 0;       // input
    regs[PinSupply] = 0;
    regs[PinPull] = 4;       // pull-down
    regs[PinOut] = 0;        // low
    regs[PinStrength] = 1;
    regs[PinStatus] = 0;
  }

  sm8850spmi::Io io() { return {this, mapFn, rdFn, wrFn, delayFn}; }

  static bool mapFn(void *ctx, uint64_t pa)
  {
    auto *a = static_cast<FakeArbiter *>(ctx);
    if (pa >= sm8850spmi::kObsv && pa < sm8850spmi::kObsv + uint64_t(sm8850spmi::kObsvStride) * sm8850spmi::kMaxPeripherals) {
      if (a->denyObsvMap) return false;
      a->obsvBase = pa;
      return true;
    }
    if (pa >= sm8850spmi::kChnls && pa < sm8850spmi::kChnls + uint64_t(sm8850spmi::kChnlStride) * sm8850spmi::kMaxPeripherals) {
      if (a->denyChnlMap) return false;
      a->chnlBase = pa;
      return true;
    }
    return true;
  }

  static uint32_t rdFn(void *ctx, uint64_t pa)
  {
    auto *a = static_cast<FakeArbiter *>(ctx);
    using namespace sm8850spmi;
    if (pa == kCore) return a->version;
    if (pa == kCore + 4u) return a->bus0Count;
    if (pa == kCore + 8u) return a->bus1Count;
    if (pa >= kMap && pa < kMap + 4u * kMaxPeripherals) {
      const uint32_t idx = uint32_t((pa - kMap) / 4u);
      return idx == a->apid ? uint32_t(a->ppid) : 0u;
    }
    if (pa >= kBus0Owner && pa < kBus0Owner + 4u * kMaxPeripherals) {
      const uint32_t idx = uint32_t((pa - kBus0Owner) / 4u);
      return idx == a->apid ? a->owner : 1u;
    }
    const uint64_t expectedObsv = kObsv + uint64_t(kObsvStride) * a->apid;
    if (pa >= expectedObsv && pa < expectedObsv + kObsvStride) {
      const uint32_t off = uint32_t(pa - expectedObsv);
      if (off == sm8750spmi::kStatus) return a->lastObsvStatus;
      if (off == sm8750spmi::kRdata0) return a->lastObsvData;
      return 0u;
    }
    const uint64_t expectedChnl = kChnls + uint64_t(kChnlStride) * a->apid;
    if (pa >= expectedChnl && pa < expectedChnl + kChnlStride) {
      const uint32_t off = uint32_t(pa - expectedChnl);
      if (off == sm8750spmi::kStatus) return a->lastChnlStatus;
      if (off == sm8750spmi::kRdata0) return a->lastChnlData;
      return 0u;
    }
    return 0xffffffffu;
  }

  static void wrFn(void *ctx, uint64_t pa, uint32_t val)
  {
    auto *a = static_cast<FakeArbiter *>(ctx);
    using namespace sm8850spmi;
    const uint64_t expectedObsv = kObsv + uint64_t(kObsvStride) * a->apid;
    if (pa >= expectedObsv && pa < expectedObsv + kObsvStride) {
      const uint32_t off = uint32_t(pa - expectedObsv);
      if (off == sm8750spmi::kCmd) {
        const uint32_t op = val >> 27;
        CHECK(op == sm8750spmi::kOpExtReadL);  // observer channel is read-only
        const uint8_t reg = uint8_t((val >> 4) & 0xffu);
        const unsigned bytes = (val & 0x7u) + 1u;
        uint32_t data = 0;
        for (unsigned b = 0; b < bytes && b < 4u; ++b) data |= uint32_t(a->regs[uint8_t(reg + b)]) << (8u * b);
        a->lastObsvData = data;
        a->lastObsvStatus = sm8750spmi::kDone;
      }
      return;
    }
    const uint64_t expectedChnl = kChnls + uint64_t(kChnlStride) * a->apid;
    if (pa >= expectedChnl && pa < expectedChnl + kChnlStride) {
      const uint32_t off = uint32_t(pa - expectedChnl);
      if (off == sm8750spmi::kWdata0) {
        a->chnlWdata0 = val;
        return;
      }
      if (off == sm8750spmi::kCmd) {
        const uint32_t op = val >> 27;
        const uint8_t reg = uint8_t((val >> 4) & 0xffu);
        const unsigned bytes = (val & 0x7u) + 1u;
        if (op == sm8750spmi::kOpExtReadL) {
          if (a->chnlReadFails) {
            a->lastChnlStatus = sm8750spmi::kDone | sm8750spmi::kDenied;
            return;
          }
          uint32_t data = 0;
          for (unsigned b = 0; b < bytes && b < 4u; ++b) {
            uint8_t r = uint8_t(reg + b);
            uint8_t v = a->regs[r];
            if (a->useChnlOverride && r == PinType) v = a->chnlTypeOverride;
            if (a->useChnlOverride && r == PinSubtype) v = a->chnlSubtypeOverride;
            data |= uint32_t(v) << (8u * b);
          }
          a->lastChnlData = data;
          a->lastChnlStatus = sm8750spmi::kDone;
          return;
        }
        // Any write MUST only happen if owner == 0!
        CHECK(op == sm8750spmi::kOpExtWriteL);
        CHECK(a->owner == 0u);
        if (a->writeCount == a->failWriteAt) {
          ++a->writeCount;
          a->lastChnlStatus = sm8750spmi::kDone | sm8750spmi::kFailure;
          return;
        }
        ++a->writeCount;
        const uint8_t byteVal = uint8_t(a->chnlWdata0 & 0xffu);
        a->regs[reg] = byteVal;
        a->writes.push_back({reg, byteVal});
        a->lastChnlStatus = sm8750spmi::kDone;
      }
    }
  }

  static void delayFn(void *, unsigned) {}
};

// ---- Simulated AW22127 chip behind Chip<FakeWire> ----
struct FakeWire {
  uint8_t reg[256] = {};
  bool forgetsCurrent = false;
  bool stubbornDisable = false;
  bool stopNow = false;
  unsigned writes = 0;
  std::vector<uint8_t> mail;
  bool executed = false;

  FakeWire() { reg[Id] = kChipId; }

  int write(const Pair *pairs, unsigned count)
  {
    CHECK(count > 0 && count <= kTogether);
    for (unsigned i = 0; i < count; ++i) {
      const uint8_t r = pairs[i].reg, v = pairs[i].value;
      CHECK(allowed(r, v));
      ++writes;
      if (r == Current) {
        CHECK(reg[Enable] == 1);
        if (!forgetsCurrent) reg[r] = v;
      } else if (r == Enable) {
        if (!(stubbornDisable && v == 0)) reg[r] = v;
      } else if (r == Task) {
        if (v == 1) mail.clear();
        if (v == 0x80) executed = true;
        reg[r] = v;
      } else if (r == Mailbox) {
        mail.push_back(v);
      } else if (r == SoftReset) {
        CHECK(reg[Enable] == 0);
        std::memset(reg + 1, 0, 254);
      } else {
        reg[r] = v;
      }
    }
    return 0;
  }

  int read(uint8_t r, uint8_t *v)
  {
    *v = reg[r];
    return 0;
  }
  void pause(unsigned) {}
  bool stop() const { return stopNow; }
};

void testCurrentClampAndAllowlist()
{
  // <= 10 mA hard cap
  CHECK(currentFor(0).milliamps == 2 && currentFor(0).code == 0x08);
  CHECK(currentFor(3).milliamps == 3 && currentFor(3).code == 0x00);
  CHECK(currentFor(9).milliamps == 9 && currentFor(9).code == 0x02);
  CHECK(currentFor(10).milliamps == 10 && currentFor(10).code == 0x0b);
  CHECK(currentFor(15).milliamps == 10 && currentFor(15).code == 0x0b);
  CHECK(currentFor(30).milliamps == 10 && currentFor(30).code == 0x0b);
  CHECK(currentFor(999).milliamps == 10 && currentFor(999).code == 0x0b);

  // Allowlist allows <= 10 mA codes and rejects 15/20/30 mA codes
  CHECK(allowed(Current, 0x08));  // 2 mA
  CHECK(allowed(Current, 0x00));  // 3 mA
  CHECK(allowed(Current, 0x09));  // 4 mA
  CHECK(allowed(Current, 0x01));  // 6 mA
  CHECK(allowed(Current, 0x02));  // 9 mA
  CHECK(allowed(Current, 0x0b));  // 10 mA
  CHECK(!allowed(Current, 0x03)); // 15 mA -> REJECTED
  CHECK(!allowed(Current, 0x0c)); // 20 mA -> REJECTED
  CHECK(!allowed(Current, 0x04)); // 30 mA -> REJECTED
  CHECK(!allowed(Current, 0xff)); // unknown -> REJECTED

  // Never allow non-page-0 (flash programming pages) or arbitrary registers
  CHECK(allowed(Page, 0));
  CHECK(!allowed(Page, 1));
  CHECK(!allowed(Page, 2));
  CHECK(!allowed(Page, 0xff));
  CHECK(!allowed(Id, 0));
  CHECK(!allowed(0x20, 0));
  CHECK(allowed(SoftReset, 0x55));
  CHECK(!allowed(SoftReset, 0x00));
}

void testChipAndCommands()
{
  FakeWire wire;
  Chip<FakeWire> chip(wire);
  CHECK(chip.identify() == 0 && chip.id == kChipId);

  Command cmd;
  const Fade steady[] = {{500, kLevel, kLevel}};
  CHECK(cmd.fades({0xff, 0x80, 0x10}, steady, 1));
  CHECK(cmd.current.milliamps == 10 && cmd.current.code == 0x0b);
  CHECK(chip.show(cmd) == 0);
  CHECK(wire.executed && wire.mail.size() == cmd.length);
  CHECK(wire.reg[Current] == 0x0b && wire.reg[Enable] == 1);

  // Tampering with current > 10 mA is rejected before any wire write
  Command badCmd = cmd;
  badCmd.current = {30, 0x04};
  const unsigned beforeWrites = wire.writes;
  CHECK(chip.show(badCmd) == kRefused);
  CHECK(wire.writes == beforeWrites);

  // Current readback mismatch fails before mailbox execution
  FakeWire w2;
  w2.forgetsCurrent = true;
  Chip<FakeWire> c2(w2);
  CHECK(c2.show(cmd) == kNotTaken);
  CHECK(!w2.executed);

  // Dark turns off and resets
  CHECK(chip.dark() == 0);
  CHECK(!chip.on && wire.reg[Enable] == 0);

  // Stop mid-transfer aborts cleanly
  FakeWire w3;
  w3.stopNow = true;
  Chip<FakeWire> c3(w3);
  CHECK(c3.show(cmd) == kStopped);
  CHECK(!w3.executed);
}

void testPolicy()
{
  Policy p;
  World w;
  w.lit = true;
  w.percent = 50;
  w.charging = true;
  w.cable = true;
  w.deci = 350;

  CHECK(p.look({Mode::Off, 0xffffff, false}, w).kind == Kind::Dark);
  CHECK(p.look({Mode::One, 0x112233, false}, w) == (Look{Kind::Steady, 0x112233}));

  // Asleep or closing always forces dark
  World asleep = w;
  asleep.asleep = true;
  CHECK(p.look({Mode::One, 0x112233, false}, asleep).kind == Kind::Dark);
  World closing = w;
  closing.closing = true;
  CHECK(p.look({Mode::Battery, 0, false}, closing).kind == Kind::Dark);

  // Display off: only Battery while charging remains lit
  World dim = w;
  dim.lit = false;
  CHECK(p.look({Mode::One, 0x112233, false}, dim).kind == Kind::Dark);
  CHECK(p.look({Mode::Battery, 0, false}, dim).kind == Kind::Breathing);

  // Battery hysteresis band check
  World b = w;
  b.percent = 36;
  const Look high = p.look({Mode::Battery, 0, false}, b);
  b.percent = 35;  // within kChargeBack = 1 -> stays in same band
  CHECK(p.look({Mode::Battery, 0, false}, b) == high);
  b.percent = 34;  // drops below hysteresis threshold -> lower band
  CHECK(!(p.look({Mode::Battery, 0, false}, b) == high));

  // Only-on-cable gating
  World unplug = w;
  unplug.cable = false;
  CHECK(p.look({Mode::Cycle, 0, true}, unplug).kind == Kind::Dark);
  CHECK(p.look({Mode::Cycle, 0, true}, w).kind == Kind::Changing);
  Command c;
  CHECK(commandFor(p.look({Mode::Turn, 0, false}, w), &c));
  CHECK(c.length > 21u);
}

void testSpmiV8XpuSafetyGate()
{
  // 1. Valid EE 0 peripheral at APID 2500 (> 2048! Tests max peripherals = 8192, never hardcoded < 2048).
  {
    FakeArbiter arb;
    arb.bus0Count = 3000u;
    arb.bus1Count = 5192u;  // sum == 8192 (kMaxPeripherals)
    arb.apid = 2500u;
    arb.owner = 0u;
    SpmiPinBus bus;
    bus.setIo(arb.io());
    ResetPin<SpmiPinBus> pin(bus);
    CHECK(pin.look());
    CHECK(pin.known() && pin.ours() && pin.mayRaise());
    CHECK(bus.pmic.apid == 2500);
    CHECK(arb.writes.empty());  // look() MUST NOT write anything

    CHECK(pin.raise() == 0);
    CHECK(pin.up() && pin.raised());
    CHECK(arb.regs[PinSupply] == 1 && arb.regs[PinStrength] == 2 && arb.regs[PinOut] == kPinHigh &&
          arb.regs[PinMode] == 1 && arb.regs[PinPull] == 5);
    CHECK(arb.writes.size() == 5u);

    // Restore puts every register back as found
    CHECK(pin.restore() == 0);
    CHECK(!pin.up() && !pin.raised() && pin.low());
    CHECK(arb.regs[PinMode] == 0 && arb.regs[PinOut] == 0 && arb.regs[PinPull] == 4 &&
          arb.regs[PinSupply] == 0 && arb.regs[PinStrength] == 1);
  }

  // 2. Reject arbiter with bus0 + bus1 > 8192
  {
    FakeArbiter arb;
    arb.bus0Count = 5000u;
    arb.bus1Count = 4000u;  // 9000 > 8192
    SpmiPinBus bus;
    bus.setIo(arb.io());
    ResetPin<SpmiPinBus> pin(bus);
    CHECK(!pin.look());
    CHECK(!pin.mayRaise());
    CHECK(pin.raise() == kPinStrange);
    CHECK(arb.writes.empty());
  }

  // 3. Reject when chnl_owner != 0 (another EE owns the peripheral)
  {
    FakeArbiter arb;
    arb.owner = 2u;  // e.g. ADSP/TZ, not EE 0
    SpmiPinBus bus;
    bus.setIo(arb.io());
    ResetPin<SpmiPinBus> pin(bus);
    CHECK(pin.look());
    CHECK(pin.known() && !pin.ours() && !pin.mayRaise());
    CHECK(!bus.openOwn());
    CHECK(!bus.pmic.writable());
    CHECK(!bus.write(PinOut, kPinHigh));
    CHECK(pin.raise() == kPinStrange);
    CHECK(arb.writes.empty());
  }

  // 4. Reject when chnls + 0x200 * apid TYPE/SUBTYPE mismatches obsrvr + 0x20 * apid (XPU mismatch)
  {
    FakeArbiter arb;
    arb.owner = 0u;
    arb.useChnlOverride = true;
    arb.chnlTypeOverride = 0x10;
    arb.chnlSubtypeOverride = 0x99;  // mismatch vs observer 0x12!
    SpmiPinBus bus;
    bus.setIo(arb.io());
    ResetPin<SpmiPinBus> pin(bus);
    CHECK(pin.look());
    CHECK(pin.mayRaise());
    CHECK(pin.raise() == kPinDead);  // openOwn() fails XPU gate
    CHECK(!bus.pmic.writable());
    CHECK(!pin.up() && !pin.raised());
    CHECK(arb.writes.empty());       // ZERO writes issued!
  }

  // 5. Reject when chnl ExtReadL returns denied/error
  {
    FakeArbiter arb;
    arb.owner = 0u;
    arb.chnlReadFails = true;
    SpmiPinBus bus;
    bus.setIo(arb.io());
    ResetPin<SpmiPinBus> pin(bus);
    CHECK(pin.look());
    CHECK(pin.raise() == kPinDead);
    CHECK(!bus.pmic.writable());
    CHECK(arb.writes.empty());
  }

  // 6. Reject when observer TYPE/SUBTYPE is not expected 0x10.0x12
  {
    FakeArbiter arb;
    arb.owner = 0u;
    arb.regs[PinType] = 0x21;
    arb.regs[PinSubtype] = 0x05;
    SpmiPinBus bus;
    bus.setIo(arb.io());
    ResetPin<SpmiPinBus> pin(bus);
    CHECK(pin.look());
    CHECK(!pin.mayRaise());
    CHECK(!bus.openOwn());
    CHECK(!bus.pmic.writable());
    CHECK(arb.writes.empty());
  }

  // 7. Mid-raise write failure rolls back all already-written registers
  {
    FakeArbiter arb;
    arb.owner = 0u;
    arb.failWriteAt = 3;  // fails on PinMode (4th write)
    SpmiPinBus bus;
    bus.setIo(arb.io());
    ResetPin<SpmiPinBus> pin(bus);
    CHECK(pin.look());
    CHECK(pin.raise() == kPinDead);
    CHECK(!pin.up() && !pin.raised() && pin.low());
    CHECK(arb.regs[PinSupply] == 0 && arb.regs[PinStrength] == 1 && arb.regs[PinOut] == 0 && arb.regs[PinMode] == 0);
  }
}

void testSe5BusMutex()
{
  baldur_se5_owner = 0;
  unsigned sleeps = 0;
  auto sleepMs = [&](unsigned ms) { sleeps += ms; };

  // Basic acquire / release
  CHECK(baldurse5::own(baldurse5::kTagRing, sleepMs, 5));
  CHECK(baldurse5::owner() == baldurse5::kTagRing);

  // Contention from DP fails after waitMs without stealing
  sleeps = 0;
  CHECK(!baldurse5::own(baldurse5::kTagDp, sleepMs, 3));
  CHECK(sleeps == 3u);
  CHECK(baldurse5::owner() == baldurse5::kTagRing);

  // Wrong-tag disown does not clear another holder's lock
  baldurse5::disown(baldurse5::kTagDp);
  CHECK(baldurse5::owner() == baldurse5::kTagRing);

  baldurse5::disown(baldurse5::kTagRing);
  CHECK(baldurse5::owner() == 0u);

  // RAII LockGuard
  {
    baldurse5::LockGuard guard(baldurse5::kTagDp, sleepMs, 5);
    CHECK(static_cast<bool>(guard));
    CHECK(baldurse5::owner() == baldurse5::kTagDp);
  }
  CHECK(baldurse5::owner() == 0u);

  // pinRefused checks
  CHECK(baldurse5::pinRefused({0x00000007u, 1u}) == nullptr);           // func 1 (qup1_se5), pull-up
  CHECK(baldurse5::pinRefused({0x00000003u, 1u}) == nullptr);           // func 0 (GPIO input), pull-up
  CHECK(baldurse5::pinRefused({1u << 11, 1u}) != nullptr);              // island TLMM owned (bit 11 without 12)
  CHECK(baldurse5::pinRefused({(1u << 11) | (1u << 12), 1u}) == nullptr); // eGPIO with AP enable
  CHECK(baldurse5::pinRefused({2u << 2, 1u}) != nullptr);               // unexpected function 2
  CHECK(baldurse5::pinRefused({1u << 9, 1u}) != nullptr);               // GPIO driven as output
}

}  // namespace

int main()
{
  testCurrentClampAndAllowlist();
  testChipAndCommands();
  testPolicy();
  testSpmiV8XpuSafetyGate();
  testSe5BusMutex();
  std::puts("baldur-ring: all host tests passed");
  return 0;
}
