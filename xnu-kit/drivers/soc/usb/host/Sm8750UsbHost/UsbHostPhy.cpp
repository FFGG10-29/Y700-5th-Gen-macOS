// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750UsbHost MMIO page cache, read-only SPMI observer, survey formatting, DMA, SMMU, and baldur PHY/repeater bring-up.
#include "UsbHostInternal.h"

namespace sm8750usbhost_impl {

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 32;
static Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads, gStores;

static uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

void store(uint64_t pa, uint32_t v)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return;
  }
  ++gStores;
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

// ------------------------------------------------------------------------------------------------------------ SPMI (read only)
Region gCore, gCnfg, gObsv;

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

void unmapRegion(Region &r)
{
  if (r.map) r.map->release();
  r = {};
}

static uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
static uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
static void ioWr(void *, Window w, uint32_t offset, uint32_t value)
{
  __asm__ volatile("str %w0, [%1]" ::"r"(value), "r"(windowBase(w) + offset) : "memory");
}
static void ioDelay(void *, unsigned us) { IODelay(us); }
const sm8750power::Io gIo = {nullptr, ioRd, ioWr, ioDelay};
Spmi gSpmi;

bool spmiByte(int apid, uint8_t reg, uint8_t &value)
{
  return sm8750power::spmiRead(gIo, apid, reg, &value, 1) == sm8750power::ReadResult::ok;
}

bool spmiUp()
{
  using namespace sm8750power;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    note("spmi: the arbiter windows do not map");
    return false;
  }
  gSpmi.arbiter = spmiArbiter(gIo);
  if (!gSpmi.arbiter.v7) {
    note("spmi: arbiter version %#x, %u APIDs: not the v7 layout, not read", gSpmi.arbiter.version, gSpmi.arbiter.count);
    return false;
  }
  gSpmi.charger = discoverCharger(gIo, gSpmi.arbiter);
  if (!gSpmi.charger.found) {
    note("spmi: charger PMIC: %s", gSpmi.charger.why);
    return false;
  }
  gSpmi.repeaterApid = spmiFindApid(gIo, gSpmi.arbiter, uint16_t(sm8750hw::kRepeaterPpid)).apid;
  note("spmi: arbiter %#x, %u APIDs; PMIH010x model %#x, charger %#x (subtype %#x), Type-C block %#x (APID %d, owner EE %u); "
       "eUSB2 repeater APID %d",
       gSpmi.arbiter.version, gSpmi.arbiter.count, gSpmi.charger.model, gSpmi.charger.charger.address, gSpmi.charger.subtype,
       gSpmi.charger.typec.address, gSpmi.charger.typec.apid, gSpmi.charger.typec.owner, gSpmi.repeaterApid);
  return true;
}

Typec readTypec()
{
  Typec t;
  if (!gSpmi.up) return t;
  const int a = gSpmi.charger.typec.apid;
  uint8_t six[6] = {};
  if (sm8750power::spmiRead(gIo, a, kTcSnkStatus, six, 6) != sm8750power::ReadResult::ok) return t;
  t.snk = six[0];
  t.src = six[2];
  t.smState = six[3];
  t.smStatus = six[4];
  t.misc = six[5];
  t.ok = spmiByte(a, kTcLegacy, t.legacy) && spmiByte(a, kTcUusb, t.uusb) && spmiByte(a, kTcRtStatus, t.rt) &&
         spmiByte(a, kTcModeCfg, t.mode) && spmiByte(a, kTcVconn, t.vconn) && spmiByte(a, kTcCcout, t.ccout);
  return t;
}

// ------------------------------------------------------------------------------------------------------------- the report
void reportClocks(const Clocks &c)
{
  note("GCC usb30 gdsc %08x master %08x sleep %08x mock_utmi %08x cfg_noc_axi %08x aggre_axi %08x: core %s", c.usb30Gdsc, c.master,
       c.sleep, c.mockUtmi, c.cfgNoc, c.aggre, c.coreOn ? "powered and clocked" : "NOT powered/clocked (its registers are not loaded)");
  note("GCC usb3 phy gdsc %08x aux %08x com_aux %08x pipe %08x; TCSR clkref usb2 %08x usb3 %08x: QMP PHY %s", c.phyGdsc, c.aux,
       c.comAux, c.pipe, c.clkrefUsb2, c.clkrefUsb3, c.phyOn ? "powered and clocked" : "NOT powered/clocked (not loaded)");
}

