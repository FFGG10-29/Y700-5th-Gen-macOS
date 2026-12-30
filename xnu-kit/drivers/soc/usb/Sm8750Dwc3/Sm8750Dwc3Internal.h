// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOBSD.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/libkern.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <sys/param.h>
#include <sys/conf.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/select.h>
#include <sys/msgbuf.h>
#include <miscfs/devfs/devfs.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <stdarg.h>
#include <LogLine.h>
#include "Sm8750UsbHw.h"
#include "Dwc3Gadget.h"
#include "QmpUsb3Phy.h"       // QMP USB3/DP Combo PHY v8 bring-up (sm8750-usb-ss=1)
#include "SmmuStream.h"
#include <Sm8750SmmuLock.h>
#include "HidInput.h"
#include "UsbHidDescriptors.h"   // package/BaldurKeyboard: the keyboard (+ consumer) and pointer report descriptors, shared
#include "UsbNet.h"           // the network function's macOS side (Sm8750UsbNet.cpp)
#include "BaldurBacklightClient.h"   // package/BaldurBacklight: brightness keys to the backlight (baldur-backlight-keys=1)
#include "UsbIdle.h"          // the USB thread's wait tiers
#include "UsbSleep.h"         // a system sleep's steps and the QSCRATCH guard
#include "UsbDomain.h"
#include "SmmuIdentity.h"
#include "UsbHandoff.h"       // the controller hand-off to Sm8750UsbHost (sm8750-usb-handoff=1)
#include "UsbCold.h"          // the cold start (sm8750-usb-cold)
#include "LogCursor.h"        // the console's reader of the kernel log ring
#include "BtRpmh.h"           // package/Sm8750Bluetooth: one VRM transaction on apps DRV-2 (and BaldurKeyboard's CmdDb.h lookup)
#include "ChargerPmic.h"      // package/Sm8750Power: the PMIC's Type-C block, found read only (only where no other kext reads it)
#include "Sm8750Irq.h"
#include "../../power/UsbcWake.h"   // BaldurPower's USB-C presence word
#include <Sm8750PowerContract.h>
#include <Sm8750Spmi.h>   // the SPMI lock and the transactions every kext shares

struct sm8750_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };

extern "C" {
extern volatile int32_t sm8750_dwc3_stage;
extern volatile int32_t sm8750_dwc3_cold;
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
int cdevsw_setkqueueok(int, const struct cdevsw *, int);
int kernel_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
}

class Sm8750UsbHID;

