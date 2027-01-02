// SPDX-License-Identifier: BSD-2-Clause-Patent
// baldur-faceid: Front-camera (GC08A8) 2D face convenience unlock CLI & root socket daemon.
// Subcommands: enroll, verify, status, delete, daemon
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#import "baldur_face_capture.h"
#import "baldur_face_embed.h"

static NSString *const kStoreDir = @"/Library/Application Support/BaldurFaceID";
static NSString *const kConfigPath = @"/etc/baldur_faceid.conf";
static const char *kSocketPath = "/var/run/baldur-faceid.sock";

typedef struct {
  float threshold;
  int timeoutMs;
  int warmupFrames;
  int maxSamples;
  BOOL requireFrameDiff;
  BOOL lockscreenEnabled;
} FaceConfig;

static uint64_t nowMs(void)
{
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (uint64_t)tv.tv_sec * 1000ull + (uint64_t)(tv.tv_usec / 1000);
}

static BOOL validUsername(NSString *user)
{
  if (!user || user.length == 0 || user.length > 64) return NO;
  NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
      @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-"];
  return [[user stringByTrimmingCharactersInSet:allowed] length] == 0 && ![user hasPrefix:@"."];
}

static NSString *defaultTargetUser(void)
{
  const char *sudoUser = getenv("SUDO_USER");
  if (sudoUser && sudoUser[0]) {
    NSString *u = [NSString stringWithUTF8String:sudoUser];
    if (validUsername(u)) return u;
  }
  struct passwd *pw = getpwuid(getuid());
  if (pw && pw->pw_name) return [NSString stringWithUTF8String:pw->pw_name];
  return @"root";
}