void reportCore(const Core &k)
{
  if (!k.read) {
    note("DWC3: not read (the core is not powered/clocked)");
    return;
  }
  note("DWC3 %s GSNPSID %08x GVERSION %08x: GCTL %08x PRTCAPDIR %u = %s%s, GSTS %08x (current mode %s)", ipName(k.gsnpsid), k.gsnpsid,
       k.gversion, k.gctl, prtcap(k.gctl), prtcapName(prtcap(k.gctl)), (k.gctl & kGctlCoreSoftReset) ? ", core soft reset held" : "",
       k.gsts, (k.gsts & kGstsCurmodMask) == 1 ? "host" : (k.gsts & kGstsCurmodMask) == 0 ? "device" : "other");
  note("DWC3 GUSB2PHYCFG %08x (susphy %u enblslpm %u) GUSB3PIPECTL %08x (susphy %u ux_exit_px %u dis_rxdet_inp3 %u) GUCTL %08x "
       "GSBUSCFG0 %08x; device DCTL %08x DSTS %08x",
       k.gusb2phycfg, (k.gusb2phycfg & kGusb2PhySusphy) != 0, (k.gusb2phycfg & kGusb2PhyEnblslpm) != 0, k.gusb3pipectl,
       (k.gusb3pipectl & kGusb3PipeSusphy) != 0, (k.gusb3pipectl & kGusb3PipeUxExitPx) != 0,
       (k.gusb3pipectl & kGusb3PipeDisRxDetInP3) != 0, k.guctl, k.gsbuscfg0, k.dctl, k.dsts);
  note("QSCRATCH general %08x (UTMI clock as PIPE clock: %s) hs_phy %08x ss_phy %08x: VBUS/session override %u of 3 bits (%s)",
       k.qsGeneral, utmiAsPipe(k) ? "yes" : "no", k.qsHsPhy, k.qsSsPhy, vbusOverride(k),
       vbusOverride(k) == 3 ? "device role" : vbusOverride(k) == 0 ? "host role or untouched" : "mixed");
}

void reportXhci(const Xhci &x)
{
  if (!x.caps) {
    note("xHCI: not read (%s)", x.why);
    return;
  }
  note("xHCI caps %08x %08x %08x %08x %08x %08x %08x %08x: %s", x.cap[0], x.cap[1], x.cap[2], x.cap[3], x.cap[4], x.cap[5],
       x.cap[6], x.cap[7], x.sane ? "an xHCI" : "NOT an xHCI's (nothing followed)");
  if (!x.sane) return;
  note("xHCI version %x.%02x, caplength %#x, %u slots, %u interrupters, %u ports, AC64 %u CSZ %u PPC %u, xECP %#x, doorbells %#x, "
       "runtime %#x",
       x.hciVersion >> 8, x.hciVersion & 0xff, x.capLength, x.maxSlots, x.maxIntrs, x.maxPorts, x.ac64, x.csz, x.ppc, x.xecp * 4,
       x.dbOff, x.rtsOff);
  if (!x.walked) {
    note("xHCI: operational and port registers not read (%s)", x.why);
    return;
  }
  note("xHCI USBCMD %08x USBSTS %08x (%s%s%s) PAGESIZE %08x CONFIG %08x", x.usbCmd, x.usbSts, (x.usbSts & kUsbStsHalted) ? "halted" : "running",
       (x.usbSts & kUsbStsCnr) ? ", not ready" : "", (x.usbSts & kUsbStsHce) ? ", host controller error" : "", x.pageSize, x.config);
  char ids[160];
  size_t n = 0;
  ids[0] = 0;
  for (unsigned i = 0; i < x.xcapCount && n < sizeof ids; ++i)
    n += size_t(snprintf(ids + n, sizeof ids - n, "%s%u %s", i ? ", " : "", x.xcapIds[i], xcapName(x.xcapIds[i])));
  note("xHCI extended capabilities: %s%s%s", ids, *x.why ? "; " : "", x.why);
  for (unsigned i = 0; i < x.protocolCount; ++i) {
    const Protocol &p = x.protocols[i];
    note("xHCI protocol USB %x.%02x (name %08x): ports %u..%u", p.major, p.minor, p.name, p.portOffset,
         p.portCount ? p.portOffset + p.portCount - 1 : p.portOffset);
  }
  for (unsigned i = 0; i < x.portCount; ++i) {
    const uint32_t v = x.portsc[i];
    note("xHCI port %u PORTSC %08x: connected %u enabled %u power %u reset %u over-current %u, link state %u, speed %s", i + 1, v,
         (v & kPortCcs) != 0, (v & kPortPed) != 0, (v & kPortPp) != 0, (v & kPortPr) != 0, (v & kPortOca) != 0, portLinkState(v),
         speedName(portSpeed(v)));
  }
}

