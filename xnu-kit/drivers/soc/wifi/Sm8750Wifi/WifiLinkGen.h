// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dynamic PCIe link speed switching (Gen2 <-> Gen3) for WCN7860 on SM8850 (baldur).
// Pure over WifiBringup.h's Hw & WifiSurvey.h's cmd-db; host-tested by tests/link_gen_host.cpp.
//
// References:
//   SPEC = PCI Express Base Specification 5.0 §7.5.3.7 (Link Control Retrain Link, Target Link Speed in Link Control 2)
//   DT   = SM8850 PCIe0 opp-table: Gen3 requires CX & MX at NOM (opp-level >= 0x100) before link retrain.
#ifndef SM8750_WIFI_LINK_GEN_H
#define SM8750_WIFI_LINK_GEN_H

#include "WifiBringup.h"

namespace sm8750wifi {

constexpr uint32_t kExpLinkCtlRetrain   = 1u << 5;
constexpr uint32_t kExpLinkStaSpeedMask = 0xfu << 16;
constexpr uint32_t kExpLinkStaTraining  = 1u << 27;
constexpr uint32_t kGen2Speed           = 2u;
constexpr uint32_t kGen3Speed           = 3u;
constexpr uint32_t kGen3VlvlNom         = 0x100u;

// Resolve an ARC resource ("cx.lvl", "mx.lvl") from cmd-db and find the lowest hlvl whose vlvl >= targetVlvl.
// Returns 0 on success with *addrOut and *hlvlOut populated; negative on missing/corrupt entry.
inline int cmdDbArcFindLevel(const uint8_t *db, uint64_t bytes, const char *name, uint32_t targetVlvl,
                             uint32_t *addrOut, uint32_t *hlvlOut)
{
  uint32_t addr = 0;
  uint64_t aux = 0;
  uint32_t auxBytes = 0;
  const int rc = cmdDbEntry(db, bytes, name, &addr, &aux, &auxBytes);
  if (rc) return rc;
  if (auxBytes < 2u) return -4;
  const uint32_t levels = auxBytes / 2u;
  for (uint32_t i = 0; i < levels; ++i) {
    const uint32_t vlvl = uint32_t(db[aux + 2u * i]) | (uint32_t(db[aux + 2u * i + 1u]) << 8);
    if (vlvl >= targetVlvl) {
      if (addrOut) *addrOut = addr;
      if (hlvlOut) *hlvlOut = i;
      return 0;
    }
  }
  return -5;
}

// Hysteresis policy deciding when to promote Gen2 -> Gen3 on sustained high throughput and demote Gen3 -> Gen2 when idle.
struct LinkGenPolicy {
  uint32_t upBytesPerSec   = 8u * 1024u * 1024u;  // >= 8 MB/s sustained -> promote to Gen3
  uint32_t downBytesPerSec = 2u * 1024u * 1024u;  // <= 2 MB/s sustained -> demote to Gen2
  uint32_t upHoldMs        = 1500u;
  uint32_t downHoldMs      = 5000u;
  uint32_t cooldownMs      = 3000u;
  uint32_t sampleMs        = 500u;

  uint32_t currentGen      = kGen2Speed;
  bool     initialized     = false;
  uint64_t lastSampleMs    = 0;
  uint64_t lastBytes       = 0;
  uint64_t holdStartMs     = 0;
  uint64_t cooldownUntilMs = 0;

  void reset(uint32_t gen = kGen2Speed)
  {
    currentGen = gen;
    initialized = false;
    lastSampleMs = 0;
    lastBytes = 0;
    holdStartMs = 0;
    cooldownUntilMs = 0;
  }

