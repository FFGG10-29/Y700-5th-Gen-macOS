// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750Dwc3Internal.h"

using namespace sm8750usb;

namespace dwc3_internal {

Region gGccUsb, gGccQusb, gGccPhy, gGccPll, gGccVote, gTcsrUsb2, gTcsrUsb3, gDwc, gQs, gM31, gSmmu, gSpmiCore, gSpmiCnfg, gSpmiObs,
       gSpmiV8Map, gSpmiV8Bus0, gSpmiV8Bus1, gTlmm61, gTlmm30, gQmp, gQmpTcsr3;
bool gCoreClocked;
uint32_t gSnpsId;
IOBufferMemoryDescriptor *gDma;
IOMemoryMap *gDmaMap;
uint8_t *gDmaVa;
uint64_t gDmaPa;

// Only this kext initializes SID 0x40 when the shared-domain experiment is on.
// Host borrowers cannot request initialization or a bypass replacement.
sm8750usb::DomainOwner gDomain;
sm8750usbhost::IdentityPlan gIdentity;
sm8750usbhost::IdentityTxn gIdentityTx;
smmudram::Map gDram;   // what the table maps: the memory XNU manages
uint64_t gIdentityPa;
bool gIdentityQuiesced;
volatile uint32_t gDomainConfigured, gDomainNet;

// What the cold start saw and did this boot (the monitor's `usb`).
cold::Watch gWatch;
cold::Result gColdLast;
uint32_t gColdReasons;
bool gColdRan;

namespace {
bool gSpmiV8;
uint32_t gSpmiBus0Cnt, gSpmiTotalApids;
IOBufferMemoryDescriptor *gIdentityTable;
constexpr uint32_t kLockTag = 0x44574333;   // "DWC3"
uint32_t gRailAddr[cold::kMaxRails];
bool gCmdDbTried, gCmdDbOk;
struct ApidEntry { uint16_t ppid; int apid; };
ApidEntry gApids[12];
unsigned gApidCount;
Region gChnl;
int gChnlApid = -1;

bool spmiMap()
{
  using namespace sm8750hw;
  if (!mapRegion(gSpmiCore, kSpmiCore, 0x3000)) return false;
  const uint32_t version = rd32(gSpmiCore.va);
  if (version >= kSpmiV8VersionMin) {
    gSpmiV8 = true;
    const uint32_t b0 = rd32(gSpmiCore.va + 4) & 0x1fffu, b1 = rd32(gSpmiCore.va + 8) & 0x1fffu;
    gSpmiBus0Cnt = b0;
    gSpmiTotalApids = b0 + b1;
    return gSpmiTotalApids > 0 && gSpmiTotalApids <= 8192 && mapRegion(gSpmiV8Map, kSpmiV8ChnlMap, 0x8000) &&
           mapRegion(gSpmiV8Bus0, kSpmiV8Bus0Owner, 0x8000) && mapRegion(gSpmiV8Bus1, kSpmiV8Bus1Owner, 0x8000) &&
           mapRegion(gSpmiObs, kSpmiV8Obs, 0x40000);
  }
  gSpmiV8 = false;
  gSpmiBus0Cnt = 0;
  gSpmiTotalApids = rd32(gSpmiCore.va + 4) & 0x7ffu;
  return mapRegion(gSpmiCnfg, kSpmiCnfg, 0x1000) && mapRegion(gSpmiObs, kSpmiObs, 0x8000);
}

int spmiOwnerOf(int apid)
{
  if (apid < 0 || uint32_t(apid) >= gSpmiTotalApids) return -1;
  if (gSpmiV8) {
    const uint32_t a = uint32_t(apid);
    if (a < gSpmiBus0Cnt) return int(rd32(gSpmiV8Bus0.va + 4 * a) & 7u);
    return int(rd32(gSpmiV8Bus1.va + 4 * (a - gSpmiBus0Cnt)) & 7u);
  }
  return int(rd32(gSpmiCnfg.va + 4 * uint32_t(apid)) & 7u);
}

int spmiApid(uint32_t ppid)
{
  const uint32_t version = rd32(gSpmiCore.va);
  if (gSpmiV8) {
    if (!gSpmiTotalApids || gSpmiTotalApids > 8192) {
      note("SPMI arbiter v8 %08x, %u peripherals: invalid count", version, gSpmiTotalApids);
      return -1;
    }
    int found = -1;
    for (uint32_t i = 0; i < gSpmiTotalApids; ++i) {
      const uint32_t entry = rd32(gSpmiV8Map.va + 4 * i);
      if (entry && (entry & 0x1fffu) == ppid && (found < 0 || spmiOwnerOf(int(i)) == 0)) found = int(i);
    }
    return found;
  }
  const uint32_t count = rd32(gSpmiCore.va + 4) & 0x7ffu;
  if (version < 0x70000000u || version >= 0x80000000u || !count || count > 1024) {
    note("SPMI arbiter version %08x, %u peripherals: not the v7/v8 layout, not read", version, count);
    return -1;
  }
  int found = -1;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t map = rd32(gSpmiCore.va + 0x2000 + 4 * i);
    if (((map >> 8) & 0xfffu) == ppid && (found < 0 || (rd32(gSpmiCnfg.va + 4 * i) & 7u) == 0)) found = int(i);
  }
  return found;
}

// One byte over EE 0's observer channel of `apid` (extended read): Sm8750Spmi.h's transaction under the SPMI lock every kext shares,
// tried again after a failure as SpmiObserver.h's spmiRead.
bool spmiReadBytes(int apid, uint8_t offset, uint8_t *value, unsigned n)
{
  const uint32_t limit = gSpmiV8 ? 8192u : 1024u;
  if (apid < 0 || uint32_t(apid) >= limit || !gSpmiObs.va) return false;
  const uintptr_t ch = gSpmiObs.va + (gSpmiV8 ? uintptr_t(sm8750hw::kSpmiV8ObsStride) : 0x20u) * uint32_t(apid);
  return sm8750spmi::read([ch](uint32_t off) { return rd32(ch + off); }, [ch](uint32_t off, uint32_t v) { wr32(ch + off, v); },
                          [](unsigned us) { IODelay(us); }, offset, value, n) == sm8750spmi::Result::ok;
}
bool spmiRead(int apid, uint8_t offset, uint8_t *value) { return spmiReadBytes(apid, offset, value, 1); }

void identityAudit(uint32_t off, uint32_t want, uint32_t got, uint32_t mask)
{
  note("usb-a2b S1 off %x want %08x got %08x mask %08x mismatch %08x", off, want, got, mask, (want ^ got) & mask);
}

bool waitGcc(uint32_t off, uint32_t mask, uint32_t want, unsigned us)
{
  for (unsigned i = 0; i < us / 10; ++i) {
    if ((gcc(off) & mask) == want) return true;
    IODelay(10);
  }
  return (gcc(off) & mask) == want;
}

bool coldCmdDb()
{
  using namespace sm8750hw;
  if (gCmdDbTried) return gCmdDbOk;
  gCmdDbTried = true;
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  Region db = {};
  if (!copy || !mapRegion(db, kCmdDb, kCmdDbBytes)) {
    if (copy) IOFreeData(copy, kCmdDbBytes);
    note("cold: cmd-db: cannot map %#llx or allocate its copy: no rail can be voted", (unsigned long long)kCmdDb);
    return false;
  }
  for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
    const uint32_t w = rd32(db.va + i);
    memcpy(copy + i, &w, 4);
  }
  db.map->release();
  gCmdDbOk = true;
  char line[256];
  size_t n = 0;
  const unsigned nRails = cold::railCount(gArgs.baldur);
  const cold::Rail *table = cold::railTable(gArgs.baldur);
  for (unsigned i = 0; i < nRails && n < sizeof line; ++i) {
    const int rc = sm8750_rpmh::cmdDbFind(copy, kCmdDbBytes, table[i].cmdDb, &gRailAddr[i]);
    if (rc) gRailAddr[i] = 0;
    gCmdDbOk = gCmdDbOk && !rc;
    n += size_t(rc ? snprintf(line + n, sizeof line - n, "%s%s none (%d)", i ? ", " : "", table[i].cmdDb, rc)
                   : snprintf(line + n, sizeof line - n, "%s%s %#x", i ? ", " : "", table[i].cmdDb, gRailAddr[i]));
  }
  IOFreeData(copy, kCmdDbBytes);
  note("cold: cmd-db: %s", line);
  return gCmdDbOk;
}

