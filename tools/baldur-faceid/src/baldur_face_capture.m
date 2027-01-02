// SPDX-License-Identifier: BSD-2-Clause-Patent
// Front-camera (GC08A8) RAW10 capture & fast 2x2 Bayer debayer into CGImageRef.
#import "baldur_face_capture.h"
#import <IOKit/IOKitLib.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../../xnu-kit/drivers/soc/camera/Sm8750CameraABI.h"

_Static_assert(sizeof(Sm8750CameraLiveFrame) == 72, "Sm8750CameraLiveFrame ABI mismatch");
_Static_assert(sizeof(Sm8750CameraLiveStartArgs) == 8, "Sm8750CameraLiveStartArgs ABI mismatch");
_Static_assert(sizeof(Sm8750CameraLiveReleaseArgs) == 16, "Sm8750CameraLiveReleaseArgs ABI mismatch");

static inline uint16_t raw10Pixel(const uint8_t *row, uint32_t x)
{
  const uint32_t g = (x >> 2) * 5u;
  const uint32_t lane = x & 3u;
  return (uint16_t)(((uint16_t)row[g + lane] << 2) | ((row[g + 4u] >> (lane * 2u)) & 3u));
}

static inline uint8_t gammaSrgb8(float v)
{
  if (v <= 0.0f) return 0;
  if (v >= 1.0f) return 255;
  const float s = (v <= 0.0031308f) ? (12.92f * v) : (1.055f * powf(v, 1.0f / 2.4f) - 0.055f);
  int iv = (int)(s * 255.0f + 0.5f);
  return (uint8_t)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
}

// Fast 2x2 binned MIPI RAW10 -> 8-bit RGB with black-level subtraction, gray-world AWB, and sRGB gamma.
static CGImageRef debayerRaw10ToCGImage(const uint8_t *raw, uint32_t w, uint32_t h,
                                        uint32_t stride, uint32_t bayer, uint32_t black)
{
  if (!raw || w < 4 || h < 2 || (w & 3u) || (h & 1u) || bayer >= 4 || black >= 1023) return NULL;
  const uint32_t outW = w / 2u;
  const uint32_t outH = h / 2u;
  const size_t pixels = (size_t)outW * (size_t)outH;

  float *lin = (float *)malloc(pixels * 3u * sizeof(float));
  uint8_t *rgb = (uint8_t *)malloc(pixels * 3u);
  if (!lin || !rgb) {
    free(lin);
    free(rgb);
    return NULL;
  }

  const float invRange = 1.0f / (float)(1023u - black);
  double sumR = 0.0, sumG = 0.0, sumB = 0.0;

  for (uint32_t y = 0; y < outH; ++y) {
    const uint8_t *r0 = raw + (size_t)(y * 2u) * stride;
    const uint8_t *r1 = raw + (size_t)(y * 2u + 1u) * stride;
    for (uint32_t x = 0; x < outW; ++x) {
      const uint32_t x0 = x * 2u;
      const float p00 = fmaxf(0.0f, (float)((int)raw10Pixel(r0, x0) - (int)black)) * invRange;
      const float p01 = fmaxf(0.0f, (float)((int)raw10Pixel(r0, x0 + 1u) - (int)black)) * invRange;
      const float p10 = fmaxf(0.0f, (float)((int)raw10Pixel(r1, x0) - (int)black)) * invRange;
      const float p11 = fmaxf(0.0f, (float)((int)raw10Pixel(r1, x0 + 1u) - (int)black)) * invRange;

      float r = 0.0f, g = 0.0f, b = 0.0f;
      switch (bayer) {
        case kSm8750CameraRGGB: r = p00; g = 0.5f * (p01 + p10); b = p11; break;
        case kSm8750CameraGRBG: r = p01; g = 0.5f * (p00 + p11); b = p10; break;
        case kSm8750CameraGBRG: r = p10; g = 0.5f * (p00 + p11); b = p01; break;
        default:                r = p11; g = 0.5f * (p01 + p10); b = p00; break;
      }

      const size_t idx = ((size_t)y * outW + x) * 3u;
      lin[idx + 0u] = r;
      lin[idx + 1u] = g;
      lin[idx + 2u] = b;
      sumR += r;
      sumG += g;
      sumB += b;
    }
  }

  // Mild gray-world AWB + auto-gain so dim indoor faces remain detectable by Vision.
  const double meanG = fmax(sumG / (double)pixels, 1e-4);
  const float gainR = (float)fmin(2.2, fmax(0.6, meanG / fmax(sumR / (double)pixels, 1e-4)));
  const float gainB = (float)fmin(2.2, fmax(0.6, meanG / fmax(sumB / (double)pixels, 1e-4)));
  const float exposureBoost = (meanG < 0.14) ? (float)fmin(2.8, 0.18 / meanG) : 1.0f;

  for (size_t i = 0; i < pixels; ++i) {
    const size_t idx = i * 3u;
    rgb[idx + 0u] = gammaSrgb8(lin[idx + 0u] * gainR * exposureBoost);
    rgb[idx + 1u] = gammaSrgb8(lin[idx + 1u] * exposureBoost);
    rgb[idx + 2u] = gammaSrgb8(lin[idx + 2u] * gainB * exposureBoost);
  }
  free(lin);

  CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, rgb, pixels * 3u,
      ^(void *info, const void *data, size_t size) {
        (void)info; (void)size;
        free((void *)data);
      });
  if (!provider) {
    free(rgb);
    return NULL;
  }
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGImageRef img = CGImageCreate(outW, outH, 8, 24, (size_t)outW * 3u, cs,
                                 kCGBitmapByteOrderDefault | kCGImageAlphaNone,
                                 provider, NULL, false, kCGRenderingIntentDefault);
  CGColorSpaceRelease(cs);
  CGDataProviderRelease(provider);
  return img;
}

