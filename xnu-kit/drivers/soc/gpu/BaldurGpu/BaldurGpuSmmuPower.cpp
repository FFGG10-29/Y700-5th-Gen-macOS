// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurGpu firmware check, GMU/3D memory & 4 KiB SMMU page tables, SMMU Stream 5 CB, SCM, and GPUCC/CX/PLL0 power.
#include "BaldurGpuInternal.h"

using namespace opd2515_gen8;

namespace baldur_gpu_impl {

// ---- Firmware parsing ----
uint32_t gFwVersion = 0;

bool fwCheck() {
    IOLog("OPD2515-GPU: pinned FW sizes: gmu=%llu sqe=%llu zap=%llu\n",
          (unsigned long long)opd2515_gmu_fw_size,
          (unsigned long long)opd2515_sqe_fw_size,
          (unsigned long long)opd2515_zap_fw_size);
    if (opd2515_gmu_fw_size < sizeof(FwBlock)) {
        IOLog("OPD2515-GPU: gen80900_gmu.bin not linked; GPU stays off\n");
        return false;
    }
    uint32_t blocks = 0, dataBlocks = 0, itcm = 0, dtcm = 0, mem = 0;
    gFwVersion = 0;
    for (uint64_t at = 0; at + sizeof(FwBlock) <= opd2515_gmu_fw_size;) {
        FwBlock b = {};
        memcpy(&b, opd2515_gmu_fw_image + at, sizeof(b));
        if (at + sizeof(b) + b.size > opd2515_gmu_fw_size) {
            IOLog("OPD2515-GPU: gen80900_gmu.bin truncated at block %u\n", blocks);
            return false;
        }
        if (b.size >= 4 && b.type == kFwBlockTypeData) {
            ++dataBlocks;
            if (b.addr - kItcmBase < kTcmSize) {
                itcm += b.size;
            } else if (b.addr - kDtcmBase < kTcmSize) {
                dtcm += b.size;
                if (kDtcmBase + 0x3fe0u >= b.addr && kDtcmBase + 0x3fe4u <= b.addr + b.size) {
                    memcpy(&gFwVersion, opd2515_gmu_fw_image + at + sizeof(b) + (kDtcmBase + 0x3fe0u - b.addr), 4);
                }
            } else {
                mem += b.size;
            }
        }
        ++blocks;
        at += sizeof(b) + b.size;
    }
    IOLog("OPD2515-GPU: gen80900_gmu.bin OK: %u blocks (%u data: ITCM=%u DTCM=%u MEM=%u), ver=0x%08x (%u.%u.%u)\n",
          blocks, dataBlocks, itcm, dtcm, mem, gFwVersion,
          gFwVersion >> 28, (gFwVersion >> 16) & 0xfffu, gFwVersion & 0xffffu);
    return dataBlocks != 0 && itcm != 0;
}

// ---- GMU & 3D Core Memory + 4 KiB SMMU Page Tables (39-bit VA -> 36-bit PA) ----
GmuBlock gIcache      = {"icache",  kIcacheIova,  kIcacheSize,  false, kPteGmu,                       nullptr, 0, 0};
GmuBlock gDummy       = {"dummy",   kDummyIova,   kDummySize,   false, kPteGmu,                       nullptr, 0, 0};
GmuBlock gGmuLog      = {"log",     kLogIova,     kLogSize,     false, kPteGmu,                       nullptr, 0, 0};
GmuBlock gHfiMem      = {"hfi",     kHfiIova,     kHfiSize,     true,  kPteGmu,                       nullptr, 0, 0};
GmuBlock gGmuDebug    = {"debug",   kDebugIova,   kDebugSize,   false, kPteGmu,                       nullptr, 0, 0};
GmuBlock gCoreRing    = {"ring",    kRingIova,    kRingSize,    true,  kPteCore,                      nullptr, 0, 0};
GmuBlock gCoreSqe     = {"sqe",     kSqeIova,     kSqeSize,     false, kPteCore | kPteReadOnly,       nullptr, 0, 0};
GmuBlock gCoreScratch = {"scratch", kScratchIova, kScratchSize, true,  kPteCore,                      nullptr, 0, 0};
GmuBlock gCorePwrup   = {"pwrup",   kPwrupIova,   kPwrupSize,   false, kPteCore,                      nullptr, 0, 0};
GmuBlock gCoreIb      = {"ib",      kIbIova,      kIbSize,      false, kPteCore,                      nullptr, 0, 0};

namespace {

GmuBlock *const gGmuBlocks[] = {
    &gIcache, &gDummy, &gGmuLog, &gHfiMem, &gGmuDebug,
    &gCoreRing, &gCoreSqe, &gCoreScratch, &gCorePwrup, &gCoreIb,
};
constexpr unsigned kNumGmuBlocks = sizeof(gGmuBlocks) / sizeof(gGmuBlocks[0]);

IOBufferMemoryDescriptor *gTableGroups[(kTablesMax + kTablesPerGroup - 1) / kTablesPerGroup] = {};

uint32_t gOldSmr = 0, gOldS2cr = 0, gOldCbar = 0, gOldCba2r = 0, gOldSctlr = 0, gOldActlr = 0, gOldScr0 = 0;
bool gScr0Changed = false;

constexpr uint32_t kPllRegs[13] = {
    kPllMode, kPllOpmode, kPllState, kPllStatus, kPllL, kPllAlpha,
    kPllUserCtl, kPllUserCtlU, kPllConfigCtl, kPllConfigCtlU, kPllConfigCtlU1,
    kPllTestCtl, kPllTestCtlU
};

bool branchOn(uint32_t cbcr, const char *name, bool &tookIt, bool poll) {
    if (rdCc(cbcr) & kCbcrEnable) return true;
    W_CC(cbcr, name, rdCc(cbcr) | kCbcrEnable);
    tookIt = true;
    if (!poll) {
        IODelay(10);
        return true;
    }
    if (!waitBits(gpuccVa(cbcr), kCbcrOff, 0u, 2000)) {
        IOLog("OPD2515-GPU: %s stayed off (0x%x)\n", name, rdCc(cbcr));
        return false;
    }
    return true;
}

void branchBack(uint32_t cbcr, const char *name, bool &tookIt) {
    if (tookIt) {
        W_CC(cbcr, name, rdCc(cbcr) & ~kCbcrEnable);
        tookIt = false;
    }
}

bool rcgSet(uint32_t rcgr, uint32_t cfg, const char *name) {
    char nCmd[24], nCfg[24];
    snprintf(nCmd, sizeof(nCmd), "%s_CMD", name);
    snprintf(nCfg, sizeof(nCfg), "%s_CFG", name);
    W_CC(rcgr, nCmd, rdCc(rcgr) | kRcgRootEn);
    W_CC(rcgr + 4, nCfg, (rdCc(rcgr + 4) & ~kRcgCfgMask) | cfg);
    W_CC(rcgr, nCmd, rdCc(rcgr) | kRcgUpdate);
    if (!waitBits(gpuccVa(rcgr), kRcgUpdate, 0u, 5000)) {
        IOLog("OPD2515-GPU: %s update timeout (cmd=0x%x cfg=0x%x)\n", name, rdCc(rcgr), rdCc(rcgr + 4));
        W_CC(rcgr, nCmd, rdCc(rcgr) & ~kRcgRootEn);
        return false;
    }
    W_CC(rcgr, nCmd, rdCc(rcgr) & ~kRcgRootEn);
    return true;
}

bool pll0On() {
    const vm_offset_t p = gpuccVa(kPll0);
    for (unsigned i = 0; i < 13; ++i) gTook.pll[i] = rd32(p + kPllRegs[i]);
    if (rd32(p + kPllUserCtl) & kPllVoteRun) {
        IOLog("OPD2515-GPU: PLL0 in FSM vote mode (0x%x); aborting\n", rd32(p + kPllUserCtl));
        return false;
    }
    if ((rd32(p + kPllOpmode) & kPllRun) && (rd32(p + kPllMode) & kPllOutCtrl)) {
        IOLog("OPD2515-GPU: PLL0 already running (mode=0x%x L=0x%x)\n", rd32(p + kPllMode), rd32(p + kPllL));
        return true;
    }
    gTook.pllConfigured = true;
    W_CC(kPll0 + kPllL,           "PLL0_L",           0x31u | (0x48u << 16));
    W_CC(kPll0 + kPllAlpha,       "PLL0_ALPHA",       0x7aaau);
    W_CC(kPll0 + kPllConfigCtl,   "PLL0_CONFIG_CTL",  0x25c400e7u);
    W_CC(kPll0 + kPllConfigCtlU,  "PLL0_CONFIG_CTLU", 0x0a8062e0u);
    W_CC(kPll0 + kPllConfigCtlU1, "PLL0_CONFIG_CTLU1",0xf51dea20u);
    W_CC(kPll0 + kPllUserCtl,     "PLL0_USER_CTL",    0x00000408u);
    W_CC(kPll0 + kPllUserCtlU,    "PLL0_USER_CTL_U",  0x00000002u);
    W_CC(kPll0 + kPllMode,        "PLL0_MODE",        rd32(p + kPllMode) & ~kPllOutCtrl);
    W_CC(kPll0 + kPllOpmode,      "PLL0_OPMODE",      kPllStandby);
    W_CC(kPll0 + kPllMode,        "PLL0_MODE",        rd32(p + kPllMode) | kPllResetN);
    gTook.pllEnabled = true;
    W_CC(kPll0 + kPllOpmode,      "PLL0_OPMODE",      kPllRun);
    if (!waitBits(p + kPllMode, kPllLockDet, kPllLockDet, 2000)) {
        IOLog("OPD2515-GPU: PLL0 lock timeout (mode=0x%x state=0x%x)\n", rd32(p + kPllMode), rd32(p + kPllState));
        return false;
    }
    W_CC(kPll0 + kPllUserCtl,     "PLL0_USER_CTL",    rd32(p + kPllUserCtl) | kPllOutMask);
    W_CC(kPll0 + kPllMode,        "PLL0_MODE",        rd32(p + kPllMode) | kPllOutCtrl);
    IOLog("OPD2515-GPU: PLL0 locked: mode=0x%x L=0x%x alpha=0x%x uctl=0x%x\n",
          rd32(p + kPllMode), rd32(p + kPllL), rd32(p + kPllAlpha), rd32(p + kPllUserCtl));
    return true;
}

void pll0Back() {
    if (gTook.pllEnabled) {
        W_CC(kPll0 + kPllMode,    "PLL0_MODE",     rdCc(kPll0 + kPllMode) & ~kPllOutCtrl);
        W_CC(kPll0 + kPllUserCtl, "PLL0_USER_CTL", rdCc(kPll0 + kPllUserCtl) & ~kPllOutMask);
        W_CC(kPll0 + kPllOpmode,  "PLL0_OPMODE",   kPllStandby);
        gTook.pllEnabled = false;
    }
    if (gTook.pllConfigured) {
        for (unsigned i = 4; i < 13; ++i) {
            if (rdCc(kPll0 + kPllRegs[i]) != gTook.pll[i]) {
                W_CC(kPll0 + kPllRegs[i], "PLL0_RESTORE", gTook.pll[i]);
            }
        }
        W_CC(kPll0 + kPllOpmode, "PLL0_OPMODE_RESTORE", gTook.pll[1]);
        W_CC(kPll0 + kPllMode,   "PLL0_MODE_RESTORE",   gTook.pll[0]);
        gTook.pllConfigured = false;
    }
}

}  // namespace

uint64_t *gTables[kTablesMax] = {};
uint64_t gTablePa[kTablesMax] = {};
unsigned gNumTables = 0;

int tableNew() {
    if (gNumTables >= kTablesMax) return -1;
    const unsigned grp = gNumTables / kTablesPerGroup;
    const unsigned slot = gNumTables % kTablesPerGroup;
    if (slot == 0) {
        IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            kTablesPerGroup * kTableBytes, kPhysMask36);
        if (!d) return -1;
        if (d->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            d->release();
            return -1;
        }
        IOByteCount segLen = 0;
        const addr64_t pa = d->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (!pa || segLen < kTablesPerGroup * kTableBytes || (pa >> 36) != 0) {
            d->complete(kIODirectionInOut);
            d->release();
            return -1;
        }
        bzero(d->getBytesNoCopy(), kTablesPerGroup * kTableBytes);
        gTableGroups[grp] = d;
    }
    IOBufferMemoryDescriptor *d = gTableGroups[grp];
    IOByteCount segLen = 0;
    const vm_offset_t baseVa = reinterpret_cast<vm_offset_t>(d->getBytesNoCopy());
    const uint64_t basePa = d->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    gTables[gNumTables] = reinterpret_cast<uint64_t *>(baseVa + kTableBytes * slot);
    gTablePa[gNumTables] = basePa + kTableBytes * slot;
    return static_cast<int>(gNumTables++);
}

