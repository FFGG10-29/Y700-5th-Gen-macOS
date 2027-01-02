/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Opt-in DisplayPort Audio over ADSP AudioReach (BaldurAudioDp).
 *
 * Gated behind boot-arg `baldur-dp-audio=1` (default OFF) so default AW88461 speaker + WCD9395
 * mic audio (`baldur-audio=3`) is 100% unaffected unless explicitly opted in.
 *
 * Subgraphs and module IIDs are completely disjoint from SM8850 speaker (0x4006 / 0x4001) and
 * mic (0x4009 / 0x4003), and no PRM clock or hardware block vote is requested:
 *   - Device subgraph 0x4010: LOG (0x60B0) -> DISPLAY_PORT_SINK (0x60B1)
 *   - Stream subgraph 0x400B: WR_SHMEM (0x60A0) -> PCM_DEC (0x60A1) -> PCM_CNV (0x60A2)
 *                             -> VOL (0x60A3) -> MFC (0x60A4) -> LOG (0x60A5) -> 0x60B0
 *   - Dedicated GPR port 0x2003 (never intercepts speaker/mic replies).
 */
#ifndef BALDUR_AUDIO_DP_H
#define BALDUR_AUDIO_DP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_DP_AUDIO_PORT 0x2003u
#define BALDUR_DP_AUDIO_RATE 48000u
#define BALDUR_DP_AUDIO_RING_FRAMES 65536u
#define BALDUR_DP_AUDIO_CHUNK_FRAMES 1024u
#define BALDUR_DP_AUDIO_CHUNK_BYTES (BALDUR_DP_AUDIO_CHUNK_FRAMES * 4u)
#define BALDUR_DP_AUDIO_IN_FLIGHT 8u
#define BALDUR_DP_AUDIO_DMA_BYTES (BALDUR_DP_AUDIO_IN_FLIGHT * BALDUR_DP_AUDIO_CHUNK_BYTES)
#define BALDUR_DP_AUDIO_MAX_PACKET 576u  /* Stream GRAPH_OPEN is 552 bytes (138 words) */

#define BALDUR_DP_SG_STREAM 0x400Bu
#define BALDUR_DP_SG_DEVICE 0x4010u

#define BALDUR_DP_MOD_WR_SHMEM 0x07001000u
#define BALDUR_DP_MOD_PCM_CNV 0x07001003u
#define BALDUR_DP_MOD_PCM_DEC 0x07001005u
#define BALDUR_DP_MOD_MFC 0x07001015u
#define BALDUR_DP_MOD_LOG 0x0700101Au
#define BALDUR_DP_MOD_VOL 0x0700101Bu
#define BALDUR_DP_MOD_DP_SINK 0x07001069u

#define BALDUR_DP_IID_SHMEM 0x60A0u
#define BALDUR_DP_IID_DEC 0x60A1u
#define BALDUR_DP_IID_CNV 0x60A2u
#define BALDUR_DP_IID_VOL 0x60A3u
#define BALDUR_DP_IID_MFC 0x60A4u
#define BALDUR_DP_IID_LOG 0x60A5u
#define BALDUR_DP_IID_DEV_LOG 0x60B0u
#define BALDUR_DP_IID_DEV_SINK 0x60B1u

#define BALDUR_DP_OP_BASIC_RESULT 0x02001005u
#define BALDUR_DP_OP_GRAPH_OPEN 0x01001000u
#define BALDUR_DP_OP_GRAPH_PREPARE 0x01001001u
#define BALDUR_DP_OP_GRAPH_START 0x01001002u
#define BALDUR_DP_OP_GRAPH_STOP 0x01001003u
#define BALDUR_DP_OP_GRAPH_CLOSE 0x01001004u
#define BALDUR_DP_OP_SET_CFG 0x01001006u
#define BALDUR_DP_OP_WRITE 0x0400100Au
#define BALDUR_DP_OP_WRITE_DONE 0x05001004u

