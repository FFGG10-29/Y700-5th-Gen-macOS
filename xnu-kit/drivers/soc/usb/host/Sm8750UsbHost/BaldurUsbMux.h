// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dual USB-C High-Speed D+/D- mux (TLMM GPIO 30) control & arbitration for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur, SM8850).
// Hardware contract (verified in boards/baldur/board.toml & Sm8750UsbHost.cpp):
//   - Single DWC3 controller (usb@a600000) behind 2:1 HS mux on TLMM GPIO 30:
//       OUT = 0 (LOW)  -> UCSI connector 1 (bottom port: USB 3.2 + DP Alt-Mode)
//       OUT = 1 (HIGH) -> UCSI connector 2 (side port: USB 2.0 only, no DP)
//   - Switching GPIO 30 MUST only happen while Sm8750Dwc3 has released the controller and xHCI is not active.
//   - Device mode defaults to connector 1 (bottom, GPIO 30 LOW) and may route to connector 2 (side, GPIO 30 HIGH)
//     when bottom port is idle or holds a power-only PD fast charger (concurrent bottom PD charging + side PC data).
// Portable, header-only, no I/O (host tests in tests/baldur_mux_host.cpp).
#pragma once

#include <stdint.h>
#include "Ucsi.h"
#include "PortRole.h"

namespace sm8750usbhost {

constexpr uint64_t kBaldurMuxTlmmBase = 0x0f100000ull;
constexpr uint32_t kBaldurMuxGpio = 30u;
constexpr uint32_t kBaldurMuxCfgOeBit = 1u << 9;
constexpr uint32_t kBaldurMuxIoOutBit = 1u << 1;

enum class MuxPolicy : uint32_t {
  Auto = 0,        // bottom port priority when both have data; allow side host/device when bottom is power-only/idle
  BottomOnly = 1,  // always keep bottom port (GPIO 30 LOW)
  SidePrefer = 2,  // prefer side port (GPIO 30 HIGH) when side has a data partner
};

inline MuxPolicy muxPolicyFromCode(uint32_t code)
{
  if (code == uint32_t(MuxPolicy::BottomOnly)) return MuxPolicy::BottomOnly;
  if (code == uint32_t(MuxPolicy::SidePrefer)) return MuxPolicy::SidePrefer;
  return MuxPolicy::Auto;
}

inline const char *muxPolicyName(MuxPolicy p)
{
  switch (p) {
    case MuxPolicy::BottomOnly: return "bottom-only";
    case MuxPolicy::SidePrefer: return "side-prefer";
    default: return "auto";
  }
}

struct MuxPortSnapshot {
  bool connected = false;
  bool provider = false;
  bool hostEligible = false;
  uint8_t partnerType = sm8750ucsi::kPartnerNone;
  uint8_t partnerFlags = 0;
  uint8_t powerMode = sm8750ucsi::kModeNone;
  bool usbEnumerated = false;
};

inline MuxPortSnapshot snapshotFromUcsi(const sm8750ucsi::ConnectorStatus *s, bool sessionHost,
                                          bool sessionConnected, bool usbEnumerated = false)
{
  MuxPortSnapshot snap;
  if (!s || !s->valid) {
    snap.connected = sessionConnected;
    snap.hostEligible = sessionConnected && sessionHost;
    snap.usbEnumerated = usbEnumerated;
    return snap;
  }
  snap.connected = s->connected;
  snap.provider = s->provider;
  snap.partnerType = s->partnerType;
  snap.partnerFlags = s->partnerFlags;
  snap.powerMode = s->powerMode;
  snap.hostEligible = s->connected && sessionConnected && sessionHost;
  snap.usbEnumerated = usbEnumerated;
  return snap;
}

// Power-only PD wall charger / power bank: connected with PD mode, not a UFP/host peripheral,
// not carrying USB data flags (DFP with kPartnerFlagUsb is a PC/host, never power-only).
inline bool isPowerOnlyPdCharger(const MuxPortSnapshot &p)
{
  if (!p.connected || p.hostEligible || p.usbEnumerated) return false;
  if (p.powerMode != sm8750ucsi::kModePd) return false;
  if (p.partnerType == sm8750ucsi::kPartnerNone || p.partnerType == sm8750ucsi::kPartnerUfp) return true;
  if (p.partnerType == sm8750ucsi::kPartnerDfp)
    return (p.partnerFlags & (sm8750ucsi::kPartnerFlagUsb | sm8750ucsi::kPartnerFlagAltMode)) == 0;
  return false;
}

inline bool bottomPortHasDataClaim(const MuxPortSnapshot &p1)
{
  if (!p1.connected) return false;
  if (isPowerOnlyPdCharger(p1)) return false;
  if (p1.hostEligible || p1.usbEnumerated) return true;
  if (p1.partnerType == sm8750ucsi::kPartnerAudio) return false;
  if (p1.partnerType == sm8750ucsi::kPartnerNone)
    return (p1.partnerFlags & (sm8750ucsi::kPartnerFlagUsb | sm8750ucsi::kPartnerFlagAltMode)) != 0;
  return true;
}

inline bool hasHostDataPartner(const MuxPortSnapshot &p)
{
  return p.hostEligible && !isPowerOnlyPdCharger(p);
}

inline bool hasDeviceDataPartner(const MuxPortSnapshot &p)
{
  return p.connected && !p.provider && !isPowerOnlyPdCharger(p) && p.partnerType == sm8750ucsi::kPartnerDfp;
}

// Debounces routing Device mode onto side port (1 -> 2) so a PD dock's initial ~1.4 s DFP->UFP
// data-role swap never triggers a spurious DWC3 detach/re-attach cycle; returning (2 -> 1) is immediate.
struct SideDeviceGate {
  static constexpr uint64_t kDebounceMs = 1800;
  uint64_t pendingSince = 0;

