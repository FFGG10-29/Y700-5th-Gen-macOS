// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hardware access layer for Sm8750Bluetooth: SPMI v7/v8, BT_EN, register windows,
// GCC/RPMh locks, cmd-db, WCN rails, firmware cache, and unit BD_ADDR resolution.
#include "Sm8750BluetoothInternal.h"

using namespace sm8750bt;
using sm8750power::Window;

// ---- Sm8750Gpu's lock words (Sm8750Rpmh.h, Sm8750GpuPower.c; Sm8750Gpu is listed before this kext and named as a library in
// Sm8750Bluetooth.json, so the KC linker resolves both to A830's single copy, as for Sm8750Wifi, BaldurTouch, BaldurKeyboard).
extern "C" {
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
struct sm8750_rpmh_cmd { uint32_t addr; uint32_t data; uint32_t wait; };
int sm8750_rpmh_write_batch(uint32_t state, const struct sm8750_rpmh_cmd *cmds, uint32_t count);
}

namespace sm8750bt_internal {

unsigned gSpmiReads;
BtEn gBtEn;
WindowMap gWin[kWinCount] = {{"gcc", nullptr, 0}, {"tlmm", nullptr, 0}, {"se6", nullptr, 0}, {"qup2", nullptr, 0}};
volatile bool gAbort;
uint8_t gAddress[6];

namespace {

// ------------------------------------------------------------------------------------------------------------------- SPMI
// The observer channel (reads, SpmiObserver.h) for level 1 and the rails; BT_EN's owner channel (writes) from level 2, mapped only for
// an APID owned by EE 0 and used only for BT_EN's five registers.
struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
Region gCore, gCnfg, gObsv, gChnl;
Region gV8Core, gV8Map, gV8Bus1Owner, gV8Obsv, gV8Chnl;
bool gV8ChnlVerified;
unsigned gPmicWrites, gPmicRefused;

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
// The observer channel's command word: the read request itself (SpmiObserver.h). No PMIC register is written this way.
void ioWr(void *, Window w, uint32_t offset, uint32_t value)
{
  ++gSpmiReads;
  wr32(windowBase(w) + offset, value);
}
void ioDelay(void *, unsigned us) { IODelay(us); }
const sm8750power::Io gIo = {nullptr, ioRd, ioWr, ioDelay};
sm8750power::Arbiter gArbiter;

bool mapSpmi()
{
  using namespace sm8750power;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes))
    return false;
  if (!gArbiter.v7) gArbiter = spmiArbiter(gIo);
  return gArbiter.v7;
}