int tableOf(uint64_t entry) {
    const uint64_t pa = entry & kPteAddrMask;
    for (unsigned i = 0; i < gNumTables; ++i) {
        if (gTablePa[i] == pa) return static_cast<int>(i);
    }
    return -1;
}

bool mapPage(uint64_t iova, uint64_t pa, uint64_t attr) {
    if ((gNumTables == 0 && tableNew() != 0) || (iova >> 39) != 0 || (pa >> 36) != 0) return false;
    int t = 0;
    for (unsigned level = 0; level < 2; ++level) {
        uint64_t *e = &gTables[t][(iova >> (30 - 9 * level)) & 0x1ffu];
        if (!(*e & 1ULL)) {
            const int n = tableNew();
            if (n < 0) return false;
            *e = gTablePa[n] | kPteValid;
        }
        t = tableOf(*e);
        if (t < 0) return false;
    }
    gTables[t][(iova >> 12) & 0x1ffu] = (pa & kPteAddrMask) | (attr ? attr : kPteGmu) | kPteValid;
    return true;
}

void gmuMemoryFree() {
    for (unsigned i = 0; i < kNumGmuBlocks; ++i) {
        if (gGmuBlocks[i]->desc) {
            gGmuBlocks[i]->desc->complete(kIODirectionInOut);
            gGmuBlocks[i]->desc->release();
            gGmuBlocks[i]->desc = nullptr;
            gGmuBlocks[i]->va = 0;
            gGmuBlocks[i]->pa0 = 0;
        }
    }
    const unsigned groups = (gNumTables + kTablesPerGroup - 1) / kTablesPerGroup;
    for (unsigned i = 0; i < groups; ++i) {
        if (gTableGroups[i]) {
            gTableGroups[i]->complete(kIODirectionInOut);
            gTableGroups[i]->release();
            gTableGroups[i] = nullptr;
        }
    }
    gNumTables = 0;
}