bool coldSpmiMapped() { return spmiMap(); }

int coldApid(uint16_t ppid)
{
  for (unsigned i = 0; i < gApidCount; ++i)
    if (gApids[i].ppid == ppid) return gApids[i].apid;
  if (!coldSpmiMapped()) return -19;
  const int found = spmiApid(ppid);
  if (gApidCount < sizeof gApids / sizeof gApids[0]) gApids[gApidCount++] = {ppid, found};
  return found;
}

uint32_t coldIoRd(void *, sm8750power::Window w, uint32_t off)
{
  return rd32((w == sm8750power::Window::core ? gSpmiCore.va : w == sm8750power::Window::cnfg ? gSpmiCnfg.va : gSpmiObs.va) + off);
}
void coldIoWr(void *, sm8750power::Window w, uint32_t off, uint32_t v)
{
  if (w == sm8750power::Window::obsv) wr32(gSpmiObs.va + off, v);
}
void coldIoDelay(void *, unsigned us) { IODelay(us); }
}  // namespace

// The GCC pages this driver reads: the USB block 0x39000, the USB3 PHY's 0x50000, the M31's BCR 0x12000, GPLL0 at 0 and the vote
// words at 0x52000 (the cold start; the vote word only under Sm8750Gpu's lock, UsbCold.h).
uint32_t gcc(uint32_t off)
{
  if (off >= 0x39000 && off < 0x3a000) return rd32(gGccUsb.va + (off - 0x39000));
  if (off >= 0x50000 && off < 0x51000) return rd32(gGccPhy.va + (off - 0x50000));
  if (off >= 0x12000 && off < 0x13000) return rd32(gGccQusb.va + (off - 0x12000));
  if (off < 0x1000 && gGccPll.va) return rd32(gGccPll.va + off);
  if (off >= 0x52000 && off < 0x53000 && gGccVote.va) return rd32(gGccVote.va + (off - 0x52000));
  return 0xdeadbeef;
}

void gccWrite(uint32_t off, uint32_t v)
{
  if (off >= 0x39000 && off < 0x3a000) wr32(gGccUsb.va + (off - 0x39000), v);
  else if (off >= 0x50000 && off < 0x51000) wr32(gGccPhy.va + (off - 0x50000), v);
  else if (off >= 0x12000 && off < 0x13000) wr32(gGccQusb.va + (off - 0x12000), v);
  else if (off >= 0x52000 && off < 0x53000 && gGccVote.va) wr32(gGccVote.va + (off - 0x52000), v);
  dsb();
}

bool clocksOn(uint32_t gdsc, uint32_t master, uint32_t cfgNoc, uint32_t aggre)
{
  using namespace sm8750hw;
  return (gdsc & kGdscPwrOn) && !(master & kCbcrClkOff) && !(cfgNoc & kCbcrClkOff) && !(aggre & kCbcrClkOff);
}