void reportQmp(const Qmp &q, const Clocks &c)
{
  if (!q.read) {
    note("QMP combo PHY: not read (%s)", gArgs.qmp ? (c.phyOn ? "?" : "its power domain or clocks are off") : "sm8750-usbhost-qmp=0");
    return;
  }
  note("QMP DP_COM mode %08x (%s) sw_reset %08x power_down %08x swi %08x typec %08x (%s, %s) typec_pwrdn %08x reset_ovrd %08x",
       q.phyMode, qmpModeName(q.phyMode), q.swReset, q.powerDown, q.swi, q.typec,
       (q.typec & kTypecPortSelectMux) ? "software lane select" : "lane select from the PHY's own input",
       orientationName(qmpOrientation(q.typec)), q.typecPwrdn, q.resetOvrd);
  note("QMP USB3 PCS sw_reset %08x status1 %08x (%s) power_down %08x start %08x; DP PHY pd_ctl %08x mode %08x", q.pcsSwReset,
       q.pcsStatus1, (q.pcsStatus1 & kPcsPhyStatus) ? "PHY not ready" : "PHY ready", q.pcsPowerDown, q.pcsStart, q.dpPdCtl, q.dpMode);
}

void reportTypec(const Typec &t, const TypecView &v)
{
  if (!t.ok) {
    note("Type-C: not read (%s)", gArgs.spmi ? "the SPMI read failed" : "sm8750-usbhost-spmi=0");
    return;
  }
  note("Type-C snk %02x src %02x sm_state %02x sm_status %02x misc %02x legacy %02x u_usb %02x rt %02x mode %02x (%s) vconn %02x ccout %02x",
       t.snk, t.src, t.smState, t.smStatus, t.misc, t.legacy, t.uusb, t.rt, t.mode, portModeName(t.mode), t.vconn, t.ccout);
  if (!v.attached) {
    note("Type-C: nothing attached%s%s", v.vbus ? " (VBUS detected)" : "", v.water ? ", water detected" : "");
    return;
  }
  note("Type-C: attached on CC%u, %s: %s%s; VBUS %s%s%s", v.cc, v.sourceMode ? "we are the source" : "we are the sink",
       partnerName(v.partner), v.rpMa ? (v.rpMa == 3000 ? ", Rp 3.0 A" : v.rpMa == 1500 ? ", Rp 1.5 A" : ", Rp default USB") : "",
       v.vbus ? "detected" : "absent", (t.smStatus & kSmVsafe5v) ? " (vSafe5V)" : "", v.vbusError ? ", VBUS error" : "");
}

void reportRepeater()
{
  if (!gSpmi.up || gSpmi.repeaterApid < 0) {
    note("eUSB2 repeater: not read");
    return;
  }
  uint8_t st = 0, en = 0, fe = 0, fv = 0;
  const int a = gSpmi.repeaterApid;
  bool ok = spmiByte(a, kRepStatus, st) && spmiByte(a, kRepEnable, en) && spmiByte(a, kRepForceEn5, fe) && spmiByte(a, kRepForceVal5, fv);
  for (const auto &setting : baldurusb::repeater) {
    uint8_t value;
    if (!spmiByte(a, setting.reg, value)) { ok = false; break; }
    note("repeater tuning [%02x] = %02x (board %02x)", setting.reg, value, setting.value);
  }
  if (!ok) {
    note("eUSB2 repeater: a read failed");
    return;
  }
  note("eUSB2 repeater status %02x enable %02x force_en_5 %02x force_val_5 %02x (%s)",
       st, en, fe, fv, ((fe & kRepForce19p2) && (fv & kRepForce19p2)) ? "host: 19.2 MHz forced" : "device setting");
}

void summary(const TypecView &v, bool typecOk, const Clocks &c, const Core &k, const Qmp &q, const RoleDecision &r,
             char *line, size_t size)
{
  const Orientation o = orientation(v, q);
  char tc[96];
  if (!typecOk) snprintf(tc, sizeof tc, "typec unread");
  else if (!v.attached) snprintf(tc, sizeof tc, "typec detached vbus %u", v.vbus);
  else
    snprintf(tc, sizeof tc, "typec cc%u %s %s vbus %u", v.cc, v.sourceMode ? "source" : "sink",
             v.partner == Partner::source ? "rp" : v.partner == Partner::usbDevice ? "rd" : v.partner == Partner::audio ? "audio" : "other",
             v.vbus);
  snprintf(line, size, "%s | core %s%s%s | phy %s%s | orientation %s%s | role %s", tc,
           c.coreOn ? "on " : "off", c.coreOn && k.read ? prtcapName(prtcap(k.gctl)) : "",
           c.coreOn && k.read ? (vbusOverride(k) == 3 ? " override" : "") : "", c.phyOn ? "on " : "off",
           q.read ? qmpModeName(q.phyMode) : "", o.known ? orientationName(o.pmic ? o.pmic : o.gpio ? o.gpio : o.qmp) : "-",
           o.known && !o.agree ? " (witnesses DISAGREE)" : "", roleName(r.role));
}

