// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for FrameTrace decoding and Darwin telemetry.
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../BenchTelemetry.h"
#include "../FrameTraceAnalyze.h"

/* 19.2 MHz ARM generic timer: 1 ms = 19200 ticks, numer=125 denom=3 (Wait: 19.2MHz is 1000/19.2 = 125/2.4 -> 625/12 ns/tick). */
static const uint32_t kNumer = 625;
static const uint32_t kDenom = 12;
static uint64_t ms_to_ticks(double ms) {
    return (uint64_t)(ms * 1e6 * (double)kDenom / (double)kNumer + 0.5);
}

static int approx(double a, double b, double eps) {
    return fabs(a - b) <= eps;
}

static uint8_t *build_ring_blob(uint32_t cap, uint64_t next, const BaldurTraceEntry *slots, size_t *out_len) {
    size_t sz = sizeof(BaldurTraceHeader) + (size_t)cap * sizeof(BaldurTraceEntry);
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    assert(buf != NULL);
    BaldurTraceHeader h;
    memset(&h, 0, sizeof(h));
    h.magic = BALDUR_TRACE_MAGIC;
    h.version = BALDUR_TRACE_VERSION;
    h.entryBytes = sizeof(BaldurTraceEntry);
    h.capacity = cap;
    h.on = 0;
    h.numer = kNumer;
    h.denom = kDenom;
    h.next = next;
    h.now = ms_to_ticks(1000.0);
    memcpy(buf, &h, sizeof(h));
    if (cap && slots) memcpy(buf + sizeof(h), slots, (size_t)cap * sizeof(BaldurTraceEntry));
    *out_len = sz;
    return buf;
}

static void test_pipeline_decomposition(void) {
    /* Construct 4 frames on a 120 Hz display:
     * Frame 1 (content 10, fence 100): shown at t=10.0 ms (submit 2.0, gpu 2.5->5.0, prog 3.0, fdone 5.5, flip 6.0->9.8, latch 3800us)
     * Frame 2 (content 11, fence 101): shown at t=18.3 ms (interval 8.3 ms, normal)
     * Frame 3 (content 12, fence 102): shown at t=38.3 ms (interval 20.0 ms, long frame > 16.667 ms)
     * Frame 4 (content 13, fence 103): shown at t=46.6 ms (interval 8.3 ms, copy fallback shown b=0)
     */
    BaldurTraceEntry gpu[16];
    memset(gpu, 0, sizeof(gpu));
    size_t gi = 0;
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(2.5), kBaldurTraceGpuSubmit, 100, 42, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(5.0), kBaldurTraceGpuRetire, 100, 99, 0}; /* IRQ */
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(6.0), kBaldurTraceGpuFreq, 900, 600, 5};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(11.0), kBaldurTraceGpuSubmit, 101, 42, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(13.0), kBaldurTraceGpuRetire, 101, 100, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(21.0), kBaldurTraceGpuSubmit, 102, 42, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(33.0), kBaldurTraceGpuRetire, 102, 101, 1}; /* polled */
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(35.0), kBaldurTraceGpuFreq, 1100, 800, 7};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(39.0), kBaldurTraceGpuSubmit, 103, 42, 0};
    gpu[gi++] = (BaldurTraceEntry){ms_to_ticks(41.5), kBaldurTraceGpuRetire, 103, 102, 0};

    BaldurTraceEntry disp[32];
    memset(disp, 0, sizeof(disp));
    size_t di = 0;
    /* Frame 1 */
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(2.0), kBaldurTraceSwapSubmit, 1, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(3.0), kBaldurTraceSwapProgram, 1, 100, 10};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(5.5), kBaldurTraceFenceDone, 10, 100, 7};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(6.0), kBaldurTraceFlipRequest, 10, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(9.8), kBaldurTraceFlipDone, 10, (1u << 16), 3800};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(10.0), kBaldurTraceShown, 10, 1, 0};
    /* Frame 2 */
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(10.5), kBaldurTraceSwapSubmit, 2, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(11.5), kBaldurTraceSwapProgram, 2, 101, 11};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(13.5), kBaldurTraceFenceDone, 11, 101, 7};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(14.0), kBaldurTraceFlipRequest, 11, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(18.0), kBaldurTraceFlipDone, 11, (1u << 16), 4000};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(18.3), kBaldurTraceShown, 11, 1, 0};
    /* Frame 3 (long frame, 20 ms interval) */
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(20.0), kBaldurTraceSwapSubmit, 3, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(22.0), kBaldurTraceSwapProgram, 3, 102, 12};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(33.5), kBaldurTraceFenceDone, 12, 102, 7};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(34.0), kBaldurTraceFlipRequest, 12, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(38.0), kBaldurTraceFlipDone, 12, (1u << 16), 4000};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(38.3), kBaldurTraceShown, 12, 1, 0};
    /* Frame 4 (copy fallback) */
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(38.5), kBaldurTraceSwapSubmit, 4, 0, 0};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(39.5), kBaldurTraceSwapProgram, 4, 103, 13};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(42.0), kBaldurTraceFenceDone, 13, 103, 7};
    disp[di++] = (BaldurTraceEntry){ms_to_ticks(46.6), kBaldurTraceShown, 13, 0, 0};

    size_t glen = 0, dlen = 0;
    uint8_t *gbuf = build_ring_blob(16, gi, gpu, &glen);
    uint8_t *dbuf = build_ring_blob(32, di, disp, &dlen);

    BaldurTraceHeader gh, dh;
    BaldurTraceEntry *ge = NULL, *de = NULL;
    size_t gn = 0, dn = 0;
    int gw = 0, dw = 0;
    assert(baldurTraceDecode(gbuf, glen, &gh, &ge, &gn, &gw) == 0);
    assert(baldurTraceDecode(dbuf, dlen, &dh, &de, &dn, &dw) == 0);
    assert(gn == gi && dn == di && gw == 0 && dw == 0);

    BaldurTraceSummary s;
    assert(baldurTraceAnalyzeEntries(ge, gn, gw, de, dn, dw, dh.numer, dh.denom, 120.0, &s) == 0);
    assert(s.shown_frames == 4);
    assert(s.flipped_frames == 3);
    assert(s.copied_frames == 1);
    assert(s.long_frames == 1);
    assert(approx(s.long_frame_pct, 100.0 / 3.0, 0.05));
    assert(s.frame_ms.n == 3);
    assert(approx(s.frame_ms.min_v, 8.3, 0.05));
    assert(approx(s.frame_ms.max_v, 20.0, 0.05));
    assert(s.gpu_render_ms.n == 4);
    assert(approx(s.gpu_render_ms.min_v, 2.0, 0.05));
    assert(approx(s.gpu_render_ms.max_v, 12.0, 0.05));
    assert(s.submit_to_program_ms.n == 4);
    assert(approx(s.submit_to_program_ms.min_v, 1.0, 0.05));
    assert(approx(s.submit_to_program_ms.max_v, 2.0, 0.05));
    assert(s.flip_latch_ms.n == 3);
    assert(approx(s.flip_latch_ms.min_v, 3.8, 0.05));
    assert(s.dpu_latch_us.n == 3);
    assert(approx(s.dpu_latch_us.min_v, 3800.0, 1.0));
    assert(s.gpu_retire_irq == 3 && s.gpu_retire_polled == 1);
    assert(s.gpu_freq_samples == 2);
    assert(approx(s.gpu_avg_busy_permille, 700.0, 0.1));
    assert(approx(s.gpu_freq_mhz.min_v, 900.0, 0.1) && approx(s.gpu_freq_mhz.max_v, 1100.0, 0.1));

    /* Touch-to-display helper: move_abs at 10.2 ms should match Frame 2 submit (10.5) & shown (18.3). */
    uint64_t shown_abs = 0, submit_abs = 0;
    assert(baldurTraceFindFirstShown(de, dn, ms_to_ticks(10.2), &shown_abs, &submit_abs) == 1);
    assert(approx(baldurTicksToMs(submit_abs - ms_to_ticks(10.2), kNumer, kDenom), 0.3, 0.05));
    assert(approx(baldurTicksToMs(shown_abs - ms_to_ticks(10.2), kNumer, kDenom), 8.1, 0.05));
    /* Move after all frames returns 0. */
    assert(baldurTraceFindFirstShown(de, dn, ms_to_ticks(50.0), &shown_abs, &submit_abs) == 0);

    free(ge); free(de); free(gbuf); free(dbuf);
}

