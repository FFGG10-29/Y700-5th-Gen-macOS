// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurGpu platform primitives: global state, MMIO helpers, register snapshot/diff, cmd-db, OPP/BW HFI tables.
#include "BaldurGpuInternal.h"

using namespace opd2515_gen8;

namespace baldur_gpu_impl {

// ---- Global driver state (single probe thread) ----
volatile uint32_t gGpuActlrTarget = kActlrAdrenoGmu; // T-4.1b: 0x303 default; 0x32b when gpuprobe bit 0x20 set
volatile uint32_t gGpuLlccReq     = 0u;              // Wave 3B T2.2: gpuprobe bit 0x40 requested
volatile uint32_t gGpuLlccOn      = 0u;              // SCID 9 (4.5 MiB GPU LLCC) active + GBIF_SCACHE programmed
volatile uint32_t gGpuHtwLlccOn   = 0u;              // SCID 11 (256 KiB HTW LLCC) active
volatile uint32_t gCpuLlccReq     = 0u;              // Wave 4 T4.1: gpuprobe bit 0x80 requested
volatile uint32_t gCpuLlccOn      = 0u;              // SCID 1 (4.5 MiB CPUSS LLCC) active (one-way, never deactivated live)
volatile uint32_t gLlccActBusy    = 0u;              // serialize concurrent LLCC config/activate calls

vm_offset_t gGcc = 0, gGpu = 0, gSmmu = 0, gCmdDbVa = 0;
vm_offset_t gLlcc0 = 0, gLlccOr = 0, gLlccAnd = 0;
const volatile uint8_t *gCmdDb = nullptr;
uint32_t gWriteCount = 0;
bool gWlogQuiet = false;
uint32_t gSmmuPgSize = 0x1000, gSmmuNumPage = 32;
IOLock *gScmLock = nullptr;

__attribute__((noinline)) uint32_t rd32(vm_offset_t addr) {
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

__attribute__((noinline)) void wr32(vm_offset_t addr, uint32_t v) {
    __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(addr) : "memory");
}

void toMemory(vm_offset_t start, vm_size_t size) {
    for (vm_offset_t line = start & ~static_cast<vm_offset_t>(63); line < start + size; line += 64) {
        __asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
    }
    settle();
}

void wlog(vm_offset_t va, uint64_t pa, const char *name, uint32_t v) {
    const uint32_t was = rd32(va);
    wr32(va, v);
    ++gWriteCount;
    if (!gWlogQuiet) {
        IOLog("OPD2515-GPU: w %s @0x%llx: 0x%x -> 0x%x\n", name, (unsigned long long)pa, was, v);
    }
}

bool waitBits(vm_offset_t addr, uint32_t mask, uint32_t want, uint32_t us) {
    uint32_t elapsed = 0;
    while (elapsed < us) {
        if ((rd32(addr) & mask) == want) return true;
        if (elapsed < 200) {
            IODelay(10);
            elapsed += 10;
        } else {
            IOSleep(1);
            elapsed += 1000;
        }
    }
    return (rd32(addr) & mask) == want;
}

// ---- Snapshot & Register Diff ----
namespace {

constexpr SurveyReg kSurveyRegs[] = {
    {"GCC_GPLL0_VOTE", 0, kGccGpll0Vote},
    {"GCC_GPU_CFG_AHB", 0, kGccGpuCfgAhbCbcr},
    {"GCC_GPU_GEMNOC_GFX", 0, kGccGpuGemnocGfxCbcr},
    {"PLL0_MODE", 1, kPll0 + kPllMode},
    {"PLL0_OPMODE", 1, kPll0 + kPllOpmode},
    {"PLL0_STATE", 1, kPll0 + kPllState},
    {"PLL0_STATUS", 1, kPll0 + kPllStatus},
    {"PLL0_L", 1, kPll0 + kPllL},
    {"PLL0_ALPHA", 1, kPll0 + kPllAlpha},
    {"PLL0_USER_CTL", 1, kPll0 + kPllUserCtl},
    {"PLL0_USER_CTL_U", 1, kPll0 + kPllUserCtlU},
    {"PLL0_CONFIG_CTL", 1, kPll0 + kPllConfigCtl},
    {"PLL0_CONFIG_CTL_U", 1, kPll0 + kPllConfigCtlU},
    {"PLL0_CONFIG_CTL_U1", 1, kPll0 + kPllConfigCtlU1},
    {"PLL0_TEST_CTL", 1, kPll0 + kPllTestCtl},
    {"PLL0_TEST_CTL_U", 1, kPll0 + kPllTestCtlU},
    {"GMU_RCGR_CMD", 1, kGmuRcgr},
    {"GMU_RCGR_CFG", 1, kGmuRcgr + 4},
    {"HUB_RCGR_CMD", 1, kHubRcgr},
    {"HUB_RCGR_CFG", 1, kHubRcgr + 4},
    {"HUB_DIV", 1, kHubDiv},
    {"CBCR_AHB", 1, kCbcrAhb},
    {"CBCR_CX_GMU", 1, kCbcrCxGmu},
    {"CBCR_CXO", 1, kCbcrCxo},
    {"CBCR_HUB_CX_INT", 1, kCbcrHubCxInt},
    {"CBCR_MEMNOC_GFX", 1, kCbcrMemnocGfx},
    {"CBCR_GX_GMU", 1, kCbcrGxGmu},
    {"CBCR_SMMU_VOTE", 1, kCbcrSmmuVote},
    {"CBCR_HUB_AON", 1, kCbcrHubAon},
    {"CBCR_RSCC_HUB_AON", 1, kCbcrRsccHubAon},
    {"CBCR_RSCC_XO_AON", 1, kCbcrRsccXoAon},
    {"CBCR_CXO_AON", 1, kCbcrCxoAon},
    {"CX_GDSCR", 1, kCxGdscr},
    {"CX_GDS_HW_CTRL", 1, kCxGdsHwCtrl},
    {"GMU_CM3_SYSRESET", 2, GMU_CM3_SYSRESET},
    {"GMU_CM3_FW_INIT_RESULT", 2, GMU_CM3_FW_INIT_RESULT},
    {"GMU_CORE_FW_VERSION", 2, GMU_CORE_FW_VERSION},
    {"GMU_HFI_CTRL_STATUS", 2, GMU_HFI_CTRL_STATUS},
    {"GMU_PWR_CLK_STATUS", 2, GMU_PWR_CLK_STATUS},
    {"GMU_RPMH_POWER_STATE", 2, GPU_GMU_CX_GMU_RPMH_POWER_STATE},
    {"GMU_AO_CX_BUSY", 2, GPU_GMU_AO_GPU_CX_BUSY_STATUS},
    {"GMU_GENERAL_8", 2, GMU_GENERAL_8},
    {"GMU_GENERAL_9", 2, GMU_GENERAL_9},
    {"GMU_GENERAL_10", 2, GMU_GENERAL_10},
    {"RSCC_STATUS0_DRV0", 3, GPU_RSCC_RSC_STATUS0_DRV0},
    {"RSCC_SEQ_BUSY_DRV0", 3, RSCC_SEQ_BUSY_DRV0},
    {"CX_MISC_SW_FUSE", 4, CX_MISC_SW_FUSE_VALUE},
    {"CX_MISC_SLICE_ENABLE", 4, CX_MISC_SLICE_ENABLE_FINAL},
    {"CX_MISC_TCM_RET_CNTL", 4, CX_MISC_TCM_RET_CNTL},
    {"CX_MISC_GFX_PWR_CLK", 4, CX_MISC_GFX_PWR_CLK_STATUS},
    {"GX_GDSCR", 2, static_cast<uint32_t>(kGxGdscrOff / 4)},
    {"GX_GDSCR_CFG", 2, static_cast<uint32_t>((kGxGdscrOff + 4) / 4)},
};
static_assert(sizeof(kSurveyRegs) / sizeof(kSurveyRegs[0]) == kSurveyRegCount, "kSurveyRegCount mismatch");

vm_offset_t surveyRegVa(const SurveyReg &r) {
    switch (r.where) {
    case 0: return gGcc + r.off;
    case 1: return gpuccVa(r.off);
    case 2: return gGpu + 4UL * r.off;
    case 3: return gGpu + kRsccOff + 4UL * r.off;
    default: return gGpu + kCxMiscOff + 4UL * r.off;
    }
}

constexpr GmuOpp kBaldurGmuOpps[] = {
    {475,  56},
    {575,  64},
    {700, 128},
    {750, 256},
};

}  // namespace

Snapshot gFound = {}, gAfter = {};

void smmuGeometry(uint32_t idr1) {
    gSmmuPgSize = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
    gSmmuNumPage = 1u << (((idr1 >> 28) & 7u) + 1u);
}

void takeSnapshot(Snapshot &s, bool quiet) {
    bzero(&s, sizeof(s));
    const uint32_t cfgAhb = rd32(gGcc + kGccGpuCfgAhbCbcr);
    const bool gpuccOk = (cfgAhb & kCbcrOff) == 0;
    s.cx = gpuccOk && cxOn();
    s.gmu = gpuccOk && gmuReadable();
    s.smmu = gpuccOk && smmuReadable();

    for (unsigned i = 0; i < kSurveyRegCount; ++i) {
        const SurveyReg &r = kSurveyRegs[i];
        if (r.where >= 1 && !gpuccOk) continue;
        if (r.where >= 2 && !s.gmu) continue;
        s.value[i] = rd32(surveyRegVa(r));
        s.valid[i] = true;
    }

    if (!quiet) {
        IOLog("OPD2515-GPU: survey GCC gpll0=0x%08x cfg_ahb=0x%08x gemnoc=0x%08x | cx=%u gmu=%u smmu=%u\n",
              s.value[0], s.value[1], s.value[2], s.cx ? 1u : 0u, s.gmu ? 1u : 0u, s.smmu ? 1u : 0u);
        if (gpuccOk) {
            IOLog("OPD2515-GPU: survey GPUCC PLL0 mode=0x%x op=0x%x st=0x%x L=0x%x alpha=0x%x uctl=0x%x/%x\n",
                  rdCc(kPllMode), rdCc(kPllOpmode), rdCc(kPllState), rdCc(kPllL), rdCc(kPllAlpha),
                  rdCc(kPllUserCtl), rdCc(kPllUserCtlU));
            IOLog("OPD2515-GPU: survey GPUCC CX gdscr=0x%08x hw_ctrl=0x%08x smmu_vote=0x%08x ahb=0x%08x cx_gmu=0x%08x hub=0x%08x\n",
                  rdCc(kCxGdscr), rdCc(kCxGdsHwCtrl), rdCc(kCbcrSmmuVote),
                  rdCc(kCbcrAhb), rdCc(kCbcrCxGmu), rdCc(kCbcrHubCxInt));
        }
    }

    if (!s.smmu) return;
    s.scr0 = rd32(gSmmu + kSmmuScr0);
    s.idr0 = rd32(gSmmu + kSmmuIdr0);
    s.idr1 = rd32(gSmmu + kSmmuIdr1);
    s.idr2 = rd32(gSmmu + kSmmuIdr2);
    s.gfsr = rd32(gSmmu + kSmmuSgfsr);
    smmuGeometry(s.idr1);
    s.nsmr = s.idr0 & 0xffu;
    s.ncb = s.idr1 & 0xffu;
    if (s.nsmr > kSmmuMaxSmrs || s.ncb > kSmmuMaxCbs || gSmmuNumPage * gSmmuPgSize * 2u > kSmmuSize) {
        IOLog("OPD2515-GPU: SMMU geometry out of range (idr0=0x%x idr1=0x%x)\n", s.idr0, s.idr1);
        s.smmu = false;
        return;
    }
    for (uint32_t i = 0; i < s.nsmr; ++i) {
        s.smr[i] = rd32(gSmmu + smmuSmr(i));
        s.s2cr[i] = rd32(gSmmu + smmuS2cr(i));
    }
    for (uint32_t i = 0; i < s.ncb; ++i) {
        s.cbSctlr[i] = rd32(gSmmu + smmuCb(i) + kCbSctlr);
        s.cbar[i] = rd32(gSmmu + smmuCbar(i));
    }
    if (!quiet) {
        IOLog("OPD2515-GPU: SMMU sCR0=0x%08x idr0=0x%08x(smrs=%u) idr1=0x%08x(cbs=%u pg=%u np=%u) idr2=0x%08x gfsr=0x%08x\n",
              s.scr0, s.idr0, s.nsmr, s.idr1, s.ncb, gSmmuPgSize, gSmmuNumPage, s.idr2, s.gfsr);
    }
}

uint32_t compareSnapshots(const Snapshot &a, const Snapshot &b) {
    uint32_t diffs = 0;
    for (unsigned i = 0; i < kSurveyRegCount; ++i) {
        if (a.valid[i] && b.valid[i] && a.value[i] != b.value[i]) {
            ++diffs;
            IOLog("OPD2515-GPU: diff %s: found=0x%x now=0x%x\n", kSurveyRegs[i].name, a.value[i], b.value[i]);
        } else if (a.valid[i] != b.valid[i]) {
            ++diffs;
            IOLog("OPD2515-GPU: diff %s: readable %u -> %u\n", kSurveyRegs[i].name, a.valid[i] ? 1u : 0u, b.valid[i] ? 1u : 0u);
        }
    }
    if (a.smmu && b.smmu) {
        if (a.scr0 != b.scr0) {
            ++diffs;
            IOLog("OPD2515-GPU: diff SMMU sCR0: 0x%x -> 0x%x\n", a.scr0, b.scr0);
        }
        for (uint32_t i = 0; i < a.nsmr && i < b.nsmr; ++i) {
            if (a.smr[i] != b.smr[i] || a.s2cr[i] != b.s2cr[i]) {
                ++diffs;
                IOLog("OPD2515-GPU: diff SMMU SMR/S2CR[%u]: 0x%x/0x%x -> 0x%x/0x%x\n",
                      i, a.smr[i], a.s2cr[i], b.smr[i], b.s2cr[i]);
            }
        }
        for (uint32_t i = 0; i < a.ncb && i < b.ncb; ++i) {
            if (a.cbSctlr[i] != b.cbSctlr[i]) {
                ++diffs;
                IOLog("OPD2515-GPU: diff SMMU CB[%u] SCTLR: 0x%x -> 0x%x\n", i, a.cbSctlr[i], b.cbSctlr[i]);
            }
        }
    }
    return diffs;
}

// ---- cmd-db (read-only byte-wise access) ----
void cmdDbCopy(void *dst, const volatile uint8_t *src, size_t n) {
    uint8_t *d = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i) d[i] = src[i];
}