// The glue's clocks as GCC reads them now (GCC is always readable): the GDSC on and the master and AXI branches running.
bool glueClocked()
{
  using namespace sm8750hw;
  const BoardHw bh = sm8750hw::hw(gArgs.baldur);
  return clocksOn(gcc(kGccUsb30Gdsc), gcc(kGccUsb30Master), gcc(bh.gccCfgNocUsb3Axi), gcc(bh.gccAggreUsb3Axi));
}

// Every QSCRATCH write: to the glue only while awake with its clocks on (UsbSleep.h), else recorded (the last value per register)
// and written after the wake. True when written now.
bool qsWrite(uint32_t offset, uint32_t value)
{
  const bool clocked = glueClocked();
  IOLockLock(gSleepLock);
  const bool now = gSleep.qscratchWrite(offset, value, clocked);
  IOLockUnlock(gSleepLock);
  if (now) {
    wr32(gQs.va + offset, value);
    dsb();
  } else {
    note("QSCRATCH %#x = %08x not written now (%s, glue %s): recorded for the wake", offset, value, sleepStateName(gSleep.state()),
         clocked ? "clocked" : "NOT clocked");
  }
  return now;
}

bool probeClocks()
{
  using namespace sm8750hw;
  const BoardHw bh = sm8750hw::hw(gArgs.baldur);
  if (!mapRegion(gGccUsb, kGcc + 0x39000, 0x1000) || !mapRegion(gGccPhy, kGcc + 0x50000, 0x1000) ||
      !mapRegion(gGccQusb, kGcc + 0x12000, 0x1000) || !mapRegion(gGccPll, kGcc, 0x1000) || !mapRegion(gGccVote, kGcc + 0x52000, 0x1000) ||
      !mapRegion(gTcsrUsb2, bh.tcsrUsb2ClkRef, 4) || !mapRegion(gTcsrUsb3, bh.tcsrUsb3ClkRef, 4)) {
    note("cannot map GCC/TCSR");
    return false;
  }
  const uint32_t gdsc = gcc(kGccUsb30Gdsc), master = gcc(kGccUsb30Master),
                 cfgNoc = gcc(bh.gccCfgNocUsb3Axi), aggre = gcc(bh.gccAggreUsb3Axi);
  note("GCC usb30 gdsc %08x bcr %08x master %08x (rcg %08x %08x) sleep %08x mock_utmi %08x (rcg %08x %08x) cfg_noc_axi %08x aggre_axi %08x",
       gdsc, gcc(kGccUsb30Bcr), master, gcc(bh.gccUsb30MasterRcg), gcc(bh.gccUsb30MasterRcg + 4), gcc(kGccUsb30Sleep),
       gcc(kGccUsb30MockUtmi), gcc(bh.gccUsb30MockUtmiRcg), gcc(bh.gccUsb30MockUtmiRcg + 4), cfgNoc, aggre);
  note("GCC usb3 phy gdsc %08x aux %08x com_aux %08x pipe %08x qusb2phy bcr %08x; TCSR clkref usb2 %08x usb3 %08x",
       gcc(kGccUsb3PhyGdsc), gcc(bh.gccUsb3PhyAux), gcc(bh.gccUsb3PhyComAux), gcc(bh.gccUsb3PhyPipe), gcc(kGccQusb2PhyBcr),
       rd32(gTcsrUsb2.va), rd32(gTcsrUsb3.va));
  gCoreClocked = clocksOn(gdsc, master, cfgNoc, aggre);
  note("USB core %s", gCoreClocked ? "powered and clocked: registers readable" : "NOT powered/clocked: its registers are not touched");
  return true;
}

void probeCore()
{
  using namespace dwc3;
  using namespace sm8750hw;
  if (!mapRegion(gDwc, kDwc3, kDwc3Bytes) || !mapRegion(gQs, kQscratch, 0x100)) { note("cannot map the core"); return; }
  auto r = [](uint32_t off) { return coreRd(off); };
  gSnpsId = r(GSNPSID);
  const uint32_t gctl = r(GCTL);   // first: the role rule (coreRd) needs the role before any device register
  note("core GSNPSID %08x GVERSION %08x GVERTYPE %08x GCTL %08x GSTS %08x GUCTL %08x GUCTL1 %08x GSBUSCFG0 %08x GSBUSCFG1 %08x",
       gSnpsId, r(GVERSION), r(GVERTYPE), gctl, r(GSTS), r(GUCTL), r(GUCTL1), r(GSBUSCFG0), r(GSBUSCFG1));
  note("core GHWPARAMS0 %08x 1 %08x 3 %08x 6 %08x 7 %08x GUSB2PHYCFG %08x GUSB3PIPECTL %08x GDBGLTSSM %08x", r(GHWPARAMS0),
       r(GHWPARAMS1), r(GHWPARAMS3), r(GHWPARAMS6), r(GHWPARAMS7), r(GUSB2PHYCFG), r(GUSB3PIPECTL), r(GDBGLTSSM));
  if (roleOf(gctl) == ROLE_DEVICE)
    note("device DCFG %08x DCTL %08x DSTS %08x (link state %u) DEVTEN %08x DALEPENA %08x GEVNTADR %08x%08x GEVNTSIZ %08x GEVNTCOUNT %08x",
         r(DCFG), r(DCTL), r(DSTS), dstsLinkState(r(DSTS)), r(DEVTEN), r(DALEPENA), r(GEVNTADRHI), r(GEVNTADRLO), r(GEVNTSIZ), r(GEVNTCOUNT));
  else
    note("device registers not read: the core is in the %s role (GCTL %08x); GEVNTADR %08x%08x GEVNTSIZ %08x GEVNTCOUNT %08x",
         cold::roleName(roleOf(gctl)), gctl, r(GEVNTADRHI), r(GEVNTADRLO), r(GEVNTSIZ), r(GEVNTCOUNT));
  note("TX FIFOs %08x %08x %08x %08x %08x, RX FIFO %08x; QSCRATCH general %08x hs_phy %08x ss_phy %08x", r(GTXFIFOSIZ0),
       r(GTXFIFOSIZ0 + 4), r(GTXFIFOSIZ0 + 8), r(GTXFIFOSIZ0 + 12), r(GTXFIFOSIZ0 + 16), r(GRXFIFOSIZ0), rd32(gQs.va + kQsGeneralCfg),
       rd32(gQs.va + kQsHsPhyCtrl), rd32(gQs.va + kQsSsPhyCtrl));
}

