// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "BaldurVTSession.h"
#include "../../../drivers/common/log/LogLine.h"
#include <Foundation/Foundation.h>
#include <unistd.h>
#include <utility>

int probeReportTest(unsigned completed, const std::string &error);

namespace {
using namespace baldur;
using namespace std::chrono_literals;
using std::string;

#define REQUIRE(condition) do { if (!(condition)) { \
    fprintf(stderr, "check failed at line %d: %s\n", __LINE__, #condition); return false; \
} } while (0)

bool omitRecord(string &records, std::string_view prefix)
{
    const auto start = records.find(prefix);
    if (start == string::npos)
        return false;
    const auto end = records.find('\n', start);
    records.erase(start, end == string::npos ? end : end - start + 1);
    return true;
}

struct Fixture {
    Clip clip;
    Trial trial;
    string opening, active, close;
    static constexpr auto initial = "kernel cursor one\nkernel cursor two\n";
    static constexpr auto stats = "dec=9/2 frames=200 enc=3/1 enc-frames=900 zc-hits=8 "
                                  "last[sid=56360010 rc=0 c=2 1920x1088 N=8 dec=37 etype=00000000]";

    Fixture(bool hevc = false, unsigned count = 300, uint32_t sid = 0x5636001a,
            std::optional<Stats> previous = Stats::parse(stats), bool dmaHeld = false)
        : trial(clip, count, 321)
    {
        clip.codec = hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
        clip.codedWidth = 1920;
        clip.codedHeight = 1088;
        clip.profile = hevc ? 1 : 77;
        clip.level = hevc ? 120 : 40;
        trial.output = {count ? count : 1, count, count, count, count ? 1 : -1,
                        count ? 0 : kVTVideoDecoderBadDataErr};
        trial.before = previous;
        Stats first = *trial.before;
        first.sid = sid;
        first.codec = hevc ? 2 : 1;
        first.width = clip.codedWidth;
        first.height = clip.codedHeight;
        first.n = 6;
        trial.drained = count ? first : *trial.before;
        trial.closed = first;
        trial.closed->decoded = count;
        trial.closed->frames += count;
        ++trial.closed->decOk;

        // These are the producer's wire strings, independent of the field matcher.
        opening = [[NSString stringWithFormat:
            @"Sm8750VideoVT V11: +dec selected org.baldur.sm8750video.decoder.%s codec %08x pid 321\n"
             "Sm8750VideoVT V5b: format dsta request 3 pid 321 fds-type 3d666473 bytes 180 declared 180 "
             "codec %08x size 1920x1080 extensions 94 atoms 90 terminal-zero4 1 avcC 46 decision accept\n"
             "Sm8750Video: V5 native reserve result 0 session %08x firmware-open 1\n"
             "Sm8750Video: V9g native open session %08x uptime-us 7341229\n"
             "Sm8750Video: V11 session arena leased session %08x codec %08x backing 33554432 layout 33554432 "
             "dpb 8 raw 6 resident 1\n"
             "Sm8750Video: V9j eager-session input-ready session %08x status 0 elapsed-us 88 before-dsta-reply 1 ETB 0\n"
             "Sm8750VideoVT V11: dsta native session %u 1920x1080 codec %08x profile %u level %u depth 8\n",
             hevc ? "hevc" : "avc", clip.codec, clip.codec, sid, sid, sid, clip.codec, sid, sid, clip.codec,
             clip.profile, clip.level] UTF8String];
        if (count)
            active += [[NSString stringWithFormat:
                @"Sm8750Video: V5 transaction caller-input session %08x token 1 bytes 128 embedded-fixture 0\n"
                 "Sm8750Video: V11 native first-input session %08x status 0 elapsed-us 97 output-ready 1\n",
                sid, sid] UTF8String];
        else
            active += "Sm8750VideoVT: dfrm rejected pid 321 request 75 token 12 flags 0 bytes 5 "
                      "decision sample-not-qualified status -12909\n";
        close = [[NSString stringWithFormat:
            @"Sm8750Video: V9c cycle end reason healthy-session-close session %08x status 0\n"
             "Sm8750Video: V6 native close session %08x result 0 ETB %u EBD %u PSC %u decoded %u "
             "drain-ack 0 LAST 0 STOP %u/1 CLOSE 1 teardown 0 dma-held %u watchdog 0 fault-bits 00000000 "
             "zc-restored 5 zc-leaked 0 zc-tlb-fail 0\n"
             "Sm8750VideoVT V6: worker close session %u status 0 pending0 cancelled 0 high-water 3 worker-joined-next 1\n",
             sid, sid, count, count, unsigned(count != 0), count, unsigned(count != 0), unsigned(dmaHeld), sid] UTF8String];
    }