BtEn readBtEnBaldur()
{
  BtEn b;
  if (!mapRegion(gV8Core, kSpmiV8Core, kSpmiV8CoreBytes) || !mapRegion(gV8Map, kSpmiV8ChnlMap, kSpmiV8ChnlMapBytes) ||
      !mapRegion(gV8Bus1Owner, kSpmiV8Bus1Owner, kSpmiV8Bus1OwnerBytes)) {
    b.why = "SPMI v8 arbiter windows do not map";
    return b;
  }
  b.mapped = true;
  b.version = rd32(gV8Core.va + 0x00u);
  const uint32_t bus0Cnt = rd32(gV8Core.va + 0x04u) & 0x1fffu;
  const uint32_t bus1Cnt = rd32(gV8Core.va + 0x08u) & 0x1fffu;
  b.count = bus0Cnt + bus1Cnt;
  b.v7 = true;
  if (!bus0Cnt || !bus1Cnt || bus0Cnt + bus1Cnt > 8192u) {
    b.why = "SPMI v8 bus counts invalid";
    note("baldur BT_EN: ver=%08x bus0=%u bus1=%u: %s", b.version, bus0Cnt, bus1Cnt, b.why);
    return b;
  }
  int found = -1;
  uint32_t foundOwner = 0xffu;
  for (uint32_t a = bus0Cnt; a < bus0Cnt + bus1Cnt; ++a) {
    const uint32_t entry = rd32(gV8Map.va + 4u * a);
    if (!entry) continue;
    if ((entry & 0x1fffu) == kBaldurBtEnPpid) {
      const uint32_t owner = rd32(gV8Bus1Owner.va + 4u * (a - bus0Cnt)) & 7u;
      if (found < 0 || owner == 0u) {
        found = int(a);
        foundOwner = owner;
        if (owner == 0u) break;
      }
    }
  }
  b.apid = found;
  if (found < 0) {
    b.why = "PPID 0x98c is not in SPMI v8 bus 1 map";
    note("baldur BT_EN: ver=%08x bus0=%u bus1=%u: %s", b.version, bus0Cnt, bus1Cnt, b.why);
    return b;
  }
  b.found = true;
  b.owner = foundOwner;
  if (!mapRegion(gV8Obsv, kSpmiV8Obsv + 0x20ull * uint32_t(found), 0x20u)) {
    b.why = "SPMI v8 observer channel does not map";
    note("baldur BT_EN: ver=%08x bus0=%u bus1=%u apid=%d owner=%u: %s", b.version, bus0Cnt, bus1Cnt, found, foundOwner, b.why);
    return b;
  }
  auto v8Read = [](uintptr_t va, uint8_t reg, uint8_t *out, unsigned bytes) -> bool {
    ++gSpmiReads;
    return sm8750spmi::read([va](uint32_t off) { return rd32(va + off); },
                            [va](uint32_t off, uint32_t v) { wr32(va + off, v); dsb(); },
                            [](unsigned us) { IODelay(us); }, reg, out, bytes) == sm8750spmi::Result::ok;
  };
  uint8_t two[2] = {};
  if (!v8Read(gV8Obsv.va, kPgType, two, 2) || !v8Read(gV8Obsv.va, kPgStatus1, &b.status1, 1) ||
      !v8Read(gV8Obsv.va, kPgRtSts, &b.rtSts, 1) || !v8Read(gV8Obsv.va, kPgMode, b.regs40, 7)) {
    b.why = "SPMI v8 observer read failed";
    note("baldur BT_EN: ver=%08x bus0=%u bus1=%u apid=%d owner=%u: %s", b.version, bus0Cnt, bus1Cnt, found, foundOwner, b.why);
    return b;
  }
  b.type = two[0];
  b.subtype = two[1];
  b.read = true;
  note("baldur BT_EN: ver=%08x bus0=%u bus1=%u apid=%d owner=%u type=%02x/%02x mode=%02x en=%02x",
       b.version, bus0Cnt, bus1Cnt, found, foundOwner, b.type, b.subtype, b.regs40[0], b.regs40[6]);
  return b;
}

uint64_t winBase(unsigned i)
{
  if (!gArgs.baldur) return kWinBase[i];
  if (i == kWinSe) return kBaldurSe;
  if (i == kWinQup) return kBaldurQup;
  return kWinBase[i];
}
uint64_t winBytes(unsigned i)
{
  if (gArgs.baldur && i == kWinGcc) return kBaldurGccBytes;
  return kWinBytes[i];
}

// Every write kind is logged once with what it is; a repeat of the same kind is counted. The TX FIFO's words are never logged
// (they carry level 4's traffic, the unit's address among it).
unsigned gWrites, gBadAccess;
const char *gSeen[96];
unsigned gSeenCount, gSeenRepeats[96];
unsigned gWritesBefore, gKindsBefore;

uint32_t hwRead(void *, unsigned win, uint32_t off)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > winBytes(win)) {
    ++gBadAccess;
    return 0xffffffffu;
  }
  return rd32(gWin[win].va + off);
}

void hwWrite(void *, unsigned win, uint32_t off, uint32_t value, const char *what)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > winBytes(win)) {
    ++gBadAccess;
    note("refused a write outside the %s window: +%#x (%s)", win < kWinCount ? gWin[win].name : "?", off, what);
    return;
  }
  wr32(gWin[win].va + off, value);
  dsb();
  ++gWrites;
  for (unsigned i = 0; i < gSeenCount; ++i)
    if (gSeen[i] == what) {
      ++gSeenRepeats[i];
      return;
    }
  if (gSeenCount < 96) {
    gSeen[gSeenCount] = what;
    gSeenRepeats[gSeenCount++] = 0;
  }
  if (win == kWinSe && off == kTxFifo) note("write se6+%#x: %s (values not logged)", off, what);
  else note("write %s+%#x = %08x: %s", gWin[win].name, off, value, what);
}