static FaceConfig loadConfig(void)
{
  FaceConfig cfg = {
    .threshold = 0.78f,
    .timeoutMs = 2500,
    .warmupFrames = 2,
    .maxSamples = 5,
    .requireFrameDiff = NO,
    .lockscreenEnabled = YES,
  };
  NSString *text = [NSString stringWithContentsOfFile:kConfigPath encoding:NSUTF8StringEncoding error:nil];
  if (!text) return cfg;
  for (NSString *rawLine in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
    NSString *line = [rawLine stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
    if (line.length == 0 || [line hasPrefix:@"#"]) continue;
    NSRange eq = [line rangeOfString:@"="];
    if (eq.location == NSNotFound) continue;
    NSString *key = [[line substringToIndex:eq.location] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
    NSString *val = [[line substringFromIndex:eq.location + 1] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
    if ([key isEqualToString:@"THRESHOLD"]) {
      float v = val.floatValue;
      if (v >= 0.50f && v <= 0.98f) cfg.threshold = v;
    } else if ([key isEqualToString:@"TIMEOUT_MS"]) {
      int v = val.intValue;
      if (v >= 500 && v <= 10000) cfg.timeoutMs = v;
    } else if ([key isEqualToString:@"WARMUP_FRAMES"]) {
      int v = val.intValue;
      if (v >= 0 && v <= 10) cfg.warmupFrames = v;
    } else if ([key isEqualToString:@"ENROLL_SAMPLES"]) {
      int v = val.intValue;
      if (v >= 1 && v <= 12) cfg.maxSamples = v;
    } else if ([key isEqualToString:@"REQUIRE_FRAME_DIFF"]) {
      cfg.requireFrameDiff = (val.intValue != 0);
    } else if ([key isEqualToString:@"LOCKSCREEN_ENABLE"]) {
      cfg.lockscreenEnabled = (val.intValue != 0);
    }
  }
  return cfg;
}

static NSString *templatePathForUser(NSString *user)
{
  return [kStoreDir stringByAppendingPathComponent:[NSString stringWithFormat:@"%@.json", user]];
}

static BOOL loadTemplates(NSString *user, float **outFlat, size_t *outCount)
{
  if (!validUsername(user) || !outFlat || !outCount) return NO;
  NSData *data = [NSData dataWithContentsOfFile:templatePathForUser(user)];
  if (!data) return NO;
  NSDictionary *obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
  if (![obj isKindOfClass:[NSDictionary class]]) return NO;
  if ([obj[@"version"] intValue] != 1 || [obj[@"dim"] intValue] != kBaldurFaceEmbedDim) return NO;
  NSArray *arr = obj[@"templates"];
  if (![arr isKindOfClass:[NSArray class]] || arr.count == 0) return NO;

  float *flat = (float *)calloc(arr.count * kBaldurFaceEmbedDim, sizeof(float));
  if (!flat) return NO;
  size_t validCount = 0;
  for (id item in arr) {
    if (![item isKindOfClass:[NSArray class]]) continue;
    NSArray *vec = (NSArray *)item;
    if (vec.count != kBaldurFaceEmbedDim) continue;
    float *dst = flat + validCount * kBaldurFaceEmbedDim;
    for (size_t k = 0; k < kBaldurFaceEmbedDim; ++k) dst[k] = [vec[k] floatValue];
    if (baldur_face_l2_normalize(dst, kBaldurFaceEmbedDim)) ++validCount;
  }
  if (validCount == 0) {
    free(flat);
    return NO;
  }
  *outFlat = flat;
  *outCount = validCount;
  return YES;
}

static BOOL saveTemplates(NSString *user, NSArray<NSArray<NSNumber *> *> *templates)
{
  if (!validUsername(user) || templates.count == 0) return NO;
  NSFileManager *fm = [NSFileManager defaultManager];
  NSError *err = nil;
  [fm createDirectoryAtPath:kStoreDir
      withIntermediateDirectories:YES
                       attributes:@{NSFilePosixPermissions: @(0700)}
                            error:&err];
  NSDictionary *payload = @{
    @"version": @(1),
    @"user": user,
    @"dim": @(kBaldurFaceEmbedDim),
    @"updatedAt": @((long long)time(NULL)),
    @"templates": templates,
  };
  NSData *json = [NSJSONSerialization dataWithJSONObject:payload options:0 error:&err];
  if (!json) return NO;
  NSString *path = templatePathForUser(user);
  if (![json writeToFile:path options:NSDataWritingAtomic error:&err]) return NO;
  chmod(path.fileSystemRepresentation, 0600);
  return YES;
}

static int cmdEnroll(NSString *user, int samples, const FaceConfig *cfg)
{
  if (!validUsername(user)) {
    fprintf(stderr, "baldur-faceid: invalid username\n");
    return 2;
  }
  if (geteuid() != 0) {
    fprintf(stderr, "baldur-faceid: enroll requires root (run with sudo)\n");
    return 2;
  }
  if (![BaldurFrontCamera serviceAvailable]) {
    fprintf(stderr, "baldur-faceid: Sm8750Camera service not found (boot with baldur-camera=1 / --with camera)\n");
    return 2;
  }

  BaldurFrontCamera *cam = [[BaldurFrontCamera alloc] init];
  if (![cam openAndStart]) {
    fprintf(stderr, "baldur-faceid: failed to start front camera (err=0x%x)\n", cam.lastError);
    return 2;
  }

  const uint32_t prefOrient = [BaldurFrontCamera preferredOrientation];
  NSMutableArray<NSArray<NSNumber *> *> *collected = [NSMutableArray arrayWithCapacity:(NSUInteger)samples];
  printf("baldur-faceid: enrolling %d samples for user '%s' (look at the front camera)...\n", samples, user.UTF8String);
  fflush(stdout);

  const uint64_t deadline = nowMs() + 20000ull;
  int attempt = 0;
  while ((int)collected.count < samples && nowMs() < deadline) {
    CGImageRef img = [cam captureFrameWithSkip:(attempt == 0 ? (NSUInteger)cfg->warmupFrames : 1u)];
    ++attempt;
    if (!img) {
      usleep(120000);
      continue;
    }
    BaldurFaceSample sample;
    BOOL ok = baldurFaceExtractFromImage(img, prefOrient, &sample);
    CGImageRelease(img);
    if (!ok) {
      usleep(100000);
      continue;
    }
    NSMutableArray<NSNumber *> *vec = [NSMutableArray arrayWithCapacity:kBaldurFaceEmbedDim];
    for (size_t k = 0; k < kBaldurFaceEmbedDim; ++k) [vec addObject:@(sample.embedding[k])];
    [collected addObject:vec];
    printf("  [%lu/%d] captured (faceWidth=%.0f%%, orient=%u)\n",
           (unsigned long)collected.count, samples, sample.faceWidthRatio * 100.0f, sample.matchedOrientation);
    fflush(stdout);
    usleep(220000);
  }
  [cam close];

  if ((int)collected.count < samples) {
    fprintf(stderr, "baldur-faceid: only captured %lu/%d faces before timeout\n", (unsigned long)collected.count, samples);
    return 1;
  }
  if (!saveTemplates(user, collected)) {
    fprintf(stderr, "baldur-faceid: failed to write template store\n");
    return 2;
  }
  printf("baldur-faceid: enrolled %lu samples for '%s' -> %s\n",
         (unsigned long)collected.count, user.UTF8String, templatePathForUser(user).UTF8String);
  return 0;
}

static BOOL peerDisconnected(int cancelFd)
{
  if (cancelFd < 0) return NO;
  struct pollfd pfd = {.fd = cancelFd, .events = POLLIN | POLLHUP | POLLERR, .revents = 0};
  if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR))) return YES;
  return NO;
}

