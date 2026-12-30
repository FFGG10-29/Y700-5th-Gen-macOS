// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal cross-TU declarations for Sm8750Dpu slices (DpuSlices.cpp, DpuSlicesPanel.cpp, DpuSlicesCold.cpp).
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <sys/sysctl.h>
#include "DpuSliceArgs.h"
#include "DpuPcc.h"
#include "DpuNightShift.h"
#include "DpuPanel.h"
#include "DpuFlipKernel.h"
#include "Sm8750DisplayFollow.h"
#include "SleepScanout.h"
#include "DpuCold.h"
#include <BaldurDisplaySmmu.h>
#include <Sm8750MmVotes.h>

extern "C" {
struct sm8750_rpmh_cmd {
  uint32_t addr, data, wait;
};
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
extern volatile uint32_t sm8750_mm_votes_owner;
extern volatile uint32_t sm8750_mm_votes[32];
extern volatile int32_t sm8750_dpu_stage;
extern volatile int32_t sm8750_dpu_slices_stage;
}

namespace dpu_slices_internal {

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
uint64_t nowUs();
uint64_t nowMs();

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]\n dsb sy" ::"r"(v), "r"(a) : "memory"); }

struct KernelIo {
  // Firmware owns the fixed XN242 mode; no foreign-panel bandwidth transaction.
  bool voteModeBandwidth(const sm8750dpu::slices::Mode &) { return false; }
  uint32_t rd(uint64_t pa);
  bool wr(uint64_t pa, uint32_t v, int panelCtl = -1);
  uint32_t modeUnderruns();
  bool clearModeUnderruns();
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  uint64_t pollDeadline(uint32_t us)
  {
    uint64_t deadline;
    clock_interval_to_deadline(us, kMicrosecondScale, &deadline);
    return deadline;
  }
  void pollWait(uint64_t deadline, bool sleep)
  {
    if (!sleep) {
      clock_delay_until(deadline);
    } else if (mach_absolute_time() < deadline &&
               assert_wait_deadline(reinterpret_cast<event_t>(this), THREAD_UNINT, deadline) == THREAD_WAITING) {
      thread_block(THREAD_CONTINUE_NULL);
    }
  }
  uint64_t nowUs() { return dpu_slices_internal::nowUs(); }
  uintptr_t irqOff() { return uintptr_t(ml_set_interrupts_enabled(FALSE)); }
  void irqRestore(uintptr_t s) { ml_set_interrupts_enabled(boolean_t(s)); }
};

struct Shared {
  bool wake = false;
  sm8750dpu::pcc::State color;
  bool colorDirty = false;
  sm8750dpu::pcc::NightShift nightShift;
  bool nightShiftDirty = false, modeSet = false;
  uint32_t nightMatrixCalls = 0, nightCorrectionCalls = 0;
  uint32_t matrixCalls = 0, matrixRefused = 0, gammaCalls = 0, gammaFits = 0, panelCalls = 0;
  uint64_t lastRaw[9] = {};
  uint32_t lastFunction = 0, lastArg = 0;
  const char *lastMatrixWhy = "";
  bool matrixLog = false, lastMatrixOk = false;
  const char *lastGammaWhy = "";
  uint32_t gammaWorstMilli = 0, gammaWords = 0;
  bool gammaLog = false;
  int panelWant = -1;   // -1 nothing new, 0 off, 1 on
  sm8750dpu::panel::RequestGate panelGate;
  bool panelBusy = false, panelDone = false;
  IOReturn panelResult = kIOReturnNotReady;
};

struct PanelTraceReport {
  bool pending = false, on = false, ok = false, restored = false;
  unsigned serial = 0, ctl = 0, step = 0;
  sm8750dpu::panel::Sent dcs[2];
  uint32_t dsiBeforeReset[2] = {};
};

extern sm8750dpu::slices::SliceArgs gA;
extern sm8750dpu::panel::TraceRing *gPanelTrace;
extern KernelIo gIo;
extern IOService *gService;
extern IOLock *gLock;
extern Shared gS;
extern sm8750dpu::LivePath gPath;
extern bool gAsleep, gEnginesStopped, gPanelBroken, gPanelUnsafe, gPccBroken;
extern sm8750dpu::panel::Fetch gPanelFetch;
extern uint32_t gSleeps, gPccApplies, gPccFailures;
extern sm8750dpu::pcc::Matrix gPccBase, gPccLast;
extern bool gPccLastValid;
extern sm8750dpu::pcc::PanelPcc gNightShiftBase, gNightShiftLast;
extern bool gDisplayOff;
extern uint32_t gSleepFlags;
extern bool gSleepScanoutStopped;
extern bool gSleepExternalActive;
extern sm8750dpu::panel::Options gPanelOptions;
extern PanelTraceReport gPanelReport;

void updateSleepFlags();
void publishScanout(IOService *svc);
void publish();
bool reread(const char *after);

// DpuSlicesPanel.cpp
void pccStart();
void pccUpdate(bool force, const char *why);
void nightShiftUpdate(bool replay, const char *why);
void publishPanelTrace();
bool panelSleep();
bool panelWake();
void panelStart();

// DpuSlicesCold.cpp
void sleepScanoutInit(IOService *dpu);
void sleepScanoutPreSleep();
void sleepScanoutPostResume();

}  // namespace dpu_slices_internal
