// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for 7-biquad speaker EQ & HAL effect chain (hal/SpeakerEffect.h & hal/BaldurAudioFilter.h):
//   - Exercises a realistic 7-stage peaking EQ fixture (BALDUR_TUNE_STAGES = 7) in Q30
//   - Verifies passthrough in Raw/Corrected modes, exact zero on silence, center symmetry
//   - Verifies frequency-response gain bounds across 60 Hz..16 kHz (Music & Film, mid & side)
//   - Verifies bass harmonic synthesis (55 Hz -> 110 Hz)
//   - Verifies NaN / Inf / extreme impulse / DC / Nyquist inputs stay finite, <= FX_CEILING, and decay to silence
//   - Verifies click-free mode crossfading and integer Q30 BaldurAudioFilter soft-limiter bounds.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Synthetic 7-biquad peaking EQ coefficients in Q30 at 48 kHz (typical micro-speaker enclosure notches/shelves,
// -6 dB to +1 dB across 330..5900 Hz) so all 7 biquad stages are exercised in CI without private vendor XML.
#define BALDUR_TUNE_STAGES 7
#define BALDUR_TUNE_FILTERS {                                                               \
    {1068251506, -2112582406, 1046324193, -2112582406, 1040833875}, /* 330 Hz  -2.0 dB */   \
    {1064234385, -2102483795, 1042290589, -2102483795, 1032783150}, /* 470 Hz  -3.0 dB */   \
    {1062003913, -2080643628, 1027591643, -2080643628, 1015853732}, /* 700 Hz  -2.5 dB */   \
    {1045792488, -1967640284,  973216629, -1967640284,  945267293}, /* 1700 Hz -4.0 dB */   \
    {1017534987, -1732613328,  868788687, -1732613328,  812581850}, /* 3000 Hz -5.0 dB */   \
    {1088537898, -1425166081,  688540213, -1425166081,  703336287}, /* 4700 Hz +1.0 dB */   \
    {1007592203, -1120053103,  624832111, -1120053103,  558682490}, /* 5900 Hz -3.5 dB */   \
}

#include "BaldurAudioFilter.h"
#include "SpeakerEffect.h"

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      std::exit(1);                                                            \
    }                                                                          \
  } while (0)