void hwUdelay(void *, unsigned us) { IODelay(us); }
void hwMsleep(void *, unsigned ms) { IOSleep(ms); }
uint64_t hwNow(void *) { return nowUs(); }
void hwStep(void *, int step, const char *what)
{
  sm8750_bt_stage = step;
  note("step %d: %s", step, what);
}

constexpr uint32_t kTag = Sm8750WcnTagBt;   // "BTH1" in every lock word
constexpr unsigned kLockStepUs = 10;

bool lockAcquire(volatile uint32_t *word, uint32_t *waits, unsigned steps)
{
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(word, &expected, kTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      return true;
    }
    if (n >= steps) {
      *waits = n;
      return false;
    }
    IODelay(kLockStepUs);
  }
}
void lockRelease(volatile uint32_t *word)
{
  uint32_t expected = kTag;
  __atomic_compare_exchange_n(word, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// The QUP2 vote word is read-modify-written under A830's lock word (BaldurTouch's protocol: 10 us steps, at most 50 ms; a holder that
// keeps it longer is reported and the update goes ahead, as bits are only ever set by it, and withdrawn only when they were ours).
bool gVoteLocked;
int hwVoteLock(void *, int take)
{
  if (!take) {
    if (gVoteLocked) lockRelease(&sm8750_gcc_vote_owner);
    gVoteLocked = false;
    return 0;
  }
  uint32_t waits = 0;
  gVoteLocked = lockAcquire(&sm8750_gcc_vote_owner, &waits, 5000);
  if (!gVoteLocked)
    note("GCC vote lock held by %#x for 50 ms: the vote word is updated anyway", __atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE));
  else if (waits)
    note("GCC vote lock taken after %u waits of %u us", waits, kLockStepUs);
  return 0;
}

// ---- the rails: cmd-db for the six resources, one VRM transaction on apps DRV-2 under the DRV-2 lock (BtRpmh.h), the regulators over
// the observer channel. Wrapped by the shared helper (Sm8750WcnRails.h), whose words are Sm8750Gpu's.
uint32_t gRailAddress[SM8750_WCN_VOTED_RAILS];
bool gCmdDbRead;

bool readCmdDb()
{
  if (gCmdDbRead) return true;
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    if (copy) IOFreeData(copy, kCmdDbBytes);
    note("cmd-db: cannot map %#llx or allocate its copy", (unsigned long long)kCmdDb);
    return false;
  }
  const uintptr_t va = uintptr_t(map->getVirtualAddress());
  for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
    const uint32_t w = rd32(va + i);
    memcpy(copy + i, &w, 4);
  }
  map->release();
  char line[300];
  size_t n = 0;
  bool all = true;
  for (unsigned i = 0; i < SM8750_WCN_VOTED_RAILS && n < sizeof line; ++i) {
    const char *name = sm8750_wcn_rail_table[i].cmd_db;
    const int rc = sm8750_rpmh::cmdDbFind(copy, kCmdDbBytes, name, &gRailAddress[i]);
    if (rc) gRailAddress[i] = 0;
    all = all && !rc;
    n += size_t(rc ? snprintf(line + n, sizeof line - n, "%s%s none (%d)", i ? ", " : "", name, rc)
                   : snprintf(line + n, sizeof line - n, "%s%s %#x", i ? ", " : "", name, gRailAddress[i]));
  }
  IOFreeData(copy, kCmdDbBytes);
  note("cmd-db: %s", line);
  gCmdDbRead = true;
  return all;
}

