// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal header shared across Sm8750Video translation units.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/crypto/sha2.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/vnode.h>
#include <stdarg.h>
#include <Sm8750PowerContract.h>
#include <Sm8750SmmuLock.h>
#include "VideoBringup.h"
#include "VideoIrq.h"
#include "VideoEncSession.h"
#include "VideoNativeState.h"
#include "vt/Sm8750VideoNative.h"
#include "vt/Sm8750VideoVTContract.h"

extern "C" {
extern volatile uint32_t sm8750_rpmh_drv2_owner;
extern volatile uint32_t sm8750_mm_votes_owner;
extern volatile uint32_t sm8750_mm_votes[32];
extern volatile int32_t sm8750_video_stage;
extern boolean_t pmap_valid_address(uint64_t);
extern unsigned long gPhysBase, gPhysSize;
extern proc_t kernproc;
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
int sm8750_video_vt_attach(void);
void sm8750_video_vt_release_surface_root(void);
}

namespace sm8750video_internal {

using namespace sm8750video;

struct Args {
  SocProfile soc = SocProfile::Sm8750;
  uint32_t baldur = 0;
  uint32_t level, cc, smmu, carveout, delay, repeat, samples;
  uint32_t cycles, holdMs, idleMs, resumes, unload, stop, mmcxFloor;
};

extern Args gArgs;

void vnote(const char *fmt, va_list ap);
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void stage(int32_t value, const char *what);

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

uint64_t nowUs();
uintptr_t pageVa(uint64_t pa);
uint32_t load(uint64_t pa);
void store(uint64_t pa, uint32_t v);
void unmapAll();
void cleanToPoc(const void *start, uint64_t length);

struct KernelHw {
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  uint64_t nowUs() { return sm8750video_internal::nowUs(); }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    va_list ap;
    va_start(ap, fmt);
    vnote(fmt, ap);
    va_end(ap);
  }
  void stage(int n, const char *what) { sm8750video_internal::stage(n, what); }
  void barrier() { dsb(); }
  void cleanToPoc(const void *p, uint64_t bytes) { sm8750video_internal::cleanToPoc(p, bytes); }

  bool drv2Take(uint32_t *waits);
  void drv2Give();
  volatile uint32_t *mmWords() { return sm8750_mm_votes; }
  volatile uint32_t *mmLock() { return &sm8750_mm_votes_owner; }

  uint8_t *db = nullptr;
  uint32_t cmdDbMapMode = 0; // 0=unmapped, 1=WC, 2=inhibit-fallback
  const uint8_t *cmdDb(uint32_t *bytes);

  uint8_t *fwBuf = nullptr;
  uint32_t fwSize = 0;
  int fwRead(const uint8_t **bytes, uint64_t *size);
  void fwRelease();
  void sha256(const uint8_t *p, uint64_t n, uint8_t out[32]);

  IOBufferMemoryDescriptor *meta = nullptr;
  uint8_t *fwMetadata(uint64_t bytes, uint64_t *phys);
  void fwMetadataFree();

  IOMemoryMap *carveMap = nullptr;
  volatile uint8_t *carveoutMap(uint64_t pa, uint64_t bytes);
  void carveoutUnmap();

  void scmHold(bool take);
  int scmPasInit(uint64_t metaPhys);
  int scmPasMemSetup(uint64_t pa, uint64_t bytes);
  int scmPasAuth();
  int scmMpVideoVar(uint32_t a, uint32_t b, uint32_t c, uint32_t d);
  int scmPasShutdown();
  int scmRemoteState(uint32_t state);

  IOBufferMemoryDescriptor *ucMem = nullptr, *tableMem = nullptr, *arenaMem = nullptr, *ledgerMem = nullptr;
  bool ucPrepared = false, tablePrepared = false, arenaPrepared = false, ledgerPrepared = false;
  uint64_t *uniquePages = nullptr;
  unsigned uniqueCapacity = 0;
  uint32_t tableAllocatedBytes = 0;
  void dmaOwners(const char *stage);
  bool rememberPage(uint64_t pa);
  bool dmaAllocCore(Dma &d);
  bool dmaAllocArena(Dma &d, uint32_t arenaBytes);
  void dmaFreeArena(Dma &d);
  bool dmaAlloc(Dma &d);
  void hashActive(const volatile uint8_t *base, char text[65]);
  void dmaFree(Dma &d);
};

