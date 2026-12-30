// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fault-injection sysctl, baldur_diag NVRAM writer, and A/B slot-switch / restart menu for NativeUfs.
#include "NativeUfsInternal.h"
#include "../../common/privilege/CallerPrivilege.h"

namespace nativeufs_internal {

IOLock *gSlotSwitchLock = nullptr;

static int sysctlFaultTest (struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = 0;
  const int err = sysctl_handle_int (oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 1) return EINVAL;
  return bridgeRunFaultTest ();
}

void registerFaultTest ()
{
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int (CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "native_ufs_fault_test";
  oid.oid_handler = sysctlFaultTest;
  oid.oid_fmt = "I";
  oid.oid_descr = "Test only (native-ufs-fault-test=1): 1 runs the UFS error handler's host reset with the queue drained";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid (&oid);
}

static constexpr uint32_t kBaldurDiagBlocks = 64U;   // 256 KiB at start of unused macos_nvram (sda16)
static constexpr uint32_t kBaldurDiagBytes = kBaldurDiagBlocks * 4096U;
static uint8_t *gBaldurDiagBuf = nullptr;
static uint32_t gBaldurDiagLen = 0;

static int b64Val (unsigned char c)
{
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

static int sysctlBaldurDiag (struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  const uint64_t diagFirst = hostAllowedDiagFirst ();
  char buf[1024];
  snprintf (buf, sizeof buf, "lba=%llu len=%u", (unsigned long long) diagFirst, gBaldurDiagLen);
  const int err = sysctl_handle_string (oidp, buf, sizeof buf, req);
  if (err || !req->newptr) return err;
  if (!hostIsReady () || hostIsDown () || !diagFirst) return ENXIO;
  if (!strcmp (buf, "RESET")) {
    if (!gBaldurDiagBuf) gBaldurDiagBuf = static_cast<uint8_t *> (IOMallocAligned (kBaldurDiagBytes, 4096));
    if (!gBaldurDiagBuf) return ENOMEM;
    bzero (gBaldurDiagBuf, kBaldurDiagBytes);
    gBaldurDiagLen = 0;
    return 0;
  }
  if (!strcmp (buf, "FLUSH")) {
    if (!gBaldurDiagBuf) return EINVAL;
    uint32_t rem = kBaldurDiagBlocks;
    uint64_t lba = diagFirst;
    const uint8_t *p = gBaldurDiagBuf;
    const uint32_t maxBlocks = hostXferMaxBlocks ();
    while (rem) {
      const uint32_t chunk = rem > maxBlocks ? maxBlocks : rem;
      if (bridgeWrite4k (0, lba, chunk, p, true) != kIOReturnSuccess) return EIO;
      lba += chunk;
      p += uint64_t (chunk) * 4096ULL;
      rem -= chunk;
    }
    IOLog ("NativeUfs: baldur_diag flushed %u bytes to macos_nvram LBA %llu\n",
           gBaldurDiagLen, (unsigned long long) diagFirst);
    return 0;
  }
  if (!gBaldurDiagBuf) return EINVAL;
  int vals[4];
  int nv = 0;
  int pad = 0;
  for (const char *s = buf; *s; ++s) {
    if (*s == '=') { vals[nv++] = 0; ++pad; }
    else {
      const int v = b64Val (static_cast<unsigned char> (*s));
      if (v < 0) continue;
      vals[nv++] = v;
    }
    if (nv == 4) {
      const uint32_t w = (uint32_t (vals[0]) << 18) | (uint32_t (vals[1]) << 12) | (uint32_t (vals[2]) << 6) | uint32_t (vals[3]);
      if (gBaldurDiagLen + 1 < kBaldurDiagBytes) gBaldurDiagBuf[gBaldurDiagLen++] = uint8_t ((w >> 16) & 0xff);
      if (pad < 2 && gBaldurDiagLen + 1 < kBaldurDiagBytes) gBaldurDiagBuf[gBaldurDiagLen++] = uint8_t ((w >> 8) & 0xff);
      if (pad < 1 && gBaldurDiagLen + 1 < kBaldurDiagBytes) gBaldurDiagBuf[gBaldurDiagLen++] = uint8_t (w & 0xff);
      nv = 0;
      pad = 0;
    }
  }
  return 0;
}

void registerBaldurDiag ()
{
  uint32_t lun = 0;
  uint64_t first = 0, blocks = 0;
  if (!native_ufs_part_find ("macos_nvram", &lun, &first, &blocks) || lun != 0 || blocks < kBaldurDiagBlocks) return;
  hostSetAllowedDiag (first, first + kBaldurDiagBlocks - 1);
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int (CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "baldur_diag";
  oid.oid_handler = sysctlBaldurDiag;
  oid.oid_fmt = "A";
  oid.oid_descr = "Write persistent diagnostic text to macos_nvram (sda16) for Android shell readback";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid (&oid);
  IOLog ("NativeUfs: baldur_diag ready on macos_nvram LBA %llu..%llu\n",
         (unsigned long long) first, (unsigned long long) (first + kBaldurDiagBlocks - 1));
}

static IOReturn slotStatusToIOReturn (baldur_slot::Status st)
{
  switch (st) {
    case baldur_slot::Status::Ok:
    case baldur_slot::Status::AlreadyArmed:
    case baldur_slot::Status::DryRunOk:
      return kIOReturnSuccess;
    case baldur_slot::Status::NotReady:
      return kIOReturnNotReady;
    case baldur_slot::Status::NotWritable:
      return kIOReturnNotWritable;
    case baldur_slot::Status::InvalidGpt:
      return kIOReturnInvalid;
    case baldur_slot::Status::NoMemory:
      return kIOReturnNoMemory;
    case baldur_slot::Status::IoError:
    case baldur_slot::Status::VerifyFailed:
      return kIOReturnIOError;
  }
  return kIOReturnError;
}

static baldur_slot::SlotIo slotIo ()
{
  baldur_slot::SlotIo io = {};
#if NATIVE_UFS_DATA_WRITES
  io.writesEnabled = true;
#else
  io.writesEnabled = false;
#endif
  io.read4k = [] (void *, uint8_t lun, uint64_t lba, uint32_t blocks, void *dst) -> bool {
    return bridgeRead4k (lun, lba, blocks, dst) == kIOReturnSuccess;
  };
  io.armLun4GptWrite = [] (void *, const baldur_slot::Lun4WriteRanges &ranges) -> bool {
    return bridgeLun4GptWriteArm (ranges);
  };
  io.disarmLun4GptWrite = [] (void *) {
    bridgeLun4GptWriteDisarm ();
  };
  io.writeLun4Gpt4k = [] (void *, uint64_t lba, uint32_t blocks, const void *src) -> bool {
    return bridgeWriteLun4Gpt4k (lba, blocks, src) == kIOReturnSuccess;
  };
  io.syncLun4 = [] (void *) -> bool {
    return bridgeSyncCacheLun (4) == kIOReturnSuccess;
  };
  io.queryBootLunEn = [] (void *, uint8_t *outVal) -> bool {
    uint32_t raw = 0;
    if (bridgeQueryReadAttr (baldur_slot::kUfsAttrBootLunEn, &raw) != kIOReturnSuccess) return false;
    *outVal = static_cast<uint8_t> (raw & 0xffu);
    return true;
  };
  io.alloc4k = [] (void *, size_t bytes) -> void * {
    return IOMallocAligned (bytes, 4096);
  };
  io.free4k = [] (void *, void *ptr, size_t bytes) {
    if (ptr) IOFreeAligned (ptr, bytes);
  };
  return io;
}

static baldur_slot::MenuRestart gMenuRestart;

static IOReturn menuPowerMessage (void *, void *, UInt32 type, IOService *, void *, vm_size_t)
{
  if (type == kIOMessageSystemPagingOff) {
    gMenuRestart.pagingOff (thread_tid (current_thread ()));
  } else if (type == kIOMessageSystemWillRestart) {
    gMenuRestart.willRestart (thread_tid (current_thread ()), get_system_inshutdown (),
                              vfs_shutdown_finished (), panic_active ());
  }
  return kIOReturnSuccess;
}

}  // namespace nativeufs_internal

using namespace nativeufs_internal;

extern "C" IONotifier *native_ufs_restart_notifier (IOService *disk)
{
  unsigned menu = 0;
  if (!PE_parse_boot_argn ("baldur-menu", &menu, sizeof (menu)) || menu != 1 || storeMode () != 2) return nullptr;
  IONotifier *notifier = nullptr;
  if (IOService::getPMRootDomain ()) notifier = registerPrioritySleepWakeInterest (menuPowerMessage, disk);
  disk->setProperty ("baldur-restart-menu", notifier ? "enabled" : "unavailable");
  IOLog ("NativeUfs: restart menu %s\n", notifier ? "enabled" : "unavailable");
  return notifier;
}

extern "C" void native_ufs_restart_after_sync (bool synced)
{
  if (panic_active () || !ml_get_interrupts_enabled () || !gSlotSwitchLock || !IOLockTryLock (gSlotSwitchLock)) return;
  if (!gMenuRestart.takeAfterSync (synced)) {
    IOLockUnlock (gSlotSwitchLock);
    return;
  }
  if (bridgeRestartStorageReady ()) {
    auto io = slotIo ();
    const auto result = baldur_slot::executeMenuOnce (io, false);
    char status[256];
    result.formatStatus (status, sizeof (status));
    IOLog ("NativeUfs: restart menu: %s\n", status);
  } else {
    IOLog ("NativeUfs: restart menu skipped, storage busy\n");
  }
  IOLockUnlock (gSlotSwitchLock);
}

IOReturn NativeUfs::setProperties (OSObject *properties)
{
  OSDictionary *dict = OSDynamicCast (OSDictionary, properties);
  if (!dict) return IOService::setProperties (properties);
  OSObject *reqObj = dict->getObject ("baldur-force-slot-a");
  if (!reqObj) return IOService::setProperties (properties);

  const bool isRoot = (callerPrivilege (current_task ()) == CallerPrivilege::Root);
  OSNumber *reqNum = OSDynamicCast (OSNumber, reqObj);
  const uint64_t reqVal = reqNum ? reqNum->unsigned64BitValue () : 0;
  const baldur_slot::RequestAction act = baldur_slot::judgeSlotRequest (true, isRoot, reqNum != nullptr, reqVal);
  if (act == baldur_slot::RequestAction::NotPrivileged) {
    IOLog ("NativeUfs: force-slot-a refused: caller is not root\n");
    return kIOReturnNotPrivileged;
  }
  if (act != baldur_slot::RequestAction::Execute && act != baldur_slot::RequestAction::DryRun) {
    return kIOReturnBadArgument;
  }
  if (!gSlotSwitchLock || hostIsTransportBlocked ()) {
    setProperty ("baldur-slot-a-status", "err(not-ready) reason=host-not-ready");
    return kIOReturnNotReady;
  }

  const bool dryRun = (act == baldur_slot::RequestAction::DryRun);
  auto io = slotIo ();
  IOLockLock (gSlotSwitchLock);
  const baldur_slot::Result res = baldur_slot::executeForceSlotA (io, dryRun);
  if (!dryRun && res.succeeded ()) gMenuRestart.requestAndroid ();
  IOLockUnlock (gSlotSwitchLock);

  char statusBuf[256];
  res.formatStatus (statusBuf, sizeof (statusBuf));
  setProperty ("baldur-slot-a-status", statusBuf);
  IOLog ("NativeUfs: force-slot-a(%u): %s\n", dryRun ? 2U : 1U, statusBuf);
  return slotStatusToIOReturn (res.status);
}