int wcnVrm(void *, const char *resource, const Sm8750WcnVrmCmd *cmds, unsigned count)
{
  for (unsigned i = 0; i < count; ++i) {
    if (cmds[i].reg != Sm8750WcnVrmVoltage && cmds[i].reg != Sm8750WcnVrmEnable && cmds[i].reg != Sm8750WcnVrmMode) return -22;
    if (cmds[i].reg == Sm8750WcnVrmEnable && cmds[i].value != 1) {
      note("VRM %s: cannot withdraw a shared DRV enable vote", resource);
      return -45;
    }
  }
  uint32_t base = 0;
  for (unsigned i = 0; i < SM8750_WCN_VOTED_RAILS; ++i)
    if (!strncmp(sm8750_wcn_rail_table[i].cmd_db, resource, 8)) base = gRailAddress[i];
  if (!base || !count || count > 3) {
    note("rsc: %s: no RPMh resource of that name (or invalid count %u), nothing sent", resource, count);
    return -19;
  }
  struct sm8750_rpmh_cmd batch[3];
  for (unsigned i = 0; i < count; ++i) batch[i] = {base + cmds[i].reg, cmds[i].value, 1u};
  const int kr = sm8750_rpmh_write_batch(0u, batch, count);
  const int rc = kr == 0 ? 0 : kr == 6 ? -16 : kr == 49 ? -60 : -5;
  note("rsc: %s (%#x): %u commands via sm8750_rpmh_write_batch %s (kr %d)", resource, base, count,
       rc == 0 ? "completed" : rc == -16 ? "NOT sent (busy)" : "NOT completed", kr);
  return rc;
}

int wcnPmic(void *, uint16_t ppid, uint8_t *status, uint8_t *enable, uint8_t *mode, uint16_t *millivolts)
{
  using namespace sm8750power;
  if (!mapSpmi()) return -19;
  const Apid found = spmiFindApid(gIo, gArbiter, ppid);
  if (found.apid < 0) return -19;
  uint8_t regs[7] = {};
  if (spmiRead(gIo, found.apid, 0x08, status, 1) != ReadResult::ok) return -5;
  if (spmiRead(gIo, found.apid, 0x40, regs, 7) != ReadResult::ok) return -5;
  *millivolts = uint16_t(uint16_t(regs[0]) | uint16_t(regs[1]) << 8);
  *mode = regs[5];
  *enable = regs[6];
  return 0;
}

int wcnPmicType(void *, uint16_t ppid, uint8_t *type)
{
  using namespace sm8750power;
  if (!mapSpmi()) return -19;
  const Apid found = spmiFindApid(gIo, gArbiter, ppid);
  if (found.apid < 0) return -19;
  return spmiRead(gIo, found.apid, 0x04, type, 1) == ReadResult::ok ? 0 : -5;
}

int hwPmuLock(void *, int take) { return sm8750_wcn_pmu_lock(&gWcn.rails, take); }
int hwRailsGet(void *)
{
  if (gArgs.baldur) {
    gWcn.rails.blind = 1;
    const uint32_t st = sm8750_wcn_load(&sm8750_wcn_rails_state);
    if (st & SM8750_WCN_UP) {
      const uint32_t after = __atomic_or_fetch(&sm8750_wcn_rails_state, SM8750_WCN_BT, __ATOMIC_ACQ_REL);
      gWcn.rails.step = Sm8750WcnStepVerify;
      gWcn.rails.error = 0;
      note("baldur rails: joining active WCN rails (state %#x -> %#x)", st, after);
      return 0;
    }
  } else {
    gWcn.rails.blind = 0;   // shared rail changes require a valid PMIC reading
  }
  if (!readCmdDb()) note("rails: not every resource is known; the helper refuses what it cannot vote");
  return sm8750_wcn_rails_get(&gWcn.rails, SM8750_WCN_BT);
}
// An unpatched Sm8750Wifi votes the rails without the helper and is no owner in its word: while
// sm8750-wifi>=2 runs in this boot, nothing is withdrawn.
unsigned hwRailsPut(void *, bool release)
{
  const bool wifiAlone = bootArg("sm8750-wifi", 0) >= 2 && !(sm8750_wcn_rails_owners(&gWcn.rails) & SM8750_WCN_WLAN);
  return sm8750_wcn_rails_put(&gWcn.rails, SM8750_WCN_BT | (release && !wifiAlone ? unsigned(SM8750_WCN_RELEASE) : 0u));
}