extern KernelHw gHw;
extern Bringup<KernelHw> gBringup;

struct IrisIrq {
  uintptr_t statusVa = 0;   // kIris + kWrapperIntrStatus (0x0aab000c)
  uintptr_t maskVa = 0;     // kIris + kWrapperIntrMask (0x0aab0010)
  uintptr_t clearVa = 0;    // kIris + kCpuCsA2hSoftIntClr (0x0aaa001c)
  bool tried = false;
  bool attached = false;
  uint32_t readback = 0;
  uint64_t router = 0;
  volatile uint32_t active = 0;
  volatile uint32_t inFlight = 0;
  volatile uint32_t watchdog = 0;
  volatile uint32_t stormed = 0;
  volatile uint32_t stormLogged = 0;
  volatile uint32_t eventGen = 0;
  volatile uint64_t count = 0;
  volatile uint64_t spurious = 0;
  video_irq::Storm storm;      // primary handler only (one CPU at a time for a level SPI)
  uint64_t ticks100ms = 0;
  uint32_t stormStatus = 0;    // WRAPPER_INTR_STATUS the stuck line showed
};

extern IrisIrq gIrisIrq;

struct NativeOwner {
  Bringup<KernelHw> &core;
  session::SelfTest<Bringup<KernelHw>> tx;
  IOMemoryDescriptor *loans[stream::Raws] = {};
  bool loanActive[stream::Raws] = {};
  codec::Config config;
  diagnostic::History history;
  int error = 0;
  unsigned targetOpp = 0;
  bool prepared = false, attempted = false, residentCleanReject = false;
  NativeOwner() : core(gBringup), tx(core, core.layout) {}
};

struct NativeEncOwner {
  Bringup<KernelHw> &core;
  session::EncSession<Bringup<KernelHw>> tx;
  int error = 0;
  unsigned targetOpp = 0;
  bool prepared = false, attempted = false, residentCleanReject = false;
  NativeEncOwner() : core(gBringup), tx(core, core.layout) {}
};

struct RuntimeStats {
  uint32_t decOk = 0, decErr = 0, encOk = 0, encErr = 0;
  uint64_t decFrames = 0, encFrames = 0, zcHits = 0;
  uint32_t lastSid = 0, lastCodec = 0, lastW = 0, lastH = 0, lastN = 0, lastDec = 0, lastErrType = 0;
  int lastRc = 0;
};

extern IOLock *gNativeLock;
extern IOLock *gCoreLock;
extern bool gSystemSleeping;
extern bool gPmJoined;
extern stream::Owner gNativeState;
extern NativeOwner *gNativeOwner;
extern NativeEncOwner *gNativeEncOwner;
extern IOService *gVideoService;
extern session::Observation gPreviousNative;
extern RuntimeStats gVideoStats;

// Survey reporting, IRQ handling, and diagnostics (Sm8750VideoSurvey.cpp)
void reportGcc(const Clocks &c);
void reportVideoCc(const Clocks &c);
void reportCore(const Clocks &c, const Core &r);
void reportSmmu(const SmmuSurvey &m);
void summarize(const Clocks &c, const Core &r, const SmmuSurvey &m, char *out, size_t size);
void irisWake();
void irisIrqEnable();
void irisIrqDisable(const Bringup<KernelHw> &core);
void exportVideoStats();
void formatBringupDiag(char *buf, size_t cap, const char *kind, uint32_t sid, int rc,
                       const Bringup<KernelHw> &core, bool resident, bool prepared, bool attempted);
void exportBringupDiag(const char *kind, uint32_t sid, int rc, const Bringup<KernelHw> &core,
                       bool resident, bool prepared, bool attempted);
void nativeSnapshot(NativeOwner &owner, bool sampleMmio);
void nativeTimeoutSnapshot(void *context, const session::SelfTest<Bringup<KernelHw>> &);
void nativeStartTrace(Bringup<KernelHw> &core, uint32_t sid, bool resident, int rc);

// Zero-copy pin cleanup (Sm8750VideoNative.cpp)
void freeZeroCopyPin(void *h);

}  // namespace sm8750video_internal