// ---------------------------------------------------------------------------------------------- levels 5 and 6: the hardware
Dma gDma;
smmudram::Map gDram;
KernelHal gHal;

void cleanToPoc(const void *start, size_t length)
{
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  for (uintptr_t a = uintptr_t(start) & ~(line - 1); a < uintptr_t(start) + length; a += line) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  dsb();
}

bool dmaAlloc(uint32_t bytes)
{
  if (gDma.va) return gDma.bytes >= bytes && (gArgs.smmu != 2 || gDram.covers(gDma.bus, gDma.bytes));
  const uint64_t masks[2] = {0x00000000ffff0000ull, 0x0000000fffff0000ull};
  for (unsigned i = 0; i < 2 && !gDma.va; ++i) {
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, masks[i]);
    if (!b) continue;
    if (b->prepare() != kIOReturnSuccess) {
      b->release();
      continue;
    }
    IOByteCount contiguous = 0;
    const uint64_t pa = b->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    uint8_t *cached = static_cast<uint8_t *>(b->getBytesNoCopy());
    if (!pa || (pa & (kRegionAlign - 1)) || contiguous < bytes || !cached || (gArgs.smmu == 2 && !gDram.covers(pa, bytes))) {
      b->complete();
      b->release();
      continue;
    }
    bzero(cached, bytes);
    cleanToPoc(cached, bytes);
    IOMemoryMap *m = b->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    if (!m) {
      b->complete();
      b->release();
      continue;
    }
    gDma = {b, m, reinterpret_cast<uint8_t *>(m->getVirtualAddress()), pa, bytes, i == 0};
  }
  return gDma.va != nullptr;
}

Region gSmmu;
static IOBufferMemoryDescriptor *gBaldurIdentityTable;
static uint64_t gBaldurIdentityPa;
IdentityPlan gBaldurIdentityPlan;
IdentityTxn gBaldurIdentityTx;

uint32_t smmuRd(uint32_t off) { return rd32(gSmmu.va + off); }
void smmuWr(uint32_t off, uint32_t v)
{
  wr32(gSmmu.va + off, v);
  dsb();
}

static void baldurIdentityAudit(uint32_t off, uint32_t want, uint32_t got, uint32_t mask)
{
  if (((want ^ got) & mask) != 0)
    note("baldur smmu audit mismatch off=%#x want=%08x got=%08x mask=%08x", off, want, got, mask);
}

constexpr uint64_t kBaldurTlmmGpio30 = 0x0f100000ull + 30ull * 0x1000ull;
uint32_t gBaldurUsbPort = 0;
uint32_t gBaldurEmptyTicks = 0;
static bool gBaldurWfiHeld = false;

void baldurSetWfiHold(bool want)
{
  if (!gArgs.baldur || want == gBaldurWfiHeld) return;
  gBaldurWfiHeld = want;
  if (want) baldur_cpuidle_wfi_hold();
  else baldur_cpuidle_wfi_release();
}

void baldurSetUsbPort(uint32_t side)
{
  const uint32_t cfg = load(kBaldurTlmmGpio30);
  if (cfg != 0xffffffffu) {
    store(kBaldurTlmmGpio30, (cfg & ~(0x3fu)) | (1u << 9));
    store(kBaldurTlmmGpio30 + 4u, side ? 2u : 0u);
    gBaldurUsbPort = side ? 1u : 0u;
    note("baldur usb-port: TLMM gpio30 -> %u (%s port)", gBaldurUsbPort, gBaldurUsbPort ? "side" : "bottom");
  }
}