static void test_ring_wrap_and_fence_wrap(void) {
    /* Capacity 4 ring with next=6 (wrapped twice): oldest entries at indices 2,3, newest at 0,1. */
    BaldurTraceEntry slots[4];
    slots[2] = (BaldurTraceEntry){ms_to_ticks(10.0), kBaldurTraceGpuSubmit, 0xfffffffeU, 1, 0};
    slots[3] = (BaldurTraceEntry){ms_to_ticks(13.0), kBaldurTraceGpuRetire, 0x00000001U, 0xfffffffdU, 0};
    slots[0] = (BaldurTraceEntry){ms_to_ticks(20.0), kBaldurTraceGpuSubmit, 0x00000002U, 1, 0};
    slots[1] = (BaldurTraceEntry){ms_to_ticks(24.0), kBaldurTraceGpuRetire, 0x00000002U, 0x00000001U, 0};

    size_t glen = 0;
    uint8_t *gbuf = build_ring_blob(4, 6, slots, &glen);
    BaldurTraceHeader gh;
    BaldurTraceEntry *ge = NULL;
    size_t gn = 0;
    int gw = 0;
    assert(baldurTraceDecode(gbuf, glen, &gh, &ge, &gn, &gw) == 0);
    assert(gw == 1 && gn == 4);
    assert(ge[0].a == 0xfffffffeU && ge[3].a == 0x00000002U);

    BaldurTraceEntry disp[4];
    disp[0] = (BaldurTraceEntry){ms_to_ticks(11.0), kBaldurTraceSwapProgram, 1, 0xfffffffeU, 50};
    disp[1] = (BaldurTraceEntry){ms_to_ticks(15.0), kBaldurTraceShown, 50, 1, 0};
    disp[2] = (BaldurTraceEntry){ms_to_ticks(21.0), kBaldurTraceSwapProgram, 2, 0x00000002U, 51};
    disp[3] = (BaldurTraceEntry){ms_to_ticks(25.0), kBaldurTraceShown, 51, 1, 0};

    BaldurTraceSummary s;
    assert(baldurTraceAnalyzeEntries(ge, gn, gw, disp, 4, 0, kNumer, kDenom, 120.0, &s) == 0);
    assert(s.gpu_wrapped == 1 && s.shown_frames == 2);
    assert(s.gpu_render_ms.n == 2);
    assert(approx(s.gpu_render_ms.min_v, 3.0, 0.05));
    assert(approx(s.gpu_render_ms.max_v, 4.0, 0.05));

    /* Corrupt header rejection */
    gbuf[0] ^= 0xff;
    BaldurTraceEntry *bad = NULL;
    size_t badn = 0;
    assert(baldurTraceDecode(gbuf, glen, NULL, &bad, &badn, NULL) != 0);
    assert(bad == NULL && badn == 0);

    free(ge);
    free(gbuf);
}

typedef enum FixtureType {
    FIXTURE_MISSING,
    FIXTURE_BOOL,
    FIXTURE_I32,
    FIXTURE_I64,
    FIXTURE_TEXT,
    FIXTURE_FLOAT,
} FixtureType;

typedef struct FixtureField {
    const char *key;
    FixtureType type;
    int64_t value;
} FixtureField;

typedef struct FixtureTable {
    const FixtureField *fields;
    size_t count;
} FixtureTable;

#define FIXTURE_TABLE(fields) ((FixtureTable){fields, sizeof(fields) / sizeof((fields)[0])})

static BenchValue fixture_read(const void *input, const char *key, bool boolean) {
    const FixtureTable *table = input;
    if (table) {
        for (size_t i = 0; i < table->count; ++i) {
            const FixtureField *field = &table->fields[i];
            if (strcmp(field->key, key) || field->type == FIXTURE_MISSING) continue;
            bool expected_type = boolean ? field->type == FIXTURE_BOOL :
                field->type == FIXTURE_I32 || field->type == FIXTURE_I64;
            return expected_type ? (BenchValue){field->value, BENCH_OK} :
                (BenchValue){0, BENCH_TYPE};
        }
    }
    return (BenchValue){0, BENCH_MISSING};
}

enum PowerField { POWER_VALID, POWER_REFRESH, POWER_LAST_VALID, POWER_TEMP, POWER_CURRENT, POWER_EXTERNAL, POWER_CYCLES };
enum AppleField {
    APPLE_VALID, APPLE_RAW, APPLE_POLICY, APPLE_TEMP, APPLE_PACK_TEMP, APPLE_UPDATE,
    APPLE_LOAD, APPLE_INPUT_MW, APPLE_BATTERY_MW
};
enum GpuField { GPU_UP, GPU_GX, GPU_REQUEST, GPU_MAX, GPU_DCVS, GPU_BUSY, GPU_IFPC, GPU_IFPC_PCT, GPU_STALLS, GPU_FAULTS };

static const FixtureField kPower[] = {
    [POWER_VALID] = {"TelemetryValid", FIXTURE_BOOL, 1},
    [POWER_REFRESH] = {"LastRefreshUptimeMS", FIXTURE_I64, 20000},
    [POWER_LAST_VALID] = {"LastValidSampleUptimeMS", FIXTURE_I64, 20000},
    [POWER_TEMP] = {"PackTemperatureCentiC", FIXTURE_I64, 2500},
    [POWER_CURRENT] = {"NetChargeCurrentUA", FIXTURE_I64, 0},
    [POWER_EXTERNAL] = {"ExternalOnline", FIXTURE_I32, 0},
    [POWER_CYCLES] = {"RefreshCycles", FIXTURE_I32, 7},
};

