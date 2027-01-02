/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Real-time stereo speaker processing chain for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur) HAL plug-in.
 * Built from textbook DSP stages (Bristow-Johnson biquads, Linkwitz-Riley 24 dB/oct crossover, Chebyshev harmonic
 * bass extension, stereo crosstalk canceller, 7-biquad speaker tuning from private SpeakerTuning.h, 3-band dynamics,
 * and 2 ms look-ahead limiter capped at -1.2 dBFS).
 *
 * Zero heap allocation, lock-free, portable C/C++ (compiles cleanly under both Clang and GCC). */
#ifndef SPEAKER_EFFECT_H
#define SPEAKER_EFFECT_H
#include <math.h>
#include <stdint.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_SQRT1_2
#define M_SQRT1_2 0.70710678118654752440
#endif

#ifndef BALDUR_TUNE_STAGES
#if __has_include("SpeakerTuning.h")
#include "SpeakerTuning.h"
#else
#define BALDUR_TUNE_STAGES 1
#define BALDUR_TUNE_FILTERS {{1 << 30, 0, 0, 0, 0}}
#endif
#endif

/* BaldurAudioControl::effects_mode: 0 and 1 (raw, driver-corrected) pass through untouched here. */
enum { SpeakerRaw = 0, SpeakerCorrected = 1, SpeakerMusic = 2, SpeakerFilm = 3 };

#define FX_RATE 48000.0
#define FX_AHEAD 96     /* 2 ms look-ahead */
#define FX_ECHO 8
#define FX_CEILING 0.87 /* -1.2 dBFS */
#define FX_FADE 960     /* 20 ms fade-out + 20 ms fade-in on mode change */

#if defined(__clang__)
typedef double fx2 __attribute__((ext_vector_type(2))); /* left, right */
static inline fx2 fx2_make(double l, double r)
{
  fx2 v = {l, r};
  return v;
}
static inline fx2 fx2_add(fx2 a, fx2 b) { return a + b; }
static inline fx2 fx2_sub(fx2 a, fx2 b) { return a - b; }
static inline fx2 fx2_scale(fx2 a, double s) { return a * s; }
#else
typedef struct {
  double x, y;
} fx2;
static inline fx2 fx2_make(double l, double r)
{
  fx2 v = {l, r};
  return v;
}
static inline fx2 fx2_add(fx2 a, fx2 b) { return fx2_make(a.x + b.x, a.y + b.y); }
static inline fx2 fx2_sub(fx2 a, fx2 b) { return fx2_make(a.x - b.x, a.y - b.y); }
static inline fx2 fx2_scale(fx2 a, double s) { return fx2_make(a.x * s, a.y * s); }
#endif

typedef struct {
  double b0, b1, b2, a1, a2;
} FxCurve;
typedef struct {
  double z1, z2;
} FxOne;
typedef struct {
  fx2 z1, z2;
} FxTwo;

static inline double fx_one(FxOne *s, const FxCurve *c, double x)
{
  const double y = c->b0 * x + s->z1;
  s->z1 = c->b1 * x - c->a1 * y + s->z2;
  s->z2 = c->b2 * x - c->a2 * y;
  return y;
}

static inline fx2 fx_two(FxTwo *s, const FxCurve *c, fx2 x)
{
  const fx2 y = fx2_add(fx2_scale(x, c->b0), s->z1);
  s->z1 = fx2_add(fx2_sub(fx2_scale(x, c->b1), fx2_scale(y, c->a1)), s->z2);
  s->z2 = fx2_sub(fx2_scale(x, c->b2), fx2_scale(y, c->a2));
  return y;
}

/* R. Bristow-Johnson's Audio EQ Cookbook. */
static inline FxCurve fx_curve(char kind, double hz, double q)
{
  const double w = 2.0 * M_PI * hz / FX_RATE;
  const double c = cos(w), alpha = sin(w) / (2.0 * q), n = 1.0 + alpha;
  FxCurve f = {0.0, 0.0, 0.0, -2.0 * c / n, (1.0 - alpha) / n};
  if (kind == 'l') {
    f.b0 = f.b2 = (1.0 - c) / 2.0 / n;
    f.b1 = (1.0 - c) / n;
  } else if (kind == 'h') {
    f.b0 = f.b2 = (1.0 + c) / 2.0 / n;
    f.b1 = -(1.0 + c) / n;
  } else if (kind == 'b') {
    f.b0 = alpha / n;
    f.b2 = -alpha / n;
  } else {
    /* 'a': all-pass matching crossover phase */
    f.b0 = (1.0 - alpha) / n;
    f.b1 = -2.0 * c / n;
    f.b2 = 1.0;
  }
  return f;
}

static inline double fx_pole(double ms) { return exp(-1000.0 / (ms * FX_RATE)); }
static inline double fx_db(double db) { return pow(10.0, db / 20.0); }

