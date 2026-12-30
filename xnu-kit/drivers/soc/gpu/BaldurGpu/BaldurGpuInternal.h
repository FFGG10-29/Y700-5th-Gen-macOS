// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal shared declarations for BaldurGpu (SM8850 Adreno 840v2 / Gen 8.2 GMU + 3D Bring-up).
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>

#include "BaldurGen8Regs.h"
#include "BaldurPowerProto.h"
#include "BaldurGpuDiag.h"
#include "BaldurRecoveryGuard.h"
#include "BaldurGpuIdlePolicy.h"

extern "C" {
vm_offset_t baldur_io_map(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
void baldur_io_unmap(vm_offset_t addr, vm_size_t sz);
boolean_t ml_set_interrupts_enabled(boolean_t enable);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
void opd2515_gpu_probe(void);
bool opd2515_agx_publish(const char *why);
void opd2515_agx_withdraw(const char *why);
int  opd2515_dump_ws_crash(int force);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
int  opd2515_qmp_send(const char *msg);
uint8_t opd2515_thermal_get_pressure(void);
void    opd2515_thermal_get_gpu_policy(uint8_t *outPressure, int32_t *outPassiveDeciC,
                                       int32_t *outCoolDeciC, const uint32_t **outCapTable);
uint32_t opd2515_thermal_get_profile_gen(void);
int32_t opd2515_thermal_get_gpu_deci(void);
int opd2515_buttons_is_screen_off(void);
void baldur_memory_follow_displays(uint32_t memoryBus, uint32_t cacheBus);     // BaldurMemoryRequest.cpp
extern volatile uint64_t opd2515_ui_swap_abs;
extern volatile uint64_t opd2515_ui_fast_swap_abs;
extern volatile uint32_t opd2515_ui_swap_boost;
extern volatile uint64_t opd2515_ui_touch_abs;
extern volatile uint64_t opd2515_ui_hid_abs;

bool     opd2515_gpu_agx_up(void);
int      opd2515_gpu_space_create(uint32_t *space);
void     opd2515_gpu_space_destroy(uint32_t space);
int      opd2515_gpu_agx_map(uint32_t id, uint64_t va, const uint64_t *pa, uint32_t pages, bool read_only);
int      opd2515_gpu_agx_map_cc(uint32_t id, uint64_t va, const uint64_t *pa, uint32_t pages, bool read_only, bool cached);
uint32_t opd2515_gpu_agx_cc(void);
int      opd2515_gpu_unmap(uint32_t space, uint64_t gpuva, uint64_t size);
int      opd2515_gpu_agx_submit(uint32_t id, const uint64_t *ib, const uint32_t *dwords, uint32_t n, uint32_t *fence);
bool     opd2515_gpu_agx_done(uint32_t fence);
int      opd2515_gpu_wait(uint32_t fence, uint32_t ms);
uint64_t opd2515_gpu_agx_ticks(void);
void     opd2515_gpu_agx_facts(uint32_t *chip, uint32_t *gmem_bytes, uint64_t *gmem_base,
                               uint64_t *trap, uint64_t *va_start, uint64_t *va_size);
void     opd2515_gpu_agx_status(uint32_t *lost, uint32_t *back, uint32_t *issued, uint32_t *retired);
void     opd2515_gpu_agx_stat(void *line);
void     opd2515_gpu_register_display_wake(void (*cb)(void *ctx), void *ctx);
void     opd2515_gpu_arm_display_watch(uint32_t r0Target, uint32_t r1Target, uint32_t globalTarget, bool useSurface);
void     opd2515_gpu_disarm_display_watch(void);
void     opd2515_agx_usbcon_dump(void);
void     opd2515_agx_set_rt_nc(uint32_t on);
uint32_t opd2515_agx_get_rt_nc(void);
int      gpuAgxMapAttr(uint32_t id, uint64_t va, const uint64_t *pa, uint32_t pages, bool read_only, uint64_t pteAttr);

// Weak hidden empty defaults overridden by SHA-pinned Opd2515GpuFirmware.o when inputs/gpu-firmware/ is present.
// visibility("hidden") ensures zero chained-fixup imports in arm64e.kernel prelink.
extern const uint8_t opd2515_gmu_fw_image[];
extern const uint64_t opd2515_gmu_fw_size;
extern const uint8_t opd2515_sqe_fw_image[];
extern const uint64_t opd2515_sqe_fw_size;
extern const uint8_t opd2515_zap_fw_image[];
extern const uint64_t opd2515_zap_fw_size;
}

#ifndef VM_WIMG_IO
#define VM_WIMG_IO 0x2
#endif
#ifndef VM_WIMG_WCOMB
#define VM_WIMG_WCOMB 0x6
#endif

namespace baldur_gpu_impl {

// ---- Physical blocks (verified from capture/live.dts) ----
constexpr uint64_t kGccPhys    = 0x00100000ULL;
constexpr size_t   kGccSize    = 0x80000UL;
constexpr uint64_t kGpuPhys    = 0x03d00000ULL;
constexpr size_t   kGpuSize    = 0xa0000UL;
constexpr uint64_t kRsccOff    = 0x50000UL;
constexpr uint64_t kGxGdscrOff = 0x68024UL;
constexpr uint64_t kGpuccOff   = 0x90000UL;
constexpr uint64_t kCxMiscOff  = 0x9e000UL;
constexpr uint64_t kSmmuPhys   = 0x03da0000ULL;
constexpr size_t   kSmmuSize   = 0x40000UL;
constexpr uint64_t kCmdDbPhys  = 0x81c60000ULL;
constexpr size_t   kCmdDbSize  = 0x20000UL;
// Alor (SM8845P) LLCC v6 MMIO (verified from capture/live.dts:7207-7233 & llcc-qcom.ko)
constexpr uint64_t kLlcc0Phys        = 0x31800000ULL;
constexpr uint64_t kLlccBcastOrPhys  = 0x34800000ULL;
constexpr uint64_t kLlccBcastAndPhys = 0x34c00000ULL;
constexpr size_t   kLlccMapSize      = 0x70000UL;

// GCC offsets (SM8850/SM8845 Canoe/Alor)
constexpr uint32_t kGccGpll0Vote        = 0x52000;
constexpr uint32_t kGccVoteGpll0Div     = 1u << 16;
constexpr uint32_t kGccGpuCfgAhbCbcr    = 0x71004;
constexpr uint32_t kGccGpuGemnocGfxCbcr = 0x71010;

// GPUCC offsets (qcom,alor-gpucc / gpucc_canoe, Taycan EKO_T PLL0)
constexpr uint32_t kPll0           = 0x0000;
constexpr uint32_t kPllMode        = 0x00;
constexpr uint32_t kPllOpmode      = 0x04;
constexpr uint32_t kPllState       = 0x08;
constexpr uint32_t kPllStatus      = 0x0c;
constexpr uint32_t kPllL           = 0x10;
constexpr uint32_t kPllAlpha       = 0x14;
constexpr uint32_t kPllUserCtl     = 0x18;
constexpr uint32_t kPllUserCtlU    = 0x1c;
constexpr uint32_t kPllConfigCtl   = 0x20;
constexpr uint32_t kPllConfigCtlU  = 0x24;
constexpr uint32_t kPllConfigCtlU1 = 0x28;
constexpr uint32_t kPllTestCtl     = 0x2c;
constexpr uint32_t kPllTestCtlU    = 0x30;
constexpr uint32_t kPllOutCtrl     = 1u << 0;
constexpr uint32_t kPllResetN      = 1u << 2;
constexpr uint32_t kPllLockDet     = 1u << 31;
constexpr uint32_t kPllRun         = 1u;
constexpr uint32_t kPllStandby     = 0u;
constexpr uint32_t kPllOutMask     = 7u;
constexpr uint32_t kPllVoteRun     = 1u << 25;

constexpr uint32_t kGmuRcgr        = 0x9318;
constexpr uint32_t kHubRcgr        = 0x93f0;
constexpr uint32_t kHubDiv         = 0x9430;
constexpr uint32_t kRcgUpdate      = 1u << 0;
constexpr uint32_t kRcgRootEn      = 1u << 1;
constexpr uint32_t kRcgCfgMask     = 0x71fu | (3u << 12) | (1u << 20);
constexpr uint32_t kRcgCfgGmu475   = (2u << 8) | 1u | (1u << 20);  // PLL0 even (475 MHz), div 1, hw_clk_ctrl
constexpr uint32_t kRcgCfgHub150   = (6u << 8) | 3u | (1u << 20);  // GPLL0_DIV (300 MHz), div 2 = 150 MHz, hw_clk_ctrl

constexpr uint32_t kCbcrSmmuVote   = 0x7000;
constexpr uint32_t kCbcrRsccXoAon  = 0x9004;
constexpr uint32_t kCbcrCxoAon     = 0x9008;
constexpr uint32_t kCbcrGxGmu      = 0x9060;
constexpr uint32_t kCxGdscr        = 0x9080;
constexpr uint32_t kCxGdsHwCtrl    = 0x9094;
constexpr uint32_t kCbcrAhb        = 0x90bc;
constexpr uint32_t kCbcrCxGmu      = 0x90d4;
constexpr uint32_t kCbcrCxo        = 0x90e4;
constexpr uint32_t kCbcrHubCxInt   = 0x90e8;
constexpr uint32_t kCbcrMemnocGfx  = 0x90ec;
constexpr uint32_t kCbcrRsccHubAon = 0x93e8;
constexpr uint32_t kCbcrHubAon     = 0x93ec;

constexpr uint32_t kCbcrEnable       = 1u << 0;
constexpr uint32_t kCbcrOff          = 1u << 31;
constexpr uint32_t kGdscSwCollapse   = 1u << 0;
constexpr uint32_t kGdscRetainFf     = 1u << 11;
constexpr uint32_t kGdscWaitMask     = (0xfu << 20) | (0xfu << 16) | (0xfu << 12);
constexpr uint32_t kGdscWaitCx       = (2u << 20) | (2u << 16) | (8u << 12);
constexpr uint32_t kGdscPowerOn      = 1u << 31;
constexpr uint32_t kGdscDownComplete = 1u << 15;

// Adreno 829 (gen80900, SM8845P Alor) constants verified from msm_kgsl.ko & Mesa freedreno_devices.py
constexpr uint32_t kGmuChipId        = 0x08020100u;  // adreno_gpu_core_gen8_2_1.core_rev (0x80201) << 8
constexpr uint32_t kDtChipId         = 0x44050a01u;  // Adreno 840v2 base chip_id (3 slices -> 0x44050a31)
constexpr uint32_t kGmuStream        = 5u;
constexpr uint32_t kOobGpuSet        = 1u << 30;
constexpr uint32_t kOobGpuAck        = 1u << 31;
constexpr uint32_t kOobGpuClear      = 1u << 31;
constexpr uint32_t kRsccAsleepA8xx   = 1u << 30;
constexpr uint32_t kCxBusyGpu        = 1u << 23;
constexpr uint32_t kCxBusyCxGxCpu    = 1u << 30;

// GMU memory layout (a8xx)
constexpr uint32_t kItcmBase         = 0x00000000u;
constexpr uint32_t kDtcmBase         = 0x10004000u;
constexpr uint32_t kTcmSize          = 0x4000u;
constexpr uint32_t kFwBlockTypeData  = 0xefbeaddeu;

constexpr uint32_t kIcacheIova       = 0x00004000u;
constexpr uint32_t kIcacheSize       = 0x01000000u - 0x00004000u;  // 16 MiB - 16 KiB
constexpr uint32_t kDummyIova        = 0x60000000u;
constexpr uint32_t kDummySize        = 0x4000u;
constexpr uint32_t kLogIova          = 0x60004000u;
constexpr uint32_t kLogSize          = 0x4000u;
constexpr uint32_t kHfiIova          = 0x60008000u;
constexpr uint32_t kHfiSize          = 0x4000u;
constexpr uint32_t kDebugIova        = 0x60400000u;
constexpr uint32_t kDebugSize        = 0x7000u;

// GPU SMMU (MMU-500 @ 0x03da0000) registers
constexpr uint32_t kSmmuScr0        = 0x000;
constexpr uint32_t kSmmuIdr0        = 0x020;
constexpr uint32_t kSmmuIdr1        = 0x024;
constexpr uint32_t kSmmuIdr2        = 0x028;
constexpr uint32_t kSmmuSgfsr       = 0x048;
constexpr uint32_t kSmmuTlbiAllNsnh = 0x068;
constexpr uint32_t kSmmuTlbiAllH    = 0x06c;
constexpr uint32_t kSmmuStlbgsync   = 0x070;
constexpr uint32_t kSmmuStlbgstatus = 0x074;
constexpr uint32_t kSmmuScr0ClientPd = 1u << 0;
constexpr uint32_t kSmrValid        = 1u << 31;
constexpr uint32_t kS2crFault       = 2u << 16;

constexpr uint32_t kCbSctlr         = 0x00;
constexpr uint32_t kCbActlr         = 0x04;
constexpr uint32_t kActlrAdrenoGmu  = 0x303u;  // PREFETCH_DEEP | CPRE | CMTLB
constexpr uint32_t kActlrAdrenoStock = 0x32bu; // capture/live.dts:872 GFX +15 deep PF (bits 3 & 5)
constexpr unsigned kGpuProbeFlagAcd     = 0x10u; // boot-arg gpuprobe bit 4: enable HFI_FEATURE_ACD + AOP QMP
constexpr unsigned kGpuProbeFlagActlr   = 0x20u; // boot-arg gpuprobe bit 5: program CB_ACTLR = 0x32b
constexpr unsigned kGpuProbeFlagLlcc    = 0x40u; // boot-arg gpuprobe bit 6: enable Alor GPU (SCID 9) + HTW (SCID 11) LLCC
constexpr unsigned kGpuProbeFlagCpuLlcc = 0x80u; // boot-arg gpuprobe bit 7: enable Alor CPUSS (SCID 1, 4.5 MiB) LLCC (Wave 4 T4.1)

constexpr uint32_t kCbTcr2          = 0x10;
constexpr uint32_t kCbTtbr0         = 0x20;
constexpr uint32_t kCbTtbr1         = 0x28;
constexpr uint32_t kCbTcr           = 0x30;
constexpr uint32_t kCbMair0         = 0x38;
constexpr uint32_t kCbMair1         = 0x3c;
constexpr uint32_t kCbFsr           = 0x58;
constexpr uint32_t kCbFar           = 0x60;
constexpr uint32_t kCbFsynr0        = 0x68;
constexpr uint32_t kCbTlbiasid      = 0x610;
constexpr uint32_t kCbTlbsync       = 0x7f0;
constexpr uint32_t kCbTlbstatus     = 0x7f4;

constexpr uint32_t kCbarS1          = (1u << 16) | (3u << 8) | (0xfu << 12);
constexpr uint32_t kTcr39           = 25u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);
constexpr uint32_t kTcr2_36         = 1u | (1u << 4) | (7u << 15);
constexpr uint32_t kMair0Nc         = 0xf404ff44u;
constexpr uint32_t kSctlrOn         = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12);
constexpr uint32_t kFsrAll          = 0xc00001feu;