void baldurSetupEusb2Repeater()
{
  const uint32_t g30Cfg = load(kBaldurTlmmGpio30);
  const uint32_t g30Io = load(kBaldurTlmmGpio30 + 4u);
  gBaldurUsbPort = (g30Io & 2u) ? 1u : 0u;

  constexpr uint64_t kV8Core = 0x0c400000ull, kV8Map = 0x0c403000ull, kV8Bus1Owner = 0x0c43b000ull,
                     kV8Obsv = 0x0c4c0000ull, kV8Chnls = 0x0c900000ull;
  constexpr uint16_t kRptPpid = 0x7fdu;
  int rptApid = -1;
  uint32_t rptOwner = 0xffu;
  uint8_t st0 = 0xff, en0 = 0xff, fe0 = 0xff, fv0 = 0xff;
  uint8_t st1 = 0xff, en1 = 0xff, fe1 = 0xff, fv1 = 0xff;
  const char *spmiState = "no-apid";

  const uint32_t bus0Cnt = load(kV8Core + 0x04u) & 0x1fffu;
  const uint32_t bus1Cnt = load(kV8Core + 0x08u) & 0x1fffu;
  if (bus0Cnt > 0u && bus1Cnt > 0u && bus0Cnt + bus1Cnt <= 8192u) {
    IODeviceMemory *mMap = IODeviceMemory::withRange(kV8Map, 0x8000u);
    IOMemoryMap *mapMap = mMap ? mMap->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mMap) mMap->release();
    IODeviceMemory *mOwn = IODeviceMemory::withRange(kV8Bus1Owner, 0x8000u);
    IOMemoryMap *mapOwn = mOwn ? mOwn->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mOwn) mOwn->release();
    if (mapMap) {
      const uintptr_t mapVa = uintptr_t(mapMap->getVirtualAddress());
      const uintptr_t ownVa = mapOwn ? uintptr_t(mapOwn->getVirtualAddress()) : 0;
      for (uint32_t a = bus0Cnt; a < bus0Cnt + bus1Cnt; ++a) {
        const uint32_t entry = rd32(mapVa + 4u * a);
        if (!entry) continue;
        if ((entry & 0x1fffu) == kRptPpid) {
          const uint32_t own = ownVa ? (rd32(ownVa + 4u * (a - bus0Cnt)) & 7u) : 0xffu;
          if (rptApid < 0 || own == 0u) {
            rptApid = int(a);
            rptOwner = own;
            if (own == 0u) break;
          }
        }
      }
      mapMap->release();
    }
    if (mapOwn) mapOwn->release();
  }

  if (rptApid >= 0) {
    const uint32_t bus1Idx = uint32_t(rptApid) - bus0Cnt;
    if (rptOwner == 0xffu) rptOwner = load(kV8Bus1Owner + 4ull * bus1Idx) & 7u;
    const uint64_t obsvPa = kV8Obsv + 0x20ull * uint32_t(rptApid);
    const uint64_t chnlPa = kV8Chnls + 0x200ull * uint32_t(rptApid);
    const uint64_t obsvPage = obsvPa & ~0xfffull, chnlPage = chnlPa & ~0xfffull;
    IODeviceMemory *mO = IODeviceMemory::withRange(obsvPage, 0x1000u);
    IOMemoryMap *mapO = mO ? mO->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mO) mO->release();
    IODeviceMemory *mC = (rptOwner == 0u) ? IODeviceMemory::withRange(chnlPage, 0x1000u) : nullptr;
    IOMemoryMap *mapC = mC ? mC->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mC) mC->release();

    if (mapO) {
      const uintptr_t oVa = uintptr_t(mapO->getVirtualAddress()) + uintptr_t(obsvPa - obsvPage);
      auto v8Rd = [&](uintptr_t va, uint8_t reg, uint8_t *out, unsigned n) -> bool {
        return sm8750spmi::read(
                   [va](uint32_t off) { return rd32(va + off); },
                   [va](uint32_t off, uint32_t v) { wr32(va + off, v); dsb(); },
                   [](unsigned us) { IODelay(us); }, reg, out, n, nullptr, sm8750spmi::lockBus1()) == sm8750spmi::Result::ok;
      };
      uint8_t oType[2] = {};
      const bool obsvOk = v8Rd(oVa, 0x04u, oType, 2);
      (void)v8Rd(oVa, sm8750hw::kRepeaterStatus, &st0, 1);
      (void)v8Rd(oVa, sm8750hw::kRepeaterEnable, &en0, 1);
      (void)v8Rd(oVa, sm8750hw::kRptForceEn5, &fe0, 1);
      (void)v8Rd(oVa, sm8750hw::kRptForceVal5, &fv0, 1);
      spmiState = (rptOwner != 0u) ? "not-ee0" : "no-chnl";

      if (obsvOk && rptOwner == 0u && mapC) {
        const uintptr_t cVa = uintptr_t(mapC->getVirtualAddress()) + uintptr_t(chnlPa - chnlPage);
        uint8_t cType[2] = {};
        if (v8Rd(cVa, 0x04u, cType, 2) && cType[0] == oType[0] && cType[1] == oType[1]) {
          auto v8Wr = [&](uint8_t reg, uint8_t val) -> bool {
            return sm8750spmi::write(
                       [cVa](uint32_t off) { return rd32(cVa + off); },
                       [cVa](uint32_t off, uint32_t v) { wr32(cVa + off, v); if (off == sm8750spmi::kCmd) dsb(); },
                       [](unsigned us) { IODelay(us); }, reg, &val, 1, nullptr, sm8750spmi::lockBus1()) == sm8750spmi::Result::ok;
          };
          bool ok = true;
          if ((en0 & sm8750hw::kRptEnable) == 0u) {
            ok = v8Wr(sm8750hw::kRepeaterEnable, sm8750hw::kRptEnable);
            IODelay(500);
          }
          (void)v8Rd(oVa, sm8750hw::kRepeaterStatus, &st1, 1);
          (void)v8Rd(oVa, sm8750hw::kRepeaterEnable, &en1, 1);
          (void)v8Rd(oVa, sm8750hw::kRptForceEn5, &fe1, 1);
          (void)v8Rd(oVa, sm8750hw::kRptForceVal5, &fv1, 1);
          spmiState = ok ? ((en0 & sm8750hw::kRptEnable) ? "kept-on" : "enabled") : "write-err";
        } else {
          spmiState = "chnl-verify-fail";
        }
      }
    }
    if (mapC) mapC->release();
    if (mapO) mapO->release();
  }

  char diag[280];
  snprintf(diag, sizeof diag,
           "pmih010x@0x7fd b0=%u b1=%u apid=%d ee=%u %s st=%02x->%02x en=%02x->%02x fe5=%02x->%02x fv5=%02x->%02x | gpio30=%08x/%08x (%s)",
           bus0Cnt, bus1Cnt, rptApid, rptOwner, spmiState, st0, st1, en0, en1, fe0, fe1, fv0, fv1,
           g30Cfg, g30Io, gBaldurUsbPort ? "side" : "bottom");
  if (gSelfService) gSelfService->setProperty("baldur-usbhost-repeater", diag);
  note("baldur repeater: %s", diag);
}