namespace dwc3_internal {

// ---------------------------------------------------------------------------------------------------------------- boot args
struct Args {
  uint32_t level;     // sm8750-usb
  uint32_t phy;       // sm8750-usb-phy=1: rerun the M31 eUSB2 PHY init before the core reset
  uint32_t smmu;      // sm8750-usb-smmu: 1 (default) stream 0x40 through a VA64 bypass bank, 0 leave the SMMU alone
  uint32_t utmi;      // sm8750-usb-utmi: 1 (default) the UTMI clock as PIPE clock (high-speed-only operation)
  uint32_t delay;     // sm8750-usb-delay=<s> before the takeover
  uint32_t shell;     // sm8750-usb-shell=1: /dev/sm8750usb on port 1
  uint32_t poke;      // sm8750-usb-poke=1: the monitor may write physical addresses
  uint32_t replay;    // sm8750-usb-replay: 1 (default) the first open replays the retained log, a later one resumes where the last
                      // session stopped; 2 every open replays it; 0 every session starts from now
  uint32_t phyread;   // sm8750-usb-phyread: 1 (default) read the M31 PHY in the probe
  uint32_t spmi;      // sm8750-usb-spmi: 1 (default) read the repeater over SPMI in the probe
  uint32_t pid;       // sm8750-usb-pid: USB product ID
  uint32_t trace;     // sm8750-usb-trace: events logged one by one after each bus reset (default 400, 0 off)
  uint32_t hid;       // sm8750-usb-hid=1: a keyboard and a pointer for macOS, driven from the Mac over a third port (piano input)
  uint32_t hidHold;   // sm8750-usb-hid-hold=MS: keys/buttons still down this long after the last command are released (default 3000)
  uint32_t net;       // sm8750-usb-net=1: a CDC-NCM network function after the ports, an Ethernet interface for macOS (Sm8750UsbNet)
  uint32_t netTxFlow; // sm8750-usb-net-txflow=1: stall and retry TX when the frame ring fills (default 0)
  uint32_t netFifo;   // sm8750-usb-net-fifo: 1 (default) the TX FIFO plan for the endpoints in use, 0 keep the sizes the reset left
  uint32_t ss;        // sm8750-usb-ss=1: bring up QMP USB3 Combo PHY v8 for USB 3.0 SuperSpeed (5 Gbps); safe HS fallback on failure
  uint32_t irq;       // sm8750-usb-irq=1: the core's interrupt (SPI 133) wakes the USB thread (default 0: polled, adaptive)
  uint32_t idle;      // sm8750-usb-idle: 1 (default) the adaptive wait (UsbIdle.h), 0 the old loop (1 ms after every quiet pass)
  uint32_t handoff;   // sm8750-usb-handoff=1: Sm8750UsbHost may borrow the controller for host mode (UsbHandoff.h; default 0)
  sm8750usb::cold::Mode cold;    // sm8750-usb-cold=0|1|auto: the inherited state only, always the cold start, or by the inherited state (default)
  bool coldKnown;     // false: sm8750-usb-cold had a value other than 0, 1, auto (then auto)
  uint32_t coldSteps; // sm8750-usb-cold-steps=MASK: the cold start's optional parts (UsbCold.h kStep*, default 0x17)
  uint32_t coldSim;   // sm8750-usb-cold-sim=MASK: the test hook, before the decision (UsbCold.h kSim*, default 0)
  uint32_t coldWait;  // sm8750-usb-cold-wait=S: no bus reset this long after RUN_STOP: a cold start (default 15, 0: no link watch)
  uint32_t wedgeSim;  // sm8750-usb-wedge-sim=N: the test hook of the controller recovery: 5 s after wake N the gadget is marked wedged
                      // as a timed-out endpoint command would mark it (USB-WEDGE.md; default 0, never in the daily arguments)
  bool baldur;        // SM8850 (baldur): baldur-usb / baldur-usbhost / baldur-battery or DT compatible lenovo,baldur / qcom,kaanapali
  int32_t usbPort;    // baldur-usb-port: 0=bottom USB3.2+DP, 1=side USB2.0, -1=auto (leave mux as found / host-managed)
};

// Explicit ldr/str: every store comes from a general register, never wzr (Qualcomm's trapped SMMU registers need that).
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};

enum : uint32_t { kAskNone = 0, kAskOff = 1, kAskOn = 2 };

struct Ring {
  uint8_t *buf;
  uint32_t size, head, tail;   // size: a power of two
  uint64_t dropped;
  uint32_t used() const { return head - tail; }
  uint32_t space() const { return size - used(); }
  uint32_t put(const uint8_t *s, uint32_t n)
  {
    if (n > space()) { dropped += n - space(); n = space(); }
    for (uint32_t i = 0; i < n; ++i) buf[(head + i) & (size - 1)] = s[i];
    head += n;
    return n;
  }
  uint32_t get(uint8_t *d, uint32_t n)
  {
    if (n > used()) n = used();
    for (uint32_t i = 0; i < n; ++i) d[i] = buf[(tail + i) & (size - 1)];
    tail += n;
    return n;
  }
};

struct HidCounters {                    // counts only: what was typed is never kept or logged
  uint32_t commands, keyboard, consumer, pointer, releases, autoReleases, errors, sendErrors;
};