static const FixtureField kApple[] = {
    [APPLE_VALID] = {"TelemetryValid", FIXTURE_BOOL, 1},
    [APPLE_RAW] = {"AppleRawExternalConnected", FIXTURE_BOOL, 0},
    [APPLE_POLICY] = {"ExternalConnected", FIXTURE_BOOL, 0},
    [APPLE_TEMP] = {"Temperature", FIXTURE_I32, -725},
    [APPLE_PACK_TEMP] = {"BatteryData.Temperature", FIXTURE_I64, 3120},
    [APPLE_UPDATE] = {"UpdateTime", FIXTURE_I64, 1760000000},
    [APPLE_LOAD] = {"PowerTelemetryData.SystemLoad", FIXTURE_I64, 0},
    [APPLE_INPUT_MW] = {"PowerTelemetryData.SystemPowerIn", FIXTURE_MISSING, 0},
    [APPLE_BATTERY_MW] = {"PowerTelemetryData.BatteryPower", FIXTURE_I64, 0},
};

/* This table represents the export from serialization, where the driver adds its diagnostics. */
static const FixtureField kGpu[] = {
    [GPU_UP] = {"BaldurGpuUp", FIXTURE_I32, 1},
    [GPU_GX] = {"BaldurGpuGxOn", FIXTURE_I32, 1},
    [GPU_REQUEST] = {"BaldurGpuFreqMhz", FIXTURE_I32, 646},
    [GPU_MAX] = {"BaldurGpuMaxFreqMhz", FIXTURE_I32, 1050},
    [GPU_DCVS] = {"BaldurGpuDcvs", FIXTURE_I32, 1},
    [GPU_BUSY] = {"BaldurGpuBusyPct", FIXTURE_I32, 0},
    [GPU_IFPC] = {"BaldurGpuIfpc", FIXTURE_I32, 1},
    [GPU_IFPC_PCT] = {"BaldurGpuIfpcPct", FIXTURE_I32, 0},
    [GPU_STALLS] = {"BaldurGpuStalls", FIXTURE_I32, 10},
    [GPU_FAULTS] = {"BaldurGpuSmmuFaults", FIXTURE_I32, 100},
};

static void expect_value(BenchValue actual, int64_t expected) {
    assert(actual.reason == BENCH_OK);
    assert(actual.value == expected);
}

static void expect_supply_reasons(const BenchValue out[BENCH_METRIC_COUNT],
                                  BenchReason raw, BenchReason policy, BenchReason conflict) {
    assert(out[BENCH_APPLE_RAW].reason == raw);
    assert(out[BENCH_APPLE_POLICY].reason == policy);
    assert(out[BENCH_EXTERNAL_CONFLICT].reason == conflict);
}

static void expect_attempts(const BenchTelemetry *state, unsigned attempts) {
    assert(state->attempts == attempts);
    for (size_t metric = 0; metric < BENCH_METRIC_COUNT; ++metric) {
        uint64_t sum = 0;
        for (size_t reason = 0; reason < BENCH_REASON_COUNT; ++reason)
            sum += state->count[metric][reason];
        assert(sum == attempts);
    }
}

static void test_battery_json(void) {
    FixtureField fields[sizeof(kPower) / sizeof(kPower[0])];
    memcpy(fields, kPower, sizeof(kPower));
    const FixtureTable power = FIXTURE_TABLE(fields);
    const FixtureTable apple = FIXTURE_TABLE(kApple);
    BenchTelemetry state = {0};
    BenchValue out[BENCH_METRIC_COUNT];
    fields[POWER_TEMP].value = -725;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20001, out);
    BenchValue first = out[BENCH_TEMP];
    fields[POWER_TEMP].type = FIXTURE_MISSING;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20002, out);

    /* A missing endpoint stays null even when Apple still has both temperature witnesses. */
    FILE *fp = tmpfile();
    assert(fp);
    benchPrintBattery(fp, first, out[BENCH_TEMP]);
    rewind(fp);
    char json[2048] = {0};
    size_t length = fread(json, 1, sizeof(json) - 1, fp);
    assert(length && feof(fp) && !ferror(fp));
    fclose(fp);
    assert(strstr(json, "\"start_temp_c\": -7.25,"));
    assert(strstr(json, "\"end_temp_c\": null,"));
    assert(strstr(json, "\"end_temp_c\": \"missing\""));
    assert(strstr(json, "\"samples\": 0,"));
    const char *unsupported[] = {
        "capacity_pct", "voltage_mv", "current_ma_median", "current_ma_mean",
        "measured_load_mw", "battery_only", "battery_only_energy_mwh",
    };
    const char *reasons = strstr(json, "\"reasons\": {");
    assert(reasons);
    for (size_t i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); ++i) {
        char key[64];
        snprintf(key, sizeof(key), "\"%s\": null", unsupported[i]);
        assert(strstr(json, key));
        snprintf(key, sizeof(key), "\"%s\": \"", unsupported[i]);
        const char *reason = strstr(reasons, key);
        assert(reason && reason[strlen(key)] != '"');
    }
}