enum BaldurDpAudioStep {
    BaldurDpDeviceOpen = 0,
    BaldurDpDeviceLog,
    BaldurDpDeviceLogCode,
    BaldurDpDeviceFormat,
    BaldurDpDevicePrepare,
    BaldurDpDeviceStart,
    BaldurDpStreamOpen,
    BaldurDpStreamDecoder,
    BaldurDpStreamConverter,
    BaldurDpStreamChannels,
    BaldurDpStreamLog,
    BaldurDpStreamLogCode,
    BaldurDpStreamMemory,
    BaldurDpStreamVolume,
    BaldurDpStreamPrepare,
    BaldurDpStreamStart,
    BaldurDpAudioSteps
};

/* Shared memory control page for future HAL plug-in integration. */
#define BALDUR_DP_MONITOR_MAGIC 0x42445041u /* 'BDPA' */
typedef struct BaldurDpMonitorControl {
    uint32_t magic;
    uint32_t plugged;
    uint32_t running;
    uint32_t rate;
    uint32_t ring_frames;
    uint32_t lead_frames;
    uint32_t late;
    uint32_t product;
    uint64_t ticks_per_frame_q32;
    uint64_t anchor_host;
    volatile uint64_t consumed;
    volatile uint64_t written;
    volatile uint64_t written_host;
    char maker[4];
    char name[32];
} BaldurDpMonitorControl;

/* Cross-kext hooks invoked by Sm8750Dp (BaldurDpSound.h).
 * Safe no-ops when baldur-dp-audio=0 (default): _on returns false, _off returns true. */
bool baldur_audio_dp_on(const char *name, const char *maker, uint32_t product);
bool baldur_audio_dp_off(bool leaves, uint32_t ms);

#ifndef BALDUR_AUDIO_DP_HOST
struct Sm8750AdspChannel;
typedef struct ArAnswer_Fwd ArAnswer_Fwd;
/* Kernel integration hooks for BaldurAudio.cpp (all no-ops unless baldur-dp-audio>=1). */
bool baldur_dp_audio_start(uint32_t audioMode, struct Sm8750AdspChannel *channel, void (*wakeLink)(void));
void baldur_dp_audio_prepare(uint64_t anchor, uint64_t hz);
void baldur_dp_audio_serving(volatile uint32_t *samples, uint64_t dspAddress, uint32_t handle,
                             uint32_t byteOffset, uint32_t byteCapacity);
void baldur_dp_audio_gone(void);
bool baldur_dp_audio_answer_raw(const uint8_t *packet, uint32_t length);
void baldur_dp_audio_quiet(bool on);
bool baldur_dp_audio_want(bool on);
bool baldur_dp_audio_enabled(void);
#endif

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus

namespace baldur_dp_audio {

/* ---- Pure portable AudioReach DisplayPort packet encoder (word-exact with iceland/juniorWee) ---- */

namespace detail {

struct Writer {
    uint8_t *p = nullptr;
    uint32_t n = 0;
    uint32_t cap = 0;
    bool bad = false;