  bool ready(uint8_t currentPort, uint8_t targetPort, uint64_t now, uint64_t &wakeAt, bool sideSessionEnded = false)
  {
    wakeAt = 0;
    if (sideSessionEnded) pendingSince = 0;
    if (targetPort != 2u || currentPort == 2u) {
      pendingSince = 0;
      return true;
    }
    if (!pendingSince) pendingSince = now ? now : 1;
    const uint64_t due = pendingSince + kDebounceMs;
    if (now >= due) {
      pendingSince = 0;
      return true;
    }
    wakeAt = due;
    return false;
  }

  void reset() { pendingSince = 0; }
};

inline bool handoffNeedsReclaimRecovery(uint32_t state)
{
  return state == 4u /* kHoFailed */ || state == 5u /* kHoUnsafe */;
}

constexpr bool shouldRetryDeviceMuxSwitch(uint8_t activePort, uint8_t targetPort, bool muxHigh, bool routeUnconfirmed)
{
  return routeUnconfirmed || (targetPort != activePort) || (muxHigh != (targetPort == 2u));
}

inline bool shouldRetryDeviceReclaim(bool reclaimPending, bool session1Ended, bool session2Ended, bool liveReturned)
{
  return reclaimPending || ((session1Ended || session2Ended) && !liveReturned);
}

struct MuxDecision {
  uint8_t port = 1;       // 1 = bottom (GPIO 30 LOW), 2 = side (GPIO 30 HIGH)
  bool wantHost = false;  // true = xHCI Host on `port`; false = Device mode on `port`
  const char *why = "";

