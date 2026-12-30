// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of WifiLinkGen.h: hysteresis policy (Gen2 <-> Gen3), PCIe retrain register contract, and cmd-db ARC NOM lookup.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include "../WifiLinkGen.h"

using namespace sm8750wifi;

namespace {

struct MockPcie {
  std::unordered_map<uint32_t, uint32_t> dbi;
  uint32_t expCap = 0x70;
  uint32_t targetSpeedAfterRetrain = kGen3Speed;
  uint32_t retrainPollsLeft = 0;
  uint32_t retrainCount = 0;
  uint32_t sleeps = 0;
  bool rw1cUpperZeroed = true;

  static uint32_t rd(void *ctx, unsigned win, uint32_t off)
  {
    auto *m = static_cast<MockPcie *>(ctx);
    if (win != kWinDbi) return 0;
    if (off == m->expCap + kExpLinkCtlSta && m->retrainPollsLeft > 0) {
      --m->retrainPollsLeft;
      if (m->retrainPollsLeft == 0) {
        uint32_t v = m->dbi[off];
        v &= ~(kExpLinkStaTraining | kExpLinkStaSpeedMask);
        v |= (m->targetSpeedAfterRetrain << 16);
        m->dbi[off] = v;
        m->dbi[kPortDebug0] = kLtssmL0;
      }
    }
    auto it = m->dbi.find(off);
    return it != m->dbi.end() ? it->second : 0;
  }

  static void wr(void *ctx, unsigned win, uint32_t off, uint32_t v)
  {
    auto *m = static_cast<MockPcie *>(ctx);
    if (win != kWinDbi) return;
    if (off == m->expCap + kExpLinkCtlSta) {
      if ((v >> 16) != 0u) m->rw1cUpperZeroed = false;
      const uint32_t curSta = m->dbi[off] & 0xffff0000u;
      m->dbi[off] = curSta | (v & 0xffffu);
      if (v & kExpLinkCtlRetrain) {
        ++m->retrainCount;
        m->retrainPollsLeft = 3;
        m->dbi[off] |= kExpLinkStaTraining;
        m->dbi[kPortDebug0] = 0x0du;  // Recovery
      }
      return;
    }
    m->dbi[off] = v;
  }

  static void msleep(void *ctx, unsigned ms) { static_cast<MockPcie *>(ctx)->sleeps += ms; }
  static void udelay(void *, unsigned) {}
  static uint64_t nowMs(void *) { return 0; }

  Hw hw()
  {
    Hw h{};
    h.ctx = this;
    h.rd = rd;
    h.wr = wr;
    h.msleep = msleep;
    h.udelay = udelay;
    h.now_ms = nowMs;
    return h;
  }
};

void testHysteresisPolicy()
{
  LinkGenPolicy p;
  uint64_t t = 1000, bytes = 0;
  assert(p.update(t, bytes) == 0);

  // Brief 500 ms spike (>= 10 MB/s) followed by idle must NOT promote.
  t += 500;
  bytes += 6u * 1024u * 1024u;
  assert(p.update(t, bytes) == 0);
  t += 500;
  bytes += 100u * 1024u;
  assert(p.update(t, bytes) == 0);

  // Sustained >= 10 MB/s across upHoldMs (1500 ms) promotes to Gen3.
  uint32_t req = 0;
  for (int i = 0; i < 6 && !req; ++i) {
    t += 500;
    bytes += 5u * 1024u * 1024u;  // 10 MB/s
    req = p.update(t, bytes);
  }
  assert(req == kGen3Speed);
  p.currentGen = kGen3Speed;

  // Cooldown suppresses immediate demote even when idle.
  for (int i = 0; i < 5; ++i) {
    t += 500;
    assert(p.update(t, bytes) == 0);
  }

  // Sustained low traffic past cooldown + downHoldMs (5000 ms) demotes back to Gen2.
  req = 0;
  for (int i = 0; i < 20 && !req; ++i) {
    t += 500;
    bytes += 64u * 1024u;  // 128 KB/s
    req = p.update(t, bytes);
  }
  assert(req == kGen2Speed);
}

void testLinkGenSwitch()
{
  MockPcie m;
  m.dbi[kPortDebug0] = kLtssmL0;
  m.dbi[kPortDebug1] = kPortDebug1LinkUp;
  m.dbi[m.expCap + kExpLinkCtl2] = 0x00000002u;
  m.dbi[m.expCap + kExpLinkCtlSta] = (kGen2Speed << 16) | 0x0040u;

  const Hw hw = m.hw();
  assert(linkGenCurrent(hw, m.expCap) == kGen2Speed);
  assert(linkGenSwitch(hw, m.expCap, kGen2Speed) == kGen2Speed);
  assert(m.retrainCount == 0u);

  m.targetSpeedAfterRetrain = kGen3Speed;
  assert(linkGenSwitch(hw, m.expCap, kGen3Speed) == kGen3Speed);
  assert(m.retrainCount == 1u);
  assert(m.rw1cUpperZeroed);
  assert((m.dbi[m.expCap + kExpLinkCtl2] & 0xfu) == kGen3Speed);

  // Link-down must refuse retrain safely.
  m.dbi[kPortDebug1] = 0;
  assert(linkGenSwitch(hw, m.expCap, kGen2Speed) == 0u);
}

void testCmdDbArcNom()
{
  uint8_t db[512] = {};
  auto put16 = [&](size_t at, uint16_t v) { db[at] = uint8_t(v); db[at + 1] = uint8_t(v >> 8); };
  auto put32 = [&](size_t at, uint32_t v) { put16(at, uint16_t(v)); put16(at + 2, uint16_t(v >> 16)); };
  put32(4, kCmdDbMagic);
  // Slave 0: id=3 (ARC), header_off=0, data_off=64, entry_count=1
  put16(8 + 0, 3);
  put16(8 + 2, 0);
  put16(8 + 4, 64);
  put16(8 + 6, 1);
  // Entry 0 at 144: "cx.lvl", addr=0x30000, aux_len=10 (5 levels), aux_off=0
  std::memcpy(db + 144, "cx.lvl", 6);
  put32(144 + 16, 0x30000u);
  put16(144 + 20, 10);
  put16(144 + 22, 0);
  // Levels at 144 + 64: 0x0, 0x30, 0x80, 0x100 (NOM = hlvl 3), 0x180
  const uint16_t vlvls[5] = {0x000, 0x030, 0x080, 0x100, 0x180};
  for (size_t i = 0; i < 5; ++i) put16(144 + 64 + 2 * i, vlvls[i]);

  uint32_t addr = 0, hlvl = 0;
  assert(cmdDbArcFindLevel(db, sizeof db, "cx.lvl", kGen3VlvlNom, &addr, &hlvl) == 0);
  assert(addr == 0x30000u && hlvl == 3u);
  assert(cmdDbArcFindLevel(db, sizeof db, "mx.lvl", kGen3VlvlNom, &addr, &hlvl) == -2);
}

}  // namespace

int main()
{
  testHysteresisPolicy();
  testLinkGenSwitch();
  testCmdDbArcNom();
  std::puts("link_gen_host: hysteresis policy, PCIe retrain contract, and cmd-db ARC NOM lookup PASS");
  return 0;
}