constexpr uint64_t kPteValid        = 3ULL;
constexpr uint64_t kPteUnprivileged = 1ULL << 6;
constexpr uint64_t kPteReadOnly     = 1ULL << 7;
constexpr uint64_t kPteShared       = 2ULL << 8;
constexpr uint64_t kPteAccessed     = 1ULL << 10;
constexpr uint64_t kPteNotGlobal    = 1ULL << 11;
constexpr uint64_t kPteGmu          = kPteShared | kPteAccessed | kPteNotGlobal;
constexpr uint64_t kPteCore         = kPteGmu | kPteUnprivileged;
constexpr uint64_t kPteCoreWb       = (1ULL << 2) | (3ULL << 8) | kPteAccessed | kPteNotGlobal | kPteUnprivileged;
constexpr uint64_t kPteAddrMask     = 0x0000fffffffff000ULL;
constexpr uint64_t kPhysMask36      = 0x0000000ffffff000ULL;  // 36-bit IPA, 4 KiB aligned
constexpr uint64_t kWindowBase      = 0x100000000ULL;         // 4 GiB .. 8 GiB per-process GPU VA window
constexpr uint64_t kWindowSize      = 0x100000000ULL;
constexpr uint32_t kGmemBytesA829   = 18u * 1024u * 1024u;    // Adreno 840v2 (gen80200): 18 MiB GMEM