    void put8(uint32_t v)
    {
        if (n + 1u > cap) {
            bad = true;
            return;
        }
        p[n++] = static_cast<uint8_t>(v);
    }
    void put16(uint32_t v)
    {
        put8(v);
        put8(v >> 8);
    }
    void put32(uint32_t v)
    {
        put16(v);
        put16(v >> 16);
    }
    void padTo(uint32_t end)
    {
        while (!bad && n < end) put8(0);
    }
    static uint32_t align8(uint32_t v) { return (v + 7u) & ~7u; }
    void set32(uint32_t at, uint32_t v)
    {
        if (at + 4u <= n) {
            p[at] = static_cast<uint8_t>(v);
            p[at + 1] = static_cast<uint8_t>(v >> 8);
            p[at + 2] = static_cast<uint8_t>(v >> 16);
            p[at + 3] = static_cast<uint8_t>(v >> 24);
        }
    }
    void begin(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t dst, uint32_t token, uint32_t opcode)
    {
        p = out;
        n = 0;
        cap = capacity < BALDUR_DP_AUDIO_MAX_PACKET ? capacity : BALDUR_DP_AUDIO_MAX_PACKET;
        bad = (out == nullptr);
        put32(0);
        put32(2u | (3u << 8));  /* dst=ADSP(2), src=APPS(3) */
        put32(port);
        put32(dst);
        put32(token);
        put32(opcode);
    }
    uint32_t finish()
    {
        if (bad) return 0;
        set32(0, (24u / 4u) << 4 | (n << 8));
        return n;
    }
    uint32_t cmdStart()
    {
        const uint32_t at = n;
        put32(0);
        put32(0);
        put32(0);
        put32(0);
        return at;
    }
    void cmdEnd(uint32_t at) { set32(at + 12u, n - at - 16u); }
    uint32_t paramBegin(uint32_t iid, uint32_t id)
    {
        const uint32_t at = n;
        put32(iid);
        put32(id);
        put32(0);
        put32(0);
        return at;
    }
    void paramEnd(uint32_t at)
    {
        padTo(at + align8(n - at));
        set32(at + 8u, n - at - 16u);
    }
    void paramWordsExact(uint32_t iid, uint32_t id, const uint32_t *vals, unsigned count)
    {
        const uint32_t at = paramBegin(iid, id);
        for (unsigned i = 0; i < count; ++i) put32(vals[i]);
        set32(at + 8u, n - at - 16u);
    }
};

struct SgSpec {
    uint32_t id, perf, direction, scenario;
};
struct ModSpec {
    uint32_t module, iid, inputs, outputs;
};
struct LinkSpec {
    uint32_t from, to;
};

inline uint32_t encodeGraphOpen(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token,
                                const SgSpec &sg, const ModSpec *mods, unsigned modCount,
                                const LinkSpec *links, unsigned linkCount)
{
    Writer w;
    w.begin(out, capacity, port, 1u /* APM */, token, BALDUR_DP_OP_GRAPH_OPEN);
    const uint32_t cmd = w.cmdStart();

    uint32_t at = w.paramBegin(1u, 0x08001001u /* PARAM_SG_CONFIG */);
    w.put32(1u);
    w.put32(sg.id);
    w.put32(3u);
    w.put32(0x0800100Eu); w.put32(4u); w.put32(sg.perf);
    w.put32(0x0800100Fu); w.put32(4u); w.put32(sg.direction);
    w.put32(0x08001010u); w.put32(4u); w.put32(sg.scenario);
    w.paramEnd(at);

    at = w.paramBegin(1u, 0x08001000u /* PARAM_CONTAINER_CONFIG */);
    w.put32(1u);
    w.put32(sg.id);
    w.put32(4u);
    w.put32(0x08001011u); w.put32(8u); w.put32(1u); w.put32(0x0B001001u /* GC */);
    w.put32(0x08001012u); w.put32(4u); w.put32(1u /* POS_STREAM */);
    w.put32(0x08001013u); w.put32(4u); w.put32(8192u /* STACK */);
    w.put32(0x08001014u); w.put32(4u); w.put32(2u /* DOMAIN_ADSP */);
    w.paramEnd(at);

    at = w.paramBegin(1u, 0x08001002u /* PARAM_MODULE_LIST */);
    w.put32(1u);
    w.put32(sg.id);
    w.put32(sg.id);
    w.put32(modCount);
    for (unsigned i = 0; i < modCount; ++i) {
        w.put32(mods[i].module);
        w.put32(mods[i].iid);
    }
    w.paramEnd(at);

    at = w.paramBegin(1u, 0x08001003u /* PARAM_MODULE_PROP */);
    w.put32(modCount);
    for (unsigned i = 0; i < modCount; ++i) {
        w.put32(mods[i].iid);
        w.put32(1u);
        w.put32(0x08001015u /* PROP_PORT_INFO */);
        w.put32(8u);
        w.put32(mods[i].inputs);
        w.put32(mods[i].outputs);
    }
    w.paramEnd(at);

    at = w.paramBegin(1u, 0x08001004u /* PARAM_MODULE_CONN */);
    w.put32(linkCount);
    for (unsigned i = 0; i < linkCount; ++i) {
        w.put32(links[i].from);
        w.put32(1u /* OUT_PORT */);
        w.put32(links[i].to);
        w.put32(2u /* IN_PORT */);
    }
    w.paramEnd(at);

    w.cmdEnd(cmd);
    return w.finish();
}

inline void encodePcmOutput(Writer &w, uint32_t iid, uint32_t interleaving)
{
    const uint32_t at = w.paramBegin(iid, 0x08001008u /* PARAM_PCM_OUTPUT */);
    w.put32(1u);           /* fixed point */
    w.put32(0x09001000u);  /* MEDIA_PCM */
    w.put32(20u);          /* (16 + 2 + 3) & ~3 */
    w.put16(16u); w.put16(1u); w.put16(16u); w.put16(15u);
    w.put16(1u); w.put16(interleaving); w.put16(0u); w.put16(2u);
    w.put8(1u); w.put8(2u);  /* FL, FR */
    w.paramEnd(at);
}

inline void encodeMediaFormat(Writer &w, uint32_t iid)
{
    const uint32_t at = w.paramBegin(iid, 0x0800100Cu /* PARAM_MEDIA_FORMAT */);
    const uint32_t body = Writer::align8(12u + 16u + 2u);
    w.put32(1u);
    w.put32(0x09001000u);
    w.put32(body + 16u - 12u);
    w.put32(48000u);
    w.put16(16u); w.put16(1u); w.put16(16u); w.put16(15u); w.put16(1u); w.put16(2u);
    w.put8(1u); w.put8(2u);
    w.paramEnd(at);
}

inline uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

}  // namespace detail

inline uint32_t encodeGraphCommand(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token,
                                   uint32_t opcode, uint32_t sg)
{
    detail::Writer w;
    w.begin(out, capacity, port, 1u, token, opcode);
    const uint32_t cmd = w.cmdStart();
    const uint32_t at = w.paramBegin(1u, 0x08001005u /* PARAM_SG_LIST */);
    w.put32(1u);
    w.put32(sg);
    w.paramEnd(at);
    w.cmdEnd(cmd);
    return w.finish();
}

inline uint32_t encodeDpStep(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token,
                             uint32_t step, uint32_t *opcodeOut)
{
    using namespace detail;
    static constexpr SgSpec kDevSg = {BALDUR_DP_SG_DEVICE, 2u, 1u /* TX */, 1u /* PLAYBACK */};
    static constexpr SgSpec kStmSg = {BALDUR_DP_SG_STREAM, 2u, 2u /* RX */, 1u /* PLAYBACK */};
    static constexpr ModSpec kDevMods[2] = {
        {BALDUR_DP_MOD_LOG, BALDUR_DP_IID_DEV_LOG, 1u, 1u},
        {BALDUR_DP_MOD_DP_SINK, BALDUR_DP_IID_DEV_SINK, 1u, 0u},
    };
    static constexpr LinkSpec kDevLinks[1] = {{BALDUR_DP_IID_DEV_LOG, BALDUR_DP_IID_DEV_SINK}};
    static constexpr ModSpec kStmMods[6] = {
        {BALDUR_DP_MOD_WR_SHMEM, BALDUR_DP_IID_SHMEM, 0u, 1u},
        {BALDUR_DP_MOD_PCM_DEC, BALDUR_DP_IID_DEC, 1u, 1u},
        {BALDUR_DP_MOD_PCM_CNV, BALDUR_DP_IID_CNV, 1u, 1u},
        {BALDUR_DP_MOD_VOL, BALDUR_DP_IID_VOL, 1u, 1u},
        {BALDUR_DP_MOD_MFC, BALDUR_DP_IID_MFC, 1u, 1u},
        {BALDUR_DP_MOD_LOG, BALDUR_DP_IID_LOG, 1u, 1u},
    };
    static constexpr LinkSpec kStmLinks[6] = {
        {BALDUR_DP_IID_SHMEM, BALDUR_DP_IID_DEC},
        {BALDUR_DP_IID_DEC, BALDUR_DP_IID_CNV},
        {BALDUR_DP_IID_CNV, BALDUR_DP_IID_VOL},
        {BALDUR_DP_IID_VOL, BALDUR_DP_IID_MFC},
        {BALDUR_DP_IID_MFC, BALDUR_DP_IID_LOG},
        {BALDUR_DP_IID_LOG, BALDUR_DP_IID_DEV_LOG},
    };

    const uint32_t sg = step < BaldurDpStreamOpen ? BALDUR_DP_SG_DEVICE : BALDUR_DP_SG_STREAM;
    uint32_t op = BALDUR_DP_OP_SET_CFG;
    uint32_t len = 0;

    switch (step) {
        case BaldurDpDeviceOpen:
            op = BALDUR_DP_OP_GRAPH_OPEN;
            len = encodeGraphOpen(out, capacity, port, token, kDevSg, kDevMods, 2u, kDevLinks, 1u);
            break;
        case BaldurDpStreamOpen:
            op = BALDUR_DP_OP_GRAPH_OPEN;
            len = encodeGraphOpen(out, capacity, port, token, kStmSg, kStmMods, 6u, kStmLinks, 6u);
            break;
        case BaldurDpDevicePrepare:
        case BaldurDpStreamPrepare:
            op = BALDUR_DP_OP_GRAPH_PREPARE;
            len = encodeGraphCommand(out, capacity, port, token, op, sg);
            break;
        case BaldurDpDeviceStart:
        case BaldurDpStreamStart:
            op = BALDUR_DP_OP_GRAPH_START;
            len = encodeGraphCommand(out, capacity, port, token, op, sg);
            break;
        default: {
            static constexpr uint32_t kOn[1] = {1u};
            static constexpr uint32_t kDevTap[3] = {0x19abu, 1u, 0u};
            static constexpr uint32_t kStmTap[3] = {0x19afu, 1u, 0u};
            static constexpr uint32_t kMfc[3] = {48000u, 16u | (2u << 16), 1u | (2u << 16)};
            static constexpr uint32_t kVolFull[1] = {8192u};  /* Q13 0 dB */
            static constexpr uint32_t kDpIntf[4] = {0u, 0u, 0u, 0u};
            Writer w;
            w.begin(out, capacity, port, step == BaldurDpStreamMemory ? BALDUR_DP_IID_SHMEM : 1u,
                    token, BALDUR_DP_OP_SET_CFG);
            const uint32_t cmd = w.cmdStart();
            switch (step) {
                case BaldurDpDeviceLog:
                    w.paramWordsExact(BALDUR_DP_IID_DEV_LOG, 0x08001026u, kOn, 1u);
                    break;
                case BaldurDpDeviceLogCode:
                    w.paramWordsExact(BALDUR_DP_IID_DEV_LOG, 0x08001031u, kDevTap, 3u);
                    break;
                case BaldurDpDeviceFormat: {
                    uint32_t at = w.paramBegin(BALDUR_DP_IID_DEV_SINK, 0x08001017u);
                    w.put32(48000u); w.put16(16u); w.put16(2u); w.put32(1u);
                    w.paramEnd(at);
                    at = w.paramBegin(BALDUR_DP_IID_DEV_SINK, 0x08001018u);
                    w.put32(1u);
                    w.paramEnd(at);
                    w.paramWordsExact(BALDUR_DP_IID_DEV_SINK, 0x08001154u, kDpIntf, 4u);
                    break;
                }
                case BaldurDpStreamDecoder:
                    encodePcmOutput(w, BALDUR_DP_IID_DEC, 1u /* INTERLEAVED */);
                    break;
                case BaldurDpStreamConverter:
                    encodePcmOutput(w, BALDUR_DP_IID_CNV, 3u /* DEINTERLEAVED_UNPACKED */);
                    break;
                case BaldurDpStreamChannels:
                    w.paramWordsExact(BALDUR_DP_IID_MFC, 0x08001024u, kMfc, 3u);
                    break;
                case BaldurDpStreamLog:
                    w.paramWordsExact(BALDUR_DP_IID_LOG, 0x08001026u, kOn, 1u);
                    break;
                case BaldurDpStreamLogCode:
                    w.paramWordsExact(BALDUR_DP_IID_LOG, 0x08001031u, kStmTap, 3u);
                    break;
                case BaldurDpStreamMemory:
                    encodeMediaFormat(w, BALDUR_DP_IID_SHMEM);
                    break;
                case BaldurDpStreamVolume:
                    w.paramWordsExact(BALDUR_DP_IID_VOL, 0x08001035u, kVolFull, 1u);
                    break;
                default:
                    return 0;
            }
            w.cmdEnd(cmd);
            len = w.finish();
            break;
        }
    }
    if (opcodeOut) *opcodeOut = op;
    return len;
}

inline uint32_t encodeDpWrite(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token,
                              uint64_t address, uint32_t handle, uint32_t bytes)
{
    detail::Writer w;
    w.begin(out, capacity, port, BALDUR_DP_IID_SHMEM, token, BALDUR_DP_OP_WRITE);
    w.put32(static_cast<uint32_t>(address));
    w.put32(static_cast<uint32_t>(address >> 32));
    w.put32(handle);
    w.put32(bytes);
    w.put32(0u);
    w.put32(0u);
    w.put32(0xff00u /* NO_TIME_STAMP */);
    w.put32(0u);
    w.put32(0u);
    w.put32(0u);
    w.put32(0u);
    return w.finish();
}

struct DpAnswer {
    uint32_t opcode = 0, token = 0, srcPort = 0, dstPort = 0;
    uint32_t resultOpcode = 0, status = 0, handle = 0;
    uint64_t address = 0;
};

inline bool parseDpAnswer(const uint8_t *in, uint32_t length, DpAnswer &a)
{
    a = {};
    if (!in || length < 24u) return false;
    const uint32_t w0 = detail::le32(in);
    const uint32_t hdr = ((w0 >> 4) & 0xfu) * 4u;
    const uint32_t sz = w0 >> 8;
    if ((w0 & 0xfu) != 0u || hdr < 24u || sz < hdr || sz > length) return false;
    a.srcPort = detail::le32(in + 8u);
    a.dstPort = detail::le32(in + 12u);
    a.token = detail::le32(in + 16u);
    a.opcode = detail::le32(in + 20u);
    const uint8_t *d = in + hdr;
    const uint32_t n = sz - hdr;
    if (a.opcode == BALDUR_DP_OP_BASIC_RESULT) {
        if (n < 8u) return false;
        a.resultOpcode = detail::le32(d);
        a.status = detail::le32(d + 4u);
        return true;
    }
    if (a.opcode == BALDUR_DP_OP_WRITE_DONE) {
        if (n < 16u) return false;
        a.address = detail::le32(d) | (uint64_t(detail::le32(d + 4u)) << 32);
        a.handle = detail::le32(d + 8u);
        a.status = detail::le32(d + 12u);
        return true;
    }
    return false;
}

/* ---- Portable ADSP DP audio graph & clock-slip state machine (host-tested in dp_sound_host.cpp) ---- */

struct GraphState {
    static constexpr uint32_t kMaxFaults = 3u;
    static constexpr uint32_t kFrames = BALDUR_DP_AUDIO_CHUNK_FRAMES;
    static constexpr uint32_t kInFlight = BALDUR_DP_AUDIO_IN_FLIGHT;
    static constexpr uint32_t kWindow = 47u;  /* ~1 s of 1024-frame chunks at 48 kHz */
    static constexpr uint32_t kSettle = 2u * kInFlight;
    static constexpr int32_t kMaxSlip = 4;
    static constexpr int64_t kNear = 96;
    static constexpr int64_t kLost = 1536;
    static constexpr int64_t kNever = -(1ll << 60);
    static constexpr uint32_t kLead = 14400u, kLeadMost = 24000u;