void probePhy()
{
  using namespace sm8750hw;
  if (!mapRegion(gM31, kM31, 0x1000)) return;
  note("M31 eUSB2 PHY [3c] %08x [50 por] %08x [54 common0] %08x [64 hs_ctrl2] %08x [94 override] %08x [1bc] %08x",
       rd32(gM31.va + kM31UtmiCtrl0), rd32(gM31.va + kM31Por), rd32(gM31.va + kM31Common0), rd32(gM31.va + kM31HsCtrl2),
       rd32(gM31.va + kM31Override), rd32(gM31.va + kM31HsDiscEn));
}

void probeRepeater()
{
  using namespace sm8750hw;
  if (!spmiMap()) return;
  const int apid = spmiApid(kRepeaterPpid);
  uint8_t status = 0, enable = 0;
  if (apid < 0 || !spmiRead(apid, kRepeaterStatus, &status) || !spmiRead(apid, kRepeaterEnable, &enable)) {
    note("eUSB2 repeater (SID 7, 0xfd00): not read (APID %d)", apid);
    return;
  }
  note("eUSB2 repeater (SID 7 APID %d, %s): status [fd08] %02x enable [fd46] %02x (%s)", apid, gSpmiV8 ? "v8" : "v7", status, enable,
       (status & 0x80) && (enable & 0x80) ? "ready and enabled" : "NOT ready/enabled");
}

uint32_t smmuRead(uint32_t off) { return rd32(gSmmu.va + off); }

SmmuPlan probeSmmu()
{
  using namespace sm8750hw;
  const uint64_t smmuBytes = hw(gArgs.baldur).smmuBytes;
  SmmuPlan p;
  if (!mapRegion(gSmmu, kSmmu, smmuBytes)) { p.error = "cannot map the SMMU"; return p; }
  p = planSmmuStream(kUsbStream, smmuBytes, smmuRead);
  note("SMMU stream %#x: groups %u banks %u pages %u; %s slot %u (smr %08x s2cr %08x; bank sctlr %08x cbar %08x cba2r %08x) -> %s bank %u%s%s",
       kUsbStream, p.groups, p.banks, p.pages, p.reuse ? "existing entry" : "free", p.slot, p.smr, p.s2cr, p.sctlr, p.cbar, p.cba2r,
       p.keep ? "keep" : "bypass", p.bank, p.error ? ": " : "", p.error ? p.error : "");
  return p;
}

bool identityVerify()
{
  using namespace sm8750usbhost;
  if (!gDomain.borrow()) return false;
  bool ok = verifySmmuIdentity(gIdentity, gIdentityPa, smmuRead, [](uint32_t, uint32_t, uint32_t, uint32_t) {});
  ok &= smmuRead(0x800 + 4 * gIdentity.slot) == (0x80000000u | sm8750hw::kUsbStream);
  ok &= (smmuRead(0xc00 + 4 * gIdentity.slot) & kS2crFields) == gIdentity.bank;
  uint64_t stamp = 0;
  return ok && !identityOwners(gIdentity, smmuRead, stamp) && !(smmuRead(gIdentity.cb() + kCbFsr) & kFsrFaults);
}