uint32_t cmdDbFind(const char *name, const volatile uint8_t **aux, unsigned *auxLen) {
    char id[8] = {};
    *aux = nullptr;
    *auxLen = 0;
    if (!gCmdDb || !(gCmdDb[4] == 0xdb && gCmdDb[5] == 0x30 && gCmdDb[6] == 0x03 && gCmdDb[7] == 0x0c)) {
        return 0;
    }
    const size_t nlen = strlen(name);
    memcpy(id, name, nlen < sizeof(id) ? nlen : sizeof(id));
    const volatile uint8_t *data = gCmdDb + 8 + 8 * sizeof(CmdDbSlave) + 8;
    for (unsigned s = 0; s < 8; ++s) {
        CmdDbSlave slave = {};
        cmdDbCopy(&slave, gCmdDb + 8 + s * sizeof(slave), sizeof(slave));
        if (slave.id == 0 || slave.count > 512) continue;
        for (unsigned i = 0; i < slave.count; ++i) {
            CmdDbEntry e = {};
            cmdDbCopy(&e, data + slave.header_offset + i * sizeof(e), sizeof(e));
            if (memcmp(e.id, id, sizeof(id)) != 0) continue;
            if ((uint32_t)slave.data_offset + e.offset + e.length <= kCmdDbSize) {
                *aux = data + slave.data_offset + e.offset;
                *auxLen = e.length;
            }
            return e.address;
        }
    }
    return 0;
}

