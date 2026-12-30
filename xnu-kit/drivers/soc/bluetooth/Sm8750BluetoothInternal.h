// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal cross-translation-unit declarations for Sm8750Bluetooth.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#if __has_include(<new>)
#include <new>
#else
// The kernel has no <new>: XNU's own forward declaration (libkern/c++/safe_allocation.h).
void *operator new(size_t, void *) noexcept;
#endif
#include <BaldurUnitSeed.h>
#include <Sm8750PowerContract.h>
#define SM8750_WCN_RAILS_KERNEL
#include <Sm8750WcnRails.h>
#include "BtBringup.h"
#include "Address.h"
#include "qbt_transport.h"
#include <sys/errno.h>
#include "BtFirmware.h"
#include "BtRpmh.h"
#include "BaldurBtHciShim.h"
#include "BaldurBtUartIrq.h"
#include "GeniUart.h"
#include "HciH4.h"
#include "QcaCodec.h"
#include "SpmiObserver.h"

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
extern volatile int32_t sm8750_bt_stage;
}

namespace sm8750bt_internal {

struct Args {
  bool enabled;
  bool baldur;
  uint32_t delay;
};

struct BtEn {
  bool mapped = false, v7 = false, found = false, read = false;
  int apid = -1;
  uint32_t owner = 0, version = 0, count = 0;
  uint8_t type = 0, subtype = 0, status1 = 0, rtSts = 0;
  uint8_t regs40[7] = {};   // MODE_CTL, DIG_VIN, DIG_PULL, DIG_IN, DIG_OUT_SOURCE, DIG_OUT, EN_CTL
  const char *why = "";
};

struct WindowMap {
  const char *name;
  IOMemoryMap *map;
  uintptr_t va;
};

// Explicit ldr/str, as the other piano kexts.
static inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
static inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
static inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// Core state and helpers (Sm8750Bluetooth.cpp)
extern Args gArgs;
extern unsigned gPageCount;
extern unsigned gMapFailures;
extern uint64_t gLoads;
extern sm8750bt::Bringup gB;
extern uint8_t gNvm[sm8750bt::kNvmMaxBytes];

uint32_t bootArg(const char *name, uint32_t fallback);
void readArgs();
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void stage(int32_t value, const char *what);
uint64_t nowUs();
uint32_t load(uint64_t pa);
void unmapAll();

// Hardware / SPMI / WCN rails / firmware / address layer (Sm8750BluetoothHw.cpp)
extern unsigned gSpmiReads;
extern BtEn gBtEn;
extern WindowMap gWin[sm8750bt::kWinCount];
extern Sm8750WcnKernelRails gWcn;
extern volatile bool gAbort;
extern const sm8750bt::Hw gHw;
extern const sm8750bt::FwIo gFwIo;
extern uint8_t gAddress[6];

BtEn readBtEn();
bool mapWindows();
void writeSummary(const char *level);
bool hwCancelled(void *);
void fwDrop();
bool readAddress();
sm8750bt::Options bringupOptions(unsigned level, bool haveAddress);

// Survey and bring-up reporting (Sm8750BluetoothReport.cpp)
void reportClocks(const sm8750bt::Clocks &c);
void reportPins(const sm8750bt::Pins &p);
void reportSe(const sm8750bt::Se &s, const sm8750bt::Clocks &c);
void reportSmmu(const sm8750bt::SmmuStream &m);
void reportBtEn(const BtEn &b);
int btEnLevel(const BtEn &b);
bool codecSelfCheck(char *line, size_t size);
void reportPower(const sm8750bt::PowerState &s);
void reportUart(const sm8750bt::UartState &u, const sm8750bt::Port &p);
void reportSetup(const sm8750bt::SetupResult &r, const sm8750bt::Port &p, bool haveAddress);

}  // namespace sm8750bt_internal