struct LogTail {
  Region map;
  const volatile uint32_t *hdr;
  const volatile uint8_t *data;
  uint32_t cap, startWord, sizeWord;
  bool ok, msgbuf;
  sm8750usb::LogCursor cur;
  uint64_t lostShown;   // cur.lost as last reported on the console

  uint32_t start() const
  {
    if (msgbuf) return msgbufp ? uint32_t(msgbufp->msg_bufx) % cap : 0;
    return hdr[startWord] % cap;
  }
  uint32_t size() const
  {
    if (msgbuf) return cap;
    const uint32_t s = hdr[sizeWord];
    return s > cap ? cap : s;
  }
  uint8_t at(uint32_t i) const { return msgbuf ? uint8_t(msgbufp->msg_bufc[i]) : data[i]; }
};

// Shared state
extern Args gArgs;
extern Region gGccUsb, gGccQusb, gGccPhy, gGccPll, gGccVote, gTcsrUsb2, gTcsrUsb3, gDwc, gQs, gM31, gSmmu, gSpmiCore, gSpmiCnfg, gSpmiObs,
              gSpmiV8Map, gSpmiV8Bus0, gSpmiV8Bus1, gTlmm61, gTlmm30, gQmp, gQmpTcsr3;
extern bool gCoreClocked;
extern uint32_t gSnpsId;
extern IOBufferMemoryDescriptor *gDma;
extern IOMemoryMap *gDmaMap;
extern uint8_t *gDmaVa;
extern uint64_t gDmaPa;
extern IOLock *gLock;
extern volatile uint32_t gRoleSeen, gRoleRefused, gRoleRefusedFirst;
extern sm8750irq::Waiter gWake;
extern sm8750irq::SpiLine gIrqLine;
extern sm8750irq::MissGuard gIrqMiss;
extern volatile uint32_t gIrqTaken;
extern bool gIrqMode;
extern sm8750usb::UsbTier gTier;
extern IOLock *gSleepLock;
extern sm8750usb::UsbSleep gSleep;
extern uint32_t gSleepAsk, gSleepSeq, gSleepDone;
extern volatile uint32_t gColdAsk;
extern uint64_t gColdAskAtMs;
extern Ring gTx[sm8750usb::kPorts], gRx1, gRx2, gNotes;
extern volatile bool gHidReleaseWanted;
extern Sm8750UsbHID *gHidDevice[2];
extern HidCounters gHid;
extern uint16_t gLines[sm8750usb::kPorts];
extern bool gLive, gEcho;
extern volatile bool gAbort;
extern LogTail gLog;
extern volatile int gRewindRequest;
extern struct selinfo gSelRead, gSelWrite;
extern bool gUserOpen;
extern bool gRunning;
extern sm8750usb::DomainOwner gDomain;
extern sm8750usbhost::IdentityPlan gIdentity;
extern sm8750usbhost::IdentityTxn gIdentityTx;
extern smmudram::Map gDram;
extern uint64_t gIdentityPa;
extern bool gIdentityQuiesced;
extern volatile uint32_t gDomainConfigured, gDomainNet;
extern sm8750usb::cold::Watch gWatch;
extern sm8750usb::cold::Result gColdLast;
extern uint32_t gColdReasons;
extern bool gColdRan;
extern unsigned gWedgeTotal;
extern uint64_t gWedgeSimAtMs;

// Core helpers (Sm8750Dwc3.cpp)
uint32_t bootArg(const char *name, uint32_t fallback);
bool mapRegion(Region &r, uint64_t pa, uint64_t bytes, IOOptionBits cache = kIOMapInhibitCache);
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void stage(int32_t value, const char *what);
uint64_t nowNs();
uint32_t coreRd(uint32_t off);
void coreWr(uint32_t off, uint32_t v);
void usbKick();
bool ringAlloc(Ring &r, uint32_t size);

