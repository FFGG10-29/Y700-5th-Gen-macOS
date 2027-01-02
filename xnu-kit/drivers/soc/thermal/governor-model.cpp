// SPDX-License-Identifier: BSD-2-Clause-Patent
// Load-sequence model of the Sm8750Thermal CPU governor, built and run on the host:
//   c++ -std=c++17 -O2 -Wall -Wextra -I drivers/soc/thermal drivers/soc/thermal/governor-model.cpp -o governor-model
//   ./governor-model                    # regression tests, including the known rejection cases
//   ./governor-model --compare-sm8850   # JSON Lines, exits nonzero on any policy regression
//   ./governor-model --compare-sm8850-unrestricted   # apply the hardware delay to every downshift
//   ./governor-model --compare-sm8850-poll   # compare a downshift after the existing poll level read
// Eight cores in two shared-clock domains (cores 0-5, cores 6-7); a priority scheduler in the manner
// of the AMP one: a thread takes an idle recommended core, else preempts a lower priority there, else
// spills to an idle core of the other cluster when it may, else waits, and an idle core takes the
// best waiting thread; processor_info's 10 ms tick accounting ("core", 100 ms timer) vs event-driven
// csw schedutil (rate-limited by hardware switching delay, 100 ms idle fallback) and fixed max ("max").
// The level tables are representative SM8750 tables; the driver reads the real ones from SCMI.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include "Governor.h"
#include "ThermalEnvelope.h"
#include "ThermalPollPolicy.h"

using namespace sm8750thermal;

namespace {
constexpr uint64_t kTicksPerUs = 192;   // timestamps in 1/192 us here; only ratios matter
constexpr uint64_t kStep = 10 * kTicksPerUs, kSample = 100000 * kTicksPerUs, kTick = 10000 * kTicksPerUs;
constexpr unsigned kCores = 8;
constexpr unsigned domainOf(unsigned core) { return core < 6 ? 0 : 1; }
constexpr uint32_t kTable[2][16] = {
  {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600,
   1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800},
  {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
   2745600, 2841600, 3072000, 3321600, 3532800, 3801600, 4089600, 4320000}};

enum class Policy { core, task, max };
const char *policyName(Policy p) { return p == Policy::core ? "core" : p == Policy::task ? "sched" : "max"; }

struct Thread {
  const char *name;
  int prio;
  std::vector<unsigned> cores;   // recommended
  std::vector<unsigned> spill;   // used only when idle
  double periodMs = 0, workMcycles = 0, phaseMs = 0;   // periodic: work released every period
  double startMs = 0, stopMs = 1e9;                    // spinning: always runnable in [start, stop)
  // state
  double left = 0, done = 0;
  uint64_t nextRelease = 0;
  bool runnable = false, offThisStep = false;
  int core = -1, last = -1;
  governor::ThreadLoad load{};
  bool periodic() const { return periodMs > 0; }
};

Thread spin(const char *name, int prio, std::vector<unsigned> cores, std::vector<unsigned> spill,
            double start = 0, double stop = 1e9)
{
  Thread t{name, prio, cores, spill};
  t.startMs = start; t.stopMs = stop;
  return t;
}
// work given as milliseconds at 4.32 GHz
Thread periodic(const char *name, int prio, std::vector<unsigned> cores, std::vector<unsigned> spill,
                double period, double workMs, double phase = 0)
{
  Thread t{name, prio, cores, spill};
  t.periodMs = period; t.workMcycles = workMs * 4.32; t.phaseMs = phase;
  return t;
}

const std::vector<unsigned> kP = {6, 7}, kE = {0, 1, 2, 3, 4, 5}, kNone = {};

struct Result {
  double avgMhz[2]{}, topFraction[2]{}, lowFraction[2]{};
  std::vector<double> mcyclesPerSec;   // per thread
  std::vector<unsigned> levels[2];     // per 100 ms sample, after warm-up included
  double backlogMcycles = 0;
  std::vector<std::pair<uint64_t, unsigned>> trace[2];   // level transitions (now, level)
};

Result run(std::vector<Thread> threads, Policy policy, double seconds)
{
  scmi::Domain dom[2]{};
  uint64_t domainMask[2]{};
  for (unsigned c = 0; c < kCores; ++c) domainMask[domainOf(c)] |= uint64_t(1) << c;
  governor::SchedutilDomain sched[2]{};
  for (unsigned d = 0; d < 2; ++d) {
    dom[d].count = 16;
    dom[d].canSet = true;
    for (unsigned i = 0; i < 16; ++i) {
      dom[d].levels[i].khz = kTable[d][i];
      dom[d].levels[i].key = i;
    }
    sched[d].upRateLimitAbs = uint64_t(governor::upRateLimitUs(dom[d])) * kTicksPerUs;
    sched[d].downRateLimitAbs = uint64_t(governor::downRateLimitUs(dom[d])) * kTicksPerUs;
    sched[d].nextLevel = policy == Policy::max ? 15u : 0u;
    sched[d].maxLevel = 15u;
  }
  uint32_t level[2] = {policy == Policy::max ? 15u : 0u, policy == Policy::max ? 15u : 0u};
  governor::Tracker tracker;
  tracker.halfLife = 32000 * kTicksPerUs;
  tracker.base = 0;
  int running[kCores];
  for (auto &r : running) r = -1;
  uint64_t busy[kCores]{}, idle[kCores]{}, prevBusy[kCores]{}, prevIdle[kCores]{};
  bool prevValid = false;
  for (auto &t : threads) t.nextRelease = uint64_t(t.phaseMs * 1000) * kTicksPerUs;
  Result result;
  auto switchLevel = [&](unsigned d, uint64_t now, unsigned target) {
    const scmi::FastChannel fc{&level[d]};  // The model's firmware keys equal their OPP indices.
    if (sched[d].commitFast(fc, dom[d], target, [now] { return now; }) >= 0)
      result.trace[d].push_back({now, level[d]});
  };
  double khzTime[2]{};
  unsigned counted = 0, top[2]{}, low[2]{};
  const uint64_t end = uint64_t(seconds * 1e6) * kTicksPerUs, warm = 1000000 * kTicksPerUs;

  for (uint64_t now = kStep; now <= end; now += kStep) {
    const double ms = double(now) / kTicksPerUs / 1000;
    for (auto &t : threads) {
      t.offThisStep = false;
      if (t.periodic()) {
        while (now >= t.nextRelease) {
          t.left += t.workMcycles;
          t.nextRelease += uint64_t(t.periodMs * 1000) * kTicksPerUs;
        }
        t.runnable = t.left > 0;
      } else {
        t.runnable = ms >= t.startMs && ms < t.stopMs;
      }
    }
    int next[kCores];
    memcpy(next, running, sizeof(next));
    for (unsigned c = 0; c < kCores; ++c)
      if (next[c] >= 0 && !threads[next[c]].runnable) next[c] = -1;
    // Highest priority first: an idle allowed core (the last one if it is idle), else preempt a lower one.
    for (bool changed = true; changed;) {
      changed = false;
      int pick = -1;
      for (unsigned i = 0; i < threads.size(); ++i) {
        auto &t = threads[i];
        bool placed = false;
        for (unsigned c = 0; c < kCores; ++c) placed |= next[c] == int(i);
        if (!t.runnable || placed || t.offThisStep) continue;
        if (pick < 0 || t.prio > threads[pick].prio) pick = int(i);
      }
      if (pick < 0) break;
      auto &t = threads[pick];
      int where = -1;
      if (t.last >= 0 && next[t.last] < 0)
        for (unsigned c : t.cores) if (int(c) == t.last) where = t.last;
      for (unsigned c : t.cores) if (where < 0 && next[c] < 0) where = int(c);
      if (where < 0) {
        int victim = -1;
        for (unsigned c : t.cores)
          if (threads[next[c]].prio < t.prio && (victim < 0 || threads[next[c]].prio < threads[next[victim]].prio)) victim = int(c);
        if (victim >= 0) { threads[next[victim]].offThisStep = true; where = victim; }
      }
      for (unsigned c : t.spill) if (where < 0 && next[c] < 0) where = int(c);
      if (where >= 0) { next[where] = pick; changed = true; }
      else t.offThisStep = true;   // waits; reconsidered next step
    }
    for (unsigned c = 0; c < kCores; ++c) {
      if (next[c] == running[c]) continue;
      Thread *off = running[c] >= 0 ? &threads[running[c]] : nullptr;
      Thread *on = next[c] >= 0 ? &threads[next[c]] : nullptr;
      const unsigned d = domainOf(c);
      const uint32_t curKhz = dom[d].levels[level[d]].khz;
      const uint32_t maxKhz = dom[d].levels[15].khz;
      tracker.contextSwitch(c, now, off ? &off->load : nullptr, on ? &on->load : nullptr, curKhz, maxKhz);
      if (off) off->core = -1;
      if (on) { on->core = int(c); on->last = int(c); }
      running[c] = next[c];
      if (policy == Policy::task && sched[d].shouldUpdate(now)) {
        const uint32_t reqKhz = tracker.domainDemandKhz(domainMask[d], now, curKhz, maxKhz);
        const unsigned target = scmi::slowestAtLeast(dom[d], reqKhz);
        switchLevel(d, now, target);
      }
    }
    for (unsigned c = 0; c < kCores; ++c) {
      if (running[c] < 0) { idle[c] += kStep; continue; }
      busy[c] += kStep;
      auto &t = threads[running[c]];
      const double mcycles = kTable[domainOf(c)][level[domainOf(c)]] / 1000.0 * (double(kStep) / kTicksPerUs) / 1e6;
      t.done += mcycles;
      if (t.periodic()) t.left -= mcycles;
    }
    for (unsigned d = 0; d < 2; ++d) khzTime[d] += kTable[d][level[d]] * double(kStep);
    if (now % kSample) continue;

    unsigned windowBusy[2]{};
    for (unsigned c = 0; c < kCores; ++c) {
      // processor_info: whole 10 ms ticks of each state (baseline "core" policy)
      const uint64_t b = busy[c] / kTick, i = idle[c] / kTick;
      const uint64_t db = b - prevBusy[c], di = i - prevIdle[c];
      prevBusy[c] = b; prevIdle[c] = i;
      const unsigned load = prevValid && db + di ? unsigned(db * 1000 / (db + di)) : 1000;
      if (load > windowBusy[domainOf(c)]) windowBusy[domainOf(c)] = load;
    }
    prevValid = true;
    for (unsigned d = 0; d < 2; ++d) {
      if (policy == Policy::core) {
        level[d] = governor::loadLevel(dom[d], level[d], windowBusy[d]);
      } else if (policy == Policy::task) {
        // 100 ms fallback handles quiescent idle decay when no csw arrives.
        const uint32_t curKhz = dom[d].levels[level[d]].khz;
        const uint32_t reqKhz = tracker.domainDemandKhz(domainMask[d], now, curKhz, dom[d].levels[15].khz);
        const unsigned liveTarget = scmi::slowestAtLeast(dom[d], reqKhz);
        switchLevel(d, now, liveTarget);
      }
      result.levels[d].push_back(level[d]);
      if (now > warm) { top[d] += level[d] == 15; low[d] += level[d] <= 2; }
    }
    if (now > warm) ++counted;
  }
  for (unsigned d = 0; d < 2; ++d) {
    result.avgMhz[d] = khzTime[d] / double(end) / 1000;
    result.topFraction[d] = double(top[d]) / counted;
    result.lowFraction[d] = double(low[d]) / counted;
  }
  for (auto &t : threads) {
    result.mcyclesPerSec.push_back(t.done / seconds);
    if (t.periodic()) result.backlogMcycles += t.left;
  }
  return result;
}

int failures = 0;
void check(bool ok, const char *what)
{
  printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
  failures += !ok;
}

struct Runs { Result core, task, max; };
Runs scenario(const char *title, const std::vector<Thread> &threads, double seconds, unsigned shown)
{
  printf("\n%s\n", title);
  Runs runs{run(threads, Policy::core, seconds), run(threads, Policy::task, seconds), run(threads, Policy::max, seconds)};
  for (auto [policy, r] : {std::pair{Policy::core, &runs.core}, {Policy::task, &runs.task}, {Policy::max, &runs.max}}) {
    printf("  %-5s domain0 %4.0f MHz (top %3.0f%%, low %3.0f%%)  domain1 %4.0f MHz (top %3.0f%%, low %3.0f%%)",
           policyName(policy), r->avgMhz[0], 100 * r->topFraction[0], 100 * r->lowFraction[0],
           r->avgMhz[1], 100 * r->topFraction[1], 100 * r->lowFraction[1]);
    for (unsigned i = 0; i < shown; ++i) printf("  %s %.0f Mc/s", threads[i].name, r->mcyclesPerSec[i]);
    printf("\n");
  }
  return runs;
}

double sum(const std::vector<double> &v) { double s = 0; for (double x : v) s += x; return s; }

// The desktop's own work, as in the measurement: compositor frames on the fast cores, light daemons on the others.
std::vector<Thread> desktop()
{
  return {periodic("compositor", 79, kP, kE, 1000.0 / 120, 1.5),
          periodic("render", 79, kP, kE, 1000.0 / 120, 0.5, 1.2),
          periodic("workloop", 80, kP, kE, 100, 0.3, 0.5),
          periodic("daemon", 31, kE, kP, 3, 0.1)};
}

namespace sm8850 {
using governor::FastRequest;
enum class Limits { Stock, DownOnly, Symmetric, Unrestricted, SettledPoll };
enum Workload {
  Burst, Frame60, Frame120, Frame165, Touch, Saturated, Migration, Boost, Thermal, Stale, Idle,
  DualBurst, Frame165Phase70200, Frame165Phase70250, Frame165Phase70300, Frame165Phase70550, Frame165Phase94000,
  Frame60Phase9468, Frame60Phase79730,
  Frame60NearPoll, Frame120NearPoll, Frame165NearPoll, PollDualBurst, WarmTail, Count, SettleBurst
};
constexpr unsigned start = 600000, poll = poll_policy::kBasePeriodMs * 1000, end = start + 15 * poll + 1000;
// The synthetic burst spans half the stock 5 ms down interval in Governor.h.
constexpr unsigned burstUs = 2500;
constexpr unsigned readbackPoll = start + 5 * poll;
struct Trace { Workload kind; const char *name; unsigned hz, jobs, phase = 1000; };
constexpr Trace traces[] = {
    {Burst, "burst-block", 0, 1}, {Frame60, "periodic-60", 60, 60}, {Frame120, "periodic-120", 120, 120},
    {Frame165, "periodic-165", 165, 165}, {Touch, "touch", 120, 120}, {Saturated, "saturated", 1000, 100},
    {Migration, "migration", 0, 1}, {Boost, "input-boost", 0, 1}, {Thermal, "thermal-clamp", 0, 1, poll - 200},
    {Stale, "stale-sensors", 0, 1, 11 * poll - 200}, {Idle, "idle", 0, 0},
    {DualBurst, "dual-burst", 0, 2},
    {Frame165Phase70200, "periodic-165-phase-70200", 165, 165, 70200},
    {Frame165Phase70250, "periodic-165-phase-70250", 165, 165, 70250},
    {Frame165Phase70300, "periodic-165-phase-70300", 165, 165, 70300},
    {Frame165Phase70550, "periodic-165-phase-70550", 165, 165, 70550},
    {Frame165Phase94000, "periodic-165-phase-94000", 165, 165, 94000},
    {Frame60Phase9468, "periodic-60-phase-9468", 60, 60, 9468},
    {Frame60Phase79730, "periodic-60-phase-79730", 60, 60, 79730},
    {Frame60NearPoll, "periodic-60-phase-96500", 60, 60, 96500},
    {Frame120NearPoll, "periodic-120-phase-96500", 120, 120, 96500},
    {Frame165NearPoll, "periodic-165-phase-96500", 165, 165, 96500},
    {PollDualBurst, "dual-burst-near-poll", 0, 2, 96500},
    {WarmTail, "warm-tail", 0, 23}};
// The 45 us SET report in OnePlus #554 is a sensitivity case, not a measured SM8850 delay.
struct Timing { const char *name; unsigned fc, domain, latency, hardware; };
constexpr Timing timings[] = {
    {"fc500", 500, 500, 30, 500}, {"fc45", 45, 500, 30, 45}, {"domain500", 0, 500, 30, 500},
    {"opp30", 0, 0, 30, 45}, {"domain6000", 0, 6000, 30, 6000}, {"absent", 0, 0, 0, 1500}};
// Synthetic delays from envelope_governor.cpp's delayed second write and mock PDP (Scmi.h Level::latencyUs).
constexpr unsigned writeUs = 10, transitionUs = 30;
// One 2.5 ms Perf burst: 10 us in the scheduler write, 30 us of work at OPP 0, then 2460 us at OPP 11.
constexpr uint64_t burstWork = 384000ULL * transitionUs + 1704000ULL * (burstUs - writeUs - transitionUs);
constexpr uint64_t settleWork = 30ULL * 2064000 + 2460ULL * 2184000;
struct SettleFixture {
  const char *name;
  unsigned history, phase, getUs;
  int wakeFromGet;
  unsigned wakeWork;
  bool different = false, renew = false;
};
struct Job {
  unsigned release, deadline, completion = 0;
  uint64_t work;  // kHz * us, or 1000 units per CPU cycle
  bool operator==(const Job &j) const
  {
    return release == j.release && deadline == j.deadline && completion == j.completion && work == j.work;
  }
};
struct Write {
  unsigned request, complete, effective, level, cap;
  int schedulerCore;
  FastRequest kind;
  bool operator==(const Write &w) const
  {
    return request == w.request && complete == w.complete && effective == w.effective && level == w.level &&
           cap == w.cap && schedulerCore == w.schedulerCore && kind == w.kind;
  }
};

struct SchedulerObservation {
  unsigned at, demandKhz, commanded, effective;
  governor::SchedutilDomain state;

