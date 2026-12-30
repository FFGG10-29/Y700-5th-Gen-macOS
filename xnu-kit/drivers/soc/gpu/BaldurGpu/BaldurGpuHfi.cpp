// SPDX-License-Identifier: BSD-2-Clause-Patent
// BaldurGpu HFI transport, ACD/DCVS/BW-DCVS control, and GMU lifecycle (up, clean slumber, force-off, GX check).
#include "BaldurGpuInternal.h"

using namespace opd2515_gen8;

namespace baldur_gpu_impl {

// ---- HFI & GMU lifecycle ----
volatile uint8_t *gHfi = nullptr;
bool gGmuStarted = false, gOobSet = false;
uint32_t gHfiSeq = 0;
uint32_t gChipId = 0;

volatile HfiQueueHeader *hfiQ(unsigned n) {
    return reinterpret_cast<volatile HfiQueueHeader *>(gHfi + sizeof(HfiTableHeader)) + n;
}

volatile uint32_t *hfiData(unsigned n) {
    return reinterpret_cast<volatile uint32_t *>(gHfi + 4096u * (n + 1u));
}

bool hfiInit() {
    if (!gHfi) {
        gHfi = reinterpret_cast<volatile uint8_t *>(baldur_io_map(gHfiMem.pa0, kHfiSize, VM_WIMG_WCOMB));
        if (!gHfi) {
            IOLog("OPD2515-GPU: baldur_io_map(HFI) failed\n");
            return false;
        }
    }
    toMemory(gHfiMem.va, kHfiSize);
    volatile HfiTableHeader *t = reinterpret_cast<volatile HfiTableHeader *>(gHfi);
    t->version = 0;
    t->size = sizeof(HfiTableHeader) + kHfiQueues * sizeof(HfiQueueHeader);
    t->qhdr0_offset = sizeof(HfiTableHeader) / 4;
    t->qhdr_size = sizeof(HfiQueueHeader) / 4;
    t->num_queues = kHfiQueues;
    t->active_queues = kHfiQueues;
    for (unsigned i = 0; i < kHfiQueues; ++i) {
        volatile HfiQueueHeader *h = hfiQ(i);
        h->iova = kHfiIova + 4096u * (i + 1u);
        h->type = (10u << 8) | i;
        h->status = 1;
        h->size = kHfiQueueWords;
        h->msg_size = 0;
        h->dropped = 0;
        h->rx_watermark = 1;
        h->tx_watermark = 1;
        h->rx_request = 1;
        h->tx_request = 0;
        h->read_index = 0;
        h->write_index = 0;
    }
    settle();
    return true;
}

void hfiStop() {
    for (unsigned i = 0; gHfi && i < kHfiQueues; ++i) {
        if (hfiQ(i)->read_index != hfiQ(i)->write_index) {
            IOLog("OPD2515-GPU: HFI q%u non-empty on stop\n", i);
        }
        hfiQ(i)->read_index = 0;
        hfiQ(i)->write_index = 0;
    }
}

void gmuLogTail() {
    const volatile uint32_t *log = reinterpret_cast<const volatile uint32_t *>(gGmuLog.va);
    const uint32_t next = rdG(GMU_GENERAL_9) & 0xffffu;
    toMemory(gGmuLog.va, kLogSize);
    IOLog("OPD2515-GPU: GMU diag: init=0x%x hfi=0x%x g2h=0x%x ao=0x%x pwr=0x%x rpmh=0x%x busy=0x%x rscc=0x%x log_at=%u\n",
          rdG(GMU_CM3_FW_INIT_RESULT), rdG(GMU_HFI_CTRL_STATUS), rdG(GMU_GMU2HOST_INTR_INFO),
          rdG(GMU_AO_HOST_INTERRUPT_STATUS), rdG(GMU_PWR_CLK_STATUS), rdG(GPU_GMU_CX_GMU_RPMH_POWER_STATE),
          rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS), rdRscc(GPU_RSCC_RSC_STATUS0_DRV0), next);
    for (uint32_t i = next > 12 ? next - 12 : 0; i < next && i + 2 <= kLogSize / 16u; i += 2) {
        IOLog("OPD2515-GPU:   gmulog %x %x %x %x | %x %x %x %x\n",
              log[4 * i], log[4 * i + 1], log[4 * i + 2], log[4 * i + 3],
              log[4 * i + 4], log[4 * i + 5], log[4 * i + 6], log[4 * i + 7]);
    }
    (void)smmuFaulted("GMU diag");
}

bool hfiReceive(unsigned q, uint32_t seq, uint32_t *error, uint32_t *outM2, uint32_t *outM3) {
    volatile HfiQueueHeader *h = hfiQ(q);
    volatile uint32_t *data = hfiData(q);
    bool answered = false;
    while (h->read_index != h->write_index) {
        uint32_t m[8] = {};
        uint32_t at = h->read_index % kHfiQueueWords;
        const uint32_t words = (data[at] >> 8) & 0xffu;
        for (uint32_t i = 0; i < words; ++i) {
            if (i < 8) m[i] = data[at];
            at = (at + 1u) % kHfiQueueWords;
        }
        h->read_index = ((at + 3u) / 4u * 4u) % kHfiQueueWords;
        if (((m[0] >> 16) & 0xfu) == 1u && (m[0] & 0xffu) != 100u && ((m[1] >> 20) & 0xfffu) == seq) {
            *error = opd2515_power::hfiAckErrorCode(words, m[2], m[3]);
            if (outM2) *outM2 = m[2];
            if (outM3) *outM3 = m[3];
            answered = true;
        } else if ((m[0] & 0xffu) == 100u) {
            IOLog("OPD2515-GPU: HFI GMU ERROR: 0x%x 0x%x 0x%x 0x%x\n", m[1], m[2], m[3], m[4]);
        } else {
            IOLog("OPD2515-GPU: HFI q%u msg(%u w): 0x%x 0x%x 0x%x 0x%x\n", q, words, m[0], m[1], m[2], m[3]);
        }
        if (words == 0) break;
    }
    return answered;
}