constexpr uint32_t kRingIova        = 0x02000000u;
constexpr uint32_t kRingSize        = 0x8000u;    // 32 KiB: CP_RB_CNTL BUFSZ=12, BLKSZ=2
constexpr uint32_t kRingWords       = kRingSize / 4u;
constexpr uint32_t kSqeIova         = 0x02100000u;
constexpr uint32_t kSqeSize         = 0x20000u;   // gen80900_sqe.fw = 122,452 B
constexpr uint32_t kScratchIova     = 0x02200000u;
constexpr uint32_t kScratchSize     = 0x4000u;
constexpr uint32_t kPwrupIova       = 0x02300000u;
constexpr uint32_t kPwrupSize       = 0x4000u;
constexpr uint32_t kIbIova          = 0x02400000u;
constexpr uint32_t kIbSize          = 0x4000u;

constexpr unsigned kTableBytes      = 4096u;
constexpr unsigned kTablesPerGroup  = 4u;
constexpr unsigned kTablesMax       = 32u;

constexpr unsigned kSurveyRegCount  = 52u;
constexpr unsigned kSmmuMaxSmrs     = 128u;
constexpr unsigned kSmmuMaxCbs      = 128u;

constexpr unsigned kGxMax           = 32u;
constexpr unsigned kCxMax           = 6u;
constexpr unsigned kBwMax           = 16u;
constexpr unsigned kBwWords         = 160u;

