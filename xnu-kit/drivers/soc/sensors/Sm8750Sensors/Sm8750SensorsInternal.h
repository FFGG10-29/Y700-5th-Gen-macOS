// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Internal declarations shared across Sm8750Sensors translation units.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/hidevent/IOHIDEventService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <Sm8750ObserveSysctl.h>
#include "SensorsFaultObserve.h"
#include <libkern/zlib.h>
#include <machine/machine_routines.h>
#include <Sm8750AdspContract.h>
#include <Sm8750PowerContract.h>

extern "C" {
#include "FatVolume.h"
#include "SensorsAddon.h"
#include "SensorsClient.h"
#include "SensorsGuard.h"
#include "SensorsHealth.h"
#include "SensorsLoad.h"
#include "SensorsPolicy.h"
#include "SensorsRpc.h"
#include "SensorsStream.h"
#include "SensorsText.h"
// NativeUfs (package/NativeUfs): GPT lookup by name and 4096-byte block reads of any LUN, read only.
extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
extern unsigned long gPhysBase, gPhysSize;
extern volatile int32_t sm8750_sensors_stage;
}

#include "SmmuStream.h"
#include <Sm8750SmmuLock.h>

class Sm8750AlsService : public IOHIDEventService {
  OSDeclareDefaultStructors(Sm8750AlsService)
  IOWorkLoop *workLoop_ = nullptr;
  OSString *transport_ = nullptr;
  OSString *manufacturer_ = nullptr;
  OSString *product_ = nullptr;
  OSArray *usagePairs_ = nullptr;
  uint32_t lux_ = 0;
  bool hasSample_ = false;

  static IOReturn publishAction(OSObject *owner, void *arg0, void *, void *, void *);
  static IOReturn clearAction(OSObject *owner, void *, void *, void *, void *);
  static IOReturn copyAction(OSObject *owner, void *arg0, void *, void *, void *);
  IOHIDEvent *copyCurrentEvent();

 protected:
  void free() override;
  bool handleStart(IOService *provider) override;
  OSString *getTransport() override;
  OSString *getManufacturer() override;
  OSString *getProduct() override;
  OSArray *getDeviceUsagePairs() override;
  UInt32 getPrimaryUsagePage() override;
  UInt32 getPrimaryUsage() override;
  IOHIDEvent *copyMatchingEvent(OSDictionary *matching) override;

 public:
  bool configure(const char *vendor, const char *product);
  IOWorkLoop *getWorkLoop() const override;
  IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching = nullptr, IOOptionBits options = 0) override;
  void publishReading(uint32_t lux);
  void clearReading();
};

namespace sm8750sensors_int {

struct Args {
  uint32_t level, delay, settle, bank, smmu, nopack, channel, log;
  uint64_t rpcPa;
  uint32_t rpcFrame, rpcLadder, rpcDeadline;   // the file service's framing, its ladder, the attach -> listening deadline (s)
  // level 4 (sensors.md §5c), and the consumers' own arguments it follows
  uint32_t als, rotate, accelHz, accelBatch, accelCover, conditionTrace;
  uint32_t rotateAgent, rotateTest;
  char axesText[32];
  SfxAxes axes;
  int axesGiven, axesOk;
};

enum : uint32_t {
  kEvChannel = 1,
  kEvResponse = 2,
  kEvSns = 4,
  kEvPacket = 8,
  kEvPack = 16,
  kEvPower = 32,
  kEvConditions = 64,
};

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

constexpr uint64_t kSmmu = PS_SMMU_BASE, kSmmuBytes = PS_SMMU_BYTES;
constexpr uint64_t kBaldurFrpcIova = 0x10000000ULL;
constexpr uint32_t kBaldurFrpcCbar = 0x0001f300u;
constexpr uint32_t kBaldurPtBytes  = 0x6000u;   // L1 + L2 + 4 x L3 pages = 8 MiB (SSR_ARENA_BYTES)
constexpr uint32_t kSleepWaitMs = 800;

// Core state & helpers (Sm8750Sensors.cpp)
extern Args gArgs;
extern volatile uint32_t gMainEvents, gRpcEvents;
extern const uint32_t kSources[1 + SS_STREAMS];
extern const Sm8750QrtrClient kSnsClient;
extern ScClient *gClient;

uint64_t nowMs();
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void wake(volatile uint32_t *events, uint32_t bits);
int scMayRequest(void *);
void scResult(void *, int ok);

// Platform: SMMU, ESP/Addon pack, Arena (Sm8750SensorsPlatform.cpp)
extern uint64_t gArenaIova;
extern char gSmmuText[200];
extern uint8_t *gPack;
extern uint32_t gPackBytes, gPackBits;
extern volatile int32_t gPackState;
extern char gPackText[160];
extern uint8_t *gArena, *gBounce, *gShadow;
extern char gArenaText[200];

bool isBaldurAdsp();
void registerFaultObserve();
void surveySmmu();
int applySmmu();
void loadPack();
bool mapArena();

// Streams & ALS service (Sm8750SensorsStreams.cpp)
extern SsEngine *gEngine;
extern int gStreamPort[SS_STREAMS];
extern Sm8750QrtrServer gStreamServer[SS_STREAMS];
extern IOService *gSelf;
extern const char *gLightWhy, *gAccelWhy;
extern const SsOps kSsOps;

void stopAlsService();
void syncAlsService();
void openStreamPort(int stream);
SsConditions readConditions(uint64_t now);

}  // namespace sm8750sensors_int