bool arcRead(ArcRail &a, bool quiet) {
    const volatile uint8_t *aux = nullptr;
    unsigned len = 0;
    a.count = 0;
    a.address = cmdDbFind(a.name, &aux, &len);
    for (unsigned i = 0; a.address && aux && i < len / 2 && i < 32; ++i) {
        a.level[i] = static_cast<uint16_t>(aux[2 * i] | (aux[2 * i + 1] << 8));
        a.count = i + 1;
    }
    while (a.count > 0 && a.level[a.count - 1] == 0) --a.count;
    if (!quiet) {
        char buf[220] = {};
        int at = 0;
        for (unsigned i = 0; i < a.count && at < (int)sizeof(buf) - 8; ++i) {
            at += snprintf(buf + at, sizeof(buf) - (size_t)at, " %u", a.level[i]);
        }
        IOLog("OPD2515-GPU: cmd-db %-8s @0x%05x (%u lvls):%s\n", a.name, a.address, a.count,
              a.address ? buf : " (not found)");
    }
    return a.address != 0 && a.count != 0;
}

int arcIndex(const ArcRail &a, uint32_t lvl, bool clamp) {
    for (unsigned j = 0; j < a.count; ++j) {
        if (a.level[j] >= lvl) return static_cast<int>(j);
    }
    return (clamp && a.count) ? static_cast<int>(a.count - 1) : -1;
}

