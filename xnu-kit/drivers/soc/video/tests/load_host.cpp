// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for VideoLoad.h, VideoStreamState.h, and VideoNativeState.h:
// multi-stream macroblock/rate admission, per-kind limits, SM8750 & SM8850 clock OPPs,
// and 16-bit session ID wraparound (avoiding permanent lockout after 65,535 opens).
#include <cstdio>
#include <cstdint>
#include "VideoLoad.h"
#include "VideoStreamState.h"
#include "VideoNativeState.h"
#include "vt/Sm8750VideoCaps.h"
using namespace sm8750video;

static unsigned failures = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %u: %s\n", __LINE__, #x); ++failures; } } while (0)

static vload::Demand decoder(uint32_t w, uint32_t h, uint32_t kind = 0x61766331u, unsigned limit = 16, uint32_t pipes = vload::kPipes)
{
  vload::Demand d;
  d.kind = kind;
  d.kindLimit = limit;
  d.mbpf = vload::mbpf(w, h);
  d.fps = vload::kMaximumFps;
  d.pipes = pipes;
  d.decoder = true;
  return d;
}

static void admissionTests()
{
  // Two 8K frames fill the frame budget exactly (two encoders at 24 fps stay within 8K60); a third frame does not fit.
  vload::Budget b;
  vload::Demand k8a, k8b, small;
  k8a.mbpf = k8b.mbpf = vload::mbpf(8192, 4352);
  small.mbpf = vload::mbpf(320, 240);
  k8a.fps = k8b.fps = small.fps = 24;
  CHECK(b.admit(k8a) == vload::Admit::Ok && b.add(&k8a));
  CHECK(b.admit(k8b) == vload::Admit::Ok && b.add(&k8b));
  CHECK(b.admit(small) == vload::Admit::Mbpf);
  b.remove(&k8b);
  CHECK(b.count == 1 && b.admit(small) == vload::Admit::Ok);
  b.remove(&k8a);

  // Two 8K30 decoders take the whole 8K60 rate.
  vload::Demand d8a = decoder(7680, 4320), d8b = decoder(7680, 4320), d8c = decoder(320, 240);
  CHECK(b.add(&d8a) && b.admit(d8b) == vload::Admit::Ok && b.add(&d8b) && b.admit(d8c) == vload::Admit::Mbps);
  b.remove(&d8a);
  b.remove(&d8b);

  // Per second: an unmeasured decoder counts at 30 fps, a measured one at its rate; 8K60 is the core's.
  vload::Demand fast = decoder(7680, 4320);
  fast.measured = true;
  fast.fps = 60;
  CHECK(b.admit(fast) == vload::Admit::Ok && b.add(&fast));
  vload::Demand more = decoder(1920, 1088);
  CHECK(b.admit(more) == vload::Admit::Mbps);
  fast.fps = 30;
  CHECK(b.admit(more) == vload::Admit::Ok);
  b.remove(&fast);

  // Sixteen sessions at most; VP9 six of them.
  vload::Demand many[17];
  for (auto &d : many) d = decoder(640, 480);
  for (unsigned i = 0; i < vload::kMaxSessions; ++i) CHECK(b.admit(many[i]) == vload::Admit::Ok && b.add(&many[i]));
  CHECK(b.admit(many[16]) == vload::Admit::Sessions && !b.add(&many[16]));
  for (auto &d : many) b.remove(&d);
  CHECK(b.count == 0);
  const auto *vp9 = caps::findById(caps::CodecId::Vp9);
  CHECK(vp9 != nullptr);
  vload::Demand v[7];
  for (auto &d : v) d = decoder(1920, 1088, vp9->fourcc, 6u);
  for (unsigned i = 0; i < 6; ++i) CHECK(b.admit(v[i]) == vload::Admit::Ok && b.add(&v[i]));
  CHECK(b.admit(v[6]) == vload::Admit::Kind);
  vload::Demand avc = decoder(1920, 1088);
  CHECK(b.admit(avc) == vload::Admit::Ok);
}

static void rateTests()
{
  // iris_vdec.c:458-468: inputs counted over each second from its first, clamped to [30, 480].
  vload::Demand d = decoder(1920, 1088);
  uint64_t now = 1000000;
  for (unsigned i = 0; i < 60; ++i, now += 16000) d.queued(now, 1000);
  CHECK(!d.measured && d.fps == vload::kMaximumFps);
  d.queued(now + 100000, 2000);
  CHECK(d.measured && d.fps == 61 && d.maxInput == 2000 && d.counted == 0);
  for (unsigned i = 0; i < 3; ++i, now += 500000) d.queued(now + 2000000, 10);
  CHECK(d.fps == vload::kDefaultFps);
}