bool identitySetup()
{
  using namespace sm8750usbhost;
  if (!gDomain.begin()) return gDomain.borrow();
  const auto fail = [] { gDomain.finish(false, gIdentityTx.held); return false; };
  // CPU MMIO and TLB maintenance need the same powered bus window as takeover.
  const uint64_t smmuBytes = sm8750hw::hw(gArgs.baldur).smmuBytes;
  if (!gCoreClocked || !gDwc.va || !glueClocked() || !mapRegion(gSmmu, sm8750hw::kSmmu, smmuBytes)) return fail();
  if (((rd32(gDwc.va + dwc3::GCTL) >> 12) & 3) != 2) return fail();
  wr32(gDwc.va + dwc3::DCTL, rd32(gDwc.va + dwc3::DCTL) & ~(dwc3::DCTL_RUN_STOP | dwc3::DCTL_ULSTCHNGREQ_MASK));
  dsb();
  unsigned waited = 0;
  while (!(rd32(gDwc.va + dwc3::DSTS) & dwc3::DSTS_DEVCTRLHLT) && waited++ < 1000) IODelay(100);
  if (!(rd32(gDwc.va + dwc3::DSTS) & dwc3::DSTS_DEVCTRLHLT)) { note("usb-a2b domain: device halt failed; no SMMU writes"); return fail(); }
  gIdentityQuiesced = true;
  smmudram::collectXnu(gDram);
  const unsigned pages = smmudram::buildTables(gDram, nullptr, 0, ~0u);
  if (!pages) { note("usb-a2b domain: no stage-1 tables for the memory map (%u runs, overflow %u)", gDram.count, gDram.overflow); return fail(); }
  const uint32_t bytes = pages * 4096;
  gIdentityTable = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
      IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, 0x0000000ffffff000ull);
  if (!gIdentityTable || gIdentityTable->prepare() != kIOReturnSuccess) return fail();
  IOByteCount contiguous = 0;
  gIdentityPa = gIdentityTable->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
  auto *table = static_cast<uint64_t *>(gIdentityTable->getBytesNoCopy());
  if (!table || contiguous < bytes || (gIdentityPa & 4095) || smmudram::buildTables(gDram, table, gIdentityPa, pages) != pages) return fail();
  for (unsigned off = 0; off < bytes; off += 64) __asm__ volatile("dc civac, %0" :: "r"(reinterpret_cast<uint8_t *>(table) + off) : "memory");
  dsb();
  const auto wr = [](uint32_t o, uint32_t v) { wr32(gSmmu.va + o, v); dsb(); };
  bool lockTimedOut = false, verified = false, safe = false;
  const char *failure = nullptr;
  uint64_t start = 0, elapsedUs = 0;
  uint32_t fsr = 0;
  {
    Sm8750AppsSmmuGuard smmuGuard(0x55534231u);
    if (!smmuGuard.held) {
      lockTimedOut = true;
    } else {
      gIdentity = planSmmuIdentity(sm8750hw::kUsbStream, sm8750hw::hw(gArgs.baldur).smmuBytes, smmuRead);
      if (!gIdentity.error) {
        start = nowNs();
        failure = applySmmuIdentity(gIdentity, sm8750hw::kUsbStream, gIdentityPa, smmuRead, wr,
            [start] { return nowNs() - start >= 100000000ull; }, gIdentityTx, identityAudit);
        elapsedUs = (nowNs() - start) / 1000;
        if (failure) {
          const uint64_t end = nowNs() + 100000000ull;
          safe = unwindSmmuIdentity(gIdentity, smmuRead, wr, [end] { return nowNs() >= end; }, gIdentityTx);
        } else {
          fsr = smmuRead(gIdentity.cb() + kCbFsr);
          gDomain.finish(true, false);
          verified = identityVerify();
          if (!verified) {
            const uint64_t end = nowNs() + 100000000ull;
            safe = unwindSmmuIdentity(gIdentity, smmuRead, wr, [end] { return nowNs() >= end; }, gIdentityTx);
          }
        }
      }
    }
  }
  if (lockTimedOut) { note("usb-a2b domain: apps SMMU lock timeout"); return fail(); }
  note("usb-a2b domain: owner Sm8750Dwc3 idr %08x/%08x/%08x scr0 %08x slot %u bank %u ASID %u old %08x/%08x",
       gIdentity.idr0, gIdentity.idr1, gIdentity.idr2, gIdentity.scr0, gIdentity.slot, gIdentity.bank, gIdentity.asid, gIdentity.smr, gIdentity.s2cr);
  if (gIdentity.error) { note("usb-a2b domain: %s", gIdentity.error); return fail(); }
  for (unsigned i = 0; i < 12; ++i) note("usb-a2b baseline off %x value %08x", identityWord(gIdentity, i), gIdentity.baseline[i]);
  if (failure) {
    note("usb-a2b domain FAILED: %s unwind %u DMA pinned %u", failure, safe, gIdentityTx.held);
    // Retain even an unused table until reboot: no DMA-after-free on uncertain teardown.
    return fail();
  }
  note("usb-a2b domain READY owner Sm8750Dwc3 table %#llx pages %u mapped-mib %llu runs %u ASID %u PASize 36 sync-us %llu fsr %08x fault_bits %08x",
       gIdentityPa, pages, gDram.bytes() >> 20, gDram.count, gIdentity.asid, elapsedUs, fsr, fsr & kFsrFaults);
  if (verified) return true;
  note("usb-a2b domain post-commit validation failed unwind %u", safe);
  return fail();
}

bool smmuSetup()
{
  const uint64_t smmuBytes = sm8750hw::hw(gArgs.baldur).smmuBytes;
  if (!mapRegion(gSmmu, sm8750hw::kSmmu, smmuBytes)) return false;
  SmmuPlan p;
  const char *failure = nullptr;
  uint32_t smr = 0, s2cr = 0;
  {
    Sm8750AppsSmmuGuard smmuGuard(0x55534230u);
    if (!smmuGuard.held) { p.error = "apps SMMU lock timeout"; }
    else {
      p = planSmmuStream(sm8750hw::kUsbStream, smmuBytes, smmuRead);
      if (!p.error) {
        const uint64_t deadline = nowNs() + 100000000ull;
        failure = applySmmuStream(p, sm8750hw::kUsbStream, smmuRead,
                                  [](uint32_t off, uint32_t v) { wr32(gSmmu.va + off, v); dsb(); },
                                  [deadline] { return nowNs() >= deadline; });
        smr = smmuRead(0x800 + 4 * p.slot);
        s2cr = smmuRead(0xc00 + 4 * p.slot);
      }
    }
  }
  note("SMMU stream %#x: groups %u banks %u pages %u; %s slot %u (smr %08x s2cr %08x; bank sctlr %08x cbar %08x cba2r %08x) -> %s bank %u%s%s",
       sm8750hw::kUsbStream, p.groups, p.banks, p.pages, p.reuse ? "existing entry" : "free", p.slot, p.smr, p.s2cr, p.sctlr, p.cbar, p.cba2r,
       p.keep ? "keep" : "bypass", p.bank, p.error ? ": " : "", p.error ? p.error : "");
  if (p.error) return false;
  note("SMMU stream %#x: %s (slot %u: smr %08x s2cr %08x)", sm8750hw::kUsbStream, failure ? failure : p.keep ? "left as it was" : "bypass set",
       p.slot, smr, s2cr);
  return failure == nullptr;
}