    enum class Phase : uint8_t { Idle, Opening, Streaming, Closing };

    bool optedIn = false;      /* true ONLY when boot-arg baldur-dp-audio >= 1 */
    bool serving = false;
    bool dead = false;
    bool quiet = false;
    bool engineOn = false;
    bool want = false;
    bool unsure = false;
    bool measured = false;

    Phase phase = Phase::Idle;
    uint32_t openedMask = 0;   /* bit 0 = device (0x4010), bit 1 = stream (0x400b) */
    uint32_t startedMask = 0;
    uint32_t plugGen = 0;
    uint32_t faultPlug = 0;
    uint32_t faults = 0;
    uint32_t runs = 0;
    uint32_t token = 0;
    uint32_t step = 0;
    uint32_t closeStep = 0;    /* 0=stm stop, 1=stm close, 2=dev stop, 3=dev close */

    uint32_t written = 0, inFlight = 0, sent = 0, back = 0, lost = 0, bad = 0, strays = 0, resyncs = 0;
    int64_t target = kFrames / 2, most = kNever, slipped = 0;
    uint32_t window = 0, row = 0, settle = kSettle;
    int32_t slips = 0, share = 0;
    uint32_t leadFrames = kLead;
    const char *why = nullptr;

    bool allowed() const { return optedIn && serving && engineOn && !quiet && !dead; }