// ---- BT_EN over SPMI: the observer channel for reads, its owner channel (EE 0 only) for the five registers of BtHw.h.
int hwBtEnInfo(void *, BtEnInfo *out)
{
  if (!gBtEn.read) gBtEn = readBtEn();
  if (!gBtEn.found) return -19;
  out->apid = gBtEn.apid;
  out->owner = gBtEn.owner;
  out->type = gBtEn.type;
  out->subtype = gBtEn.subtype;
  return gBtEn.read ? 0 : -5;
}

int hwPmicRead(void *, uint8_t reg, uint8_t *value, unsigned bytes)
{
  if (gArgs.baldur) {
    if (!gBtEn.found || !gV8Obsv.va) return -19;
    const uintptr_t va = gV8Obsv.va;
    ++gSpmiReads;
    return sm8750spmi::read([va](uint32_t off) { return rd32(va + off); },
                            [va](uint32_t off, uint32_t v) { wr32(va + off, v); dsb(); },
                            [](unsigned us) { IODelay(us); }, reg, value, bytes) == sm8750spmi::Result::ok ? 0 : -5;
  }
  using namespace sm8750power;
  if (!gBtEn.found || !mapSpmi()) return -19;
  return spmiRead(gIo, gBtEn.apid, reg, value, bytes) == ReadResult::ok ? 0 : -5;
}

int hwPmicWrite(void *, uint8_t reg, uint8_t value)
{
  const bool allowed = reg == kPgMode || reg == kPgVin || reg == kPgPull || reg == kPgOutSrc || reg == kPgEn;
  if (!allowed || !gBtEn.found || gBtEn.owner != 0) {
    ++gPmicRefused;
    note("pmic: refused a write of BT_EN register %#04x (%s)", reg, !allowed ? "not one of its five" : "not owned by EE 0");
    return -13;
  }
  if (gArgs.baldur) {
    if (!mapRegion(gV8Chnl, kSpmiV8Chnls + uint64_t(kSpmiV8ChnlStride) * uint32_t(gBtEn.apid), kChnlBytes)) return -14;
    const uintptr_t va = gV8Chnl.va;
    if (!gV8ChnlVerified) {
      // XPU-safe gate: read-only ExtReadL on chnls+0x200*apid must match obsrvr TYPE/SUBTYPE before any write.
      uint8_t two[2] = {};
      const sm8750spmi::Result vr = sm8750spmi::read([va](uint32_t off) { return rd32(va + off); },
                                                     [va](uint32_t off, uint32_t v) { wr32(va + off, v); dsb(); },
                                                     [](unsigned us) { IODelay(us); }, kPgType, two, 2);
      if (vr != sm8750spmi::Result::ok || two[0] != gBtEn.type || two[1] != gBtEn.subtype) {
        ++gPmicRefused;
        note("pmic: SPMI v8 chnl verify FAILED (got %02x/%02x want %02x/%02x); write refused", two[0], two[1], gBtEn.type, gBtEn.subtype);
        return -13;
      }
      gV8ChnlVerified = true;
    }
    uint32_t st = 0;
    const sm8750spmi::Result r = sm8750spmi::write([va](uint32_t off) { return rd32(va + off); },
                                                   [va](uint32_t off, uint32_t v) {
                                                     wr32(va + off, v);
                                                     if (off == sm8750spmi::kCmd) dsb();
                                                   },
                                                   [](unsigned us) { IODelay(us); }, reg, &value, 1, &st);
    ++gPmicWrites;
    const bool ok = r == sm8750spmi::Result::ok;
    note("pmic v8 write BT_EN %#04x = %02x: status %08x (%s)", reg, value, st, ok ? "done" : (st & 1u) ? "FAILED/denied" : "timed out");
    return ok ? 0 : -5;
  }
  if (!mapRegion(gChnl, kSpmiChnls + uint64_t(kChnlStride) * uint32_t(gBtEn.apid), kChnlBytes)) return -14;
  // The transaction is Sm8750Spmi.h's, under the SPMI lock every kext shares (mapped above: nothing inside the hold maps or logs).
  const uintptr_t va = gChnl.va;
  uint32_t st = 0;
  const sm8750spmi::Result r = sm8750spmi::write([va](uint32_t off) { return rd32(va + off); },
                                               [va](uint32_t off, uint32_t v) {
                                                 wr32(va + off, v);
                                                 if (off == sm8750spmi::kCmd) dsb();
                                               },
                                               [](unsigned us) { IODelay(us); }, reg, &value, 1, &st);
  ++gPmicWrites;
  const bool ok = r == sm8750spmi::Result::ok;
  note("pmic write BT_EN %#04x = %02x: status %08x (%s)", reg, value, st, ok ? "done" : (st & 1u) ? "FAILED/denied" : "timed out");
  return ok ? 0 : -5;
}