static void test_pack_temperature(void) {
    FixtureField fields[sizeof(kPower) / sizeof(kPower[0])];
    memcpy(fields, kPower, sizeof(kPower));
    const FixtureTable power = FIXTURE_TABLE(fields);
    const FixtureTable apple = FIXTURE_TABLE(kApple);
    BenchTelemetry state = {0};
    BenchValue out[BENCH_METRIC_COUNT];
    const struct {
        FixtureType type;
        int64_t centi_c;
        BenchReason reason;
        int64_t milli_c;
    } cases[] = {
        {FIXTURE_I64, 2500, BENCH_OK, 25000},
        {FIXTURE_I64, 3120, BENCH_OK, 31200},
        {FIXTURE_I64, -725, BENCH_OK, -7250},
        {FIXTURE_I64, 0, BENCH_OK, 0},
        {FIXTURE_I64, -4000, BENCH_OK, -40000},
        {FIXTURE_I64, 9000, BENCH_OK, 90000},
        {FIXTURE_I64, -4001, BENCH_RANGE, 0},
        {FIXTURE_I64, 9001, BENCH_RANGE, 0},
        {FIXTURE_I64, INT64_MIN, BENCH_RANGE, 0},
        {FIXTURE_I64, INT64_MAX, BENCH_RANGE, 0},
        {FIXTURE_TEXT, 2500, BENCH_TYPE, 0},
        {FIXTURE_FLOAT, 2500, BENCH_TYPE, 0},
        {FIXTURE_BOOL, 0, BENCH_TYPE, 0},
        {FIXTURE_MISSING, 0, BENCH_MISSING, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        fields[POWER_TEMP].type = cases[i].type;
        fields[POWER_TEMP].value = cases[i].centi_c;
        benchSample(&state, fixture_read, &power, &apple, NULL, 20000, out);
        assert(out[BENCH_TEMP].reason == cases[i].reason);
        if (cases[i].reason == BENCH_OK) expect_value(out[BENCH_TEMP], cases[i].milli_c);
    }
    expect_attempts(&state, 14);
    assert(state.count[BENCH_TEMP][BENCH_OK] == 6);
    assert(state.count[BENCH_TEMP][BENCH_RANGE] == 4);
    assert(state.count[BENCH_TEMP][BENCH_TYPE] == 3);
    assert(state.count[BENCH_TEMP][BENCH_MISSING] == 1);
    assert(state.repeated_refresh_markers == 13);
}

static void test_power_freshness(void) {
    FixtureField fields[sizeof(kPower) / sizeof(kPower[0])];
    memcpy(fields, kPower, sizeof(kPower));
    const FixtureTable power = FIXTURE_TABLE(fields);
    const FixtureTable apple = FIXTURE_TABLE(kApple);
    BenchTelemetry state = {0};
    BenchValue out[BENCH_METRIC_COUNT];
    const struct {
        int64_t uptime;
        FixtureType valid_type;
        int64_t valid;
        FixtureType refresh_type;
        int64_t refresh;
        FixtureType last_valid_type;
        int64_t last_valid;
        BenchReason reason;
    } cases[] = {
        {20000, FIXTURE_BOOL, 1, FIXTURE_I64, 20000, FIXTURE_I64, 20000, BENCH_OK},
        {30000, FIXTURE_BOOL, 1, FIXTURE_I64, 20000, FIXTURE_I64, 20000, BENCH_OK},
        {30001, FIXTURE_BOOL, 1, FIXTURE_I64, 20000, FIXTURE_I64, 20000, BENCH_STALE},
        {19999, FIXTURE_BOOL, 1, FIXTURE_I64, 20000, FIXTURE_I64, 20000, BENCH_STALE},
        {20000, FIXTURE_BOOL, 1, FIXTURE_MISSING, 0, FIXTURE_I64, 20000, BENCH_MISSING},
        {20000, FIXTURE_BOOL, 1, FIXTURE_TEXT, 20000, FIXTURE_I64, 20000, BENCH_TYPE},
        {20000, FIXTURE_BOOL, 1, FIXTURE_I64, 20000, FIXTURE_MISSING, 0, BENCH_MISSING},
        {20000, FIXTURE_BOOL, 1, FIXTURE_I64, 20000, FIXTURE_FLOAT, 20000, BENCH_TYPE},
        {20000, FIXTURE_BOOL, 0, FIXTURE_I64, 20000, FIXTURE_I64, 20000, BENCH_NOT_VALID},
        {20000, FIXTURE_I32, 1, FIXTURE_I64, 20000, FIXTURE_I64, 20000, BENCH_TYPE},
        {20000, FIXTURE_MISSING, 0, FIXTURE_I64, 20000, FIXTURE_I64, 20000, BENCH_MISSING},
        {20001, FIXTURE_BOOL, 1, FIXTURE_I64, 20001, FIXTURE_I64, 20000, BENCH_UNCOMMITTED},
        {20001, FIXTURE_BOOL, 1, FIXTURE_I64, 20000, FIXTURE_I64, 20001, BENCH_UNCOMMITTED},
        {20001, FIXTURE_BOOL, 1, FIXTURE_I64, -1, FIXTURE_I64, -1, BENCH_RANGE},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        fields[POWER_VALID].type = cases[i].valid_type;
        fields[POWER_VALID].value = cases[i].valid;
        fields[POWER_REFRESH].type = cases[i].refresh_type;
        fields[POWER_REFRESH].value = cases[i].refresh;
        fields[POWER_LAST_VALID].type = cases[i].last_valid_type;
        fields[POWER_LAST_VALID].value = cases[i].last_valid;
        benchSample(&state, fixture_read, &power, &apple, NULL, cases[i].uptime, out);
        assert(out[BENCH_TEMP].reason == cases[i].reason);
        assert(out[BENCH_EXTERNAL].reason == cases[i].reason);
        expect_value(state.apple_raw, 0);
        expect_value(state.apple_policy, 0);
        BenchReason supply = cases[i].reason == BENCH_OK ? BENCH_APPLE_UNVERIFIED : cases[i].reason;
        expect_supply_reasons(out, supply, supply, supply);
        if (cases[i].reason == BENCH_OK) {
            expect_value(state.raw_conflict, 0);
        } else {
            assert(state.raw_conflict.reason == cases[i].reason);
        }
        if (cases[i].refresh_type == FIXTURE_I64 && cases[i].refresh >= 0) {
            expect_value(out[BENCH_REFRESH], cases[i].refresh);
        } else {
            assert(out[BENCH_REFRESH].reason == cases[i].reason);
        }
    }
    expect_attempts(&state, 14);
    assert(state.count[BENCH_TEMP][BENCH_OK] == 2);
    assert(state.count[BENCH_TEMP][BENCH_STALE] == 2);
    assert(state.count[BENCH_TEMP][BENCH_UNCOMMITTED] == 2);
    for (size_t metric = BENCH_APPLE_RAW; metric <= BENCH_EXTERNAL_CONFLICT; ++metric) {
        assert(state.count[metric][BENCH_OK] == 0);
        assert(state.count[metric][BENCH_APPLE_UNVERIFIED] == 2);
        assert(state.count[metric][BENCH_STALE] == 2);
        assert(state.count[metric][BENCH_UNCOMMITTED] == 2);
    }
    assert(state.repeated_refresh_markers == 8);
}

static void test_power_observations(void) {
    FixtureField power_fields[sizeof(kPower) / sizeof(kPower[0])];
    FixtureField apple_fields[sizeof(kApple) / sizeof(kApple[0])];
    memcpy(power_fields, kPower, sizeof(kPower));
    memcpy(apple_fields, kApple, sizeof(kApple));
    const FixtureTable power = FIXTURE_TABLE(power_fields);
    const FixtureTable apple = FIXTURE_TABLE(apple_fields);
    BenchTelemetry state = {0};
    BenchValue out[BENCH_METRIC_COUNT];

    /* Missing physical input is distinct from a published zero or a computed zero load. */
    power_fields[POWER_EXTERNAL].type = FIXTURE_MISSING;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20001, out);
    expect_value(out[BENCH_CURRENT], 0);
    expect_value(state.apple_raw, 0);
    expect_value(state.apple_policy, 0);
    assert(out[BENCH_EXTERNAL].reason == BENCH_MISSING);
    assert(state.raw_conflict.reason == BENCH_MISSING);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED, BENCH_MISSING);

    /* Weak adapter: both physical sources report online, while battery policy reports offline. */
    power_fields[POWER_EXTERNAL].type = FIXTURE_I32;
    power_fields[POWER_EXTERNAL].value = 1;
    apple_fields[APPLE_RAW].value = 1;
    power_fields[POWER_CURRENT].value = -120000;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20002, out);
    expect_value(out[BENCH_CURRENT], -120000);
    expect_value(out[BENCH_EXTERNAL], 1);
    expect_value(state.apple_raw, 1);
    expect_value(state.apple_policy, 0);
    expect_value(state.raw_conflict, 0);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED);

    /* Mixed supply with discharge and a plausible computed load still yields individual observations. */
    apple_fields[APPLE_POLICY].value = 1;
    apple_fields[APPLE_INPUT_MW].type = FIXTURE_I64;
    apple_fields[APPLE_INPUT_MW].value = 3320;
    apple_fields[APPLE_BATTERY_MW].value = -480;
    apple_fields[APPLE_LOAD].value = 3800;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20003, out);
    expect_value(out[BENCH_CURRENT], -120000);
    expect_value(out[BENCH_EXTERNAL], 1);
    expect_value(state.apple_raw, 1);
    expect_value(state.apple_policy, 1);
    expect_value(state.raw_conflict, 0);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED);

    /* The published zero hides a negative balance. It cannot settle the raw-state conflict. */
    apple_fields[APPLE_INPUT_MW].value = 0;
    apple_fields[APPLE_BATTERY_MW].value = 480;
    apple_fields[APPLE_LOAD].value = 0;
    apple_fields[APPLE_RAW].value = 0;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20004, out);
    expect_value(out[BENCH_EXTERNAL], 1);
    expect_value(state.apple_raw, 0);
    expect_value(state.apple_policy, 1);
    expect_value(state.raw_conflict, 1);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED);

    /* Unplugged discharge preserves the real zeros even with no adapter load measurement. */
    power_fields[POWER_EXTERNAL].value = 0;
    apple_fields[APPLE_POLICY].value = 0;
    apple_fields[APPLE_BATTERY_MW].value = -480;
    apple_fields[APPLE_LOAD].value = 480;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20005, out);
    expect_value(out[BENCH_CURRENT], -120000);
    expect_value(out[BENCH_EXTERNAL], 0);
    expect_value(state.apple_raw, 0);
    expect_value(state.apple_policy, 0);
    expect_value(state.raw_conflict, 0);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED);

    power_fields[POWER_EXTERNAL].value = 2;
    power_fields[POWER_CURRENT].value = INT64_C(2147483648);
    apple_fields[APPLE_RAW].type = FIXTURE_I32;
    apple_fields[APPLE_POLICY].type = FIXTURE_TEXT;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20006, out);
    assert(out[BENCH_CURRENT].reason == BENCH_RANGE);
    assert(out[BENCH_EXTERNAL].reason == BENCH_RANGE);
    assert(state.apple_raw.reason == BENCH_TYPE);
    assert(state.apple_policy.reason == BENCH_TYPE);
    assert(state.raw_conflict.reason == BENCH_RANGE);
    expect_supply_reasons(out, BENCH_TYPE, BENCH_TYPE, BENCH_RANGE);
    expect_attempts(&state, 6);
    assert(state.count[BENCH_APPLE_RAW][BENCH_APPLE_UNVERIFIED] == 5);
    assert(state.count[BENCH_APPLE_POLICY][BENCH_APPLE_UNVERIFIED] == 5);
    assert(state.count[BENCH_EXTERNAL_CONFLICT][BENCH_APPLE_UNVERIFIED] == 4);
    assert(state.repeated_refresh_markers == 5);
}

