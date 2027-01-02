// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opt-in DisplayPort Audio stream thread for BaldurAudio (SM8850 / baldur).
//
// Gated strictly behind boot-arg `baldur-dp-audio=1` (default OFF). When absent or 0, this
// module allocates zero memory, spawns zero threads, sends zero ADSP messages, and leaves
// default AW88461 speaker + WCD9395 mic audio (`baldur-audio=3`) 100% untouched.
//
// When opted in (`baldur-dp-audio=1` or `=2`, with `baldur-audio >= 2`):
//   - Listens to Sm8750Dp's audio engine lifecycle (`baldur_audio_dp_on` / `baldur_audio_dp_off`).
//   - Opens disjoint AudioReach subgraphs (device 0x4010, stream 0x400B) on GPR port 0x2003
//     over BaldurAudio's existing `adsp_apps` GLINK channel (`sm8750_adsp_send`), without
//     requesting any PRM clock or hardware block vote.
//   - Streams 1024-frame (21.3 ms) 48 kHz 16-bit stereo PCM chunks with adaptive clock-slip
//     resampling (+/-4 frames/chunk) and 10 ms clickless fade-in.
//   - Always closes the ADSP stream BEFORE returning from `baldur_audio_dp_off()` so the DP
//     controller's audio engine never stops under an active DSP stream.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <Sm8750AdspContract.h>
#include <string.h>
#include "BaldurAudioDp.h"
#include "Hardware.h"

extern "C" task_t kernel_task;

#define DP_AUDIO_LOG(fmt, ...) IOLog("BaldurAudio(DP): " fmt "\n", ##__VA_ARGS__)

namespace {

using baldur_dp_audio::DpAnswer;
using baldur_dp_audio::GraphState;
using baldur_dp_audio::encodeDpWrite;
using baldur_dp_audio::parseDpAnswer;

constexpr uint32_t kRate = BALDUR_DP_AUDIO_RATE;
constexpr uint32_t kRingFrames = BALDUR_DP_AUDIO_RING_FRAMES;
constexpr uint32_t kFrames = BALDUR_DP_AUDIO_CHUNK_FRAMES;
constexpr uint32_t kBytes = BALDUR_DP_AUDIO_CHUNK_BYTES;
constexpr uint32_t kInFlight = BALDUR_DP_AUDIO_IN_FLIGHT;
constexpr uint32_t kFade = 480u;
constexpr int32_t kMaxSlip = GraphState::kMaxSlip;
constexpr uint32_t kCommandMs = 2000u, kDownMs = 250u, kSilentMs = 100u;
constexpr uint32_t kStallMs = 2000u, kKeepMs = 3000u, kRetryMs = 2000u, kGoodMs = 60000u;
constexpr uint32_t kAnswers = 32u;
constexpr uint64_t kNobody = ~0ull, kCleaning = kNobody - 1ull;

static_assert((kRingFrames & (kRingFrames - 1u)) == 0u, "DP audio ring must be power of two");

struct DpAudioPath {
    Sm8750AdspChannel *channel = nullptr;
    void (*wakeLink)(void) = nullptr;
    IOLock *lock = nullptr;
    bool woken = false;

    DpAnswer answers[kAnswers]{};
    volatile uint32_t answerIn = 0, answerOut = 0;

    volatile uint32_t serving = 0, dead = 0, quiet = 0, want = 0, generation = 0;
    volatile uint32_t engine = 0, plug = 0, up = 0;

    BaldurDpMonitorControl *page = nullptr;
    IOBufferMemoryDescriptor *control = nullptr, *ring = nullptr;
    uint32_t *frame = nullptr;
    uint64_t anchor = 0, hz = 0;

    volatile uint32_t *samples = nullptr;
    uint64_t samplesForDsp = 0;
    uint32_t dmaOffset = 0;
    uint32_t handle = 0, plugs = 0;