// sm8750-usb=3: the controller's power domain and branch clocks, as the firmware leaves them for its own use (no RCG change).
bool enableClocks()
{
  using namespace sm8750hw;
  const BoardHw bh = sm8750hw::hw(gArgs.baldur);
  uint32_t v = gcc(kGccUsb30Gdsc);
  if (!(v & kGdscPwrOn)) {
    gccWrite(kGccUsb30Gdsc, (v & ~kGdscSwCollapse) | 1u << 11);   // SW_COLLAPSE off, RETAIN_FF on
    if (!waitGcc(kGccUsb30Gdsc, kGdscPwrOn, kGdscPwrOn, 100000)) { note("usb30 GDSC does not power on (%08x)", gcc(kGccUsb30Gdsc)); return false; }
  }
  const uint32_t branches[] = {bh.gccCfgNocUsb3Axi, bh.gccAggreUsb3Axi, kGccUsb30Master, kGccUsb30Sleep, kGccUsb30MockUtmi};
  for (uint32_t b : branches) {
    v = gcc(b);
    if (!(v & kCbcrClkOff)) continue;
    gccWrite(b, v | kCbcrClkEnable);
    if (!waitGcc(b, kCbcrClkOff, 0, 10000)) { note("GCC branch %#x stays off (%08x)", b, gcc(b)); return false; }
  }
  if (!(rd32(gTcsrUsb2.va) & 1u)) { wr32(gTcsrUsb2.va, rd32(gTcsrUsb2.va) | 1u); dsb(); }
  note("clocks: GDSC %08x master %08x cfg_noc %08x aggre %08x tcsr usb2 %08x", gcc(kGccUsb30Gdsc), gcc(kGccUsb30Master),
       gcc(bh.gccCfgNocUsb3Axi), gcc(bh.gccAggreUsb3Axi), rd32(gTcsrUsb2.va));
  return clocksOn(gcc(kGccUsb30Gdsc), gcc(kGccUsb30Master), gcc(bh.gccCfgNocUsb3Axi), gcc(bh.gccAggreUsb3Axi));
}

// sm8750-usb-phy=1: the eUSB2 PHY reset and Project-SunUEFI's piano init sequence (the controller is halted).
void phyInit()
{
  using namespace sm8750hw;
  if (!mapRegion(gM31, kM31, 0x1000)) return;
  gccWrite(kGccQusb2PhyBcr, gcc(kGccQusb2PhyBcr) | 1u);
  IODelay(10);
  gccWrite(kGccQusb2PhyBcr, gcc(kGccQusb2PhyBcr) & ~1u);
  IODelay(10);
  for (const RegWrite &w : kM31Init) {
    if (w.offset == kDelay) { IODelay(w.value); continue; }
    wr32(gM31.va + w.offset, w.value);
    dsb();
  }
  if (gArgs.baldur) {
    wr32(gM31.va + kM31HsDiscEn, rd32(gM31.va + kM31HsDiscEn) | kM31HsDiscEnTxBit);
    dsb();
  }
  probePhy();
}

// dwc3-qcom's UTMI-as-PIPE clock selection (QSCRATCH GENERAL_CFG): the core no longer needs the QMP PHY's PIPE clock.
void selectUtmi()
{
  using namespace sm8750hw;
  const uintptr_t cfg = gQs.va + kQsGeneralCfg;
  qsWrite(kQsGeneralCfg, rd32(cfg) | kQsPipeUtmiClkDis);
  IODelay(100);
  qsWrite(kQsGeneralCfg, rd32(cfg) | kQsPipeUtmiClkSel | kQsPipe3PhystatusSw);
  IODelay(100);
  qsWrite(kQsGeneralCfg, rd32(cfg) & ~kQsPipeUtmiClkDis);
  note("QSCRATCH general %08x: UTMI clock as PIPE clock", rd32(cfg));
}

bool startSuperSpeedPhy()
{
  const bool isSm8850 = gArgs.baldur;
  const qmp::BoardClocks &clk = isSm8850 ? qmp::kSm8850Clocks : qmp::kSm8750Clocks;
  if (!mapRegion(gQmp, qmp::kQmpBase, qmp::kQmpBytes) || !mapRegion(gQmpTcsr3, clk.tcsrUsb3, 4)) {
    note("QMP USB3 PHY: MMIO map failed; falling back to USB 2.0 High-Speed");
    return false;
  }
  bool reverse = false;
  if (mapRegion(gTlmm61, sm8750hw::kTlmmGpio61, 8)) {
    reverse = (rd32(gTlmm61.va + 4) & 1u) != 0u;
  }
  struct QmpHal {
    uint32_t rdGcc(uint32_t off) { return gcc(off); }
    void wrGcc(uint32_t off, uint32_t v) { gccWrite(off, v); }
    uint32_t rdTcsr3() { return rd32(gQmpTcsr3.va); }
    void wrTcsr3(uint32_t v) { wr32(gQmpTcsr3.va, v); dsb(); }
    uint32_t rdQmp(uint32_t off) { return rd32(gQmp.va + off); }
    void wrQmp(uint32_t off, uint32_t v) { wr32(gQmp.va + off, v); dsb(); }
    uint32_t rdQs(uint32_t off) { return rd32(gQs.va + off); }
    void wrQs(uint32_t off, uint32_t v) { qsWrite(off, v); }
    void udelay(uint32_t us) { IODelay(us); }
  } qh;
  const qmp::InitResult r = qmp::powerOnUsb3(qh, clk, reverse);
  if (r.ok) {
    note("QMP USB3 PHY v8 (%s) locked in %u us (dp=%u orient=%s gdsc=%08x pcs=%08x): SuperSpeed enabled",
         isSm8850 ? "SM8850" : "SM8750", r.pollUs, r.dpActive ? 1u : 0u, reverse ? "CC2" : "CC1", r.gdsc, r.pcsStatus);
    return true;
  }
  note("QMP USB3 PHY v8 failed at %s (gdsc=%08x pcs=%08x): falling back to USB 2.0 High-Speed",
       r.failStage ? r.failStage : "unknown", r.gdsc, r.pcsStatus);
  return false;
}