static void test_interleaved_apple_publication(void) {
    FixtureField power_fields[sizeof(kPower) / sizeof(kPower[0])];
    FixtureField apple_fields[sizeof(kApple) / sizeof(kApple[0])];
    memcpy(power_fields, kPower, sizeof(kPower));
    memcpy(apple_fields, kApple, sizeof(kApple));
    const FixtureTable power = FIXTURE_TABLE(power_fields);
    const FixtureTable apple = FIXTURE_TABLE(apple_fields);
    BenchTelemetry state = {0};
    BenchValue out[BENCH_METRIC_COUNT];

    benchSample(&state, fixture_read, &power, &apple, NULL, 20001, out);
    expect_value(out[BENCH_TEMP], 25000);
    expect_value(state.apple_raw, 0);
    expect_value(state.apple_policy, 0);
    expect_value(state.raw_conflict, 0);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED);

    /* The earlier direct field disappears. Apple-first can still observe the old signed I32 value. */
    ++power_fields[POWER_CYCLES].value;
    power_fields[POWER_TEMP].type = FIXTURE_MISSING;
    power_fields[POWER_CURRENT].value = -90000;
    power_fields[POWER_EXTERNAL].value = 1;
    apple_fields[APPLE_PACK_TEMP].type = FIXTURE_MISSING;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20002, out);
    assert(out[BENCH_TEMP].reason == BENCH_MISSING);
    expect_value(out[BENCH_REFRESH], 20000);
    expect_value(out[BENCH_CURRENT], -90000);
    expect_value(state.apple_raw, 0);
    expect_value(state.apple_policy, 0);
    expect_value(state.raw_conflict, 1);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED);

    /* Power-first captures the same old bookends as Apple publishes a newer signed I64 witness. */
    apple_fields[APPLE_TEMP].type = FIXTURE_MISSING;
    apple_fields[APPLE_PACK_TEMP].type = FIXTURE_I64;
    apple_fields[APPLE_PACK_TEMP].value = -725;
    apple_fields[APPLE_UPDATE].value++;
    apple_fields[APPLE_RAW].value = 1;
    apple_fields[APPLE_LOAD].value = -1;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20003, out);
    assert(out[BENCH_TEMP].reason == BENCH_MISSING);
    expect_value(out[BENCH_REFRESH], 20000);
    expect_value(out[BENCH_CURRENT], -90000);
    expect_value(state.apple_raw, 1);
    expect_value(state.apple_policy, 0);
    expect_value(state.raw_conflict, 0);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED);

    /* A failed newer refresh leaves Apple TelemetryValid=true and its previous fields intact. */
    power_fields[POWER_REFRESH].value = 20003;
    power_fields[POWER_VALID].value = 0;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20004, out);
    assert(out[BENCH_TEMP].reason == BENCH_NOT_VALID);
    assert(out[BENCH_CURRENT].reason == BENCH_NOT_VALID);
    assert(out[BENCH_EXTERNAL].reason == BENCH_NOT_VALID);
    expect_value(state.apple_raw, 1);
    expect_value(state.apple_policy, 0);
    assert(state.raw_conflict.reason == BENCH_NOT_VALID);
    expect_supply_reasons(out, BENCH_NOT_VALID, BENCH_NOT_VALID, BENCH_NOT_VALID);
    for (size_t metric = BENCH_APPLE_RAW; metric <= BENCH_EXTERNAL_CONFLICT; ++metric) {
        assert(state.count[metric][BENCH_OK] == 0);
        assert(state.count[metric][BENCH_NOT_VALID] == 1);
    }

    /* Apple invalidation keeps the retained fields visible as witnesses. */
    apple_fields[APPLE_VALID].value = 0;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20005, out);
    assert(out[BENCH_TEMP].reason == BENCH_NOT_VALID);
    expect_value(state.apple_raw, 1);
    expect_value(state.apple_policy, 0);
    assert(state.raw_conflict.reason == BENCH_NOT_VALID);
    expect_supply_reasons(out, BENCH_NOT_VALID, BENCH_NOT_VALID, BENCH_NOT_VALID);

    /* BaldurPower can recover before Apple, while exposing a typed diagnostic disagreement. */
    power_fields[POWER_VALID] = kPower[POWER_VALID];
    power_fields[POWER_REFRESH].value = 20006;
    power_fields[POWER_LAST_VALID].value = 20006;
    power_fields[POWER_TEMP] = kPower[POWER_TEMP];
    power_fields[POWER_EXTERNAL].value = 0;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20006, out);
    expect_value(out[BENCH_TEMP], 25000);
    expect_value(out[BENCH_EXTERNAL], 0);
    expect_value(state.apple_raw, 1);
    expect_value(state.apple_policy, 0);
    expect_value(state.raw_conflict, 1);
    expect_supply_reasons(out, BENCH_NOT_VALID, BENCH_NOT_VALID, BENCH_NOT_VALID);

    apple_fields[APPLE_VALID] = kApple[APPLE_VALID];
    apple_fields[APPLE_RAW].value = 0;
    apple_fields[APPLE_POLICY].value = 1;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20007, out);
    expect_value(out[BENCH_EXTERNAL], 0);
    expect_value(state.apple_raw, 0);
    expect_value(state.apple_policy, 1);
    expect_value(state.raw_conflict, 0);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED, BENCH_APPLE_UNVERIFIED);

    expect_attempts(&state, 7);
    for (size_t metric = BENCH_APPLE_RAW; metric <= BENCH_EXTERNAL_CONFLICT; ++metric) {
        assert(state.count[metric][BENCH_OK] == 0);
        assert(state.count[metric][BENCH_NOT_VALID] == 3);
        assert(state.count[metric][BENCH_APPLE_UNVERIFIED] == 4);
    }
    assert(state.repeated_refresh_markers == 4);
}

