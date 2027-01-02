// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for baldur_face_score.h (LBP LUT, normalization, descriptor discrimination, cosine scoring).
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/baldur_face_score.h"

static int gFailures = 0;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); ++gFailures; } } while (0)

static void synthFace(uint8_t out[kBaldurFacePatchSize * kBaldurFacePatchSize],
                      int eyeY, int eyeDx, int mouthY, float scale, int bias)
{
  for (int y = 0; y < kBaldurFacePatchSize; ++y) {
    for (int x = 0; x < kBaldurFacePatchSize; ++x) {
      int v = 135;
      int dxL = x - (32 - eyeDx), dyL = y - eyeY;
      int dxR = x - (32 + eyeDx), dyR = y - eyeY;
      if (dxL * dxL + dyL * dyL < 22) v -= 75;
      if (dxR * dxR + dyR * dyR < 22) v -= 75;
      if (abs(x - 32) < 3 && y >= eyeY + 4 && y <= mouthY - 5) v += 24;
      if (abs(x - 32) < 11 && abs(y - mouthY) < 3) v -= 55;
      v = (int)(v * scale) + bias;
      if (v < 0) v = 0;
      if (v > 255) v = 255;
      out[y * kBaldurFacePatchSize + x] = (uint8_t)v;
    }
  }
}

int main(void)
{
  // 1. Uniform LBP LUT must map exactly 58 uniform codes to 0..57 and the rest to 58.
  uint8_t lut[256];
  baldur_face_build_lbp_lut(lut);
  int uniformCount = 0, nonUniformCount = 0;
  for (int i = 0; i < 256; ++i) {
    if (lut[i] < 58) ++uniformCount;
    else if (lut[i] == 58) ++nonUniformCount;
  }
  CHECK(uniformCount == 58 && nonUniformCount == 198);

  // 2. Same synthetic face under different lighting (brightness/contrast shift) should score very high.
  uint8_t faceA1[kBaldurFacePatchSize * kBaldurFacePatchSize];
  uint8_t faceA2[kBaldurFacePatchSize * kBaldurFacePatchSize];
  uint8_t faceB[kBaldurFacePatchSize * kBaldurFacePatchSize];
  synthFace(faceA1, 22, 12, 46, 1.0f, 0);
  synthFace(faceA2, 22, 12, 46, 0.75f, 32);
  synthFace(faceB, 17, 16, 52, 1.0f, 0);

  const float geomA[kBaldurFaceGeomDims] = {1.0f, 0.62f, 1.15f, 0.85f, 0.50f, 0.50f, 0.30f, 0.25f,
                                            0.40f, 0.41f, 0.70f, 0.72f, 0.20f, 0.22f, 0.90f, 0.88f};
  const float geomB[kBaldurFaceGeomDims] = {1.0f, 0.42f, 1.45f, 0.62f, 0.50f, 0.50f, 0.48f, 0.16f,
                                            0.28f, 0.55f, 0.52f, 0.88f, 0.35f, 0.12f, 0.60f, 0.95f};

  float embA1[kBaldurFaceEmbedDim], embA2[kBaldurFaceEmbedDim], embB[kBaldurFaceEmbedDim];
  CHECK(baldur_face_extract_descriptor(faceA1, geomA, embA1));
  CHECK(baldur_face_extract_descriptor(faceA2, geomA, embA2));
  CHECK(baldur_face_extract_descriptor(faceB, geomB, embB));

  const float selfScore = baldur_face_cosine(embA1, embA1, kBaldurFaceEmbedDim);
  const float lightingScore = baldur_face_cosine(embA1, embA2, kBaldurFaceEmbedDim);
  const float imposterScore = baldur_face_cosine(embA1, embB, kBaldurFaceEmbedDim);
  CHECK(fabsf(selfScore - 1.0f) < 1e-4f);
  CHECK(lightingScore > 0.95f);
  CHECK(imposterScore < lightingScore - 0.15f);

  // 3. Multi-template best score selection.
  float templates[2 * kBaldurFaceEmbedDim];
  memcpy(templates, embB, sizeof(embB));
  memcpy(templates + kBaldurFaceEmbedDim, embA2, sizeof(embA2));
  const float best = baldur_face_best_score(embA1, templates, 2, kBaldurFaceEmbedDim);
  CHECK(fabsf(best - lightingScore) < 1e-5f);

  // 4. Patch MAD sanity.
  CHECK(baldur_face_patch_mad(faceA1, faceA1, sizeof(faceA1)) == 0.0f);
  CHECK(baldur_face_patch_mad(faceA1, faceA2, sizeof(faceA1)) > 5.0f);

  printf("test_face_score: %s (lighting=%.4f imposter=%.4f)\n",
         gFailures ? "FAILED" : "all passed", lightingScore, imposterScore);
  return gFailures ? 1 : 0;
}