namespace {

constexpr int kN = 48000 * 2;  // 2 seconds @ 48 kHz
float gIn[2 * kN];
float gOut[2 * kN];
SpeakerEffect gFx;

double decibel(double x) { return 20.0 * std::log10(x + 1e-12); }

void runChain(unsigned mode)
{
  std::memset(&gFx, 0, sizeof(gFx));
  for (unsigned at = 0, n = 1; at < unsigned(kN); at += n, n = n % 1021u + 97u) {
    const unsigned chunk = n > unsigned(kN) - at ? unsigned(kN) - at : n;
    speaker_effect(&gFx, mode, gIn + 2u * at, gOut + 2u * at, chunk);
  }
}

double tonePart(const float *x, int ch, double hz)
{
  double re = 0.0, im = 0.0;
  for (int i = kN - 48000; i < kN; ++i) {
    const double ph = 2.0 * M_PI * hz * i / 48000.0;
    re += x[2 * i + ch] * std::cos(ph);
    im += x[2 * i + ch] * std::sin(ph);
  }
  return 2.0 * std::hypot(re, im) / 48000.0;
}

void makeTone(double hz, double left, double right)
{
  for (int i = 0; i < kN; ++i) {
    const double s = std::sin(2.0 * M_PI * hz * i / 48000.0);
    gIn[2 * i] = float(left * s);
    gIn[2 * i + 1] = float(right * s);
  }
}

double lcgNoise(uint32_t *seed)
{
  *seed = *seed * 1664525u + 1013904223u;
  return double(int32_t(*seed)) / 2147483648.0;
}

void testPassthroughAndSilence()
{
  uint32_t seed = 42u;
  for (int i = 0; i < 2 * kN; ++i) gIn[i] = float(0.4 * lcgNoise(&seed));
  for (unsigned mode = 0; mode < 2u; ++mode) {
    runChain(mode);
    CHECK(std::memcmp(gIn, gOut, sizeof(gIn)) == 0);
  }
  std::memset(gIn, 0, sizeof(gIn));
  for (unsigned mode = 2u; mode < 4u; ++mode) {
    runChain(mode);
    for (int i = 0; i < 2 * kN; ++i) CHECK(gOut[i] == 0.0f);
  }
}

void testFrequencyGainBoundsAndSymmetry()
{
  const double hz[] = {60, 130, 330, 700, 1700, 3000, 4700, 5900, 10000, 16000};
  for (double f : hz) {
    double g[4] = {};
    int idx = 0;
    for (unsigned mode = 2u; mode < 4u; ++mode) {
      for (int side = 0; side < 2; ++side) {
        makeTone(f, 0.02, side ? -0.02 : 0.02);
        runChain(mode);
        g[idx++] = decibel(tonePart(gOut, 0, f) / 0.02);
        if (!side) {
          for (int i = 0; i < kN; ++i) CHECK(gOut[2 * i] == gOut[2 * i + 1]);
        }
      }
    }
    // Bounded gains across all 7 biquads (no instability / runaway resonance)
    CHECK((f < 100.0 || g[0] > -12.0) && g[0] < 9.0);
    CHECK(g[2] < 11.0 && g[1] < 13.0 && g[3] < 15.0);
  }
}

void testBassHarmonics()
{
  double prev = 0.0;
  for (double amp = 0.01; amp < 0.25; amp *= 4.0) {
    makeTone(55.0, amp, amp);
    runChain(SpeakerMusic);
    const double h2 = tonePart(gOut, 0, 110.0);
    CHECK(h2 > 0.2 * amp && h2 > prev);
    prev = h2;
  }
}

void testAdversarialInputsAndCeiling()
{
  for (unsigned mode = 2u; mode < 4u; ++mode) {
    for (int kind = 0; kind < 7; ++kind) {
      uint32_t seed = 3u;
      for (int i = 0; i < kN; ++i) {
        double v = 0.0;
        if (kind == 0) v = lcgNoise(&seed) * 4.0;
        else if (kind == 1) v = ((i / 200) & 1) ? 1.0 : -1.0;
        else if (kind == 2) v = (i % 48000 == 0) ? 8.0 : 0.0;
        else if (kind == 3) v = 1.0;
        else if (kind == 4) v = (i & 1) ? 1.0 : -1.0;
        else if (kind == 5) v = (i % 1000 == 0) ? double(NAN) : 0.5 * std::sin(i * 0.3);
        else v = (i % 1000 == 0) ? double(INFINITY) : -0.5 * std::sin(i * 0.2);
        const bool tail = i > kN - 24000;
        gIn[2 * i] = float(tail ? 0.0 : v);
        gIn[2 * i + 1] = float(tail ? 0.0 : ((kind & 1) ? -v : v));
      }
      runChain(mode);
      double peak = 0.0;
      for (int i = 0; i < 2 * kN; ++i) {
        CHECK(std::isfinite(gOut[i]));
        peak = std::fmax(peak, std::fabs(double(gOut[i])));
      }
      CHECK(peak <= FX_CEILING + 1e-6);
      CHECK(std::fabs(gOut[2 * kN - 2]) < 1e-4);
      CHECK(std::fabs(gOut[2 * kN - 1]) < 1e-4);
    }
  }
}

void testModeCrossfadeAndInPlace()
{
  makeTone(500.0, 0.2, 0.2);
  std::memcpy(gOut, gIn, sizeof(gIn));
  std::memset(&gFx, 0, sizeof(gFx));
  int shaped = 0;
  for (unsigned at = 0, k = 0; at < unsigned(kN); at += 480u, ++k)
    shaped += speaker_effect(&gFx, (k / 7u) % 4u, gOut + 2u * at, gOut + 2u * at, 480u);
  double maxStep = 0.0;
  for (int i = 1; i < kN; ++i) maxStep = std::fmax(maxStep, std::fabs(double(gOut[2 * i]) - double(gOut[2 * i - 2])));
  CHECK(shaped > 0);
  CHECK(maxStep < 0.2 * 2.0 * M_PI * 500.0 / 48000.0 * 2.5);
}

void testIntegerFilter7Biquad()
{
  BaldurSpeaker spk{};
  // DC input must decay to 0 through the 130 Hz 4th-order HPF + 7-biquad chain
  int16_t last = 0;
  for (int i = 0; i < 48000; ++i) last = baldur_speaker(&spk, 32767, 1);
  CHECK(std::abs(int(last)) <= 2);

  // Full-scale broadband noise must stay strictly bounded below BALDUR_LIMIT_TOP
  BaldurSpeaker spk2{};
  uint32_t seed = 99u;
  int32_t peak = 0;
  for (int i = 0; i < 48000; ++i) {
    const int16_t sample = int16_t(lcgNoise(&seed) * 32767.0);
    const int16_t y = baldur_speaker(&spk2, sample, 1);
    if (std::abs(int(y)) > peak) peak = std::abs(int(y));
  }
  CHECK(peak > 1000 && peak <= BALDUR_LIMIT_TOP);

  // Silence tail returns cleanly to zero (no Q30 limit cycle)
  for (int i = 0; i < 24000; ++i) last = baldur_speaker(&spk2, 0, 1);
  CHECK(last == 0);
}

}  // namespace

int main()
{
  static_assert(BALDUR_TUNE_STAGES == 7, "7-biquad speaker EQ fixture active");
  testPassthroughAndSilence();
  testFrequencyGainBoundsAndSymmetry();
  testBassHarmonics();
  testAdversarialInputsAndCeiling();
  testModeCrossfadeAndInPlace();
  testIntegerFilter7Biquad();
  std::puts("speaker-effect-7biquad: all host tests passed");
  return 0;
}