typedef struct {
  unsigned mode;
  double width, bass, voice, boost;
  FxCurve sideHigh, bassLow, bassHigh, noteHigh, noteLow, voiceBand, floor;
  FxCurve cut1Low, cut1High, cut1Turn, cut2Low, cut2High;
  FxCurve tune[BALDUR_TUNE_STAGES];
  double shadow, rise, fall, slow, bandRise, bandFall, limitFall;
  FxOne side, bassIn[3], note[3], voiceIn;
  FxTwo tuned[BALDUR_TUNE_STAGES], under, low[2], rest[2], turn, middle[2], high[2];
  double echo[FX_ECHO], shade, envelope, mid2, side2, band[3], held;
  fx2 line[FX_AHEAD];
  double need[FX_AHEAD], smooth[FX_AHEAD], sum;
  unsigned at, echoAt;
  unsigned wanted, fade;
  double least; /* minimum limiter gain observed since last reset */
} SpeakerEffect;

static inline void fx_mode(SpeakerEffect *e, unsigned mode)
{
  static const double kButter = M_SQRT1_2;
  memset(e, 0, sizeof *e);
  e->mode = e->wanted = mode;
  const int film = mode == SpeakerFilm;
  e->width = film ? 0.34 : 0.18;
  e->bass = film ? 1.1 : 0.9;
  e->voice = film ? 0.41 : 0.0;
  e->boost = fx_db(5.0);
  e->sideHigh = fx_curve('h', 250.0, kButter);
  e->bassLow = fx_curve('l', 160.0, kButter);
  e->bassHigh = fx_curve('h', 35.0, kButter);
  e->noteHigh = fx_curve('h', 110.0, kButter);
  e->noteLow = fx_curve('l', 480.0, kButter);
  e->voiceBand = fx_curve('b', 2100.0, 0.75);
  e->floor = fx_curve('h', 100.0, kButter);
  e->cut1Low = fx_curve('l', 190.0, kButter);
  e->cut1High = fx_curve('h', 190.0, kButter);
  e->cut2Low = fx_curve('l', 1950.0, kButter);
  e->cut2High = fx_curve('h', 1950.0, kButter);
  e->cut1Turn = fx_curve('a', 1950.0, kButter);
  static const int64_t tune[BALDUR_TUNE_STAGES][5] = BALDUR_TUNE_FILTERS;
  for (unsigned i = 0; i < BALDUR_TUNE_STAGES; ++i) {
    const double one = (double)(1u << 30);
    FxCurve c = {tune[i][0] / one, tune[i][1] / one, tune[i][2] / one, tune[i][3] / one, tune[i][4] / one};
    e->tune[i] = c;
  }
  e->shadow = 1.0 - exp(-2.0 * M_PI * 5000.0 / FX_RATE);
  e->rise = fx_pole(1.5);
  e->fall = fx_pole(60.0);
  e->slow = fx_pole(150.0);
  e->bandRise = fx_pole(6.0);
  e->bandFall = fx_pole(140.0);
  e->limitFall = fx_pole(90.0);
  e->held = 1.0;
  e->sum = (double)FX_AHEAD;
  e->least = 1.0;
  for (unsigned i = 0; i < FX_AHEAD; ++i) e->need[i] = e->smooth[i] = 1.0;
}

static inline double fx_band(double *level, fx2 x, double threshold, double rise, double fall)
{
  const double now = fmax(fabs(x.x), fabs(x.y));
  *level = now + (*level - now) * (now > *level ? rise : fall);
  return *level <= threshold ? 1.0 : sqrt(sqrt(threshold / *level) * threshold / *level);
}

