// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurUsbMux.h: SM8850 TLMM GPIO 30 mux control, dual USB-C concurrent PD charging +
// side-port USB 2.0 host/device arbitration, 1800 ms SideDeviceGate debounce, and fail-closed reclaim recovery.
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <utility>

#include "BaldurUsbMux.h"

namespace {

using namespace sm8750usbhost;
using namespace sm8750ucsi;
using baldurpower::UsbcPresence;

struct MockTlmmHal {
  uint32_t ctl = 0x200u;  // initially output-enabled GPIO 0
  uint32_t io = 0u;
  bool failReadback = false;
  bool busFault = false;
  uint32_t writes[8] = {};
  uint64_t addrs[8] = {};
  unsigned writeCount = 0;

  static constexpr uint64_t kGpio30Base = kBaldurMuxTlmmBase + uint64_t(kBaldurMuxGpio) * 0x1000ull;

  uint32_t rd(uint64_t addr) const
  {
    if (busFault) return 0xffffffffu;
    if (addr == kGpio30Base) return ctl;
    if (addr == kGpio30Base + 4u) return failReadback ? (io ^ kBaldurMuxIoOutBit) : io;
    return 0xffffffffu;
  }

  void wr(uint64_t addr, uint32_t v) const
  {
    auto *self = const_cast<MockTlmmHal *>(this);
    if (self->writeCount < 8u) {
      self->addrs[self->writeCount] = addr;
      self->writes[self->writeCount] = v;
      ++self->writeCount;
    }
    if (addr == kGpio30Base) self->ctl = v;
    else if (addr == kGpio30Base + 4u) self->io = v;
  }
};

void testGpio30HardwareControl()
{
  MockTlmmHal h;
  bool ok = false;
  assert(!readHsMuxHigh(h, kBaldurMuxGpio, &ok) && ok);

  // Switch HIGH (side port = 2), verify IO written before CTL and readback succeeds.
  assert(setHsMuxLevel(h, kBaldurMuxGpio, true));
  assert(h.writeCount == 2u);
  assert(h.addrs[0] == MockTlmmHal::kGpio30Base + 4u && h.writes[0] == kBaldurMuxIoOutBit);
  assert(h.addrs[1] == MockTlmmHal::kGpio30Base && (h.writes[1] & kBaldurMuxCfgOeBit) != 0);
  assert(readHsMuxHigh(h, kBaldurMuxGpio, &ok) && ok);

  // Switch LOW (bottom port = 1).
  h.writeCount = 0;
  assert(setHsMuxLevel(h, kBaldurMuxGpio, false));
  assert(!readHsMuxHigh(h, kBaldurMuxGpio, &ok) && ok);

  // Fail-closed on readback mismatch or bus fault.
  h.failReadback = true;
  assert(!setHsMuxLevel(h, kBaldurMuxGpio, true));
  h.failReadback = false;
  h.busFault = true;
  assert(!setHsMuxLevel(h, kBaldurMuxGpio, false));
  assert(!readHsMuxHigh(h, kBaldurMuxGpio, &ok) && !ok);

  // Unconfirmed route retry logic.
  assert(!shouldRetryDeviceMuxSwitch(1, 1, false, false));
  assert(shouldRetryDeviceMuxSwitch(1, 1, false, true));
  assert(shouldRetryDeviceMuxSwitch(2, 1, true, true));
  assert(shouldRetryDeviceMuxSwitch(2, 1, true, false));
  assert(shouldRetryDeviceMuxSwitch(1, 2, false, false));
}

void testDualUsbcArbitrationAndSideDevice()
{
  const MuxPortSnapshot empty{};
  const MuxPortSnapshot pcDfp{true, false, false, kPartnerDfp, kPartnerFlagUsb, kModeDefault, false};
  const MuxPortSnapshot pcPdDfp{true, false, false, kPartnerDfp, kPartnerFlagUsb, kModePd, false};
  const MuxPortSnapshot pdChargerNone{true, false, false, kPartnerNone, 0, kModePd, false};
  const MuxPortSnapshot pdChargerUfpNoUsb{true, true, false, kPartnerUfp, 0, kModePd, false};
  const MuxPortSnapshot pdChargerDfpNoUsb{true, false, false, kPartnerDfp, 0, kModePd, false};
  const MuxPortSnapshot hostUfp{true, true, true, kPartnerUfp, kPartnerFlagUsb, kModeDefault, false};

  assert(hasDeviceDataPartner(pcDfp) && hasDeviceDataPartner(pcPdDfp));
  assert(!hasDeviceDataPartner(pdChargerDfpNoUsb));
  assert(!hasDeviceDataPartner(pdChargerUfpNoUsb));
  assert(!hasDeviceDataPartner(pdChargerNone));
  assert(!hasDeviceDataPartner(hostUfp));
  assert(!hasDeviceDataPartner(empty));
  assert(isPowerOnlyPdCharger(pdChargerUfpNoUsb) && isPowerOnlyPdCharger(pdChargerDfpNoUsb));
  assert(!isPowerOnlyPdCharger(pcPdDfp));

  // Concurrent bottom PD charging + side host UFP -> host mode on port 2 (GPIO 30 HIGH).
  {
    auto d = decideMuxTarget(MuxPolicy::Auto, true, pdChargerUfpNoUsb, hostUfp);
    assert(d.port == 2 && d.wantHost);
  }
  // Concurrent bottom PD charging + side PC/Mac DFP -> device mode on port 2 (GPIO 30 HIGH).
  {
    auto d = decideMuxTarget(MuxPolicy::Auto, true, pdChargerUfpNoUsb, pcDfp);
    assert(d.port == 2 && !d.wantHost);
  }
  {
    auto d = decideMuxTarget(MuxPolicy::Auto, true, pdChargerDfpNoUsb, pcPdDfp);
    assert(d.port == 2 && !d.wantHost);
  }
  {
    auto d = decideMuxTarget(MuxPolicy::Auto, true, empty, pcDfp);
    assert(d.port == 2 && !d.wantHost);
  }

  // Bottom port priority when both ports have data partners under Auto.
  {
    auto d = decideMuxTarget(MuxPolicy::Auto, true, pcDfp, pcDfp);
    assert(d.port == 1 && !d.wantHost);
  }
  {
    auto d = decideMuxTarget(MuxPolicy::Auto, true, hostUfp, pcDfp);
    assert(d.port == 1 && d.wantHost);
  }
  {
    auto d = decideMuxTarget(MuxPolicy::SidePrefer, true, pcDfp, pcDfp);
    assert(d.port == 2 && !d.wantHost);
  }
  {
    auto d = decideMuxTarget(MuxPolicy::SidePrefer, true, hostUfp, pcDfp);
    assert(d.port == 2 && !d.wantHost);
  }

  // PD chargers on both ports -> stay on port 1 device mode.
  {
    auto d = decideMuxTarget(MuxPolicy::Auto, true, pdChargerUfpNoUsb, pdChargerDfpNoUsb);
    assert(d.port == 1 && !d.wantHost);
  }

  // BottomOnly & allowSideDevice=false disable side device routing cleanly.
  {
    auto d1 = decideMuxTarget(MuxPolicy::BottomOnly, true, pdChargerUfpNoUsb, pcDfp);
    auto d2 = decideMuxTarget(MuxPolicy::Auto, true, pdChargerUfpNoUsb, pcDfp, false, false);
    assert(d1.port == 1 && !d1.wantHost);
    assert(d2.port == 1 && !d2.wantHost);
  }

  // DP Alt-Mode active keeps mux on bottom port 1.
  {
    auto d = decideMuxTarget(MuxPolicy::Auto, true, pdChargerUfpNoUsb, pcDfp, true, true);
    assert(d.port == 1 && !d.wantHost);
  }

  // Transient kPartnerNone + kPartnerFlagUsb on bottom port retains data claim.
  const MuxPortSnapshot transientBottom{true, false, false, kPartnerNone, kPartnerFlagUsb, kModeDefault, false};
  assert(bottomPortHasDataClaim(transientBottom));
  {
    auto d = decideMuxTarget(MuxPolicy::Auto, true, transientBottom, hostUfp);
    assert(d.port == 1 && !d.wantHost);
  }
}

void testDebounceAndReclaimRecovery()
{
  // SideDeviceGate 1800 ms debounce prevents ~1.4 s dock DFP->UFP swap glitch, while 2->1 is immediate.
  SideDeviceGate gate;
  uint64_t wakeAt = 0;
  assert(!gate.ready(1, 2, 1000, wakeAt) && wakeAt == 2800);
  assert(!gate.ready(1, 2, 2400, wakeAt) && wakeAt == 2800);
  gate.reset();
  assert(!gate.ready(1, 2, 3000, wakeAt) && wakeAt == 4800);
  assert(gate.ready(1, 2, 4800, wakeAt) && wakeAt == 0);
  assert(gate.ready(2, 1, 5000, wakeAt) && wakeAt == 0);

  // Detach+reattach between loop passes via PortSession + UsbcPresence resets debounce cleanly.
  {
    PortSession s1, s2;
    MuxPortLatch l1, l2;
    SideDeviceGate loopGate;
    ConnectorStatus dfp{};
    dfp.valid = true;
    dfp.connected = true;
    dfp.provider = false;
    dfp.partnerType = kPartnerDfp;
    dfp.partnerFlags = kPartnerFlagUsb;
    dfp.powerMode = kModeDefault;

    PortWitnesses w2;
    w2.ucsiReady = true;
    w2.ucsi = dfp;
    PortView v2 = portView(w2);
    uint32_t pres2 = UsbcPresence::next(0, true, true);

    auto runPass = [&](uint64_t ts) {
      const bool det2 = s2.follow(true, v2, &pres2);
      const ConnectorStatus *c1 = l1.follow(nullptr, s1.connected, false);
      const ConnectorStatus *c2 = l2.follow(&dfp, s2.connected && !det2, det2);
      const MuxPortSnapshot snap1 = snapshotFromUcsi(c1, s1.host, s1.connected);
      const MuxPortSnapshot snap2 = snapshotFromUcsi(c2, s2.host, s2.connected && !det2);
      const MuxDecision dec = decideMuxTarget(MuxPolicy::Auto, true, snap1, snap2, false, true);
      assert(dec.port == 2 && !dec.wantHost);
      uint64_t due = 0;
      const bool ok = loopGate.ready(1, dec.port, ts, due, det2);
      return std::pair<bool, uint64_t>{ok, due};
    };

    auto r0 = runPass(1000);
    assert(!r0.first && r0.second == 2800);
    pres2 = UsbcPresence::next(pres2, true, false);
    pres2 = UsbcPresence::next(pres2, true, true);
    auto r1 = runPass(2700);
    assert(!r1.first && r1.second == 4500);
    auto r2 = runPass(2800);
    assert(!r2.first && r2.second == 4500);
    auto r3 = runPass(4500);
    assert(r3.first && r3.second == 0);
  }

  // Reclaim recovery & retry checks.
  assert(handoffNeedsReclaimRecovery(4u));
  assert(handoffNeedsReclaimRecovery(5u));
  assert(!handoffNeedsReclaimRecovery(2u));
  assert(!handoffNeedsReclaimRecovery(3u));
  assert(!handoffNeedsReclaimRecovery(0u));
  assert(!shouldRetryDeviceReclaim(false, false, false, true));
  assert(shouldRetryDeviceReclaim(true, false, false, false));
  assert(shouldRetryDeviceReclaim(false, false, true, false));
}

void testLatchAcrossInFlight()
{
  MuxPortLatch latch;
  ConnectorStatus st{};
  st.valid = true;
  st.connected = true;
  st.provider = false;
  st.partnerType = kPartnerDfp;
  st.partnerFlags = kPartnerFlagUsb;
  st.powerMode = kModePd;

  const ConnectorStatus *c = latch.follow(&st, true, false);
  assert(c && c->valid && c->partnerType == kPartnerDfp);

  // Transient UCSI !fresh keeps latched partner while session remains connected.
  c = latch.follow(nullptr, true, false);
  assert(c && c->valid && c->partnerType == kPartnerDfp);

  // Confirmed detach clears latch immediately even if partner hasn't cleared yet.
  c = latch.follow(nullptr, false, true);
  assert(c == nullptr && !latch.valid);
}

}  // namespace

int main()
{
  testGpio30HardwareControl();
  testDualUsbcArbitrationAndSideDevice();
  testDebounceAndReclaimRecovery();
  testLatchAcrossInFlight();
  std::puts("PASS: baldur-usb-mux (GPIO 30 control, dual-port PD charge + side device/host, 1800ms gate, reclaim recovery)");
  return 0;
}