static int verifyUser(NSString *user, const FaceConfig *cfg, float overrideThreshold, int overrideTimeoutMs,
                      BOOL quiet, int cancelFd, float *outBestScore)
{
  float *templates = NULL;
  size_t count = 0;
  if (!loadTemplates(user, &templates, &count)) {
    if (!quiet) fprintf(stderr, "baldur-faceid: no enrolled templates for '%s'\n", user.UTF8String);
    return 2;
  }
  if (![BaldurFrontCamera serviceAvailable]) {
    free(templates);
    if (!quiet) fprintf(stderr, "baldur-faceid: Sm8750Camera unavailable\n");
    return 2;
  }

  BaldurFrontCamera *cam = [[BaldurFrontCamera alloc] init];
  if (![cam openAndStart]) {
    free(templates);
    if (!quiet) fprintf(stderr, "baldur-faceid: camera open failed (0x%x)\n", cam.lastError);
    return 2;
  }

  const float thresh = (overrideThreshold > 0.0f) ? overrideThreshold : cfg->threshold;
  const int timeoutMs = (overrideTimeoutMs > 0) ? overrideTimeoutMs : cfg->timeoutMs;
  const uint32_t prefOrient = [BaldurFrontCamera preferredOrientation];
  const uint64_t deadline = nowMs() + (uint64_t)timeoutMs;

  float bestOverall = -1.0f;
  BOOL matched = NO;
  BOOL havePrevPatch = NO;
  uint8_t prevPatch[kBaldurFacePatchSize * kBaldurFacePatchSize];
  int frameIdx = 0;

  while (nowMs() < deadline) {
    if (peerDisconnected(cancelFd)) break;
    CGImageRef img = [cam captureFrameWithSkip:(frameIdx == 0 ? (NSUInteger)cfg->warmupFrames : 0u)];
    ++frameIdx;
    if (!img) {
      usleep(40000);
      continue;
    }
    BaldurFaceSample sample;
    BOOL ok = baldurFaceExtractFromImage(img, prefOrient, &sample);
    CGImageRelease(img);
    if (!ok) continue;

    const float score = baldur_face_best_score(sample.embedding, templates, count, kBaldurFaceEmbedDim);
    if (score > bestOverall) bestOverall = score;
    if (score >= thresh) {
      if (cfg->requireFrameDiff) {
        if (!havePrevPatch) {
          memcpy(prevPatch, sample.patch, sizeof(prevPatch));
          havePrevPatch = YES;
          continue;
        }
        const float mad = baldur_face_patch_mad(prevPatch, sample.patch, sizeof(prevPatch));
        if (mad < 0.25f) {
          memcpy(prevPatch, sample.patch, sizeof(prevPatch));
          continue;
        }
      }
      matched = YES;
      break;
    }
  }

  [cam close];
  free(templates);
  if (outBestScore) *outBestScore = bestOverall;
  if (!quiet) {
    printf("baldur-faceid: %s (user=%s best=%.3f threshold=%.3f frames=%d)\n",
           matched ? "MATCH" : "NO_MATCH", user.UTF8String, bestOverall, thresh, frameIdx);
  }
  return matched ? 0 : 1;
}

static volatile sig_atomic_t gDaemonStop = 0;
static void onSignal(int sig) { (void)sig; gDaemonStop = 1; }

