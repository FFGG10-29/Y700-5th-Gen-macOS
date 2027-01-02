// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for line-counter VBlank pacing (BaldurDpClock.h).
#include "BaldurDpClock.h"
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace baldur_dp_clock;

#define CHECK(x)                                                             \
  do {                                                                       \
    if (!(x)) {                                                              \
      std::fprintf(stderr, "dp_clock_host:%d: FAILED: %s\n", __LINE__, #x);  \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

namespace {

struct Seen {
  uint64_t worst = 0, told = 0, doubled = 0, skipped = 0;
};

Seen runSim(double real, uint64_t interval, double phase, uint64_t jitter, bool known, unsigned seconds)
{
  std::mt19937_64 rng(7);
  uint64_t now = 1000000000ull, before = 0;
  const uint64_t end = now + uint64_t(seconds) * 1000000000ull;
  const uint64_t settled = now + 100000000ull;
  const auto since = [&](uint64_t t) {
    const double at = (double(t) - phase) / real;
    return uint64_t((at - uint64_t(at)) * real);
  };
  uint64_t wake = first(now, interval, known, uint64_t(real) - since(now));
  Seen s{};
  while (wake < end) {
    CHECK(wake > now);
    now = wake + (jitter ? rng() % jitter : 0);
    const uint64_t past = since(now);
    const Next n = next(now, wake, interval, known, past, uint64_t(real) - past, before);
    const uint64_t at = since(n.told);
    const uint64_t off = at < uint64_t(real) / 2 ? at : uint64_t(real) - at;
    if (now > settled) {
      if (off > s.worst) s.worst = off;
      ++s.told;
      if (n.told < before + interval / 2) ++s.doubled;
      if (n.told > before + interval * 3 / 2) ++s.skipped;
    }
    before = n.told;
    wake = n.wake;
  }
  return s;
}

}  // namespace

int main()
{
  // 59.94 Hz, 60.00 Hz, 60.06 Hz, 120.00 Hz across 7 phases with 400 us timer jitter.
  for (double real : {16683350.0, 16666667.0, 16650000.0, 8333333.0}) {
    for (double phase = 0; phase < real; phase += real / 7.0) {
      const uint64_t interval = real > 10e6 ? 16666667ull : 8333333ull;
      const Seen s = runSim(real, interval, phase, 400000ull, true, 60u);
      CHECK(s.worst < 60000ull);  // < 60 us from actual monitor refresh
      CHECK(s.doubled == 0 && s.skipped == 0);
      CHECK(s.told > 59.8e9 / real && s.told < 60.1e9 / real);
    }
  }

  // Without line counter: timer drifts across the entire refresh period.
  const Seen old = runSim(16683350.0, 16666667ull, 5e6, 400000ull, false, 60u);
  CHECK(old.worst > 8000000ull && old.doubled == 0 && old.told > 3580u);

  // Late by several refreshes: report the most recent refresh, schedule next ahead.
  Next n = next(100000000ull, 60000000ull, 16666667ull, true, 3000000ull, 13666667ull, 43000000ull);
  CHECK(n.told == 97000000ull && n.wake == 113666667ull && n.off == 3000000ull);
  n = next(100000000ull, 60000000ull, 16666667ull, false, 0, 0, 43000000ull);
  CHECK(n.told == 100000000ull && n.wake > 100000000ull);

  // Early firing snaps forward to the upcoming refresh without duplicating.
  n = next(100000000ull, 100000000ull, 16666667ull, true, 16600000ull, 66667ull, 83400000ull);
  CHECK(n.told == 100066667ull && n.wake == 116733334ull);

  // Implausible counter values fall back to timer cadence.
  for (uint64_t strange : {0ull, 100000000000ull}) {
    n = next(100000000ull, 99900000ull, 16666667ull, true, strange, strange, 83000000ull);
    CHECK(n.told == 100000000ull && n.wake == 116566667ull);
  }

  // First wake alignment.
  CHECK(first(1000ull, 16666667ull, true, 500ull) == 1500ull);
  CHECK(first(1000ull, 16666667ull, true, 0ull) == 16667667ull);
  CHECK(first(1000ull, 16666667ull, false, 500ull) == 16667667ull);

  // placeFromLine helper.
  uint64_t s = 0, l = 0;
  CHECK(!placeFromLine(0u, 0u, 16666667ull, &s, &l));
  CHECK(!placeFromLine(1125u, 1125u, 16666667ull, &s, &l));
  CHECK(!placeFromLine(100u, 1125u, 0ull, &s, &l));
  CHECK(placeFromLine(0u, 1125u, 16666667ull, &s, &l) && s == 0ull && l == 16666667ull);
  CHECK(placeFromLine(562u, 1124u, 16666666ull, &s, &l) && s == 8333333ull && l == 8333333ull);

  std::puts("dp_clock_host: all passed");
  return 0;
}