  bool operator==(const SchedulerObservation &o) const
  {
    return at == o.at && demandKhz == o.demandKhz && commanded == o.commanded && effective == o.effective &&
           state.nextLevel == o.state.nextLevel && state.maxLevel == o.state.maxLevel &&
           state.lastUpdate == o.state.lastUpdate && state.upRateLimitAbs == o.state.upRateLimitAbs &&
           state.downRateLimitAbs == o.state.downRateLimitAbs;
  }
};

struct FirstBlockProbe {
  unsigned level = 0;
  bool substitute = false;
  std::vector<SchedulerObservation> prefix{};
  unsigned wakeDispatchAt = 0, wakeDemandEvaluations = 0;
};

unsigned workerCore(unsigned domain) { return domain ? 6 : 0; }

struct Cluster {
  scmi::Domain dom{};
  governor::SchedutilDomain ds{};
  uint32_t reg = 0;
  unsigned commanded = 0, effective = 0, highIdle = 0, clamps = 0;
  unsigned idleDownUs = 0;
  std::vector<Write> writes;

  bool setup(unsigned d, Timing timing, Limits limits)
  {
    dom.canSet = true;
    dom.count = d ? 29 : 28;
    dom.rateLimitUs = timing.domain;
    ds.maxLevel = dom.count - 1;
    for (unsigned i = 0; i < dom.count; ++i) {
      const unsigned khz = d ? (i == 28 ? 4608000 : 883200 + i * 128000)
                             : (i == 27 ? 3628800 : 384000 + i * 120000);
      dom.levels[i] = {i, i, khz, timing.latency};
    }
    scmi::FastChannel channel{&reg};
    channel.rateLimitUs = timing.fc;
    const auto hw = governor::rateLimitUs(dom, channel.rateLimitUs);
    ds.upRateLimitAbs = limits == Limits::Symmetric ? hw : governor::upRateLimitUs(dom, timing.fc);
    ds.downRateLimitAbs = limits == Limits::Symmetric ? hw : governor::downRateLimitUs(dom, timing.fc);
    const bool hasTiming = channel.rateLimitUs || dom.rateLimitUs || dom.levels[dom.count - 1].latencyUs;
    const auto idle = hasTiming && dom.canSet && channel.ready() ? hw : ds.downRateLimitAbs;
    if (limits == Limits::Unrestricted) ds.downRateLimitAbs = idle;
    if (limits == Limits::DownOnly && idle < ds.downRateLimitAbs) idleDownUs = idle;
    return channel.ready() && hw == timing.hardware;
  }

  bool canReturnEarly() const
  {
    if (writes.empty()) return false;
    const auto &last = writes.back();
    if (last.kind != FastRequest::Demand || last.level == 0) return false;
    if (writes.size() == 1) return true;
    const auto &previous = writes[writes.size() - 2];
    return previous.level == 0 && last.request >= previous.complete + poll;
  }

  governor::SchedutilDomain stateFor(unsigned level, FastRequest request) const
  {
    // Keep the experimental delay in this host model. Use stock directional checks on each attempt.
    auto state = ds;
    if (idleDownUs && request == FastRequest::Demand && !level && canReturnEarly())
      state.downRateLimitAbs = idleDownUs;
    return state;
  }

  uint32_t khz(unsigned level) const { return dom.levels[level].khz; }
  uint32_t maxKhz() const { return khz(dom.count - 1); }

  void advance(unsigned now)
  {
    if (writes.empty()) return;
    const auto &w = writes.back();
    if (now == w.complete) commanded = w.level;
    if (now == w.effective) effective = w.level;
  }
};

struct Replay {
  Cluster cpu[2];
  std::vector<Job> jobs;
  unsigned schedulerBlockedUntil[governor::Tracker::kCores]{};
  unsigned done = 0, missed = 0, p95 = 0, blockTarget = 0;
  unsigned settled = 0, selected = 0, historyP95 = 0, wakeTarget = 0;
  unsigned candidateLevel = 0, candidateTarget = 0, candidateWrites = 0, candidateSince = 0;
  unsigned interactiveEst = 0, otherEst = 0;
  bool valid = true;

  void commit(unsigned d, unsigned now, unsigned level, FastRequest request, int schedulerCore = -1)
  {
    commit(d, now, level, request, cpu[d].stateFor(level, request), schedulerCore);
  }