__attribute__((noinline))
bool gmuMemoryMake() {
    for (unsigned i = 0; i < kNumGmuBlocks; ++i) {
        GmuBlock *b = gGmuBlocks[i];
        b->desc = b->contiguous
            ? IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                  kernel_task,
                  static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
                  b->size, kPhysMask36)
            : IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, b->size, 4096u);
        if (!b->desc || b->desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            IOLog("OPD2515-GPU: alloc %s (%u B) failed\n", b->name, b->size);
            if (b->desc) { b->desc->release(); b->desc = nullptr; }
            return false;
        }
        b->va = reinterpret_cast<vm_offset_t>(b->desc->getBytesNoCopy());
        bzero(reinterpret_cast<void *>(b->va), b->size);

        IOByteCount segLen = 0;
        b->pa0 = b->desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (b->contiguous && (!b->pa0 || segLen < b->size)) {
            IOLog("OPD2515-GPU: %s not physically contiguous (seg=%llu < %u)\n",
                  b->name, (unsigned long long)segLen, b->size);
            return false;
        }
        for (uint32_t off = 0; off < b->size; off += 4096u) {
            IOByteCount len = 0;
            const uint64_t pa = b->desc->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
            if (!pa || len < 4096u || !mapPage(b->iova + off, pa, b->attr)) {
                IOLog("OPD2515-GPU: mapPage failed for %s +0x%x (pa=0x%llx)\n",
                      b->name, off, (unsigned long long)pa);
                return false;
            }
        }
        toMemory(b->va, b->size);
    }
    for (unsigned i = 0; i < gNumTables; ++i) {
        toMemory(reinterpret_cast<vm_offset_t>(gTables[i]), kTableBytes);
    }
    IOLog("OPD2515-GPU: GMU mem ready: icache=0x%x(%u KB) log=0x%x hfi=0x%x(pa=0x%llx) | %u pts root=0x%llx\n",
          kIcacheIova, kIcacheSize / 1024u, kLogIova, kHfiIova,
          (unsigned long long)gHfiMem.pa0, gNumTables, (unsigned long long)gTablePa[0]);
    return true;
}