// The Qualcomm glue's VBUS/session override: without it the core sees no attach (Project-SunUEFI test 65 on piano). Set by the
// takeover, cleared and set again as UCSI reports the port (Dwc3Gadget.h followPort), the bits and order of Linux's
// dwc3_qcom_vbus_override_enable.
bool sessionValid(bool on)
{
  using namespace sm8750hw;
  const uintptr_t hs = gQs.va + kQsHsPhyCtrl, ss = gQs.va + kQsSsPhyCtrl;
  const uint32_t hsBits = kQsUtmiOtgVbusValid | kQsSwSessvldSel;
  const uint32_t hsWant = on ? rd32(hs) | hsBits : rd32(hs) & ~hsBits;
  const uint32_t ssWant = on ? rd32(ss) | kQsLane0PwrPresent : rd32(ss) & ~kQsLane0PwrPresent;
  qsWrite(kQsSsPhyCtrl, ssWant);
  qsWrite(kQsHsPhyCtrl, hsWant);
  note("QSCRATCH session%s: hs_phy %08x ss_phy %08x", on ? "" : " off", rd32(hs), rd32(ss));
  return rd32(hs) == hsWant && rd32(ss) == ssWant;
}

bool dmaAlloc()
{
  if (gDmaVa) return true;
  gDma = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
                                                     IOOptionBits(kIOMemoryMapperNone), Layout::kBytes, 0x1000);
  if (!gDma) return false;
  IOByteCount contiguous = 0;
  gDmaPa = gDma->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
  uint8_t *cached = static_cast<uint8_t *>(gDma->getBytesNoCopy());
  if (!gDmaPa || (gDmaPa & 0xfff) || contiguous < Layout::kBytes || !cached) return false;
  if (gArgs.smmu == 2 && (!identityVerify() || !gDram.covers(gDmaPa, Layout::kBytes))) return false;
  bzero(cached, Layout::kBytes);
  // The core reaches this memory without cache coherence (SMMU bypass): the CPU uses a second, non-cacheable mapping only,
  // after the cacheable one is cleaned and dropped from the caches.
  for (uint32_t off = 0; off < Layout::kBytes; off += 64) __asm__ volatile("dc civac, %0" ::"r"(cached + off) : "memory");
  dsb();
  gDmaMap = gDma->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
  gDmaVa = gDmaMap ? reinterpret_cast<uint8_t *>(gDmaMap->getVirtualAddress()) : nullptr;
  note("DMA region %#llx (+%#x), non-cacheable CPU mapping %p", gDmaPa, Layout::kBytes, gDmaVa);
  return gDmaVa != nullptr;
}

bool lockTake(volatile uint32_t *word, uint32_t steps, uint32_t *waits)
{
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(word, &expected, kLockTag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      return true;
    }
    if (n >= steps) {
      *waits = n;
      return false;
    }
    IODelay(10);
  }
}