    GraphState gs{};
    bool silent = false;
    uint64_t next = 0, startedAt = 0, returnedAt = 0, idleAt = 0, retryAt = 0, tellAt = 0;
    uint32_t fade = 0, failedGen = 0, late = 0, peak = 0;
    int16_t work[kFrames + kMaxSlip][2]{};
};

DpAudioPath *gDp = nullptr;

uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

inline void memBarrier() { __asm__ volatile("dsb sy" ::: "memory"); }

void wakeThread()
{
    if (!gDp || !gDp->lock) return;
    IOLockLock(gDp->lock);
    gDp->woken = true;
    IOLockWakeup(gDp->lock, &gDp->woken, true);
    IOLockUnlock(gDp->lock);
}

void napMs(uint32_t ms)
{
    AbsoluteTime until;
    clock_interval_to_deadline(ms, kMillisecondScale, &until);
    IOLockLock(gDp->lock);
    if (!gDp->woken) (void)IOLockSleepDeadline(gDp->lock, &gDp->woken, until, THREAD_UNINT);
    gDp->woken = false;
    IOLockUnlock(gDp->lock);
}

bool isGone() { return __atomic_load_n(&gDp->dead, __ATOMIC_ACQUIRE) != 0u; }

bool isAllowed()
{
    return __atomic_load_n(&gDp->engine, __ATOMIC_SEQ_CST) != 0u &&
           __atomic_load_n(&gDp->quiet, __ATOMIC_SEQ_CST) == 0u && !isGone();
}

uint64_t framesNow()
{
    if (!gDp->hz) return 0;
    const uint64_t host = mach_absolute_time();
    const uint64_t t = host > gDp->anchor ? host - gDp->anchor : 0;
    return (t / gDp->hz) * kRate + ((t % gDp->hz) * kRate) / gDp->hz;
}

bool popAnswer(DpAnswer &out)
{
    const uint32_t idx = gDp->answerOut;
    if (idx == __atomic_load_n(&gDp->answerIn, __ATOMIC_ACQUIRE)) return false;
    out = gDp->answers[idx % kAnswers];
    __atomic_store_n(&gDp->answerOut, idx + 1u, __ATOMIC_RELEASE);
    return true;
}

bool sendPacket(const uint8_t *pkt, uint32_t len)
{
    if (!gDp->channel || !pkt || !len || len > SM8750_ADSP_MAX_MESSAGE) return false;
    if (sm8750_adsp_send(gDp->channel, pkt, len) != 0) return false;
    if (gDp->wakeLink) gDp->wakeLink();
    return true;
}

enum class CmdStatus : uint8_t { Ok, Refused, Timeout, Cut };

void handleWriteDone(const DpAnswer &r);

CmdStatus runCommand(const uint8_t *pkt, uint32_t len, uint32_t opcode, uint32_t minToken, bool closing)
{
    if (isGone() || !sendPacket(pkt, len)) {
        gDp->silent = true;
        return CmdStatus::Timeout;
    }
    uint64_t end = nowMs() + (!closing ? kCommandMs : gDp->silent ? kSilentMs : kDownMs);
    bool cut = false;
    while (!isGone() && nowMs() < end) {
        if (!closing && !cut && !isAllowed()) {
            cut = true;
            const uint64_t sooner = nowMs() + kDownMs;
            if (sooner < end) end = sooner;
        }
        DpAnswer r{};
        if (!popAnswer(r)) {
            napMs(5u);
            continue;
        }
        if (r.opcode == BALDUR_DP_OP_WRITE_DONE) {
            handleWriteDone(r);
            continue;
        }
        if (r.opcode != BALDUR_DP_OP_BASIC_RESULT || r.resultOpcode != opcode ||
            (r.token && r.token < minToken)) {
            continue;
        }
        return r.status == 0u ? CmdStatus::Ok : CmdStatus::Refused;
    }
    gDp->silent = true;
    return cut ? CmdStatus::Cut : CmdStatus::Timeout;
}

void cleanRing()
{
    __atomic_store_n(&gDp->page->consumed, kCleaning, __ATOMIC_SEQ_CST);
    IOSleep(20);
    memset(gDp->frame, 0, kRingFrames * sizeof(uint32_t));
}

void jumpRing(uint64_t from, int64_t ahead)
{
    const uint64_t nowF = framesNow();
    gDp->next = ahead >= 0 ? nowF + uint64_t(ahead) : (nowF > uint64_t(-ahead) ? nowF - uint64_t(-ahead) : 0);
    if (gDp->next > from && gDp->next - from > kRingFrames - GraphState::kLeadMost - 2u * kFrames) {
        cleanRing();
        from = gDp->next = framesNow() + uint64_t(ahead > 0 ? ahead : 0);
    }
    __atomic_store_n(&gDp->page->consumed, gDp->next, __ATOMIC_SEQ_CST);
    memBarrier();
    for (uint64_t t = from; t < gDp->next; ++t) gDp->frame[t & (kRingFrames - 1u)] = 0;
}

void handleWriteDone(const DpAnswer &r)
{
    bool needResync = false;
    const int64_t ahead = int64_t(gDp->next) - int64_t(framesNow());
    if (!gDp->gs.onWriteDone(r.token, r.status, ahead, &needResync)) return;
    gDp->returnedAt = nowMs();
    gDp->page->lead_frames = gDp->gs.leadFrames;
    if (needResync) {
        jumpRing(gDp->next, gDp->gs.target + int64_t(gDp->gs.inFlight) * int64_t(kFrames));
        gDp->fade = kFade;
    }
}

bool submitPiece()
{
    const int32_t slip = gDp->gs.nextSlip();
    const uint32_t take = uint32_t(int32_t(kFrames) + slip);
    const uint32_t slot = gDp->gs.written % kInFlight;
    const uint64_t end = gDp->next + take;

    __atomic_store_n(&gDp->page->consumed, end, __ATOMIC_SEQ_CST);
    memBarrier();
    for (uint32_t i = 0; i < take; ++i) {
        uint32_t *f = &gDp->frame[(gDp->next + i) & (kRingFrames - 1u)];
        const uint32_t v = *f;
        *f = 0;
        gDp->work[i][0] = static_cast<int16_t>(v & 0xffffu);
        gDp->work[i][1] = static_cast<int16_t>(v >> 16);
    }

    volatile uint32_t *to = gDp->samples + (gDp->dmaOffset + slot * kBytes) / 4u;
    for (uint32_t i = 0; i < kFrames; ++i) {
        const uint32_t where = i * (take - 1u);
        const uint32_t k = where / (kFrames - 1u);
        const uint32_t part = where % (kFrames - 1u);
        int32_t x[2];
        for (unsigned c = 0; c < 2u; ++c) {
            const int32_t s0 = gDp->work[k][c];
            const int32_t s1 = gDp->work[part ? k + 1u : k][c];
            x[c] = s0 + ((s1 - s0) * int32_t(part)) / int32_t(kFrames - 1u);
            if (gDp->fade) x[c] = (x[c] * int32_t(kFade - gDp->fade)) / int32_t(kFade);
            const uint32_t loud = uint32_t(x[c] < 0 ? -x[c] : x[c]);
            if (loud > gDp->peak) gDp->peak = loud;
        }
        if (gDp->fade) --gDp->fade;
        to[i] = uint16_t(x[0]) | (uint32_t(uint16_t(x[1])) << 16);
    }
    baldur::dmaClean(const_cast<uint32_t *>(to), kBytes);

    if (__atomic_load_n(&gDp->want, __ATOMIC_ACQUIRE) && gDp->page->written < end &&
        gDp->hz && (mach_absolute_time() - gDp->page->written_host) < (gDp->hz / 10u)) {
        gDp->page->late = ++gDp->late;
    }

    uint8_t pkt[BALDUR_DP_AUDIO_MAX_PACKET];
    const uint32_t len = encodeDpWrite(pkt, sizeof(pkt), BALDUR_DP_AUDIO_PORT, gDp->gs.written,
                                       gDp->samplesForDsp + gDp->dmaOffset + slot * kBytes,
                                       gDp->handle, kBytes);
    if (!sendPacket(pkt, len)) return false;
    gDp->gs.onPieceSent();
    gDp->next = end;
    return true;
}

void runCloseSequence(bool isFault)
{
    gDp->gs.beginClose(isFault);
    uint8_t pkt[BALDUR_DP_AUDIO_MAX_PACKET];
    while (gDp->gs.phase == GraphState::Phase::Closing) {
        uint32_t op = 0, tok = 0;
        const uint32_t len = gDp->gs.nextClosePacket(pkt, sizeof(pkt), &op, &tok);
        if (!len) break;
        const CmdStatus rc = runCommand(pkt, len, op, tok, true);
        gDp->gs.onCloseResult(rc == CmdStatus::Ok || rc == CmdStatus::Refused);
    }
    gDp->silent = false;
}

void haltStream(const char *how, bool isFault)
{
    __atomic_store_n(&gDp->page->consumed, kCleaning, __ATOMIC_SEQ_CST);
    runCloseSequence(isFault);
    gDp->page->running = 0;
    __atomic_store_n(&gDp->up, 0u, __ATOMIC_SEQ_CST);
    DP_AUDIO_LOG("run %u %s: sent=%u back=%u lost=%u bad=%u resync=%u peak=%u%s%s",
                 gDp->gs.runs, how, gDp->gs.sent, gDp->gs.back, gDp->gs.lost, gDp->gs.bad,
                 gDp->gs.resyncs, gDp->peak, gDp->gs.why ? " reason=" : "", gDp->gs.why ? gDp->gs.why : "");
    gDp->peak = 0;
    cleanRing();
    __atomic_store_n(&gDp->page->consumed, kNobody, __ATOMIC_SEQ_CST);
}

bool startStream()
{
    __atomic_store_n(&gDp->up, 1u, __ATOMIC_SEQ_CST);
    if (!isAllowed()) {
        __atomic_store_n(&gDp->up, 0u, __ATOMIC_SEQ_CST);
        return false;
    }
    if (gDp->gs.unsure) {
        gDp->gs.openedMask = gDp->gs.startedMask = 3u;
        runCloseSequence(false);
        gDp->gs.unsure = (gDp->gs.openedMask != 0u);
    }
    gDp->gs.serving = true;
    gDp->gs.engineOn = true;
    gDp->gs.quiet = false;
    gDp->gs.dead = false;
    gDp->gs.want = true;
    if (!gDp->gs.beginOpen()) {
        __atomic_store_n(&gDp->up, 0u, __ATOMIC_SEQ_CST);
        return false;
    }
    gDp->startedAt = nowMs();
    gDp->retryAt = gDp->idleAt = 0;
    gDp->fade = kFade;
    gDp->late = gDp->peak = 0;
    gDp->page->late = 0;

    uint64_t from = __atomic_load_n(&gDp->page->consumed, __ATOMIC_ACQUIRE);
    if (from == kNobody) {
        from = framesNow();
        __atomic_store_n(&gDp->page->consumed, from, __ATOMIC_SEQ_CST);
    }

    uint8_t pkt[BALDUR_DP_AUDIO_MAX_PACKET];
    while (gDp->gs.phase == GraphState::Phase::Opening) {
        if (!isAllowed()) {
            gDp->gs.why = "interrupted while opening";
            haltStream("ended", false);
            return false;
        }
        uint32_t op = 0, tok = 0;
        const uint32_t len = gDp->gs.nextOpenPacket(pkt, sizeof(pkt), &op, &tok);
        if (!len) break;
        const CmdStatus rc = runCommand(pkt, len, op, tok, false);
        if (rc == CmdStatus::Ok) {
            (void)gDp->gs.onOpenResult(0u);
        } else if (rc == CmdStatus::Refused) {
            (void)gDp->gs.onOpenResult(1u);
            haltStream("ABORTED", true);
            return false;
        } else {
            gDp->gs.onOpenTimeout();
            haltStream(rc == CmdStatus::Cut ? "ended" : "ABORTED", rc != CmdStatus::Cut);
            return false;
        }
    }

    jumpRing(from, 0);
    gDp->page->running = 1u;
    gDp->returnedAt = nowMs();
    gDp->tellAt = gDp->returnedAt + 1000u;
    while (gDp->gs.inFlight < kInFlight && submitPiece()) {}
    DP_AUDIO_LOG("run %u streaming (%u pieces queued)", gDp->gs.runs, gDp->gs.inFlight);
    return true;
}

void workerThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "baldur-dp-audio");
    while (!__atomic_load_n(&gDp->serving, __ATOMIC_ACQUIRE) && !isGone()) napMs(60000u);

    while (!isGone()) {
        const uint32_t gen = __atomic_load_n(&gDp->generation, __ATOMIC_ACQUIRE);
        const uint32_t plug = __atomic_load_n(&gDp->plug, __ATOMIC_ACQUIRE);
        const bool wantNow = __atomic_load_n(&gDp->want, __ATOMIC_ACQUIRE) != 0u;
        if (plug != gDp->gs.faultPlug) {
            gDp->gs.faultPlug = plug;
            gDp->gs.faults = 0;
            gDp->failedGen = ~gen;
        }
        if (gDp->gs.phase != GraphState::Phase::Streaming) {
            const bool again = gen != gDp->failedGen || (gDp->retryAt && nowMs() >= gDp->retryAt);
            if (wantNow && isAllowed() && gDp->gs.faults < GraphState::kMaxFaults && again) {
                if (!startStream()) {
                    const bool ours = isAllowed();
                    gDp->failedGen = ours ? gen : ~gen;
                    gDp->retryAt = (ours && gDp->gs.faults < GraphState::kMaxFaults) ? nowMs() + kRetryMs : 0;
                }
                continue;
            }
            napMs(wantNow && gDp->retryAt ? 100u : 60000u);
            continue;
        }

        if (!isAllowed()) {
            gDp->gs.why = isGone() ? "DSP gone" : gDp->quiet ? "system sleep" : "DP engine stopped";
            haltStream("ended", false);
            gDp->failedGen = ~gen;
            continue;
        }

        if (wantNow) {
            gDp->idleAt = 0;
        } else if (!gDp->idleAt) {
            gDp->idleAt = nowMs() + kKeepMs;
        } else if (nowMs() >= gDp->idleAt) {
            haltStream("ended", false);
            gDp->failedGen = ~gen;
            continue;
        }

        bool ok = true;
        for (DpAnswer r{}; popAnswer(r);) {
            if (r.opcode == BALDUR_DP_OP_WRITE_DONE) {
                handleWriteDone(r);
            } else if (r.opcode == BALDUR_DP_OP_BASIC_RESULT &&
                       r.resultOpcode == BALDUR_DP_OP_WRITE && r.status != 0u) {
                gDp->gs.why = "DSP refused PCM piece";
                ok = false;
                break;
            }
        }
        const uint64_t t = nowMs();
        if (ok && t - gDp->returnedAt > kStallMs) {
            gDp->gs.why = gDp->gs.back ? "DSP stalled" : "DP controller did not pull samples";
            ok = false;
        }
        if (!ok) {
            haltStream("ABORTED", true);
            gDp->failedGen = gen;
            gDp->retryAt = gDp->gs.faults < GraphState::kMaxFaults ? nowMs() + kRetryMs : 0;
            continue;
        }
        while (gDp->gs.inFlight < kInFlight && submitPiece()) {}
        if (t - gDp->startedAt > kGoodMs) gDp->gs.faults = 0;
        napMs(5u);
    }

    __atomic_store_n(&gDp->page->plugged, 0u, __ATOMIC_RELEASE);
    gDp->gs.onDead();
    if (gDp->gs.phase == GraphState::Phase::Streaming) {
        gDp->gs.why = "DSP gone";
        haltStream("ABORTED", false);
    }
    __atomic_store_n(&gDp->up, 0u, __ATOMIC_SEQ_CST);
}