// ---- GPU SMMU context bank for GMU Stream 5 ----
int gCtxCb = -1, gCtxSmr = -1;

bool smmuTlbSyncGlobal() {
    W_SMMU(kSmmuStlbgsync, "sTLBGSYNC", 0);
    return waitBits(gSmmu + kSmmuStlbgstatus, 1u, 0u, 100000);
}

__attribute__((noinline))
bool smmuContextOn() {
    Snapshot &s = gAfter;
    takeSnapshot(s, true);
    if (!s.smmu) {
        IOLog("OPD2515-GPU: SMMU not readable with CX on\n");
        return false;
    }
    IOLog("OPD2515-GPU: live SMMU sCR0=0x%08x smrs=%u cbs=%u pg=%u np=%u gfsr=0x%08x\n",
          s.scr0, s.nsmr, s.ncb, gSmmuPgSize, gSmmuNumPage, s.gfsr);
    for (uint32_t i = 0; i < s.nsmr; ++i) {
        if ((s.smr[i] & kSmrValid) && (((s.smr[i] ^ kGmuStream) & ~(s.smr[i] >> 16) & 0x7fffu) == 0)) {
            IOLog("OPD2515-GPU: SMR %u (0x%x) already matches stream %u (S2CR 0x%x); refusing takeover\n",
                  i, s.smr[i], kGmuStream, s.s2cr[i]);
            return false;
        }
    }
    gCtxSmr = -1;
    gCtxCb = -1;
    for (uint32_t i = 0; i < s.nsmr && gCtxSmr < 0; ++i) {
        if (!(s.smr[i] & kSmrValid)) gCtxSmr = static_cast<int>(i);
    }
    // Keep CB 0 reserved for the 3D core; pick first free CB >= 1 for GMU.
    for (uint32_t i = 1; i < s.ncb && gCtxCb < 0; ++i) {
        bool used = (s.cbSctlr[i] & 1u) != 0;
        for (uint32_t j = 0; j < s.nsmr; ++j) {
            used |= (s.smr[j] & kSmrValid) && (((s.s2cr[j] >> 16) & 3u) == 0) && ((s.s2cr[j] & 0xffu) == i);
        }
        if (!used) gCtxCb = static_cast<int>(i);
    }
    if (gCtxSmr < 0 || gCtxCb < 0) {
        IOLog("OPD2515-GPU: no free SMMU SMR (%d) or CB (%d)\n", gCtxSmr, gCtxCb);
        gCtxSmr = gCtxCb = -1;
        return false;
    }

    const uint32_t cb = static_cast<uint32_t>(gCtxCb);
    const uint32_t smrVal = kSmrValid | kGmuStream;
    const uint64_t root = gTablePa[0] | (1ULL << 48);  // ASID 1

    gOldScr0 = s.scr0;
    gOldSmr = s.smr[gCtxSmr];
    gOldS2cr = s.s2cr[gCtxSmr];
    gOldCbar = s.cbar[cb];
    gOldCba2r = rd32(gSmmu + smmuCba2r(cb));
    gOldSctlr = s.cbSctlr[cb];
    gOldActlr = rd32(gSmmu + smmuCb(cb) + kCbActlr);
    IOLog("OPD2515-GPU: SMMU assigning SMR %d + CB %u for GMU stream %u (TTBR0=0x%llx)\n",
          gCtxSmr, cb, kGmuStream, (unsigned long long)root);

    W_SMMU(smmuCb(cb) + kCbSctlr, "CB_SCTLR", 0);
    W_SMMU(smmuCb(cb) + kCbActlr, "CB_ACTLR", __atomic_load_n(&gGpuActlrTarget, __ATOMIC_ACQUIRE));
    W_SMMU(smmuCba2r(cb), "CBA2R", 1);
    W_SMMU(smmuCbar(cb), "CBAR", kCbarS1);
    W_SMMU(smmuCb(cb) + kCbTcr2, "CB_TCR2", kTcr2_36);
    W_SMMU(smmuCb(cb) + kCbTcr, "CB_TCR", kTcr39);
    W_SMMU(smmuCb(cb) + kCbTtbr0, "CB_TTBR0_LO", static_cast<uint32_t>(root));
    W_SMMU(smmuCb(cb) + kCbTtbr0 + 4, "CB_TTBR0_HI", static_cast<uint32_t>(root >> 32));
    W_SMMU(smmuCb(cb) + kCbTtbr1, "CB_TTBR1_LO", 0);
    W_SMMU(smmuCb(cb) + kCbTtbr1 + 4, "CB_TTBR1_HI", 0);
    W_SMMU(smmuCb(cb) + kCbMair0, "CB_MAIR0", kMair0Nc);
    W_SMMU(smmuCb(cb) + kCbMair1, "CB_MAIR1", 0);
    W_SMMU(smmuCb(cb) + kCbFsr, "CB_FSR", kFsrAll);
    W_SMMU(smmuCb(cb) + kCbTlbiasid, "CB_TLBIASID", 1);
    W_SMMU(smmuCb(cb) + kCbTlbsync, "CB_TLBSYNC", 0);
    if (!waitBits(gSmmu + smmuCb(cb) + kCbTlbstatus, 1u, 0u, 100000)) {
        IOLog("OPD2515-GPU: SMMU CB %u TLB sync timeout\n", cb);
        return false;
    }
    W_SMMU(smmuCb(cb) + kCbSctlr, "CB_SCTLR", kSctlrOn);
    W_SMMU(smmuS2cr(static_cast<uint32_t>(gCtxSmr)), "S2CR", cb);
    W_SMMU(smmuSmr(static_cast<uint32_t>(gCtxSmr)), "SMR", smrVal);
    if (s.scr0 & kSmmuScr0ClientPd) {
        W_SMMU(kSmmuTlbiAllNsnh, "TLBIALLNSNH", 0);
        W_SMMU(kSmmuTlbiAllH, "TLBIALLH", 0);
        if (!smmuTlbSyncGlobal()) {
            IOLog("OPD2515-GPU: SMMU global TLB sync timeout\n");
            return false;
        }
        W_SMMU(kSmmuScr0, "sCR0", s.scr0 & ~kSmmuScr0ClientPd);
        gScr0Changed = true;
    }
    if (rd32(gSmmu + smmuSmr(static_cast<uint32_t>(gCtxSmr))) != smrVal ||
        (rd32(gSmmu + smmuS2cr(static_cast<uint32_t>(gCtxSmr))) & 0x300ffu) != cb ||
        !(rd32(gSmmu + smmuCb(cb) + kCbSctlr) & 1u) ||
        (rd32(gSmmu + kSmmuScr0) & kSmmuScr0ClientPd)) {
        IOLog("OPD2515-GPU: SMMU verify failed (smr=0x%x s2cr=0x%x sctlr=0x%x sCR0=0x%x)\n",
              rd32(gSmmu + smmuSmr(static_cast<uint32_t>(gCtxSmr))),
              rd32(gSmmu + smmuS2cr(static_cast<uint32_t>(gCtxSmr))),
              rd32(gSmmu + smmuCb(cb) + kCbSctlr), rd32(gSmmu + kSmmuScr0));
        return false;
    }
    return true;
}

