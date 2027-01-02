// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Vision face detection + eye-aligned 64x64 grayscale patch & geometric descriptor extractor.
#import "baldur_face_embed.h"
#import <ImageIO/ImageIO.h>
#import <Vision/Vision.h>
#include <math.h>
#include <string.h>

static CGPoint regionCentroid(VNFaceLandmarkRegion2D *region, CGRect bbox, CGFloat imgW, CGFloat imgH, BOOL *ok)
{
  if (!region || region.pointCount == 0) {
    if (ok) *ok = NO;
    return CGPointZero;
  }
  const CGPoint *pts = region.normalizedPoints;
  double sx = 0.0, sy = 0.0;
  for (NSUInteger i = 0; i < region.pointCount; ++i) {
    sx += pts[i].x;
    sy += pts[i].y;
  }
  const double nx = sx / (double)region.pointCount;
  const double ny = sy / (double)region.pointCount;
  if (ok) *ok = YES;
  return CGPointMake((bbox.origin.x + nx * bbox.size.width) * imgW,
                     (bbox.origin.y + ny * bbox.size.height) * imgH);
}

static CGFloat pointDist(CGPoint a, CGPoint b)
{
  return hypot(a.x - b.x, a.y - b.y);
}

// Render CGImage with the matched EXIF orientation upright, then crop & rotate around the eye midpoint into 64x64 gray.
static BOOL renderAlignedPatch(CGImageRef src, uint32_t orient, CGRect bbox, CGPoint leftEye, CGPoint rightEye,
                               BOOL haveEyes, uint8_t outPatch[kBaldurFacePatchSize * kBaldurFacePatchSize])
{
  const size_t srcW = CGImageGetWidth(src);
  const size_t srcH = CGImageGetHeight(src);
  if (srcW == 0 || srcH == 0) return NO;

  // Compute upright dimensions for 90/270 degree orientations (6 = Right, 8 = Left).
  const BOOL swapped = (orient == kCGImagePropertyOrientationRight || orient == kCGImagePropertyOrientationLeft);
  const CGFloat upW = swapped ? (CGFloat)srcH : (CGFloat)srcW;
  const CGFloat upH = swapped ? (CGFloat)srcW : (CGFloat)srcH;

  // Face center & scale in upright pixel coordinates (origin bottom-left, matching Vision).
  CGFloat cx = (bbox.origin.x + bbox.size.width * 0.5) * upW;
  CGFloat cy = (bbox.origin.y + bbox.size.height * 0.5) * upH;
  CGFloat boxSize = fmax(bbox.size.width * upW, bbox.size.height * upH) * 1.15;
  CGFloat rollRad = 0.0;

  if (haveEyes) {
    const CGFloat eyeDist = pointDist(leftEye, rightEye);
    if (eyeDist > 6.0) {
      rollRad = atan2(rightEye.y - leftEye.y, rightEye.x - leftEye.x);
      cx = 0.5 * (leftEye.x + rightEye.x);
      cy = 0.5 * (leftEye.y + rightEye.y) - eyeDist * 0.22;
      boxSize = fmax(boxSize, eyeDist * 2.55);
    }
  }
  if (boxSize < 16.0) return NO;

  CGColorSpaceRef grayCs = CGColorSpaceCreateDeviceGray();
  if (!grayCs) return NO;
  memset(outPatch, 0, kBaldurFacePatchSize * kBaldurFacePatchSize);
  CGContextRef ctx = CGBitmapContextCreate(outPatch, kBaldurFacePatchSize, kBaldurFacePatchSize,
                                           8, kBaldurFacePatchSize, grayCs, kCGImageAlphaNone);
  CGColorSpaceRelease(grayCs);
  if (!ctx) return NO;

  CGContextSetInterpolationQuality(ctx, kCGInterpolationMedium);
  const CGFloat scale = (CGFloat)kBaldurFacePatchSize / boxSize;

  // Map upright (cx, cy) to patch center (32, 32), undo eye roll, scale, then apply EXIF orientation transform.
  CGContextTranslateCTM(ctx, kBaldurFacePatchSize * 0.5, kBaldurFacePatchSize * 0.5);
  CGContextRotateCTM(ctx, -rollRad);
  CGContextScaleCTM(ctx, scale, scale);
  CGContextTranslateCTM(ctx, -cx, -cy);

  if (orient == kCGImagePropertyOrientationDown) {
    CGContextTranslateCTM(ctx, upW, upH);
    CGContextRotateCTM(ctx, M_PI);
  } else if (orient == kCGImagePropertyOrientationRight) {
    CGContextTranslateCTM(ctx, 0.0, upH);
    CGContextRotateCTM(ctx, -M_PI_2);
  } else if (orient == kCGImagePropertyOrientationLeft) {
    CGContextTranslateCTM(ctx, upW, 0.0);
    CGContextRotateCTM(ctx, M_PI_2);
  }

  CGContextDrawImage(ctx, CGRectMake(0.0, 0.0, (CGFloat)srcW, (CGFloat)srcH), src);
  CGContextRelease(ctx);
  return YES;
}

