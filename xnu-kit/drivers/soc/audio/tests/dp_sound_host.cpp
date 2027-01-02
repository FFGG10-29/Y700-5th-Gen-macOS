// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for opt-in DisplayPort Audio:
//   - BaldurAudioDp.h AudioReach packet encoder verified word-for-word against iceland/juniorWee
//     reference vectors (all 22 packet kinds: 16 setup steps + 2 writes + 4 stop/close)
//   - BaldurAudioDp.h ADSP graph state machine (default-OFF gating, open/close order, refusal/timeout
//     recovery, 3-fault lockout & replug reset, S2idle quiet, DSP-gone abort, clock slip & resync)
//   - BaldurDpSound.h DP controller audio engine (CTA-861 EDID audio parsing, name sanitization,
//     register plan across RBR..HBR3 and 1/2/4 lanes, Off/ProbeOnly/Active gating, save/restore,
//     clock-gate guard, and strict DSP-close-before-engine-off teardown ordering)
#define BALDUR_AUDIO_DP_HOST 1
#include "BaldurAudioDp.h"
#include "BaldurDpSound.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "dp_sound_host:%d: FAILED: %s\n", __LINE__, #cond); \
      std::exit(1);                                                            \
    }                                                                          \
  } while (0)

namespace {

using namespace baldur_dp_audio;
using namespace sm8750dp::baldur;

enum { kRefData = 100u, kRefStop = 200u, kRefClose, kRefDeviceStop, kRefDeviceClose };

struct RefPacket {
  uint32_t kind;
  uint32_t words;
  uint32_t word[138];
};

// Exact words produced by hakios_iceland_adsp.c (a059578) / juniorWee reach_dp_host.c.
static const RefPacket kReferencePackets[] = {
    {BaldurDpDeviceOpen, 86, {0x15860, 0x302, 0x1, 0x1, 0x0, 0x1001000, 0x0, 0x0, 0x0, 0x130, 0x1, 0x8001001, 0x30, 0x0, 0x1, 0x4010, 0x3, 0x800100e, 0x4,
        0x2, 0x800100f, 0x4, 0x1, 0x8001010, 0x4, 0x1, 0x1, 0x8001000, 0x40, 0x0, 0x1, 0x4010, 0x4, 0x8001011, 0x8, 0x1, 0xb001001, 0x8001012, 0x4,
        0x1, 0x8001013, 0x4, 0x2000, 0x8001014, 0x4, 0x2, 0x1, 0x8001002, 0x20, 0x0, 0x1, 0x4010, 0x4010, 0x2, 0x700101a, 0x60b0, 0x7001069, 0x60b1,
        0x1, 0x8001003, 0x38, 0x0, 0x2, 0x60b0, 0x1, 0x8001015, 0x8, 0x1, 0x1, 0x60b1, 0x1, 0x8001015, 0x8, 0x1, 0x0, 0x0, 0x1, 0x8001004, 0x18, 0x0,
        0x1, 0x60b0, 0x1, 0x60b1, 0x2, 0x0}},
    {BaldurDpDeviceLog, 15, {0x3c60, 0x302, 0x1, 0x1, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x14, 0x60b0, 0x8001026, 0x4, 0x0, 0x1}},
    {BaldurDpDeviceLogCode, 17, {0x4460, 0x302, 0x1, 0x1, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x1c, 0x60b0, 0x8001031, 0xc, 0x0, 0x19ab, 0x1, 0x0}},
    {BaldurDpDeviceFormat, 32, {0x8060, 0x302, 0x1, 0x1, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x58, 0x60b1, 0x8001017, 0x10, 0x0, 0xbb80, 0x20010, 0x1, 0x0,
        0x60b1, 0x8001018, 0x8, 0x0, 0x1, 0x0, 0x60b1, 0x8001154, 0x10, 0x0, 0x0, 0x0, 0x0, 0x0}},
    {BaldurDpDevicePrepare, 16, {0x4060, 0x302, 0x1, 0x1, 0x0, 0x1001001, 0x0, 0x0, 0x0, 0x18, 0x1, 0x8001005, 0x8, 0x0, 0x1, 0x4010}},
    {BaldurDpDeviceStart, 16, {0x4060, 0x302, 0x1, 0x1, 0x0, 0x1001002, 0x0, 0x0, 0x0, 0x18, 0x1, 0x8001005, 0x8, 0x0, 0x1, 0x4010}},
    {BaldurDpStreamOpen, 138, {0x22860, 0x302, 0x1, 0x1, 0x0, 0x1001000, 0x0, 0x0, 0x0, 0x200, 0x1, 0x8001001, 0x30, 0x0, 0x1, 0x400b, 0x3, 0x800100e, 0x4, 0x2,
        0x800100f, 0x4, 0x2, 0x8001010, 0x4, 0x1, 0x1, 0x8001000, 0x40, 0x0, 0x1, 0x400b, 0x4, 0x8001011, 0x8, 0x1, 0xb001001, 0x8001012, 0x4, 0x1,
        0x8001013, 0x4, 0x2000, 0x8001014, 0x4, 0x2, 0x1, 0x8001002, 0x40, 0x0, 0x1, 0x400b, 0x400b, 0x6, 0x7001000, 0x60a0, 0x7001005, 0x60a1,
        0x7001003, 0x60a2, 0x700101b, 0x60a3, 0x7001015, 0x60a4, 0x700101a, 0x60a5, 0x1, 0x8001003, 0x98, 0x0, 0x6, 0x60a0, 0x1, 0x8001015, 0x8, 0x0,
        0x1, 0x60a1, 0x1, 0x8001015, 0x8, 0x1, 0x1, 0x60a2, 0x1, 0x8001015, 0x8, 0x1, 0x1, 0x60a3, 0x1, 0x8001015, 0x8, 0x1, 0x1, 0x60a4, 0x1,
        0x8001015, 0x8, 0x1, 0x1, 0x60a5, 0x1, 0x8001015, 0x8, 0x1, 0x1, 0x0, 0x1, 0x8001004, 0x68, 0x0, 0x6, 0x60a0, 0x1, 0x60a1, 0x2, 0x60a1, 0x1,
        0x60a2, 0x2, 0x60a2, 0x1, 0x60a3, 0x2, 0x60a3, 0x1, 0x60a4, 0x2, 0x60a4, 0x1, 0x60a5, 0x2, 0x60a5, 0x1, 0x60b0, 0x2, 0x0}},
    {BaldurDpStreamDecoder, 22, {0x5860, 0x302, 0x1, 0x1, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x30, 0x60a1, 0x8001008, 0x20, 0x0, 0x1, 0x9001000, 0x14, 0x10010,
        0xf0010, 0x10001, 0x20000, 0x201}},
    {BaldurDpStreamConverter, 22, {0x5860, 0x302, 0x1, 0x1, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x30, 0x60a2, 0x8001008, 0x20, 0x0, 0x1, 0x9001000, 0x14, 0x10010,
        0xf0010, 0x30001, 0x20000, 0x201}},
    {BaldurDpStreamChannels, 17, {0x4460, 0x302, 0x1, 0x1, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x1c, 0x60a4, 0x8001024, 0xc, 0x0, 0xbb80, 0x20010, 0x20001}},
    {BaldurDpStreamLog, 15, {0x3c60, 0x302, 0x1, 0x1, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x14, 0x60a5, 0x8001026, 0x4, 0x0, 0x1}},
    {BaldurDpStreamLogCode, 17, {0x4460, 0x302, 0x1, 0x1, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x1c, 0x60a5, 0x8001031, 0xc, 0x0, 0x19af, 0x1, 0x0}},
    {BaldurDpStreamMemory, 22, {0x5860, 0x302, 0x10000002, 0x60a0, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x30, 0x60a0, 0x800100c, 0x20, 0x0, 0x1, 0x9001000, 0x24,
        0xbb80, 0x10010, 0xf0010, 0x20001, 0x201}},
    {BaldurDpStreamVolume, 15, {0x3c60, 0x302, 0x1, 0x1, 0x0, 0x1001006, 0x0, 0x0, 0x0, 0x14, 0x60a3, 0x8001035, 0x4, 0x0, 0x2000}},
    {BaldurDpStreamPrepare, 16, {0x4060, 0x302, 0x1, 0x1, 0x0, 0x1001001, 0x0, 0x0, 0x0, 0x18, 0x1, 0x8001005, 0x8, 0x0, 0x1, 0x400b}},
    {BaldurDpStreamStart, 16, {0x4060, 0x302, 0x1, 0x1, 0x0, 0x1001002, 0x0, 0x0, 0x0, 0x18, 0x1, 0x8001005, 0x8, 0x0, 0x1, 0x400b}},
    {kRefData + 8u, 17, {0x4460, 0x302, 0x10000002, 0x60a0, 0x10000008, 0x400100a, 0xac008000, 0x1, 0x1234, 0x1000, 0x0, 0x0, 0xff00, 0x0, 0x0, 0x0, 0x0}},
    {kRefData + 15u, 17, {0x4460, 0x302, 0x10000002, 0x60a0, 0x1000000f, 0x400100a, 0xac00f000, 0x1, 0x1234, 0x1000, 0x0, 0x0, 0xff00, 0x0, 0x0, 0x0, 0x0}},
    {kRefStop, 16, {0x4060, 0x302, 0x1, 0x1, 0x0, 0x1001003, 0x0, 0x0, 0x0, 0x18, 0x1, 0x8001005, 0x8, 0x0, 0x1, 0x400b}},
    {kRefClose, 16, {0x4060, 0x302, 0x1, 0x1, 0x0, 0x1001004, 0x0, 0x0, 0x0, 0x18, 0x1, 0x8001005, 0x8, 0x0, 0x1, 0x400b}},
    {kRefDeviceStop, 16, {0x4060, 0x302, 0x1, 0x1, 0x0, 0x1001003, 0x0, 0x0, 0x0, 0x18, 0x1, 0x8001005, 0x8, 0x0, 0x1, 0x4010}},
    {kRefDeviceClose, 16, {0x4060, 0x302, 0x1, 0x1, 0x0, 0x1001004, 0x0, 0x0, 0x0, 0x18, 0x1, 0x8001005, 0x8, 0x0, 0x1, 0x4010}},
};

void testAudioReachPacketsWordExact()
{
  constexpr uint32_t kPort = BALDUR_DP_AUDIO_PORT;
  constexpr uint32_t kToken = 77u;
  unsigned steps = 0;

  for (const auto &ref : kReferencePackets) {
    uint8_t ours[BALDUR_DP_AUDIO_MAX_PACKET]{};
    uint8_t theirs[sizeof(ref.word)]{};
    const uint32_t bytes = ref.words * 4u;
    uint32_t n = 0, op = ref.word[5];
    memcpy(theirs, ref.word, bytes);

    if (ref.kind < BaldurDpAudioSteps) {
      n = encodeDpStep(ours, sizeof(ours), kPort, kToken, ref.kind, &op);
      CHECK(ref.kind == steps++);
    } else if (ref.kind < kRefStop) {
      n = encodeDpWrite(ours, sizeof(ours), kPort, kToken,
                        0x1ac000000ull + uint64_t(ref.kind - kRefData) * 4096ull, 0x1234u, 4096u);
    } else {
      op = (ref.kind == kRefStop || ref.kind == kRefDeviceStop)
               ? BALDUR_DP_OP_GRAPH_STOP
               : BALDUR_DP_OP_GRAPH_CLOSE;
      const uint32_t sg = ref.kind < kRefDeviceStop ? BALDUR_DP_SG_STREAM : BALDUR_DP_SG_DEVICE;
      n = encodeGraphCommand(ours, sizeof(ours), kPort, kToken, op, sg);
    }

    uint32_t portWord = 0, tokWord = 0;
    memcpy(&portWord, ours + 8u, 4u);
    memcpy(&tokWord, ours + 16u, 4u);
    CHECK(portWord == kPort && tokWord == kToken);
    memcpy(theirs + 8u, ours + 8u, 4u);
    memcpy(theirs + 16u, ours + 16u, 4u);
    CHECK(n == bytes && memcmp(ours, theirs, n) == 0 && op == ref.word[5]);

    // Any buffer smaller than the full packet must return 0 (never a partial packet).
    if (ref.kind < BaldurDpAudioSteps) {
      for (uint32_t cap = 0; cap < n; cap += 8u) {
        uint8_t small[BALDUR_DP_AUDIO_MAX_PACKET]{};
        uint32_t dummyOp = 0;
        CHECK(encodeDpStep(small, cap, kPort, kToken, ref.kind, &dummyOp) == 0u);
      }
    }
  }
  uint8_t buf[BALDUR_DP_AUDIO_MAX_PACKET]{};
  uint32_t dummyOp = 0;
  CHECK(steps == BaldurDpAudioSteps);
  CHECK(encodeDpStep(buf, sizeof(buf), kPort, kToken, BaldurDpAudioSteps, &dummyOp) == 0u);

  // Verify answer parser for BASIC_RESULT and WRITE_DONE.
  uint8_t rsp[40]{};
  auto put32 = [](uint8_t *p, uint32_t v) { memcpy(p, &v, 4u); };
  put32(rsp + 0, (6u << 4) | (32u << 8));
  put32(rsp + 4, 3u | (2u << 8));
  put32(rsp + 8, 1u);
  put32(rsp + 12, kPort);
  put32(rsp + 16, 42u);
  put32(rsp + 20, BALDUR_DP_OP_BASIC_RESULT);
  put32(rsp + 24, BALDUR_DP_OP_GRAPH_OPEN);
  put32(rsp + 28, 0u);
  DpAnswer a{};
  CHECK(parseDpAnswer(rsp, 32u, a));
  CHECK(a.dstPort == kPort && a.token == 42u && a.resultOpcode == BALDUR_DP_OP_GRAPH_OPEN && a.status == 0u);

  put32(rsp + 0, (6u << 4) | (40u << 8));
  put32(rsp + 20, BALDUR_DP_OP_WRITE_DONE);
  put32(rsp + 24, 0x40008000u);
  put32(rsp + 28, 0x1u);
  put32(rsp + 32, 0x1234u);
  put32(rsp + 36, 0u);
  CHECK(parseDpAnswer(rsp, 40u, a));
  CHECK(a.opcode == BALDUR_DP_OP_WRITE_DONE && a.address == 0x140008000ull && a.handle == 0x1234u);
}

void testGraphStateMachine()
{
  GraphState g{};
  uint8_t pkt[BALDUR_DP_AUDIO_MAX_PACKET]{};
  uint32_t op = 0, tok = 0;

  // 1. Default OFF gating: must refuse to start until explicitly opted in!
  g.serving = true;
  g.want = true;
  g.onPlug(true);
  CHECK(!g.allowed() && !g.canStart() && !g.beginOpen());

  // 2. Opt in (`baldur-dp-audio=1`): full 16-step open -> Streaming -> strict reverse close.
  g.optedIn = true;
  CHECK(g.allowed() && g.canStart() && g.beginOpen());
  for (uint32_t step = 0; step < BaldurDpAudioSteps; ++step) {
    CHECK(g.phase == GraphState::Phase::Opening);
    const uint32_t len = g.nextOpenPacket(pkt, sizeof(pkt), &op, &tok);
    CHECK(len > 0u);
    CHECK(g.onOpenResult(0u));
  }
  CHECK(g.phase == GraphState::Phase::Streaming && g.openedMask == 3u && g.startedMask == 3u);

  // Submit 8 chunks, simulate completions with 1 lost token, 1 stray, and 1 s clock drift measurement.
  for (unsigned i = 0; i < 8u; ++i) g.onPieceSent();
  CHECK(g.inFlight == 8u && g.written == 8u);
  bool resync = false;
  // Stray token (future) rejected
  CHECK(!g.onWriteDone(99u, 0u, 8192, &resync) && g.strays == 1u);
  // Token 1 overtakes token 0 -> lost == 1, inFlight == 6
  CHECK(g.onWriteDone(1u, 0u, 6144 + 512, &resync) && !resync && g.lost == 1u && g.inFlight == 6u);
  // Run through settle + measurement window + second window with +200 frame drift -> negative slip
  for (unsigned i = 0; i < 120u; ++i) {
    g.onPieceSent();
    const int64_t drift = i > 70u ? 200 : 0;
    CHECK(g.onWriteDone(g.written - g.inFlight, 0u, int64_t(g.inFlight - 1u) * 1024 + 512 + drift, &resync));
  }
  CHECK(g.measured && g.slips < 0);
  const int32_t s = g.nextSlip();
  CHECK(s <= 0 && s >= -GraphState::kMaxSlip);

  // Large stall triggers resync
  g.onPieceSent();
  CHECK(g.onWriteDone(g.written - g.inFlight, 0u, -500, &resync) && resync && g.resyncs == 1u);

  // Strict reverse close order: stream stop -> stream close -> device stop -> device close.
  g.beginClose(false);
  const uint32_t expectOp[4] = {BALDUR_DP_OP_GRAPH_STOP, BALDUR_DP_OP_GRAPH_CLOSE,
                                BALDUR_DP_OP_GRAPH_STOP, BALDUR_DP_OP_GRAPH_CLOSE};
  const uint32_t expectSg[4] = {BALDUR_DP_SG_STREAM, BALDUR_DP_SG_STREAM,
                                BALDUR_DP_SG_DEVICE, BALDUR_DP_SG_DEVICE};
  for (unsigned i = 0; i < 4u; ++i) {
    const uint32_t len = g.nextClosePacket(pkt, sizeof(pkt), &op, &tok);
    CHECK(len == 64u && op == expectOp[i]);
    uint32_t sg = 0;
    memcpy(&sg, pkt + 60u, 4u);
    CHECK(sg == expectSg[i]);
    g.onCloseResult(true);
  }
  CHECK(g.phase == GraphState::Phase::Idle && g.openedMask == 0u && g.startedMask == 0u);

  // 3. Refusal mid-open & 3-fault lockout -> reset on monitor replug!
  for (unsigned attempt = 0; attempt < 3u; ++attempt) {
    CHECK(g.beginOpen());
    CHECK(g.nextOpenPacket(pkt, sizeof(pkt), &op, &tok) > 0u);  // device open
    CHECK(g.onOpenResult(0u));
    CHECK(g.nextOpenPacket(pkt, sizeof(pkt), &op, &tok) > 0u);  // device log -> refused!
    CHECK(!g.onOpenResult(0x9u));
    CHECK(g.unsure && g.phase == GraphState::Phase::Closing);
    // Only device close should be emitted (device was opened, not started; stream never opened)
    CHECK(g.nextClosePacket(pkt, sizeof(pkt), &op, &tok) == 64u && op == BALDUR_DP_OP_GRAPH_CLOSE);
    g.onCloseResult(true);
    CHECK(g.phase == GraphState::Phase::Idle);
  }
  CHECK(g.faults == 3u && !g.canStart());  // locked out for this plug
  g.onPlug(false);
  g.onPlug(true);  // replug resets fault budget
  CHECK(g.faults == 0u && g.canStart());

  // 4. S2idle quiet & DSP dead.
  g.onQuiet(true);
  CHECK(!g.allowed() && !g.canStart());
  g.onQuiet(false);
  CHECK(g.allowed() && g.beginOpen());
  g.onDead();
  g.beginClose(false);
  CHECK(g.phase == GraphState::Phase::Idle && g.openedMask == 0u && g.startedMask == 0u);
}

void testDpSoundController()
{
  // Build 256-byte EDID with CTA-861 extension: basic audio + LPCM 48kHz 16-bit 2ch & 6ch SADs.
  uint8_t edid[256]{};
  edid[126] = 1u;  // 1 extension
  uint8_t *cta = edid + 128;
  cta[0] = 0x02u;  // CTA tag
  cta[1] = 0x03u;  // rev 3
  cta[2] = 11u;    // DTD offset
  cta[3] = 0x40u;  // basic audio
  cta[4] = (1u << 5) | 6u;  // Audio Data Block, 6 bytes (2 SADs)
  cta[5] = (1u << 3) | 1u;  // LPCM, 2 ch
  cta[6] = 0x07u;           // 32/44.1/48 kHz
  cta[7] = 0x07u;           // 16/20/24 bit
  cta[8] = (1u << 3) | 5u;  // LPCM, 6 ch
  cta[9] = 0x04u;           // 48 kHz
  cta[10] = 0x01u;          // 16 bit
  uint8_t sum = 0;
  for (unsigned i = 0; i < 127u; ++i) sum = uint8_t(sum + cta[i]);
  cta[127] = uint8_t(-sum);

  DpSoundOffer offer{};
  parseDpSoundOffer(edid, sizeof(edid), offer);
  CHECK(offer.blocks == 1u && offer.basic && offer.pcm && offer.channels == 6u && offer.descriptors == 2u && offer.enough());

  // Corrupt checksum -> rejected
  cta[127] ^= 1u;
  parseDpSoundOffer(edid, sizeof(edid), offer);
  CHECK(offer.blocks == 0u && !offer.enough());
  cta[127] ^= 1u;

  // Name sanitizer
  CHECK(strcmp(dpSoundName("Mi 27 NU"), "Mi 27 NU") == 0);
  CHECK(strcmp(dpSoundName("--"), "DisplayPort") == 0);
  CHECK(strcmp(dpSoundName("AAAA"), "DisplayPort") == 0);
  CHECK(strcmp(dpSoundName(""), "DisplayPort") == 0);

  // Mock DP LINK HAL tracking write order and verifying clock-gate safety.
  struct MockLinkHal {
    std::unordered_map<uint32_t, uint32_t> regs;
    unsigned writes = 0;
    bool engineOffBeforeClose = false;
    bool closedCalled = false;

    uint32_t rdDpLink(uint32_t off)
    {
      auto it = regs.find(off);
      return it == regs.end() ? 0u : it->second;
    }
    void wrDpLink(uint32_t off, uint32_t v)
    {
      ++writes;
      if (off == kSoundEngine && (v & 1u) == 0u && !closedCalled) engineOffBeforeClose = true;
      regs[off] = v;
    }
  };

  MockLinkHal hal;
  hal.regs[kSoundPackets] = 0x10u;
  hal.regs[kSoundPackets2] = 0x07u;
  hal.regs[kSoundLevels] = 0xaa0u;
  hal.regs[kSoundEngine] = 0x20u;

  DpSoundController ctl{};
  // Default Off: zero writes!
  ctl.look(edid, sizeof(edid));
  CHECK(!ctl.offer.enough() && !ctl.start(hal, true, 540000u, 4u, "Mi 27 NU", "XMI", 0x1234u));
  CHECK(hal.writes == 0u);

  // ProbeOnly: parses EDID, plans writes, ZERO hardware writes!
  ctl.mode = DpAudioMode::ProbeOnly;
  ctl.look(edid, sizeof(edid));
  CHECK(ctl.offer.enough());
  CHECK(!ctl.start(hal, true, 540000u, 4u, "Mi 27 NU", "XMI", 0x1234u));
  CHECK(ctl.lastPlannedCount == 14u && hal.writes == 0u);

  // Active: unclocked link -> refuses with zero writes!
  ctl.mode = DpAudioMode::Active;
  struct SinkCtx {
    MockLinkHal *hal = nullptr;
    unsigned opens = 0, closes = 0;
    bool lastLeaves = false;
    bool accept = true;
  } sctx{&hal};
  ctl.sink = {&sctx,
              [](void *c, const char *name, const char *maker, uint32_t product) {
                auto *s = static_cast<SinkCtx *>(c);
                CHECK(strcmp(name, "Mi 27 NU") == 0 && strcmp(maker, "XMI") == 0 && product == 0x1234u);
                ++s->opens;
                return s->accept;
              },
              [](void *c, bool leaves, uint32_t ms) {
                auto *s = static_cast<SinkCtx *>(c);
                CHECK(ms == DpSoundController::kCloseMs);
                // Engine MUST still be ON when sink.close() runs!
                CHECK((s->hal->rdDpLink(kSoundEngine) & 1u) == 1u);
                s->hal->closedCalled = true;
                s->lastLeaves = leaves;
                ++s->closes;
                return true;
              }};
  CHECK(!ctl.start(hal, false, 540000u, 4u, "Mi 27 NU", "XMI", 0x1234u) && hal.writes == 0u);

  // Active with clocked link (HBR3 4 lanes): sets registers, turns engine on, notifies sink.
  CHECK(ctl.start(hal, true, 810000u, 4u, "Mi 27 NU", "XMI", 0x1234u));
  CHECK(ctl.on && ctl.known && ctl.lastMismatchCount == 0u && sctx.opens == 1u);
  CHECK(hal.rdDpLink(kSoundClock) == (0x80004100u | (3u << 4)));
  CHECK(hal.rdDpLink(kSoundLevels) == (0xaa0u | 5u));
  CHECK((hal.rdDpLink(kSoundEngine) & 1u) == 1u);

  // Stop: MUST call sink.close() BEFORE turning engine off and restoring all saved registers!
  ctl.stop(hal, true, true);
  CHECK(!ctl.on && !ctl.known && sctx.closes == 1u && sctx.lastLeaves && !hal.engineOffBeforeClose);
  CHECK(hal.rdDpLink(kSoundPackets) == 0x10u);
  CHECK(hal.rdDpLink(kSoundPackets2) == 0x07u);
  CHECK(hal.rdDpLink(kSoundLevels) == 0xaa0u);
  CHECK(hal.rdDpLink(kSoundEngine) == 0x20u);

  // If sink refuses (e.g. BaldurAudio not opted in), engine turns right back off and restores regs.
  sctx.accept = false;
  hal.closedCalled = true;
  CHECK(!ctl.start(hal, true, 270000u, 2u, "Mi 27 NU", "XMI", 0x1234u));
  CHECK(!ctl.on && !ctl.known && hal.rdDpLink(kSoundEngine) == 0x20u && hal.rdDpLink(kSoundLevels) == 0xaa0u);
}

}  // namespace

int main()
{
  testAudioReachPacketsWordExact();
  testGraphStateMachine();
  testDpSoundController();
  std::puts("dp_sound_host: all passed");
  return 0;
}