bool smmuFaulted(const char *when) {
    if (gCtxCb < 0) return false;
    const uint32_t cb = static_cast<uint32_t>(gCtxCb);
    const uint32_t fsr = rd32(gSmmu + smmuCb(cb) + kCbFsr);
    if (!(fsr & kFsrAll)) return false;
    IOLog("OPD2515-GPU: SMMU FAULT (%s): fsr=0x%x far=0x%x%08x fsynr0=0x%x\n",
          when, fsr,
          rd32(gSmmu + smmuCb(cb) + kCbFar + 4),
          rd32(gSmmu + smmuCb(cb) + kCbFar),
          rd32(gSmmu + smmuCb(cb) + kCbFsynr0));
    return true;
}

void smmuContextOff() {
    if (gCtxCb < 0) return;
    const uint32_t cb = static_cast<uint32_t>(gCtxCb);
    if (!smmuReadable()) {
        gCtxCb = gCtxSmr = -1;
        return;
    }
    // Never write back reset garbage if CX was collapsed at initial survey.
    W_SMMU(smmuSmr(static_cast<uint32_t>(gCtxSmr)), "SMR", gFound.smmu ? gOldSmr : 0u);
    W_SMMU(smmuS2cr(static_cast<uint32_t>(gCtxSmr)), "S2CR", gFound.smmu ? gOldS2cr : kS2crFault);
    W_SMMU(smmuCb(cb) + kCbTlbiasid, "CB_TLBIASID", 1);
    W_SMMU(smmuCb(cb) + kCbTlbsync, "CB_TLBSYNC", 0);
    (void)waitBits(gSmmu + smmuCb(cb) + kCbTlbstatus, 1u, 0u, 100000);
    W_SMMU(smmuCb(cb) + kCbSctlr, "CB_SCTLR", gFound.smmu ? (gOldSctlr & ~1u) : 0u);
    if (gFound.smmu) {
        W_SMMU(smmuCbar(cb), "CBAR", gOldCbar);
        W_SMMU(smmuCba2r(cb), "CBA2R", gOldCba2r);
        W_SMMU(smmuCb(cb) + kCbActlr, "CB_ACTLR", gOldActlr);
    }
    if (gScr0Changed) {
        W_SMMU(kSmmuScr0, "sCR0", gOldScr0);
        gScr0Changed = false;
    }
    gCtxCb = gCtxSmr = -1;
}