  uint64_t deadline(const RoleSwitch &rs1, const RoleSwitch &rs2) const
  {
    const uint64_t d1 = rs1.deadline(), d2 = rs2.deadline();
    if (!d1) return d2;
    if (!d2) return d1;
    return d1 < d2 ? d1 : d2;
  }
};

inline MuxDecision decideMuxTarget(MuxPolicy policy, bool muxSupported,
                                   const MuxPortSnapshot &p1, const MuxPortSnapshot &p2,
                                   bool dpActive = false, bool allowSideDevice = true)
{
  const bool p1Host = hasHostDataPartner(p1);
  const bool p2Host = hasHostDataPartner(p2);
  const bool p2Device = allowSideDevice && hasDeviceDataPartner(p2);
  if (!muxSupported || policy == MuxPolicy::BottomOnly) {
    if (p1Host) return {1, true, "bottom UFP (bottom-only)"};
    if (isPowerOnlyPdCharger(p1)) return {1, false, "bottom device (power-only PD charger)"};
    return {1, false, "bottom device (bottom-only)"};
  }
  if (policy == MuxPolicy::SidePrefer) {
    if (p2Host) return {2, true, "side UFP (side-prefer)"};
    if (p2Device) return {2, false, "side device (side-prefer)"};
    if (p1Host) return {1, true, "bottom UFP (side idle)"};
    if (isPowerOnlyPdCharger(p1) || isPowerOnlyPdCharger(p2))
      return {1, false, "bottom device (power-only PD charger)"};
    return {1, false, "bottom device (side idle)"};
  }
  // Auto policy: bottom port keeps priority whenever it carries USB/DP data;
  // side port takes USB 2.0 Host or Device mode when bottom is idle or power-only PD charging.
  if (dpActive) {
    if (p1Host) return {1, true, "bottom UFP + DP Alt-Mode"};
    return {1, false, "bottom device (DP Alt-Mode active)"};
  }
  if (p1Host) return {1, true, "bottom UFP (bottom priority)"};
  if (!bottomPortHasDataClaim(p1) && p2Host)
    return {2, true,
            !p1.connected ? "side UFP (bottom idle)"
            : isPowerOnlyPdCharger(p1) ? "side UFP (bottom power-only PD)"
                                       : "side UFP (bottom non-data)"};
  if (!bottomPortHasDataClaim(p1) && p2Device)
    return {2, false,
            !p1.connected ? "side device (bottom idle)"
            : isPowerOnlyPdCharger(p1) ? "side device (bottom power-only PD)"
                                       : "side device (bottom non-data)"};
  if (isPowerOnlyPdCharger(p1) || isPowerOnlyPdCharger(p2))
    return {1, false, "bottom device (power-only PD charger)"};
  return {1, false, bottomPortHasDataClaim(p1) ? "bottom device (bottom data partner)" : "bottom device (both idle)"};
}

// Latch the last committed UCSI partner status across transient in-flight windows until detach or fresh replace.
struct MuxPortLatch {
  bool valid = false;
  sm8750ucsi::ConnectorStatus last{};

  const sm8750ucsi::ConnectorStatus *follow(const sm8750ucsi::ConnectorStatus *fresh,
                                            bool sessionConnected, bool detached)
  {
    if (detached) {
      valid = false;
      last = {};
    }
    if (fresh && fresh->valid) {
      last = *fresh;
      valid = true;
      return &last;
    }
    if (!sessionConnected) {
      valid = false;
      last = {};
      return nullptr;
    }
    return valid ? &last : nullptr;
  }
};

// Glitch-free TLMM GPIO 30 mux control & readback verify (0 = bottom, 1 = side).
template <typename Hal>
inline bool readHsMuxHigh(const Hal &hal, uint32_t gpio, bool *okOut = nullptr)
{
  const uint64_t base = kBaldurMuxTlmmBase + uint64_t(gpio) * 0x1000ull;
  const uint32_t cfg = hal.rd(base);
  const uint32_t io = hal.rd(base + 4u);
  const bool valid = cfg != 0xffffffffu && io != 0xffffffffu;
  if (okOut) *okOut = valid;
  return valid && ((io & kBaldurMuxIoOutBit) != 0);
}

template <typename Hal>
inline bool setHsMuxLevel(const Hal &hal, uint32_t gpio, bool high)
{
  const uint64_t base = kBaldurMuxTlmmBase + uint64_t(gpio) * 0x1000ull;
  const uint32_t cfg = hal.rd(base);
  if (cfg == 0xffffffffu) return false;
  // Write IO level first, then mux function 0 + output-enable bit 9, and verify readback.
  const uint32_t wantIo = high ? kBaldurMuxIoOutBit : 0u;
  const uint32_t wantCfg = (cfg & ~0x3fu) | kBaldurMuxCfgOeBit;
  hal.wr(base + 4u, wantIo);
  hal.wr(base, wantCfg);
  const uint32_t gotCfg = hal.rd(base);
  const uint32_t gotIo = hal.rd(base + 4u);
  return gotCfg != 0xffffffffu && gotIo != 0xffffffffu &&
         ((gotCfg & (0x3fu | kBaldurMuxCfgOeBit)) == kBaldurMuxCfgOeBit) &&
         (((gotIo & kBaldurMuxIoOutBit) != 0) == high);
}

}  // namespace sm8750usbhost