constexpr unsigned kHfiQueues       = 3u;
constexpr unsigned kHfiQueueWords   = 1024u;

// ---- Shared types ----
struct SurveyReg {
    const char *name;
    uint8_t where;   // 0=GCC, 1=GPUCC, 2=GPU dword, 3=RSCC dword, 4=CX_MISC dword
    uint32_t off;
};

struct Snapshot {
    bool valid[kSurveyRegCount];
    uint32_t value[kSurveyRegCount];
    bool cx, gmu, smmu;
    uint32_t scr0, idr0, idr1, idr2, gfsr, nsmr, ncb;
    uint32_t smr[kSmmuMaxSmrs], s2cr[kSmmuMaxSmrs], cbSctlr[kSmmuMaxCbs], cbar[kSmmuMaxCbs];
};

struct CmdDbSlave {
    uint16_t id, header_offset, data_offset, count, version, reserved[3];
};

struct CmdDbEntry {
    char id[8];
    uint32_t priority[2];
    uint32_t address;
    uint16_t length, offset;
};

struct ArcRail {
    const char *name;
    uint32_t address;
    uint16_t level[32];
    unsigned count;
};

struct GmuOpp { uint32_t mhz, level; };

struct FwBlock { uint32_t addr, size, type, value; };

struct GmuBlock {
    const char *name;
    uint32_t iova, size;
    bool contiguous;
    uint64_t attr;
    IOBufferMemoryDescriptor *desc;
    vm_offset_t va;
    uint64_t pa0;
};