static void test_apple_input_rejections(void) {
    FixtureField fields[sizeof(kApple) / sizeof(kApple[0])];
    memcpy(fields, kApple, sizeof(kApple));
    const FixtureTable power = FIXTURE_TABLE(kPower);
    const FixtureTable apple = FIXTURE_TABLE(fields);
    BenchTelemetry state = {0};
    BenchValue out[BENCH_METRIC_COUNT];

    fields[APPLE_RAW].type = FIXTURE_MISSING;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20001, out);
    assert(state.apple_raw.reason == BENCH_MISSING);
    expect_value(state.apple_policy, 0);
    assert(state.raw_conflict.reason == BENCH_MISSING);
    expect_supply_reasons(out, BENCH_MISSING, BENCH_APPLE_UNVERIFIED, BENCH_MISSING);

    fields[APPLE_RAW].type = FIXTURE_I32;
    fields[APPLE_RAW].value = 1;
    fields[APPLE_POLICY].type = FIXTURE_MISSING;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20002, out);
    assert(state.apple_raw.reason == BENCH_TYPE);
    assert(state.apple_policy.reason == BENCH_MISSING);
    assert(state.raw_conflict.reason == BENCH_TYPE);
    expect_supply_reasons(out, BENCH_TYPE, BENCH_MISSING, BENCH_TYPE);

    fields[APPLE_RAW].type = FIXTURE_BOOL;
    fields[APPLE_POLICY].type = FIXTURE_TEXT;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20003, out);
    expect_value(state.apple_raw, 1);
    assert(state.apple_policy.reason == BENCH_TYPE);
    expect_value(state.raw_conflict, 1);
    expect_supply_reasons(out, BENCH_APPLE_UNVERIFIED, BENCH_TYPE, BENCH_APPLE_UNVERIFIED);

    /* Apple validity is checked before individual fields. */
    fields[APPLE_VALID].type = FIXTURE_MISSING;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20004, out);
    expect_value(state.apple_raw, 1);
    assert(state.apple_policy.reason == BENCH_TYPE);
    expect_value(state.raw_conflict, 1);
    expect_supply_reasons(out, BENCH_MISSING, BENCH_MISSING, BENCH_MISSING);

    fields[APPLE_VALID].type = FIXTURE_I32;
    fields[APPLE_POLICY].type = FIXTURE_MISSING;
    benchSample(&state, fixture_read, &power, &apple, NULL, 20005, out);
    expect_value(state.apple_raw, 1);
    assert(state.apple_policy.reason == BENCH_MISSING);
    expect_value(state.raw_conflict, 1);
    expect_supply_reasons(out, BENCH_TYPE, BENCH_TYPE, BENCH_TYPE);

    /* A stale BaldurPower refresh takes priority over malformed Apple validity and a missing flag. */
    benchSample(&state, fixture_read, &power, &apple, NULL, 30001, out);
    expect_value(state.apple_raw, 1);
    assert(state.apple_policy.reason == BENCH_MISSING);
    assert(state.raw_conflict.reason == BENCH_STALE);
    expect_supply_reasons(out, BENCH_STALE, BENCH_STALE, BENCH_STALE);

    expect_attempts(&state, 6);
    assert(strcmp(bench_reasons[BENCH_APPLE_UNVERIFIED], "apple_freshness_unverified") == 0);
}