  // Feed monotonic timestamp (ms) and cumulative TX+RX byte count.
  // Returns target speed (kGen3Speed or kGen2Speed) when a transition is due, or 0 for no change.
  uint32_t update(uint64_t nowMs, uint64_t totalBytes)
  {
    if (!initialized) {
      initialized = true;
      lastSampleMs = nowMs;
      lastBytes = totalBytes;
      holdStartMs = 0;
      return 0;
    }
    if (nowMs < lastSampleMs + sampleMs) return 0;
    const uint64_t dtMs = nowMs - lastSampleMs;
    const uint64_t dBytes = totalBytes >= lastBytes ? (totalBytes - lastBytes) : 0;
    lastSampleMs = nowMs;
    lastBytes = totalBytes;
    const uint64_t rateBps = (dBytes * 1000ull) / dtMs;

    if (nowMs < cooldownUntilMs) {
      holdStartMs = 0;
      return 0;
    }
    if (currentGen < kGen3Speed) {
      if (rateBps >= upBytesPerSec) {
        if (!holdStartMs) holdStartMs = nowMs;
        if (nowMs - holdStartMs >= upHoldMs) {
          holdStartMs = 0;
          cooldownUntilMs = nowMs + cooldownMs;
          return kGen3Speed;
        }
      } else {
        holdStartMs = 0;
      }
    } else {
      if (rateBps <= downBytesPerSec) {
        if (!holdStartMs) holdStartMs = nowMs;
        if (nowMs - holdStartMs >= downHoldMs) {
          holdStartMs = 0;
          cooldownUntilMs = nowMs + cooldownMs;
          return kGen2Speed;
        }
      } else {
        holdStartMs = 0;
      }
    }
    return 0;
  }
};

inline uint32_t linkGenCurrent(const Hw &hw, uint32_t rootExp)
{
  if (!rootExp) return 0;
  return (detail::rd(hw, kWinDbi, rootExp + kExpLinkCtlSta) >> 16) & 0xfu;
}

// Retrain the root port PCIe link to `targetGen` (1..kMaxGen).
// Caller must have already voted CX/MX NOM before requesting Gen3, and paused ASPM L1/L1.2 during retrain.
// Returns the negotiated link speed (1..3), or 0 if arguments/link are invalid or retrain timed out.
inline uint32_t linkGenSwitch(const Hw &hw, uint32_t rootExp, uint32_t targetGen, uint32_t maxWaitMs = 50)
{
  using namespace detail;
  if (!rootExp || targetGen < 1u || targetGen > kMaxGen) return 0;
  if (!(rd(hw, kWinDbi, kPortDebug1) & kPortDebug1LinkUp)) return 0;
  const uint32_t cur = linkGenCurrent(hw, rootExp);
  if (cur == targetGen) return cur;

  const uint32_t ctl2 = rd(hw, kWinDbi, rootExp + kExpLinkCtl2);
  wr(hw, kWinDbi, rootExp + kExpLinkCtl2, (ctl2 & ~0xfu) | targetGen, "DBI link control 2: dynamic target link speed");

  // Preserve low 16-bit Link Control and set Retrain Link; write zeros to RW1C upper 16-bit Link Status.
  const uint32_t ctlSta = rd(hw, kWinDbi, rootExp + kExpLinkCtlSta);
  wr(hw, kWinDbi, rootExp + kExpLinkCtlSta, (ctlSta & 0xffffu) | kExpLinkCtlRetrain, "DBI link control: retrain link");

  for (uint32_t ms = 0; ms < maxWaitMs; ++ms) {
    const uint32_t sta = rd(hw, kWinDbi, rootExp + kExpLinkCtlSta);
    const uint32_t dbg0 = rd(hw, kWinDbi, kPortDebug0);
    const uint32_t dbg1 = rd(hw, kWinDbi, kPortDebug1);
    if (!(sta & kExpLinkStaTraining) && (dbg1 & kPortDebug1LinkUp) && (dbg0 & kLtssmMask) == kLtssmL0) {
      return (sta >> 16) & 0xfu;
    }
    hw.msleep(hw.ctx, 1);
  }
  return 0;
}

}  // namespace sm8750wifi

#endif