    bool canStart() const
    {
        return phase == Phase::Idle && want && allowed() && faults < kMaxFaults;
    }

    void onPlug(bool connected)
    {
        if (connected) {
            if (!++plugGen) ++plugGen;
            if (plugGen != faultPlug) {
                faultPlug = plugGen;
                faults = 0;
            }
            engineOn = true;
        } else {
            engineOn = false;
        }
    }

    void onQuiet(bool on) { quiet = on; }
    void onDead() { dead = true; }

    // Begin opening the 16-step DP audio graph sequence (returns false if not allowed or locked out).
    bool beginOpen()
    {
        if (!canStart()) return false;
        ++runs;
        why = nullptr;
        phase = Phase::Opening;
        step = 0;
        inFlight = sent = back = lost = bad = strays = resyncs = 0;
        slipped = 0;
        target = kFrames / 2;
        slips = share = 0;
        window = row = 0;
        settle = kSettle;
        most = kNever;
        measured = false;
        return true;
    }

    // Encode next step packet while in Opening phase; returns byte length (0 if done/not opening).
    uint32_t nextOpenPacket(uint8_t *out, uint32_t cap, uint32_t *opcodeOut, uint32_t *tokenOut)
    {
        if (phase != Phase::Opening || step >= BaldurDpAudioSteps) return 0;
        const uint32_t tok = ++token;
        uint32_t op = 0;
        const uint32_t len = encodeDpStep(out, cap, BALDUR_DP_AUDIO_PORT, tok, step, &op);
        const uint32_t bit = step < BaldurDpStreamOpen ? 1u : 2u;
        if (op == BALDUR_DP_OP_GRAPH_OPEN) openedMask |= bit;
        if (op == BALDUR_DP_OP_GRAPH_START) startedMask |= bit;
        if (opcodeOut) *opcodeOut = op;
        if (tokenOut) *tokenOut = tok;
        return len;
    }