bool hfiSend(const char *what, uint32_t id, uint32_t *msg, uint32_t words, uint32_t *outM2, uint32_t *outM3) {
    volatile HfiQueueHeader *h = hfiQ(0);
    volatile uint32_t *data = hfiData(0);
    uint32_t at = h->write_index % kHfiQueueWords;
    const uint32_t seq = (++gHfiSeq) % 0xfffu;
    uint32_t error = 0;
    bool answered = false;

    msg[0] = (seq << 20) | (words << 8) | id;
    if (!gHfiQuiet) {
        IOLog("OPD2515-GPU: HFI > %s (id=%u words=%u seq=%u)\n", what, id, words, seq);
    }
    const uint32_t padded = (words + 3u) / 4u * 4u;
    for (uint32_t i = 0; i < padded; ++i) {
        data[at] = (i < words) ? msg[i] : 0xfafafafau;
        at = (at + 1u) % kHfiQueueWords;
    }
    settle();
    h->write_index = at;
    settle();
    const bool prevQuiet = gWlogQuiet;
    if (gHfiQuiet) gWlogQuiet = true;
    W_G(GMU_HOST2GMU_INTR_SET, 1);

    for (int i = 0; i < 1050 && !answered; ++i) {
        if (i < 50 && gHfiQuiet) IODelay(20);
        else IOSleep(1);
        const bool irq = (rdG(GMU_GMU2HOST_INTR_INFO) & 1u) != 0u;
        if (irq) W_G(GMU_GMU2HOST_INTR_CLR, 1);
        if (irq || hfiQ(1)->read_index != hfiQ(1)->write_index) {
            answered = hfiReceive(1, seq, &error, outM2, outM3);
            if (answered) break;
        }
    }
    if (gHfiQuiet) gWlogQuiet = prevQuiet;
    (void)hfiReceive(2, ~0u, &error);
    if (!answered || error != 0) {
        IOLog("OPD2515-GPU: HFI < %s: %s (err=0x%x)\n", what, answered ? "REFUSED" : "TIMEOUT 1s", error);
        sm8845_usbcon_printf("\r\n[gpu] HFI FAIL %s: %s err=0x%x\r\n", what, answered ? "REFUSED" : "TIMEOUT", error);
        gmuLogTail();
        return false;
    }
    if (!gHfiQuiet) {
        IOLog("OPD2515-GPU: HFI < %s: OK\n", what);
    }
    return true;
}

// Stage 7D.2 GMU IFPC & MINBW runtime state (strictly DEFAULT OFF at boot!)
bool              gIfpcArmed       = false;
volatile uint32_t gGpuMinbwWant    = 0u;
volatile uint32_t gGpuMinbwActive  = 0u;
volatile uint32_t gGpuIfpcWant     = 0u;
volatile uint32_t gGpuIfpcOn       = 0u;
volatile uint32_t gGpuIfpcFast     = 1u; // 1=stock-KGSL per-frame autonomous IFPC (OOB_GPU_CLEAR always released), 0=legacy 120ms hold
volatile uint32_t gIfpcCollapses   = 0u;
volatile uint32_t gIfpcWakeups     = 0u;
volatile uint32_t gIfpcFastWakeups = 0u;
volatile uint32_t gIfpcFenceRetries = 0u;
volatile uint32_t gIfpcFenceFallback = 0u;
volatile uint64_t gIfpcSamples     = 0ULL;
volatile uint64_t gIfpcOffSamples  = 0ULL;
volatile uint32_t gIfpcPct         = 0u; // ~1s sliding-window (64 x 16ms) instantaneous IFPC%
volatile uint32_t gIfpcCumPct      = 0u; // cumulative IFPC% since enable
uint64_t          gIfpcWinBits     = 0ULL;
uint32_t          gIfpcWinCount    = 0u;
uint32_t          gIfpcWinIdx      = 0u;
volatile uint32_t gIfpcSavedOpp    = 1u;
uint64_t          gIfpcIdleSinceNs = 0ULL;
uint32_t          gIfpcLastFence   = 0u;
volatile uint32_t gGpuPmSuspended  = 0u;
volatile uint32_t gGpuPmSuspends   = 0u;
volatile uint32_t gGpuPmResumes    = 0u;

volatile uint32_t gGpuIdleUtilPct = 85u; // non-touch GPU DCVS target utilization (50..90%, E3 ABBA default 85 avoids ACV perfmode trap)
volatile uint32_t gGpuDcvsWakeLow = 0u;  // 0=normal 16ms DCVS tick (no sub-OPP-5 submit wakeup storm), 1=legacy wakeup
volatile uint32_t gGpuIdleBackoff = 1u;  // 1=adaptive 16ms->100ms->250ms idle worker backoff with instant submit wakeup (`gpu-idle-backoff`)
volatile uint32_t gGpuSubmitUche  = 0u;  // 0=space-switch only (default), 1=UCHE flush+inv+WFI every submit (`gpu-submit-uche`)
volatile uint32_t gGpuWorkerSlow  = 0u;  // 1 while worker sleeps in idle backoff (>16ms); cleared on wakeup
volatile uint64_t gGpuSlowSleeps  = 0ULL;
volatile uint32_t gGpuAbqOn       = 0u;  // T-4.1c: GMU Quantized AB (`gpu abq on|off|status`), default OFF for E3 A/B
volatile uint32_t gGpuAcdReq      = 0u;  // T-4.1a: gpuprobe bit 0x10 requested
volatile uint32_t gGpuAcdQmpOk    = 0u;  // AOP QMP "{class: gpu, res: acd, val: 1}" succeeded before CX GDSC
volatile uint32_t gGpuAcdArmed    = 0u;  // HFI FEATURE_CTRL(0x0c) + HFI_H2F_MSG_ACD(7) succeeded
volatile uint32_t gGpuAcdSetValOk = 0u;  // HFI_H2F_MSG_SET_VALUE(13, 0x70, 0x2c, 0) succeeded
volatile uint32_t gGpuAcdAck2     = 0u;
volatile uint32_t gGpuAcdAck3     = 0u;

namespace {
uint32_t gAcdMsg[opd2515_power::kHfiMsgAcdWords] = {};
}  // namespace

__attribute__((noinline))
bool sendAopAcdQmp(bool enable) {
    const char *msg = enable ? "{class: gpu, res: acd, val: 1}" : "{class: gpu, res: acd, val: 0}";
    int rc = -1;
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        rc = opd2515_qmp_send(msg);
        if (rc == 0) break;
        IOSleep(500);
    }
    IOLog("OPD2515-GPU: AOP QMP %s -> rc=%d\n", msg, rc);
    return rc == 0;
}

