/*
 * flip_ir85_test.c — Long IR (85 ms) verification (host).
 * RAM accounting vs the looper arena, impulse alignment across
 * the head/tail boundary (zero added latency), accuracy vs a
 * float direct-convolution reference at full 3750 taps,
 * gain staging / DC worst case, reject-keeps-old semantics,
 * and a host CPU benchmark (chip cycles stay an estimate in
 * docs/ir85.md — no cross toolchain / hardware proof here).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ir85.h"
#include "flip_tools.h" /* FLIP_LOOP_MAX_SAMPLES: arena size */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <time.h>

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

static uint8_t arena[FLIP_IR85_ARENA_BYTES + 64];
static flip_ir85_t st;

/* Deterministic LCG noise in [-1, 1). */
static uint32_t rng_state;
static double noise(void)
{
    rng_state = rng_state * 1664525u + 1013904223u;
    return (double)(rng_state >> 8) / 8388608.0 - 1.0;
}

/* Decaying, smoothed noise IR, sum|taps| normalized to 1.5:
 * a harsh cab-like tail (peak tap tiny, energy spread over
 * the full 85 ms), so accuracy numbers are pessimistic. */
static int16_t make_ir(int16_t *taps, uint32_t len, uint32_t seed)
{
    static double h[FLIP_IR85_MAX_TAPS];
    rng_state = seed;
    for (uint32_t i = 0; i < len; i++)
        h[i] = noise() * exp(-(double)i / 700.0);
    for (int pass = 0; pass < 3; pass++) {
        double prev = h[0];
        for (uint32_t i = 1; i + 1 < len; i++) {
            double cur = h[i];
            h[i] = (prev + 2.0 * cur + h[i + 1]) / 4.0;
            prev = cur;
        }
    }
    double sum = 0;
    for (uint32_t i = 0; i < len; i++) sum += fabs(h[i]);
    for (uint32_t i = 0; i < len; i++) {
        double v = h[i] / sum * 1.5 * 32768.0;
        if (v > 32767.0) v = 32767.0;
        if (v < -32768.0) v = -32768.0;
        taps[i] = (int16_t)lrint(v);
    }
    return 0;
}

/* Render input through the module and a double direct
 * reference (same Q14-quantized input, same taps); report
 * SNR / error floor over the settled region. */
static void accuracy(uint32_t len, double xamp, double min_snr,
                     const char *label)
{
    static int16_t taps[FLIP_IR85_MAX_TAPS];
    static double xq[32768];
    static double ref[32768];
    const uint32_t m = 32768;
    make_ir(taps, len, 7u);
    if (flip_ir85_load(&st, taps, len) != 0) {
        CHECK(0, "accuracy load");
        return;
    }
    rng_state = 99u;
    for (uint32_t i = 0; i < m; i++) {
        double v = xamp * (0.4 * sin(2.0 * 3.141592653589793 *
                                     220.0 * (double)i / 44118.0) +
                           0.2 * noise());
        int32_t q14 = (int32_t)lrint(v * 16384.0);
        if (q14 > 32767) q14 = 32767;
        if (q14 < -32768) q14 = -32768;
        xq[i] = (double)q14 / 16384.0;
    }
    for (uint32_t n = 0; n < m; n++) {
        double acc = 0;
        uint32_t kmax = len < n + 1 ? len : n + 1;
        for (uint32_t k = 0; k < kmax; k++)
            acc += (double)taps[k] / 32768.0 * xq[n - k];
        ref[n] = acc;
    }
    double sig2 = 0, err2 = 0, maxerr = 0;
    uint32_t count = 0;
    for (uint32_t n = 0; n < m; n++) {
        int32_t y = flip_ir85_process(
            &st, (int32_t)lrint(xq[n] * 2097152.0));
        if (n >= 8000) {
            double out = (double)y / 2097152.0;
            double err = out - ref[n];
            sig2 += ref[n] * ref[n];
            err2 += err * err;
            if (fabs(err) > maxerr) maxerr = fabs(err);
            count++;
        }
    }
    double sig = sqrt(sig2 / count), err = sqrt(err2 / count);
    printf("  %s: len=%u refRMS=%.5f errRMS=%.2e (%.1f dBFS) "
           "SNR=%.1f dB maxerr=%.2e\n",
           label, len, sig, err, 20.0 * log10(err),
           20.0 * log10(sig / err), maxerr);
    CHECK(err < 1.0e-4, "error floor below -80 dBFS");
    /* Relative SNR falls at low level because the error
     * floor is fixed (~-96 dBFS, 16-bit class); the floor
     * check above is the level-independent gate. */
    CHECK(sig / err > min_snr, "SNR vs direct above floor");
}

/* Single-tap IR: output peak must land exactly tap_pos
 * samples after the impulse (zero added latency), on both
 * sides of the head/tail boundary and at the last tap. */
