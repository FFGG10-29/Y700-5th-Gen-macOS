// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal shared declarations for Sm8750UsbHost translation units:
//   Sm8750UsbHost.cpp   - boot-arg parsing, logging, IOService lifecycle
//   UsbHostPhy.cpp      - MMIO pages, SPMI observer, survey reports, DMA, SMMU, baldur PHY/repeater
//   UsbHostNub.cpp      - Sm8750UsbHostNub, SPI 133 + secondary poll IRQ, Apple controller attach
//   UsbHostSession.cpp  - DWC3 host switch, xHCI probe, Apple xHCI watch, baldur PM loop, hostSession
//   UsbHostRole.cpp     - reset trace (SDAM2/PON), DWC3 hand-off, live loan session, H3/H4 port manager
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IONotifier.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/libkern.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include "ControllerLoan.h"
#include "UsbDomain.h"
#include "UsbHostSurvey.h"
#include "XhciHost.h"
#include "SmmuIdentity.h"
#include <Sm8750SmmuLock.h>
#include "AppleDmaReadback.h"
#include "HostTrace.h"
#include "BaldurHostPollPolicy.h"
#include "NubInterrupt.h"
#include "BaldurHostSleep.h"
#include "BaldurUsb30Cold.h"
#include "SmmuStream.h"
#include "ChargerPmic.h"
#include "Sm8750Irq.h"
#include "UcsiClient.h"
#include "PortRole.h"
#include "UsbHandoff.h"
#include <Sm8750UsbcContract.h>
#include <Sm8750AdspContract.h>

extern "C" {
extern volatile int32_t sm8750_usbhost_stage;
int sm8750_sdam_read8(uint16_t ppid, uint8_t reg, uint8_t *val);
int sm8750_sdam_write8(uint16_t ppid, uint8_t reg, uint8_t val);
int sm8750_sdam_write8_now(uint16_t ppid, uint8_t reg, uint8_t val);
void baldur_cpuidle_wfi_hold(void);
void baldur_cpuidle_wfi_release(void);
bool sm8750_usbc_wake_attach(void (*wake)(void *), void *ctx);
}

class Sm8750UsbHostNub : public IOService {
  OSDeclareDefaultStructors(Sm8750UsbHostNub)

 public:
  IOReturn getInterruptType(int source, int *interruptType) override;
  IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon) override;
  IOReturn unregisterInterrupt(int source) override;
  IOReturn enableInterrupt(int source) override;
  IOReturn disableInterrupt(int source) override;
};

namespace sm8750usbhost_impl {

using namespace sm8750usbhost;
using sm8750power::Window;

inline constexpr const char *kStackGate = "Sm8750UsbHostStack";
inline constexpr const char *kPanicAction = "IOPlatformPanicAction";
inline constexpr const char *kHaltRestartAction = "IOPlatformHaltRestartAction";
inline constexpr int kNubSources = 3;

struct Args {
  uint32_t level, delay, xhci, qmp, spmi, watch, period;
  uint32_t diagnosticSeconds, back, csr, utmi, reset, smmu, slots, attach, irq, probe, a2;
  uint32_t handoff, debounce, uor;
  uint32_t baldur;
  uint32_t baldurPm;
  int32_t usbPort;
  uint32_t roleOverride;
};

struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};

struct Spmi {
  bool up = false;
  sm8750power::Arbiter arbiter;
  sm8750power::ChargerLayout charger;
  int repeaterApid = -1;
};

struct Dma {
  IOBufferMemoryDescriptor *buffer;
  IOMemoryMap *map;
  uint8_t *va;
  uint64_t bus;
  uint32_t bytes;
  bool below4g;
};

struct Probe {
  Xhci x;
  Rings rings;
  bool running = false, noopOk = false;
};

struct NubSecSrc {
  IOInterruptAction action;
  OSObject *target;
  void *refcon;
  IOService *nub;
  volatile bool enabled;
};

struct NubIrq {
  sm8750usbhost::NubSource<IOInterruptAction, OSObject, IOService> src;
  NubSecSrc sec[kNubSources - 1];
  volatile uint32_t secServing;
  volatile bool polled, pollThread, lineTried;
  sm8750irq::SpiLine line;
  sm8750irq::StormGuard storm;
  sm8750irq::Waiter pollWake;
  volatile uint64_t entries, strays, polls, secCalls, secPolls, missed0;
  volatile uint64_t secRegs;
  IOMemoryMap *rtMap;
  volatile uint8_t *rtVa;
  volatile uint8_t *portVa;
  uint32_t portCount;
  thread_call_t secPollCall;
  uint64_t seenEntries, busyUntil, holdAbs;
  volatile bool secPollActive;
  unsigned logged;
};

struct TraceStore {
  bool panicking = false;
  void operator()(unsigned off, uint8_t v) const
  {
    const uint8_t reg = uint8_t(baldurusb::traceSdamOffset + off);
    if (__atomic_load_n(&panicking, __ATOMIC_ACQUIRE)) (void)sm8750_sdam_write8_now(baldurusb::traceSdamPpid, reg, v);
    else (void)sm8750_sdam_write8(baldurusb::traceSdamPpid, reg, v);
  }
};

struct AppleState {
  uint32_t usbcmd, usbsts, portsc[4], pmsc[2], hlpmc[2], power, devices, vidPid, mfindex, iman;
  uint64_t dcbaap, erstba, erdp;
};

