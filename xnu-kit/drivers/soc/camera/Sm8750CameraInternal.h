// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <Sm8750PowerContract.h>
#include "CameraPower.h"
#include "CameraStream.h"
#include "Sm8750CameraABI.h"
#include "CameraLease.h"
#include <Sm8750SmmuLock.h>
#include <Sm8850Spmi.h>

extern "C" {
boolean_t pmap_valid_address(uint64_t);
// Post-mortem breadcrumb (also in the console log): the last stage or step reached, negative when it failed there.
extern volatile int32_t sm8750_camera_stage;
// Sm8750Gpu's lock words (Sm8750Rpmh.h, Sm8750GpuPower.c): Sm8750Gpu is listed before this kext and named as a library in
// Sm8750Camera.json, so the KC link resolves them to its one copy (as for Sm8750Wifi, BaldurTouch, Sm8750Bluetooth).
extern volatile uint32_t sm8750_gcc_vote_owner;
// Sm8750Gpu's RPMh transaction on the application processor's RSC, under its DRV-2 lock: the commands (address, data, wait for the
// response) complete before it returns 0. State 0 is the active vote.
struct sm8750_rpmh_cmd {
  uint32_t addr, data, wait;
};
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
// The shared multimedia votes (package/include/Sm8750MmVotes.h: MXC, MMCX, MM1 with Sm8750Video), Sm8750Gpu's words too.
extern volatile uint32_t sm8750_mm_votes_owner;
extern volatile uint32_t sm8750_mm_votes[32];
// XNU's (osfmk/arm64): the bytes left on the current thread's kernel stack (or the interrupt stack it is on).
vm_offset_t ml_stack_remaining(void);
}

namespace cam_internal {

constexpr uint32_t kTag = 0x43414d31u;   // camera lock owner tag
// The early DMA reserve: the live stream's two targets (CameraStream.h pairLayout) in binning mode.
constexpr uint64_t kDmaReserveBytes = sm8750camera::kLiveArenaCap;

extern IOLock *gServeLock;
extern bool gServing;

extern sm8750camera::LiveSlotState gSlotState[kSm8750CameraSlots];
extern Sm8750CameraLiveFrame gSlots[kSm8750CameraSlots];
extern Sm8750CameraLiveStatus gLiveStatus;
extern uint64_t gLiveMissed, gLiveSlotFull;
extern IOBufferMemoryDescriptor *gLiveMemory;
extern uint64_t gLiveToken;
extern bool gLiveActive, gLiveStop, gSuspended, gHardwareUnsafe;
extern uint32_t gLiveSensor, gLiveAntiBandingHz;

void cancelLiveLocked();
vm_offset_t stackMark();
void stackCheck(const char *what);
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

class Ops {
 public:
  struct SmmuGuard {
    Sm8750AppsSmmuGuard guard;
    bool held;
    explicit SmmuGuard(Ops &) : guard(kTag), held(guard.held) {}
  };
  static bool managed(uint64_t pa, uint64_t bytes);
  uint32_t rd(uint64_t pa);
  void wr(uint64_t pa, uint32_t v);
  void udelay(unsigned us);
  void msleep(unsigned ms);
  int vrm(const char *name, const sm8750camera::VrmCmd *cmds, unsigned n);
  sm8850spmi::Peripheral *pad(uint16_t ppid);
  bool padOpen(uint16_t ppid);
  bool padRead(uint16_t ppid, uint8_t reg, uint8_t &value);
  bool padUpdate(uint16_t ppid, uint8_t reg, uint8_t mask, uint8_t value);
  bool gccLock(bool take);
  int mmRails(bool on);
  int mmBus(bool on);
  void step(int n, const char *what);
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)));
  bool reserveDma();
  bool dmaAlloc(uint64_t bytes, sm8750camera::Dma &d);
  void dmaFree(sm8750camera::Dma &d);
  static void cacheLines(const void *p, uint64_t n);
  void cacheClean(const void *p, uint64_t n);
  void cacheInvalidate(const void *p, uint64_t n);
  uint64_t nowUs();
  uint64_t hostTicks();
  bool liveCancelled();
  void liveFrame(const uint8_t *raw, const sm8750camera::SensorFacts &f, uint32_t rawStride, uint32_t exposure, uint32_t gain,
                 uint64_t sequence, uint64_t sof, uint64_t missing);

  IOBufferMemoryDescriptor *tableMem = nullptr;
  sm8750camera::DmaReserve dmaReserve;
  struct Pad {
    uint16_t ppid = 0;
    sm8850spmi::Peripheral pmic;
  } pads[4];
  bool gccHeld = false;
};

}  // namespace cam_internal