// ---- SM8850 (kaanapali / baldur) Adreno 840v2 OPP & BW tables (verified from boards/baldur/live-fdt.dtb) ----
uint32_t gGpuMhz[kGxMax], gGpuLevel[kGxMax], gGpuKbps[kGxMax], gGpuAcd[kGxMax];
uint32_t gGxVotes[kGxMax], gDepVotes[kGxMax], gCxVotes[kCxMax], gBwKbps[kBwMax];
unsigned gNumGpu = 0, gNumGmu = 0, gNumBw = 0;
uint32_t gSpeedBin = 0, gBinIdx = 0;
uint32_t gUiFloorOpp = 10u; // resolved dynamically to ~578 MHz after buildHfiTables()
volatile uint32_t gCurGpuOpp = 0, gCurGpuMhz = 0, gCurGpuBwKbps = 0;
volatile bool gApiUp = false;
baldur_gpu_recovery::RecoveryGuard gRecovery = {};
int gWaiterDrainEvent = 0;
volatile uint32_t gLastFence = 0;
uint32_t gFixedGpuOpp = 10u; // resolved dynamically to ~578 MHz unless pinned by gpu-opp=N
IOLock *gHfiLock = nullptr;
bool gHfiQuiet = false;
volatile uint32_t gGpuDcvsWant = 0u;
volatile uint32_t gGpuDcvsOn   = 0u;
int gGpuDcvsEvt = 0;
volatile uint32_t gGpuBusyPct  = 0u;
volatile uint64_t gGpuTotalBusyNs = 0ULL;
opd2515_power::GpuDcvsState gDcvs = {};
uint32_t gDcvsSaved[3] = {};
uint64_t gDcvsLastBusyTicks = 0ULL;
uint64_t gDcvsLastAbs       = 0ULL;
uint32_t gDcvsLastFence     = 0u;
uint32_t gDcvsThermCnt      = 0u;
uint32_t gDcvsProfileGen    = 0u;
// Wave 3B T1.3: CX-domain GBIF/GBIF_PWR counters & decoupled BW-DCVS
volatile uint32_t gGpuBwDcvsOn       = 1u;
volatile uint32_t gGpuBwGxFloorOpp   = 13u; // resolved dynamically to ~826 MHz after buildHfiTables()
volatile uint32_t gCurGpuBwIdx       = 0u;
volatile uint32_t gLastGpuVotedAb    = 0u;
opd2515_power::GpuBwDcvsState gBwDcvs = {};
uint32_t gGbifSaved[3]               = {};
uint32_t gGbifLast[6]                = {};
uint32_t gPerfMsg[5 + 3 * kGxMax + 2 + 2 * kCxMax];
unsigned gPerfWords = 0;
uint32_t gBwMsg[kBwWords];