struct PowerTook {
    bool gdscWaits, cx, gpll0Div, gemnoc, pllConfigured, pllEnabled, gmuRcg, hubRcg;
    bool ahb, cxGmu, cxo, hubCxInt, smmuVote;
    uint32_t gdscr, gmuCfg, hubCfg;
    uint32_t pll[13];
};

struct HfiQueueHeader {
    uint32_t status, iova, type, size, msg_size, dropped, rx_watermark, tx_watermark,
             rx_request, tx_request, read_index, write_index;
};

struct HfiTableHeader {
    uint32_t version, size, qhdr0_offset, qhdr_size, num_queues, active_queues;
};

// ---- Shared globals (defined in BaldurGpuPlatform.cpp) ----
extern volatile uint32_t gGpuActlrTarget;
extern volatile uint32_t gGpuLlccReq;
extern volatile uint32_t gGpuLlccOn;
extern volatile uint32_t gGpuHtwLlccOn;
extern volatile uint32_t gCpuLlccReq;
extern volatile uint32_t gCpuLlccOn;
extern volatile uint32_t gLlccActBusy;

extern vm_offset_t gGcc, gGpu, gSmmu, gCmdDbVa;
extern vm_offset_t gLlcc0, gLlccOr, gLlccAnd;
extern const volatile uint8_t *gCmdDb;
extern uint32_t gWriteCount;
extern bool gWlogQuiet;
extern uint32_t gSmmuPgSize, gSmmuNumPage;
extern IOLock *gScmLock;