void lockGive(volatile uint32_t *word)
{
  uint32_t expected = kLockTag;
  __atomic_compare_exchange_n(word, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

int coldRailVote(unsigned i, uint16_t mv, bool enable)
{
  const unsigned nRails = cold::railCount(gArgs.baldur);
  const cold::Rail *table = cold::railTable(gArgs.baldur);
  if (i >= nRails) return -22;
  if (!coldCmdDb() && !gRailAddr[i]) return -19;
  if (!gRailAddr[i]) return -19;
  const Sm8750WcnVrmCmd on[3] = {{Sm8750WcnVrmMode, Sm8750WcnVrmModeNpm}, {Sm8750WcnVrmVoltage, mv}, {Sm8750WcnVrmEnable, 1}};
  const Sm8750WcnVrmCmd off[1] = {{Sm8750WcnVrmEnable, 0}};
  const Sm8750WcnVrmCmd *src = enable ? on : off;
  const unsigned cnt = enable ? 3 : 1;
  sm8750_rpmh_cmd batch[3];
  for (unsigned k = 0; k < cnt; ++k) batch[k] = {gRailAddr[i] + src[k].reg, src[k].value, 1u};
  const int kr = sm8750_rpmh_write_batch(0u, batch, cnt);
  const int rc = kr == 0 ? 0 : kr == 6 ? -16 : kr == 49 ? -60 : -5;
  note("cold: rsc: %s (%#x) %s via sm8750_rpmh_write_batch: %s (kr %d)", table[i].cmdDb,
       gRailAddr[i], enable ? "mode 7, set point, enable 1" : "enable 0",
       rc == 0 ? "completed" : rc == -16 ? "NOT sent (busy)" : "NOT completed", kr);
  return rc;
}

int coldSpmiRead(uint16_t ppid, uint8_t reg, uint8_t *v)
{
  if (!gArgs.spmi) return -2;
  const int apid = coldApid(ppid);
  if (apid < 0) return -19;
  return spmiRead(apid, reg, v) ? 0 : -5;
}

int coldSpmiOwner(uint16_t ppid)
{
  if (!gArgs.spmi) return -2;
  const int apid = coldApid(ppid);
  return apid < 0 ? -1 : spmiOwnerOf(apid);
}

int coldSpmiWrite(uint16_t ppid, uint8_t reg, uint8_t v)
{
  using namespace sm8750hw;
  if (!gArgs.spmi) return -2;
  const int apid = coldApid(ppid);
  if (apid < 0) return -19;
  if (coldSpmiOwner(ppid) != 0) return -1;
  if (gChnlApid != apid) {
    if (gChnl.map) gChnl.map->release();
    gChnl = {};
    gChnlApid = -1;
    const uint64_t chBase = gSpmiV8 ? kSpmiV8Chnl : kSpmiChnl;
    const uint64_t chStride = gSpmiV8 ? kSpmiV8ChnlStride : kSpmiChnlStride;
    if (!mapRegion(gChnl, chBase + chStride * uint32_t(apid), 0x20)) return -12;
    if (gSpmiV8) {
      uint8_t oType[2] = {}, cType[2] = {};
      const uintptr_t c = gChnl.va;
      const bool ok = spmiReadBytes(apid, 0x04, oType, 2) &&
                      sm8750spmi::read([c](uint32_t off) { return rd32(c + off); },
                                       [c](uint32_t off, uint32_t val) { wr32(c + off, val); },
                                       [](unsigned us) { IODelay(us); }, 0x04, cType, 2) == sm8750spmi::Result::ok &&
                      oType[0] == cType[0] && oType[1] == cType[1];
      if (!ok) {
        gChnl.map->release();
        gChnl = {};
        return -5;
      }
    }
    gChnlApid = apid;
  }
  // One byte (opcode 0, extended write): Sm8750Spmi.h's transaction under the SPMI lock every kext shares.
  const uintptr_t c = gChnl.va;
  const sm8750spmi::Result r = sm8750spmi::write([c](uint32_t off) { return rd32(c + off); },
                                               [c](uint32_t off, uint32_t value) {
                                                 wr32(c + off, value);
                                                 if (off == sm8750spmi::kCmd) dsb();
                                               },
                                               [](unsigned us) { IODelay(us); }, reg, &v, 1);
  return r == sm8750spmi::Result::ok ? 0 : r == sm8750spmi::Result::error ? -5 : -60;
}

cold::TypeC coldTypec()
{
  cold::TypeC t;
  if (gArgs.baldur || !gArgs.spmi || bootArg("sm8750-power", 0) || bootArg("sm8750-usbhost", 0) || !coldSpmiMapped() || gSpmiV8)
    return t;
  const sm8750power::Io io = {nullptr, coldIoRd, coldIoWr, coldIoDelay};
  const sm8750power::Arbiter a = sm8750power::spmiArbiter(io);
  if (!a.v7) return t;
  const sm8750power::ChargerLayout l = sm8750power::discoverCharger(io, a);
  uint8_t v[6] = {};
  if (!l.found || sm8750power::spmiRead(io, l.typec.apid, 0x06, v, 6) != sm8750power::ReadResult::ok) return t;
  t.snk = v[0];
  t.src = v[2];
  t.misc = v[5];
  (void)sm8750power::spmiRead(io, l.typec.apid, 0x44, &t.mode, 1);
  t.read = true;
  return t;
}

// Every register block the cold start and its inspection may touch, mapped (mapping touches nothing).
bool coldMap()
{
  using namespace sm8750hw;
  return gGccUsb.va && gTcsrUsb2.va && mapRegion(gDwc, kDwc3, kDwc3Bytes) && mapRegion(gQs, kQscratch, 0x100) && mapRegion(gM31, kM31, 0x1000);
}

// SM8850 (baldur) dual-port USB2 mux (TLMM GPIO30): 0 = bottom USB 3.2+DP, 1 = side USB 2.0.
// Only driven when explicitly requested (baldur-usb-port=0|1); when -1 (auto), keeps firmware/host selection.
void baldurSelectUsbPort(int32_t port)
{
  using namespace sm8750hw;
  if (!gArgs.baldur || (port != 0 && port != 1)) return;
  if (!mapRegion(gTlmm30, kTlmmGpio30, 8)) return;
  const uint32_t cfg = rd32(gTlmm30.va);
  if (cfg != 0xffffffffu) {
    wr32(gTlmm30.va, (cfg & ~0x3fu) | (1u << 9));
    wr32(gTlmm30.va + 4, port ? 2u : 0u);
    dsb();
    note("baldur usb-port: TLMM gpio30 -> %d (%s port)", port, port ? "side" : "bottom");
  }
}

// The test hook (if any), the inherited state read and reported, the decision: true = the cold start.
bool coldDecide(uint32_t sim)
{
  ColdHal h;
  if (!coldMap()) {
    note("cold: cannot map the USB blocks: the inherited state is taken as it is");
    return false;
  }
  if (sim) cold::simulate(h, sim, gArgs.baldur);
  const cold::Inherited s = cold::inspect(h, gArgs.spmi != 0, (sim & cold::kSimRails) != 0, gArgs.baldur);
  gColdReasons = cold::report(h, s, gArgs.cold, gArgs.spmi != 0, gArgs.baldur);
  return gArgs.cold == cold::Mode::always || (gArgs.cold == cold::Mode::automatic && gColdReasons);
}

}  // namespace dwc3_internal