__attribute__((noinline))
bool sendHfiAcdInit() {
    if (gNumGpu <= 1u) return false;
    uint32_t acdLvls[kGxMax] = {};
    const unsigned count = gNumGpu - 1u;
    for (unsigned i = 0; i < count && i < kGxMax; ++i) {
        acdLvls[i] = gGpuAcd[i + 1u];
    }
    const uint32_t n = opd2515_power::buildAdrenoAcdTableMsg(gAcdMsg, acdLvls, count);
    if (n == 0u) return false;

    // Strict Gen8 order (msm_kgsl.ko gen8_hfi_send_acd_feature_ctrl 0x5bfa4, reversed vs A6xx):
    //   1) HFI_H2F_MSG_FEATURE_CTRL (id=11, feature=0x0c, enable=1, data=0)
    //   2) HFI_H2F_MSG_ACD (id=7, 69 dwords = 276 B)
    //   3) HFI_H2F_MSG_SET_VALUE (id=13, type=0x70, subtype=0x2c, data=0; non-fatal)
    uint32_t fctrl[4] = { 0u, opd2515_power::kHfiFeatureAcd, 1u, 0u };
    uint32_t m2 = 0u, m3 = 0u;
    if (!hfiSend("FEATURE_CTRL(ACD)", opd2515_power::kHfiMsgIdFeatureCtrl, fctrl, 4u, &m2, &m3)) {
        IOLog("OPD2515-GPU: HFI FEATURE_CTRL(ACD) FAILED (m2=0x%x m3=0x%x)\n", m2, m3);
        return false;
    }
    if (!hfiSend("ACD_TABLE", opd2515_power::kHfiMsgIdAcd, gAcdMsg, opd2515_power::kHfiMsgAcdWords, &m2, &m3)) {
        IOLog("OPD2515-GPU: HFI ACD_TABLE FAILED (m2=0x%x m3=0x%x)\n", m2, m3);
        return false;
    }
    __atomic_store_n(&gGpuAcdArmed, 1u, __ATOMIC_RELEASE);

    uint32_t setv[4] = { 0u, opd2515_power::kHfiAcdSetValType, opd2515_power::kHfiAcdSetValSubtype, 0u };
    m2 = 0u; m3 = 0u;
    const bool svOk = hfiSend("SET_VALUE(ACD)", opd2515_power::kHfiMsgIdSetValue, setv, 4u, &m2, &m3);
    __atomic_store_n(&gGpuAcdSetValOk, svOk ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuAcdAck2, m2, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuAcdAck3, m3, __ATOMIC_RELEASE);
    IOLog("OPD2515-GPU: HFI ACD ARMED (levels=%u mask=0x%x set_val=%u m2=0x%x m3=0x%x)\n",
          n, gAcdMsg[2], svOk ? 1u : 0u, m2, m3);
    return true;
}

bool gpuIsUiActive(uint64_t nowAbs) {
    if (opd2515_buttons_is_screen_off()) return false;
    const uint64_t fastSwapAbs = __atomic_load_n(&opd2515_ui_fast_swap_abs, __ATOMIC_ACQUIRE);
    const uint64_t touchAbs    = __atomic_load_n(&opd2515_ui_touch_abs, __ATOMIC_ACQUIRE);
    const uint64_t hidAbs      = __atomic_load_n(&opd2515_ui_hid_abs, __ATOMIC_ACQUIRE);
    uint64_t uiNs = 0ULL;
    if (fastSwapAbs != 0ULL && nowAbs > fastSwapAbs) {
        absolutetime_to_nanoseconds(nowAbs - fastSwapAbs, &uiNs);
        if (uiNs < 50ULL * NSEC_PER_MSEC &&
            __atomic_load_n(&opd2515_ui_swap_boost, __ATOMIC_ACQUIRE) != 0u) return true;
    }
    if (touchAbs != 0ULL && nowAbs > touchAbs) {
        absolutetime_to_nanoseconds(nowAbs - touchAbs, &uiNs);
        if (uiNs < 200ULL * NSEC_PER_MSEC) return true;
    }
    if (hidAbs != 0ULL && nowAbs > hidAbs) {
        absolutetime_to_nanoseconds(nowAbs - hidAbs, &uiNs);
        if (uiNs < 200ULL * NSEC_PER_MSEC) return true;
    }
    return false;
}

uint32_t gpuDefaultBwIdxForOpp(uint32_t opp) {
    if (opp < 1u || opp >= gNumGpu) return 0u;
    return opd2515_power::baldurBwIdxForKbps(gBwKbps, gNumBw, gGpuKbps[opp]);
}

