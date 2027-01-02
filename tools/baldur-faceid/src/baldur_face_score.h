// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C feature extraction (uniform LBP + HOG + geometric ratios) and cosine similarity scoring
// for baldur-faceid (2D front-camera convenience unlock & sudo PAM).
#pragma once

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// 64x64 aligned grayscale face patch -> 4x4 grid of 16x16 cells.
// Per cell: 59 uniform LBP bins + 8 HOG orientation bins = 67 dims.
// 16 cells * 67 = 1072 dims + 16 geometric landmark ratios = 1088 dims total.
enum {
  kBaldurFacePatchSize = 64,
  kBaldurFaceGrid = 4,
  kBaldurFaceCellSize = 16,
  kBaldurFaceLbpBins = 59,
  kBaldurFaceHogBins = 8,
  kBaldurFaceGeomDims = 16,
  kBaldurFaceEmbedDim = (kBaldurFaceGrid * kBaldurFaceGrid) * (kBaldurFaceLbpBins + kBaldurFaceHogBins) + kBaldurFaceGeomDims
};

// Build lookup table mapping 8-bit LBP codes (0..255) to 59 uniform pattern bins (0..57 uniform, 58 non-uniform).
static inline void baldur_face_build_lbp_lut(uint8_t lut[256])
{
  uint8_t nextBin = 0;
  for (unsigned v = 0; v < 256; ++v) {
    unsigned transitions = 0;
    for (unsigned b = 0; b < 8; ++b) {
      unsigned cur = (v >> b) & 1u;
      unsigned nxt = (v >> ((b + 1u) & 7u)) & 1u;
      if (cur != nxt) ++transitions;
    }
    lut[v] = (transitions <= 2u) ? nextBin++ : 58u;
  }
}

// Normalize a 64x64 grayscale patch to zero-mean, unit-variance mapped into [0, 255] to reduce lighting sensitivity.
static inline void baldur_face_normalize_patch(const uint8_t *in, uint8_t *out, size_t n)
{
  if (!in || !out || n == 0) return;
  double sum = 0.0;
  for (size_t i = 0; i < n; ++i) sum += (double)in[i];
  const double mean = sum / (double)n;
  double var = 0.0;
  for (size_t i = 0; i < n; ++i) {
    const double d = (double)in[i] - mean;
    var += d * d;
  }
  const double std = sqrt(var / (double)n);
  const double inv = (std > 1e-3) ? (48.0 / std) : 1.0;
  for (size_t i = 0; i < n; ++i) {
    double v = 128.0 + ((double)in[i] - mean) * inv;
    if (v < 0.0) v = 0.0;
    if (v > 255.0) v = 255.0;
    out[i] = (uint8_t)(v + 0.5);
  }
}

// L2-normalize a vector in-place. Returns false if norm is near zero.
static inline bool baldur_face_l2_normalize(float *vec, size_t dim)
{
  if (!vec || dim == 0) return false;
  double sq = 0.0;
  for (size_t i = 0; i < dim; ++i) sq += (double)vec[i] * (double)vec[i];
  if (sq < 1e-12) return false;
  const float inv = (float)(1.0 / sqrt(sq));
  for (size_t i = 0; i < dim; ++i) vec[i] *= inv;
  return true;
}