void baldurPrepHostPhy()
{
  using namespace sm8750hw;
  const Usb30ColdResult cold = ensureBaldurUsb30Power(gHal);
  if (cold.status != Usb30ColdStatus::alreadyOn) {
    note("baldur usb30 cold-boot: %s (gdsc %08x->%08x bcr=%u)",
         usb30ColdStatusName(cold.status), cold.gdscBefore, cold.gdscAfter, cold.pulsedBcr ? 1u : 0u);
  }
  baldurSetupEusb2Repeater();
  constexpr uint64_t kBaldurTcsrUsb2ClkRef = 0x01fd505cull;
  const uint32_t tcsr0 = load(kBaldurTcsrUsb2ClkRef);
  if (tcsr0 != 0xffffffffu && (tcsr0 & 1u) == 0u) {
    store(kBaldurTcsrUsb2ClkRef, tcsr0 | 1u);
    IODelay(100);
  }
  const uint32_t tcsr1 = load(kBaldurTcsrUsb2ClkRef);

  const uint32_t m3c = load(kM31 + kM31UtmiCtrl0) & 0xffu;
  const uint32_t m50 = load(kM31 + kM31Por) & 0xffu;
  const uint32_t m54 = load(kM31 + kM31Common0) & 0xffu;
  const uint32_t m64 = load(kM31 + kM31HsCtrl2) & 0xffu;
  const uint32_t m94 = load(kM31 + kM31Override) & 0xffu;
  bool ranM31Init = false;
  if (m54 != 0xffu && (m54 & 1u) == 0u) {
    ranM31Init = true;
    for (const RegWrite &w : kM31Init) {
      if (w.offset == kDelay) IODelay(w.value);
      else store(kM31 + w.offset, w.value);
    }
    IODelay(1000);
  }
  const uint64_t kM31Xcfgi = kM31 + 0x1bcu;
  const uint32_t m31Before = load(kM31Xcfgi);
  if (m31Before != 0xffffffffu) {
    store(kM31Xcfgi, m31Before | (1u << 4));
  }
  const uint32_t m31After = load(kM31Xcfgi);
  const uint32_t m54After = load(kM31 + kM31Common0) & 0xffu;

  uint32_t gctl0 = 0, u2_0 = 0, u3_0 = 0, qs0 = 0;
  if (cold.ready() && gHal.glueClocked()) {
    gctl0 = load(kDwc3 + kGctl);
    u2_0  = load(kDwc3 + kGusb2PhyCfg);
    u3_0  = load(kDwc3 + kGusb3PipeCtl);
    qs0   = load(kQscratch + kQsGeneralCfg);
    store(kDwc3 + kGctl, gctl0 | kGctlDsblClkGtng);
    store(kDwc3 + kGusb2PhyCfg, u2_0 & ~(kGusb2PhySusphy | kGusb2PhyEnblslpm));
    store(kDwc3 + kGusb3PipeCtl, u3_0 & ~(kGusb3PipeSusphy | (1u << 27)));
    IODelay(1000);
  }

  if (gSelfService) {
    const uint32_t g30Io = load(0x0f100000ull + 30ull * 0x1000ull + 4u);
    char diag[320];
    snprintf(diag, sizeof diag,
             "cold=%s tcsr=%x->%x m31=%02x/%02x/%02x->%02x/%02x/%02x(init=%u) 1bc=%02x->%02x g30=%x | GCTL=%08x U2=%08x U3=%08x QS=%08x | GDSC=%08x",
             usb30ColdStatusName(cold.status), tcsr0 & 0xffu, tcsr1 & 0xffu, m3c, m50, m54, m54After, m64, m94, ranM31Init ? 1u : 0u,
             m31Before & 0xffu, m31After & 0xffu, g30Io & 3u, gctl0, u2_0, u3_0, qs0, load(kGcc + kGccUsb30Gdsc));
    gSelfService->setProperty("baldur-usbhost-diag", diag);
  }
}