// ---- level 4's files: the partition opened once, a file read whole into memory once (the rampatch is 227 KiB) and sent from there.
struct FwCache {
  char name[24];
  uint8_t *data;
  uint32_t bytes;
};
FwCache gFw;

int fwSize(void *, const char *name, uint32_t *bytes)
{
  const int rc = sm8750_bt_firmware_stat(name, bytes);
  note("firmware: %s %s", name, rc ? "not on the partition" : "found");
  return rc;
}
int fwRead(void *, const char *name, uint32_t offset, uint8_t *to, uint32_t n)
{
  if (strncmp(gFw.name, name, sizeof gFw.name)) {
    fwDrop();
    uint32_t bytes = 0;
    if (sm8750_bt_firmware_stat(name, &bytes) || !bytes || bytes > kFirmwareMaxBytes) return Sm8750BtFwRange;
    uint8_t *data = static_cast<uint8_t *>(IOMallocData(bytes));
    if (!data) return Sm8750BtFwNoMemory;
    const uint64_t t0 = nowUs();
    if (sm8750_bt_firmware_read(name, 0, data, bytes)) {
      IOFreeData(data, bytes);
      return Sm8750BtFwReadError;
    }
    gFw.data = data;
    gFw.bytes = bytes;
    strlcpy(gFw.name, name, sizeof gFw.name);
    note("firmware: image/%s, %u bytes, read in %llu ms (held in memory while it is sent)", name, bytes,
         (unsigned long long)((nowUs() - t0) / 1000));
  }
  if (uint64_t(offset) + n > gFw.bytes) return Sm8750BtFwRange;
  memcpy(to, gFw.data + offset, n);
  return 0;
}

}  // namespace

SM8750_WCN_KERNEL_RAILS(gWcn, Sm8750WcnTagBt, "Sm8750Bluetooth", wcnVrm, wcnPmic, wcnPmicType);

BtEn readBtEn()
{
  if (gArgs.baldur) return readBtEnBaldur();
  using namespace sm8750power;
  BtEn b;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    b.why = "the arbiter windows do not map";
    return b;
  }
  b.mapped = true;
  const Arbiter a = spmiArbiter(gIo);
  gArbiter = a;
  b.version = a.version;
  b.count = a.count;
  b.v7 = a.v7;
  if (!a.v7) {
    b.why = "not the v7 arbiter layout";
    return b;
  }
  const Apid id = spmiFindApid(gIo, a, kBtEnPpid);
  b.apid = id.apid;
  b.owner = id.owner;
  if (id.apid < 0) {
    b.why = "PPID 0x58a is not in the arbiter's map";
    return b;
  }
  b.found = true;
  uint8_t two[2] = {};
  if (spmiRead(gIo, id.apid, kPgType, two, 2) != ReadResult::ok || spmiRead(gIo, id.apid, kPgStatus1, &b.status1, 1) != ReadResult::ok ||
      spmiRead(gIo, id.apid, kPgRtSts, &b.rtSts, 1) != ReadResult::ok || spmiRead(gIo, id.apid, kPgMode, b.regs40, 7) != ReadResult::ok) {
    b.why = "an observer read failed";
    return b;
  }
  b.type = two[0];
  b.subtype = two[1];
  b.read = true;
  return b;
}