  void commit(unsigned d, unsigned now, unsigned level, FastRequest request,
              governor::SchedutilDomain attempt, int schedulerCore)
  {
    auto &c = cpu[d];
    auto &ds = c.ds;
    const auto prev = c.writes.empty() ? 0 : c.writes.back().complete;
    const auto current = c.writes.empty() ? 0 : c.writes.back().level;
    valid &= ds.lastUpdate == prev && ds.nextLevel == current && c.reg == current;
    const bool clamp = request == FastRequest::Clamp;
    const auto limit = level > current ? attempt.upRateLimitAbs : attempt.downRateLimitAbs;
    const bool allowed = !prev || (now >= prev && now - prev >= limit);
    const bool changed = request == FastRequest::RiseOnly ? level > current : level != current;
    const auto clock = [&] { return c.reg == level ? now + writeUs : now; };
    const int applied = attempt.commitFast({&c.reg}, c.dom, level, clock, request);
    if (applied < 0) {
      valid &= !clamp && !(allowed && changed) && attempt.lastUpdate == prev && attempt.nextLevel == current &&
               c.reg == current;
      return;
    }
    ds.lastUpdate = attempt.lastUpdate;
    ds.nextLevel = attempt.nextLevel;
    valid &= level <= ds.maxLevel && unsigned(applied) == level && c.reg == level && ds.lastUpdate == now + writeUs;
    valid &= clamp || (allowed && changed);
    // These fixtures never replace an in-flight transition, including at the emergency poll.
    valid &= c.writes.empty() || now >= c.writes.back().effective;
    const auto complete = unsigned(ds.lastUpdate);
    c.writes.push_back({now, complete, complete + transitionUs, level, ds.maxLevel, schedulerCore, request});
    if (schedulerCore >= 0) schedulerBlockedUntil[schedulerCore] = complete;
    c.clamps += clamp;
  }
};

struct PollReadback {
  unsigned finish = 0, previousWrite = 0, floor = 0;
  uint64_t boostUntil = 0;
};

bool sameInput(const std::vector<Job> &input, const Replay &r)
{
  return std::equal(input.begin(), input.end(), r.jobs.begin(), r.jobs.end(), [](const Job &a, const Job &b) {
    return a.release == b.release && a.deadline == b.deadline && a.work == b.work;
  });
}

std::vector<Job> releases(Trace trace)
{
  const unsigned first = start + trace.phase;
  if (trace.kind == DualBurst || trace.kind == PollDualBurst) {
    const unsigned second = trace.kind == DualBurst ? first + burstUs + 50 : start + poll + 50;
    return {{first, first + 5000, 0, burstWork}, {second, second + 5000, 0, burstWork}};
  }
  if (trace.kind == WarmTail) {
    std::vector<Job> jobs;
    for (unsigned i = 0; i < 20; ++i)
      jobs.push_back({first + i * 1000000 / 60, first + (i + 1) * 1000000 / 60, 0, burstWork});
    // Sustained work leaves Perf at OPP 26 after the poll. Model a 2.5 ms rise to 27,
    // then twice the same work arriving 50 us after the block with a 5 ms budget.
    constexpr uint64_t tail = 3504000ULL * transitionUs + 3628800ULL * (burstUs - writeUs - transitionUs);
    jobs.push_back({start + 334333, start + 501000, 0, 325000000000ULL});
    jobs.push_back({start + 501000, start + 506000, 0, tail});
    jobs.push_back({start + 503550, start + 508550, 0, 2 * tail});
    return jobs;
  }
  const auto at = [&](unsigned i) { return first + (trace.hz ? i * 1000000 / trace.hz : i * poll); };
  std::vector<Job> jobs;
  const auto work = trace.kind == Touch ? burstWork / 5 : burstWork;
  for (unsigned i = 0; i < trace.jobs; ++i) jobs.push_back({at(i), at(i + 1), 0, work});
  return jobs;
}

Replay runTrace(Trace trace, Timing timing, Limits limits, const std::vector<Job> &input,
                const SettleFixture *fixture = nullptr, FirstBlockProbe *probe = nullptr)
{
  Replay r;
  r.jobs = input;
  for (unsigned d = 0; d < 2; ++d) r.valid &= r.cpu[d].setup(d, timing, limits);
  governor::Tracker tracker;
  tracker.halfLife = 32000;
  // A previous run at the top OPP leaves UTIL_EST behind after instantaneous load decays.
  governor::ThreadLoad worker{}, interactive{}, other{};
  auto *active = &worker;
  const unsigned max = r.cpu[0].maxKhz();
  tracker.contextSwitch(0, 1000, nullptr, &worker, max, max);
  tracker.contextSwitch(0, 9400, &worker, nullptr, max, max);
  if (fixture) {
    tracker.contextSwitch(1, 1000, nullptr, &interactive, max, max);
    tracker.contextSwitch(1, 17000, &interactive, nullptr, max, max);
    tracker.contextSwitch(2, 20000, nullptr, &other, max, max);
    tracker.contextSwitch(2, 220000, &other, nullptr, max, max);
    r.interactiveEst = interactive.fiEst;
    r.otherEst = other.fiEst;
  }
  auto demandKhz = [&](unsigned d, unsigned now, bool returning = false) {
    if (returning) ++probe->wakeDemandEvaluations;
    const auto &c = r.cpu[d];
    return tracker.domainDemandKhz(d ? 0xc0 : 0x3f, now, c.khz(c.commanded), c.maxKhz(), c.khz(c.ds.maxLevel), d);
  };
  auto target = [&](unsigned d, unsigned now) { return scmi::slowestAtLeast(r.cpu[d].dom, demandKhz(d, now)); };
  enum class Dispatch { Run, Idle, Quantum };
  auto schedule = [&](unsigned d, unsigned now, Dispatch event) {
    auto &c = r.cpu[d];
    auto &ds = c.ds;
    const bool returning = probe && !d && trace.kind == DualBurst && event == Dispatch::Run && r.done == 1;
    if (returning) probe->wakeDispatchAt = now;
    if (!ds.shouldUpdate(now, true)) return;  // SchedulerCallbacks.inc checks up before computing demand.
    const auto demand = demandKhz(d, now, returning);
    unsigned level = ds.clampLevel(scmi::slowestAtLeast(c.dom, demand));
    const bool firstBlock = probe && !d && event == Dispatch::Idle && r.done == 1;
    if (firstBlock || (probe && !d && event == Dispatch::Run && !r.done))
      probe->prefix.push_back({now, demand, c.commanded, c.effective, ds});
    const bool quantum = event == Dispatch::Quantum;
    const auto request = quantum ? FastRequest::RiseOnly : FastRequest::Demand;
    const bool counterfactual = firstBlock && probe->substitute && !level && c.writes.size() == 1 &&
                                c.writes.front().kind == FastRequest::Demand && c.writes.front().level > 0 &&
                                c.writes.front().complete <= now;
    if (counterfactual) level = probe->level;
    auto attempt = c.stateFor(level, request);
    // This interval is local to the first block. The directional gate and commitFast see the same attempt.
    if (counterfactual) attempt.downRateLimitAbs = governor::rateLimitUs(c.dom, timing.fc);
    const bool rising = level > ds.nextLevel;
    if (level == ds.nextLevel || (quantum && !rising) || !attempt.shouldUpdate(now, rising)) return;
    r.commit(d, now, level, request, attempt, int(workerCore(d)));
  };
  auto change = [&](unsigned d, unsigned now, bool on) {
    const auto &c = r.cpu[d];
    if (on && fixture && r.done >= fixture->history)
      active = r.done > fixture->history && fixture->different ? &other : &interactive;
    tracker.contextSwitch(workerCore(d), now, on ? nullptr : active, on ? active : nullptr,
                          c.khz(c.commanded), c.maxKhz());
    if (!on && trace.kind == Burst) r.blockTarget = target(d, now);
    if (fixture && r.done == fixture->history + 1) {
      if (on) r.wakeTarget = target(d, now);
      else r.blockTarget = target(d, now);
    }
    schedule(d, now, on ? Dispatch::Run : Dispatch::Idle);
  };
  uint64_t left = input.empty() ? 0 : input.front().work;
  unsigned domain = 0, released = 0, dispatch = 0;
  bool running = false;
  PollReadback readback;
  const unsigned hidAt = fixture ? start + fixture->phase - 1000 : 0;
  const unsigned renewAt = fixture && fixture->renew ? unsigned(int(readbackPoll + fixture->getUs) + fixture->wakeFromGet) : 0;
  auto idlePerf = [&] {
    for (unsigned core = 0; core < 6; ++core) {
      if (!tracker.cores[core].rqStamp || tracker.cores[core].rqRunning) return false;
    }
    return true;
  };
  if (fixture) {
    // Actual prior idle context switches make each participating core known at the poll.
    for (unsigned core = 3; core < 6; ++core) {
      governor::ThreadLoad daemon{};
      tracker.contextSwitch(core, 300000, nullptr, &daemon, r.cpu[0].khz(0), max);
      tracker.contextSwitch(core, 300150, &daemon, nullptr, r.cpu[0].khz(0), max);
    }
  }
  // One FIFO worker earns service only after its core's synchronous scheduler write completes.
  // Drain and the final poll stay within the 2 s base-period regime of ThermalPollPolicy.h.
  for (unsigned now = start; now < end; ++now) {
    for (auto &c : r.cpu) c.advance(now);
    const bool release = released < input.size() && input[released].release == now;
    if (release) ++released;
    if ((trace.kind == Touch && release) || (trace.kind == Boost && now == input[0].release + 200) ||
        (fixture && (now == hidAt || now == renewAt))) {
      tracker.boostInput(now, governor::kInputBoostDurationMs * 1000);
      r.valid &= tracker.inputBoostFloorKhz(0, now) == governor::kInputBoostFloorPerfKhz &&
                 tracker.inputBoostFloorKhz(1, now) == 0;
      for (unsigned d = 0; d < 2; ++d) {
        auto &c = r.cpu[d];
        const auto level = c.ds.clampLevel(scmi::slowestAtLeast(c.dom, governor::inputBoostTargetKhz(d)));
        if (level > c.ds.nextLevel && c.ds.shouldUpdate(now, true)) r.commit(d, now, level, FastRequest::RiseOnly);
      }
    }
    if (running != (r.done < released)) {
      running = !running;
      change(domain, now, running);
      dispatch = now;
    }
    if (trace.kind == Migration && now == input[0].release + 1200) {
      r.valid &= running;
      change(0, now, false);
      domain = 1;
      change(1, now, true);
      dispatch = now;
    }
    if (running && now > dispatch && (now - dispatch) % 10000 == 0) schedule(domain, now, Dispatch::Quantum);
    if ((now - start) % poll == 0) {
      const bool healthy = trace.kind != Stale || now - start <= baldur::sm8850::kTsensStaleMs * 1000;
      for (unsigned d = 0; d < 2; ++d) {
        auto &c = r.cpu[d];
        bool skin = false;
        const unsigned junction = trace.kind == Thermal && now > start ? 0 : c.dom.count - 1;
        c.ds.maxLevel = envelope::sm8850EffectiveCeiling(c.dom, 0, healthy, junction, 0, skin);
        const bool clamp = c.ds.nextLevel > c.ds.maxLevel;
        const unsigned demand = target(d, now);
        if (fixture && !d && now == readbackPoll) {
          r.candidateLevel = c.ds.nextLevel;
          r.candidateTarget = demand;
          r.candidateWrites = unsigned(c.writes.size());
          r.candidateSince = unsigned(now - c.ds.lastUpdate);
        }
        if (fixture && !d && !clamp && limits == Limits::SettledPoll) {
          const auto floor = scmi::slowestAtLeast(c.dom, tracker.inputBoostFloorKhz(d, now));
          const auto hardware = governor::rateLimitUs(c.dom, timing.fc);
          const bool reported = timing.fc || c.dom.rateLimitUs || c.dom.levels[c.dom.count - 1].latencyUs;
          const bool hardwareReady = reported && hardware < governor::kDownRateLimitUs &&
                                     now >= c.ds.lastUpdate && now - c.ds.lastUpdate >= hardware;
          const bool oneStep = floor && demand == floor && c.ds.nextLevel == floor + 1 && c.writes.size() >= 2 &&
                               c.writes.back().kind == FastRequest::Demand && c.writes[c.writes.size() - 2].level == floor;
          const scmi::FastChannel channel{&c.reg};
          if (oneStep && c.dom.canSet && channel.ready() && idlePerf() && hardwareReady &&
              !c.ds.shouldUpdate(now, false) && c.writes.size() - r.settled >= (r.settled + 1) * 20) {
            readback = {now + fixture->getUs, unsigned(c.ds.lastUpdate), floor, tracker.inputBoostUntilAbs};
            ++r.selected;
          }
        }
        r.commit(d, now, demand, clamp ? FastRequest::Clamp : FastRequest::Demand);
      }
    }
    // This is the end of the existing synthetic GET, with a fresh target and the normal SET guard.
    // Runnable events at the same instant take precedence over the idle recheck.
    if (readback.finish == now) {
      auto &c = r.cpu[0];
      const auto floor = scmi::slowestAtLeast(c.dom, tracker.inputBoostFloorKhz(0, now));
      const scmi::FastChannel channel{&c.reg};
      if (c.dom.canSet && channel.ready() && floor == readback.floor && tracker.inputBoostUntilAbs == readback.boostUntil &&
          c.ds.lastUpdate == readback.previousWrite && c.ds.nextLevel == floor + 1 && c.effective == c.ds.nextLevel &&
          floor <= c.ds.maxLevel && target(0, now) == floor &&
          idlePerf() && c.ds.shouldUpdate(now, false)) {
        const auto before = c.writes.size();
        r.commit(0, now, floor, FastRequest::Demand);
        r.settled += c.writes.size() > before;
      }
      readback = {};
    }
    for (unsigned d = 0; d < 2; ++d) {
      auto &c = r.cpu[d];
      if (running && domain == d) {
        if (now < r.schedulerBlockedUntil[workerCore(d)]) continue;
        const auto service = c.khz(c.effective);
        if (left > service) left -= service;
        else {
          r.jobs[r.done++].completion = now + 1;
          if (r.done < input.size()) left = input[r.done].work;
        }
      } else if (c.effective && c.effective > target(d, now)) ++c.highIdle;
    }
  }
  r.valid &= released == trace.jobs && r.done == released && !running && sameInput(input, r);
  std::vector<unsigned> latency;
  for (auto &job : r.jobs) {
    if (job.completion <= job.release || job.deadline <= job.release) { r.valid = false; continue; }
    latency.push_back(job.completion - job.release);
    r.missed += job.completion > job.deadline;
  }
  std::sort(latency.begin(), latency.end());
  if (!latency.empty()) r.p95 = latency[(latency.size() * 95 - 1) / 100];
  if (fixture && fixture->history) {
    latency.clear();
    for (unsigned i = 0; i < fixture->history; ++i) latency.push_back(r.jobs[i].completion - r.jobs[i].release);
    std::sort(latency.begin(), latency.end());
    r.historyP95 = latency[(latency.size() * 95 - 1) / 100];
  }
  for (const auto &c : r.cpu) r.valid &= c.writes.empty() || c.writes.back().effective < end;
  if (r.done) r.valid &= r.jobs.back().completion < start + 15 * poll;
  if (trace.kind == Thermal || trace.kind == Stale) {
    const auto &c = r.cpu[0];
    r.valid &= c.clamps == 1 && !c.ds.maxLevel && c.writes.size() == 2 &&
               c.writes.back().request == input[0].release + 200 && !c.writes.back().level;
  }
  if (trace.kind == Touch || trace.kind == Boost) {
    const auto &c = r.cpu[0];
    // With a slow domain both the HID event and the block can precede the next permitted rise.
    const bool eligible = trace.kind == Touch || c.ds.upRateLimitAbs + writeUs <= burstUs;
    const bool boosted = std::any_of(c.writes.begin(), c.writes.end(), [&](const Write &w) {
      return c.khz(w.level) >= governor::inputBoostTargetKhz(0);
    });
    r.valid &= r.cpu[1].writes.empty() && boosted == eligible;
  }
  if (trace.kind == Migration) r.valid &= !r.cpu[1].writes.empty();
  if (trace.kind == Idle) r.valid &= r.cpu[0].writes.empty() && r.cpu[1].writes.empty();
  return r;
}

// jobs_us = [release, deadline, completion]. Commands are grouped by domain, with times in us:
// [domain, request, write completion, OPP effective, level, ceiling].
// scheduler_blocks_us = [core, request, write completion], with an exclusive end.
// Idle-high counts time above live demand with no worker scheduled in the domain.
void report(const Replay &r, Trace trace, Timing t, const char *policy, const SettleFixture *fixture = nullptr)
{
  const auto &a = r.cpu[0], &b = r.cpu[1];
  printf("{\"trace\":\"%s\",\"timing\":\"%s\",\"policy\":\"%s\",\"valid\":%s,"
         "\"up_us\":%u,\"down_us\":%u,\"normal_down_us\":%u,\"idle_window_us\":%u,"
         "\"writes\":[%zu,%zu],\"idle_high_us\":[%u,%u],"
         "\"released\":%zu,\"completed\":%u,\"missed\":%u,\"p95_us\":%u,\"clamps\":[%u,%u],"
         "\"block_target\":%u,\"jobs_us\":[", trace.name, t.name, policy, r.valid ? "true" : "false",
         unsigned(a.ds.upRateLimitAbs), a.idleDownUs ? a.idleDownUs : unsigned(a.ds.downRateLimitAbs),
         unsigned(a.ds.downRateLimitAbs), a.idleDownUs ? poll : 0, a.writes.size(), b.writes.size(),
         a.highIdle, b.highIdle, r.jobs.size(), r.done, r.missed, r.p95, a.clamps, b.clamps, r.blockTarget);
  for (const auto &j : r.jobs)
    printf("%s[%u,%u,%u]", &j == r.jobs.data() ? "" : ",", j.release, j.deadline, j.completion);
  printf("],\"commands\":[");
  bool first = true;
  for (unsigned d = 0; d < 2; ++d) for (const auto &w : r.cpu[d].writes) {
    printf("%s[%u,%u,%u,%u,%u,%u]", first ? "" : ",", d, w.request, w.complete, w.effective, w.level, w.cap);
    first = false;
  }
  printf("],\"scheduler_blocks_us\":[");
  first = true;
  for (const auto &c : r.cpu) for (const auto &w : c.writes) {
    if (w.schedulerCore < 0) continue;
    printf("%s[%d,%u,%u]", first ? "" : ",", w.schedulerCore, w.request, w.complete);
    first = false;
  }
  printf("]");
  if (trace.kind == WarmTail || trace.kind == SettleBurst) {
    printf(",\"job_work_cycles\":[");
    for (const auto &j : r.jobs)
      printf("%s%llu", &j == r.jobs.data() ? "" : ",", static_cast<unsigned long long>(j.work / 1000));
    printf("]");
  }
  if (fixture) {
    printf(",\"selected\":%u,\"settled\":%u,\"history_p95_us\":%u,\"wake_target\":%u,"
           "\"candidate\":[%u,%u,%u,%u],\"trained_est\":[%u,%u],\"get_us\":%u,\"job_workers\":[",
           r.selected, r.settled, r.historyP95, r.wakeTarget, r.candidateLevel, r.candidateTarget,
           r.candidateWrites, r.candidateSince, r.interactiveEst, r.otherEst, fixture->getUs);
    for (unsigned i = 0; i < r.jobs.size(); ++i) {
      const char *worker = i < fixture->history ? "history" :
                           (i == fixture->history || !fixture->different ? "interactive" : "high-demand");
      printf("%s\"%s\"", i ? "," : "", worker);
    }
    printf("]");
  }
  printf("}\n");
}

unsigned frequency(Workload kind)
{
  switch (kind) {
    case Frame60: case Frame60Phase9468: case Frame60Phase79730: case Frame60NearPoll: return 60;
    case Frame120: case Frame120NearPoll: case Touch: return 120;
    case Frame165: case Frame165Phase70200: case Frame165Phase70250: case Frame165Phase70300:
    case Frame165Phase70550: case Frame165Phase94000: case Frame165NearPoll: return 165;
    case Saturated: return 1000;
    default: return 0;
  }
}

bool validFixtures()
{
  if (sizeof(timings) / sizeof(*timings) != 6 || sizeof(traces) / sizeof(*traces) != Count) return false;
  for (const auto &t : timings) for (const auto *prev = timings; prev != &t; ++prev) {
    if (!strcmp(t.name, prev->name) || (t.fc == prev->fc && t.domain == prev->domain && t.latency == prev->latency))
      return false;
  }
  for (const auto &trace : traces) {
    if (trace.kind != &trace - traces) return false;
    for (const auto *prev = traces; prev != &trace; ++prev)
      if (!strcmp(trace.name, prev->name)) return false;
  }
  return true;
}

bool validInput(Trace trace, const std::vector<Job> &input)
{
  const auto hz = frequency(trace.kind);
  unsigned count = hz ? hz : 1;
  switch (trace.kind) {
    case Idle: count = 0; break;
    case Saturated: count = 100; break;
    // Both variants need the initial block and the same worker's return, as in tests/envelope_governor.cpp.
    case DualBurst: case PollDualBurst: count = 2; break;
    case WarmTail: count = 23; break;
    default: break;
  }
  if (trace.hz != hz || trace.jobs != count || input.size() != count) return false;
  if (!input.empty() && input.front().release != start + trace.phase) return false;
  unsigned prev = start - 1;
  for (unsigned i = 0; i < input.size(); ++i) {
    const auto &job = input[i];
    if (job.release <= prev || job.deadline <= job.release || job.deadline >= end || job.completion || !job.work)
      return false;
    if (hz && (job.release != start + trace.phase + i * 1000000 / hz ||
               job.deadline != start + trace.phase + (i + 1) * 1000000 / hz)) return false;
    prev = job.release;
  }
  return true;
}

struct Comparison {
  bool comparable, deadlines, latency;
  unsigned overBudgetDomains = 0;
  bool passes() const { return comparable && deadlines && latency && !overBudgetDomains; }
};

Comparison assess(Trace trace, Timing timing, const Replay &stock, const Replay &down, const Replay &full)
{
  Comparison result{stock.valid && down.valid && full.valid && down.done == stock.done,
                    down.missed <= stock.missed, !trace.hz || down.p95 * 100ULL <= stock.p95 * 105ULL};
  const bool unchanged = (!timing.fc && !timing.domain && !timing.latency) ||
                         timing.hardware >= governor::kDownRateLimitUs;
  if (unchanged) result.comparable &= down.jobs == stock.jobs && down.blockTarget == stock.blockTarget;
  for (unsigned d = 0; d < 2; ++d) {
    const auto &s = stock.cpu[d], &c = down.cpu[d], &f = full.cpu[d];
    const auto up = std::max(timing.hardware, governor::kMinUpRateLimitUs);
    const auto normalDown = std::max(timing.hardware, governor::kDownRateLimitUs);
    result.comparable &= s.ds.upRateLimitAbs == up && s.ds.downRateLimitAbs == normalDown &&
                         c.ds.upRateLimitAbs == s.ds.upRateLimitAbs &&
                         f.ds.upRateLimitAbs == timing.hardware && f.ds.downRateLimitAbs == timing.hardware;
    if (unchanged)
      result.comparable &= c.ds.downRateLimitAbs == s.ds.downRateLimitAbs && !c.idleDownUs &&
                           c.writes == s.writes && c.highIdle == s.highIdle;
    if (c.writes.size() * 10 > s.writes.size() * 11) result.overBudgetDomains |= 1u << d;
  }
  return result;
}

bool verifyFirstBlockChoices()
{
  if (!validFixtures()) return false;
  constexpr unsigned active = 11;  // Perf OPP used by burstWork and the registered burst callback test.
  const auto isolated = traces[Burst], dual = traces[DualBurst];
  const auto isolatedInput = releases(isolated), dualInput = releases(dual);
  if (!validInput(isolated, isolatedInput) || !validInput(dual, dualInput)) return false;
  const auto first = isolatedInput.front().release, block = first + burstUs, wake = dualInput.back().release;
  if (wake != block + 50 || dualInput.front().release != first ||
      dualInput.front().work != isolatedInput.front().work || dualInput.back().deadline != wake + 5000) return false;

  auto isolatedJobs = isolatedInput, dualJobs = dualInput;
  isolatedJobs.front().completion = dualJobs.front().completion = block;
  const auto command = [](unsigned at, unsigned level, int core, FastRequest kind = FastRequest::Demand) -> Write {
    return {at, at + writeUs, at + writeUs + transitionUs, level, 27, core, kind};
  };
  const auto rise = command(first, active, 0), settle = command(start + poll, 0, -1);
  const std::vector<Write> stockIsolatedWrites{rise, settle}, stockDualWrites{rise, command(wake + 2467, 0, 0)};
  unsigned checked = 0, verified = 0, passing = 0;
  for (const auto timing : timings) {
    if ((!timing.fc && !timing.domain && !timing.latency) || timing.hardware >= governor::kDownRateLimitUs) continue;
    FirstBlockProbe isolatedControl, dualControl;
    const auto stockIsolated = runTrace(isolated, timing, Limits::Stock, isolatedInput, nullptr, &isolatedControl);
    const auto stockDual = runTrace(dual, timing, Limits::Stock, dualInput, nullptr, &dualControl);
    const auto symmetricIsolated = runTrace(isolated, timing, Limits::Symmetric, isolatedInput);
    const auto symmetricDual = runTrace(dual, timing, Limits::Symmetric, dualInput);
    const auto &prefix = isolatedControl.prefix;
    dualJobs.back().completion = wake + 2467;
    if (!stockIsolated.valid || !stockDual.valid || stockIsolated.jobs != isolatedJobs || stockDual.jobs != dualJobs ||
        stockIsolated.missed || stockDual.missed || stockIsolated.cpu[0].writes != stockIsolatedWrites ||
        stockDual.cpu[0].writes != stockDualWrites || !stockIsolated.cpu[1].writes.empty() || !stockDual.cpu[1].writes.empty() ||
        stockIsolated.cpu[0].highIdle != settle.effective - block || prefix.size() != 2 || prefix != dualControl.prefix ||
        prefix.front().at != first || !prefix.front().demandKhz || prefix.back().at != block ||
        scmi::slowestAtLeast(stockIsolated.cpu[0].dom, prefix.back().demandKhz) != 0 ||
        prefix.back().state.lastUpdate != rise.complete || prefix.back().state.nextLevel != active ||
        prefix.back().commanded != active || prefix.back().effective != active || isolatedControl.wakeDispatchAt ||
        isolatedControl.wakeDemandEvaluations || dualControl.wakeDispatchAt != wake || dualControl.wakeDemandEvaluations != 1) {
      fprintf(stderr, "%s first-block sweep: stock controls or scheduler prefix changed\n", timing.name);
      return false;
    }

    for (unsigned level = 0; level <= active; ++level) {
      ++checked;
      FirstBlockProbe isolatedChoice{level, true}, dualChoice{level, true};
      const auto single = runTrace(isolated, timing, Limits::Stock, isolatedInput, nullptr, &isolatedChoice);
      const auto paired = runTrace(dual, timing, Limits::Stock, dualInput, nullptr, &dualChoice);
      const auto singleResult = assess(isolated, timing, stockIsolated, single, symmetricIsolated);
      const auto pairedResult = assess(dual, timing, stockDual, paired, symmetricDual);
      const bool hold = level == active;
      const auto down = command(block, level, 0);
      std::vector<Write> singleWrites{rise}, pairedWrites{rise};
      if (!hold) {
        singleWrites.push_back(down);
        pairedWrites.push_back(down);
      }
      if (level) singleWrites.push_back(settle);
      else pairedWrites.push_back(command(wake + 10000, 8, 0, FastRequest::RiseOnly));

      // A nonzero OPP completes the returning job before the next quantum at its commanded frequency.
      // At OPP 0 the first opportunity to rise is the quantum, after the 5 ms deadline.
      const auto service = stockDual.cpu[0].khz(level);
      const auto complete = wake + (level ? unsigned((dualInput.back().work + service - 1) / service) : 10302);
      dualJobs.back().completion = complete;
      // The second block gets the stock down interval, measured from the previous write completion.
      const bool settlesAtBlock = complete >= pairedWrites.back().complete + governor::kDownRateLimitUs;
      pairedWrites.push_back(settlesAtBlock ? command(complete, 0, 0) : settle);
      const bool missesWake = dualJobs.back().completion > dualJobs.back().deadline;
      const bool idleBenefit = single.cpu[0].highIdle < stockIsolated.cpu[0].highIdle;
      passing += singleResult.passes() && pairedResult.passes() && idleBenefit;

      const bool observations = isolatedChoice.prefix == prefix && dualChoice.prefix == prefix &&
                                !isolatedChoice.wakeDispatchAt && !isolatedChoice.wakeDemandEvaluations &&
                                dualChoice.wakeDispatchAt == wake && dualChoice.wakeDemandEvaluations == unsigned(hold);
      const bool history = single.jobs == isolatedJobs && paired.jobs == dualJobs && single.cpu[0].writes == singleWrites &&
                           paired.cpu[0].writes == pairedWrites && single.cpu[1].writes.empty() && paired.cpu[1].writes.empty() &&
                           !single.cpu[0].commanded && !single.cpu[0].effective && !paired.cpu[0].commanded && !paired.cpu[0].effective;
      const bool budgets = singleResult.comparable && pairedResult.comparable && singleResult.deadlines &&
                           pairedResult.deadlines == !missesWake && singleResult.latency && pairedResult.latency &&
                           !single.missed && paired.missed == unsigned(missesWake) &&
                           singleResult.overBudgetDomains == unsigned(level && !hold) &&
                           pairedResult.overBudgetDomains == unsigned(!hold) && idleBenefit == !level &&
                           single.cpu[0].highIdle == (level ? settle.effective : down.effective) - block;
      verified += observations && history && budgets;
      if (!(observations && history && budgets)) {
        fprintf(stderr, "%s first-block OPP %u failed (observations=%d, history=%d, budgets=%d, wake evaluations=%u)\n",
                timing.name, level, observations, history, budgets, dualChoice.wakeDemandEvaluations);
      }
    }
  }
  printf("SM8850 first-block sweep verified %u/%u choices, %u meet both traces' budgets with strict isolated idle improvement\n",
         verified, checked, passing);
  return checked == 48 && verified == checked && !passing;
}

bool verifiesBurstBenefit(const Replay &stock, const Replay &down)
{
  const auto &s = stock.cpu[0], &c = down.cpu[0];
  const auto block = stock.jobs[0].release + burstUs;
  return stock.jobs[0].completion == block && down.jobs[0].completion == block &&
         stock.blockTarget == 0 && down.blockTarget == 0 && s.writes.size() == 2 && c.writes.size() == 2 &&
         s.writes[0].level > 0 && s.writes[0].level == c.writes[0].level &&
         s.writes[1].request == start + poll && c.writes[1].request == block &&
         !s.writes[1].level && !c.writes[1].level && c.highIdle < s.highIdle;
}

bool verifiesDualWake(Workload kind, const Replay &stock, const Replay &down)
{
  const unsigned first = start + (kind == DualBurst ? 1000 : 96500);
  const unsigned block = first + burstUs;
  const unsigned wake = kind == DualBurst ? block + 50 : start + poll + 50;
  const auto &writes = down.cpu[0].writes;
  return stock.jobs[0].release == first && stock.jobs[0].completion == block && down.jobs[0].completion == block &&
         stock.jobs[1].release == wake && stock.jobs[1].deadline == wake + 5000 &&
         stock.jobs[1].completion == wake + 2467 &&
         down.jobs[1].completion == wake + (kind == DualBurst ? 10302 : 3159) &&
         writes[1].request == block && writes[1].complete == block + writeUs && writes[1].level == 0 &&
         writes[2].request == wake + (kind == DualBurst ? 10000 : 0);
}

struct Outcome {
  size_t perfWrites;
  unsigned missed, p95;

