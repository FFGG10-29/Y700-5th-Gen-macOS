// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "BaldurVTSession.h"
#include "../../../drivers/common/log/LogLine.h"
#include "../../../drivers/soc/video/vt/Sm8750VideoCaps.h"
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <unistd.h>

namespace baldur {
using namespace std::chrono_literals;
using View = std::string_view;
namespace caps = sm8750video::caps;

const char *name(Phase phase)
{
    static const char *const names[] = {
        "preflight", "encode", "open", "submit", "drain", "close", "malformed", "complete"
    };
    return names[static_cast<unsigned>(phase)];
}

Clock::time_point deadline(Phase phase, Clock::time_point start, Clock::time_point cycle)
{
    // Probe workload budgets, independent of firmware timeouts.
    constexpr std::chrono::seconds limits[] = {12min, 60s, 10s, 45s, 15s, 10s, 5s, 12min};
    auto end = start + limits[static_cast<unsigned>(phase)];
    return cycle == Clock::time_point{} ? end : std::min(end, cycle + 30s);
}

Watchdog::Watchdog() : timer([this] {
    std::unique_lock lock(mutex);
    while (!done) {
        changed.wait_until(lock, end);
        if (!done)
            check();
    }
}) {}

void Watchdog::check() const
{
    if (Clock::now() < end)
        return;
    constexpr char observations[] = ",\"observations\":{\"AC2\":{\"pass\":true,\"error\":\"none\"},"
                                    "\"AC3\":{\"pass\":false,\"error\":\"timeout\"}}";
    char message[128 + sizeof observations];
    int n = snprintf(message, sizeof message, "{\"error\":\"timeout\",\"phase\":\"%s\"%s}\n",
                     name(phase), fullClipsComplete ? observations : "");
    (void)write(STDOUT_FILENO, message, n);
    _exit(124);
}

void Watchdog::arm(Phase next, Clock::time_point cycle, Clock::time_point start)
{
    std::lock_guard lock(mutex);
    check(); // Also enforce the old deadline if the caller beat the timer to the lock.
    phase = next;
    end = std::min(overall, deadline(phase, start, cycle));
    changed.notify_one();
    fprintf(stderr, "BALDUR_PHASE %s\n", name(phase));
}

void Watchdog::markFullClipsComplete()
{
    std::lock_guard lock(mutex);
    check();
    fullClipsComplete = true;
}

Watchdog::~Watchdog()
{
    {
        std::lock_guard lock(mutex);
        check();
        done = true;
        changed.notify_one();
    }
    timer.join();
}

static bool starts(View s, View prefix) { return s.substr(0, prefix.size()) == prefix; }
static bool has(View s, View part) { return s.find(part) != View::npos; }

// Match entire driver records. %08x fields must be hex even for digit-only SIDs,
// whereas VTHost's %u worker and dsta identifiers are decimal.
static bool take(View &s, View text)
{
    if (!starts(s, text))
        return false;
    s.remove_prefix(text.size());
    return true;
}

template<class T>
static std::enable_if_t<std::is_integral_v<T>, bool> take(View &s, T &number)
{
    auto r = std::from_chars(s.data(), s.data() + s.size(), number);
    if (r.ec != std::errc{})
        return false;
    s.remove_prefix(r.ptr - s.data());
    return true;
}

struct Hex { uint32_t &value; };
static bool take(View &s, Hex hex)
{
    if (s.size() < 8)
        return false;
    auto r = std::from_chars(s.data(), s.data() + 8, hex.value, 16);
    if (r.ec != std::errc{} || r.ptr != s.data() + 8)
        return false;
    s.remove_prefix(8);
    return true;
}

struct Word { View &value; };
static bool take(View &s, Word word)
{
    word.value = s.substr(0, s.find(' '));
    s.remove_prefix(word.value.size());
    return !word.value.empty();
}

template<class... T>
static bool fields(View s, T &&...parts)
{
    return (take(s, parts) && ...) && s.empty();
}

std::optional<Stats> Stats::parse(View s)
{
    Stats v{};
    if (!fields(s, "dec=", v.decOk, "/", v.decErr, " frames=", v.frames, " enc=", v.encOk,
                "/", v.encErr, " enc-frames=", v.encoded, " zc-hits=", v.hits, " last[sid=",
                Hex{v.sid}, " rc=", v.rc, " c=", v.codec, " ", v.width, "x", v.height,
                " N=", v.n, " dec=", v.decoded, " etype=", Hex{v.etype}, "]"))
        return {};
    return v;
}

bool Stats::advanced(const Stats &b, uint32_t sessions, uint32_t pictures) const
{
    return decOk >= b.decOk && decOk - b.decOk == sessions && decErr == b.decErr &&
           frames >= b.frames && frames - b.frames == pictures && encOk == b.encOk &&
           encErr == b.encErr && encoded == b.encoded && hits >= b.hits;
}

static std::string lower(View s)
{
    std::string text(s);
    for (auto &c : text)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return text;
}

static bool lost(View s)
{
    return has(s, "truncated") || has(s, "messages dropped") || has(s, "dropped messages") ||
           has(s, "messages lost") || has(s, "lost messages") || has(s, "log loss") ||
           has(s, "log gap") || has(s, "buffer overflow") || has(s, "log wrapped");
}

// XNU log_dmesg returns a circular snapshot without a sequence number.
// Accept a verbatim append or preserve the entire suffix from the most
// recent reservation, including its unique SID + mach_absolute_time stamp
// (Sm8750Video.cpp:170–174,1225–1227). Generic repeated lines cannot anchor it.
static size_t join(View old, View now)
{
    if (old.empty())
        return now.size();
    const bool append = starts(now, old);
    if (append && now.find(old, 1) != View::npos)
        return View::npos;
    constexpr View prefix = "Sm8750Video: V9g native open session ";
    size_t pos = old.rfind(prefix);
    if (pos == View::npos)
        return append ? old.size() : View::npos;
    View anchor = old.substr(pos);
    View stamp = anchor.substr(0, anchor.find('\n'));
    uint32_t id;
    uint64_t uptime;
    if (!fields(stamp, prefix, Hex{id}, " uptime-us ", uptime) || !id || !uptime ||
        old.find(stamp) != pos)
        return View::npos;
    size_t at = now.find(stamp);
    if (at == View::npos || now.find(stamp, at + 1) != View::npos)
        return View::npos;
    size_t end = at + anchor.size();
    return end <= old.size() && old.substr(old.size() - end) == now.substr(0, end)
               ? end : View::npos;
}

std::string Cursor::advance(std::string next, std::vector<std::string> &records)
{
    records.clear();
    if (next.size() < 2 || next.back() != '\n' || has(next, "\r") || next.find('\0') != View::npos)
        return "log_truncated";
    size_t offset = join(previous, next);
    if (offset == View::npos)
        return "log_continuity";
    View delta(next.data() + offset, next.size() - offset);
    std::string continuation;
    while (!delta.empty()) {
        View line = delta.substr(0, delta.find('\n'));
        delta.remove_prefix(line.size() + 1);
        auto text = lower(line);
        if (lost(text))
            return "log_loss";
        auto start = line.find("Sm8750Video");
        if (start == View::npos) {
            continuation.clear();
            if ((has(text, "iris") || has(text, "video")) &&
                (has(text, "fault") || has(text, "fatal") || has(text, "quarantin") ||
                 has(text, "abnormal reset") || has(text, "watchdog") || has(text, "core error")))
                return "core_error";
            continue;
        }
        line.remove_prefix(start);
        size_t colon = line.find(": ");
        if (colon == View::npos || line.size() > baldur_log::kMaxLine ||
            line.find("Sm8750Video", 1) != View::npos)
            return "log_truncated";
        View prefix = line.substr(0, colon + 2);
        View body = line.substr(prefix.size());
        // Exactly kMaxLine is also a legal final record. Only a matching
        // continuation prefix joins two physical lines (LogLine.h:66–80).
        if (take(body, baldur_log::kContinuation)) {
            if (continuation.empty() || prefix != continuation)
                return "log_truncated";
            records.back().append(body);
        } else {
            records.emplace_back(line);
        }
        continuation = line.size() == baldur_log::kMaxLine ? std::string(prefix) : "";
    }
    previous = std::move(next);
    return {};
}

static bool unhealthy(View line)
{
    std::string s = lower(line);
    if ((starts(s, "sm8750video: power: sm8850 pll opp ") ||
         starts(s, "sm8750video: power: pll0 opp ")) && has(s, " latch/lock failed (mode "))
        return true;
    // Sm8750MmVotes.h:188–195 can report loss of the vote lock even on a successful send.
    if (starts(s, "sm8750video: rpmh: ") &&
        (has(s, ", failed after ") || has(s, ": nothing sent (") ||
         has(s, "lock was lost to ") || has(s, ": nothing voted")))
        return true;
    for (auto marker : {"first-error", "session-error", "resident-layout-rejected", "native-failure",
                        "quarantin", "no-reopen", "v6f ", "failed at stage", "failure raw:",
                        "cycle refused", "fatal", "core error", "system error", "abnormal reset",
                        "abnormal-reset", "unexpected reset", "core reset", "firmware reset",
                        "firmware error", "cleanup stopped", "tlb failure", "reboot-required",
                        "attach refused", " refused to pid ", "v11 sleep deferred ",
                        "progress-timeout fallback", " stuck (status",
                        "dfrm rejected", "progress timeout", "retained-until-pas"})
        if (has(s, marker))
            return true;
    // Successful boot diagnostics also contain 'fault-bits 00000000' and 'watchdog 0'.
    for (auto marker : {"fault-bits 00000000", "watchdog 0", "close-error 0", "close-status 0"}) {
        auto pos = s.find(marker);
        if (pos != View::npos && (pos + strlen(marker) == s.size() || s[pos + strlen(marker)] == ' '))
            s.erase(pos, strlen(marker));
    }
    return has(s, " fault") || has(s, "watchdog") || has(s, "close-error") ||
           has(s, "close-status") || has(s, "reset failed") || has(s, "error recovery");
}

// Other native records are optional corroboration. A conflicting owner in
// any of them invalidates the single-owner join, even with a perfect close.
static bool conflictingOwner(View line, uint32_t sid, int pid)
{
    if (take(line, "Sm8750VideoVT V9c: owner pid ")) {
        int owner;
        return !take(line, owner) || owner != pid || !take(line, " name ") ||
               !has(line, " source owning-task");
    }
    uint32_t id;
    if (take(line, "Sm8750VideoVT: ")) {
        if (take(line, "zerocopy bound session")) {
            int slot;
            uint32_t iova, bytes;
            return !sid || !fields(line, " ", id, " slot ", slot, " iova ", Hex{iova}, " bytes ", bytes) || id != sid;
        }
        if (take(line, "copy stats session")) {
            uint64_t frames, total, max, irqs, wakeups, zcFrames, refusals;
            View lastRefusal;
            return !sid || !fields(line, " ", id, " frames ", frames, " total-us ", total, " max-us ", max,
                                   " irqs ", irqs, " wakeups ", wakeups, " zc-frames ", zcFrames,
                                   " zc-refused ", refusals, " last-refusal ", Word{lastRefusal}) || id != sid;
        }
        if (take(line, "zerocopy copy-fallback")) {
            View reason;
            if (!sid || !take(line, " ") || !take(line, Word{reason}) ||
                !take(line, " session ") || !take(line, id) || id != sid)
                return true;
            int error;
            if (reason == "dbuf-unavailable") {
                uint32_t surface;
                return !fields(line, " err ", error, " surf ", surface);
            }
            uint32_t surface, format, nativeFormat, stride, uv, left, top;
            uint64_t offset0, stride0, offset1, stride1;
            return !fields(line, " sid ", surface, " fmt ", Hex{format}, "/", Hex{nativeFormat},
                           " p0 ", offset0, "/", stride0, " p1 ", offset1, "/", stride1,
                           " want ", stride, "/", uv, " crop ", left, "/", top, " bindRc ", error);
        }
        return false;
    }
    if (!take(line, "Sm8750Video: "))
        return false;
    if (starts(line, "V4 TX stage ") || starts(line, "V4 RX pass ")) {
        uint32_t pass, stage, header, packet, type, port, flags, size, words;
        if (take(line, "V4 TX stage "))
            return !sid || !fields(line, stage, " session ", Hex{id}, " header ", header, " packet ", packet,
                                   " type ", Hex{type}, " port ", port, " flags ", Hex{flags},
                                   " payload ", size, " words ", words) || id != sid;
        return !sid || !fields(line, "V4 RX pass ", pass, " stage ", stage, " session ", Hex{id},
                               " header ", header, " packet ", packet, " type ", Hex{type},
                               " port ", port, " flags ", Hex{flags}, " bytes ", size) || id != sid;
    }
    if (take(line, "V6 resume session"))
        return !sid || !fields(line, " ", Hex{id}, " BITSTREAM RAW cause DRAIN") || id != sid;
    if (take(line, "V5 native EBD session")) {
        uint64_t token;
        uint32_t count;
        return !sid || !fields(line, " ", Hex{id}, " token ", token, " owned-input 1 count ", count) || id != sid;
    }
    if (take(line, "V5 native FBD session")) {
        uint64_t token;
        uint32_t index, iova, bytes;
        View hash;
        return !sid || !fields(line, " ", Hex{id}, " token ", token, " index ", index,
                               " iova ", Hex{iova}, " bytes ", bytes, " active 115200 SHA256 ", Word{hash}) ||
               id != sid || hash.size() != 64 || hash.find_first_not_of("0123456789abcdef") != View::npos;
    }
    for (auto prefix : {"V9c cycle begin reason session-format session ", "V9h session start ",
                        "V6 persistent OPEN ready session ", "V6 ownership session ",
                        "V4 CLOSE success 1 session "}) {
        if (take(line, prefix))
            return !sid || !take(line, Hex{id}) || id != sid || (!line.empty() && line.front() != ' ');
    }
    return false;
}

std::string Trial::observe(View line, Phase phase)
{
    const auto *info = caps::findByFourcc(clip.codec);
    if (!info || pid <= 0)
        return "client";
    const bool closing = phase == Phase::close;
    uint32_t id, codec, width, height, profile, level, value;
    uint64_t request;
    int client;
    if (starts(line, "Sm8750VideoVT V11: +dec")) {
        if (step != Step::idle || phase == Phase::preflight || closing ||
            !fields(line, "Sm8750VideoVT V11: +dec selected ", info->vtId,
                    " codec ", Hex{codec}, " pid ", client) || codec != clip.codec || client != pid)
            return "decoder_owner";
        step = Step::selected;
    } else if (starts(line, "Sm8750VideoVT V5b: format dsta")) {
        uint32_t bytes, declared, extensions, atoms, zero, config;
        if (step != Step::selected || closing ||
            !fields(line, "Sm8750VideoVT V5b: format dsta request ", request, " pid ", client,
                    " fds-type 3d666473 bytes ", bytes, " declared ", declared, " codec ", Hex{codec},
                    " size ", width, "x", height, " extensions ", extensions, " atoms ", atoms,
                    " terminal-zero4 ", zero, " avcC ", config, " decision accept") ||
            client != pid || codec != clip.codec || width != kClipWidth || height != kClipHeight ||
            !bytes || declared != bytes || zero > 1 || extensions != atoms + 4ull * zero ||
            !config || config > atoms || extensions > bytes)
            return "format_owner";
        step = Step::format;
    } else if (starts(line, "Sm8750Video: V5 native reserve")) {
        if (step != Step::format || closing ||
            !fields(line, "Sm8750Video: V5 native reserve result 0 session ", Hex{id},
                    " firmware-open ", value) || value > 1 || !id)
            return "reserve";
        sid = id;
        step = Step::reserved;
    } else if (starts(line, "Sm8750Video: V9g native open")) {
        uint64_t uptime;
        if (step != Step::reserved || closing ||
            !fields(line, "Sm8750Video: V9g native open session ", Hex{id}, " uptime-us ", uptime) ||
            id != sid || !uptime)
            return "native_open";
        step = Step::opened;
    } else if (starts(line, "Sm8750Video: V11 session arena leased")) {
        uint32_t backing, layout, dpb, raw;
        if (step != Step::opened || closing ||
            !fields(line, "Sm8750Video: V11 session arena leased session ", Hex{id},
                    " codec ", Hex{codec}, " backing ", backing, " layout ", layout,
                    " dpb ", dpb, " raw ", raw, " resident ", value) ||
            id != sid || codec != clip.codec || !backing || backing != layout || value > 1)
            return "arena_lease";
        residentLease = value != 0;
        step = Step::leased;
    } else if (starts(line, "Sm8750Video: V9j eager-session input-ready")) {
        if (step != Step::leased || closing ||
            !fields(line, "Sm8750Video: V9j eager-session input-ready session ", Hex{id},
                    " status 0 elapsed-us ", request, " before-dsta-reply 1 ETB 0") || id != sid)
            return "input_ready";
        step = Step::ready;
    } else if (starts(line, "Sm8750VideoVT V11: dsta")) {
        if (step != Step::ready || closing ||
            !fields(line, "Sm8750VideoVT V11: dsta native session ", id, " ", width, "x", height,
                    " codec ", Hex{codec}, " profile ", profile, " level ", level, " depth 8") ||
            id != sid || width != kClipWidth || height != kClipHeight || codec != clip.codec ||
            profile != clip.profile || level != clip.level)
            return "native_start";
        step = Step::started;
    } else if (starts(line, "Sm8750Video: V5 transaction caller-input")) {
        uint64_t token;
        uint32_t bytes;
        if (!frames || step != Step::started || phase != Phase::drain ||
            !fields(line, "Sm8750Video: V5 transaction caller-input session ", Hex{id}, " token ", token,
                    " bytes ", bytes, " embedded-fixture 0") || id != sid || !bytes)
            return "caller_input";
        step = Step::submitting;
    } else if (starts(line, "Sm8750Video: V11 native first-input")) {
        if (!frames || step != Step::submitting || phase != Phase::drain ||
            !fields(line, "Sm8750Video: V11 native first-input session ", Hex{id},
                    " status 0 elapsed-us ", request, " output-ready 1") || id != sid)
            return "first_input";
        step = Step::input;
    } else if (!frames && starts(line, "Sm8750VideoVT: dfrm rejected")) {
        int64_t token;
        uint32_t bytes;
        if (step != Step::started || phase != Phase::malformed ||
            !fields(line, "Sm8750VideoVT: dfrm rejected pid ", client, " request ", request,
                    " token ", token, " flags ", value, " bytes ", bytes,
                    " decision sample-not-qualified status -12909") || client != pid ||
            value != kMalformedDecodeFlags || bytes != sizeof(kMalformedAvc))
            return "malformed_owner";
        step = Step::input;
    } else if (starts(line, "Sm8750Video: V9c cycle end")) {
        if (!closing || step != Step::input ||
            !fields(line, "Sm8750Video: V9c cycle end reason healthy-session-close session ",
                    Hex{id}, " status 0") || id != sid)
            return "unhealthy_close";
        step = Step::healthy;
    } else if (starts(line, "Sm8750Video: V6 native close")) {
        uint32_t etb, ebd, psc, decoded, ack, last, stop;
        uint64_t restored;
        if (!closing || step != Step::healthy ||
            !fields(line, "Sm8750Video: V6 native close session ", Hex{id}, " result 0 ETB ", etb,
                    " EBD ", ebd, " PSC ", psc, " decoded ", decoded, " drain-ack ", ack,
                    " LAST ", last, " STOP ", stop, "/1 CLOSE 1 teardown 0 dma-held ", dmaHeld,
                    " watchdog 0 fault-bits 00000000 zc-restored ", restored,
                    " zc-leaked 0 zc-tlb-fail 0") ||
            id != sid || decoded != frames || etb != frames || ebd != frames ||
            psc != !!frames || stop != !!frames || ack > 1 || last > 1 || dmaHeld > 1)
            return "native_close";
        step = Step::native;
    } else if (starts(line, "Sm8750VideoVT V6: worker close")) {
        if (!closing || step != Step::native ||
            !fields(line, "Sm8750VideoVT V6: worker close session ", id,
                    " status 0 pending0 cancelled 0 high-water ", value, " worker-joined-next 1") ||
            id != sid)
            return "worker_close";
        step = Step::worker;
    } else if (has(line, "+enc") || has(line, "+dec") || has(line, "native enc ") ||
               starts(line, "Sm8750VideoVTEnc: HFI ") ||
               has(line, "native reserve") || has(line, "native first-input") ||
               has(line, "dsta native") || has(line, "format dsta") || has(line, "worker close") ||
               has(line, "native close") || has(line, "healthy-session-close") ||
               conflictingOwner(line, sid, pid)) {
        return "competing_session";
    } else if (unhealthy(line)) {
        return "core_error";
    }
    return {};
}

std::string Trial::check(bool warmup) const
{
    if (frames) {
        if (output.hardware != 1)
            return "hardware";
        if (output.status || output.submitted != frames || output.callbacks != frames ||
            output.images != frames || output.verified != frames)
            return "output";
    } else if (output.status != kVTVideoDecoderBadDataErr || output.submitted != 1 ||
               output.images || output.verified || output.callbacks > 1) {
        return "malformed_output";
    }
    if (step != Step::worker || !sid)
        return "close_incomplete";
    if ((!before && !warmup) || !drained || !closed)
        return "missing_stats";
    const auto *codec = caps::findByFourcc(clip.codec);
    auto matches = [&](const Stats &s) {
        return codec && s.sid == sid && !s.rc && !s.etype && s.codec == unsigned(codec->id) &&
               s.width == clip.codedWidth && s.height == clip.codedHeight;
    };
    // First-input updates last except last.dec. N is the PSC minimum output count.
    if (before && (before->sid == sid || !drained->advanced(*before, 0, 0) ||
                   drained->decoded != before->decoded || drained->hits != before->hits))
        return "drain_delta";
    if (frames && (!matches(*drained) || !drained->n || drained->n != closed->n))
        return "drain_stats";
    if (!frames && (!before || drained->sid != before->sid))
        return "malformed_stats";
    if (!matches(*closed) || !closed->n || closed->decoded != frames ||
        !closed->advanced(*drained, 1, frames))
        return "close_stats";
    return {};
}

Series::Request Series::request(unsigned index)
{
    if (!index)
        return {kCMVideoCodecType_H264, kClipFrames, "avc"};
    if (index == 1)
        return {kCMVideoCodecType_HEVC, kClipFrames, "hevc"};
    if (index < 2 + cycles)
        return {index % 2 ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, shortFrames, "cycle"};
    if (index == total - 2)
        return {kCMVideoCodecType_H264, 0, "malformed"};
    return {kCMVideoCodecType_H264, shortFrames, index == total - 1 ? "after_malformed" : "reacquire"};
}

std::string Series::add(Trial &trial, bool warmup)
{
    trial.residentArenaReacquired = false;
    auto issue = trial.check(warmup);
    if (!issue.empty())
        return issue;
    if (seen.count(trial.sid))
        return "reused_sid";
    if (!warmup) {
        const auto expected = request(completed);
        if (completed >= total || trial.frames != expected.frames || trial.clip.codec != expected.codec)
            return "sequence";
    }
    // Sm8750Video.cpp:814–816 refuses a new arena while prior arena or ledger
    // references remain. Each valid decode after a close must prove reuse.
    if (previousSid && trial.frames) {
        trial.residentArenaReacquired = trial.residentLease.value_or(false) &&
                                       trial.before && trial.before->sid == previousSid;
        if (!trial.residentArenaReacquired)
            return "arena_not_reacquired";
    }
    seen.insert(trial.sid);
    previousSid = trial.sid;
    if (!warmup)
        ++completed;
    return {};
}

} // namespace baldur