// ---- TrustZone SCM (serialized via IOLock, handles INTERRUPTED / WAITQ_RESUME / WAITQ_ACK) ----
int32_t scmCall(uint64_t fn, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t *answer) {
    if (gScmLock) IOLockLock(gScmLock);
    uint64_t session = 0, f = fn, ai = arginfo, xa = a, xb = b, xc = c, xd = d;
    int waits = 0;
    int32_t ret = -1;

    for (int i = 0; i < 100; ++i) {
        register uint64_t x0 __asm__("x0") = (i == 0 || f != fn) ? f : 1ULL;
        register uint64_t x1 __asm__("x1") = ai;
        register uint64_t x2 __asm__("x2") = xa;
        register uint64_t x3 __asm__("x3") = xb;
        register uint64_t x4 __asm__("x4") = xc;
        register uint64_t x5 __asm__("x5") = xd;
        register uint64_t x6 __asm__("x6") = session;
        register uint64_t x7 __asm__("x7") = 0;

        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                         :
                         : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
        session = x6;
        if (x0 == 1ULL) {
            f = fn;
            continue;
        }
        if (x0 == 2ULL && waits < 300) {
            if (waits++ == 0) {
                IOLog("OPD2515-GPU: TZ call 0x%llx waitq resume (wq=0x%llx ctx=0x%llx)\n",
                      (unsigned long long)fn, (unsigned long long)x1, (unsigned long long)x2);
            }
            IOSleep(10);
            f = (1ULL << 30) | (2ULL << 24) | (0x24ULL << 8) | 2ULL;  // WAITQ_RESUME
            ai = 1;
            xa = x2;
            xb = xc = xd = 0;
            session = 0;
            i = 0;
            continue;
        }
        if (x0 == 3ULL && waits < 300) {
            if (waits++ == 0) {
                IOLog("OPD2515-GPU: TZ call 0x%llx waitq ack (ctx=0x%llx)\n",
                      (unsigned long long)fn, (unsigned long long)x2);
            }
            f = (1ULL << 30) | (2ULL << 24) | (0x24ULL << 8) | 1ULL;  // WAITQ_ACK
            ai = 1;
            xa = x2 & 0xffffffffULL;
            xb = xc = xd = 0;
            session = 0;
            i = 0;
            continue;
        }
        if (answer) *answer = x1;
        ret = static_cast<int32_t>(x0);
        break;
    }

    if (gScmLock) IOLockUnlock(gScmLock);
    return ret;
}

