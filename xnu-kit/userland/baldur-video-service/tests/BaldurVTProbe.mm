// SPDX-License-Identifier: BSD-2-Clause-Patent
// Ordinary, unsandboxed VideoToolbox client. No factory injection or driver controls.
#include "BaldurVTSession.h"
#include <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <spawn.h>
#include <unistd.h>

extern char **environ;

namespace {
using namespace baldur;
using std::string;
using Time = Clock::time_point;

double elapsed(Time start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

class Registry {
    io_object_t video = IO_OBJECT_NULL;
public:
    ~Registry() { if (video) IOObjectRelease(video); }

    bool find()
    {
        // Sm8750Video::start attaches the registry node without registerService().
        io_iterator_t iter = IO_OBJECT_NULL;
        if (IORegistryCreateIterator(kIOMainPortDefault, kIOServicePlane,
                                     kIORegistryIterateRecursively, &iter) != KERN_SUCCESS)
            return false;
        bool unique = true;
        while (io_object_t entry = IOIteratorNext(iter)) {
            if (IOObjectConformsTo(entry, "Sm8750Video")) {
                if (!video) {
                    video = entry;
                    continue;
                }
                unique = false;
            }
            IOObjectRelease(entry);
        }
        unique &= IOIteratorIsValid(iter);
        IOObjectRelease(iter);
        return video && unique;
    }

    string read(std::optional<Stats> &stats, string &text) const
    {
        id value = CFBridgingRelease(IORegistryEntryCreateCFProperty(
            video, CFSTR("baldur-video-stats"), kCFAllocatorDefault, 0));
        stats.reset();
        text.clear();
        if (!value)
            return "missing_stats";
        if (![value isKindOfClass:[NSString class]])
            return "invalid_stats";
        NSData *bytes = [value dataUsingEncoding:NSUTF8StringEncoding];
        if (!bytes.length)
            return "invalid_stats";
        text.assign(static_cast<const char *>(bytes.bytes), bytes.length);
        stats = Stats::parse(text);
        return stats ? "" : "invalid_stats";
    }
};

class LogReader {
    const bool direct = geteuid() == 0;
    std::optional<int> status;

    std::string_view readRing(string &ring)
    {
        status.reset();
        int fds[2];
        if (pipe(fds) != 0)
            return "log_reader_io";

        char dmesg[] = "/sbin/dmesg";
        char sudo[] = "/usr/bin/sudo";
        // Ignore cached credentials and use only existing noninteractive authorization.
        char noninteractive[] = "-n", ignoreCache[] = "-k", endOptions[] = "--";
        char *directArgs[] = {dmesg, nullptr};
        char *sudoArgs[] = {sudo, noninteractive, ignoreCache, endOptions, dmesg, nullptr};
        char **args = direct ? directArgs : sudoArgs;

        pid_t child;
        posix_spawn_file_actions_t actions;
        int spawnError = posix_spawn_file_actions_init(&actions);
        if (!spawnError) {
            spawnError = posix_spawn_file_actions_addclose(&actions, fds[0]);
            if (!spawnError && fds[1] != STDOUT_FILENO)
                spawnError = posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
            if (!spawnError && fds[1] != STDOUT_FILENO)
                spawnError = posix_spawn_file_actions_addclose(&actions, fds[1]);
            if (!spawnError)
                spawnError = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
            if (!spawnError)
                spawnError = posix_spawn(&child, args[0], &actions, nullptr, args, environ);
            posix_spawn_file_actions_destroy(&actions);
        }
        close(fds[1]);
        if (spawnError) {
            close(fds[0]);
            return "log_reader_spawn";
        }

        char buffer[BUFSIZ];
        ssize_t size;
        do {
            size = read(fds[0], buffer, sizeof buffer);
            if (size > 0)
                ring.append(buffer, static_cast<size_t>(size));
        } while (size > 0 || (size < 0 && errno == EINTR));
        close(fds[0]);

        int childStatus;
        pid_t waited;
        do {
            waited = waitpid(child, &childStatus, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited == child)
            status = childStatus;
        return logReadError(direct, size < 0, status, ring.empty());
    }

public:
    string capture(Cursor &cursor, Trial *trial, Phase phase)
    {
        string ring;
        auto readError = readRing(ring);
        if (!readError.empty())
            return string(readError);

        // Filter only after checking continuity. Never emit the kernel ring or its identifiers.
        std::vector<string> records;
        auto error = cursor.advance(std::move(ring), records);
        if (trial && error.empty()) {
            for (const auto &line : records) {
                error = trial->observe(line, phase);
                if (!error.empty())
                    break;
            }
        }
        return error;
    }

    void addReport(NSMutableDictionary *result) const
    {
        result[@"log_reader"] = direct ? @"direct" : @"sudo_noninteractive";
        if (status && WIFEXITED(*status))
            result[@"log_status"] = @{@"exit": @(WEXITSTATUS(*status))};
        else if (status && WIFSIGNALED(*status))
            result[@"log_status"] = @{@"signal": @(WTERMSIG(*status))};
    }
};

NSNumber *delta(uint64_t now, uint64_t before)
{
    return now >= before ? @(now - before) : @(-static_cast<double>(before - now));
}

void addDeltas(NSMutableDictionary *report, NSString *prefix, const Stats &a, const Stats &b)
{
    report[[prefix stringByAppendingString:@"dec_ok"]] = delta(b.decOk, a.decOk);
    report[[prefix stringByAppendingString:@"dec_err"]] = delta(b.decErr, a.decErr);
    report[[prefix stringByAppendingString:@"dec_frames"]] = delta(b.frames, a.frames);
    report[[prefix stringByAppendingString:@"enc_ok"]] = delta(b.encOk, a.encOk);
    report[[prefix stringByAppendingString:@"enc_err"]] = delta(b.encErr, a.encErr);
    report[[prefix stringByAppendingString:@"enc_frames"]] = delta(b.encoded, a.encoded);
}

NSMutableDictionary *summary(const Trial &t, NSString *label, const string &error,
                             double duration, double decode)
{
    auto &o = t.output;
    NSMutableDictionary *row = [@{
        @"label": label, @"codec": t.clip.codec == kCMVideoCodecType_H264 ? @"avc1" : @"hvc1",
        @"expected": @(t.frames), @"submitted": @(o.submitted), @"callbacks": @(o.callbacks),
        @"images": @(o.images), @"verified": @(o.verified), @"status": @(o.status),
        @"hardware": o.hardware < 0 ? (id)[NSNull null] : @(o.hardware == 1),
        @"elapsed_ms": @(duration), @"decode_ms": @(decode),
        @"fps": @(decode > 0 ? o.verified * 1000.0 / decode : 0),
        @"visible_width": @(kClipWidth), @"visible_height": @(kClipHeight),
        @"coded_width": @(t.clip.codedWidth), @"coded_height": @(t.clip.codedHeight),
        @"fresh_sid": @(t.sid && error.empty()), @"owner_matched": @(t.step >= Step::input),
        @"healthy_close": @(t.step >= Step::healthy), @"native_close": @(t.step >= Step::native),
        @"worker_close": @(t.step == Step::worker), @"pass": @(error.empty()),
        @"error": error.empty() ? @"none" : @(error.c_str())
    } mutableCopy];
    // Sm8750Video.cpp logs this core DMA sample before releaseResidentSession().
    if (t.step >= Step::native)
        row[@"dma_held"] = @(t.dmaHeld != 0);
    if (t.residentLease.has_value() || t.step == Step::worker)
        row[@"resident_arena_reacquired"] = @(t.residentArenaReacquired);
    if (t.before && t.drained)
        addDeltas(row, @"drain_", *t.before, *t.drained);
    if (t.closed) {
        if (t.before)
            addDeltas(row, @"", *t.before, *t.closed);
        row[@"last_dec"] = @(t.closed->decoded);
        row[@"psc_n"] = @(t.closed->n);
        row[@"last_rc"] = @(t.closed->rc);
        row[@"etype"] = @(t.closed->etype);
    }
    return row;
}

struct Probe {
    Watchdog watchdog;
    Phase phase = Phase::preflight;
    Registry registry;
    LogReader logs;
    Cursor cursor;
    string previousStats;
    Series series;
    NSMutableArray *clips = [NSMutableArray array];
    NSMutableArray *trials = [NSMutableArray array];
    NSMutableDictionary *warmup = nil;
    double decodeMs = 0;
    Time cycle{};

    void enter(Phase next)
    {
        phase = next;
        watchdog.arm(phase, cycle);
    }

    string runTrial(Trial &t, bool prime)
    {
        cycle = t.frames == kClipFrames ? Time{} : Clock::now();
        decodeMs = 0;
        enter(Phase::preflight);
        string text;
        string error = registry.read(t.before, text);
        if (prime ? error != "missing_stats" : !error.empty())
            return error.empty() ? "unexpected_stats" : error;
        if (text != previousStats)
            return "intervening_session";
        error = logs.capture(cursor, &t, phase);
        if (!error.empty())
            return error;

        Decoder decoder;
        enter(Phase::open);
        if (!decoder.open(t.clip, t.frames))
            error = "decoder_open";
        else
            error = logs.capture(cursor, &t, phase);
        if (error.empty()) {
            enter(t.frames ? Phase::submit : Phase::malformed);
            Time start = Clock::now();
            if (!t.frames) {
                if (!decoder.malformed())
                    error = "malformed_rejection";
            } else if (!decoder.submit()) {
                error = "submit_or_hardware";
            } else {
                enter(Phase::drain);
                if (!decoder.drain())
                    error = "drain_or_output";
            }
            decodeMs = elapsed(start);
            if (error.empty())
                error = registry.read(t.drained, text);
            if (error.empty())
                error = logs.capture(cursor, &t, phase);
            if (error.empty() && t.step != Step::input)
                error = "input_unattributed";
        }

        Phase failedAt = phase;
        enter(Phase::close);
        decoder.close();
        t.output = decoder.output();
        if (!error.empty()) {
            phase = failedAt;
            return error;
        }

        error = t.postClose([&] { return logs.capture(cursor, &t, phase); },
                            [&] { return registry.read(t.closed, text); });
        if (!error.empty())
            return error;
        previousStats = text;
        return series.add(t, prime);
    }

    string run()
    {
        enter(Phase::preflight);
        if (!registry.find())
            return "video_service";
        Cursor preflight;
        auto error = logs.capture(preflight, nullptr, phase);
        if (!error.empty())
            return error;

        // The encoder and decoder share the exclusive native owner.
        Clip avc, hevc;
        double encodeMs[2];
        for (unsigned i = 0; i < 2; ++i) {
            enter(Phase::encode);
            auto start = Clock::now();
            Clip &clip = i ? hevc : avc;
            bool valid = generate(clip, i ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264);
            encodeMs[i] = elapsed(start);
            if (!valid) {
                [clips addObject:@{@"codec": i ? @"hvc1" : @"avc1", @"encode_ms": @(encodeMs[i]),
                                   @"encode_status": @(clip.status), @"pass": @NO, @"error": @"encode_or_headers"}];
                return "encode_or_headers";
            }
        }
        enter(Phase::preflight);
        error = logs.capture(cursor, nullptr, phase);
        if (!error.empty())
            return error;
        std::optional<Stats> initial;
        error = registry.read(initial, previousStats);
        if (error == "missing_stats") {
            auto start = Clock::now();
            Trial t(avc, Series::shortFrames, getpid());
            error = runTrial(t, true);
            warmup = summary(t, @"warmup", error, elapsed(start), decodeMs);
            if (!error.empty())
                return error;
        } else if (!error.empty()) {
            return error;
        }

        for (unsigned i = 0; i < Series::total; ++i) {
            @autoreleasepool {
                const auto request = Series::request(i);
                const Clip &clip = request.codec == avc.codec ? avc : hevc;
                auto start = Clock::now();
                Trial t(clip, request.frames, getpid());
                error = runTrial(t, false);
                NSMutableDictionary *row = summary(t, @(request.label), error, elapsed(start), decodeMs);
                if (i < 2) {
                    row[@"encode_ms"] = @(encodeMs[i]);
                    row[@"encode_status"] = @(clip.status);
                    [clips addObject:row];
                } else {
                    [trials addObject:row];
                }
                if (!error.empty())
                    return error;
                if (i == 1)
                    watchdog.markFullClipsComplete();
            }
        }
        cycle = {};
        enter(Phase::complete);
        return series.passed() ? "" : "reopen_incomplete";
    }

    int report(const string &error) const
    {
        const bool ac2Pass = series.completed >= 2;
        const bool ac3Pass = error.empty() && series.passed();
        auto label = error.empty() ? @"none" : @(error.c_str());
        NSMutableDictionary *ac2 = [@{
            @"pass": @(ac2Pass), @"error": ac2Pass ? @"none" : label, @"clips": clips
        } mutableCopy];
        if (warmup)
            ac2[@"warmup"] = warmup;
        unsigned cycles = 0;
        for (NSDictionary *row in trials)
            if ([row[@"label"] isEqual:@"cycle"] && [row[@"pass"] boolValue])
                ++cycles;
        auto accepted = [&](unsigned index) {
            return trials.count > index && [trials[index][@"pass"] boolValue];
        };
        NSDictionary *ac3 = @{
            @"pass": @(ac3Pass), @"error": ac2Pass ? label : @"not_run", @"cycles": @(cycles), @"trials": trials,
            @"reacquired": @(accepted(Series::cycles)), @"malformed_rejected": @(accepted(Series::cycles + 1)),
            @"after_malformed": @(accepted(Series::cycles + 2))
        };
        NSMutableDictionary *result = [@{@"observations": @{@"AC2": ac2, @"AC3": ac3},
                                         @"error": label, @"phase": @(name(phase))} mutableCopy];
        logs.addReport(result);
        NSData *data = [NSJSONSerialization dataWithJSONObject:result options:0 error:nil];
        if (!data || fwrite(data.bytes, 1, data.length, stdout) != data.length ||
            fputc('\n', stdout) == EOF || fflush(stdout) != 0)
            return 1;
        return ac2Pass && ac3Pass ? 0 : 1;
    }
};
} // namespace

#ifdef BALDUR_VT_SELF_TEST
int probeReportTest(unsigned completed, const std::string &error)
{
    Probe probe;
    probe.series.completed = completed;
    return probe.report(error);
}
#else
int main(int argc, char **)
{
    if (argc != 1)
        return 2;
    @autoreleasepool {
        Probe probe;
        return probe.report(probe.run());
    }
}
#endif