__attribute__((noinline))
bool gpuVoteOppBw(uint32_t opp, uint32_t bwIdx, uint32_t measuredAbMbps, bool quiet, bool minBw) {
    if (opp < 1u || opp >= gNumGpu) return false;
    const uint32_t gen = gRecovery.snapshotHfiGen();
    if (!__atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE)) return false;
    if (gHfiLock) IOLockLock(gHfiLock);
    if (!gRecovery.canVoteHfi(&gApiUp, gHfi != nullptr, gen)) {
        if (gHfiLock) IOLockUnlock(gHfiLock);
        return false;
    }
    const uint32_t effBwIdx = minBw ? 0u : ((bwIdx < gNumBw) ? bwIdx : (gNumBw > 0u ? gNumBw - 1u : 0u));
    const bool abq = (__atomic_load_n(&gGpuAbqOn, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t maxIb = (gNumBw > 1u) ? gBwKbps[gNumBw - 1u] : opd2515_power::kAdrenoGen8MaxDdrIbKbps;
    const uint32_t bwWord = opd2515_power::adrenoGmuBwVoteWord(
        effBwIdx, gBwKbps[effBwIdx], minBw, abq, maxIb, minBw ? 0u : measuredAbMbps);
    uint32_t vote[4] = { 0u, 1u, opp, bwWord };
    gHfiQuiet = quiet;
    const bool ok = hfiSend("GX_BW_PERF_VOTE", 30, vote, 4);
    gHfiQuiet = false;
    if (ok) {
        __atomic_store_n(&gCurGpuOpp, opp, __ATOMIC_RELEASE);
        __atomic_store_n(&gCurGpuMhz, gGpuMhz[opp], __ATOMIC_RELEASE);
        __atomic_store_n(&gCurGpuBwIdx, effBwIdx, __ATOMIC_RELEASE);
        __atomic_store_n(&gCurGpuBwKbps, gBwKbps[effBwIdx], __ATOMIC_RELEASE);
        __atomic_store_n(&gLastGpuVotedAb, minBw ? 0u : measuredAbMbps, __ATOMIC_RELEASE);
        __atomic_store_n(&gGpuMinbwActive, minBw ? 1u : 0u, __ATOMIC_RELEASE);
    }
    if (gHfiLock) IOLockUnlock(gHfiLock);
    return ok;
}

__attribute__((noinline))
bool gpuVoteOpp(uint32_t opp, bool quiet, bool minBw) {
    return gpuVoteOppBw(opp, minBw ? 0u : gpuDefaultBwIdxForOpp(opp), 0u, quiet, minBw);
}

void gpuGbifReadCounters(uint32_t out[6]) {
    out[0] = rdG(GBIF_PERF_CNT_L0);
    out[1] = rdG(GBIF_PERF_CNT_L1);
    out[2] = rdG(GBIF_PERF_CNT_L2);
    out[3] = rdG(GBIF_PERF_CNT_L3);
    out[4] = rdG(GBIF_PWR_CNT_L0);
    out[5] = rdG(GBIF_PWR_CNT_L1);
}

uint64_t gpuReadBusyTicks() {
    uint32_t hi = rdG(GMU_CX_GMU_POWER_COUNTER_XOCLK_0_H);
    uint32_t lo = rdG(GMU_CX_GMU_POWER_COUNTER_XOCLK_0_L);
    uint32_t hi2 = rdG(GMU_CX_GMU_POWER_COUNTER_XOCLK_0_H);
    if (hi2 != hi) lo = rdG(GMU_CX_GMU_POWER_COUNTER_XOCLK_0_L);
    return (static_cast<uint64_t>(hi2) << 32) | lo;
}

__attribute__((noinline))
void gpuDcvsEnable() {
    if (__atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) != 0u) return;
    if (!gGpu || !gmuReadable() || gNumGpu <= 1u) return;
    gDcvsSaved[0] = rdG(GPU_GMU_AO_GPU_CX_BUSY_MASK);
    gDcvsSaved[1] = rdG(GMU_CX_GMU_POWER_COUNTER_SELECT_XOCLK_0);
    gDcvsSaved[2] = rdG(GMU_CX_GMU_POWER_COUNTER_ENABLE);
    // Wave 3B T1.3: CX-domain GBIF & GBIF_PWR bus counters (IFPC-safe, verified in msm_kgsl.ko)
    gGbifSaved[0] = rdG(GBIF_PERF_PWR_CNT_EN);
    gGbifSaved[1] = rdG(GBIF_PERF_CNT_SEL);
    gGbifSaved[2] = rdG(GBIF_PWR_CNT_SEL);
    const bool prevQ = gWlogQuiet;
    gWlogQuiet = true;
    W_G(GPU_GMU_AO_GPU_CX_BUSY_MASK, 0xff000000u);
    W_G(GMU_CX_GMU_POWER_COUNTER_SELECT_XOCLK_0, (gDcvsSaved[1] & ~0xffu) | 0x20u);
    W_G(GMU_CX_GMU_POWER_COUNTER_ENABLE, 1u);
    const uint32_t gbifClr = rdG(GBIF_PERF_PWR_CNT_CLR);
    W_G(GBIF_PERF_PWR_CNT_CLR, gbifClr | 0x0003000fu);
    W_G(GBIF_PERF_PWR_CNT_CLR, gbifClr & ~0x0003000fu);
    W_G(GBIF_PERF_CNT_SEL, 0x2f2e2322u); // AXI0/1 RD+WR data beats
    W_G(GBIF_PWR_CNT_SEL, (gGbifSaved[2] & ~0x0000ffffu) | 0x00000100u); // AXI0/1 RD stall/wait
    W_G(GBIF_PERF_PWR_CNT_EN, gGbifSaved[0] | 0x0003000fu);
    gWlogQuiet = prevQ;
    uint32_t cur = __atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE);
    if (cur < 1u || cur >= gNumGpu) cur = gFixedGpuOpp;
    gDcvs.init(cur, gNumGpu - 1u, gUiFloorOpp);
    gBwDcvs.init();
    gpuGbifReadCounters(gGbifLast);
    gDcvsLastBusyTicks = gpuReadBusyTicks();
    gDcvsLastAbs       = mach_absolute_time();
    gDcvsLastFence     = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
    gDcvsThermCnt      = 0u;
    gDcvsProfileGen    = opd2515_thermal_get_profile_gen();
    __atomic_store_n(&gGpuDcvsOn, 1u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("\r\n[gpu] dcvs ON: opps=1..%u (%u..%u MHz) cur=%u(%uMHz) saved=0x%x/0x%x/0x%x\r\n",
                         gNumGpu - 1u, gGpuMhz[1], gGpuMhz[gNumGpu - 1u], cur, gGpuMhz[cur],
                         gDcvsSaved[0], gDcvsSaved[1], gDcvsSaved[2]);
}

__attribute__((noinline))
void gpuDcvsDisable(const char *why) {
    if (__atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) == 0u) return;
    __atomic_store_n(&gGpuDcvsOn, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuBusyPct, 0u, __ATOMIC_RELEASE);
    if (gGpu && gmuReadable()) {
        const bool prevQ = gWlogQuiet;
        gWlogQuiet = true;
        W_G(GBIF_PERF_PWR_CNT_EN, gGbifSaved[0]);
        W_G(GBIF_PERF_CNT_SEL, gGbifSaved[1]);
        W_G(GBIF_PWR_CNT_SEL, gGbifSaved[2]);
        W_G(GMU_CX_GMU_POWER_COUNTER_ENABLE, gDcvsSaved[2]);
        W_G(GMU_CX_GMU_POWER_COUNTER_SELECT_XOCLK_0, gDcvsSaved[1]);
        W_G(GPU_GMU_AO_GPU_CX_BUSY_MASK, gDcvsSaved[0]);
        gWlogQuiet = prevQ;
    }
    const bool ok = gpuVoteOpp(gFixedGpuOpp, true);
    sm8845_usbcon_printf("\r\n[gpu] dcvs OFF (%s): restored opp=%u(%uMHz) ok=%u changes=%u\r\n",
                         why ? why : "cmd", gFixedGpuOpp, gGpuMhz[gFixedGpuOpp], ok ? 1u : 0u, gDcvs.changes);
}