@implementation BaldurFrontCamera {
  io_connect_t _conn;
  mach_vm_address_t _ring;
  mach_vm_size_t _ringLen;
  BOOL _started;
  kern_return_t _lastError;
}

@synthesize lastError = _lastError;

+ (BOOL)serviceAvailable {
  io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Camera"));
  if (!svc) return NO;
  IOObjectRelease(svc);
  return YES;
}

+ (uint32_t)preferredOrientation {
  // CGImagePropertyOrientation: 1 = Up, 3 = Down (180 deg).
  uint32_t orient = 1u;
  io_service_t sensors = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Sensors"));
  if (!sensors) return orient;
  CFTypeRef edge = IORegistryEntryCreateCFProperty(sensors, CFSTR("sm8750-sensors-edge"), kCFAllocatorDefault, 0);
  IOObjectRelease(sensors);
  if (edge) {
    if (CFEqual(edge, CFSTR("left"))) orient = 3u;
    CFRelease(edge);
  }
  return orient;
}

- (BOOL)openAndStart {
  io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Sm8750Camera"));
  if (!svc) {
    _lastError = kIOReturnNotFound;
    return NO;
  }
  _lastError = IOServiceOpen(svc, mach_task_self(), 0, &_conn);
  IOObjectRelease(svc);
  if (_lastError != KERN_SUCCESS) return NO;

  Sm8750CameraLiveStartArgs args = {kSm8750CameraLiveVersion, kSm8750CameraFront};
  _lastError = IOConnectCallStructMethod(_conn, kSm8750CameraLiveStart, &args, sizeof(args), NULL, NULL);
  if (_lastError != KERN_SUCCESS) {
    [self close];
    return NO;
  }
  _started = YES;
  _lastError = IOConnectMapMemory64(_conn, kSm8750CameraMemoryRing, mach_task_self(),
                                    &_ring, &_ringLen, kIOMapAnywhere | kIOMapReadOnly);
  if (_lastError != KERN_SUCCESS) {
    [self close];
    return NO;
  }
  return YES;
}

- (CGImageRef)captureFrameWithSkip:(NSUInteger)skipFrames {
  if (!_started || !_ring) {
    _lastError = kIOReturnNotOpen;
    return NULL;
  }

  for (NSUInteger i = 0; i <= skipFrames; ++i) {
    Sm8750CameraLiveFrame f;
    memset(&f, 0, sizeof(f));
    size_t outSize = sizeof(f);
    _lastError = IOConnectCallStructMethod(_conn, kSm8750CameraLiveWait, NULL, 0, &f, &outSize);
    if (_lastError != KERN_SUCCESS) return NULL;

    CGImageRef result = NULL;
    const BOOL isTarget = (i == skipFrames);
    const uint64_t offset = (uint64_t)f.slot * kSm8750CameraSlotBytes;
    const BOOL valid = (outSize == sizeof(f) && f.version == kSm8750CameraLiveVersion &&
                        f.slot < kSm8750CameraSlots && f.width >= 4 && f.height >= 2 &&
                        !(f.width % 4u) && !(f.height % 2u) && f.bayer < 4 && f.black < 1023 &&
                        f.stride >= (uint64_t)(f.width / 4u) * 5u &&
                        (uint64_t)f.stride * f.height <= f.bytes &&
                        f.bytes <= kSm8750CameraSlotBytes &&
                        offset <= _ringLen && f.bytes <= _ringLen - offset);

    if (isTarget) {
      if (valid) {
        result = debayerRaw10ToCGImage((const uint8_t *)(uintptr_t)(_ring + offset),
                                       f.width, f.height, f.stride, f.bayer, f.black);
        if (!result) _lastError = kIOReturnNoMemory;
      } else {
        _lastError = kIOReturnBadArgument;
      }
    }

    Sm8750CameraLiveReleaseArgs rel = {kSm8750CameraLiveVersion, f.slot, f.sequence};
    kern_return_t rc = IOConnectCallStructMethod(_conn, kSm8750CameraLiveRelease, &rel, sizeof(rel), NULL, NULL);
    if (rc != KERN_SUCCESS) {
      if (result) CGImageRelease(result);
      _lastError = rc;
      return NULL;
    }
    if (isTarget) return result;
  }
  return NULL;
}

- (void)close {
  if (_started && _conn) {
    Sm8750CameraLiveStatus st;
    memset(&st, 0, sizeof(st));
    size_t sz = sizeof(st);
    IOConnectCallStructMethod(_conn, kSm8750CameraLiveStop, NULL, 0, &st, &sz);
    _started = NO;
  }
  if (_ring && _conn) {
    IOConnectUnmapMemory64(_conn, kSm8750CameraMemoryRing, mach_task_self(), _ring);
    _ring = 0;
  }
  if (_conn) {
    IOServiceClose(_conn);
    _conn = 0;
  }
}

- (void)dealloc {
  [self close];
}

@end