static void test_gpu_state_and_frequency(void) {
    FixtureField fields[sizeof(kGpu) / sizeof(kGpu[0])];
    memcpy(fields, kGpu, sizeof(kGpu));
    const FixtureTable gpu = FIXTURE_TABLE(fields);
    BenchTelemetry state = {0};
    BenchValue out[BENCH_METRIC_COUNT];

    benchSample(&state, fixture_read, NULL, NULL, NULL, 20000, out);
    assert(out[BENCH_GPU_UP].reason == BENCH_MISSING);
    assert(out[BENCH_GPU_GX].reason == BENCH_MISSING);
    assert(out[BENCH_GPU_ACTIVE].reason == BENCH_MISSING);

    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20001, out);
    expect_value(out[BENCH_GPU_UP], 1);
    expect_value(out[BENCH_GPU_GX], 1);
    expect_value(out[BENCH_GPU_REQUEST], 646);
    expect_value(out[BENCH_GPU_ACTIVE], 646);

    fields[GPU_GX].value = 0;
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20002, out);
    expect_value(out[BENCH_GPU_GX], 0);
    expect_value(out[BENCH_GPU_REQUEST], 646);
    assert(out[BENCH_GPU_ACTIVE].reason == BENCH_GX_NOT_ON);
    expect_value(out[BENCH_GPU_BUSY], 0);
    expect_value(out[BENCH_GPU_IFPC], 1);
    expect_value(out[BENCH_GPU_IFPC_PCT], 0);

    fields[GPU_GX].type = FIXTURE_MISSING;
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20003, out);
    expect_value(out[BENCH_GPU_UP], 1);
    expect_value(out[BENCH_GPU_REQUEST], 646);
    assert(out[BENCH_GPU_GX].reason == BENCH_MISSING);
    assert(out[BENCH_GPU_ACTIVE].reason == BENCH_MISSING);

    fields[GPU_GX].type = FIXTURE_BOOL;
    fields[GPU_GX].value = 1;
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20004, out);
    expect_value(out[BENCH_GPU_REQUEST], 646);
    assert(out[BENCH_GPU_GX].reason == BENCH_TYPE);
    assert(out[BENCH_GPU_ACTIVE].reason == BENCH_TYPE);

    fields[GPU_UP].type = FIXTURE_MISSING;
    fields[GPU_GX] = kGpu[GPU_GX];
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20005, out);
    expect_value(out[BENCH_GPU_GX], 1);
    assert(out[BENCH_GPU_UP].reason == BENCH_MISSING);
    assert(out[BENCH_GPU_ACTIVE].reason == BENCH_MISSING);
    assert(out[BENCH_GPU_BUSY].reason == BENCH_MISSING);
    assert(out[BENCH_GPU_IFPC_PCT].reason == BENCH_MISSING);

    fields[GPU_UP] = kGpu[GPU_UP];
    fields[GPU_UP].value = 0;
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20006, out);
    expect_value(out[BENCH_GPU_UP], 0);
    expect_value(out[BENCH_GPU_GX], 1);
    assert(out[BENCH_GPU_REQUEST].reason == BENCH_GPU_DOWN);
    assert(out[BENCH_GPU_ACTIVE].reason == BENCH_GPU_DOWN);
    assert(out[BENCH_GPU_BUSY].reason == BENCH_GPU_DOWN);
    assert(out[BENCH_GPU_IFPC].reason == BENCH_GPU_DOWN);
    assert(out[BENCH_GPU_IFPC_PCT].reason == BENCH_GPU_DOWN);

    fields[GPU_REQUEST].value = 0;
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20007, out);
    assert(out[BENCH_GPU_ACTIVE].reason == BENCH_GPU_DOWN);

    fields[GPU_UP] = kGpu[GPU_UP];
    fields[GPU_REQUEST].value = 1050;
    fields[GPU_BUSY].value = 100;
    fields[GPU_IFPC].value = 1;
    fields[GPU_IFPC_PCT].value = 100;
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20008, out);
    expect_value(out[BENCH_GPU_ACTIVE], 1050);
    expect_value(out[BENCH_GPU_BUSY], 100);
    expect_value(out[BENCH_GPU_IFPC], 1);
    expect_value(out[BENCH_GPU_IFPC_PCT], 100);

    fields[GPU_REQUEST].value = 1051;
    fields[GPU_BUSY].value = -1;
    fields[GPU_IFPC_PCT].value = 101;
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20009, out);
    assert(out[BENCH_GPU_REQUEST].reason == BENCH_RANGE);
    assert(out[BENCH_GPU_ACTIVE].reason == BENCH_RANGE);
    assert(out[BENCH_GPU_BUSY].reason == BENCH_RANGE);
    assert(out[BENCH_GPU_IFPC_PCT].reason == BENCH_RANGE);

    fields[GPU_REQUEST] = kGpu[GPU_REQUEST];
    fields[GPU_MAX].type = FIXTURE_MISSING;
    fields[GPU_GX].value = 2;
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20010, out);
    assert(out[BENCH_GPU_REQUEST].reason == BENCH_MISSING);
    assert(out[BENCH_GPU_GX].reason == BENCH_RANGE);
    assert(out[BENCH_GPU_ACTIVE].reason != BENCH_OK);

    fields[GPU_REQUEST].value = 0;
    fields[GPU_MAX] = kGpu[GPU_MAX];
    fields[GPU_GX] = kGpu[GPU_GX];
    benchSample(&state, fixture_read, NULL, NULL, &gpu, 20011, out);
    assert(out[BENCH_GPU_REQUEST].reason == BENCH_RANGE);
    assert(out[BENCH_GPU_ACTIVE].reason == BENCH_RANGE);

    expect_attempts(&state, 12);
    assert(state.count[BENCH_GPU_ACTIVE][BENCH_OK] == 2);
    assert(state.count[BENCH_GPU_REQUEST][BENCH_OK] == 5);
    assert(state.count[BENCH_GPU_ACTIVE][BENCH_GPU_DOWN] == 2);
    assert(state.count[BENCH_GPU_ACTIVE][BENCH_GX_NOT_ON] == 1);
}

static void test_gpu_sampler_enable(void) {
    FixtureField fields[sizeof(kGpu) / sizeof(kGpu[0])];
    memcpy(fields, kGpu, sizeof(kGpu));
    const FixtureTable gpu = FIXTURE_TABLE(fields);
    BenchTelemetry state = {0};
    BenchValue out[BENCH_METRIC_COUNT];
    const struct {
        int64_t dcvs, ifpc, busy, residency;
    } transitions[] = {
        {0, 0, 0, 73},  /* Stopped DCVS publishes zero and stopped IFPC retains 73%. */
        {1, 0, 45, 73},
        {1, 1, 0, 0},   /* Both zeros are genuine eligible readings even with GX off. */
        {0, 1, 0, 73},
        {0, 0, 0, 73},
    };
    fields[GPU_GX].value = 0;
    for (size_t i = 0; i < sizeof(transitions) / sizeof(transitions[0]); ++i) {
        fields[GPU_DCVS].value = transitions[i].dcvs;
        fields[GPU_IFPC].value = transitions[i].ifpc;
        fields[GPU_BUSY].value = transitions[i].busy;
        fields[GPU_IFPC_PCT].value = transitions[i].residency;
        benchSample(&state, fixture_read, NULL, NULL, &gpu, 20000, out);
        expect_value(out[BENCH_GPU_IFPC], transitions[i].ifpc);
        if (transitions[i].dcvs) expect_value(out[BENCH_GPU_BUSY], transitions[i].busy);
        else assert(out[BENCH_GPU_BUSY].reason == BENCH_SAMPLER_DISABLED);
        if (transitions[i].ifpc) expect_value(out[BENCH_GPU_IFPC_PCT], transitions[i].residency);
        else assert(out[BENCH_GPU_IFPC_PCT].reason == BENCH_SAMPLER_DISABLED);
    }

    const struct {
        FixtureType type;
        int64_t value;
        BenchReason reason;
    } invalid_flags[] = {
        {FIXTURE_MISSING, 0, BENCH_MISSING},
        {FIXTURE_BOOL, 1, BENCH_TYPE},
        {FIXTURE_FLOAT, 1, BENCH_TYPE},
        {FIXTURE_I32, -1, BENCH_RANGE},
        {FIXTURE_I64, 2, BENCH_RANGE},
    };
    fields[GPU_BUSY].value = 21;
    for (size_t i = 0; i < sizeof(invalid_flags) / sizeof(invalid_flags[0]); ++i) {
        fields[GPU_DCVS].type = invalid_flags[i].type;
        fields[GPU_DCVS].value = invalid_flags[i].value;
        fields[GPU_IFPC] = kGpu[GPU_IFPC];
        benchSample(&state, fixture_read, NULL, NULL, &gpu, 20001, out);
        assert(out[BENCH_GPU_BUSY].reason == invalid_flags[i].reason);
        expect_value(out[BENCH_GPU_IFPC], 1);
        expect_value(out[BENCH_GPU_IFPC_PCT], 73);

        fields[GPU_DCVS] = kGpu[GPU_DCVS];
        fields[GPU_IFPC].type = invalid_flags[i].type;
        fields[GPU_IFPC].value = invalid_flags[i].value;
        benchSample(&state, fixture_read, NULL, NULL, &gpu, 20002, out);
        expect_value(out[BENCH_GPU_BUSY], 21);
        assert(out[BENCH_GPU_IFPC].reason == invalid_flags[i].reason);
        assert(out[BENCH_GPU_IFPC_PCT].reason == invalid_flags[i].reason);
    }

    expect_attempts(&state, 15);
    assert(strcmp(bench_reasons[BENCH_SAMPLER_DISABLED], "sampler_disabled") == 0);
    const BenchMetric percentages[] = {BENCH_GPU_BUSY, BENCH_GPU_IFPC_PCT};
    for (size_t i = 0; i < sizeof(percentages) / sizeof(percentages[0]); ++i) {
        const unsigned *count = state.count[percentages[i]];
        assert(count[BENCH_OK] == 7);
        assert(count[BENCH_SAMPLER_DISABLED] == 3);
        assert(count[BENCH_MISSING] == 1 && count[BENCH_TYPE] == 2 && count[BENCH_RANGE] == 2);
    }
    assert(state.count[BENCH_GPU_IFPC][BENCH_OK] == 10);
    assert(state.count[BENCH_GPU_IFPC][BENCH_SAMPLER_DISABLED] == 0);
}