    // Feed a BASIC_RESULT for the current Opening step.
    bool onOpenResult(uint32_t status)
    {
        if (phase != Phase::Opening) return false;
        if (status != 0u) {
            unsure = true;
            why = "the DSP refuses a step";
            beginClose(true);
            return false;
        }
        ++step;
        if (step >= BaldurDpAudioSteps) {
            phase = Phase::Streaming;
        }
        return true;
    }

    void onOpenTimeout()
    {
        if (phase != Phase::Opening) return;
        unsure = true;
        why = "the DSP does not answer a step";
        beginClose(true);
    }

    // Transition to ordered teardown (stream stop -> stream close -> device stop -> device close).
    void beginClose(bool isFault)
    {
        if (isFault && allowed() && faults < kMaxFaults) ++faults;
        if (dead) {
            openedMask = startedMask = 0;
            inFlight = 0;
            phase = Phase::Idle;
            return;
        }
        phase = Phase::Closing;
        closeStep = 0;
        inFlight = 0;
    }

    // Encode next teardown command in strict reverse order; returns 0 when completely closed.
    uint32_t nextClosePacket(uint8_t *out, uint32_t cap, uint32_t *opcodeOut, uint32_t *tokenOut)
    {
        if (phase != Phase::Closing) return 0;
        while (closeStep < 4u) {
            const uint32_t idx = closeStep;
            const bool need = (idx == 0u && (startedMask & 2u)) ||
                              (idx == 1u && (openedMask & 2u)) ||
                              (idx == 2u && (startedMask & 1u)) ||
                              (idx == 3u && (openedMask & 1u));
            if (!need) {
                ++closeStep;
                continue;
            }
            const uint32_t op = (idx == 0u || idx == 2u) ? BALDUR_DP_OP_GRAPH_STOP : BALDUR_DP_OP_GRAPH_CLOSE;
            const uint32_t sg = idx < 2u ? BALDUR_DP_SG_STREAM : BALDUR_DP_SG_DEVICE;
            const uint32_t tok = ++token;
            if (opcodeOut) *opcodeOut = op;
            if (tokenOut) *tokenOut = tok;
            return encodeGraphCommand(out, cap, BALDUR_DP_AUDIO_PORT, tok, op, sg);
        }
        phase = Phase::Idle;
        return 0;
    }