IOBufferMemoryDescriptor *allocShared(uint32_t bytes)
{
    IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
        round_page(bytes), PAGE_SIZE);
    if (m && m->getBytesNoCopy()) memset(m->getBytesNoCopy(), 0, m->getCapacity());
    return m;
}

}  // namespace

extern "C" {

bool baldur_dp_audio_enabled(void)
{
    return __atomic_load_n(&gDp, __ATOMIC_ACQUIRE) != nullptr;
}

bool baldur_dp_audio_start(uint32_t audioMode, Sm8750AdspChannel *channel, void (*wakeLink)(void))
{
    uint32_t level = 0;
    if (gDp || !PE_parse_boot_argn("baldur-dp-audio", &level, sizeof(level)) || level == 0u)
        return false;
    if (audioMode < 2u || !channel) {
        DP_AUDIO_LOG("baldur-dp-audio=%u inactive (requires baldur-audio>=2 and ADSP channel)", level);
        return false;
    }
    auto *s = static_cast<DpAudioPath *>(IOMallocZero(sizeof(DpAudioPath)));
    if (!s) return false;
    s->lock = IOLockAlloc();
    s->control = allocShared(sizeof(BaldurDpMonitorControl));
    s->ring = allocShared(kRingFrames * sizeof(uint32_t));
    if (!s->lock || !s->control || !s->ring || !s->control->getBytesNoCopy() || !s->ring->getBytesNoCopy()) {
        OSSafeReleaseNULL(s->ring);
        OSSafeReleaseNULL(s->control);
        if (s->lock) IOLockFree(s->lock);
        IOFree(s, sizeof(DpAudioPath));
        return false;
    }
    s->channel = channel;
    s->wakeLink = wakeLink;
    s->page = static_cast<BaldurDpMonitorControl *>(s->control->getBytesNoCopy());
    s->frame = static_cast<uint32_t *>(s->ring->getBytesNoCopy());
    s->page->consumed = kNobody;
    s->gs.optedIn = true;
    __atomic_store_n(&gDp, s, __ATOMIC_RELEASE);
    DP_AUDIO_LOG("opted in (baldur-dp-audio=%u): waiting for ADSP and DP monitor", level);
    return true;
}

void baldur_dp_audio_prepare(uint64_t anchor, uint64_t hz)
{
    if (!gDp) return;
    gDp->anchor = anchor;
    gDp->hz = hz;
    gDp->page->rate = kRate;
    gDp->page->ring_frames = kRingFrames;
    gDp->page->lead_frames = GraphState::kLead;
    gDp->page->ticks_per_frame_q32 = (hz << 32) / kRate;
    gDp->page->anchor_host = anchor;
    thread_t t = nullptr;
    if (kernel_thread_start(workerThread, nullptr, &t) != KERN_SUCCESS) {
        DP_AUDIO_LOG("failed to spawn worker thread");
        return;
    }
    thread_deallocate(t);
    __atomic_store_n(&gDp->page->magic, BALDUR_DP_MONITOR_MAGIC, __ATOMIC_RELEASE);
}

void baldur_dp_audio_serving(volatile uint32_t *samples, uint64_t dspAddress, uint32_t handle,
                             uint32_t byteOffset, uint32_t byteCapacity)
{
    if (!gDp || !samples || byteCapacity < BALDUR_DP_AUDIO_DMA_BYTES) return;
    gDp->samples = samples;
    gDp->samplesForDsp = dspAddress;
    gDp->dmaOffset = byteOffset;
    gDp->handle = handle;
    __atomic_store_n(&gDp->serving, 1u, __ATOMIC_RELEASE);
    DP_AUDIO_LOG("ADSP serving: %u-frame chunks at %#llx+%#x handle=%#x",
                 kFrames, static_cast<unsigned long long>(dspAddress), byteOffset, handle);
    wakeThread();
}

void baldur_dp_audio_gone(void)
{
    if (!gDp) return;
    __atomic_store_n(&gDp->dead, 1u, __ATOMIC_RELEASE);
    wakeThread();
}

bool baldur_dp_audio_answer_raw(const uint8_t *packet, uint32_t length)
{
    if (!gDp) return false;
    DpAnswer r{};
    if (!parseDpAnswer(packet, length, r) || r.dstPort != BALDUR_DP_AUDIO_PORT) return false;
    const uint32_t in = gDp->answerIn;
    if (in - __atomic_load_n(&gDp->answerOut, __ATOMIC_ACQUIRE) < kAnswers) {
        gDp->answers[in % kAnswers] = r;
        __atomic_store_n(&gDp->answerIn, in + 1u, __ATOMIC_RELEASE);
    }
    wakeThread();
    return true;
}

void baldur_dp_audio_quiet(bool on)
{
    if (!gDp) return;
    __atomic_store_n(&gDp->quiet, on ? 1u : 0u, __ATOMIC_SEQ_CST);
    wakeThread();
    for (unsigned i = 0; on && i < 60u && __atomic_load_n(&gDp->up, __ATOMIC_SEQ_CST); ++i) IOSleep(5);
}

bool baldur_dp_audio_want(bool on)
{
    if (!gDp) return false;
    if (on) {
        uint64_t nobody = kNobody;
        if (__atomic_load_n(&gDp->serving, __ATOMIC_ACQUIRE) && isAllowed()) {
            (void)__atomic_compare_exchange_n(&gDp->page->consumed, &nobody, framesNow(), false,
                                              __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        }
        __atomic_fetch_add(&gDp->generation, 1u, __ATOMIC_ACQ_REL);
    }
    __atomic_store_n(&gDp->want, on ? 1u : 0u, __ATOMIC_RELEASE);
    wakeThread();
    return true;
}

bool baldur_audio_dp_on(const char *name, const char *maker, uint32_t product)
{
    DpAudioPath *p = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!p) return false;
    if (!p->plug) {
        BaldurDpMonitorControl *ctrl = p->page;
        memset(ctrl->name, 0, sizeof(ctrl->name));
        if (name) {
            for (unsigned i = 0; i + 1u < sizeof(ctrl->name) && name[i]; ++i) ctrl->name[i] = name[i];
        }
        for (unsigned i = 0; i < 4u; ++i) ctrl->maker[i] = (i < 3u && maker && maker[i]) ? maker[i] : 0;
        ctrl->product = product;
        if (!++p->plugs) ++p->plugs;
        __atomic_store_n(&p->plug, p->plugs, __ATOMIC_RELEASE);
        if (!p->dead) __atomic_store_n(&ctrl->plugged, p->plugs, __ATOMIC_RELEASE);
        DP_AUDIO_LOG("monitor \"%s\" attached (plug=%u)", ctrl->name, p->plugs);
    }
    __atomic_store_n(&p->engine, 1u, __ATOMIC_SEQ_CST);
    wakeThread();
    return true;
}

bool baldur_audio_dp_off(bool leaves, uint32_t ms)
{
    DpAudioPath *p = __atomic_load_n(&gDp, __ATOMIC_ACQUIRE);
    if (!p) return true;
    const uint64_t from = nowMs();
    __atomic_store_n(&p->engine, 0u, __ATOMIC_SEQ_CST);
    if (leaves) {
        __atomic_store_n(&p->page->plugged, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&p->plug, 0u, __ATOMIC_RELEASE);
    }
    wakeThread();
    while (__atomic_load_n(&p->up, __ATOMIC_SEQ_CST)) {
        if (nowMs() - from >= ms) return false;
        IOSleep(2);
    }
    return true;
}

}  // extern "C"