static void clockTests()
{
  // SM8750 DT operating points (240, 338, 570, 630 MHz): lowest at or above target frequency, else highest.
  CHECK(kVideoOppCount == 4 && vload::oppHz(kVideoOpps[0]) == 240000000u && vload::oppHz(kVideoOpps[3]) == 630000000u);
  CHECK(vload::oppFor(0) == 0 && vload::oppFor(240000000u) == 0 && vload::oppFor(240000001u) == 1);
  CHECK(vload::oppFor(900000000u) == kVideoOppCount - 1u);

  // SM8850 (VPU 4.0, 2 pipes) operating points.
  CHECK(vload::oppFor(0, SocProfile::Sm8850) == 0);
  CHECK(vload::oppFor(uint64_t(sm8850::kVideoOpps[0].coreMHz) * 1000000u, SocProfile::Sm8850) == 0);
  CHECK(vload::oppFor(uint64_t(sm8850::kVideoOpps[0].coreMHz) * 1000000u + 1u, SocProfile::Sm8850) == 1);
  CHECK(vload::oppFor(2000000000u, SocProfile::Sm8850) == sm8850::kVideoOppCount - 1u);

  // iris_vpu3x_vpu4x_calculate_frequency: 1080p30 4-pipe vs 2-pipe.
  vload::Demand hd4 = decoder(1920, 1080);
  hd4.fps = 30;
  CHECK(hd4.cycles() == 15819734u);
  vload::Demand hd2 = decoder(1920, 1080, 0x61766331u, 16, vload::kVpu4Pipes);
  hd2.fps = 30;
  CHECK(hd2.cycles() > hd4.cycles());

  // 4K60 4-pipe: 113.48 MHz.
  vload::Demand uhd = decoder(3840, 2160);
  uhd.fps = 60;
  CHECK(uhd.cycles() == 113485617u && vload::oppFor(uhd.cycles()) == 0);

  // Encoder VSP cycles dominate for 1080p30 NV12 raw input.
  vload::Demand enc;
  enc.mbpf = vload::mbpf(1920, 1080);
  enc.fps = 30;
  enc.maxInput = 1920 * 1088 * 3 / 2;
  CHECK(enc.cycles() == 394813440u);
}

static void sessionIdWraparoundTests()
{
  // 1. vload::Sessions: twice as many opens as 16-bit IDs, keeping one open and one poisoned:
  //    wraps cleanly without locking out or colliding with active/poisoned IDs.
  {
    vload::Sessions t;
    uint32_t open = 0, poisoned = 0;
    CHECK(!t.acquire(&open) && t.start(open));
    CHECK(!t.acquire(&poisoned) && !t.closing(poisoned, false));
    t.closed(poisoned, true);
    unsigned refused = 0, shared = 0;
    for (unsigned i = 0; i < 2 * 0xffffu; ++i) {
      uint32_t id = 0;
      if (t.acquire(&id)) { ++refused; continue; }
      shared += (id == open || id == poisoned || !(id & 0xffffu)) ? 1u : 0u;
      CHECK(!t.closing(id, false));
      t.closed(id, false);
    }
    CHECK(!refused && !shared && t.index(open) >= 0);
  }
  // 2. stream::Owner (active single-session allocator in Sm8750Video.cpp): wraps 0xffff -> 1 cleanly.
  {
    stream::Owner o;
    o.serial = 0xfffeu;
    uint32_t id1 = 0, id2 = 0, id3 = 0;
    CHECK(o.acquire(&id1) == 0 && id1 == 0x5636ffffu);
    CHECK(o.closing(id1, false) == 0);
    o.closed(false);
    CHECK(o.acquire(&id2) == 0 && id2 == 0x56360001u);
    CHECK(o.closing(id2, false) == 0);
    o.closed(false);
    CHECK(o.acquire(&id3) == 0 && id3 == 0x56360002u);
  }
  // 3. native::State: wraps 0xffff -> 1 cleanly without returning -16.
  {
    native::State st;
    st.serial = 0xfffeu;
    uint32_t id1 = 0, id2 = 0;
    CHECK(st.acquire(&id1) == 0 && id1 == 0x5635ffffu);
    CHECK(st.closing(id1) == 0);
    st.closed(false);
    CHECK(st.acquire(&id2) == 0 && id2 == 0x56350001u);
  }
}

int main()
{
  admissionTests();
  rateTests();
  clockTests();
  sessionIdWraparoundTests();
  std::printf("Sm8750Video load host: %s\n", failures ? "FAIL" : "PASS");
  return failures ? 1 : 0;
}
