// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal header shared across NativeUfs translation units.
#pragma once

#include <IOKit/IOService.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <sys/sysctl.h>
#include <sys/reboot.h>
#include <sys/mount.h>
#include <sys/errno.h>
#include <stdarg.h>
#include <LogLine.h>
#include "Baldur.h"
#include "BaldurSlotSwitch.h"
#include "RootDiagnostics.h"
#include "RootUnmap.h"
#include "SmmuTakeover.h"
#include <Sm8750SmmuLock.h>

extern "C" {
extern volatile uint32_t native_ufs_slots;
extern volatile uint32_t native_ufs_list_mode;
extern const char *volatile native_ufs_root_failure;
extern volatile uint64_t native_ufs_store_rd_ops, native_ufs_store_rd_ticks;
extern volatile uint64_t native_ufs_store_wr_ops, native_ufs_store_wr_ticks;
extern volatile uint64_t native_ufs_store_sync_ops, native_ufs_store_sync_ticks;
extern volatile uint64_t native_ufs_store_max_ticks;
int native_ufs_dme_get (uint32_t attribute, uint32_t selector, uint32_t *value);
int native_ufs_part_find (const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
}

class NativeUfs : public IOService {
  OSDeclareDefaultStructors (NativeUfs)
  bool startRoot (IOService *provider);
  bool fPowerJoined = false;   // UniXNU-piano: in the power tree (native-ufs-suspend=1, RootPower.h)
  bool fPowerSeenOn = false;   // the first setPowerState(on) came (an off before it is no system sleep)
  void joinPower (void);
public:
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
  IOReturn setPowerState (unsigned long state, IOService *device) override;
  IOReturn setProperties (OSObject *properties) override;
  void cancelSleep (void);   // UniXNU-piano: native-ufs-suspend-cancel=1 (RootPower.h ufsCancelWanted)
};

static inline uint32_t read32 (uintptr_t base, unsigned offset)
{
  return *reinterpret_cast<volatile uint32_t *> (base + offset);
}

static inline void write32 (uintptr_t base, unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *> (base + offset) = value;
}

namespace nativeufs_internal {

struct StoreGeometry {
  uint64_t entriesLba;
  uint32_t headerCrc, entriesCrc, entryCount;
};

extern UfsRootDiagnostics gRootDiagnostic;
extern bool gRootDiagnosticEnabled;
extern volatile int gRootOutcome;
extern StoreGeometry gStoreGeometry;
extern bool gLayoutReady;
extern IOLock *gSlotSwitchLock;

inline void rootStage (const char *stage)
{
  gRootDiagnostic.stage = stage;
  IOLog ("NativeUfs: stage %s\n", stage);
}

// SMMU and low-level mapping helpers (NativeUfsSmmu.cpp)
uintptr_t mapPhys (uint64_t phys, uint64_t length, OSSharedPtr<IOMemoryMap> &keep);
void cacheClean (const void *start, size_t length);
void configureStorageStream (uint16_t stream, OSSharedPtr<IOMemoryMap> &keep, uint32_t *report,
                             uint64_t dma, uint64_t bytes);

// Store / diagnostics helpers (NativeUfsStore.cpp)
bool layoutReady ();
unsigned storeMode ();
void storeAccount (volatile uint64_t *ops, volatile uint64_t *ticks, uint64_t t0);
void rootDiagnosticFailure (const char *reason);
void perfLinkLine ();

// Fault-test, baldur_diag, and slot-switch / restart menu (NativeUfsDiagSlot.cpp)
void registerFaultTest ();
void registerBaldurDiag ();

// Bridge hooks implemented in NativeUfs.cpp into the core transport/command/power state
bool hostIsReady ();
bool hostIsDown ();
bool hostIsTransportBlocked ();
bool hostIsZeroCopy ();
uint64_t hostDmaLimit ();
uint32_t hostReadHc32 (unsigned offset);
uint32_t hostXferMaxBlocks ();
bool hostAllowedDataBounds (uint64_t *first, uint64_t *last);
bool hostAllowedDataFits (uint64_t blocks);
uint64_t hostStoreRegionFirst ();
uint64_t hostStoreRegionBlocks ();
void hostSetStoreRegion (uint64_t first, uint64_t blocks);
uint64_t hostStoreUnmapFloor ();
void hostSetStoreUnmapFloor (uint64_t floor);
uint64_t hostAllowedDiagFirst ();
void hostSetAllowedDiag (uint64_t first, uint64_t last);
IOReturn bridgeRead4k (uint8_t lun, uint64_t lba, uint32_t blocks, void *dst);
IOReturn bridgeWrite4k (uint8_t lun, uint64_t lba, uint32_t blocks, const void *src, bool fua);
IOReturn bridgeStoreSubmitAsync (bool write, bool fua, uint64_t lba, uint32_t blocks, void *buf,
                                 void (*cb) (void *ctx, int ok, bool live), void *ctx);
int bridgeStoreSubmitPagesBatchAsync (bool write, bool fua, uint64_t lba, uint32_t blocks,
                                      IOMemoryDescriptor *md, uint64_t baseOffset,
                                      void (*cb) (void *ctx, int ok, bool live), void *ctx);
IOReturn bridgeSyncCache ();
IOReturn bridgeSyncCacheLun (uint8_t lun);
IOReturn bridgeScsiReadShort (uint8_t lun, const uint8_t *cdb, unsigned length, uint32_t maxBytes,
                              void *dst, uint32_t *actual, uint32_t *scsi);
IOReturn bridgeUnmap4k (uint64_t lba, uint32_t blocks, uint32_t *scsi);
int bridgeDmeGet (uint32_t attribute, uint32_t selector, uint32_t *value);
void bridgeSlotStats (uint32_t *slots, uint32_t *peak, uint64_t *waits);
void bridgePerfSnapshot (uint64_t out[6]);
bool bridgeLun4GptWriteArm (const baldur_slot::Lun4WriteRanges &ranges);
void bridgeLun4GptWriteDisarm ();
IOReturn bridgeWriteLun4Gpt4k (uint64_t lba, uint32_t blocks, const void *src);
IOReturn bridgeQueryReadAttr (uint8_t idn, uint32_t *value);
bool bridgeRestartStorageReady ();
int bridgeRunFaultTest ();
uint32_t bridgeCrc32 (const uint8_t *data, size_t length, bool zeroChecksumField);
bool bridgeRangeFitsRead10 (uint64_t lba, uint64_t blocks);

}  // namespace nativeufs_internal
