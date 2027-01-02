// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// DisplayPort controller audio engine & CTA-861 EDID audio capability model (BaldurDpSound.h).
//
// Opt-in only: gated behind boot-arg `baldur-dp-audio=1` (default OFF) so default AW88461 speaker
// + WCD9395 mic audio (`baldur-audio=3`) is completely unaffected unless explicitly opted in.
//
// Registers lie inside the DP LINK block (0x09ad3000 on SM8850): NEVER touched unless the link
// clock is confirmed running. The ADSP audio stream (BaldurAudioDp) depends on the DP controller's
// audio clock, so `stop()` ALWAYS closes the DSP stream before disabling the DP audio engine or
// tearing down/retraining the link.
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "DpEdid.h"
#include "DpHw.h"

namespace sm8750dp::baldur {

// DP LINK block audio register offsets (msm dp_reg.h / SM8850 0x09ad3000).
constexpr uint32_t kSoundLevels = 0x044u;
constexpr uint32_t kSoundEngine = 0x200u;
constexpr uint32_t kSoundStatus = 0x204u;
constexpr uint32_t kSoundClock = 0x210u;
constexpr uint32_t kSoundPackets = 0x228u;
constexpr uint32_t kSoundPackets2 = 0x22cu;
constexpr uint32_t kSoundTimeStamp = 0x230u;
constexpr uint32_t kSoundStream = 0x240u;
constexpr uint32_t kSoundCopy = 0x278u;
constexpr uint32_t kSoundIsrc = 0x290u;
constexpr uint32_t kSoundInfo = 0x2a8u;

enum class DpAudioMode : uint8_t {
  Off = 0,       // default: do nothing
  Active = 1,    // baldur-dp-audio=1 (or 2): program controller + notify BaldurAudioDp
  ProbeOnly = 2, // baldur-dp-audio-probe=1: parse EDID and plan writes without touching HW
};

struct DpSoundOffer {
  bool basic = false;       // CTA-861 basic audio bit (2ch 16-bit up to 48 kHz)
  bool pcm = false;         // CTA-861 Short Audio Descriptor for >= 2ch 48 kHz 16-bit LPCM
  uint8_t channels = 0;     // highest LPCM channel count advertised
  uint8_t rates = 0;        // SAD byte 1 rate bitmask (bit 2 = 48 kHz)
  uint8_t sizes = 0;        // SAD byte 2 sample size bitmask (bit 0 = 16-bit)
  unsigned descriptors = 0; // total SAD entries parsed
  unsigned blocks = 0;      // valid CTA-861 extension blocks seen

  bool enough() const { return basic || pcm; }
};

inline bool dpSoundEdidChecksumOk(const uint8_t *block)
{
  uint8_t sum = 0;
  for (unsigned i = 0; i < 128u; ++i) sum = uint8_t(sum + block[i]);
  return sum == 0u;
}

inline void parseDpSoundOffer(const uint8_t *edid, size_t bytes, DpSoundOffer &o)
{
  o = {};
  if (!edid || bytes < 256u) return;
  for (size_t b = 1; b * 128u + 128u <= bytes; ++b) {
    const uint8_t *x = edid + 128u * b;
    if (x[0] != 0x02u || !dpSoundEdidChecksumOk(x)) continue;  // CTA-861 extension
    ++o.blocks;
    if (x[1] >= 2u && (x[3] & 0x40u)) o.basic = true;
    const unsigned end = (x[1] >= 3u && x[2] >= 4u && x[2] <= 127u) ? x[2] : 4u;
    for (unsigned i = 4u; i < end; i += (x[i] & 31u) + 1u) {
      const unsigned tag = x[i] >> 5;
      const unsigned len = x[i] & 31u;
      if (tag != 1u) continue;  // Audio Data Block
      for (unsigned k = 1u; k + 2u <= len && i + k + 2u < end; k += 3u) {
        const uint8_t *d = x + i + k;
        ++o.descriptors;
        // Format code 1 (LPCM), >= 2 channels ((d[0] & 7) >= 1), 48 kHz (d[1] & 4), 16-bit (d[2] & 1).
        if (((d[0] >> 3) & 15u) != 1u || (d[0] & 7u) < 1u || !(d[1] & 4u) || !(d[2] & 1u)) continue;
        const uint8_t ch = uint8_t((d[0] & 7u) + 1u);
        if (o.pcm && ch <= o.channels) continue;
        o.pcm = true;
        o.channels = ch;
        o.rates = d[1] & 0x7fu;
        o.sizes = d[2] & 7u;
      }
    }
  }
}

// Sanitize EDID product name for CoreAudio display (reject "--", "AAAA", empty).
inline const char *dpSoundName(const char *raw)
{
  if (!raw || !raw[0]) return "DisplayPort";
  bool letter = false, varied = false;
  for (unsigned i = 0; raw[i]; ++i) {
    const char c = raw[i];
    letter = letter || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    varied = varied || c != raw[0];
  }
  return letter && varied ? raw : "DisplayPort";
}

// Map DP link symbol clock (kHz) to ACR rate code: 0=RBR, 1=HBR, 2=HBR2, 3=HBR3.
inline unsigned dpLinkRateCode(uint32_t rateKhz)
{
  if (rateKhz >= kDpHbr3Khz) return 3u;
  if (rateKhz >= kDpHbr2Khz) return 2u;
  if (rateKhz >= kDpHbrKhz) return 1u;
  return 0u;
}

struct DpSoundSink {
  void *context = nullptr;
  // Engine is running; audio driver may publish monitor output. Returns false if no audio driver is active.
  bool (*open)(void *context, const char *name, const char *maker, uint32_t product) = nullptr;
  // Engine is about to stop; returns true once DSP stops pulling samples (or false after `ms`).
  bool (*close)(void *context, bool leaves, uint32_t ms) = nullptr;
};

struct DpSoundWrite {
  uint32_t reg = 0;
  uint32_t value = 0;
};

// Plan DP LINK audio packet headers (with parity), ACR clock, and safe-to-exit levels.
template <class Hal>
unsigned planDpSound(Hal &hal, uint32_t rateKhz, unsigned lanes, DpSoundWrite out[16])
{
  unsigned n = 0;
  const auto add = [&](uint32_t reg, uint32_t val) { out[n++] = {reg, val}; };
  const bool isrc = ((hal.rdDpLink(kSoundIsrc + 4u) >> 16) & 0xffu) != 0u;
  add(kSoundPackets,
      hal.rdDpLink(kSoundPackets) | (1u << 1) | (1u << 2) | (1u << 5) | (isrc ? 0u : (1u << 6)) | (1u << 20));
  add(kSoundPackets2, hal.rdDpLink(kSoundPackets2) & ~3u);
  add(kSoundStream, 0xce020000u);
  add(kSoundStream + 4u, 0x67010000u);
  add(kSoundTimeStamp, 0x67010000u);
  add(kSoundTimeStamp + 4u, 0x33443517u);
  add(kSoundInfo, 0x84840000u);
  add(kSoundInfo + 4u, 0x3344d71bu);
  add(kSoundCopy, 0xd8050000u);
  add(kSoundCopy + 4u, 0x00004b0fu);
  if (!isrc) {
    add(kSoundIsrc, 0x71060000u);
    add(kSoundIsrc + 4u, 0x00004b0fu);
  }
  add(kSoundClock, 0x80004100u | ((dpLinkRateCode(rateKhz) & 3u) << 4));
  add(kSoundLevels, (hal.rdDpLink(kSoundLevels) & 0xfe0u) | (lanes >= 4u ? 5u : lanes == 2u ? 8u : 14u));
  return n;
}

struct DpSoundController {
  static constexpr uint32_t kCloseMs = 1000u;
  static constexpr unsigned kMaxSaved = 20u;

