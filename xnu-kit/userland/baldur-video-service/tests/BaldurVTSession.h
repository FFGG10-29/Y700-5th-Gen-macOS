// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "BaldurVTMedia.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <vector>

namespace baldur {

using Clock = std::chrono::steady_clock;
enum class Phase { preflight, encode, open, submit, drain, close, malformed, complete };
const char *name(Phase phase);
Clock::time_point deadline(Phase phase, Clock::time_point start, Clock::time_point cycle);

// A blocked VT call cannot check its own deadline.
class Watchdog {
public:
    Watchdog();
    ~Watchdog();
    void arm(Phase phase, Clock::time_point cycle = {}, Clock::time_point start = Clock::now());
    void markFullClipsComplete();
private:
    std::mutex mutex;
    std::condition_variable changed;
    Phase phase = Phase::preflight;
    const Clock::time_point overall = Clock::now() + std::chrono::minutes(12);
    Clock::time_point end = overall;
    bool done = false;
    bool fullClipsComplete = false;
    std::thread timer;
    void check() const;
};

struct Stats {
    uint32_t decOk, decErr, encOk, encErr;
    uint64_t frames, encoded, hits;
    uint32_t sid, codec, width, height, n, decoded, etype;
    int rc;
    static std::optional<Stats> parse(std::string_view line);
    bool advanced(const Stats &before, uint32_t sessions, uint32_t pictures) const;
};

inline std::string_view logReadError(bool direct, bool readError, std::optional<int> status, bool empty)
{
    if (readError || !status)
        return "log_reader_io";
    if (WIFSIGNALED(*status))
        return "log_reader_signalled";
    if (!WIFEXITED(*status))
        return "log_reader_io";
    if (WEXITSTATUS(*status))
        return direct ? "log_reader_exit" : "log_sudo_noninteractive_failed";
    return empty ? "log_reader_empty" : "";
}

// Keep the unfiltered cursor private. Only normalized video records reach the matcher.
class Cursor {
public:
    std::string advance(std::string next, std::vector<std::string> &records);
private:
    std::string previous;
};

enum class Step {
    idle, selected, format, reserved, opened, leased, ready, started, submitting, input, healthy, native, worker
};
struct Trial {
    const Clip &clip;
    unsigned frames; // Zero denotes the deliberate malformed AU.
    int pid;
    Step step = Step::idle;
    uint32_t sid = 0;
    unsigned dmaHeld = 0;
    std::optional<bool> residentLease;
    bool residentArenaReacquired = false;
    Output output{};
    std::optional<Stats> before, drained, closed;

    Trial(const Clip &source, unsigned count, int client) : clip(source), frames(count), pid(client) {}
    std::string observe(std::string_view record, Phase phase);
    std::string check(bool warmup = false) const;

    // First input already publishes this SID. Only sample final counters
    // after the worker returns, then close the log window around that read.
    template<class Capture, class Read>
    std::string postClose(Capture capture, Read read)
    {
        while (step != Step::worker) {
            auto error = capture();
            if (!error.empty())
                return error;
            if (step != Step::worker)
                std::this_thread::sleep_for(std::chrono::duration<double>(1.0 / kFrameRate));
        }
        auto error = read();
        return error.empty() ? capture() : error;
    }
};

struct Series {
    struct Request {
        CMVideoCodecType codec;
        unsigned frames;
        const char *label;
    };
    static Request request(unsigned index);
    static constexpr unsigned cycles = 10;
    static constexpr unsigned shortFrames = 3;
    static constexpr unsigned total = 2 + cycles + 3; // clips, cycles, reopen, rejection, reopen
    std::set<uint32_t> seen;
    uint32_t previousSid = 0;
    unsigned completed = 0;
    std::string add(Trial &trial, bool warmup = false);
    bool passed() const { return completed == total; }
};

} // namespace baldur
