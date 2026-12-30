// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal cross-TU declarations for Sm8750Wifi kext modules.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <Sm8750SmmuLock.h>
#include "SmmuStream.h"
#include "WifiBringup.h"
#include "WifiHw.h"
#include "WifiLinkGen.h"
#include "WifiMhi.h"
#include "WifiPbl.h"
#include "WifiRddm.h"
#include "WifiSmmuWindow.h"
#include "WifiSurvey.h"
#include "WifiUserControl.h"
#ifndef SM8750_WCN_RAILS_KERNEL
#define SM8750_WCN_RAILS_KERNEL
#endif
#include <Sm8750WcnRails.h>

extern "C" {
extern volatile int32_t sm8750_wifi_stage;
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
struct sm8750_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
vm_offset_t ml_stack_remaining(void);
}

namespace sm8750wifi_impl {

// ---- Core arguments, stack tracking, and deferred logging (WifiCoreLog.cpp) ----
struct Args {
  uint32_t level, spmi, smmu, cmddb, hwcg, delay, repeat, samples;
  uint32_t gen, physeq, rcg, blind, release, stop, dmaMib, fwTimeoutMs;
  uint32_t iova, mode, shadow, qmiTimeoutMs;
  uint32_t wmiTimeoutMs, scanWaitMs, band, bssid;
  uint32_t l6pre, l6regwait, l6pace, l6hold;
  uint32_t noc, socreset, msi, ctxearly, ras;
  uint32_t rddm, defer, wake;
  uint32_t deadlineMs;
  uint32_t l7, l7wait, l7hold, l7tries, l7scans, l7frame, l7step, l7file, l7cands;
  bool nativeBoot, currentJoinReceipt;
  uint32_t l8, l8status, l8blocks, l8tracems, awdlTx, awdlIdleMs;
  uint32_t sleepOff, rejoin, dropTest, clientWaitMs;
  uint32_t restart, restartCap, crashTest, fastRestart, haltWatch, ps, psIdleMs, linkRest, genDyn, bgScanS, phy, apple80211;
  uint32_t rxba, reoPool, kickoutEnds;
  char country[3];
};

extern sm8750wifi::WifiUserControl gUserControl;
extern sm8750wifi::WifiBootPower gBootPower;
extern Args gArgs;
extern char gCountryWanted[3];
extern uint32_t gRejoinScanCause;

constexpr vm_offset_t kStackBytes = 16384;
extern thread_t gLadderThread;
extern vm_offset_t gStackStart, gStackLeast;
extern int32_t gStackLeastAt;

extern volatile uint32_t gSyncNotes;
extern volatile uint32_t gSyncAfterLevel5;
extern volatile uint32_t gStopRequested;
extern const char *volatile gStopWhy;

uint32_t bootArg(const char *name, uint32_t fallback);
void readArgs();
uint64_t nowMs();
uint64_t nowUs();
void stackMark();
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void deferStart();
void deferFlush();
void deferPhase();
void reportStack(const char *where);
void stage(int32_t value, const char *what);
void levelBegin(uint32_t level, uint32_t ms);
void levelEnd();
bool levelLate();

// ---- Explicit MMIO helpers ----
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// ---- Hardware platform, SPMI survey, MMIO windows, RPMh, WCN rails (WifiHwPlatform.cpp) ----
extern unsigned gPageCount, gMapFailures;
extern uint64_t gLoads;
uint32_t load(uint64_t pa);
void unmapAll();

extern unsigned gSpmiStores, gSpmiRefused;
bool spmiObserverMapped();
void reportSpmiLock(const char *when);
extern const sm8750wifi::Io gSpmi;

const char *onOff(bool on);
void reportClocks(const sm8750wifi::ClockState &c);
void reportPins(const sm8750wifi::Survey &s);
void reportController(const sm8750wifi::ControllerState &r);
void reportPhy(const sm8750wifi::PhyState &p);
void reportSmmu();

extern uint32_t gRailAddress[sm8750wifi::kRailCount];
extern uint16_t gRailPpid[sm8750wifi::kRailCount];
extern int gRailApid[sm8750wifi::kRailCount];
struct NocBcm {
  uint32_t address = 0, vote = 0;
  sm8750wifi::BcmAux aux;
  int rc = -2;
  bool voted = false;
};
extern NocBcm gNoc;
extern uint32_t gL3kAddress;
extern uint32_t gRfClk1Address;
extern uint32_t gGenCxAddr, gGenCxNom, gGenMxAddr, gGenMxNom;
void reportCmdDb();
void reportPmic();
void summary(const sm8750wifi::Survey &s, char *line, size_t size);

struct WindowMap {
  uint64_t pa;
  uint32_t bytes;
  const char *name;
  IOMemoryMap *map;
  uintptr_t va;
};
extern WindowMap gWin[sm8750wifi::kWinCount];
bool mapWindow(WindowMap &w);
bool mapWindows();
void unmapWindows();

extern unsigned gWrites, gBadAccess;
uint32_t hwRead(void *, unsigned win, uint32_t off);
void hwWrite(void *, unsigned win, uint32_t off, uint32_t value, const char *what);
void writeSummary(const char *level);
void hwUdelay(void *, unsigned us);
void hwMsleep(void *, unsigned ms);
uint64_t hwNow(void *);
void hwStep(void *, int step, const char *what);
int hwVoteLock(void *, int take);

extern IOMemoryMap *gRscMap;
extern uintptr_t gRscVa;
bool mapRsc();
int hwPmic(void *, uint16_t ppid, uint8_t *status, uint8_t *enable, uint8_t *mode, uint16_t *millivolts);
int rpmhSend(const char *resource, uint32_t base, const sm8750wifi::VrmCmd *cmds, unsigned count, uint16_t ppid = 0,
             uint32_t *applied = nullptr);
extern uint32_t gAppliedPmuFields;
int hwVrm(void *, const char *resource, const sm8750wifi::VrmCmd *cmds, unsigned count, uint32_t *address);
void nocVote(bool on);
extern const sm8750wifi::Hw gHw;

extern Sm8750WcnKernelRails gWcn;
unsigned wcnPutOwners();
void wcnPut();
sm8750wifi::PcieSleepState pcieDownNow();
extern bool gChipHeld;
sm8750wifi::PcieSleepState chipRelease();
void chipPut();
sm8750wifi::Options options();

// ---- SMMU, DMA/IOVA window, BAR0, diagnostics, quiesce, RDDM (WifiSmmuDiag.cpp) ----
void reportPower(const sm8750wifi::PowerState &p);
void reportLink(const sm8750wifi::LinkState &l);

extern IOMemoryMap *gSmmuMap;
extern uintptr_t gSmmuVa;
extern unsigned gEndpointBank, gSmmuPages;
uint32_t smmuRead(uint32_t off);
bool mapSmmu();
bool smmuStream(uint16_t stream);

extern IOBufferMemoryDescriptor *gDmaBuffer;
extern IOMemoryMap *gDmaMap;
extern sm8750wifi::Arena gArena;
extern uint64_t gDmaPa;
void cleanToPoc(const void *start, size_t length);
bool dmaWindow();

extern IOBufferMemoryDescriptor *gIovaTable;
extern sm8750wifi::iova::Window gIovaWindow;
extern sm8750wifi::iova::Plan gIovaPlan;
bool iovaWindow();

extern IOMemoryMap *gBarMap;
extern uintptr_t gBarVa;
extern uint32_t gBarBytes;
bool mapBar(uint64_t pa, uint32_t bytes);
uint32_t barRd(void *, uint32_t off);
void barWr(void *, uint32_t off, uint32_t value);
extern const sm8750wifi::MhiIo gMhiIo;
uint32_t chipRead(uint32_t address);
void chipWrite(uint32_t address, uint32_t value);
extern const sm8750wifi::ChipIo gChipIo;

void dumpRegs(const char *when, const char *what, uint32_t base, uint32_t bytes, uint32_t masked);
void dumpMhi(const char *when, const sm8750wifi::MhiBoot &b);

struct MhiSnap {
  uint32_t status = 0, ee = 0, bhi = 0, err = 0, bhie = 0;
  bool operator!=(const MhiSnap &o) const { return status != o.status || ee != o.ee || bhi != o.bhi || err != o.err || bhie != o.bhie; }
};
constexpr unsigned kSnapLines = 48;
MhiSnap mhiSnap(const sm8750wifi::MhiBoot &b);
void noteSnap(const char *when, uint64_t ms, const MhiSnap &s);
void chipPowerOn(sm8750wifi::MhiBoot &b);
void noteIdentity(const char *when, const sm8750wifi::MhiBoot &b);

constexpr uint32_t kMsiSinkFill = 0xa5a5a5a5u;
constexpr uint16_t kMsiSinkData = 0x4d53;
extern uint8_t *gMsiSinkVa;
extern uint64_t gMsiSinkBus;
extern sm8750wifi::MsiSetup gMsi;
extern sm8750wifi::RasDes gRasRoot, gRasEndpoint;

uint32_t cfgRd(uint32_t off);
void msiWr(uint32_t off, uint32_t v);
void cfgWr(uint32_t off, uint32_t v);
uint32_t dbiRd(uint32_t off);
void dbiWr(uint32_t off, uint32_t v);
void msiSink(const sm8750wifi::LinkState &link);
void msiSinkReport(const char *when);
void rasArm();
void rasReport();

struct ImageParts {
  sm8750wifi::Span spans[1 + sm8750wifi::kMhiMaxSegments];
  unsigned count = 0, fileFrom = 0;
  uint32_t bytes = 0;
};
extern ImageParts gImage;
constexpr uint32_t kBounceBytes = 16384;
void imageHash(const char *when, bool whole);
uint32_t aerAt(unsigned win);
void dmaReport(const sm8750wifi::LinkState &link);

extern sm8750wifi::MhiContexts gContexts;
extern sm8750wifi::Ipcr gIpcr;
extern bool gIpcrPlanned;
extern uint32_t gMhiRegLen;
extern sm8750wifi::MhiBoot gBoot;
extern const sm8750wifi::LinkState *gLinkState;

struct ChipQuiesce {
  bool done = false, msiOff = false;
  sm8750wifi::ChipReset reset;
};
extern ChipQuiesce gQuiesce;
void chipQuiesce();

template <class EndpointOff>
sm8750wifi::PcieSuspend pcieSuspendNow(sm8750wifi::PowerState &power, const sm8750wifi::Options &opt, EndpointOff endpointOff)
{
  chipQuiesce();
  sm8750wifi::PcieSuspend s;
  if (gWin[sm8750wifi::kWinGcc].va && gWin[sm8750wifi::kWinTcsr].va && gWin[sm8750wifi::kWinParf].va &&
      gWin[sm8750wifi::kWinDbi].va) {
    s = sm8750wifi::pcieSuspend(gHw, power, opt, endpointOff);
  } else {
    sm8750wifi::safeOff(gHw, power, opt);
    endpointOff();
    s.down = pcieDownNow();
  }
  IOLog("Sm8750Wifi: pcie0 suspend: chip reset %u (msi off %u, global reset %08x -> %08x%s), link %s: PME_Turn_Off %u, L2 %u "
        "(LTSSM %#x -> %#x, %u polls); PERST# then WLAN_EN; NoC vote withdrawn %u before the power domain\n",
        gQuiesce.done, gQuiesce.msiOff, gQuiesce.reset.globalBefore, gQuiesce.reset.globalAfter,
        gQuiesce.reset.linkLost ? ", the link went down under it" : "",
        !s.l2.accessible ? "controller down" : s.l2.linkUp ? "up" : "not up", s.l2.sent, s.l2.reached,
        s.l2.ltssmBefore & sm8750wifi::kLtssmMask, s.l2.ltssmAfter & sm8750wifi::kLtssmMask, s.l2.polls, s.down.busReleased);
  return s;
}

extern sm8750wifi::Rddm gRddm;
extern bool gRddmArmed, gCrashReported;
constexpr uint32_t kRddmEnterMs = 1000, kRddmWaitMs = 3000, kRddmRearmMs = 1500;
void rddmSetup(const sm8750wifi::MhiBoot &b);
bool rddmTouched();
void crashReport(const char *when);

}  // namespace sm8750wifi_impl