extern Snapshot gFound, gAfter;

extern uint32_t gGpuMhz[kGxMax], gGpuLevel[kGxMax], gGpuKbps[kGxMax], gGpuAcd[kGxMax];
extern uint32_t gGxVotes[kGxMax], gDepVotes[kGxMax], gCxVotes[kCxMax], gBwKbps[kBwMax];
extern unsigned gNumGpu, gNumGmu, gNumBw;
extern uint32_t gSpeedBin, gBinIdx;
extern uint32_t gUiFloorOpp;
extern volatile uint32_t gCurGpuOpp, gCurGpuMhz, gCurGpuBwKbps;
extern volatile bool gApiUp;
extern baldur_gpu_recovery::RecoveryGuard gRecovery;
extern int gWaiterDrainEvent;
extern volatile uint32_t gLastFence;
extern uint32_t gFixedGpuOpp;
extern IOLock *gHfiLock;
extern bool gHfiQuiet;
extern volatile uint32_t gGpuDcvsWant;
extern volatile uint32_t gGpuDcvsOn;
extern int gGpuDcvsEvt;
extern volatile uint32_t gGpuBusyPct;
extern volatile uint64_t gGpuTotalBusyNs;
extern opd2515_power::GpuDcvsState gDcvs;
extern uint32_t gDcvsSaved[3];
extern uint64_t gDcvsLastBusyTicks;
extern uint64_t gDcvsLastAbs;
extern uint32_t gDcvsLastFence;
extern uint32_t gDcvsThermCnt;
extern uint32_t gDcvsProfileGen;
extern volatile uint32_t gGpuBwDcvsOn;
extern volatile uint32_t gGpuBwGxFloorOpp;
extern volatile uint32_t gCurGpuBwIdx;
extern volatile uint32_t gLastGpuVotedAb;
extern opd2515_power::GpuBwDcvsState gBwDcvs;
extern uint32_t gGbifSaved[3];
extern uint32_t gGbifLast[6];
extern uint32_t gPerfMsg[5 + 3 * kGxMax + 2 + 2 * kCxMax];
extern unsigned gPerfWords;
extern uint32_t gBwMsg[kBwWords];

// ---- Shared globals (defined in BaldurGpuSmmuPower.cpp) ----
extern uint32_t gFwVersion;
extern GmuBlock gIcache, gDummy, gGmuLog, gHfiMem, gGmuDebug;
extern GmuBlock gCoreRing, gCoreSqe, gCoreScratch, gCorePwrup, gCoreIb;
extern uint64_t *gTables[kTablesMax];
extern uint64_t gTablePa[kTablesMax];
extern unsigned gNumTables;
extern int gCtxCb, gCtxSmr;
extern PowerTook gTook;