    void setColdLease()
    {
        constexpr std::string_view resident = "resident 1";
        opening.replace(opening.find(resident), resident.size(), "resident 0");
    }

    string classify(Phase inputPhase)
    {
        Cursor cursor;
        std::vector<string> records;
        string ring = initial;
        auto issue = cursor.advance(ring, records);
        if (!issue.empty())
            return issue;
        const std::pair<Phase, const string &> snapshots[] = {
            {Phase::open, opening}, {inputPhase, active}, {Phase::close, close},
        };
        for (const auto &[phase, added] : snapshots) {
            ring += added;
            issue = cursor.advance(ring, records);
            if (!issue.empty())
                return issue;
            for (const auto &line : records)
                if (!(issue = trial.observe(line, phase)).empty())
                    return issue;
        }
        return trial.check();
    }

    string classify() { return classify(trial.frames ? Phase::drain : Phase::malformed); }
};

bool rejects(string from, string to)
{
    Fixture fixture;
    for (auto *records : {&fixture.opening, &fixture.active, &fixture.close}) {
        size_t at = records->find(from);
        if (at != string::npos) {
            records->replace(at, from.size(), to);
            return !fixture.classify().empty();
        }
    }
    return false;
}

// Opt-in reference run on a hardware-capable Mac. This exercises only the
// public media contract. Iris attribution is exclusive to the device probe.
bool reference()
{
    Watchdog guard;
    Clip avc, hevc;
    guard.arm(Phase::encode);
    REQUIRE(generate(avc, kCMVideoCodecType_H264));
    guard.arm(Phase::encode);
    REQUIRE(generate(hevc, kCMVideoCodecType_HEVC));
    for (unsigned i = 0; i < Series::total; ++i) {
        auto request = Series::request(i);
        const Clip &clip = request.codec == avc.codec ? avc : hevc;
        auto cycle = i < 2 ? Clock::time_point{} : Clock::now();
        Decoder decoder;
        guard.arm(Phase::open, cycle);
        REQUIRE(decoder.open(clip, request.frames));
        if (request.frames) {
            guard.arm(Phase::submit, cycle);
            REQUIRE(decoder.submit());
            guard.arm(Phase::drain, cycle);
            REQUIRE(decoder.drain());
        } else {
            guard.arm(Phase::malformed, cycle);
            REQUIRE(decoder.malformed());
        }
        guard.arm(Phase::close, cycle);
        decoder.close();
        auto result = decoder.output();
        printf("%s callbacks=%u verified=%u images=%u hardware=%d status=%d\n",
               request.label, result.callbacks, result.verified, result.images, result.hardware, result.status);
    }
    return true;
}