BOOL baldurFaceExtractFromImage(CGImageRef image, uint32_t preferredOrientation, BaldurFaceSample *outSample)
{
  if (!image || !outSample) return NO;

  // Try preferred orientation first, then the remaining 3 cardinal orientations (supports all 4 tablet rotations).
  uint32_t candidates[4] = {
    preferredOrientation == kCGImagePropertyOrientationDown ? kCGImagePropertyOrientationDown : kCGImagePropertyOrientationUp,
    preferredOrientation == kCGImagePropertyOrientationDown ? kCGImagePropertyOrientationUp : kCGImagePropertyOrientationDown,
    kCGImagePropertyOrientationRight,
    kCGImagePropertyOrientationLeft
  };

  for (int c = 0; c < 4; ++c) {
    @autoreleasepool {
      const uint32_t orient = candidates[c];
      VNDetectFaceLandmarksRequest *req = [[VNDetectFaceLandmarksRequest alloc] init];
      VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image
                                                                          orientation:(CGImagePropertyOrientation)orient
                                                                              options:@{}];
      NSError *err = nil;
      if (![handler performRequests:@[req] error:&err] || err) continue;

      VNFaceObservation *bestFace = nil;
      CGFloat bestArea = 0.0;
      for (VNFaceObservation *obs in req.results) {
        const CGFloat area = obs.boundingBox.size.width * obs.boundingBox.size.height;
        if (obs.boundingBox.size.width >= 0.08 && area > bestArea) {
          bestArea = area;
          bestFace = obs;
        }
      }
      if (!bestFace) continue;

      // Reject extreme side profiles where 2D matching is unreliable.
      if (bestFace.yaw && fabs(bestFace.yaw.doubleValue) > 0.65) continue;

      const BOOL swapped = (orient == kCGImagePropertyOrientationRight || orient == kCGImagePropertyOrientationLeft);
      const CGFloat upW = swapped ? (CGFloat)CGImageGetHeight(image) : (CGFloat)CGImageGetWidth(image);
      const CGFloat upH = swapped ? (CGFloat)CGImageGetWidth(image) : (CGFloat)CGImageGetHeight(image);
      const CGRect bbox = bestFace.boundingBox;

      BOOL hasL = NO, hasR = NO, hasNose = NO, hasLips = NO, hasLBrow = NO, hasRBrow = NO;
      VNFaceLandmarks2D *lm = bestFace.landmarks;
      CGPoint lEye = regionCentroid(lm.leftEye, bbox, upW, upH, &hasL);
      CGPoint rEye = regionCentroid(lm.rightEye, bbox, upW, upH, &hasR);
      CGPoint nose = regionCentroid(lm.nose, bbox, upW, upH, &hasNose);
      CGPoint lips = regionCentroid(lm.outerLips, bbox, upW, upH, &hasLips);
      CGPoint lBrow = regionCentroid(lm.leftEyebrow, bbox, upW, upH, &hasLBrow);
      CGPoint rBrow = regionCentroid(lm.rightEyebrow, bbox, upW, upH, &hasRBrow);

      memset(outSample, 0, sizeof(*outSample));
      if (!renderAlignedPatch(image, orient, bbox, lEye, rEye, (hasL && hasR), outSample->patch)) continue;

      float geom[kBaldurFaceGeomDims];
      memset(geom, 0, sizeof(geom));
      if (hasL && hasR) {
        const CGFloat iod = fmax(pointDist(lEye, rEye), 1.0);
        const CGPoint midEye = CGPointMake(0.5 * (lEye.x + rEye.x), 0.5 * (lEye.y + rEye.y));
        geom[0] = (float)(bbox.size.width * upW / iod);
        geom[1] = (float)(bbox.size.height * upH / iod);
        if (hasNose) {
          geom[2] = (float)(pointDist(midEye, nose) / iod);
          geom[3] = (float)(pointDist(lEye, nose) / iod);
          geom[4] = (float)(pointDist(rEye, nose) / iod);
        }
        if (hasLips) {
          geom[5] = (float)(pointDist(midEye, lips) / iod);
          geom[6] = (float)(pointDist(lEye, lips) / iod);
          geom[7] = (float)(pointDist(rEye, lips) / iod);
          if (hasNose) geom[8] = (float)(pointDist(nose, lips) / iod);
        }
        if (hasLBrow && hasRBrow) {
          geom[9] = (float)(pointDist(lEye, lBrow) / iod);
          geom[10] = (float)(pointDist(rEye, rBrow) / iod);
          geom[11] = (float)(pointDist(lBrow, rBrow) / iod);
        }
        if (lm.outerLips.pointCount >= 4) {
          const CGPoint *lp = lm.outerLips.normalizedPoints;
          CGFloat minX = 1.0, maxX = 0.0, minY = 1.0, maxY = 0.0;
          for (NSUInteger i = 0; i < lm.outerLips.pointCount; ++i) {
            if (lp[i].x < minX) minX = lp[i].x;
            if (lp[i].x > maxX) maxX = lp[i].x;
            if (lp[i].y < minY) minY = lp[i].y;
            if (lp[i].y > maxY) maxY = lp[i].y;
          }
          geom[12] = (float)((maxX - minX) * bbox.size.width * upW / iod);
          geom[13] = (float)((maxY - minY) * bbox.size.height * upH / iod);
        }
        if (lm.nose.pointCount >= 3) {
          const CGPoint *np = lm.nose.normalizedPoints;
          CGFloat minX = 1.0, maxX = 0.0, minY = 1.0, maxY = 0.0;
          for (NSUInteger i = 0; i < lm.nose.pointCount; ++i) {
            if (np[i].x < minX) minX = np[i].x;
            if (np[i].x > maxX) maxX = np[i].x;
            if (np[i].y < minY) minY = np[i].y;
            if (np[i].y > maxY) maxY = np[i].y;
          }
          geom[14] = (float)((maxX - minX) * bbox.size.width * upW / iod);
          geom[15] = (float)((maxY - minY) * bbox.size.height * upH / iod);
        }
      }

      if (!baldur_face_extract_descriptor(outSample->patch, geom, outSample->embedding)) continue;
      outSample->faceWidthRatio = (float)bbox.size.width;
      outSample->matchedOrientation = orient;
      return YES;
    }
  }
  return NO;
}