  bool matches(const Replay &r) const
  {
    return perfWrites == r.cpu[0].writes.size() && r.cpu[1].writes.empty() && missed == r.missed && p95 == r.p95;
  }
};

bool verifiesExpectedResult(Limits proposal, Trace trace, Timing timing, const Replay &stock, const Replay &down,
                            Comparison result)
{
  // These witnesses apply to the hardware timings that shorten the stock down limit.
  if ((!timing.fc && !timing.domain && !timing.latency) || timing.hardware >= governor::kDownRateLimitUs)
    return result.passes();
  if (proposal == Limits::Unrestricted) {
    // The 45 us and 500 us reports can produce the same history behind the 500 us scheduler precheck.
    for (const auto &c : down.cpu) if (c.ds.downRateLimitAbs != timing.hardware || c.idleDownUs)
      return false;
    if (trace.kind == Burst) return result.passes() && verifiesBurstBenefit(stock, down);
  }
  struct Witness {
    Workload kind;
    unsigned phase;
    Outcome stock, down;
    bool deadlineBudget;
    unsigned overBudgetDomains;
    bool latencyBudget = true;
  };
  constexpr Witness downOnlyWitnesses[] = {
      {DualBurst, 1000, {2, 0, 2500}, {4, 1, 10302}, false, 1},
      {Frame165Phase70200, 70200, {19, 4, 4865}, {25, 3, 4871}, true, 1},
      {Frame165Phase70250, 70250, {19, 4, 4865}, {25, 3, 4871}, true, 1},
      {Frame165Phase70300, 70300, {19, 4, 4865}, {25, 3, 4871}, true, 1},
      {Frame165Phase70550, 70550, {13, 4, 4865}, {19, 3, 4871}, true, 1},
      {Frame165Phase94000, 94000, {19, 2, 4865}, {20, 4, 4865}, false, 0},
      {Frame60Phase9468, 9468, {112, 0, 8358}, {105, 0, 10739}, true, 0, false},
      {Frame60Phase79730, 79730, {104, 0, 10739}, {115, 0, 8358}, true, 1},
      {PollDualBurst, 96500, {2, 0, 2500}, {4, 0, 3159}, true, 1}};
  constexpr Witness unrestrictedWitnesses[] = {
      {Frame120, 1000, {15, 0, 6737}, {19, 0, 6737}, true, 1},
      {Frame165, 1000, {12, 4, 4865}, {18, 4, 4865}, true, 1},
      {DualBurst, 1000, {2, 0, 2500}, {4, 1, 10302}, false, 1},
      {Frame165Phase70200, 70200, {19, 4, 4865}, {29, 3, 4892}, true, 1},
      {Frame165Phase70250, 70250, {19, 4, 4865}, {26, 6, 5655}, false, 1, false},
      {Frame165Phase70300, 70300, {19, 4, 4865}, {26, 6, 5650}, false, 1, false},
      {Frame165Phase70550, 70550, {13, 4, 4865}, {18, 6, 5615}, false, 1, false},
      {Frame165Phase94000, 94000, {19, 2, 4865}, {25, 4, 4865}, false, 1},
      {Frame60Phase9468, 9468, {112, 0, 8358}, {108, 0, 10739}, true, 0, false},
      {Frame60Phase79730, 79730, {104, 0, 10739}, {118, 0, 8358}, true, 1},
      {Frame120NearPoll, 96500, {16, 0, 6737}, {20, 0, 6737}, true, 1},
      {Frame165NearPoll, 96500, {13, 4, 4865}, {19, 4, 4865}, true, 1},
      {PollDualBurst, 96500, {2, 0, 2500}, {4, 0, 3159}, true, 1},
      {WarmTail, 1000, {43, 0, 10739}, {49, 1, 10739}, false, 1}};
  const auto findWitness = [&](const auto &witnesses) -> const Witness * {
    for (const auto &witness : witnesses) if (witness.kind == trace.kind) return &witness;
    return nullptr;
  };
  const auto *witness = proposal == Limits::Unrestricted ? findWitness(unrestrictedWitnesses)
                                                         : findWitness(downOnlyWitnesses);
  if (!witness) return result.passes();
  if (result.passes() || !result.comparable || result.latency != witness->latencyBudget ||
      result.deadlines != witness->deadlineBudget ||
      result.overBudgetDomains != witness->overBudgetDomains || trace.phase != witness->phase ||
      !witness->stock.matches(stock) || !witness->down.matches(down)) return false;
  if (trace.kind == DualBurst || trace.kind == PollDualBurst) return verifiesDualWake(trace.kind, stock, down);
  if (trace.kind == WarmTail) {
    const auto wake = readbackPoll + 3550;
    return stock.jobs.back().release == wake && stock.jobs.back().deadline == wake + 5000 &&
           stock.jobs.back().completion == wake + 4978 && down.jobs.back().completion == wake + 5156;
  }
  return true;
}

enum class Suite { Evaluate, Verify };

int compare(Limits proposal, Suite suite = Suite::Evaluate)
{
  if (!validFixtures()) {
    fprintf(stderr, "Invalid or incomplete comparison fixtures\n");
    return 1;
  }
  bool ok = true, improved = false;
  for (auto timing : timings) {
    for (auto trace : traces) {
      const auto input = releases(trace);
      if (!validInput(trace, input)) {
        fprintf(stderr, "Invalid workload %s\n", trace.name);
        ok = false;
        continue;
      }
      const auto stock = runTrace(trace, timing, Limits::Stock, input);
      const auto down = runTrace(trace, timing, proposal, input);
      const auto full = runTrace(trace, timing, Limits::Symmetric, input);
      if (suite == Suite::Evaluate) {
        report(stock, trace, timing, "stock");
        report(down, trace, timing, proposal == Limits::DownOnly ? "down-only" : "unrestricted");
        report(full, trace, timing, "symmetric");
      }
      const auto result = assess(trace, timing, stock, down, full);
      const bool pass = suite == Suite::Evaluate ? result.passes()
                                                 : verifiesExpectedResult(proposal, trace, timing, stock, down, result);
      if (trace.kind == Burst) improved |= result.passes() && verifiesBurstBenefit(stock, down);
      if (!pass) {
        for (unsigned d = 0; d < 2; ++d) if (result.overBudgetDomains & (1u << d)) {
          fprintf(stderr, "%s/%s domain %u writes %zu -> %zu exceed 110%% of stock\n", timing.name, trace.name, d,
                  stock.cpu[d].writes.size(), down.cpu[d].writes.size());
        }
        if (!result.deadlines)
          fprintf(stderr, "%s/%s deadline misses %u -> %u\n", timing.name, trace.name, stock.missed, down.missed);
        if (!result.latency)
          fprintf(stderr, "%s/%s p95 %u -> %u us exceeds 105%% of stock\n",
                  timing.name, trace.name, stock.p95, down.p95);
        fprintf(stderr, "%s/%s failed comparison (comparable=%d, deadlines=%d, p95=%d)\n",
                timing.name, trace.name, result.comparable, result.deadlines, result.latency);
      }
      ok &= pass;
    }
  }
  if (!improved) fprintf(stderr, "No verified 2.5 ms stale interval removed\n");
  const bool outputOk = fflush(stdout) == 0 && !ferror(stdout);
  return !(ok && improved && outputOk);
}

constexpr SettleFixture pollFixtures[] = {
    {"isolated", 20, 495000, 10, 0, 0}, {"get0", 20, 495000, 0, 0, 0}, {"get9", 20, 495000, 9, 0, 0},
    {"get50", 20, 495000, 50, 0, 0}, {"no-history", 0, 495000, 10, 0, 0},
    {"phase494990", 20, 494990, 10, 0, 0}, {"phase495001", 20, 495001, 10, 0, 0},
    {"same-minus1-double", 20, 495000, 10, -1, 2}, {"same-0-double", 20, 495000, 10, 0, 2},
    {"same-0-equal", 20, 495000, 10, 0, 1},
    {"same-1-equal", 20, 495000, 10, 1, 1}, {"same-1-double", 20, 495000, 10, 1, 2},
    {"same-10-equal", 20, 495000, 10, 10, 1}, {"same-10-double", 20, 495000, 10, 10, 2},
    {"same-50-equal", 20, 495000, 10, 50, 1}, {"same-50-double", 20, 495000, 10, 50, 2},
    {"same-600-equal", 20, 495000, 10, 600, 1}, {"same-600-double", 20, 495000, 10, 600, 2},
    {"other-0-double", 20, 495000, 10, 0, 2, true}, {"other-0-equal", 20, 495000, 10, 0, 1, true},
    {"other-1-equal", 20, 495000, 10, 1, 1, true}, {"other-1-double", 20, 495000, 10, 1, 2, true},
    {"other-10-equal", 20, 495000, 10, 10, 1, true}, {"other-10-double", 20, 495000, 10, 10, 2, true},
    {"other-50-equal", 20, 495000, 10, 50, 1, true}, {"other-50-double", 20, 495000, 10, 50, 2, true},
    {"other-509-double", 20, 495000, 10, 509, 2, true}, {"other-510-double", 20, 495000, 10, 510, 2, true},
    {"other-600-equal", 20, 495000, 10, 600, 1, true}, {"other-600-double", 20, 495000, 10, 600, 2, true},
    {"hid-0", 20, 495000, 10, 0, 0, false, true}, {"hid-50", 20, 495000, 10, 50, 0, false, true},
    {"hid-other-50-double", 20, 495000, 10, 50, 2, true, true},
    {"hid-same-50-double", 20, 495000, 10, 50, 2, false, true}};

bool validPollFixtures()
{
  if (!validFixtures() || sizeof(pollFixtures) / sizeof(*pollFixtures) != 34) return false;
  for (const auto &f : pollFixtures) for (auto *prev = pollFixtures; prev != &f; ++prev) {
    if (!strcmp(f.name, prev->name) ||
        (f.history == prev->history && f.phase == prev->phase && f.getUs == prev->getUs &&
         f.wakeFromGet == prev->wakeFromGet && f.wakeWork == prev->wakeWork &&
         f.different == prev->different && f.renew == prev->renew)) return false;
  }
  return true;
}

bool sameThroughPoll(const SettleFixture &f, const Replay &stock, const Replay &down)
{
  if (!std::equal(stock.jobs.begin(), stock.jobs.begin() + f.history + 1, down.jobs.begin())) return false;
  const auto throughPoll = [](const Write &w) { return w.request > readbackPoll; };
  for (unsigned d = 0; d < 2; ++d) {
    const auto &a = stock.cpu[d].writes, &b = down.cpu[d].writes;
    if (!std::equal(a.begin(), std::find_if(a.begin(), a.end(), throughPoll),
                    b.begin(), std::find_if(b.begin(), b.end(), throughPoll))) return false;
  }
  return true;
}

bool wroteLevel(const Replay &r, unsigned request, unsigned level, int core)
{
  const auto &writes = r.cpu[0].writes;
  return std::any_of(writes.begin(), writes.end(), [&](const Write &w) {
    return w == Write{request, request + writeUs, request + writeUs + transitionUs, level, 27, core, FastRequest::Demand};
  });
}

bool verifiesHistoricalPollResult(const SettleFixture &f, Timing timing, const Replay &stock, const Replay &down,
                                  Comparison result, bool &improved, bool &rejected)
{
  const bool fast = (timing.fc || timing.domain || timing.latency) && timing.hardware < governor::kDownRateLimitUs;
  const unsigned read = readbackPoll + f.getUs;
  const unsigned completedRise = start + f.phase + writeUs;
  const bool selected = fast && f.history && readbackPoll < completedRise + governor::kDownRateLimitUs;
  const bool settled = selected && read >= completedRise + governor::kDownRateLimitUs &&
                       ((!f.wakeWork && !f.renew) || f.wakeFromGet > 0);
  const bool lockedOut = settled && f.different && f.wakeFromGet < int(writeUs + governor::kMinUpRateLimitUs);
  const bool newMiss = lockedOut && f.wakeWork == 2;
  if (!result.comparable || !result.latency || result.overBudgetDomains || result.deadlines == newMiss ||
      down.selected != selected || down.settled != settled || down.missed != stock.missed + newMiss) return false;
  if (!settled) {
    return down.jobs == stock.jobs && down.cpu[0].writes == stock.cpu[0].writes &&
           down.cpu[1].writes == stock.cpu[1].writes && down.cpu[0].highIdle == stock.cpu[0].highIdle &&
           down.cpu[1].highIdle == stock.cpu[1].highIdle;
  }
  if (down.blockTarget != 14 || down.candidateLevel != 15 || down.candidateTarget != 14 ||
      down.candidateWrites != 34 || down.candidateSince != readbackPoll - completedRise ||
      down.jobs[f.history].completion != down.jobs[f.history].release + burstUs || !wroteLevel(down, read, 14, -1))
    return false;
  if (!f.wakeWork && !f.renew && f.getUs == 10) {
    const auto &a = stock.cpu[0], &b = down.cpu[0];
    const bool exact = a.highIdle == 178940 && b.highIdle == 104990 && a.writes.size() == 35 && b.writes.size() == 36;
    improved |= exact;
    return exact;
  }
  if (f.different) {
    const auto &a = stock.jobs.back(), &b = down.jobs.back();
    if (stock.wakeTarget != 27 || down.wakeTarget != 27 || !wroteLevel(stock, a.release, 27, 0) ||
        wroteLevel(down, b.release, 27, 0) == lockedOut) return false;
    if (f.wakeWork == 2 && f.wakeFromGet == 50) {
      const bool exact = a.completion == a.release + 3018 && b.completion == b.release + 5267 &&
                         stock.cpu[0].writes.size() == 36 && down.cpu[0].writes.size() == 36;
      rejected |= exact && f.renew;
      return exact;
    }
    if (f.wakeWork == 2 && (f.wakeFromGet == 509 || f.wakeFromGet == 510))
      return a.completion == a.release + 3018 && b.completion == b.release + (lockedOut ? 5267 : 3019);
  } else if (f.wakeWork == 2 && f.wakeFromGet == 50 && !f.renew) {
    const auto &a = stock.jobs.back(), &b = down.jobs.back();
    return a.completion == a.release + 5275 && b.completion == b.release + 5267;
  }
  return true;
}

std::vector<Job> pollInput(const SettleFixture &f)
{
  std::vector<Job> input;
  for (unsigned i = 0; i < f.history; ++i) {
    const unsigned release = start + 1000 + i * 1000000 / 60;
    const unsigned deadline = start + 1000 + (i + 1) * 1000000 / 60;
    input.push_back({release, deadline, 0, burstWork});
  }
  const unsigned first = start + f.phase;
  input.push_back({first, first + 5000, 0, settleWork});
  if (f.wakeWork) {
    const unsigned second = unsigned(int(readbackPoll + f.getUs) + f.wakeFromGet);
    input.push_back({second, second + 5000, 0, settleWork * f.wakeWork});
  }
  return input;
}

bool validPollInput(const Trace &trace, const SettleFixture &f, const std::vector<Job> &input)
{
  if (input.size() != trace.jobs || input.size() <= f.history || input[f.history].release != start + trace.phase)
    return false;
  unsigned previous = start - 1;
  for (const auto &job : input) {
    if (job.release <= previous || job.deadline <= job.release || job.deadline >= end || job.completion || !job.work)
      return false;
    previous = job.release;
  }
  return true;
}

Comparison assessPoll(const Trace &trace, const SettleFixture &f, Timing timing,
                      const Replay &stock, const Replay &down, const Replay &full)
{
  auto result = assess(trace, timing, stock, down, full);
  result.comparable = result.comparable && sameThroughPoll(f, stock, down);
  result.latency &= down.historyP95 * 100ULL <= stock.historyP95 * 105ULL;
  return result;
}

bool improvesPollBurst(const SettleFixture &f, Timing timing, const Replay &stock, const Replay &down)
{
  const auto &s = stock.cpu[0], &c = down.cpu[0];
  const auto &burst = stock.jobs[f.history];
  if ((!timing.fc && !timing.domain && !timing.latency) || timing.hardware >= governor::kDownRateLimitUs ||
      burst.completion != burst.release + burstUs || c.highIdle >= s.highIdle) return false;

  const auto rise = std::find_if(s.writes.rbegin(), s.writes.rend(),
                                 [&](const Write &w) { return w.effective <= burst.completion; });
  if (rise == s.writes.rend() || rise->request < burst.release || rise->level <= stock.blockTarget) return false;
  const auto previous = rise + 1;
  if (rise->level <= (previous == s.writes.rend() ? 0 : previous->level)) return false;

  // Compare the observed idle gap after this block, before any subsequent job can contribute.
  const unsigned idleEnd = f.history + 1 < stock.jobs.size() ? stock.jobs[f.history + 1].release : end;
  const auto firstDrop = [&](const Cluster &cluster) {
    return std::find_if(cluster.writes.begin(), cluster.writes.end(), [&](const Write &w) {
      return w.effective > burst.completion && w.level < rise->level;
    });
  };
  const auto later = firstDrop(s), earlier = firstDrop(c);
  return later != s.writes.end() && earlier != c.writes.end() && earlier->kind == FastRequest::Demand &&
         earlier->request >= burst.completion && earlier->level <= stock.blockTarget &&
         earlier->effective < later->effective && earlier->effective < idleEnd;
}

struct PollEvaluation {
  size_t expectedCases;
  size_t cases = 0;
  bool withinBudgets = true, improved = false;

