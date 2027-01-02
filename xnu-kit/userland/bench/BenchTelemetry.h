// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    BENCH_MISSING, BENCH_OK, BENCH_TYPE, BENCH_RANGE, BENCH_STALE,
    BENCH_NOT_VALID, BENCH_UNCOMMITTED, BENCH_GPU_DOWN, BENCH_GX_NOT_ON,
    BENCH_NO_BASELINE, BENCH_COUNTER_RESET, BENCH_APPLE_UNVERIFIED, BENCH_SAMPLER_DISABLED, BENCH_REASON_COUNT
} BenchReason;

typedef enum {
    BENCH_REFRESH, BENCH_TEMP, BENCH_CURRENT, BENCH_EXTERNAL,
    BENCH_APPLE_RAW, BENCH_APPLE_POLICY, BENCH_EXTERNAL_CONFLICT,
    BENCH_GPU_UP, BENCH_GPU_GX, BENCH_GPU_REQUEST, BENCH_GPU_ACTIVE,
    BENCH_GPU_BUSY, BENCH_GPU_IFPC, BENCH_GPU_IFPC_PCT,
    BENCH_GPU_STALLS, BENCH_GPU_FAULTS, BENCH_METRIC_COUNT
} BenchMetric;

typedef struct { int64_t value; BenchReason reason; } BenchValue;
typedef BenchValue (*BenchRead)(const void *table, const char *key, bool boolean);
typedef struct {
    BenchValue refresh, stalls, faults;
    BenchValue apple_raw, apple_policy, raw_conflict;
    unsigned attempts, repeated_refresh_markers;
    unsigned count[BENCH_METRIC_COUNT][BENCH_REASON_COUNT];
} BenchTelemetry;

static inline BenchValue benchReject(BenchReason reason) {
    return (BenchValue){.reason = reason};
}
static inline BenchValue benchRange(BenchValue v, int64_t min, int64_t max) {
    return v.reason == BENCH_OK && (v.value < min || v.value > max) ? benchReject(BENCH_RANGE) : v;
}
static inline BenchValue benchRequire(BenchValue v, BenchReason zero) {
    return v.reason == BENCH_OK && !v.value ? benchReject(zero) : v;
}
static inline BenchValue benchGate(BenchValue v, BenchValue gate) {
    return gate.reason == BENCH_OK ? v : gate;
}
static inline BenchValue benchDelta(BenchValue value, BenchValue *previous) {
    BenchValue prior = *previous;
    *previous = value;
    if (value.reason != BENCH_OK) return value;
    if (prior.reason != BENCH_OK) return benchReject(BENCH_NO_BASELINE);
    if (prior.value > value.value) return benchReject(BENCH_COUNTER_RESET);
    return (BenchValue){value.value - prior.value, BENCH_OK};
}

// The benchmark's 0–10 s age limit screens for staleness. It cannot establish an atomic update.
static inline BenchValue benchRefresh(BenchTelemetry *s, BenchRead read, const void *power,
                                      int64_t now, BenchValue refresh) {
    if (refresh.reason == BENCH_OK) {
        if (s->refresh.reason == BENCH_OK && s->refresh.value == refresh.value) ++s->repeated_refresh_markers;
        s->refresh = refresh;
    }
    BenchValue valid = benchRequire(read(power, "TelemetryValid", true), BENCH_NOT_VALID);
    BenchValue last = benchRange(read(power, "LastValidSampleUptimeMS", false), 0, INT64_MAX);
    BenchValue gate = benchGate(last, benchGate(refresh, valid));
    if (gate.reason != BENCH_OK) return gate;
    if (last.value != refresh.value) return benchReject(BENCH_UNCOMMITTED);
    if (refresh.value > now || now - refresh.value > 10000) return benchReject(BENCH_STALE);
    return refresh;
}