// ---- Shared globals (defined in BaldurGpuHfi.cpp) ----
extern volatile uint8_t *gHfi;
extern bool gGmuStarted, gOobSet;
extern uint32_t gHfiSeq;
extern uint32_t gChipId;
extern bool gIfpcArmed;
extern volatile uint32_t gGpuMinbwWant;
extern volatile uint32_t gGpuMinbwActive;
extern volatile uint32_t gGpuIfpcWant;
extern volatile uint32_t gGpuIfpcOn;
extern volatile uint32_t gGpuIfpcFast;
extern volatile uint32_t gIfpcCollapses;
extern volatile uint32_t gIfpcWakeups;
extern volatile uint32_t gIfpcFastWakeups;
extern volatile uint32_t gIfpcFenceRetries;
extern volatile uint32_t gIfpcFenceFallback;
extern volatile uint64_t gIfpcSamples;
extern volatile uint64_t gIfpcOffSamples;
extern volatile uint32_t gIfpcPct;
extern volatile uint32_t gIfpcCumPct;
extern uint64_t gIfpcWinBits;
extern uint32_t gIfpcWinCount;
extern uint32_t gIfpcWinIdx;
extern volatile uint32_t gIfpcSavedOpp;
extern uint64_t gIfpcIdleSinceNs;
extern uint32_t gIfpcLastFence;
extern volatile uint32_t gGpuPmSuspended;
extern volatile uint32_t gGpuPmSuspends;
extern volatile uint32_t gGpuPmResumes;
extern volatile uint32_t gGpuIdleUtilPct;
extern volatile uint32_t gGpuDcvsWakeLow;
extern volatile uint32_t gGpuIdleBackoff;
extern volatile uint32_t gGpuSubmitUche;
extern volatile uint32_t gGpuWorkerSlow;
extern volatile uint64_t gGpuSlowSleeps;
extern volatile uint32_t gGpuAbqOn;
extern volatile uint32_t gGpuAcdReq;
extern volatile uint32_t gGpuAcdQmpOk;
extern volatile uint32_t gGpuAcdArmed;
extern volatile uint32_t gGpuAcdSetValOk;
extern volatile uint32_t gGpuAcdAck2;
extern volatile uint32_t gGpuAcdAck3;

// ---- Inline MMIO / offset helpers ----
inline vm_offset_t gpuccVa(uint32_t off) { return gGpu + kGpuccOff + off; }
inline uint32_t smmuSmr(uint32_t n)   { return 0x800u + 4u * n; }
inline uint32_t smmuS2cr(uint32_t n)  { return 0xc00u + 4u * n; }
inline uint32_t smmuCbar(uint32_t n)  { return gSmmuPgSize + 4u * n; }
inline uint32_t smmuCba2r(uint32_t n) { return gSmmuPgSize + 0x800u + 4u * n; }
inline uint32_t smmuCb(uint32_t n)    { return (gSmmuNumPage + n) * gSmmuPgSize; }

uint32_t rd32(vm_offset_t addr);
void wr32(vm_offset_t addr, uint32_t v);

inline void settle() {
    __asm__ volatile("dsb sy" ::: "memory");
}

void toMemory(vm_offset_t start, vm_size_t size);
void wlog(vm_offset_t va, uint64_t pa, const char *name, uint32_t v);

inline void wlogG64(uint32_t reg, const char *name, uint64_t v) {
    wlog(gGpu + 4UL * reg, kGpuPhys + 4UL * reg, name, static_cast<uint32_t>(v));
    wlog(gGpu + 4UL * (reg + 1u), kGpuPhys + 4UL * (reg + 1u), name, static_cast<uint32_t>(v >> 32));
}

inline uint32_t rdCc(uint32_t off)   { return rd32(gpuccVa(off)); }
inline uint32_t rdG(uint32_t reg)    { return rd32(gGpu + 4UL * reg); }
inline uint32_t rdRscc(uint32_t reg) { return rd32(gGpu + kRsccOff + 4UL * reg); }
inline uint32_t rdCxm(uint32_t reg)  { return rd32(gGpu + kCxMiscOff + 4UL * reg); }