  void record(Comparison result, bool benefit)
  {
    ++cases;
    withinBudgets &= result.passes();
    improved |= result.passes() && benefit;
  }

  bool passes(bool outputOk) const
  {
    return cases == expectedCases && withinBudgets && improved && outputOk;
  }
};

bool verifyPollEvaluation()
{
  const auto &f = pollFixtures[0];
  const auto timing = timings[0];
  const auto input = pollInput(f);
  const Trace trace{SettleBurst, f.name, 0, f.history + 1, f.phase};
  if (!validPollInput(trace, f, input)) return false;
  const auto stock = runTrace(trace, timing, Limits::Stock, input, &f);
  const auto down = runTrace(trace, timing, Limits::SettledPoll, input, &f);
  const auto full = runTrace(trace, timing, Limits::Symmetric, input, &f);
  const auto result = assessPoll(trace, f, timing, stock, down, full);
  const bool benefit = improvesPollBurst(f, timing, stock, down);
  PollEvaluation positive{1}, incomplete{2}, unchanged{1};
  positive.record(result, benefit);
  incomplete.record(result, benefit);
  unchanged.record(assessPoll(trace, f, timing, stock, stock, full), improvesPollBurst(f, timing, stock, stock));
  if (!positive.passes(true) || positive.passes(false) || incomplete.passes(true) || unchanged.passes(true))
    return false;

  // A genuine gain in one case must never hide a failed comparison elsewhere.
  auto changedPrefix = down;
  ++changedPrefix.jobs[f.history].completion;
  const Comparison failures[] = {assessPoll(trace, f, timing, stock, changedPrefix, full),
                                 {true, false, true}, {true, true, false}, {true, true, true, 1}};
  for (const auto &failure : failures) {
    PollEvaluation mixed{2};
    mixed.record(result, benefit);
    mixed.record(failure, false);
    if (mixed.passes(true)) return false;
  }
  return true;
}

int comparePoll(Suite suite = Suite::Evaluate)
{
  if (!validPollFixtures()) {
    fprintf(stderr, "Invalid or incomplete poll comparison fixtures\n");
    return 1;
  }
  PollEvaluation evaluation{sizeof(timings) / sizeof(*timings) * (sizeof(pollFixtures) / sizeof(*pollFixtures))};
  bool verified = true, historicalBenefit = false, historicalRejection = false;
  for (const auto &timing : timings) for (const auto &fixture : pollFixtures) {
    const auto input = pollInput(fixture);
    const unsigned jobs = fixture.history + 1 + (fixture.wakeWork != 0);
    const Trace trace{SettleBurst, fixture.name, 0, jobs, fixture.phase};
    if (!validPollInput(trace, fixture, input)) {
      fprintf(stderr, "Invalid poll workload %s\n", fixture.name);
      verified = false;
      continue;
    }
    const auto stock = runTrace(trace, timing, Limits::Stock, input, &fixture);
    const auto down = runTrace(trace, timing, Limits::SettledPoll, input, &fixture);
    const auto full = runTrace(trace, timing, Limits::Symmetric, input, &fixture);
    const auto result = assessPoll(trace, fixture, timing, stock, down, full);
    bool pass;
    if (suite == Suite::Evaluate) {
      report(stock, trace, timing, "stock", &fixture);
      report(down, trace, timing, "poll-readback", &fixture);
      report(full, trace, timing, "symmetric", &fixture);
      pass = result.passes();
      evaluation.record(result, pass && improvesPollBurst(fixture, timing, stock, down));
    } else {
      pass = verifiesHistoricalPollResult(fixture, timing, stock, down, result, historicalBenefit, historicalRejection);
      verified &= pass;
    }
    if (!pass) fprintf(stderr, "%s/%s poll comparison failed (comparable=%d, deadlines=%d, p95=%d, writes=%u)\n",
                       timing.name, trace.name, result.comparable, result.deadlines, result.latency,
                       result.overBudgetDomains);
  }
  const bool outputOk = fflush(stdout) == 0 && !ferror(stdout);
  if (suite == Suite::Verify) {
    if (!historicalBenefit || !historicalRejection)
      fprintf(stderr, "Missing historical poll benefit or different-worker rejection\n");
    return !(verified && historicalBenefit && historicalRejection && outputOk);
  }
  if (!evaluation.improved) fprintf(stderr, "No verified poll downshift reduced elevated idle time\n");
  return !evaluation.passes(outputOk);
}
}  // namespace sm8850
}  // namespace