struct AppleWatch {
  AppleState last;
  uint64_t start, lastLine;
};

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// ---- Sm8750UsbHost.cpp
extern Args gArgs;
extern uint64_t gHostDeadline;
extern IOService *gSelfService;
uint32_t bootArg(const char *name, uint32_t fallback);
void readArgs(IOService *provider = nullptr);
uint32_t runLevel(uint32_t level);
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void stage(int32_t value, const char *what);
uint64_t nowMs();

// ---- UsbHostPhy.cpp
extern unsigned gPageCount, gMapFailures;
extern uint64_t gLoads, gStores;
extern Region gCore, gCnfg, gObsv, gSmmu;
extern const sm8750power::Io gIo;
extern Spmi gSpmi;
extern Dma gDma;
extern smmudram::Map gDram;
extern IdentityPlan gBaldurIdentityPlan;
extern IdentityTxn gBaldurIdentityTx;
extern uint32_t gBaldurUsbPort;
extern uint32_t gBaldurEmptyTicks;

uint32_t load(uint64_t pa);
void store(uint64_t pa, uint32_t v);
void unmapAll();
bool mapRegion(Region &r, uint64_t pa, uint64_t bytes);
void unmapRegion(Region &r);
bool spmiByte(int apid, uint8_t reg, uint8_t &value);
bool spmiUp();
Typec readTypec();
void reportClocks(const Clocks &c);
void reportCore(const Core &k);
void reportXhci(const Xhci &x);
void reportQmp(const Qmp &q, const Clocks &c);
void reportTypec(const Typec &t, const TypecView &v);
void reportRepeater();
void summary(const TypecView &v, bool typecOk, const Clocks &c, const Core &k, const Qmp &q, const RoleDecision &r,
             char *line, size_t size);
void cleanToPoc(const void *start, size_t length);
bool dmaAlloc(uint32_t bytes);
uint32_t smmuRd(uint32_t off);
void smmuWr(uint32_t off, uint32_t v);
void baldurSetUsbPort(uint32_t side);
void baldurSetupEusb2Repeater();
void baldurPrepHostPhy();
void baldurSetWfiHold(bool want);
bool smmuSetup(uint32_t mode);
bool baldurVerifyOrRestoreSmmu(bool *restored);

struct KernelHal {
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  bool glueClocked()
  {
    using namespace sm8750hw;
    const BoardHw bh = hw(gArgs.baldur != 0);
    return gdscOn(load(kGcc + kGccUsb30Gdsc)) && branchOn(load(kGcc + kGccUsb30Master)) && branchOn(load(kGcc + kGccUsb30Sleep)) &&
           branchOn(load(kGcc + bh.gccCfgNocUsb3Axi)) && branchOn(load(kGcc + bh.gccAggreUsb3Axi));
  }
  uint32_t memRd(uint32_t off) { return off + 4 <= gDma.bytes ? rd32(uintptr_t(gDma.va) + off) : 0; }
  void memWr(uint32_t off, uint32_t v)
  {
    if (off + 4 <= gDma.bytes) wr32(uintptr_t(gDma.va) + off, v);
  }
  void memBarrier() { dsb(); }
  uint64_t dmaBus() const { return gDma.bus; }
};
extern KernelHal gHal;

// ---- UsbHostNub.cpp
extern NubIrq gNubIrq;
extern Sm8750UsbHostNub *gNub;
extern IOService *gAppleXhci;
bool nubQuiesce(bool endSession);
const char *nubPath();
Sm8750UsbHostNub *makeNub();
IOService *copyClient(IOService *nub);
unsigned usbDevices(uint32_t *vidPid);
const char *controllerClass();
const char *controllerKext();
bool controllerClassPresent();
IOService *attachDirect(Sm8750UsbHostNub *nub);

// ---- UsbHostSession.cpp
extern IOLock *gBaldurPmLock;
extern sm8750irq::Waiter gBaldurPmWake;
extern BaldurHostSleep gBaldurPm;
HostPolicy policy();
bool hostSwitchLogged(SwitchResult &sw);
bool xhciProbe(Probe &pr);
void protocolLines(Xhci &x);
void portLine(const Xhci &x, unsigned port, uint32_t v, const char *what);
void portsReport(Probe &pr, char *summaryOut, size_t size);
void portWatch(Probe &pr, uint32_t seconds);
bool hostEnd(Probe *pr, const SwitchResult &sw, bool back);
AppleState appleState(const Xhci &x, bool scanDevices = true);
void appleLine(const char *when, const AppleState &s);
void applePmLine(const char *when);
bool appleUp();
int appleUpBounded(uint64_t deadline, const Xhci &x);
void appleWatchBegin(const Xhci &x, AppleWatch &w);
void publishBaldurPm(IOService *self, const char *detail, unsigned devices, uint32_t vidPid);
bool baldurSleepWanted();
void appleTick(const Xhci &x, AppleWatch &w);
bool appleDown(const Xhci &x);
void appleStack(const Xhci &x, uint32_t seconds);
bool baldurSwitchHost(SwitchResult &sw);
bool baldurStartHardware(SwitchResult &sw, Xhci &x, bool isWake, bool *smmuRestored);
void baldurAppleLoop(Xhci &x, SwitchResult &sw);
void hostSession(char *line, size_t size);

// ---- UsbHostRole.cpp
extern trace::Writer<TraceStore> gTrace;
extern const char *gLoanEndReason;
extern uint64_t gTraceFastUntil;
extern sm8750irq::Waiter gPortWake;
void traceBegin(int vbus, bool diagnostic);
void traceStep(trace::Step s);
void publishLoan(IOService *self, const char *result);
void traceSample(const Xhci &x);
void traceBoot(IOService *self);
bool baldurGadgetLinkActive();
void portManager(IOService *self);

}  // namespace sm8750usbhost_impl