bool smmuSetup(uint32_t mode)
{
  using namespace sm8750hw;
  const uint64_t smmuBytes = hw(gArgs.baldur != 0).smmuBytes;
  if (!mapRegion(gSmmu, kSmmu, smmuBytes)) {
    note("smmu: the apps SMMU does not map: stream %#x left alone", kUsbStream);
    return false;
  }
  if (mode == 2 && gArgs.baldur) {
    if (gdscOn(load(kGcc + kGccUsb30Gdsc))) {
      const uint32_t gctl = load(kDwc3 + kGctl);
      if (((gctl >> 12) & 3u) == 2u) {
        const uint32_t dctl = load(kDwc3 + kDctl);
        if (dctl & kDctlRunStop) {
          store(kDwc3 + kDctl, dctl & ~(kDctlRunStop | kDctlUlstChngReqMask));
          for (unsigned w = 0; w < 1000 && !(load(kDwc3 + kDsts) & kDstsDevCtrlHlt); ++w) IODelay(100);
        }
      }
    }
    smmudram::collectXnu(gDram);
    const unsigned pages = smmudram::buildTables(gDram, nullptr, 0, ~0u);
    if (!pages) {
      note("baldur smmu: no stage-1 tables for memory map (runs=%u overflow=%u)", gDram.count, gDram.overflow);
      return false;
    }
    const uint32_t bytes = pages * 4096u;
    gBaldurIdentityTable = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, 0x0000000ffffff000ull);
    if (!gBaldurIdentityTable || gBaldurIdentityTable->prepare() != kIOReturnSuccess) {
      note("baldur smmu: failed to allocate %u-byte stage-1 table", bytes);
      return false;
    }
    IOByteCount contiguous = 0;
    gBaldurIdentityPa = gBaldurIdentityTable->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    auto *table = static_cast<uint64_t *>(gBaldurIdentityTable->getBytesNoCopy());
    if (!table || contiguous < bytes || (gBaldurIdentityPa & 4095u) ||
        smmudram::buildTables(gDram, table, gBaldurIdentityPa, pages) != pages) {
      note("baldur smmu: stage-1 table build failed (pa=%#llx contig=%llu)", (unsigned long long)gBaldurIdentityPa,
           (unsigned long long)contiguous);
      return false;
    }
    cleanToPoc(table, bytes);
    Sm8750AppsSmmuGuard guard(0x55484231u);
    if (!guard.held) {
      note("baldur smmu: apps SMMU lock timeout");
      return false;
    }
    const uint64_t deadline = nowMs() + 100;
    const auto expired = [deadline] { return nowMs() >= deadline; };
    gBaldurIdentityPlan = planSmmuIdentity(kUsbStream, smmuBytes, smmuRd);
    if (gBaldurIdentityPlan.error) {
      note("baldur smmu: plan failed: %s (idr %08x/%08x/%08x scr0 %08x)", gBaldurIdentityPlan.error,
           gBaldurIdentityPlan.idr0, gBaldurIdentityPlan.idr1, gBaldurIdentityPlan.idr2, gBaldurIdentityPlan.scr0);
      return false;
    }
    const char *failure = applySmmuIdentity(gBaldurIdentityPlan, kUsbStream, gBaldurIdentityPa, smmuRd, smmuWr, expired,
                                            gBaldurIdentityTx, baldurIdentityAudit);
    if (failure) {
      note("baldur smmu: apply FAILED: %s (slot=%u bank=%u)", failure, gBaldurIdentityPlan.slot, gBaldurIdentityPlan.bank);
      (void)unwindSmmuIdentity(gBaldurIdentityPlan, smmuRd, smmuWr, expired, gBaldurIdentityTx);
      return false;
    }
    const uint32_t fsr = smmuRd(gBaldurIdentityPlan.cb() + kCbFsr);
    note("baldur smmu: SID %#x stage-1 WB READY slot=%u bank=%u ASID=%u table=%#llx pages=%u mapped-mib=%llu fsr=%08x",
         kUsbStream, gBaldurIdentityPlan.slot, gBaldurIdentityPlan.bank, gBaldurIdentityPlan.asid,
         (unsigned long long)gBaldurIdentityPa, pages, (unsigned long long)(gDram.bytes() >> 20), fsr);
    return true;
  }
  Sm8750AppsSmmuGuard guard(0x55484231u);
  if (!guard.held) return false;
  const uint64_t deadline = nowMs() + 100;
  const auto expired = [deadline] { return nowMs() >= deadline; };
  if (mode == 1) {
    const sm8750usb::SmmuPlan p = sm8750usb::planSmmuStream(kUsbStream, smmuBytes, smmuRd);
    const char *failure = sm8750usb::applySmmuStream(p, kUsbStream, smmuRd, smmuWr, expired);
    note("smmu: stream %#x: %s (groups %u banks %u; slot %u bank %u%s; smr %08x s2cr %08x)", kUsbStream,
         failure ? failure : p.keep ? "kept: it already bypasses" : "through a bypass bank (non-coherent: our rings are non-cacheable)",
         p.groups, p.banks, p.slot, p.bank, p.reuse ? ", the existing entry" : "", p.slot < 128 ? smmuRd(0x800 + 4 * p.slot) : 0,
         p.slot < 128 ? smmuRd(0xc00 + 4 * p.slot) : 0);
    return failure == nullptr;
  }
  note("smmu: stream %#x: the stage-1 domain is Sm8750Dwc3's (sm8750-usb=2): left alone", kUsbStream);
  return false;
}