#define W_GCC(off, name, v)  wlog(gGcc + (off), kGccPhys + (off), name, (v))
#define W_CC(off, name, v)   wlog(gpuccVa(off), kGpuPhys + kGpuccOff + (off), name, (v))
#define W_G(reg, v)          wlog(gGpu + 4UL * (reg), kGpuPhys + 4UL * (reg), #reg, (v))
#define W_SMMU(off, name, v) wlog(gSmmu + (off), kSmmuPhys + (off), name, (v))

bool waitBits(vm_offset_t addr, uint32_t mask, uint32_t want, uint32_t us);

inline bool cxOn() { return (rdCc(kCxGdsHwCtrl) & kGdscPowerOn) != 0; }
inline bool clkRuns(uint32_t cbcr) { return (rdCc(cbcr) & kCbcrOff) == 0; }
inline bool gmuReadable() { return cxOn() && clkRuns(kCbcrAhb) && clkRuns(kCbcrCxGmu) && clkRuns(kCbcrHubCxInt); }
inline bool smmuReadable() { return cxOn() && clkRuns(kCbcrSmmuVote); }

inline uint32_t bcmCmd(bool commit, bool valid, uint32_t x, uint32_t y) {
    return (static_cast<uint32_t>(commit) << 30) | (static_cast<uint32_t>(valid) << 29) |
           ((x & 0x3fffu) << 14) | (y & 0x3fffu);
}

// ---- Cross-TU functions (BaldurGpuPlatform.cpp) ----
void smmuGeometry(uint32_t idr1);
void takeSnapshot(Snapshot &s, bool quiet);
uint32_t compareSnapshots(const Snapshot &a, const Snapshot &b);
void cmdDbCopy(void *dst, const volatile uint8_t *src, size_t n);
uint32_t cmdDbFind(const char *name, const volatile uint8_t **aux, unsigned *auxLen);
bool arcRead(ArcRail &a, bool quiet);
int arcIndex(const ArcRail &a, uint32_t lvl, bool clamp);
bool buildHfiTables();

// ---- Cross-TU functions (BaldurGpuSmmuPower.cpp) ----
bool fwCheck();
int tableNew();
int tableOf(uint64_t entry);
bool mapPage(uint64_t iova, uint64_t pa, uint64_t attr);
void gmuMemoryFree();
bool gmuMemoryMake();
bool smmuTlbSyncGlobal();
bool smmuContextOn();
bool smmuFaulted(const char *when);
void smmuContextOff();
int32_t scmCall(uint64_t fn, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t *answer);
bool powerUp();
void powerBack();

// ---- Cross-TU functions (BaldurGpuHfi.cpp) ----
volatile HfiQueueHeader *hfiQ(unsigned n);
volatile uint32_t *hfiData(unsigned n);
bool hfiInit();
void hfiStop();
void gmuLogTail();
bool hfiReceive(unsigned q, uint32_t seq, uint32_t *error, uint32_t *outM2 = nullptr, uint32_t *outM3 = nullptr);
bool hfiSend(const char *what, uint32_t id, uint32_t *msg, uint32_t words, uint32_t *outM2 = nullptr, uint32_t *outM3 = nullptr);
bool sendAopAcdQmp(bool enable);
bool sendHfiAcdInit();
bool gpuIsUiActive(uint64_t nowAbs);
uint32_t gpuDefaultBwIdxForOpp(uint32_t opp);
bool gpuVoteOppBw(uint32_t opp, uint32_t bwIdx, uint32_t measuredAbMbps, bool quiet, bool minBw = false);
bool gpuVoteOpp(uint32_t opp, bool quiet, bool minBw = false);
void gpuGbifReadCounters(uint32_t out[6]);
uint64_t gpuReadBusyTicks();
void gpuDcvsEnable();
void gpuDcvsDisable(const char *why);
void gpuDcvsTick();
bool gmuUp(uint32_t speed);
void rpmhStop();
void gmuForceOff();
bool gmuShutdownClean();
void gxCheck();

}  // namespace baldur_gpu_impl