// ---- GPUCC / CX GDSC / PLL0 power-up & reverse teardown ----
PowerTook gTook = {};

__attribute__((noinline))
bool powerUp() {
    bzero(&gTook, sizeof(gTook));
    gTook.gdscr = rdCc(kCxGdscr);
    if ((gTook.gdscr & kGdscWaitMask) != kGdscWaitCx) {
        W_CC(kCxGdscr, "CX_GDSCR_WAITS", (rdCc(kCxGdscr) & ~kGdscWaitMask) | kGdscWaitCx);
        gTook.gdscWaits = true;
    }
    if (!cxOn()) {
        W_CC(kCxGdscr, "CX_GDSCR", rdCc(kCxGdscr) & ~kGdscSwCollapse);
        gTook.cx = true;
        IODelay(1);
        if (!waitBits(gpuccVa(kCxGdsHwCtrl), kGdscPowerOn, kGdscPowerOn, 2000)) {
            IOLog("OPD2515-GPU: CX GDSC did not power on (gdscr=0x%x hw=0x%x)\n",
                  rdCc(kCxGdscr), rdCc(kCxGdsHwCtrl));
            return false;
        }
        IODelay(1);
    }
    if (!(rdCc(kCxGdscr) & kGdscRetainFf)) {
        W_CC(kCxGdscr, "CX_GDSCR_RETAIN", rdCc(kCxGdscr) | kGdscRetainFf);
    }

    if (!(rd32(gGcc + kGccGpll0Vote) & kGccVoteGpll0Div)) {
        W_GCC(kGccGpll0Vote, "GCC_GPLL0_VOTE", rd32(gGcc + kGccGpll0Vote) | kGccVoteGpll0Div);
        gTook.gpll0Div = true;
        IODelay(10);
    }

    gTook.gmuCfg = rdCc(kGmuRcgr + 4);
    gTook.hubCfg = rdCc(kHubRcgr + 4);
    if (!pll0On()) return false;
    gTook.gmuRcg = true;
    if (!rcgSet(kGmuRcgr, kRcgCfgGmu475, "GMU_RCGR")) return false;
    gTook.hubRcg = true;
    if (!rcgSet(kHubRcgr, kRcgCfgHub150, "HUB_RCGR")) return false;

    if (!branchOn(kCbcrAhb, "CBCR_AHB", gTook.ahb, false) ||
        !branchOn(kCbcrCxGmu, "CBCR_CX_GMU", gTook.cxGmu, true) ||
        !branchOn(kCbcrCxo, "CBCR_CXO", gTook.cxo, true)) {
        return false;
    }
    if (!(rd32(gGcc + kGccGpuGemnocGfxCbcr) & kCbcrEnable)) {
        W_GCC(kGccGpuGemnocGfxCbcr, "GCC_GPU_GEMNOC_GFX", rd32(gGcc + kGccGpuGemnocGfxCbcr) | kCbcrEnable);
        gTook.gemnoc = true;
        (void)waitBits(gGcc + kGccGpuGemnocGfxCbcr, kCbcrOff, 0u, 2000);
    }
    if (!branchOn(kCbcrHubCxInt, "CBCR_HUB_CX_INT", gTook.hubCxInt, true) ||
        !branchOn(kCbcrSmmuVote, "CBCR_SMMU_VOTE", gTook.smmuVote, true)) {
        return false;
    }
    if (!gmuReadable()) {
        IOLog("OPD2515-GPU: GMU clocks not all running after powerUp\n");
        return false;
    }

    const uint64_t t0 = mach_absolute_time();
    const uint32_t c0 = rdG(GMU_ALWAYS_ON_COUNTER_L);
    IOSleep(10);
    const uint32_t c1 = rdG(GMU_ALWAYS_ON_COUNTER_L);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    const uint32_t aoHz = ns ? static_cast<uint32_t>(static_cast<uint64_t>(c1 - c0) * 1000000000ULL / ns) : 0;
    IOLog("OPD2515-GPU: power UP! GMU AON=%u Hz (expect ~19.2MHz) sysreset=0x%x fwver=0x%x rscc0=0x%x\n",
          aoHz, rdG(GMU_CM3_SYSRESET), rdG(GMU_CORE_FW_VERSION), rdRscc(GPU_RSCC_RSC_STATUS0_DRV0));
    return true;
}