  struct SavedReg {
    uint32_t reg = 0;
    uint32_t before = 0;
  };

  DpAudioMode mode = DpAudioMode::Off;
  DpSoundSink sink{};
  DpSoundOffer offer{};
  SavedReg saved[kMaxSaved]{};
  unsigned savedCount = 0;
  uint32_t lastPlannedCount = 0;
  uint32_t lastMismatchCount = 0;
  bool on = false;
  bool known = false;

  void resetOffer() { offer = {}; }

  void look(const uint8_t *edid, size_t bytes)
  {
    if (mode == DpAudioMode::Off) return;
    parseDpSoundOffer(edid, bytes, offer);
  }

  template <class Hal>
  void recordAndWrite(Hal &hal, uint32_t reg, uint32_t value)
  {
    bool tracked = false;
    for (unsigned i = 0; i < savedCount; ++i) {
      if (saved[i].reg == reg) {
        tracked = true;
        break;
      }
    }
    if (!tracked && savedCount < kMaxSaved) {
      saved[savedCount++] = {reg, hal.rdDpLink(reg)};
    }
    hal.wrDpLink(reg, value);
  }

  template <class Hal>
  unsigned restoreAll(Hal &hal, bool linkClocked)
  {
    const unsigned count = savedCount;
    if (linkClocked) {
      for (unsigned i = savedCount; i > 0u; --i) hal.wrDpLink(saved[i - 1u].reg, saved[i - 1u].before);
    }
    savedCount = 0;
    return linkClocked ? count : 0u;
  }

  // Enable the DP audio engine after a live video stream is running.
  template <class Hal>
  bool start(Hal &hal, bool linkClocked, uint32_t rateKhz, unsigned lanes,
             const char *displayName, const char *maker, uint32_t product)
  {
    if (mode == DpAudioMode::Off || on || !offer.enough() || !linkClocked) return false;
    DpSoundWrite writes[16]{};
    const unsigned n = planDpSound(hal, rateKhz, lanes, writes);
    lastPlannedCount = n;
    lastMismatchCount = 0;
    if (mode == DpAudioMode::ProbeOnly) return false;

    for (unsigned i = 0; i < n; ++i) recordAndWrite(hal, writes[i].reg, writes[i].value);
    for (unsigned i = 0; i < n; ++i) {
      if (hal.rdDpLink(writes[i].reg) != writes[i].value) ++lastMismatchCount;
    }
    const uint32_t curEngine = hal.rdDpLink(kSoundEngine);
    recordAndWrite(hal, kSoundEngine, curEngine | 1u);
    on = true;

    known = sink.open && sink.open(sink.context, dpSoundName(displayName), maker ? maker : "", product);
    if (!known) {
      off(hal, linkClocked);
      return false;
    }
    return true;
  }

  // Disable DP audio engine and restore original register values (requires linkClocked for MMIO).
  template <class Hal>
  void off(Hal &hal, bool linkClocked)
  {
    on = false;
    if (!linkClocked) {
      (void)restoreAll(hal, false);
      return;
    }
    hal.wrDpLink(kSoundEngine, hal.rdDpLink(kSoundEngine) & ~1u);
    (void)restoreAll(hal, true);
  }

  // Must be called BEFORE stopping video, pushing idle, changing mode, sleeping, or tearing down link.
  template <class Hal>
  void stop(Hal &hal, bool linkClocked, bool leaves)
  {
    if (!on && !(known && leaves)) return;
    if (known && sink.close) {
      (void)sink.close(sink.context, leaves, on ? kCloseMs : 0u);
    }
    if (leaves) known = false;
    if (on) off(hal, linkClocked);
  }
};

}  // namespace sm8750dp::baldur