static void test_gpu_counter_pairs(void) {
    FixtureField fields[sizeof(kGpu) / sizeof(kGpu[0])];
    memcpy(fields, kGpu, sizeof(kGpu));
    const FixtureTable gpu = FIXTURE_TABLE(fields);
    BenchTelemetry state = {0};
    BenchValue out[BENCH_METRIC_COUNT];
    const struct {
        FixtureType up_type;
        int64_t up;
        FixtureType stall_type;
        int64_t stalls;
        FixtureType fault_type;
        int64_t faults;
        BenchValue stall_delta;
        BenchValue fault_delta;
    } cases[] = {
        {FIXTURE_I32, 1, FIXTURE_I32, 10, FIXTURE_I32, 100, {0, BENCH_NO_BASELINE}, {0, BENCH_NO_BASELINE}},
        {FIXTURE_I32, 1, FIXTURE_I32, 15, FIXTURE_I32, 100, {5, BENCH_OK}, {0, BENCH_OK}},
        {FIXTURE_I32, 1, FIXTURE_MISSING, 0, FIXTURE_I32, 103, {0, BENCH_MISSING}, {3, BENCH_OK}},
        {FIXTURE_I32, 1, FIXTURE_I32, 30, FIXTURE_TEXT, 0, {0, BENCH_NO_BASELINE}, {0, BENCH_TYPE}},
        {FIXTURE_I32, 1, FIXTURE_I32, 34, FIXTURE_I32, 150, {4, BENCH_OK}, {0, BENCH_NO_BASELINE}},
        {FIXTURE_I32, 1, FIXTURE_I32, 2, FIXTURE_I32, 155, {0, BENCH_COUNTER_RESET}, {5, BENCH_OK}},
        {FIXTURE_I32, 1, FIXTURE_I32, 7, FIXTURE_I32, 1, {5, BENCH_OK}, {0, BENCH_COUNTER_RESET}},
        {FIXTURE_I32, 0, FIXTURE_I32, 10, FIXTURE_I32, 3, {0, BENCH_GPU_DOWN}, {0, BENCH_GPU_DOWN}},
        {FIXTURE_I32, 1, FIXTURE_I32, 30, FIXTURE_I32, 5, {0, BENCH_NO_BASELINE}, {0, BENCH_NO_BASELINE}},
        {FIXTURE_I32, 1, FIXTURE_I32, 31, FIXTURE_I32, 7, {1, BENCH_OK}, {2, BENCH_OK}},
        {FIXTURE_BOOL, 1, FIXTURE_I32, 44, FIXTURE_I32, 12, {0, BENCH_TYPE}, {0, BENCH_TYPE}},
        {FIXTURE_I32, 1, FIXTURE_I32, 45, FIXTURE_I32, 13, {0, BENCH_NO_BASELINE}, {0, BENCH_NO_BASELINE}},
        {FIXTURE_I32, 1, FIXTURE_I32, -1, FIXTURE_I64, UINT64_C(4294967296), {0, BENCH_RANGE}, {0, BENCH_RANGE}},
        {FIXTURE_I32, 1, FIXTURE_I32, 50, FIXTURE_I32, 20, {0, BENCH_NO_BASELINE}, {0, BENCH_NO_BASELINE}},
    };
    /* Counter deltas are Up-gated and remain valid regardless of the reported GX state. */
    fields[GPU_GX].value = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        fields[GPU_UP].type = cases[i].up_type;
        fields[GPU_UP].value = cases[i].up;
        fields[GPU_STALLS].type = cases[i].stall_type;
        fields[GPU_STALLS].value = cases[i].stalls;
        fields[GPU_FAULTS].type = cases[i].fault_type;
        fields[GPU_FAULTS].value = cases[i].faults;
        benchSample(&state, fixture_read, NULL, NULL, &gpu, 20000 + (int64_t)i, out);
        assert(out[BENCH_GPU_STALLS].reason == cases[i].stall_delta.reason);
        assert(out[BENCH_GPU_FAULTS].reason == cases[i].fault_delta.reason);
        if (cases[i].stall_delta.reason == BENCH_OK)
            expect_value(out[BENCH_GPU_STALLS], cases[i].stall_delta.value);
        if (cases[i].fault_delta.reason == BENCH_OK)
            expect_value(out[BENCH_GPU_FAULTS], cases[i].fault_delta.value);
    }
    expect_attempts(&state, 14);
    assert(state.count[BENCH_GPU_STALLS][BENCH_OK] == 4);
    assert(state.count[BENCH_GPU_FAULTS][BENCH_OK] == 4);
    assert(state.count[BENCH_GPU_STALLS][BENCH_COUNTER_RESET] == 1);
    assert(state.count[BENCH_GPU_FAULTS][BENCH_COUNTER_RESET] == 1);
}

int main(void) {
    test_pipeline_decomposition();
    test_ring_wrap_and_fence_wrap();
    test_pack_temperature();
    test_power_freshness();
    test_power_observations();
    test_interleaved_apple_publication();
    test_apple_input_rejections();
    test_battery_json();
    test_gpu_state_and_frequency();
    test_gpu_sampler_enable();
    test_gpu_counter_pairs();
    puts("test_bench_host: OK (11 groups)");
    return 0;
}