    void onCloseResult(bool answered)
    {
        if (phase != Phase::Closing) return;
        if (answered) {
            if (closeStep == 0u) startedMask &= ~2u;
            else if (closeStep == 1u) openedMask &= ~2u;
            else if (closeStep == 2u) startedMask &= ~1u;
            else if (closeStep == 3u) openedMask &= ~1u;
        } else {
            unsure = true;
        }
        ++closeStep;
        if (closeStep >= 4u) {
            startedMask &= openedMask;
            phase = Phase::Idle;
        }
    }

    // Track one submitted write piece and return frame slip (-4..+4) spread across the 1 s window.
    int32_t nextSlip()
    {
        if (!slips) return 0;
        share += slips;
        const int32_t s = share / int32_t(kWindow);
        share -= s * int32_t(kWindow);
        slipped += s;
        return s;
    }

    void onPieceSent()
    {
        ++written;
        ++inFlight;
        ++sent;
    }

    // Handle WRITE_DONE reply; returns true if accepted, false if stray/not streaming.
    bool onWriteDone(uint32_t tok, uint32_t status, int64_t aheadFrames, bool *needResync = nullptr)
    {
        if (needResync) *needResync = false;
        if (phase != Phase::Streaming) return false;
        const uint32_t age = written - tok;
        if (!age || age > inFlight) {
            ++strays;
            return false;
        }
        lost += inFlight - age;
        inFlight = age - 1u;
        ++back;
        if (status != 0u) ++bad;

        const int64_t distance = aheadFrames - int64_t(inFlight) * int64_t(kFrames);
        if (aheadFrames < 0 || (measured && distance > target + kLost)) {
            slips = share = 0;
            window = row = 0;
            most = kNever;
            ++resyncs;
            if (needResync) *needResync = true;
            return true;
        }
        if (settle) {
            --settle;
            return true;
        }
        if (distance > most) most = distance;
        row = distance < target - kLost ? row + 1u : 0u;
        if (++window < kWindow && row < 5u) return true;
        const int64_t off = most - target;
        if (off > kLost || off < -kLost) {
            slips = share = 0;
            window = row = 0;
            most = kNever;
            ++resyncs;
            if (needResync) *needResync = true;
            return true;
        }
        window = row = 0;
        most = kNever;
        if (!measured) {
            measured = true;
            target += off;
            const int64_t lead = target + int64_t(kInFlight + 2u) * int64_t(kFrames);
            leadFrames = uint32_t(lead < int64_t(kLead) ? kLead : lead > int64_t(kLeadMost) ? kLeadMost : lead);
            return true;
        }
        const int64_t limit = int64_t(kMaxSlip) * int64_t(kWindow);
        slips = int32_t(off <= kNear && off >= -kNear ? 0 : off > limit ? -limit : off < -limit ? limit : -off);
        share = 0;
        return true;
    }
};

}  // namespace baldur_dp_audio

#endif  /* __cplusplus */
#endif  /* BALDUR_AUDIO_DP_H */