static void impulse_at(uint32_t tap_pos)
{
    static int16_t taps[FLIP_IR85_MAX_TAPS];
    memset(taps, 0, sizeof(taps));
    taps[tap_pos] = 16384; /* 0.5 */
    char msg[96];
    snprintf(msg, sizeof(msg), "impulse load tap %u", tap_pos);
    CHECK(flip_ir85_load(&st, taps, tap_pos + 1) == 0, msg);
    const uint32_t at = 10; /* impulse offset, crosses blocks */
    uint32_t peak_at = 0;
    int32_t peak = 0;
    for (uint32_t n = 0; n < at + tap_pos + 512; n++) {
        int32_t y = flip_ir85_process(
            &st, n == at ? (1 << 21) : 0);
        int32_t mag = y < 0 ? -y : y;
        if (mag > peak) { peak = mag; peak_at = n; }
    }
    printf("  tap %u: peak at +%u samples, amp %.4f\n",
           tap_pos, peak_at - at, (double)peak / 2097152.0);
    snprintf(msg, sizeof(msg),
             "tap %u delay exact (zero added latency)", tap_pos);
    CHECK(peak_at - at == tap_pos, msg);
    snprintf(msg, sizeof(msg), "tap %u amplitude ~0.5", tap_pos);
    CHECK(peak > (1 << 20) * 9 / 10 && peak < (1 << 20) * 11 / 10,
          msg);
}