int main(int argc, char **argv)
{
  if (argc == 2 && !strcmp(argv[1], "--compare-sm8850-poll")) return sm8850::comparePoll();
  if (argc == 2 && !strcmp(argv[1], "--compare-sm8850")) return sm8850::compare(sm8850::Limits::DownOnly);
  if (argc == 2 && !strcmp(argv[1], "--compare-sm8850-unrestricted")) return sm8850::compare(sm8850::Limits::Unrestricted);
  if (argc != 1) return 2;
  {
    printf("decay against 2^(-dt/halfLife)\n");
    const uint64_t half = 32000 * kTicksPerUs;
    double worst = 0;
    for (uint64_t dt = 0; dt < 40 * half; dt = dt * 5 / 4 + 7) {
      const double exact = std::exp2(-double(dt) / double(half));
      const double got = double(governor::remains(dt, half)) / double(governor::kOneFrac);
      const double error = std::fabs(got - exact);
      if (error > worst) worst = error;
    }
    printf("  largest absolute error %.2e\n", worst);
    // Steps of 1/32768 half-life: at most half a step, ln 2 / 65536, off.
    check(worst < 1.1e-5, "decay matches the exponential to half a step");
  }
  {
    scmi::Domain d{};
    d.count = 16;
    check(governor::rateLimitUs(d) == 1500u, "rateLimitUs defaults to 1.5x CPUFREQ_DEFAULT_TRANSITION_LATENCY_NS (1500 us)");
    d.levels[15].latencyUs = 30;
    check(governor::rateLimitUs(d) == 45u, "rateLimitUs derives 1.5x SM8750 30 us latency (45 us)");
    d.levels[15].latencyUs = 800;
    check(governor::rateLimitUs(d) == 1200u, "rateLimitUs derives 1.5x domain max-OPP latency");
    d.rateLimitUs = 2000;
    check(governor::rateLimitUs(d) == 2000u, "rateLimitUs honors firmware SCMI rate_limit_us");
    check(governor::rateLimitUs(d, 45u) == 45u, "rateLimitUs prefers fastchannel rate_limit when nonzero");
  }
  {
    governor::SchedutilDomain sd{};
    sd.upRateLimitAbs = 100;
    sd.downRateLimitAbs = 100;
    sd.maxLevel = 6;
    scmi::Domain dom{};
    dom.count = 16;
    uint32_t reg = 0;
    const scmi::FastChannel fc{&reg};
    check(sd.commitFast(fc, dom, 15, [] { return 1000; }) == 6,
          "SchedutilDomain: commitFast clamps target by maxLevel");
    check(sd.commitFast(fc, dom, 4, [] { return 1010; }, governor::FastRequest::Clamp) == 4,
          "SchedutilDomain: force=true overrides rate limit for thermal/cap clamp");
  }
  {
    // Mock SCMI channel testing PERF_DESCRIBE_FASTCHANNEL (0xB), QUIRK_PERF_FC_FORCE,
    // fastLevelSet/fastLevelGet, doorbell widths (8/32/64-bit), and unsupported FC rejection.
    struct MockScmi {
      uint32_t shmem[scmi::kShmemBytes / 4]{};
      bool hasFastAttr = true;
      bool levelSetSupported = true;
      bool levelGetAttrBit = false;   // Qualcomm firmware omits bit 0 on LEVEL_GET -> QUIRK_PERF_FC_FORCE
      uint32_t chanSize = 4;
      uint32_t dbAttr = 1u | (2u << 1);   // doorbell supported, width=4 bytes
      uint64_t setChanAddr = 0x17b50000ULL, getChanAddr = 0x17b50100ULL, dbAddr = 0x17831000ULL;
      uint64_t dbSet = 0x10ULL, dbPreserve = 0x0fULL;
    } mock;
    mock.shmem[scmi::kChanStatus / 4] = scmi::kStatusFree;
    scmi::Channel ch{};
    ch.io = {
      &mock,
      [](void *ctx, uint32_t off) { return static_cast<MockScmi *>(ctx)->shmem[off / 4]; },
      [](void *ctx, uint32_t off, uint32_t val) { static_cast<MockScmi *>(ctx)->shmem[off / 4] = val; },
      [](void *ctx) {
        auto *m = static_cast<MockScmi *>(ctx);
        const auto h = scmi::decodeHeader(m->shmem[scmi::kHeader / 4]);
        const uint32_t *in = m->shmem + scmi::kPayload / 4;
        const uint32_t in0 = in[0], in1 = in[1];
        uint32_t *out = m->shmem + scmi::kPayload / 4;
        uint32_t words = 1;
        out[0] = 0;
        if (h.message == scmi::kMessageAttributes) {
          const uint32_t msgId = in0;
          if (msgId == scmi::kLevelSet) out[1] = m->levelSetSupported ? scmi::kMsgFastChannel : 0u;
          else if (msgId == scmi::kLevelGet) out[1] = m->levelGetAttrBit ? scmi::kMsgFastChannel : 0u;
          else out[1] = 0u;
          words = 2;
        } else if (h.message == scmi::kDescribeFastchannel) {
          const uint32_t msgId = in1;
          if (msgId == scmi::kLevelSet && m->hasFastAttr && m->levelSetSupported) {
            out[1] = m->dbAttr;
            out[2] = 45;
            out[3] = uint32_t(m->setChanAddr);
            out[4] = uint32_t(m->setChanAddr >> 32);
            out[5] = m->chanSize;
            out[6] = uint32_t(m->dbAddr);
            out[7] = uint32_t(m->dbAddr >> 32);
            out[8] = uint32_t(m->dbSet);
            out[9] = uint32_t(m->dbSet >> 32);
            out[10] = uint32_t(m->dbPreserve);
            out[11] = uint32_t(m->dbPreserve >> 32);
            words = 12;
          } else if (msgId == scmi::kLevelGet && m->hasFastAttr) {
            out[1] = 0;
            out[2] = 0;
            out[3] = uint32_t(m->getChanAddr);
            out[4] = uint32_t(m->getChanAddr >> 32);
            out[5] = m->chanSize;
            words = 6;
          } else {
            out[0] = uint32_t(-1);
          }
        }
        m->shmem[scmi::kLength / 4] = 4 + 4 * words;
        m->shmem[scmi::kChanStatus / 4] = scmi::kStatusFree;
      },
      [](void *) -> uint64_t { return 0; },
      [](void *, uint32_t) {},
    };
    scmi::Domain dom{};
    dom.attributes = scmi::kDomSetLevel | scmi::kDomFastChannel;
    dom.canSet = true;
    dom.count = 4;
    for (unsigned i = 0; i < 4; ++i) {
      dom.levels[i] = {100u + i * 10u, 100u + i * 10u, 1000000u + i * 500000u, 30u};
    }

    scmi::DomainFastChannels fcs{};
    scmi::describeDomainFastChannels(ch, dom, 0, fcs);
    check(fcs.setStatus == 0 && fcs.set.valid && fcs.set.chanAddr == mock.setChanAddr &&
          fcs.set.rateLimitUs == 45 && fcs.set.hasDoorbell && fcs.set.dbWidth == 4 &&
          fcs.set.dbAddr == mock.dbAddr && fcs.set.dbSet == 0x10ULL && fcs.set.dbPreserve == 0x0fULL,
          "SCMI fastchannel: PERF_DESCRIBE_FASTCHANNEL parses LEVEL_SET and doorbell");
    check(fcs.getStatus == 0 && fcs.get.valid && fcs.get.chanAddr == mock.getChanAddr && !fcs.get.hasDoorbell,
          "SCMI fastchannel: QUIRK_PERF_FC_FORCE probes LEVEL_GET despite missing msg attr bit");

    volatile uint32_t setReg = 0, getReg = 120, db32 = 0xa5;
    scmi::FastChannel fcSet{&setReg, &db32, fcs.set.dbWidth, fcs.set.dbSet, fcs.set.dbPreserve, fcs.set.rateLimitUs};
    scmi::FastChannel fcGet{&getReg, nullptr, 0, 0, 0, 0};
    check(scmi::fastLevelSet(fcSet, dom, 2) && setReg == 120 && db32 == ((0xa5u & 0x0fu) | 0x10u),
          "SCMI fastchannel: fastLevelSet writes key and rings 32-bit RMW doorbell");
    int idx = -1;
    check(scmi::fastLevelGet(fcGet, dom, idx) && idx == 2,
          "SCMI fastchannel: fastLevelGet maps register key to level index");

    volatile uint8_t db8 = 0x55;
    scmi::FastChannel fc8{&setReg, &db8, 1, 0x04, 0, 0};
    check(scmi::fastLevelSet(fc8, dom, 3) && setReg == 130 && db8 == 0x04,
          "SCMI fastchannel: 8-bit doorbell without preserve writes set mask directly");
    volatile uint64_t db64 = 0x1234000000000005ULL;
    scmi::FastChannel fc64{&setReg, &db64, 8, 0x1000000000ULL, 0x000000000000000fULL, 0};
    check(scmi::fastLevelSet(fc64, dom, 1) && setReg == 110 && db64 == 0x1000000005ULL,
          "SCMI fastchannel: 64-bit doorbell preserves masked bits");

    mock.chanSize = 8;
    scmi::DomainFastChannels badSize{};
    scmi::describeDomainFastChannels(ch, dom, 0, badSize);
    check(!badSize.set.valid && badSize.setStatus == -2,
          "SCMI fastchannel: rejects mismatched channel size");

    dom.attributes &= ~scmi::kDomFastChannel;
    scmi::DomainFastChannels noAttr{};
    scmi::describeDomainFastChannels(ch, dom, 0, noAttr);
    check(!noAttr.set.valid && !noAttr.get.valid,
          "SCMI fastchannel: skips probe when domain lacks fastchannel attribute");
  }
  {
    auto threads = std::vector<Thread>{spin("bench", 20, kP, kNone)};
    for (auto &t : desktop()) threads.push_back(t);
    auto r = scenario("single thread moving between the two fast cores", threads, 10, 1);
    check(r.core.topFraction[1] < 0.5, "core estimator: domain 1 leaves the top level (the measured regression)");
    check(r.task.topFraction[1] >= 0.95, "schedutil: domain 1 at the top level in >=95% of samples");
    check(r.task.mcyclesPerSec[0] >= 0.98 * r.max.mcyclesPerSec[0], "schedutil: thread within 2% of the fastest level");
  }
  {
    std::vector<Thread> threads;
    for (unsigned i = 0; i < 8; ++i) threads.push_back(spin("spin", 20, kP, kE));
    for (auto &t : desktop()) threads.push_back(t);
    auto r = scenario("eight spinning threads", threads, 10, 0);
    const double core = sum(r.core.mcyclesPerSec), task = sum(r.task.mcyclesPerSec), max = sum(r.max.mcyclesPerSec);
    printf("  total  core %.0f  sched %.0f  max %.0f Mc/s\n", core, task, max);
    check(r.task.topFraction[0] >= 0.95 && r.task.topFraction[1] >= 0.95, "schedutil: both domains at the top level");
    check(task >= 0.99 * core && task >= 0.98 * max, "schedutil: total throughput kept");
  }
  {
    std::vector<Thread> threads = {periodic("compositor", 79, kP, kE, 1000.0 / 60, 0.2),
                                   periodic("workloop", 80, kP, kE, 100, 0.3, 0.5),
                                   periodic("daemon", 31, kE, kP, 3, 0.1),
                                   periodic("timer", 31, kE, kP, 50, 0.05, 7)};
    auto r = scenario("idle desktop", threads, 10, 0);
    check(r.task.lowFraction[0] >= 0.9 && r.task.lowFraction[1] >= 0.9, "schedutil: both domains in the lowest three levels");
    check(r.task.avgMhz[0] <= r.core.avgMhz[0] * 1.1 + 50 && r.task.avgMhz[1] <= r.core.avgMhz[1] * 1.1 + 50,
          "schedutil: no higher idle clock than the core estimator");
  }
  {
    std::vector<Thread> threads = {spin("burst", 31, kP, kE, 2000, 2300), spin("blip", 31, kP, kE, 4000, 4030),
                                   periodic("compositor", 79, kP, kE, 1000.0 / 60, 0.2),
                                   periodic("daemon", 31, kE, kP, 3, 0.1)};
    auto r = scenario("short bursts: 300 ms at 2.0 s, 30 ms at 4.0 s", threads, 6, 2);
    const auto &l = r.task.levels[1];
    // sample k covers (k*100, (k+1)*100] ms; index 20 ends at 2.1 s
    check(l[20] == 15 || l[21] == 15, "schedutil: top level within two samples of the burst");
    bool back = true;
    for (unsigned k = 25; k < 39; ++k) back &= l[k] <= 2;
    for (unsigned k = 42; k < 59; ++k) back &= l[k] <= 2;
    check(back, "schedutil: back in the lowest three levels within three samples after each burst");
    unsigned coreRise = 0, taskRise = 0;
    for (unsigned k = 19; k < 23; ++k) { coreRise += r.core.levels[1][k]; taskRise += l[k]; }
    check(taskRise >= coreRise, "schedutil: rises no later than the core estimator");
  }
  {
    std::vector<Thread> threads = {periodic("half6", 31, {6}, kNone, 4, 2), periodic("half7", 31, {7}, kNone, 4, 2, 2)};
    auto r = scenario("two half-busy threads, one per fast core", threads, 10, 0);
    check(r.task.topFraction[1] <= 0.1, "schedutil: does not add the two threads into a saturated domain");
    check(r.task.backlogMcycles <= 2 * 2 * 4.32, "schedutil: both threads keep up with their work");
  }
  {
    // Idle desktop interrupted by a burst after >2 s of idle: an established worker wakes at t = 2500 ms
    // and reaches max OPP within one rate-limit period (1500 us), while idle low-level fraction stays unchanged.
    std::vector<Thread> idleRef = {periodic("compositor", 79, kP, kE, 1000.0 / 60, 0.2),
                                   periodic("workloop", 80, kP, kE, 100, 0.3, 0.5),
                                   periodic("daemon", 31, kE, kP, 3, 0.1),
                                   periodic("timer", 31, kE, kP, 50, 0.05, 7)};
    auto pureIdleCore = run(idleRef, Policy::core, 5);
    auto pureIdleSched = run(idleRef, Policy::task, 5);

    std::vector<Thread> threads = idleRef;
    threads.insert(threads.begin(), periodic("worker", 31, kP, kNone, 2400.0, 150.0, 100.0));
    auto r = scenario("idle followed by a burst at 2.5 s (csw event-driven response)", threads, 4.5, 1);
    const uint64_t burstStart = uint64_t(2500 * 1000) * kTicksPerUs;
    const uint64_t rateLimitTicks = 1500 * kTicksPerUs;
    uint64_t reachedAt = 0;
    unsigned idleSamples = 0, idleLow = 0;
    for (unsigned k = 5; k < 24; ++k) {
      ++idleSamples;
      idleLow += r.task.levels[1][k] <= 2;
    }
    for (const auto &ev : r.task.trace[1]) {
      if (ev.first >= burstStart && ev.second == 15) {
        reachedAt = ev.first;
        break;
      }
    }
    const double latencyUs = reachedAt ? double(reachedAt - burstStart) / kTicksPerUs : 1e9;
    printf("  burst at 2500.0 ms -> OPP 15 reached in %.0f us (limit 1500 us); idle-gap low %u/%u, pure idle %.0f%% vs %.0f%%\n",
           latencyUs, idleLow, idleSamples, 100 * pureIdleSched.lowFraction[1], 100 * pureIdleCore.lowFraction[1]);
    check(idleLow == idleSamples, "schedutil: 100% low-level residency throughout the idle gap before the burst");
    check(reachedAt && reachedAt - burstStart <= rateLimitTicks,
          "schedutil: post-idle burst reaches required OPP within one rate-limit period (<= 1500 us)");
    check(pureIdleSched.lowFraction[0] >= pureIdleCore.lowFraction[0] &&
              pureIdleSched.lowFraction[1] >= pureIdleCore.lowFraction[1],
          "schedutil: idle low-level fraction unchanged vs core estimator");
  }
  check(sm8850::compare(sm8850::Limits::DownOnly, sm8850::Suite::Verify) == 0,
        "SM8850 stock controls and rejected downshift witnesses");
  check(sm8850::compare(sm8850::Limits::Unrestricted, sm8850::Suite::Verify) == 0,
        "SM8850 stock controls and rejected unrestricted downshift witnesses");
  check(sm8850::comparePoll(sm8850::Suite::Verify) == 0,
        "SM8850 stock controls and rejected poll readback witnesses");
  check(sm8850::verifyPollEvaluation(), "SM8850 poll evaluation accepts benefit and rejects incomplete or regressing runs");
  check(sm8850::verifyFirstBlockChoices(), "SM8850 paired first-block OPP choices and re-wake guard");
  printf("\n%s\n", failures ? "FAILED" : "all checks passed");
  return failures != 0;
}