// Console, monitor & /dev/sm8750usb (Dwc3Console.cpp)
void noteLater(const char *line);
void noteThread(void *, wait_result_t);
void consoleWrite(const char *s, size_t n, bool wait);
void cprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void cnotice(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void logInit();
void consoleClosed();
void logSync();
bool logPump();
void monitorThread(void *, wait_result_t);
void consoleInput(const uint8_t *s, unsigned n);
void shellThread(void *, wait_result_t);
void usbStatus();

// Hardware probe, SMMU, PHY & cold-start kernel side (Dwc3HwCold.cpp)
uint32_t gcc(uint32_t off);
void gccWrite(uint32_t off, uint32_t v);
bool clocksOn(uint32_t gdsc, uint32_t master, uint32_t cfgNoc, uint32_t aggre);
bool glueClocked();
bool qsWrite(uint32_t offset, uint32_t value);
bool probeClocks();
void probeCore();
void probePhy();
void probeRepeater();
uint32_t smmuRead(uint32_t off);
sm8750usb::SmmuPlan probeSmmu();
bool identityVerify();
bool identitySetup();
bool smmuSetup();
bool enableClocks();
void phyInit();
void selectUtmi();
bool startSuperSpeedPhy();
bool sessionValid(bool on);
bool dmaAlloc();
bool lockTake(volatile uint32_t *word, uint32_t steps, uint32_t *waits);
void lockGive(volatile uint32_t *word);
int coldRailVote(unsigned i, uint16_t mv, bool enable);
int coldSpmiRead(uint16_t ppid, uint8_t reg, uint8_t *v);
int coldSpmiOwner(uint16_t ppid);
int coldSpmiWrite(uint16_t ppid, uint8_t reg, uint8_t v);
sm8750usb::cold::TypeC coldTypec();
bool coldMap();
void baldurSelectUsbPort(int32_t port);
bool coldDecide(uint32_t sim);

// HID input (Dwc3Hid.cpp)
void hidThread(void *, wait_result_t);
bool publishHid(IOService *owner);

// The gadget's Hal
struct KernelHal {
  uint32_t rd(uint32_t off) { return coreRd(off); }
  void wr(uint32_t off, uint32_t v) { coreWr(off, v); }
  void barrier() { dsb(); }
  void udelay(unsigned us)
  {
    if (us >= 1000) IOSleep(us / 1000);
    else IODelay(us);
  }
  uint64_t nowUs() { return nowNs() / 1000; }
  uint8_t *dma() { return gDmaVa; }
  uint64_t dmaPhys() { return gDmaPa; }
  unsigned txFill(unsigned port, uint8_t *dst, unsigned cap)
  {
    uint8_t tmp[512];
    unsigned total = 0;
    IOLockLock(gLock);
    while (total < cap && gTx[port].used()) {
      const uint32_t n = gTx[port].get(tmp, cap - total < sizeof tmp ? cap - total : uint32_t(sizeof tmp));
      for (uint32_t i = 0; i < n; ++i) dst[total + i] = tmp[i];
      total += n;
    }
    IOLockUnlock(gLock);
    if (port == 1 && total) {
      wakeup(&gTx[1]);
      selwakeup(&gSelWrite);
    }
    return total;
  }
  unsigned rxSpace(unsigned port)
  {
    if (port == sm8750usb::kPortConsole) return 1u << 20;
    IOLockLock(gLock);
    const unsigned n = port == sm8750usb::kPortInput ? gRx2.space() : gRx1.space();
    IOLockUnlock(gLock);
    return n;
  }
  void rxData(unsigned port, const uint8_t *src, unsigned len)
  {
    for (unsigned at = 0; at < len;) {
      uint8_t tmp[512];
      const unsigned n = len - at < sizeof tmp ? len - at : unsigned(sizeof tmp);
      for (unsigned i = 0; i < n; ++i) tmp[i] = src[at + i];   // out of the DMA buffer first
      at += n;
      if (port == sm8750usb::kPortConsole) { consoleInput(tmp, n); continue; }
      IOLockLock(gLock);
      if (port == sm8750usb::kPortInput) {   // commands for the HID thread; never logged
        gRx2.put(tmp, n);
        IOLockWakeup(gLock, &gRx2, false);
      } else if (gUserOpen) {
        gRx1.put(tmp, n);
      }
      IOLockUnlock(gLock);
    }
    if (port == sm8750usb::kPortPipe) {
      wakeup(&gRx1);
      selwakeup(&gSelRead);
    }
  }
  void lineState(unsigned port, uint16_t state)
  {
    const bool opened = (state & 1) && !(gLines[port] & 1), closed = !(state & 1) && (gLines[port] & 1);
    if (port == sm8750usb::kPortConsole && closed) consoleClosed();   // before the queue is dropped: its bytes are sent again next time
    IOLockLock(gLock);
    gLines[port] = state;
    if (opened) gTx[port].head = gTx[port].tail;   // nothing stale from an earlier session
    IOLockUnlock(gLock);
    note("port %u %s (DTR/RTS %x)", port, state & 1 ? "opened" : "closed", state);
    if (port == sm8750usb::kPortConsole && opened) {
      // The boot's first session replays the retained log (sm8750-usb-replay=1, the default; 2: every session does); a later one
      // resumes where the last stopped, so a host that reconnects gets each line once (desk1, usb-device-debug.md section 18).
      const sm8750usb::LogCursor::Start how = gLog.ok ? gLog.cur.open(gArgs.replay != 0, gArgs.replay == 2) : sm8750usb::LogCursor::Start::now;
      if (how == sm8750usb::LogCursor::Start::resume)
        cnotice("\nSm8750Dwc3: baldur kernel console on USB (sm8750-usb=%u), session %u: the log resumes where the last session stopped "
                "(%llu bytes; a few lines may repeat). Type 'help'.\n", gArgs.level, gLog.cur.sessions,
                (unsigned long long)gLog.cur.behind());
      else
        cnotice("\nSm8750Dwc3: baldur kernel console on USB (sm8750-usb=%u)%s. Type 'help'.\n", gArgs.level,
                how == sm8750usb::LogCursor::Start::replay ? "; the retained boot log follows" : "");
      gLive = true;
    }
    if (port == sm8750usb::kPortInput && !(state & 1)) {   // nothing stays pressed once the Mac's end is gone
      IOLockLock(gLock);
      gHidReleaseWanted = true;
      IOLockWakeup(gLock, &gRx2, false);
      IOLockUnlock(gLock);
    }
    if (port == sm8750usb::kPortPipe) {
      wakeup(&gTx[1]);
      selwakeup(&gSelWrite);
      if (opened && !gArgs.shell) {
        static const char msg[] = "Sm8750Dwc3: port 1 is the user pipe; boot with sm8750-usb-shell=1 to get /dev/sm8750usb\r\n";
        IOLockLock(gLock);
        gTx[1].put(reinterpret_cast<const uint8_t *>(msg), sizeof msg - 1);
        IOLockUnlock(gLock);
      }
    }
  }
  // BaldurPower's word (UsbcPresence), on IOResources once its worker runs: until then, and without it, nothing is known.
  bool usbcEmpty(uint32_t *detaches)
  {
    uint32_t w;
    baldurpower::UsbcPresence::read(&w);
    *detaches = baldurpower::UsbcPresence::detaches(w);
    return baldurpower::UsbcPresence::empty(w);
  }
  // Awake only: in a sleep's kept state the change waits for the wake's takeover to have set the override.
  bool sessionOverride(bool on)
  {
    if (gSleep.state() != sm8750usb::SleepState::awake) return false;
    sessionValid(on);
    return true;
  }
  // The network function (sm8750-usb-net=1): Sm8750UsbNet.cpp's queues and link.
  unsigned netTxNext(uint8_t *dst, unsigned room) { return sm8750net::txNext(dst, room); }
  unsigned netRxSpace() { return sm8750net::rxSpace(); }
  bool netRxFrame(const uint8_t *src, unsigned len) { return sm8750net::rxFrame(src, len); }
  void netRxDone() { sm8750net::rxDone(); }
  void netLink(bool up, uint32_t bitsPerSecond)
  {
    sm8750net::link(up, bitsPerSecond);
    note("net: the Mac %s the NCM data interface", up ? "selected" : "left");
  }
  __attribute__((format(printf, 2, 3))) void note(const char *fmt, ...)
  {
    char line[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    noteLater(line);
  }
};

extern KernelHal gHal;
extern sm8750usb::Gadget<KernelHal> gGadget;
constexpr unsigned kWedgeTries = sm8750usb::Gadget<KernelHal>::kRecoveryTries;

// UsbCold.h's Hal. Before RUN_STOP its lines go straight to IOLog (as the takeover's); the USB thread is the only caller (and start()
// at sm8750-usb=1, read only).
using ColdTypeC = sm8750usb::cold::TypeC;
struct ColdHal {
  uint32_t gcc(uint32_t off) { return dwc3_internal::gcc(off); }
  void gccWrite(uint32_t off, uint32_t v) { dwc3_internal::gccWrite(off, v); }
  uint32_t tcsr() { return rd32(gTcsrUsb2.va); }
  void tcsrWrite(uint32_t v)
  {
    wr32(gTcsrUsb2.va, v);
    dsb();
  }
  uint32_t core(uint32_t off) { return coreRd(off); }
  void coreWrite(uint32_t off, uint32_t v)
  {
    coreWr(off, v);
    dsb();
  }
  uint32_t m31(uint32_t off) { return rd32(gM31.va + off); }
  void m31Write(uint32_t off, uint32_t v)
  {
    wr32(gM31.va + off, v);
    dsb();
  }
  uint32_t qs(uint32_t off) { return rd32(gQs.va + off); }
  bool qsWrite(uint32_t off, uint32_t v) { return dwc3_internal::qsWrite(off, v); }
  int spmiRead(uint16_t ppid, uint8_t reg, uint8_t *v) { return coldSpmiRead(ppid, reg, v); }
  int spmiWrite(uint16_t ppid, uint8_t reg, uint8_t v) { return coldSpmiWrite(ppid, reg, v); }
  int spmiOwner(uint16_t ppid) { return coldSpmiOwner(ppid); }
  int railVote(unsigned rail, uint16_t mv, bool enable) { return coldRailVote(rail, mv, enable); }
  bool voteLock(bool take)
  {
    if (!take) {
      lockGive(&sm8750_gcc_vote_owner);
      return true;
    }
    uint32_t waits = 0;
    if (lockTake(&sm8750_gcc_vote_owner, 5000, &waits)) return true;
    note("cold: the GCC vote lock stayed held by %#x for 50 ms: GPLL0's vote bit is set anyway (only ever set)",
         __atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE));
    return false;
  }
  bool gpio61(uint32_t *cfg, uint32_t *io)
  {
    if (gArgs.baldur || !mapRegion(gTlmm61, sm8750hw::kTlmmGpio61, 8)) return false;
    *cfg = rd32(gTlmm61.va);
    *io = rd32(gTlmm61.va + 4);
    return true;
  }
  ColdTypeC typec() { return coldTypec(); }
  void udelay(unsigned us)
  {
    if (us >= 1000) IOSleep(us / 1000);
    else IODelay(us);
  }
  void cold(int step) { sm8750_dwc3_cold = step; }
  __attribute__((format(printf, 2, 3))) void note(const char *fmt, ...)
  {
    va_list ap;
    va_start(ap, fmt);
    baldur_log::vlogf("Sm8750Dwc3: ", fmt, ap);
    va_end(ap);
  }
};

}  // namespace dwc3_internal
