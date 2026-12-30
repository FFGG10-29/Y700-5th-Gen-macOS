// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <Sm8750AdspContract.h>
#include <Sm8750BitI2c.h>
#include <Sm8750PowerContract.h>
#include <stdint.h>
#include <string.h>
#include "../display/NativeGopDisplay/BeamPacer.h"   // the scan position NativeGopDisplay asks for
#include "BaldurDpEngine.h"
#include "BaldurDpSleep.h"

namespace baldurdp_hal {

// Gunyah EL2 requires ISV=1 (no pre/post-index writeback) on any trapped MMIO load/store.
__attribute__((noinline)) uint32_t mmioRd32(volatile uint8_t *base, uint32_t off);
__attribute__((noinline)) void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v);

struct MmRegion {
  IOMemoryMap *map = nullptr;
  volatile uint8_t *va = nullptr;
  uint32_t size = 0;

  bool open(uint64_t phys, uint32_t bytes);
  void close();

  uint32_t rd(uint32_t off) const { return (va && off + 4u <= size) ? mmioRd32(va, off) : 0u; }
  void wr(uint32_t off, uint32_t v) const
  {
    if (va && off + 4u <= size) mmioWr32(va, off, v);
  }
};

// Burst-muxed TLMM GPIO pin matching BaldurBacklight's safe GENI-shared open-drain I2C discipline:
// pins are only muxed to GPIO for the duration of a single I2C transaction and restored immediately.
struct TlmmPin {
  IOMemoryMap *map = nullptr;
  volatile uint8_t *va = nullptr;
  uint32_t original = 0, output = 0, released = 0;
  bool owned = false;

  bool acquire(unsigned gpio);
  void mux();
  void restore();
  void drive(bool release);
  bool sample() const;
  void close();
};

struct BaldurKernelHal {
  MmRegion gcc, tcsr, dispcc, qmp, dp, mdss, vbif, smmu;
  TlmmPin sda, scl;
  sm8750i2c::BitI2c i2c;
  bool i2cReady = false;
  bool smmuReady = false;

  bool init();
  void close();

  uint32_t rdGcc(uint32_t off) const { return gcc.rd(off); }
  void wrGcc(uint32_t off, uint32_t v) const { gcc.wr(off, v); }
  uint32_t rdTcsr(uint32_t off) const { return tcsr.rd(off); }
  void wrTcsr(uint32_t off, uint32_t v) const { tcsr.wr(off, v); }
  uint32_t rdDispCc(uint32_t off) const { return dispcc.rd(off); }
  void wrDispCc(uint32_t off, uint32_t v) const { dispcc.wr(off, v); }
  uint32_t rdQmp(uint32_t off) const { return qmp.rd(off); }
  void wrQmp(uint32_t off, uint32_t v) const { qmp.wr(off, v); }
  uint32_t rdDpAhb(uint32_t off) const { return dp.rd(off); }
  void wrDpAhb(uint32_t off, uint32_t v) const { dp.wr(off, v); }
  uint32_t rdDpAux(uint32_t off) const { return dp.rd(0x0200u + off); }
  void wrDpAux(uint32_t off, uint32_t v) const { dp.wr(0x0200u + off, v); }
  uint32_t rdDpLink(uint32_t off) const { return dp.rd(0x1000u + off); }
  void wrDpLink(uint32_t off, uint32_t v) const { dp.wr(0x1000u + off, v); }
  uint32_t rdDpP0(uint32_t off) const { return dp.rd(0x2000u + off); }
  void wrDpP0(uint32_t off, uint32_t v) const { dp.wr(0x2000u + off, v); }
  uint32_t rdMdss(uint32_t off) const { return mdss.rd(off); }
  void wrMdss(uint32_t off, uint32_t v) const { mdss.wr(off, v); }
  uint32_t rdVbif(uint32_t off) const { return vbif.rd(off); }
  void wrVbif(uint32_t off, uint32_t v) const { vbif.wr(off, v); }
  bool hasSmmu() const { return smmuReady; }
  bool readSmmu(uint32_t off, uint32_t &word) const;
  bool readSmmuPte(uint64_t phys, uint64_t &desc) const;
  bool displayAccessible() const;
  uint32_t rdSmmu(uint32_t off) const { return smmuReady ? smmu.rd(off) : 0u; }
  void wrSmmu(uint32_t off, uint32_t v) const
  {
    if (smmuReady) smmu.wr(off, v);
  }

  bool i2cReadReg(uint8_t addr, uint8_t reg, uint8_t &val);
  bool i2cWriteReg(uint8_t addr, uint8_t reg, uint8_t val);
  void delayUs(unsigned us);
};

}  // namespace baldurdp_hal

// Lightweight POD exported through callPlatformFunction("BaldurDpGetState") for display consumers.
struct BaldurDpPublicState {
  uint32_t level;
  uint32_t status;
  uint32_t hpd;
  uint32_t altMode;
  uint32_t lanes;
  uint32_t rateKhz;
  uint32_t modeWidth;
  uint32_t modeHeight;
  uint32_t modePixelHz;
  uint32_t modeCount;
  uint32_t edidBytes;
};

class Sm8750Dp : public IOService {
  OSDeclareDefaultStructors(Sm8750Dp)

  sm8750dp::PortState ports[sm8750dp::kPorts]{};
  bool baldurMode = false;
  uint32_t baldurLevel = 0;
  bool baldurTpg = false;
  bool baldurRgb10 = false;
  uint32_t serviceId = 0;
  uint32_t nextOwnerId = 0;

  baldurdp_hal::BaldurKernelHal hal{};
  sm8750dp::baldur::BaldurDpEngine<baldurdp_hal::BaldurKernelHal> engine{};
  bool engineAttached = false;

  IOLock *queueLock = nullptr;
  IOLock *workLock = nullptr;
  thread_call_t workCall = nullptr;
  IONotifier *sleepNotifier = nullptr;
  sm8750dp::baldur::BaldurDpSleep sleepPm{};
  bool lastLinkActive = false;
  sm8750dp::baldur::PortQueue portQueue{};
  uint32_t totalEvents = 0, droppedEvents = 0;
  bool initialSurveyPending = false;

  // External display consumer subscription (protected by queueLock, ALWAYS delivered outside workLock & queueLock).
  sm8750dp::baldur::DisplaySubscription subscription{};
  bool displayCatchupPending = false;
  bool powerJoined = false;
  bool powerOff = false;

  static IOReturn sleepWakeEntry(void *target, void *, UInt32 messageType, IOService *,
                                 void *messageArgument, vm_size_t);
  static void event(void *ctx, const Sm8750PortEvent *raw);
  static void workerEntry(thread_call_param_t p0, thread_call_param_t);

  void deliverNotice(const sm8750dp::baldur::DisplaySubscription::Notice &notice);
  void waitSubscriptionDrained();
  void notifyDisplayIfChanged(bool forceCatchup);
  void processPendingWork();

  static void formatPhyDump(const sm8750dp::baldur::PhyDumpSnapshot &pd, char *buf, size_t cap);
  void setStrProperty(const char *key, const char *val);
  void publishState();

 public:
  bool start(IOService *provider) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                void *param1, void *param2, void *param3, void *param4) override;
  IOReturn setPowerState(unsigned long state, IOService *) override;
  void stop(IOService *provider) override;

 private:
  void cleanupResources();
};