bool mapWindows()
{
  for (unsigned i = 0; i < kWinCount; ++i) {
    if (gWin[i].va) continue;
    const uint64_t base = winBase(i), bytes = winBytes(i);
    IODeviceMemory *m = IODeviceMemory::withRange(base, bytes);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) {
      note("cannot map the %s window (%#llx + %#llx)", gWin[i].name, (unsigned long long)base, (unsigned long long)bytes);
      return false;
    }
    gWin[i].map = map;
    gWin[i].va = uintptr_t(map->getVirtualAddress());
  }
  return true;
}

void writeSummary(const char *level)
{
  char line[360];
  size_t n = 0;
  for (unsigned i = gKindsBefore; i < gSeenCount && n + 48 < sizeof line; ++i)
    if (gSeenRepeats[i]) n += size_t(snprintf(line + n, sizeof line - n, "%s%s x%u", n ? ", " : "", gSeen[i], gSeenRepeats[i] + 1));
  note("%s: %u writes (%u kinds, %u refused accesses in all)%s%s", level, gWrites - gWritesBefore, gSeenCount - gKindsBefore,
       gBadAccess, n ? "; repeated: " : "", n ? line : "");
  gWritesBefore = gWrites;
  gKindsBefore = gSeenCount;
}

bool hwCancelled(void *) { return __atomic_load_n(&gAbort, __ATOMIC_ACQUIRE); }

const Hw gHw = {nullptr, hwRead, hwWrite, hwUdelay, hwMsleep, hwNow, hwVoteLock, hwPmuLock, hwRailsGet, hwRailsPut,
                hwBtEnInfo, hwPmicRead, hwPmicWrite, hwCancelled, hwStep};

void fwDrop()
{
  if (gFw.data) IOFreeData(gFw.data, gFw.bytes);
  gFw = {};
}

const FwIo gFwIo = {nullptr, fwSize, fwRead};

// ---- the unit's address: /arm-io/sm8750-bt bt-address in the locally built ADT (private; never logged).
bool readAddress()
{
  IORegistryEntry *e = IORegistryEntry::fromPath(kAddressNode, gIODTPlane);
  OSData *d = e ? OSDynamicCast(OSData, e->getProperty(kAddressProperty)) : nullptr;
  const bool copied = d && d->getLength() == 6;
  if (copied) memcpy(gAddress, d->getBytesNoCopy(), 6);
  if (e) e->release();
  if (copied && addressValid(gAddress) && !baldurunit::isPlaceholder(gAddress, baldurunit::kBtPlaceholder)) return true;
  // The shared image's placeholder: this tablet's own address from the seed NativeUfs publishes (BaldurUnitSeed.h).
  e = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  d = e ? OSDynamicCast(OSData, e->getProperty(baldurunit::kSeedProperty)) : nullptr;
  const bool own = d && baldurunit::btAddress(static_cast<const uint8_t *>(d->getBytesNoCopy()), d->getLength(), gAddress);
  if (e) e->release();
  if (own || (copied && addressValid(gAddress))) return true;
  e = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  d = e ? OSDynamicCast(OSData, e->getProperty("unique-chip-id")) : nullptr;
  const bool ok = d && deriveAddress(static_cast<const uint8_t *>(d->getBytesNoCopy()), d->getLength(), gAddress);
  if (e) e->release();
  return ok;
}

Options bringupOptions(unsigned level, bool haveAddress)
{
  Options o;
  o.level = level;
  o.baldur = gArgs.baldur;
  o.release = false;   // APPS DRV-2 shares rail votes with consumers outside the WCN PMU
  o.setup.operBaud = kOperBaud;
  o.setup.peri = true;
  o.setup.patchConfig = gArgs.baldur;
  o.setup.fwPrefix = gArgs.baldur ? "brh" : "gng";
  o.setup.resetFirst = true;
  o.setup.ibs = 0;     // in-band sleep is no byte protocol the Apple H4 client speaks
  o.setup.deepSleep = 0;
  o.setup.address = haveAddress ? gAddress : nullptr;
  return o;
}

}  // namespace sm8750bt_internal