__attribute__((noinline))
bool buildHfiTables() {
    ArcRail gfx = {"gfx.lvl", 0, {}, 0};
    ArcRail mx  = {"mx.lvl", 0, {}, 0};
    ArcRail cx  = {"cx.lvl", 0, {}, 0};
    ArcRail gmxc = {"gmxc.lvl", 0, {}, 0};
    ArcRail gbx  = {"gbx.lvl", 0, {}, 0};

    if (!arcRead(gfx, false) || !arcRead(mx, false) || !arcRead(cx, false)) {
        IOLog("OPD2515-GPU: cmd-db missing gfx/mx/cx; cannot build HFI tables\n");
        return false;
    }
    const ArcRail *sec = arcRead(gmxc, false) ? &gmxc : &mx;
    (void)arcRead(gbx, false);

    // Read SM8850 QFPROM gpu_speed_bin@142 (reg=<0x142 0x2>, bits=<3 9>, read-only)
    gSpeedBin = 0u;
    gBinIdx = 0u;
    {
        const vm_offset_t qfp = baldur_io_map(opd2515_power::kBaldurQfpromPhys,
                                              opd2515_power::kBaldurQfpromSize, VM_WIMG_IO);
        if (qfp) {
            const uint32_t word140 = rd32(qfp + opd2515_power::kBaldurSpeedBinWordOff);
            gSpeedBin = opd2515_power::baldurDecodeGpuSpeedBin(word140);
            baldur_io_unmap(qfp, opd2515_power::kBaldurQfpromSize);
        }
    }
    int32_t binOverride = -1;
    (void)PE_parse_boot_argn("baldur-gpu-bin", &binOverride, sizeof(binOverride));
    const uint32_t activeOpps = opd2515_power::baldurSelectGpuOppCount(gSpeedBin, binOverride, &gBinIdx);

    gNumGpu = 1;
    gNumBw = 1;
    gGpuMhz[0] = gGpuLevel[0] = gGpuKbps[0] = gGpuAcd[0] = 0;
    gBwKbps[0] = 0;
    for (unsigned i = 0; i < activeOpps && i < opd2515_power::kBaldurGpuOppMaxCount && gNumGpu < kGxMax; ++i) {
        const auto &opp = opd2515_power::kBaldurGpuOppsAll[i];
        if (arcIndex(gfx, opp.level, false) < 0) {
            IOLog("BaldurGpu: skipping OPP %u MHz (level 0x%x not in gfx.lvl)\n", opp.mhz, opp.level);
            continue;
        }
        gGpuMhz[gNumGpu]   = opp.mhz;
        gGpuLevel[gNumGpu] = opp.level;
        gGpuKbps[gNumGpu]  = opp.kbps;
        gGpuAcd[gNumGpu]   = opp.acd;
        ++gNumGpu;
    }
    if (gNumGpu <= 1) {
        IOLog("BaldurGpu: no GPU OPPs matched gfx.lvl!\n");
        return false;
    }
    // Resolve SM8850 UI floor (~578 MHz) and BW-DCVS GX floor (~826 MHz) dynamically from active OPPs
    gUiFloorOpp = opd2515_power::gpuOppForMhz(gGpuMhz, gNumGpu - 1u, 578u);
    __atomic_store_n(&gGpuBwGxFloorOpp,
                     opd2515_power::gpuOppForMhz(gGpuMhz, gNumGpu - 1u, 826u), __ATOMIC_RELEASE);
    IOLog("BaldurGpu: QFPROM speed_bin=0x%x override=%d -> bin=%u (%u OPPs, %u..%u MHz, ui_floor=%u/%uMHz bw_floor=%u/%uMHz)\n",
          gSpeedBin, binOverride, gBinIdx, gNumGpu - 1u, gGpuMhz[1], gGpuMhz[gNumGpu - 1u],
          gUiFloorOpp, gGpuMhz[gUiFloorOpp],
          __atomic_load_n(&gGpuBwGxFloorOpp, __ATOMIC_ACQUIRE),
          gGpuMhz[__atomic_load_n(&gGpuBwGxFloorOpp, __ATOMIC_ACQUIRE)]);

    // Exact 12-level SM8850 DT qcom,bus-table-ddr (0..20832031 kB/s)
    gNumBw = 0;
    for (unsigned i = 0; i < opd2515_power::kAlorBusTableDdrCount && gNumBw < kBwMax; ++i) {
        gBwKbps[gNumBw++] = opd2515_power::kAlorBusTableDdr[i];
    }

    gGxVotes[0] = (static_cast<uint32_t>(gfx.level[0]) << 16) |
                  (static_cast<uint32_t>(arcIndex(*sec, gfx.level[0], true)) << 8);
    gDepVotes[0] = 0xffffffffu;
    for (unsigned i = 1; i < gNumGpu; ++i) {
        const int p = arcIndex(gfx, gGpuLevel[i], false);
        if (p < 0) {
            IOLog("OPD2515-GPU: gfx.lvl missing level %u (%u MHz)\n", gGpuLevel[i], gGpuMhz[i]);
            return false;
        }
        const int s = arcIndex(*sec, gfx.level[p], true);
        gGxVotes[i] = (static_cast<uint32_t>(gfx.level[p]) << 16) |
                      (static_cast<uint32_t>(s) << 8) | static_cast<uint32_t>(p);
        const int m = arcIndex(mx, gGpuLevel[i], true);
        gDepVotes[i] = (0x3fffu << 14) | (static_cast<uint32_t>(m) << 8) | 0xffu;
        if (gbx.count) {
            const int bx = arcIndex(gbx, gfx.level[p], true);
            gDepVotes[i] = (gDepVotes[i] & ~(0x3fu << 20)) | ((static_cast<uint32_t>(bx) & 0x3fu) << 20);
        }
    }

    gNumGmu = 1;
    gCxVotes[0] = (static_cast<uint32_t>(cx.level[0]) << 16) |
                  (static_cast<uint32_t>(arcIndex(mx, cx.level[0], true)) << 8);
    for (unsigned i = 0; i < sizeof(kBaldurGmuOpps) / sizeof(kBaldurGmuOpps[0]) && gNumGmu < kCxMax; ++i, ++gNumGmu) {
        const int p = arcIndex(cx, kBaldurGmuOpps[i].level, false);
        if (p < 0) {
            IOLog("BaldurGpu: cx.lvl missing level %u (GMU %u MHz)\n", kBaldurGmuOpps[i].level, kBaldurGmuOpps[i].mhz);
            return false;
        }
        const int s = arcIndex(mx, cx.level[p], true);
        gCxVotes[gNumGmu] = (static_cast<uint32_t>(cx.level[p]) << 16) |
                            (static_cast<uint32_t>(s) << 8) | static_cast<uint32_t>(p);
    }

    unsigned at = 0;
    gPerfMsg[at++] = 0;
    gPerfMsg[at++] = 0;
    gPerfMsg[at++] = 1;  // HFI_TABLE_GPU_PERF
    gPerfMsg[at++] = gNumGpu;
    gPerfMsg[at++] = 3;
    for (unsigned i = 0; i < gNumGpu; ++i) {
        gPerfMsg[at++] = gGxVotes[i];
        gPerfMsg[at++] = gDepVotes[i];
        gPerfMsg[at++] = gGpuMhz[i] * 1000u;
    }
    gPerfMsg[at++] = gNumGmu;
    gPerfMsg[at++] = 2;
    gPerfMsg[at++] = gCxVotes[0];
    gPerfMsg[at++] = 0;
    for (unsigned i = 1; i < gNumGmu; ++i) {
        gPerfMsg[at++] = gCxVotes[i];
        gPerfMsg[at++] = kBaldurGmuOpps[i - 1].mhz * 1000u;
    }
    gPerfWords = at;

    // BW table (SH0/16, MC0/4, ACV perfmode bit 2 >= 10687500 kB/s, CN0)
    struct BcmDef { const char *name; uint32_t buswidth; bool fixed; uint32_t perfmode; uint32_t perfmodeKbps; };
    static constexpr BcmDef kBcms[3] = {
        {"SH0", 16, false, 0, 0},
        {"MC0",  4, false, 0, 0},
        {"ACV",  0, true,  1u << 2, 10687500u},
    };
    bzero(gBwMsg, sizeof(gBwMsg));
    const volatile uint8_t *aux[3] = {};
    unsigned auxLen[3] = {};
    uint32_t unit[3] = {}, width[3] = {}, vcd[3] = {};
    for (unsigned j = 0; j < 3; ++j) {
        gBwMsg[24 + j] = cmdDbFind(kBcms[j].name, &aux[j], &auxLen[j]);
        if (!gBwMsg[24 + j] || !aux[j] || auxLen[j] < 8) {
            IOLog("OPD2515-GPU: cmd-db missing BCM %s\n", kBcms[j].name);
            return false;
        }
        uint8_t raw[8] = {};
        cmdDbCopy(raw, aux[j], 8);
        unit[j] = raw[0] | (static_cast<uint32_t>(raw[1]) << 8) |
                  (static_cast<uint32_t>(raw[2]) << 16) | (static_cast<uint32_t>(raw[3]) << 24);
        width[j] = raw[4] | (static_cast<uint32_t>(raw[5]) << 8);
        vcd[j] = raw[6];
        if (!kBcms[j].fixed && unit[j] == 0) return false;
    }
    const volatile uint8_t *cn0Aux = nullptr;
    unsigned cn0Len = 0;
    gBwMsg[6] = cmdDbFind("CN0", &cn0Aux, &cn0Len);
    if (!gBwMsg[6]) {
        IOLog("OPD2515-GPU: cmd-db missing BCM CN0\n");
        return false;
    }
    gBwMsg[1] = gNumBw;
    gBwMsg[2] = 1;
    gBwMsg[3] = 3;
    for (unsigned i = 0; i < gNumBw; ++i) {
        uint32_t *d = &gBwMsg[32 + 8 * i];
        for (unsigned j = 0; j < 3; ++j) {
            const bool commit = (j == 2) || (vcd[j] != vcd[j + 1]);
            if (gBwKbps[i] == 0) {
                d[j] = bcmCmd(commit, false, 0, 0);
            } else if (kBcms[j].fixed) {
                d[j] = bcmCmd(commit, true, 0, gBwKbps[i] >= kBcms[j].perfmodeKbps ? kBcms[j].perfmode : 0);
            } else {
                const uint64_t peak = static_cast<uint64_t>(gBwKbps[i]) * width[j] / kBcms[j].buswidth * 1000ULL / unit[j];
                const uint32_t vote = static_cast<uint32_t>(peak < 1 ? 1 : (peak > 0x3fff ? 0x3fff : peak));
                d[j] = bcmCmd(commit, true, vote, vote);
            }
        }
    }
    for (unsigned j = 0; j < 3; ++j) {
        if (gBwMsg[32 + j] & bcmCmd(true, false, 0, 0)) gBwMsg[5] |= (1u << j);
    }
    gBwMsg[12] = bcmCmd(true, false, 0, 0);  // cnoc off
    gBwMsg[18] = bcmCmd(true, true, 0, 1);   // cnoc on
    gBwMsg[4] = 1;

    IOLog("OPD2515-GPU: HFI tables ready: %u GPU OPPs (%u..%u MHz), %u GMU OPPs, %u BW lvls | SH0@0x%x MC0@0x%x ACV@0x%x CN0@0x%x\n",
          gNumGpu, gGpuMhz[1], gGpuMhz[gNumGpu - 1], gNumGmu, gNumBw,
          gBwMsg[24], gBwMsg[25], gBwMsg[26], gBwMsg[6]);
    return true;
}

}  // namespace baldur_gpu_impl