int main(void)
{
    printf("flip_ir85_test\n");
    printf("  arena=%u B, looper arena=%u B, struct=%zu B, "
           "partitions=%u, muls/sample=%u, tail muls/block=%u\n",
           FLIP_IR85_ARENA_BYTES, FLIP_LOOP_MAX_SAMPLES,
           sizeof(flip_ir85_t), FLIP_IR85_MAX_PARTITIONS,
           FLIP_IR85_MULS_PER_SAMPLE,
           FLIP_IR85_TAIL_MULS_PER_BLOCK);
    printf("  max taps %u = %.2f ms at %u Hz\n",
           FLIP_IR85_MAX_TAPS,
           (double)FLIP_IR85_MAX_TAPS * 1000.0 / FLIP_IR85_SAMPLE_RATE,
           FLIP_IR85_SAMPLE_RATE);
    CHECK(FLIP_IR85_ARENA_BYTES == 63440u, "arena bytes pinned");
    CHECK(FLIP_IR85_ARENA_BYTES <= FLIP_LOOP_MAX_SAMPLES,
          "fits the looper arena (mutually exclusive claim)");
    CHECK(sizeof(flip_ir85_t) <= 32, "control struct tiny, no POOL");
    CHECK(FLIP_IR85_MAX_PARTITIONS == 29u, "29 tail partitions");
    CHECK(FLIP_IR85_MULS_PER_SAMPLE == 277u,
          "277 mul/sample worst case (vs 3750 direct mono)");
    CHECK(FLIP_IR85_LATENCY_SAMPLES == 0u, "zero added latency");

    /* Init validation + canary past the arena. */
    memset(arena, 0xA5, sizeof(arena));
    CHECK(flip_ir85_init(&st, NULL, FLIP_IR85_ARENA_BYTES) == -1,
          "init rejects NULL arena");
    CHECK(flip_ir85_init(&st, arena, FLIP_IR85_ARENA_BYTES - 1) == -1,
          "init rejects small arena");
    CHECK(flip_ir85_init(&st, arena + 1, FLIP_IR85_ARENA_BYTES) == -1,
          "init rejects misaligned arena");
    CHECK(flip_ir85_init(&st, arena, FLIP_IR85_ARENA_BYTES) == 0,
          "init ok");
    CHECK(!flip_ir85_active(&st) && flip_ir85_taps(&st) == 0,
          "inactive before load");
    CHECK(flip_ir85_process(&st, 1 << 21) == 0,
          "no IR loaded -> silence (caller fallback)");

    /* Load validation. */
    static int16_t taps[FLIP_IR85_MAX_TAPS + 1];
    memset(taps, 0, sizeof(taps));
    CHECK(flip_ir85_load(&st, taps, 256) == -1,
          "silent IR rejected");
    CHECK(flip_ir85_load(&st, taps, 0) == -1, "zero length rejected");
    taps[0] = 16384;
    CHECK(flip_ir85_load(&st, taps, FLIP_IR85_MAX_TAPS + 1) == -1,
          "over-length rejected");
    CHECK(flip_ir85_load(&st, NULL, 128) == -1, "NULL taps rejected");
    CHECK(!flip_ir85_active(&st), "rejects left state inactive");

    impulse_at(0);
    impulse_at(1);
    impulse_at(127);  /* last head tap */
    impulse_at(128);  /* first tail tap */
    impulse_at(200);
    impulse_at(3749); /* last tap of 85 ms */

    /* Reject keeps the previous IR. */
    memset(taps, 0, sizeof(taps));
    CHECK(flip_ir85_load(&st, taps, 512) == -1,
          "silent reload rejected");
    CHECK(flip_ir85_active(&st) && flip_ir85_taps(&st) == 3750,
          "previous IR kept after reject");

    accuracy(3750, 1.0, 300.0, "full 85 ms, hot input");
    accuracy(3750, 0.1, 30.0, "full 85 ms, quiet input");
    accuracy(1024, 1.0, 300.0, "1024 taps");
    accuracy(256, 1.0, 300.0, "256 taps (head+1 partition)");
    accuracy(128, 1.0, 300.0, "128 taps (pure head)");

    /* Silence in -> silence out, full length. */
    make_ir(taps, 3750, 3u);
    CHECK(flip_ir85_load(&st, taps, 3750) == 0, "reload full IR");
    int32_t peak = 0;
    for (uint32_t n = 0; n < 8192; n++) {
        int32_t y = flip_ir85_process(&st, 0);
        if (y > peak) peak = y;
        if (-y > peak) peak = -y;
    }
    CHECK(peak == 0, "silence in -> exact silence out");

    /* DC worst case: every tap same sign, input at the 2.0
     * saturation bound. Output must stay bounded and settle
     * at sum(taps)*x (no overflow wrap in FFT/spectral acc). */
    for (uint32_t i = 0; i < 3750; i++) taps[i] = 17;
    CHECK(flip_ir85_load(&st, taps, 3750) == 0, "DC IR load");
    int32_t y = 0;
    int bounded = 1;
    for (uint32_t n = 0; n < 16384; n++) {
        y = flip_ir85_process(&st, 2 << 21);
        if (y > (4 << 21) || y < -(4 << 21)) bounded = 0;
    }
    double expect = 2.0 * (3750.0 * 17.0 / 32768.0);
    printf("  DC settle %.4f, expected %.4f\n",
           (double)y / 2097152.0, expect);
    CHECK(bounded, "DC worst case bounded at 4.0");
    CHECK(fabs((double)y / 2097152.0 - expect) < 0.02 * expect,
          "DC settle matches sum(taps)*x within 2%");

    /* Gain staging: absurdly hot IR is scaled to sum|taps|=2,
     * so DC unity settles near 2.0, not at 3750. */
    for (uint32_t i = 0; i < 3750; i++) taps[i] = 32767;
    CHECK(flip_ir85_load(&st, taps, 3750) == 0, "hot IR load");
    for (uint32_t n = 0; n < 16384; n++)
        y = flip_ir85_process(&st, 1 << 21);
    /* Staged tap truncates to 17 (same integer rule as
     * flip_fx_load_ir), so sum|taps| = 3750*17/32768 = 1.945,
     * just under the 2.0 cap. */
    printf("  hot IR DC settle %.4f, expected ~1.945 (cap 2.0)\n",
           (double)y / 2097152.0);
    CHECK(fabs((double)y / 2097152.0 - 1.945) < 0.02,
          "gain staging caps sum|taps| at 2.0");

    /* Clear + reload replaces. */
    flip_ir85_clear(&st);
    CHECK(!flip_ir85_active(&st), "clear deactivates");
    CHECK(flip_ir85_process(&st, 1 << 21) == 0,
          "cleared -> silence");
    impulse_at(300);

    /* Canary: nothing written past the arena. */
    int canary_ok = 1;
    for (uint32_t i = FLIP_IR85_ARENA_BYTES; i < sizeof(arena); i++)
        if (arena[i] != 0xA5) canary_ok = 0;
    CHECK(canary_ok, "arena canary intact (no overrun)");

    /* Host CPU benchmark, full-length IR: average cost and
     * the block-boundary spike. Host numbers only; chip
     * cycles are estimated in docs/ir85.md. */
    make_ir(taps, 3750, 11u);
    CHECK(flip_ir85_load(&st, taps, 3750) == 0, "bench load");
    const uint32_t bench_n = 441180; /* 10 s */
    static int32_t bench_in[8192];
    rng_state = 5u;
    for (uint32_t n = 0; n < 8192; n++)
        bench_in[n] = (int32_t)(noise() * 1048576.0);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int64_t sink = 0;
    for (uint32_t n = 0; n < bench_n; n++)
        sink += flip_ir85_process(&st, bench_in[n & 8191u]);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double sec = (double)(t1.tv_sec - t0.tv_sec) +
                 (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    printf("  bench: %.1f ns/sample host (%.1fx realtime at "
           "44.118 kHz), sink=%lld\n",
           sec * 1e9 / bench_n,
           (double)bench_n / 44118.0 / sec, (long long)sink);
    CHECK(sec * 1e9 / bench_n < 5000.0,
          "host cost sane (<5 us/sample, loose bound)");

    printf(failures ? "FAILURES: %d\n" : "ALL PASS\n", failures);
    return failures ? 1 : 0;
}