void powerBack() {
    branchBack(kCbcrSmmuVote, "CBCR_SMMU_VOTE", gTook.smmuVote);
    branchBack(kCbcrHubCxInt, "CBCR_HUB_CX_INT", gTook.hubCxInt);
    if (gTook.gemnoc) {
        W_GCC(kGccGpuGemnocGfxCbcr, "GCC_GPU_GEMNOC_GFX", rd32(gGcc + kGccGpuGemnocGfxCbcr) & ~kCbcrEnable);
        gTook.gemnoc = false;
    }
    branchBack(kCbcrCxo, "CBCR_CXO", gTook.cxo);
    branchBack(kCbcrCxGmu, "CBCR_CX_GMU", gTook.cxGmu);
    branchBack(kCbcrAhb, "CBCR_AHB", gTook.ahb);
    if (gTook.hubRcg) {
        if ((rdCc(kHubRcgr + 4) & kRcgCfgMask) != (gTook.hubCfg & kRcgCfgMask)) {
            (void)rcgSet(kHubRcgr, gTook.hubCfg & kRcgCfgMask, "HUB_RCGR");
        }
        gTook.hubRcg = false;
    }
    if (gTook.gmuRcg) {
        if ((rdCc(kGmuRcgr + 4) & kRcgCfgMask) != (gTook.gmuCfg & kRcgCfgMask)) {
            (void)rcgSet(kGmuRcgr, gTook.gmuCfg & kRcgCfgMask, "GMU_RCGR");
        }
        gTook.gmuRcg = false;
    }
    pll0Back();
    if (gTook.gpll0Div) {
        W_GCC(kGccGpll0Vote, "GCC_GPLL0_VOTE", rd32(gGcc + kGccGpll0Vote) & ~kGccVoteGpll0Div);
        gTook.gpll0Div = false;
    }
    if (gTook.cx) {
        W_CC(kCxGdscr, "CX_GDSCR", rdCc(kCxGdscr) | kGdscSwCollapse);
        gTook.cx = false;
        IOSleep(1);
        IOLog("OPD2515-GPU: CX collapse requested: hw_ctrl=0x%08x (%s)\n",
              rdCc(kCxGdsHwCtrl), cxOn() ? "still on" : "off");
    }
    if (gTook.gdscWaits || (rdCc(kCxGdscr) & kGdscRetainFf) != (gTook.gdscr & kGdscRetainFf)) {
        const uint32_t mask = kGdscWaitMask | kGdscRetainFf;
        W_CC(kCxGdscr, "CX_GDSCR_RESTORE", (rdCc(kCxGdscr) & ~mask) | (gTook.gdscr & mask));
        gTook.gdscWaits = false;
    }
}

}  // namespace baldur_gpu_impl