static inline void benchSample(BenchTelemetry *s, BenchRead read, const void *power, const void *apple,
                               const void *gpu, int64_t uptime_ms, BenchValue out[BENCH_METRIC_COUNT]) {
    out[BENCH_REFRESH] = benchRange(read(power, "LastRefreshUptimeMS", false), 0, INT64_MAX);
    BenchValue refresh = benchRefresh(s, read, power, uptime_ms, out[BENCH_REFRESH]);
    out[BENCH_TEMP] = benchGate(benchRange(read(power, "PackTemperatureCentiC", false), -4000, 9000), refresh);
    if (out[BENCH_TEMP].reason == BENCH_OK) out[BENCH_TEMP].value *= 10;  // Signed centi°C to m°C.
    BenchValue current = read(power, "NetChargeCurrentUA", false);  // Negated gauge, INT32_MIN means no reading.
    out[BENCH_CURRENT] = benchGate(benchRange(current, -INT32_MAX, INT32_MAX), refresh);
    out[BENCH_EXTERNAL] = benchGate(benchRange(read(power, "ExternalOnline", false), 0, 1), refresh);
    // Apple can retain both flags and TelemetryValid after a failed update.
    BenchValue apple_gate = benchGate(benchRequire(read(apple, "TelemetryValid", true), BENCH_NOT_VALID), refresh);
    s->apple_raw = read(apple, "AppleRawExternalConnected", true);
    s->apple_policy = read(apple, "ExternalConnected", true);
    BenchValue unverified = benchReject(BENCH_APPLE_UNVERIFIED);
    out[BENCH_APPLE_RAW] = benchGate(benchGate(unverified, s->apple_raw), apple_gate);
    out[BENCH_APPLE_POLICY] = benchGate(benchGate(unverified, s->apple_policy), apple_gate);
    BenchValue physical = out[BENCH_EXTERNAL];
    BenchValue conflict = {physical.value != s->apple_raw.value, BENCH_OK};
    s->raw_conflict = benchGate(conflict, benchGate(s->apple_raw, physical));
    out[BENCH_EXTERNAL_CONFLICT] = benchGate(out[BENCH_APPLE_RAW], physical);

    out[BENCH_GPU_UP] = benchRange(read(gpu, "BaldurGpuUp", false), 0, 1);
    out[BENCH_GPU_GX] = benchRange(read(gpu, "BaldurGpuGxOn", false), 0, 1);
    BenchValue up = benchRequire(out[BENCH_GPU_UP], BENCH_GPU_DOWN);
    BenchValue gx = benchRequire(out[BENCH_GPU_GX], BENCH_GX_NOT_ON);
    // BaldurGpuProbe reports the cached clock request and highest supported OPP.
    BenchValue max = benchRange(read(gpu, "BaldurGpuMaxFreqMhz", false), 1, UINT32_MAX);
    BenchValue request = benchGate(benchRange(read(gpu, "BaldurGpuFreqMhz", false), 1, max.value), benchGate(max, up));
    out[BENCH_GPU_REQUEST] = request;
    out[BENCH_GPU_ACTIVE] = request.reason == BENCH_OK ? benchGate(request, gx) : request;
    BenchValue dcvs = benchRange(read(gpu, "BaldurGpuDcvs", false), 0, 1);
    out[BENCH_GPU_BUSY] = benchGate(benchRange(read(gpu, "BaldurGpuBusyPct", false), 0, 100),
                                   benchRequire(benchGate(dcvs, up), BENCH_SAMPLER_DISABLED));
    out[BENCH_GPU_IFPC] = benchGate(benchRange(read(gpu, "BaldurGpuIfpc", false), 0, 1), up);
    out[BENCH_GPU_IFPC_PCT] = benchGate(benchRange(read(gpu, "BaldurGpuIfpcPct", false), 0, 100),
                                       benchRequire(out[BENCH_GPU_IFPC], BENCH_SAMPLER_DISABLED));
    BenchValue stalls = benchRange(read(gpu, "BaldurGpuStalls", false), 0, UINT32_MAX);
    BenchValue faults = benchRange(read(gpu, "BaldurGpuSmmuFaults", false), 0, UINT32_MAX);
    out[BENCH_GPU_STALLS] = benchDelta(benchGate(stalls, up), &s->stalls);
    out[BENCH_GPU_FAULTS] = benchDelta(benchGate(faults, up), &s->faults);
    ++s->attempts;
    for (unsigned i = 0; i < BENCH_METRIC_COUNT; ++i) ++s->count[i][out[i].reason];
}

static const char *const bench_reasons[BENCH_REASON_COUNT] = {
    [BENCH_MISSING] = "missing", [BENCH_TYPE] = "wrong_type", [BENCH_RANGE] = "out_of_range",
    [BENCH_STALE] = "stale_or_future", [BENCH_NOT_VALID] = "telemetry_invalid",
    [BENCH_UNCOMMITTED] = "refresh_marker_mismatch", [BENCH_GPU_DOWN] = "gpu_down",
    [BENCH_GX_NOT_ON] = "gx_not_reported_on", [BENCH_SAMPLER_DISABLED] = "sampler_disabled",
    [BENCH_NO_BASELINE] = "no_contiguous_baseline", [BENCH_COUNTER_RESET] = "counter_decreased",
    [BENCH_APPLE_UNVERIFIED] = "apple_freshness_unverified",
};

static inline void benchPrintBattery(FILE *fp, BenchValue first, BenchValue last) {
    const BenchValue temps[] = {first, last};
    const char *const keys[] = {"start_temp_c", "end_temp_c"};
    fprintf(fp, "  \"battery\": {\"capacity_pct\": null, \"voltage_mv\": null, ");
    for (unsigned i = 0; i < 2; ++i) {
        if (temps[i].reason == BENCH_OK) fprintf(fp, "\"%s\": %.2f, ", keys[i], (double)temps[i].value / 1000.0);
        else fprintf(fp, "\"%s\": null, ", keys[i]);
    }
    fprintf(fp, "\"current_ma_median\": null, \"current_ma_mean\": null, \"samples\": 0, "
           "\"measured_load_mw\": null, \"battery_only\": null, \"battery_only_energy_mwh\": null, \"reasons\": {"
           "\"capacity_pct\": \"no_verified_gauge_epoch\", \"voltage_mv\": \"no_verified_gauge_epoch\", "
           "\"current_ma_median\": \"no_verified_gauge_epoch\", \"current_ma_mean\": \"no_verified_gauge_epoch\", "
           "\"measured_load_mw\": \"no_measured_load_source\", \"battery_only\": \"no_shared_producer_epoch\", "
           "\"battery_only_energy_mwh\": \"no_shared_producer_epoch\"");
    for (unsigned i = 0; i < 2; ++i)
        if (temps[i].reason != BENCH_OK) fprintf(fp, ", \"%s\": \"%s\"", keys[i], bench_reasons[temps[i].reason]);
    fprintf(fp, "}},\n");
}