static inline fx2 fx_frame(SpeakerEffect *e, fx2 in)
{
  double mid = (in.x + in.y) * 0.5;
  double side = (in.x - in.y) * 0.5;

  /* Stereo crosstalk canceller on the side component */
  const double before = e->echo[(e->echoAt - 5u) & (FX_ECHO - 1u)];
  e->shade += (before - e->shade) * e->shadow;
  const double part = fx_one(&e->side, &e->sideHigh, side);
  const double loop = part + e->width * e->shade;
  e->echo[e->echoAt++ & (FX_ECHO - 1u)] = loop;
  side += loop + e->width * e->shade - part;

  /* Psychoacoustic harmonic bass synthesis (Chebyshev 2nd, 3rd, 4th harmonics) */
  double low = fx_one(&e->bassIn[0], &e->bassHigh, mid);
  low = fx_one(&e->bassIn[2], &e->bassLow, fx_one(&e->bassIn[1], &e->bassLow, low));
  const double size = fabs(low);
  e->envelope = size + (e->envelope - size) * (size > e->envelope ? e->rise : e->fall);
  const double c = e->envelope > 1e-7 ? fmax(-1.0, fmin(1.0, low / e->envelope)) : 0.0;
  const double cc = c * c;
  double notes = e->envelope * (0.80 * (2.0 * cc - 1.0) + 0.35 * c * (4.0 * cc - 3.0) + 0.25 * (8.0 * cc * (cc - 1.0) + 1.0));
  if (e->envelope <= 1e-7) notes = 0.0;
  notes = fx_one(&e->note[2], &e->noteLow, fx_one(&e->note[1], &e->noteHigh, fx_one(&e->note[0], &e->noteHigh, notes)));

  /* Dialogue presence boost (film mode, center-dominant content only) */
  if (e->voice > 0.0) {
    const double speech = fx_one(&e->voiceIn, &e->voiceBand, mid);
    e->mid2 = mid * mid + (e->mid2 - mid * mid) * e->slow;
    e->side2 = side * side + (e->side2 - side * side) * e->slow;
    const double more = e->mid2 > 1e-12 ? fmax(0.0, 1.0 - 2.0 * e->side2 / e->mid2) : 0.0;
    mid += e->voice * more * speech;
  }
  mid += e->bass * notes;

  /* Sub-bass protection HPF + 7-biquad speaker tuning */
  fx2 x = fx_two(&e->under, &e->floor, fx2_scale(fx2_make(mid + side, mid - side), e->boost));
  for (unsigned i = 0; i < BALDUR_TUNE_STAGES; ++i) x = fx_two(&e->tuned[i], &e->tune[i], x);

  /* 3-band Linkwitz-Riley 24 dB/oct crossover + per-band compression */
  const fx2 bottom = fx_two(&e->turn, &e->cut1Turn, fx_two(&e->low[1], &e->cut1Low, fx_two(&e->low[0], &e->cut1Low, x)));
  const fx2 rest = fx_two(&e->rest[1], &e->cut1High, fx_two(&e->rest[0], &e->cut1High, x));
  const fx2 middle = fx_two(&e->middle[1], &e->cut2Low, fx_two(&e->middle[0], &e->cut2Low, rest));
  const fx2 top = fx_two(&e->high[1], &e->cut2High, fx_two(&e->high[0], &e->cut2High, rest));
  const fx2 b0 = fx2_scale(bottom, fx_band(&e->band[0], bottom, 0.50, e->bandRise, e->bandFall));
  const fx2 b1 = fx2_scale(middle, fx_band(&e->band[1], middle, 0.50, e->bandRise, e->bandFall));
  const fx2 b2 = fx2_scale(top, fx_band(&e->band[2], top, 0.40, e->bandRise, e->bandFall));
  x = fx2_add(fx2_add(b0, b1), b2);

  /* 2 ms look-ahead peak limiter capped at FX_CEILING (-1.2 dBFS) */
  const double peak = fmax(fabs(x.x), fabs(x.y));
  const double needs = peak > FX_CEILING ? FX_CEILING / peak : 1.0;
  const unsigned at = e->at;
  e->need[at] = needs;
  double least = 1.0;
  for (unsigned i = 0; i < FX_AHEAD; ++i) least = fmin(least, e->need[i]);
  e->held = least < e->held ? least : least + (e->held - least) * e->limitFall;
  e->sum += e->held - e->smooth[at];
  e->smooth[at] = e->held;
  e->line[at] = x;
  e->at = at + 1u == FX_AHEAD ? 0u : at + 1u;
  const fx2 out = e->line[e->at];
  if (!e->at) {
    e->sum = 0.0;
    for (unsigned i = 0; i < FX_AHEAD; ++i) e->sum += e->smooth[i];
  }
  const double gain = fmin(1.0, e->sum / (double)FX_AHEAD);
  if (gain < e->least) e->least = gain;
  return fx2_scale(out, gain);
}

/* Process interleaved stereo frames (in may alias out). Returns non-zero when effect chain is active. */
static inline int speaker_effect(SpeakerEffect *e, unsigned mode, const float *in, float *out, unsigned frames)
{
  if (mode > SpeakerFilm) mode = SpeakerCorrected;
  if (!e->least) fx_mode(e, mode);
  e->wanted = mode;
  for (unsigned i = 0; i < frames; ++i) {
    const fx2 dry = fx2_make(isfinite(in[2u * i]) ? (double)in[2u * i] : 0.0,
                             isfinite(in[2u * i + 1u]) ? (double)in[2u * i + 1u] : 0.0);
    const fx2 x = e->mode >= SpeakerMusic ? fx_frame(e, dry) : dry;
    double level = 1.0;
    if (e->mode != e->wanted) {
      level = 1.0 - (double)++e->fade / (double)FX_FADE;
      if (e->fade >= FX_FADE) {
        fx_mode(e, e->wanted);
        e->fade = FX_FADE;
        level = 0.0;
      }
    } else if (e->fade) {
      level = 1.0 - (double)--e->fade / (double)FX_FADE;
    }
    out[2u * i] = (float)(x.x * level);
    out[2u * i + 1u] = (float)(x.y * level);
  }
  return e->mode >= SpeakerMusic;
}

#endif