static int cmdDaemon(void)
{
  if (geteuid() != 0) {
    fprintf(stderr, "baldur-faceid: daemon requires root\n");
    return 2;
  }
  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);
  signal(SIGPIPE, SIG_IGN);

  unlink(kSocketPath);
  int listenFd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (listenFd < 0) {
    perror("baldur-faceid: socket");
    return 2;
  }
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strlcpy(addr.sun_path, kSocketPath, sizeof(addr.sun_path));

  if (bind(listenFd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    perror("baldur-faceid: bind");
    close(listenFd);
    return 2;
  }
  chmod(kSocketPath, 0666);
  if (listen(listenFd, 4) != 0) {
    perror("baldur-faceid: listen");
    close(listenFd);
    unlink(kSocketPath);
    return 2;
  }

  while (!gDaemonStop) {
    struct pollfd pfd = {.fd = listenFd, .events = POLLIN, .revents = 0};
    int pr = poll(&pfd, 1, 500);
    if (pr <= 0) continue;

    int clientFd = accept(listenFd, NULL, NULL);
    if (clientFd < 0) continue;

    @autoreleasepool {
      FaceConfig cfg = loadConfig();
      uid_t peerUid = 0;
      gid_t peerGid = 0;
      if (getpeereid(clientFd, &peerUid, &peerGid) != 0) {
        (void)write(clientFd, "ERR_PEER\n", 9);
        close(clientFd);
        continue;
      }
      struct passwd *pw = getpwuid(peerUid);
      NSString *peerUser = (pw && pw->pw_name) ? [NSString stringWithUTF8String:pw->pw_name] : nil;

      char reqBuf[64];
      memset(reqBuf, 0, sizeof(reqBuf));
      struct timeval rtv = {.tv_sec = 1, .tv_usec = 0};
      setsockopt(clientFd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
      ssize_t n = read(clientFd, reqBuf, sizeof(reqBuf) - 1);
      if (n <= 0 || strncmp(reqBuf, "VERIFY", 6) != 0 || !peerUser) {
        (void)write(clientFd, "ERR_REQ\n", 8);
        close(clientFd);
        continue;
      }
      if (!cfg.lockscreenEnabled) {
        (void)write(clientFd, "DISABLED\n", 9);
        close(clientFd);
        continue;
      }
      float best = -1.0f;
      int rc = verifyUser(peerUser, &cfg, 0.0f, 0, YES, clientFd, &best);
      if (rc == 0) {
        (void)write(clientFd, "OK\n", 3);
      } else if (rc == 2) {
        (void)write(clientFd, "UNAVAILABLE\n", 12);
      } else {
        (void)write(clientFd, "FAIL\n", 5);
      }
    }
    close(clientFd);
  }

  close(listenFd);
  unlink(kSocketPath);
  return 0;
}

static int cmdStatus(NSString *user, const FaceConfig *cfg)
{
  const BOOL camReady = [BaldurFrontCamera serviceAvailable];
  float *templates = NULL;
  size_t count = 0;
  const BOOL enrolled = loadTemplates(user, &templates, &count);
  free(templates);
  printf("Sm8750Camera: %s\n", camReady ? "available" : "missing (boot with --with camera / baldur-camera=1)");
  printf("User '%s': %s (%zu templates)\n", user.UTF8String, enrolled ? "enrolled" : "not enrolled", count);
  printf("Config (%s): threshold=%.2f timeout=%dms warmup=%d lockscreen=%s\n",
         kConfigPath.UTF8String, cfg->threshold, cfg->timeoutMs, cfg->warmupFrames,
         cfg->lockscreenEnabled ? "on" : "off");
  printf("Daemon socket: %s (%s)\n", kSocketPath, access(kSocketPath, F_OK) == 0 ? "listening" : "not running");
  return (camReady && enrolled) ? 0 : 1;
}

static int cmdDelete(NSString *user)
{
  if (!validUsername(user)) return 2;
  NSString *path = templatePathForUser(user);
  if (unlink(path.fileSystemRepresentation) != 0 && errno != ENOENT) {
    perror("baldur-faceid: delete");
    return 2;
  }
  printf("baldur-faceid: removed templates for '%s'\n", user.UTF8String);
  return 0;
}

static void printUsage(void)
{
  fprintf(stderr,
          "Usage:\n"
          "  sudo baldur-faceid enroll [--user <name>] [--samples <N>]\n"
          "  sudo baldur-faceid verify [--user <name>] [--timeout <ms>] [--threshold <0.5..0.98>] [--quiet]\n"
          "  baldur-faceid status [--user <name>]\n"
          "  sudo baldur-faceid delete [--user <name>]\n"
          "  sudo baldur-faceid daemon\n");
}

int main(int argc, const char *argv[])
{
  @autoreleasepool {
    if (argc < 2) {
      printUsage();
      return 2;
    }
    FaceConfig cfg = loadConfig();
    NSString *cmd = [NSString stringWithUTF8String:argv[1]];
    NSString *user = defaultTargetUser();
    int samples = cfg.maxSamples;
    int timeoutMs = 0;
    float threshold = 0.0f;
    BOOL quiet = NO;

    for (int i = 2; i < argc; ++i) {
      if (strcmp(argv[i], "--user") == 0 && i + 1 < argc) {
        user = [NSString stringWithUTF8String:argv[++i]];
      } else if (strcmp(argv[i], "--samples") == 0 && i + 1 < argc) {
        samples = atoi(argv[++i]);
        if (samples < 1) samples = 1;
        if (samples > 12) samples = 12;
      } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
        timeoutMs = atoi(argv[++i]);
      } else if (strcmp(argv[i], "--threshold") == 0 && i + 1 < argc) {
        threshold = (float)atof(argv[++i]);
      } else if (strcmp(argv[i], "--quiet") == 0) {
        quiet = YES;
      }
    }

    if ([cmd isEqualToString:@"enroll"]) return cmdEnroll(user, samples, &cfg);
    if ([cmd isEqualToString:@"verify"]) return verifyUser(user, &cfg, threshold, timeoutMs, quiet, -1, NULL);
    if ([cmd isEqualToString:@"status"]) return cmdStatus(user, &cfg);
    if ([cmd isEqualToString:@"delete"]) return cmdDelete(user);
    if ([cmd isEqualToString:@"daemon"]) return cmdDaemon();

    printUsage();
    return 2;
  }
}