bool baldurVerifyOrRestoreSmmu(bool *restored)
{
  if (restored) *restored = false;
  if (!gArgs.baldur || gArgs.smmu != 2 || !gSmmu.va || !gBaldurIdentityPa || !gBaldurIdentityTx.ready) return true;
  using namespace sm8750hw;
  Sm8750AppsSmmuGuard guard(0x55484232u);
  if (!guard.held) {
    note("baldur smmu wake: apps SMMU lock timeout");
    return false;
  }
  const auto noAudit = [](uint32_t, uint32_t, uint32_t, uint32_t) {};
  const bool cbOk = verifySmmuIdentity(gBaldurIdentityPlan, gBaldurIdentityPa, smmuRd, noAudit);
  const uint32_t smr = smmuRd(0x800u + 4u * gBaldurIdentityPlan.slot);
  const uint32_t s2cr = smmuRd(0xc00u + 4u * gBaldurIdentityPlan.slot);
  const bool routeOk = (smr == (0x80000000u | kUsbStream)) && ((s2cr & kS2crFields) == gBaldurIdentityPlan.bank);
  if (cbOk && routeOk) {
    note("baldur smmu wake: SID %#x stage-1 WB intact (slot=%u bank=%u fsr=%08x)", kUsbStream,
         gBaldurIdentityPlan.slot, gBaldurIdentityPlan.bank, smmuRd(gBaldurIdentityPlan.cb() + kCbFsr));
    return true;
  }
  note("baldur smmu wake: SID %#x stage-1 lost (cbOk=%u routeOk=%u smr=%08x s2cr=%08x); re-applying",
       kUsbStream, cbOk, routeOk, smr, s2cr);
  const uint64_t deadline = nowMs() + 100;
  const auto expired = [deadline] { return nowMs() >= deadline; };
  IdentityPlan p = planSmmuIdentity(kUsbStream, hw(gArgs.baldur != 0).smmuBytes, smmuRd);
  if (p.error) {
    note("baldur smmu wake: re-plan failed: %s", p.error);
    return false;
  }
  IdentityTxn tx;
  const char *failure = applySmmuIdentity(p, kUsbStream, gBaldurIdentityPa, smmuRd, smmuWr, expired, tx, baldurIdentityAudit);
  if (failure) {
    note("baldur smmu wake: re-apply FAILED: %s (slot=%u bank=%u)", failure, p.slot, p.bank);
    (void)unwindSmmuIdentity(p, smmuRd, smmuWr, expired, tx);
    return false;
  }
  gBaldurIdentityPlan = p;
  gBaldurIdentityTx = tx;
  if (restored) *restored = true;
  note("baldur smmu wake: SID %#x stage-1 WB restored slot=%u bank=%u fsr=%08x", kUsbStream, p.slot, p.bank,
       smmuRd(p.cb() + kCbFsr));
  return true;
}

}  // namespace sm8750usbhost_impl