// Extract 1088-dim L2-normalized descriptor from a 64x64 grayscale aligned face patch + optional 16 geometric ratios.
static inline bool baldur_face_extract_descriptor(const uint8_t patch[kBaldurFacePatchSize * kBaldurFacePatchSize],
                                                  const float *geom16,
                                                  float out[kBaldurFaceEmbedDim])
{
  if (!patch || !out) return false;
  memset(out, 0, sizeof(float) * kBaldurFaceEmbedDim);

  uint8_t norm[kBaldurFacePatchSize * kBaldurFacePatchSize];
  baldur_face_normalize_patch(patch, norm, sizeof(norm));

  uint8_t lut[256];
  baldur_face_build_lbp_lut(lut);

  const int W = kBaldurFacePatchSize;
  const int H = kBaldurFacePatchSize;
  const int cellStride = kBaldurFaceLbpBins + kBaldurFaceHogBins;

  for (int y = 1; y < H - 1; ++y) {
    const int cy = y / kBaldurFaceCellSize;
    for (int x = 1; x < W - 1; ++x) {
      const int cx = x / kBaldurFaceCellSize;
      const int cellIdx = cy * kBaldurFaceGrid + cx;
      float *cell = out + cellIdx * cellStride;

      const uint8_t c = norm[y * W + x];
      unsigned code = 0;
      if (norm[(y - 1) * W + (x - 1)] >= c) code |= 1u << 7;
      if (norm[(y - 1) * W + x] >= c)       code |= 1u << 6;
      if (norm[(y - 1) * W + (x + 1)] >= c) code |= 1u << 5;
      if (norm[y * W + (x + 1)] >= c)       code |= 1u << 4;
      if (norm[(y + 1) * W + (x + 1)] >= c) code |= 1u << 3;
      if (norm[(y + 1) * W + x] >= c)       code |= 1u << 2;
      if (norm[(y + 1) * W + (x - 1)] >= c) code |= 1u << 1;
      if (norm[y * W + (x - 1)] >= c)       code |= 1u << 0;
      cell[lut[code]] += 1.0f;

      const float gx = (float)norm[y * W + (x + 1)] - (float)norm[y * W + (x - 1)];
      const float gy = (float)norm[(y + 1) * W + x] - (float)norm[(y - 1) * W + x];
      const float mag = sqrtf(gx * gx + gy * gy);
      if (mag > 1e-3f) {
        float ang = atan2f(gy, gx);
        if (ang < 0.0f) ang += 3.14159265f;
        int bin = (int)(ang / 3.14159265f * (float)kBaldurFaceHogBins);
        if (bin < 0) bin = 0;
        if (bin >= kBaldurFaceHogBins) bin = kBaldurFaceHogBins - 1;
        cell[kBaldurFaceLbpBins + bin] += mag;
      }
    }
  }

  // Normalize LBP and HOG sub-blocks per cell so neither modality dominates.
  for (int i = 0; i < kBaldurFaceGrid * kBaldurFaceGrid; ++i) {
    float *cell = out + i * cellStride;
    baldur_face_l2_normalize(cell, kBaldurFaceLbpBins);
    baldur_face_l2_normalize(cell + kBaldurFaceLbpBins, kBaldurFaceHogBins);
    for (int k = 0; k < kBaldurFaceHogBins; ++k) cell[kBaldurFaceLbpBins + k] *= 0.85f;
  }

  // Append geometric landmark ratios (weighted modestly alongside texture).
  float *geomOut = out + (kBaldurFaceGrid * kBaldurFaceGrid) * cellStride;
  if (geom16) {
    memcpy(geomOut, geom16, sizeof(float) * kBaldurFaceGeomDims);
    if (baldur_face_l2_normalize(geomOut, kBaldurFaceGeomDims)) {
      for (int k = 0; k < kBaldurFaceGeomDims; ++k) geomOut[k] *= 1.25f;
    }
  }

  return baldur_face_l2_normalize(out, kBaldurFaceEmbedDim);
}

// Cosine similarity between two L2-normalized descriptors (clamped to [-1, 1]).
static inline float baldur_face_cosine(const float *a, const float *b, size_t dim)
{
  if (!a || !b || dim == 0) return -1.0f;
  double dot = 0.0;
  for (size_t i = 0; i < dim; ++i) dot += (double)a[i] * (double)b[i];
  if (dot > 1.0) dot = 1.0;
  if (dot < -1.0) dot = -1.0;
  return (float)dot;
}

// Compute best cosine similarity across N stored templates.
static inline float baldur_face_best_score(const float *probe, const float *templates, size_t count, size_t dim)
{
  if (!probe || !templates || count == 0 || dim == 0) return -1.0f;
  float best = -1.0f;
  for (size_t i = 0; i < count; ++i) {
    const float s = baldur_face_cosine(probe, templates + i * dim, dim);
    if (s > best) best = s;
  }
  return best;
}

// Mean absolute pixel difference between two 64x64 patches (used to detect bit-identical static replay).
static inline float baldur_face_patch_mad(const uint8_t *a, const uint8_t *b, size_t n)
{
  if (!a || !b || n == 0) return 0.0f;
  uint64_t sum = 0;
  for (size_t i = 0; i < n; ++i) {
    int d = (int)a[i] - (int)b[i];
    sum += (uint64_t)(d < 0 ? -d : d);
  }
  return (float)((double)sum / (double)n);
}

#ifdef __cplusplus
}
#endif
