// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for Baldur (SM8850 / WCN7860) Wi-Fi low-latency TX/queue sizing,
// NetQueue burst & stall/resume gating, and traffic-aware background scan deferral.
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "Sm8750WifiNet.h"
#include "WifiDp.h"
#include "WifiHw.h"
#include "WifiNameScan.h"
#include "WifiNet.h"

namespace {

using namespace sm8750wifi;

void testWcn7860TxPoolAndQueueSizing()
{
  // Firmware MSDU descriptor limit stays 0x400 for WCN7860 WMI init, while the host
  // WBM2SW0 completion ring & TX DMA buffer pool are doubled (2048 / 2047) for burst headroom.
  static_assert(kWmiCfgNumMsduDesc == 0x400u, "WCN7860 firmware MSDU descriptor count");
  static_assert(kDpTclEntries == 512u, "TCL1 ring depth");
  static_assert(kDpTxCompEntries == 2048u, "doubled WBM2SW0 completion ring");
  static_assert(kDpTxBuffers == 2047u, "2047 usable TX buffers");
  static_assert(kDpTxBuffers <= UINT16_MAX, "TX cookie fits uint16_t free list");
  static_assert(SM8750_WIFI_NET_QUEUE_SLOTS == 512u, "software queue matches TCL ring");
  static_assert(SM8750_WIFI_NET_QUEUE_SLOTS * 4u == 2048u, "IOBasicOutputQueue capacity");
}

void testNetQueueBurstStallAndEapolReserve()
{
  std::vector<NetFrame> backing(kNetQueueSlots);
  NetQueue q;
  q.slot = backing.data();
  q.slots = kNetQueueSlots;

  const uint32_t dataCap = netDataCapacity(q);
  assert(dataCap == kNetQueueSlots - 2u);

  // Fill data capacity cleanly without stalling; next data frame with retry=true triggers stall.
  for (uint32_t i = 0; i < dataCap; ++i) {
    const NetOffer res = netOffer(q, true, false, true, 64, [](NetFrame &f) {
      f.bytes[0] = 0x02;
      return true;
    });
    assert(res == NetOffer::queued);
  }
  assert(netQueueCount(q) == dataCap);
  assert(!q.stalled);

  const NetOffer retryRes = netOffer(q, true, false, true, 64, [](NetFrame &) { return true; });
  assert(retryRes == NetOffer::retry);
  assert(q.stalled);
  assert(!netQueueResume(q));

  // Reserved EAPOL slot remains available even while data queue is full & stalled.
  const NetOffer eapolRes = netOffer(q, true, true, false, 64, [](NetFrame &f) {
    f.bytes[12] = 0x88;
    f.bytes[13] = 0x8e;
    return true;
  });
  assert(eapolRes == NetOffer::queued);
  assert(netQueueCount(q) == kNetQueueSlots - 1u);

  // Drain down to half data capacity -> netQueueResume() flips true once and clears stall.
  const uint32_t targetCount = dataCap / 2u;
  uint32_t drained = 0;
  const TxSlice slice = netDrain(kNetQueueSlots, [&] {
    if (netQueueCount(q) <= targetCount) return TxStep::empty;
    assert(netQueuePeek(q) != nullptr);
    netQueuePop(q, true);
    ++drained;
    return TxStep::advanced;
  });
  assert(slice == TxSlice::empty);
  assert(drained > 0);
  assert(netQueueCount(q) == targetCount);
  assert(netQueueResume(q));
  assert(!q.stalled);
  assert(!netQueueResume(q));

  // Wait predicate: wait when blocked or empty, wake when frames remain unblocked.
  assert(!netShouldWait(q, false));
  assert(netShouldWait(q, true));
  netQueueClear(q);
  assert(netShouldWait(q, false));
}

void testTrafficAwareBgScanGateAndCache()
{
  // 1. Traffic busy window (15 s quiet period, including TX-only completion refresh).
  assert(!bgScanTrafficBusy(10000000ULL, 0ULL));
  assert(bgScanTrafficBusy(20000000ULL, 10000000ULL));
  assert(!bgScanTrafficBusy(25000000ULL, 10000000ULL));
  assert(!bgScanTrafficBusy(5000000ULL, 10000000ULL));  // clock guard: nowUs < lastTrafficUs

  // 2. Associated scan gate: idle & explicit bypass; associated scans honor bgScanS==0
  //    and traffic deferral, bounded by 5 min (kBgScanMaxDeferMs) upper limit.
  assert(bgScanAssociatedGate(true, false, 0, true, 1000, 1000) == kBgGateRun);
  assert(bgScanAssociatedGate(false, true, 0, true, 1000, 1000) == kBgGateRun);
  assert(bgScanAssociatedGate(false, false, 0, false, 1000, 1000) == kBgGateCancel);
  assert(bgScanAssociatedGate(false, false, 0, true, 500000, 1000) == kBgGateCancel);
  assert(bgScanAssociatedGate(false, false, 120, false, 1000, 1000) == kBgGateRun);
  assert(bgScanAssociatedGate(false, false, 120, true, 1000, 1000) == kBgGateDefer);
  assert(bgScanAssociatedGate(false, false, 120, true, 1000 + kBgScanMaxDeferMs - 1, 1000) == kBgGateDefer);
  assert(bgScanAssociatedGate(false, false, 120, true, 1000 + kBgScanMaxDeferMs, 1000) == kBgGateRun);

  // 3. Raising machdep.sm8750_wifi_bgscan from 0 to positive restarts periodic scheduling.
  constexpr uint32_t kNone = 0, kArmed = 1, kSent = 2, kOver = 3;
  {
    uint32_t state = kNone, lastS = 0;
    uint64_t next = 0;
    assert(!bgScanCheckIntervalRestart(state, next, lastS, 0, 5000, false, kNone, kOver));
    assert(state == kNone && next == 0);
    assert(bgScanCheckIntervalRestart(state, next, lastS, 120, 5000, false, kNone, kOver));
    assert(state == kOver && next == 125000 && lastS == 120);
  }
  {
    uint32_t state = kOver, lastS = 0;
    uint64_t next = 0;
    assert(bgScanCheckIntervalRestart(state, next, lastS, 60, 10000, false, kNone, kOver));
    assert(state == kOver && next == 70000 && lastS == 60);
    // Stopping skips restart; armed or in-flight scans are left untouched.
    next = 0;
    lastS = 0;
    assert(!bgScanCheckIntervalRestart(state, next, lastS, 60, 10000, true, kNone, kOver));
    assert(next == 0);
    state = kArmed;
    next = 0;
    lastS = 0;
    assert(!bgScanCheckIntervalRestart(state, next, lastS, 60, 10000, false, kNone, kOver));
    assert(state == kArmed && next == 0);
    state = kSent;
    next = 0;
    lastS = 0;
    assert(!bgScanCheckIntervalRestart(state, next, lastS, 60, 10000, false, kNone, kOver));
    assert(state == kSent && next == 0);
  }

  // 4. Fresh live-scan cache reuse during active traffic.
  assert(liveScanCanUseCache(true, true, 5, 20000, 10000));
  assert(!liveScanCanUseCache(true, true, 5, 25000, 10000));   // exactly 15 s -> stale
  assert(!liveScanCanUseCache(true, false, 5, 20000, 10000));  // idle traffic -> run live scan
  assert(!liveScanCanUseCache(false, true, 5, 20000, 10000));  // unassociated -> run live scan
  assert(!liveScanCanUseCache(true, true, 0, 20000, 10000));   // empty list -> run live scan
}

}  // namespace

int main()
{
  testWcn7860TxPoolAndQueueSizing();
  testNetQueueBurstStallAndEapolReserve();
  testTrafficAwareBgScanGateAndCache();
  std::printf("PASS wifi_perf_host (3 suites: WCN7860 TX pool/queue, NetQueue stall/resume, bgscan traffic gate)\n");
  return 0;
}