__attribute__((noinline))
void gpuDcvsTick() {
    if (!gGpu || !gmuReadable()) return;
    const uint64_t nowAbs  = mach_absolute_time();
    const uint64_t busyNow = gpuReadBusyTicks();
    uint64_t spanNs = 0ULL;
    if (nowAbs > gDcvsLastAbs) absolutetime_to_nanoseconds(nowAbs - gDcvsLastAbs, &spanNs);
    const uint64_t deltaTicks = (busyNow >= gDcvsLastBusyTicks) ? (busyNow - gDcvsLastBusyTicks) : 0ULL;
    const uint64_t busyNs = (deltaTicks * 625ULL) / 12ULL; // 19.2 MHz XO clock = 52.083 ns/tick
    if (spanNs > 0ULL) {
        const uint64_t clampedBusyNs = (busyNs > spanNs) ? spanNs : busyNs;
        __atomic_fetch_add(&gGpuTotalBusyNs, clampedBusyNs, __ATOMIC_RELAXED);
    }
    gDcvsLastBusyTicks = busyNow;
    gDcvsLastAbs       = nowAbs;
    if (spanNs == 0ULL) return;

    const uint32_t curFence = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
    const bool fenceMoved = (curFence != gDcvsLastFence);
    gDcvsLastFence = curFence;

    uint64_t nowNs = 0ULL;
    absolutetime_to_nanoseconds(nowAbs, &nowNs);
    const bool uiActive = gpuIsUiActive(nowAbs);

    const uint32_t profGen = opd2515_thermal_get_profile_gen();
    uint8_t press = 0u;
    int32_t passiveDeci = 1050, coolDeci = 1000;
    const uint32_t *capTable = nullptr;
    opd2515_thermal_get_gpu_policy(&press, &passiveDeci, &coolDeci, &capTable);
    const bool profSwitched = opd2515_power::gpuDcvsSyncProfileGen(gDcvs, gDcvsProfileGen, profGen);

    const bool checkTherm = profSwitched || (++gDcvsThermCnt >= 6u);
    if (checkTherm) gDcvsThermCnt = 0u;
    const int32_t gpuDeci = checkTherm ? opd2515_thermal_get_gpu_deci() : opd2515_power::kTsensInvalidDeciC;

    const uint32_t prevOpp = gDcvs.curOpp;
    const uint32_t prevBwIdx = __atomic_load_n(&gCurGpuBwIdx, __ATOMIC_ACQUIRE);
    const bool prevMinBw = (__atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE) != 0u);

    // Wave 3B T1.3: CX-domain GBIF beat/stall sampling (always collected RO; voting gated by gGpuBwDcvsOn)
    uint32_t gbifNow[6] = {};
    gpuGbifReadCounters(gbifNow);
    const uint64_t ramBeats =
        static_cast<uint64_t>(gbifNow[0] - gGbifLast[0]) +
        static_cast<uint64_t>(gbifNow[1] - gGbifLast[1]) +
        static_cast<uint64_t>(gbifNow[2] - gGbifLast[2]) +
        static_cast<uint64_t>(gbifNow[3] - gGbifLast[3]);
    const uint64_t ramWait =
        static_cast<uint64_t>(gbifNow[4] - gGbifLast[4]) +
        static_cast<uint64_t>(gbifNow[5] - gGbifLast[5]);
    for (unsigned i = 0u; i < 6u; ++i) gGbifLast[i] = gbifNow[i];

    const uint32_t bwMbps  = opd2515_power::adrenoGbifBwMbps(ramBeats, spanNs);
    const uint32_t curAb   = opd2515_power::adrenoGbifCurAbMbps(ramBeats, spanNs);
    const uint32_t waitPct = (ramBeats > 0ULL)
        ? static_cast<uint32_t>((ramWait * 100ULL) / ramBeats)
        : 0u;
    const uint32_t preBusyPct = static_cast<uint32_t>(
        ((busyNs > spanNs ? spanNs : busyNs) * 100ULL) / spanNs);
    const bool bwDcvsOn = (__atomic_load_n(&gGpuBwDcvsOn, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t bwFloor = __atomic_load_n(&gGpuBwGxFloorOpp, __ATOMIC_ACQUIRE);
    const uint32_t maxBwIdx = (gNumBw > 0u) ? (gNumBw - 1u) : 0u;

    uint32_t bwGxCapOpp = gDcvs.maxOpp, bwIdx = gpuDefaultBwIdxForOpp(prevOpp), bwAbMbps = 0u;
    opd2515_power::gpuBwDcvsStep(
        gBwDcvs, gpuDefaultBwIdxForOpp(prevOpp), maxBwIdx, gDcvs.maxOpp,
        preBusyPct, bwMbps, waitPct, curAb, uiActive, false, bwDcvsOn, bwFloor,
        bwGxCapOpp, bwIdx, bwAbMbps);

    const uint32_t utilPct = uiActive ? 50u : __atomic_load_n(&gGpuIdleUtilPct, __ATOMIC_ACQUIRE);
    const uint32_t nextOpp = opd2515_power::gpuDcvsStep(
        gGpuMhz, gDcvs, busyNs, spanNs, fenceMoved, uiActive, gpuDeci, checkTherm, press,
        nowNs / 1000000ULL, utilPct, passiveDeci, coolDeci, capTable, bwGxCapOpp);
    __atomic_store_n(&gGpuBusyPct, gDcvs.lastBusyPct, __ATOMIC_RELEASE);

    const bool wantMinBw = (nextOpp == prevOpp) &&
        (__atomic_load_n(&gGpuMinbwWant, __ATOMIC_ACQUIRE) != 0u) &&
        gDcvs.idleMs >= 80ULL && !fenceMoved && !uiActive;
    const bool leaveMinBw = prevMinBw && (nextOpp != prevOpp || fenceMoved || uiActive || !wantMinBw);
    const bool effMinBw = wantMinBw ? true : (prevMinBw && !leaveMinBw);

    const uint32_t nextBaseBw = gpuDefaultBwIdxForOpp(nextOpp);
    const bool abqOn = (__atomic_load_n(&gGpuAbqOn, __ATOMIC_ACQUIRE) != 0u);
    uint32_t effBwIdx = bwDcvsOn ? ((bwIdx >= nextBaseBw) ? bwIdx : nextBaseBw) : nextBaseBw;
    uint32_t effAb    = (bwDcvsOn && abqOn) ? bwAbMbps : 0u;
    if (effMinBw) {
        effBwIdx = 0u;
        effAb    = 0u;
    }

    const uint32_t lastAb = __atomic_load_n(&gLastGpuVotedAb, __ATOMIC_ACQUIRE);
    const uint32_t abDiff = (effAb >= lastAb) ? (effAb - lastAb) : (lastAb - effAb);
    const bool bwChanged = bwDcvsOn && !effMinBw && ((effBwIdx != prevBwIdx) || (abqOn && abDiff >= 2000u));

    if (nextOpp != prevOpp || (effMinBw != prevMinBw) || bwChanged) {
        if (!gpuVoteOppBw(nextOpp, effBwIdx, effAb, true, effMinBw) && nextOpp != prevOpp) {
            __atomic_store_n(&gGpuDcvsWant, 0u, __ATOMIC_RELEASE);
            gpuDcvsDisable("HFI vote failed");
        }
    }
}

__attribute__((noinline))
bool gmuUp(uint32_t speed) {
    if (!hfiInit()) return false;

    // 1. TrustZone gpu_init_regs (ALWAYS_EN | TSENSE_EN)
    uint64_t answer = ~0ULL;
    const int32_t r = scmCall((1ULL << 30) | (2ULL << 24) | (0x28ULL << 8) | 1ULL,
                              1ULL, (1ULL << 0) | (1ULL << 3), 0, 0, 0, &answer);
    IOLog("OPD2515-GPU: TZ gpu_init_regs ret=%d ans=0x%llx sw_fuse=0x%x\n",
          r, (unsigned long long)answer, rdCxm(CX_MISC_SW_FUSE_VALUE));
    if (r != 0) return false;

    // 2. Read real slice mask & construct Adreno 829 chip_id
    const uint32_t slices = rdCxm(CX_MISC_SLICE_ENABLE_FINAL) & 7u;
    const uint32_t nSlices = static_cast<uint32_t>(__builtin_popcount(slices));
    gChipId = kDtChipId | (nSlices << 4);
    IOLog("OPD2515-GPU: CHIP ID 0x%08x (DT=0x%08x slice_mask=0x%x -> %u slices, expect 0x44050a31/3)\n",
          gChipId, kDtChipId, slices, nSlices);

    W_G(GMU_AO_HOST_INTERRUPT_CLR, 0xffffffffu);
    W_G(GMU_AO_HOST_INTERRUPT_MASK, 0xffffffffu);
    IOLog("OPD2515-GPU: GMU boot mode: TCM_RET_CNTL=0x%x\n", rdCxm(CX_MISC_TCM_RET_CNTL));

    // 3. Wake RSCC if asleep
    W_G(GPU_GMU_CX_GMU_CX_FALNEXT_INTF, 1);
    W_G(GPU_GMU_CX_GMU_CX_FAL_INTF, 1);
    if (rdRscc(GPU_RSCC_RSC_STATUS0_DRV0) & kRsccAsleepA8xx) {
        IOLog("OPD2515-GPU: RSCC asleep (0x%x); waking\n", rdRscc(GPU_RSCC_RSC_STATUS0_DRV0));
        W_G(GMU_RSCC_CONTROL_REQ, 1u << 1);
        if (!waitBits(gGpu + 4UL * GMU_RSCC_CONTROL_ACK, 1u << 1, 1u << 1, 10000) ||
            !waitBits(gGpu + kRsccOff + 4UL * RSCC_SEQ_BUSY_DRV0, ~0u, 0u, 10000)) {
            IOLog("OPD2515-GPU: RSCC wake timeout (ack=0x%x busy=0x%x)\n",
                  rdG(GMU_RSCC_CONTROL_ACK), rdRscc(RSCC_SEQ_BUSY_DRV0));
            W_G(GMU_RSCC_CONTROL_REQ, 0);
            return false;
        }
        W_G(GMU_RSCC_CONTROL_REQ, 0);
    }

    // 4. Load gen80900_gmu.bin into ITCM/DTCM (with readback verify) + ICACHE/DUMMY RAM
    W_G(GMU_CM3_SYSRESET, 1);
    uint32_t tcmWords = 0, wrong = 0, inMem = 0, unmatched = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (uint64_t at = 0; at + sizeof(FwBlock) <= opd2515_gmu_fw_size;) {
            FwBlock b = {};
            memcpy(&b, opd2515_gmu_fw_image + at, sizeof(b));
            const uint8_t *d = opd2515_gmu_fw_image + at + sizeof(b);
            at += sizeof(b) + b.size;
            if (b.size < 4 || b.type != kFwBlockTypeData) continue;

            if (b.addr - kItcmBase < kTcmSize || b.addr - kDtcmBase < kTcmSize) {
                const uint32_t reg = (b.addr < kDtcmBase)
                    ? (GMU_CM3_ITCM_START + (b.addr - kItcmBase) / 4u)
                    : (GMU_CM3_DTCM_START + (b.addr - kDtcmBase) / 4u);
                for (uint32_t o = 0; o + 4 <= b.size; o += 4) {
                    uint32_t w = 0;
                    memcpy(&w, d + o, 4);
                    if (pass == 0) {
                        wr32(gGpu + 4UL * (reg + o / 4u), w);
                        ++tcmWords;
                    } else if (rdG(reg + o / 4u) != w) {
                        ++wrong;
                    }
                }
                continue;
            }
            if (pass == 1) continue;
            if (b.addr >= kIcacheIova && b.addr + b.size <= kIcacheIova + kIcacheSize) {
                memcpy(reinterpret_cast<void *>(gIcache.va + (b.addr - kIcacheIova)), d, b.size);
                inMem += b.size;
            } else if (b.addr >= kDummyIova && b.addr + b.size <= kDummyIova + kDummySize) {
                memcpy(reinterpret_cast<void *>(gDummy.va + (b.addr - kDummyIova)), d, b.size);
                inMem += b.size;
            } else {
                ++unmatched;
                IOLog("OPD2515-GPU: unmatched FW block 0x%x (%u B)\n", b.addr, b.size);
            }
        }
    }
    gWriteCount += tcmWords;
    toMemory(gIcache.va, gIcache.size);
    toMemory(gDummy.va, gDummy.size);
    toMemory(gGmuDebug.va, gGmuDebug.size);
    toMemory(gGmuLog.va, gGmuLog.size);
    IOLog("OPD2515-GPU: FW loaded: %u TCM words (%u mismatch), %u B mem, %u unmatched, GMU_CORE_FW_VERSION=0x%08x\n",
          tcmWords, wrong, inMem, unmatched, rdG(GMU_CORE_FW_VERSION));
    if (wrong != 0) return false;

    // 5. Configure GMU & GBIF registers (verified from OPD2515 msm_kgsl.ko gen8_gmu_register_config)
    W_G(GMU_CM3_FW_INIT_RESULT, 0);
    W_G(GMU_CM3_BOOT_CONFIG, 2);
    W_G(GMU_HFI_QTBL_ADDR, kHfiIova);
    W_G(GMU_HFI_QTBL_INFO, 1);
    W_G(GMU_AHB_FENCE_RANGE_0, (1u << 31) | (0x32u << 18) | 0x8c0u);
    W_G(GMU_CM3_CFG, 0x4052u);
    W_G(GMU_GENERAL_10, kGmuChipId);  // 0x08090000 for Adreno 829!
    W_G(GMU_GENERAL_8, (kLogIova & 0xfffff000u) | (kLogSize / 4096u - 1u));
    for (unsigned i = 0; i < 4; ++i) {
        wlog(gGpu + 4UL * (GBIF_QSB_SIDE0 + i), kGpuPhys + 4UL * (GBIF_QSB_SIDE0 + i), "GBIF_QSB_SIDE", 0x00071e20u);
    }
    W_G(GBIF_CX_CONFIG, 0x20023000u);
    W_G(GBIF_CX_CONFIG, 0x20023000u);
    W_G(GMU_MRC_GBIF_QOS_CTRL, 0x33u);
    W_G(GMU_SYS_BUS_CONFIG, 1);
    W_G(GMU_ICACHE_CONFIG, 1);
    W_G(GMU_DCACHE_CONFIG, 1);

    // 6. Release CM3 from reset & wait for firmware init
    const uint32_t initMask = (rdG(GMU_CORE_FW_VERSION) <= 0x20010004u) ? 0xffffffffu : 0x1ffu;
    const uint32_t initWant = (rdG(GMU_CORE_FW_VERSION) <= 0x20010004u) ? 0xbabefaceu : 0x100u;
    W_G(GMU_GMU2HOST_INTR_MASK, 0xffffffffu);
    W_G(GMU_CM3_SYSRESET, 1);
    W_G(GMU_GENERAL_9, 0);
    gGmuStarted = true;
    W_G(GMU_CM3_SYSRESET, 0);

    uint32_t result = 0;
    for (int i = 0; i < 1000 && (result & initMask) != initWant; ++i) {
        if (i < 20) IODelay(100);
        else IOSleep(1);
        result = rdG(GMU_CM3_FW_INIT_RESULT);
    }
    if ((result & initMask) != initWant) {
        IOLog("OPD2515-GPU: CM3 FW init FAILED (result=0x%x expect mask=0x%x val=0x%x)\n", result, initMask, initWant);
        sm8845_usbcon_printf("\r\n[gpu] CM3 FW init FAILED (res=0x%x)\r\n", result);
        gmuLogTail();
        return false;
    }
    IOLog("OPD2515-GPU: CM3 FIRMWARE RUNNING! (init_result=0x%x)\n", result);
    if (smmuFaulted("GMU start")) return false;

    // 7. Start HFI
    W_G(GMU_HFI_CTRL_INIT, 1);
    if (!waitBits(gGpu + 4UL * GMU_HFI_CTRL_STATUS, 1u, 1u, 100000)) {
        IOLog("OPD2515-GPU: HFI init timeout (status=0x%x)\n", rdG(GMU_HFI_CTRL_STATUS));
        gmuLogTail();
        return false;
    }
    IOLog("OPD2515-GPU: HFI QUEUES UP! (status=0x%x)\n", rdG(GMU_HFI_CTRL_STATUS));
    W_G(GMU_GMU2HOST_INTR_CLR, 0xffffffffu);
    W_G(GMU_GMU2HOST_INTR_MASK, ~(1u << 23));

    // 8. Send perf table, bw table, optional ACD (MUST precede IFPC!), optional IFPC FEATURE_CTRL, core fw start, start
    uint32_t empty[2] = {0, 0};
    if (!hfiSend("perf_table", 15, gPerfMsg, gPerfWords) ||
        !hfiSend("bw_table", 3, gBwMsg, kBwWords)) {
        return false;
    }
    if (__atomic_load_n(&gGpuAcdReq, __ATOMIC_ACQUIRE) != 0u &&
        __atomic_load_n(&gGpuAcdQmpOk, __ATOMIC_ACQUIRE) != 0u) {
        (void)sendHfiAcdInit();
    }
    {
        uint32_t feature[4] = { 0u, 9u, 1u, 0x1680u }; // HFI_FEATURE_IFPC=9, enable=1, hysteresis=0x1680
        gIfpcArmed = hfiSend("FEATURE_CTRL(IFPC)", 11, feature, 4);
        IOLog("OPD2515-GPU: HFI FEATURE_CTRL(IFPC) %s (runtime default OFF until `gpu ifpc on`)\n",
              gIfpcArmed ? "ARMED" : "REFUSED");
    }
    if (!hfiSend("core_fw_start", 14, empty, 2) ||
        !hfiSend("start", 10, empty, 1)) {
        return false;
    }

    const uint32_t bwIdx = gpuDefaultBwIdxForOpp(speed);
    const bool abq = (__atomic_load_n(&gGpuAbqOn, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t maxIb = (gNumBw > 1u) ? gBwKbps[gNumBw - 1u] : opd2515_power::kAdrenoGen8MaxDdrIbKbps;
    uint32_t vote[4] = {0, 1, speed, opd2515_power::adrenoGmuBwVoteWord(bwIdx, gBwKbps[bwIdx], false, abq, maxIb)};
    IOLog("OPD2515-GPU: voting perf=%u (%u MHz) bus=%u (%u kB/s) bwWord=0x%08x\n",
          speed, gGpuMhz[speed], bwIdx, gBwKbps[bwIdx], vote[3]);
    if (!hfiSend("GX_BW_PERF_VOTE", 30, vote, 4)) return false;
    __atomic_store_n(&gCurGpuOpp, speed, __ATOMIC_RELEASE);
    __atomic_store_n(&gCurGpuMhz, gGpuMhz[speed], __ATOMIC_RELEASE);
    __atomic_store_n(&gCurGpuBwIdx, bwIdx, __ATOMIC_RELEASE);
    __atomic_store_n(&gCurGpuBwKbps, gBwKbps[bwIdx], __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuMinbwActive, 0u, __ATOMIC_RELEASE);

    // 9. OOB GPU SET -> power on GX and read real 3D core registers!
    IOLog("OPD2515-GPU: OOB_GPU_SET requesting GX power...\n");
    gOobSet = true;
    W_G(GMU_HOST2GMU_INTR_SET, kOobGpuSet);
    uint32_t granted = 0;
    for (int i = 0; i < 1000 && !(granted & kOobGpuAck); ++i) {
        IOSleep(1);
        granted = rdG(GMU_GMU2HOST_INTR_INFO);
    }
    W_G(GMU_GMU2HOST_INTR_CLR, kOobGpuAck);
    (void)waitBits(gGpu + 4UL * GMU_PWR_CLK_STATUS, 3u, 0u, 100000);
    IOLog("OPD2515-GPU: OOB_GPU ack g2h=0x%x pwr_clk=0x%x cxm_gfx=0x%x gx_gdscr=0x%x rpmh=0x%x\n",
          granted, rdG(GMU_PWR_CLK_STATUS), rdCxm(CX_MISC_GFX_PWR_CLK_STATUS),
          rd32(gGpu + kGxGdscrOff), rdG(GPU_GMU_CX_GMU_RPMH_POWER_STATE));
    if (!(granted & kOobGpuAck)) {
        IOLog("OPD2515-GPU: OOB_GPU_SET timeout!\n");
        gmuLogTail();
        return false;
    }
    if (rdG(GMU_PWR_CLK_STATUS) & 3u) {
        IOLog("OPD2515-GPU: GX still reads off after OOB ack (pwr_clk=0x%x); skipping 3D core reads\n",
              rdG(GMU_PWR_CLK_STATUS));
    } else {
        IOLog("OPD2515-GPU: >>> 3D CORE POWERED ON <<< rbbm_st=0x%x st1=0x%x int0=0x%x sqe_cntl=0x%x rb_base=0x%x slices=0x%x chip_id=0x%08x\n",
              rdG(RBBM_STATUS), rdG(RBBM_STATUS1), rdG(RBBM_INT_0_STATUS),
              rdG(CP_SQE_CNTL), rdG(CP_RB_BASE), rdCxm(CX_MISC_SLICE_ENABLE_FINAL), gChipId);
    }

    W_G(GMU_HOST2GMU_INTR_SET, kOobGpuClear);
    gOobSet = false;
    return !smmuFaulted("OOB GPU");
}

void rpmhStop() {
    W_G(GMU_RSCC_CONTROL_REQ, 1);
    if (!waitBits(gGpu + kRsccOff + 4UL * GPU_RSCC_RSC_STATUS0_DRV0, kRsccAsleepA8xx, kRsccAsleepA8xx, 10000)) {
        IOLog("OPD2515-GPU: RSCC sleep timeout (status0=0x%x)\n", rdRscc(GPU_RSCC_RSC_STATUS0_DRV0));
    }
    W_G(GMU_RSCC_CONTROL_REQ, 0);
}

void gmuForceOff() {
    IOLog("OPD2515-GPU: shutdown (force_off)\n");
    if (gOobSet) {
        W_G(GMU_HOST2GMU_INTR_SET, kOobGpuClear);
        gOobSet = false;
    }
    W_G(GMU_GMU_PWR_COL_KEEPALIVE, 0);
    hfiStop();
    W_G(GMU_AO_HOST_INTERRUPT_MASK, 0xffffffffu);
    W_G(GMU_GMU2HOST_INTR_MASK, 0xffffffffu);
    W_G(GPU_GMU_CX_GMU_CX_FALNEXT_INTF, 1);
    W_G(GMU_AHB_FENCE_STATUS_CLR, 7);
    W_G(GMU_AO_AHB_FENCE_CTRL, 0);
    settle();
    W_G(GMU_CM3_SYSRESET, 1);
    if (gGmuStarted) rpmhStop();
    gGmuStarted = false;
}

bool gmuShutdownClean() {
    uint32_t prep[3] = {0, 0, 0};
    IOLog("OPD2515-GPU: shutdown (clean PREPARE_SLUMBER)\n");
    if (!waitBits(gGpu + 4UL * GPU_GMU_AO_GPU_CX_BUSY_STATUS, kCxBusyGpu, 0u, 100000)) {
        IOLog("OPD2515-GPU: GMU did not go idle (busy=0x%x); falling back to force_off\n",
              rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS));
        gmuForceOff();
        return false;
    }
    W_G(GMU_CX_GMU_POWER_COUNTER_ENABLE, 0);
    if (!hfiSend("PREPARE_SLUMBER", 33, prep, 3)) {
        W_G(GMU_AO_AHB_FENCE_CTRL, 0);
        W_G(GPU_GMU_CX_GMU_CX_FALNEXT_INTF, 1);
        gmuForceOff();
        return false;
    }
    W_G(GMU_AO_AHB_FENCE_CTRL, 0);
    W_G(GPU_GMU_CX_GMU_CX_FALNEXT_INTF, 1);
    if (!waitBits(gGpu + 4UL * GPU_GMU_AO_GPU_CX_BUSY_STATUS, kCxBusyCxGxCpu, 0u, 100000)) {
        IOLog("OPD2515-GPU: slumber busy wait note: busy=0x%x busy2=0x%x\n",
              rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS), rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS2));
    }
    hfiStop();
    W_G(GMU_AO_HOST_INTERRUPT_MASK, 0xffffffffu);
    W_G(GMU_GMU2HOST_INTR_MASK, 0xffffffffu);
    W_G(GMU_CM3_SYSRESET, 1);
    rpmhStop();
    gGmuStarted = false;
    return true;
}

void gxCheck() {
    const uint32_t st = rdG(GMU_PWR_CLK_STATUS);
    if ((st & 3u) == 3u) {
        IOLog("OPD2515-GPU: GX is cleanly OFF (pwr_clk=0x%x gx_gdscr=0x%x)\n", st, rd32(gGpu + kGxGdscrOff));
        return;
    }
    IOLog("OPD2515-GPU: GX stuck on (pwr_clk=0x%x); collapsing gxclkctl GDSC\n", st);
    wlog(gGpu + kGxGdscrOff, kGpuPhys + kGxGdscrOff, "GX_GDSCR", rd32(gGpu + kGxGdscrOff) | kGdscSwCollapse);
    (void)waitBits(gGpu + kGxGdscrOff + 4, kGdscDownComplete, kGdscDownComplete, 2000);
}

}  // namespace baldur_gpu_impl
