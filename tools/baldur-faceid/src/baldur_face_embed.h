// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Vision face landmark detection + eye-aligned 64x64 patch & descriptor extraction.
#pragma once

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include "baldur_face_score.h"

typedef struct {
  float embedding[kBaldurFaceEmbedDim];
  uint8_t patch[kBaldurFacePatchSize * kBaldurFacePatchSize];
  float faceWidthRatio;
  uint32_t matchedOrientation;
} BaldurFaceSample;

// Detects the largest frontal face across preferred and fallback orientations (all 4 rotations)
// using macOS Vision, aligns it by the eye line, and extracts a normalized 1088-dim descriptor.
BOOL baldurFaceExtractFromImage(CGImageRef image, uint32_t preferredOrientation, BaldurFaceSample *outSample);
