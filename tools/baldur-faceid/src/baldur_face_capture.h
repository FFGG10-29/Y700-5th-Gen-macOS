// SPDX-License-Identifier: BSD-2-Clause-Patent
// Front-camera (GC08A8) RAW10 capture client over Sm8750CameraUserClient ABI v2.
#pragma once

#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

@interface BaldurFrontCamera : NSObject
@property (nonatomic, readonly) kern_return_t lastError;
+ (BOOL)serviceAvailable;
- (BOOL)openAndStart;
// Captures one 2x2-binned RGB CGImageRef (caller owns via CFRelease). Returns NULL on timeout/error.
- (CGImageRef)captureFrameWithSkip:(NSUInteger)skipFrames;
// Returns preferred CGImagePropertyOrientation from Sm8750Sensors (kCGImagePropertyOrientationUp or Down).
+ (uint32_t)preferredOrientation;
- (void)close;
@end