bool cases(const string &test)
{
    if (test == "reference")
        return reference();
    if (test == "healthy") {
        Fixture avc, hevc(true, 300, 0x56360012);
        avc.active += "Sm8750Video: irq: SPI 174 (INTID 206, level) attached readback 0x3 router 0x0 "
                      "stale 00000000 mask 0000000c->00000000\n";
        REQUIRE(avc.classify().empty() && hevc.classify().empty());
        REQUIRE(avc.trial.sid == 1446379546 && hevc.trial.sid == 0x56360012);
        REQUIRE(avc.trial.closed->n == 6 && avc.trial.closed->decoded == 300);
    } else if (test == "hardware") {
        for (int flag : {-1, 0}) {
            Fixture f;
            f.trial.output.hardware = flag;
            REQUIRE(f.classify() == "hardware");
        }
    } else if (test == "owner") {
        REQUIRE(rejects("pid 321", "pid 322"));
        REQUIRE(rejects(" pid 321", ""));
        REQUIRE(rejects("request 3 pid 321", "request 3 pid 322"));
        REQUIRE(rejects("+dec selected", "selection missing"));
        REQUIRE(rejects("format dsta", "format dcan"));
        REQUIRE(rejects("native reserve result 0", "native reserve result -16"));
        REQUIRE(rejects("dsta native session 1446379546", "dsta native session 1446379547"));
        REQUIRE(rejects("first-input session 5636001a", "first-input session 5636001b"));
        REQUIRE(rejects("native first-input", "other record"));
        REQUIRE(rejects("worker close session 1446379546", "worker close session 1446379547"));
        REQUIRE(rejects("healthy-session-close session 5636001a", "healthy-session-close session 5636001b"));
        REQUIRE(rejects("native close session 5636001a", "native close session 5636001b"));
    } else if (test == "competing") {
        Fixture f;
        f.opening += f.opening;
        REQUIRE(!f.classify().empty());
        REQUIRE(rejects("V5 native reserve",
                        "V5 native reserve result 0 session 5636001b firmware-open 1\nSm8750Video: V5 native reserve"));
        REQUIRE(rejects("firmware-open 1", "firmware-open 1\nSm8750Video: V9g native open session 5636001b uptime-us 77"));
        REQUIRE(rejects("pid 321\n", "pid 321\nSm8750VideoVT V9c: owner pid 322 name proxy source owning-task\n"));
        REQUIRE(rejects("worker-joined-next 1", "worker-joined-next 1\nSm8750VideoVTEnc: +enc opened avc pid 123"));
        REQUIRE(rejects("output-ready 1", "output-ready 1\nSm8750VideoVTEnc: HFI HEVC 8-bit encoder started "
                        "session 5636001b 1920x1080 fps 30 br 10000000 rc 1 gop 60 stage 1"));
    } else if (test == "secondary_owner") {
        constexpr auto decimal = "1446379538";
        constexpr auto hex = "56360012"; // Digit-only hexadecimal SID from the reserve record.
        struct Record { const char *prefix, *sid, *tail; bool afterClose; };
        for (const Record &r : {
                 Record{"Sm8750VideoVT: zerocopy bound session", decimal, "slot 1 iova 01000000 bytes 3342336", false},
                 Record{"Sm8750VideoVT: copy stats session", decimal, "frames 300 total-us 6000 max-us 500 "
                        "irqs 320 wakeups 388 zc-frames 0 zc-refused 1 last-refusal dbuf-unavailable", true},
                 Record{"Sm8750VideoVT: zerocopy copy-fallback dbuf-unavailable session", decimal, "err -12909 surf 0", false},
                 Record{"Sm8750VideoVT: zerocopy copy-fallback stride session", decimal, "sid 23 fmt 34323076/34323076 "
                        "p0 0/1920 p1 2088960/1920 want 2048/2228224 crop 0/0 bindRc 0", false},
                 Record{"Sm8750Video: V6 resume session", hex, "BITSTREAM RAW cause DRAIN", false},
                 Record{"Sm8750Video: V4 TX stage 8 session", hex, "header 10 packet 11 type 03000184 port 2 "
                        "flags 00000000 payload 1 words 1", false},
                 Record{"Sm8750Video: V4 RX pass 2 stage 8 session", hex, "header 10 packet 11 type 03000184 port 2 "
                        "flags 00000000 bytes 32", false},
                 Record{"Sm8750Video: V5 native EBD session", hex, "token 12 owned-input 1 count 1", false},
                 Record{"Sm8750Video: V5 native FBD session", hex, "token 12 index 1 iova 01000000 bytes 115200 active 115200 "
                        "SHA256 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", false},
             }) {
            const bool decimalSid = std::string_view(r.sid) == decimal;
            auto issue = [&](const char *wireSid, const char *tail) {
                Fixture f(false, 300, 0x56360012);
                auto &logs = r.afterClose ? f.close : f.active;
                logs += string(r.prefix) + " " + wireSid + " " + tail + "\n";
                return f.classify();
            };
            REQUIRE(issue(r.sid, r.tail).empty());
            REQUIRE(issue(decimalSid ? "1446379539" : "56360013", r.tail) == "competing_session");
            REQUIRE(issue(decimalSid ? "4294967296" : "56360012a", r.tail) == "competing_session");
            REQUIRE(issue(decimalSid ? "1446379538a" : "5636001", r.tail) == "competing_session");
            REQUIRE(issue("", r.tail) == "competing_session");
            REQUIRE(issue(r.sid, "") == "competing_session");
        }
    } else if (test == "format") {
        REQUIRE(rejects("decoder.avc", "decoder.hevc"));
        REQUIRE(rejects("codec 61766331", "codec 68766331"));
        REQUIRE(rejects("size 1920x1080", "size 1920x1088"));
        REQUIRE(rejects("1920x1080 codec", "1920x1088 codec"));
        REQUIRE(rejects("depth 8", "depth 10"));
        REQUIRE(rejects("decision accept", "decision native-envelope"));
        REQUIRE(rejects("declared 180", "declared 181"));
    } else if (test == "output") {
        for (auto field : {&Output::submitted, &Output::callbacks, &Output::images, &Output::verified}) {
            Fixture f;
            --(f.trial.output.*field);
            REQUIRE(f.classify() == "output");
        }
        REQUIRE(rejects("decoded 300", "decoded 299"));
        REQUIRE(rejects("output-ready 1", "output-ready 0"));
    } else if (test == "stats") {
        REQUIRE(!Stats::parse(""));
        REQUIRE(!Stats::parse(string(Fixture::stats) + " garbage"));
        REQUIRE(!Stats::parse(string(Fixture::stats).substr(0, strlen(Fixture::stats) - 1)));
        REQUIRE(!Stats::parse("dec=4294967305" + string(Fixture::stats + 5)));
        Fixture stale, missing, early, wrong, frames, coded;
        stale.trial.closed = stale.trial.drained;
        missing.trial.before.reset();
        early.trial.drained->decOk++;
        wrong.trial.closed->sid++;
        frames.trial.closed->frames--;
        coded.trial.drained->height = 1080;
        REQUIRE(stale.classify() == "close_stats" && missing.classify() == "missing_stats");
        REQUIRE(early.classify() == "drain_delta" && wrong.classify() == "close_stats");
        REQUIRE(frames.classify() == "close_stats" && coded.classify() == "drain_stats");
        for (auto field : {&Stats::decOk, &Stats::decErr, &Stats::encOk, &Stats::encErr,
                           &Stats::codec, &Stats::width, &Stats::height, &Stats::decoded, &Stats::etype}) {
            Fixture f;
            ++(f.trial.closed.value().*field);
            REQUIRE(!f.classify().empty());
        }
        Fixture encoded, rc;
        ++encoded.trial.closed->encoded;
        rc.trial.closed->rc = -1;
        REQUIRE(encoded.classify() == "close_stats" && rc.classify() == "close_stats");
    } else if (test == "recovered") {
        for (const char *error : {
                 "Sm8750Video: V4 first-error -6 stage 9 session 5636001a header 0 type 00000000 flags 00000000 port 0 packet 0",
                 "Sm8750VideoVT V5a: first-error stage 70 status -6 session 1446379546",
                 "Sm8750Video: V9c cycle end reason session-error-recovered session 5636001a error -6 close 0",
                 "Sm8750Video: V9c cycle end reason resident-layout-rejected session 5636001a error -6 close 0",
                 "Sm8750Video: V9c cycle quarantined session 5636001a status -1 dma-held 1 no-reopen 1",
                 "Sm8750Video: V9c core teardown watchdog observed irq 00000008 no-further-trace-MMIO 1",
                 "Sm8750Video: V3 fault snapshot bank 77 raw 00000001",
                 "Sm8750Video: V9c abnormal reset session 5636001a",
                 "Sm8750Video: V11 sleep deferred session 5636001b prepare while sleeping",
                 "Sm8750VideoVT: surface 7 refused to pid 322 session 1446379547",
                 "Sm8750Video: hfi: system error 00000001 (flags 00000000)",
                 "Sm8750Video: irq: SPI 174 (INTID 206, level) attach refused rc 0x0 readback 0x0 router 0x0",
                 "Sm8750Video: irq: SPI 174 stuck (status 00000004, count 7 spurious 1): line disabled",
                 "Iris core error"}) {
            Fixture f;
            f.close += string(error) + "\n";
            REQUIRE(f.trial.closed->decOk == f.trial.before->decOk + 1);
            REQUIRE(!f.trial.closed->rc && !f.trial.closed->etype);
            REQUIRE(!f.classify().empty());
        }
        REQUIRE(rejects("healthy-session-close session 5636001a status 0",
                        "session-error-recovered session 5636001a error -6 close 0"));
    } else if (test == "power_pll" || test == "power_rpmh") {
        const string rpmh = "Sm8750Video: rpmh: rails opp: mxc.lvl hlvl 6 (vlvl 0x100), "
                            "mmcx.lvl hlvl 6 (vlvl 0x100, floor 0x40; others mxc 0 mmcx 0): 2 command(s), TCS 4, ";
        Fixture healthy;
        healthy.active += "Sm8750Video: rpmh: the shared multimedia-vote lock is held by 0x1\n";
        healthy.active += rpmh + "completed after 1 ms\n";
        healthy.active += "Sm8750Video: power: SM8850 OPP 0 -> 1 (240 -> 338 MHz, PLL0 0x1a/0x6800 "
                          "PLL1..3 0x23/0x3555, MXC 0x40 MMCX 0x40)\n";
        REQUIRE(healthy.classify().empty());
        const std::vector<string> errors = test == "power_pll" ? std::vector<string>{
            "Sm8750Video: power: SM8850 PLL OPP 0 -> 1 (338 MHz) latch/lock failed (mode 00000000); railOpp=0 kept",
            "Sm8750Video: power: PLL0 OPP 0 -> 1 (338 MHz) latch/lock failed (mode 00000000); railOpp=0 kept",
        } : std::vector<string>{
            rpmh + "FAILED after 1 ms",
            "Sm8750Video: rpmh: rails opp: nothing sent (the shared vote lock stayed held)",
            "Sm8750Video: rpmh: rails opp: nothing sent (no level or address)",
            "Sm8750Video: rpmh: the shared multimedia-vote lock was lost to 0x1",
            "Sm8750Video: rpmh: the shared multimedia-vote lock stayed held by 0x1: nothing voted",
            "Sm8750Video: rpmh: MM1 on (40000001): TCS 1, FAILED after 5 ms",
        };
        for (const auto &error : errors) {
            Fixture f;
            f.active += error + "\n";
            REQUIRE(f.trial.closed->decOk == f.trial.before->decOk + 1);
            REQUIRE(f.trial.closed->frames == f.trial.before->frames + f.trial.frames);
            REQUIRE(!f.trial.closed->rc && !f.trial.closed->etype);
            REQUIRE(f.classify() == "core_error");
        }
    } else if (test == "close") {
        REQUIRE(rejects("result 0 ETB", "result -6 ETB"));
        REQUIRE(rejects("status 0 pending0", "status -6 pending0"));
        REQUIRE(rejects("status 0 pending0", "status 0 pending1"));
        REQUIRE(rejects("CLOSE 1", "CLOSE 0"));
        REQUIRE(rejects("STOP 1/1", "STOP 0/1"));
        REQUIRE(rejects("teardown 0", "teardown -1"));
        REQUIRE(rejects("watchdog 0", "watchdog 1"));
        REQUIRE(rejects("fault-bits 00000000", "fault-bits 00000001"));
        REQUIRE(rejects("zc-leaked 0", "zc-leaked 1"));
        REQUIRE(rejects("zc-tlb-fail 0", "zc-tlb-fail 1"));
        REQUIRE(rejects("worker-joined-next 1", "worker-joined-next"));
        REQUIRE(rejects("dma-held 0", "dma-held 2"));
        REQUIRE(rejects("dma-held 0", "dma-held unknown"));
        REQUIRE(rejects("dma-held 0 ", ""));
        Fixture clear, held;
        held.close.replace(held.close.find("dma-held 0"), 10, "dma-held 1");
        REQUIRE(clear.classify().empty() && clear.trial.dmaHeld == 0);
        REQUIRE(held.classify().empty() && held.trial.dmaHeld == 1);
        REQUIRE(clear.trial.step == Step::worker && held.trial.step == Step::worker);
    } else if (test == "post_close") {
        Fixture f;
        REQUIRE(f.classify().empty());
        auto published = f.trial.closed;
        f.trial.closed = f.trial.drained;
        f.trial.step = Step::native;
        string order;
        auto capture = [&] {
            order += 'C';
            f.trial.step = Step::worker;
            return string{};
        };
        auto read = [&] {
            order += 'R';
            if (f.trial.step == Step::worker)
                f.trial.closed = published;
            return string{};
        };
        REQUIRE(f.trial.postClose(capture, read).empty());
        REQUIRE(order == "CRC" && f.trial.check().empty());
        REQUIRE(f.trial.postClose([] { return string("log_loss"); }, read) == "log_loss");
    } else if (test == "stale") {
        Fixture f, missing;
        f.active += f.close.substr(0, f.close.find('\n') + 1);
        REQUIRE(f.classify() == "unhealthy_close");
        missing.close.erase(0, missing.close.find('\n') + 1);
        REQUIRE(!missing.classify().empty());
        Fixture late;
        late.close.erase(late.close.find("Sm8750VideoVT V6:"));
        REQUIRE(late.classify() == "close_incomplete");
    } else if (test == "replayed_open") {
        const string stamp = "Sm8750Video: V9g native open session 5636001a uptime-us 7341229\n";
        Fixture duplicate, late;
        duplicate.opening.insert(duplicate.opening.find(stamp), stamp);
        late.active += stamp;
        REQUIRE(!duplicate.classify().empty() && !late.classify().empty());
        REQUIRE(rejects("uptime-us 7341229", "uptime-us 0"));
        REQUIRE(rejects("uptime-us 7341229", "uptime-us 7341229 stale"));
        Cursor c;
        std::vector<string> records;
        string ring = Fixture::initial + stamp + "tail\n";
        REQUIRE(c.advance(ring, records).empty());
        REQUIRE(c.advance(ring + stamp, records) == "log_continuity");
        REQUIRE(c.advance(ring + "new record\n", records).empty());
    } else if (test == "log_reader") {
        // A prefix can contain a complete healthy close even when the reader failed later.
        for (bool direct : {false, true}) {
            REQUIRE(logReadError(direct, false, W_EXITCODE(0, 0), false).empty());
            REQUIRE(logReadError(direct, false, W_EXITCODE(0, 0), true) == "log_reader_empty");
            REQUIRE(logReadError(direct, true, W_EXITCODE(0, 0), false) == "log_reader_io");
            REQUIRE(logReadError(direct, false, std::nullopt, false) == "log_reader_io");
            REQUIRE(logReadError(direct, false, W_EXITCODE(0, SIGTERM), false) == "log_reader_signalled");
            for (bool empty : {false, true})
                REQUIRE(logReadError(direct, false, W_EXITCODE(1, 0), empty) ==
                        (direct ? "log_reader_exit" : "log_sudo_noninteractive_failed"));
        }
    } else if (test == "cursor") {
        Cursor cursor;
        std::vector<string> records;
        const string base = string("prior record\n") + Fixture::initial;
        REQUIRE(cursor.advance(base, records).empty() && records.empty());
        REQUIRE(!cursor.advance("noise\nno original cursor\n", records).empty());
        REQUIRE(!cursor.advance(base + base, records).empty());
        REQUIRE(!cursor.advance(base + "truncated record", records).empty());
        REQUIRE(!cursor.advance(base + "kernel: 2 messages dropped\n", records).empty());
        REQUIRE(!cursor.advance("replacement\n" + string(Fixture::initial), records).empty());
        const string prefix = "Sm8750Video: ";
        string split;
        string body(baldur_log::kMaxLine, 'a');
        baldur_log::emitLines(prefix.c_str(), body.c_str(),
            [&](const char *line) { split += string(line) + "\n"; });
        // Two repeated trailer lines can be replayed after a complete ring wrap.
        REQUIRE(cursor.advance(Fixture::initial + split, records) == "log_continuity");
        REQUIRE(cursor.advance(base + split, records).empty());
        REQUIRE(records.size() == 1 && records[0] == prefix + body);
        Cursor repeats;
        const string repeated = base + "invalidate\ninvalidate\n";
        const string next = repeated + "worker\ninvalidate\ninvalidate\n";
        REQUIRE(repeats.advance(repeated, records).empty());
        REQUIRE(repeats.advance(next, records).empty());
        REQUIRE(repeats.advance(next + "subsequent\n", records).empty());
        Cursor sliding;
        const string stamp = "Sm8750Video: V9g native open session 5636001a uptime-us 7341229\n";
        REQUIRE(sliding.advance(base + stamp + "earlier\n", records).empty());
        REQUIRE(sliding.advance(stamp + "earlier\nnew\n", records).empty());
        REQUIRE(sliding.advance(stamp + "changed\nnew\n", records) == "log_continuity");
        Cursor boundary;
        const string full = prefix + string(baldur_log::kMaxLine - prefix.size(), 'x') + "\n";
        REQUIRE(boundary.advance(base, records).empty());
        REQUIRE(boundary.advance(base + full, records).empty());
        REQUIRE(records.size() == 1 && records.front().size() == baldur_log::kMaxLine);
        REQUIRE(boundary.advance(base + full + prefix + "+ orphan\n", records) == "log_truncated");
        REQUIRE(rejects("zc-tlb-fail 0", "zc-tlb-fail"));
        REQUIRE(rejects("zc-tlb-fail 0", "zc-tlb-fail 0 stale"));
    } else if (test == "malformed") {
        Fixture f(false, 0), success(false, 0), image(false, 0), bad(false, 0);
        REQUIRE(f.classify().empty());
        f.trial.closed->n = 0;
        REQUIRE(f.trial.check() == "close_stats");
        success.trial.output.status = 0;
        image.trial.output.images = 1;
        bad.active.erase(bad.active.find("Sm8750VideoVT: dfrm"));
        REQUIRE(!success.classify().empty() && !image.classify().empty() && !bad.classify().empty());
    } else if (test == "early_input" || test == "early_malformed") {
        const unsigned frames = test == "early_input" ? 300 : 0;
        const char *error = frames ? "caller_input" : "malformed_owner";
        Fixture f(false, frames);
        f.opening += f.active;
        f.active.clear();
        REQUIRE(f.classify() == error);
        for (Phase phase : {Phase::preflight, Phase::encode, Phase::submit, Phase::close, Phase::complete,
                            frames ? Phase::malformed : Phase::drain}) {
            Fixture misplaced(false, frames);
            REQUIRE(misplaced.classify(phase) == error);
        }
    } else if (test == "submission_records") {
        Fixture correct, early, repeated, late, invalid(false, 0);
        const string submitted = correct.active.substr(0, correct.active.find('\n') + 1);
        early.opening += submitted;
        repeated.active.insert(0, submitted);
        late.active += submitted;
        invalid.active += submitted;
        REQUIRE(correct.classify().empty());
        REQUIRE(!early.classify().empty() && !invalid.classify().empty());
        REQUIRE(!repeated.classify().empty() && !late.classify().empty());
        REQUIRE(rejects("before-dsta-reply 1 ETB 0", "before-dsta-reply 1 ETB 1"));
        REQUIRE(rejects("before-dsta-reply 1 ETB 0", "before-dsta-reply 0 ETB 0"));
        REQUIRE(rejects("input-ready session 5636001a", "input-ready session 5636001b"));
    } else if (test == "missing_native_open") {
        Fixture f;
        REQUIRE(omitRecord(f.opening, "Sm8750Video: V9g native open "));
        REQUIRE(f.classify() == "arena_lease");
    } else if (test == "missing_arena_lease") {
        Fixture f;
        REQUIRE(omitRecord(f.opening, "Sm8750Video: V11 session arena leased "));
        REQUIRE(f.classify() == "input_ready");
    } else if (test == "missing_input_ready") {
        Fixture f;
        REQUIRE(omitRecord(f.opening, "Sm8750Video: V9j eager-session input-ready "));
        REQUIRE(f.classify() == "native_start");
    } else if (test == "missing_caller_input") {
        Fixture f;
        REQUIRE(omitRecord(f.active, "Sm8750Video: V5 transaction caller-input "));
        REQUIRE(f.classify() == "first_input");
    } else if (test == "malformed_sample") {
        for (const char *different : {"flags 1 bytes 5", "flags 2 bytes 5", "flags 0 bytes 4", "flags 0 bytes 6"}) {
            Fixture f(false, 0);
            constexpr std::string_view expected = "flags 0 bytes 5";
            f.active.replace(f.active.find(expected), expected.size(), different);
            REQUIRE(f.classify() == "malformed_owner");
        }
    } else if (test == "resident_arena") {
        REQUIRE(rejects("leased session 5636001a", "leased session 5636001b"));
        REQUIRE(rejects("codec 61766331 backing", "codec 68766331 backing"));
        REQUIRE(rejects("backing 33554432", "backing 0"));
        REQUIRE(rejects("layout 33554432", "layout 33554431"));
        REQUIRE(rejects("raw 6 resident 1", "raw 6 resident"));
        Fixture first;
        first.setColdLease();
        Series prefix;
        REQUIRE(first.classify().empty() && prefix.add(first.trial).empty());
        for (const string mode : {"cold", "stale", "unverified", "reused", "duplicate"}) {
            Series next = prefix;
            Fixture f(true, 300, mode == "reused" ? first.trial.sid : first.trial.sid + 1,
                      mode == "reused" ? first.trial.before : first.trial.closed);
            if (mode == "cold")
                f.setColdLease();
            if (mode == "stale")
                --f.trial.before->sid;
            if (mode == "unverified")
                --f.trial.output.verified;
            if (mode == "duplicate") {
                auto start = f.opening.find("Sm8750Video: V11 session arena leased");
                auto length = f.opening.find('\n', start) + 1 - start;
                f.opening.insert(start, f.opening.substr(start, length));
                REQUIRE(f.classify() == "arena_lease");
                continue;
            }
            const string expected = mode == "unverified" ? "output" : "";
            REQUIRE(f.classify() == expected);
            const string seriesError = mode == "reused" ? "reused_sid" :
                                       mode == "unverified" ? "output" : "arena_not_reacquired";
            REQUIRE(next.add(f.trial) == seriesError);
            REQUIRE(!f.trial.residentArenaReacquired);
            REQUIRE(next.completed == prefix.completed && next.previousSid == prefix.previousSid);
        }
    } else if (test == "resident_warmup") {
        Series history;
        Fixture warmup(false, Series::shortFrames, 0x56360100, Stats{}, true);
        warmup.trial.before.reset();
        warmup.setColdLease();
        REQUIRE(warmup.classify() == "missing_stats");
        REQUIRE(history.add(warmup.trial, true).empty());
        REQUIRE(!history.completed && history.previousSid == warmup.trial.sid);
        REQUIRE(!warmup.trial.residentArenaReacquired);
        for (bool lease : {false, true}) {
            Fixture first(false, kClipFrames, warmup.trial.sid + 1, warmup.trial.closed);
            if (!lease)
                first.setColdLease();
            REQUIRE(first.classify().empty());
            REQUIRE(history.add(first.trial) == (lease ? "" : "arena_not_reacquired"));
            REQUIRE(first.trial.residentArenaReacquired == lease && history.completed == unsigned(lease));
        }
    } else if (test == "reopen" || test == "resident_after_malformed") {
        const bool testRecovery = test == "resident_after_malformed";
        Series history;
        auto previous = Stats::parse(Fixture::stats);
        std::optional<Stats> beforeMalformed;
        for (unsigned i = 0; i < Series::total; ++i) {
            REQUIRE(!history.passed());
            const bool hevc = i < 2 + Series::cycles && i % 2;
            const unsigned frames = i < 2 ? 300 : i == Series::total - 2 ? 0 : 3;
            const auto sid = 0x56360100 + i;
            Fixture f(hevc, frames, sid, previous, !testRecovery);
            if (!frames) {
                f.setColdLease();
                beforeMalformed = previous;
            }
            if (testRecovery && i == Series::total - 1) {
                for (bool stale : {false, true}) {
                    Fixture broken(false, frames, sid, stale ? beforeMalformed : previous);
                    if (!stale)
                        broken.setColdLease();
                    REQUIRE(broken.classify().empty() && history.add(broken.trial) == "arena_not_reacquired");
                    REQUIRE(!broken.trial.residentArenaReacquired && !history.passed());
                    REQUIRE(history.completed == i && history.previousSid == previous->sid);
                }
            }
            REQUIRE(f.classify().empty());
            REQUIRE(f.trial.dmaHeld == unsigned(!testRecovery));
            REQUIRE(history.add(f.trial).empty());
            REQUIRE(f.trial.residentArenaReacquired == (i && frames));
            previous = f.trial.closed;
            REQUIRE(history.add(f.trial) == "reused_sid");
        }
        REQUIRE(history.passed());
        Series noReopen;
        Fixture f;
        f.setColdLease();
        REQUIRE(f.classify().empty() && noReopen.add(f.trial).empty());
        REQUIRE(noReopen.add(f.trial) == "reused_sid" && !noReopen.passed());
    } else if (test == "deadlines") {
        auto start = Clock::now();
        REQUIRE(deadline(Phase::encode, start, {}) == start + 60s);
        REQUIRE(deadline(Phase::open, start, {}) == start + 10s);
        REQUIRE(deadline(Phase::submit, start, {}) == start + 45s);
        REQUIRE(deadline(Phase::drain, start, {}) == start + 15s);
        REQUIRE(deadline(Phase::close, start, {}) == start + 10s);
        REQUIRE(deadline(Phase::malformed, start, {}) == start + 5s);
        REQUIRE(deadline(Phase::close, start + 29s, start) == start + 30s);
    } else if (test.rfind("timeout_", 0) == 0) {
        Watchdog guard;
        for (Phase phase : {Phase::encode, Phase::open, Phase::submit, Phase::drain,
                            Phase::close, Phase::malformed}) {
            if (test == string("timeout_") + name(phase))
                guard.arm(phase, {}, Clock::now() - 61s);
        }
        if (test == "timeout_ac3")
            guard.markFullClipsComplete();
        if (test == "timeout_cycle" || test == "timeout_ac3")
            guard.arm(Phase::submit, Clock::now() - 31s);
        std::this_thread::sleep_for(1s);
        _exit(1); // No destructor check can rescue a timer that never fired.
    } else {
        return mediaTest(test.c_str());
    }
    return true;
}
} // namespace

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 2)
            return 1;
        const std::string_view test = argv[1];
        if (test == "report_pass")
            return probeReportTest(baldur::Series::total, "");
        if (test == "report_ac2_failed")
            return probeReportTest(1, "output");
        if (test == "report_ac3_failed")
            return probeReportTest(2, "hardware");
        if (test == "report_recovery_failed")
            return probeReportTest(baldur::Series::total - 1, "arena_not_reacquired");
        return cases(argv[1]) ? 0 : 1;
    }
}
