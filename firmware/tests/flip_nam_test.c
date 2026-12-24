/*
 * flip_nam_test.c — NAM A2-Lite dedicated mode tests.
 *
 * The float reference below is an independent implementation of
 * the public A2-Lite topology (stream-order weights, causal
 * cross-correlation) written for this test; the fixed-point
 * firmware must track it on a generated model whose binary is
 * built here from the format spec (flip_nam.h), so transpose,
 * tap order, group exponents and scaling are all cross-checked.
 * Also: binary validation rejects, arena/looper claim semantics,
 * synthetic model level, determinism.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_nam.h"
#include "flip_tools.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NAM_PI 3.141592653589793
static int failures;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); \
        failures++; \
    } \
} while (0)

static const int kernel_[23] = {
    6,6,6,6,6,6,6, 6,6,6,6,6,6,6, 15,15, 6,6,6,6,6,6,6
};
static const int dilation_[23] = {
    1,3,7,17,41,101,239, 1,3,7,17,41,101,239, 1,13,
    1,3,7,17,41,101,239
};
static int layer_off(int layer)
{
    int off = 3;
    for (int i = 0; i < layer; i++) off += 9 * kernel_[i] + 18;
    return off;
}

/* Deterministic generated model (float stream weights). */
static double weights[FLIP_NAM_WEIGHTS];
static uint32_t rng_state = 0xC0FFEEu;
static double frand(double amp)
{
    rng_state = rng_state * 1664525u + 1013904223u;
    return ((double)(rng_state >> 8) / 16777216.0 - 0.5) * 2.0 * amp;
}
static void gen_weights(void)
{
    memset(weights, 0, sizeof(weights));
    weights[0] = 0.7; weights[1] = 0.4; weights[2] = -0.2;
    for (int layer = 0; layer < 23; layer++) {
        int base = layer_off(layer), k = kernel_[layer];
        for (int i = 0; i < 9 * k; i++)
            weights[base + i] = frand(0.15);
        for (int c = 0; c < 3; c++) {
            weights[base + 9 * k + c] = frand(0.02);     /* bias */
            weights[base + 9 * k + 3 + c] = frand(0.12); /* mixin */
        }
        for (int oc = 0; oc < 3; oc++)
            for (int ic = 0; ic < 3; ic++)
                weights[base + 9 * k + 6 + oc * 3 + ic] =
                    oc == ic ? 0.18 + frand(0.04) : frand(0.06);
    }
    for (int ic = 0; ic < 3; ic++)
        for (int tap = 0; tap < 16; tap++)
            weights[1821 + ic * 16 + tap] =
                frand(0.05) * (16 - tap) / 16.0;
    weights[1821 + 48] = 0.01;  /* head bias */
    weights[1821 + 49] = 1.3;   /* head_scale */
}

/* Build an FNM1 binary from the spec (test-side quantizer). */
static uint8_t binary[FLIP_NAM_BINARY_SIZE];
static void put16(uint8_t *p, uint16_t v)
{ p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{ for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static int group_qmax(int group)
{
    return (group == 1 + 14 * 3 || group == 1 + 15 * 3)
               ? 2047 : 4095;
}
static void build_binary(void)
{
    memset(binary, 0, sizeof(binary));
    memcpy(binary, "FNM1", 4);
    binary[4] = 1;
    put32(binary + 6, 48000u);
    put16(binary + 10, FLIP_NAM_WEIGHTS);
    put16(binary + 12, 100u);
    put16(binary + 14, 100u);
    memcpy(binary + 16, "GENERATED TEST", 15);
    int16_t q[FLIP_NAM_WEIGHTS];
    memset(q, 0, sizeof(q));
    /* Groups in order, mirroring the documented layout. */
    struct { int start, count; } groups[FLIP_NAM_GROUPS];
    groups[0].start = 0; groups[0].count = 3;
    for (int layer = 0; layer < 23; layer++) {
        int base = layer_off(layer), k = kernel_[layer];
        groups[1 + layer * 3].start = base;
        groups[1 + layer * 3].count = 9 * k;
        groups[2 + layer * 3].start = base + 9 * k + 3;
        groups[2 + layer * 3].count = 3;
        groups[3 + layer * 3].start = base + 9 * k + 6;
        groups[3 + layer * 3].count = 9;
    }
    groups[70].start = 1821; groups[70].count = 48;
    groups[71].start = 1821 + 49; groups[71].count = 1;
    bool in_group[FLIP_NAM_WEIGHTS];
    memset(in_group, 0, sizeof(in_group));
    for (int g = 0; g < FLIP_NAM_GROUPS; g++) {
        double peak = 0;
        for (int i = 0; i < groups[g].count; i++) {
            double a = fabs(weights[groups[g].start + i]);
            if (a > peak) peak = a;
            in_group[groups[g].start + i] = true;
        }
        int e = 0;
        if (peak > 0) {
            e = (int)ceil(log2(peak * 2048.0 / group_qmax(g)));
            if (e < -8) e = -8;
            if (e > 8) e = 8;
        }
        binary[40 + g] = (uint8_t)(int8_t)e;
        double scale = 2048.0 / pow(2.0, e);
        for (int i = 0; i < groups[g].count; i++) {
            long v = lround(weights[groups[g].start + i] * scale);
            if (v > group_qmax(g)) v = group_qmax(g);
            if (v < -group_qmax(g)) v = -group_qmax(g);
            q[groups[g].start + i] = (int16_t)v;
        }
    }
    for (int i = 0; i < FLIP_NAM_WEIGHTS; i++) {
        if (in_group[i]) continue;
        long v = lround(weights[i] * 2048.0); /* bias Q11 */
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        q[i] = (int16_t)v;
    }
    for (int i = 0; i < FLIP_NAM_WEIGHTS; i++)
        put16(binary + FLIP_NAM_BINARY_HEADER + 2u * (uint32_t)i,
              (uint16_t)q[i]);
    /* CRC over header[0..132) + weights, via the firmware CRC on
     * a joined copy (the join itself is part of the spec). */
    static uint8_t joined[132 + 2 * FLIP_NAM_WEIGHTS];
    memcpy(joined, binary, 132);
    memcpy(joined + 132, binary + FLIP_NAM_BINARY_HEADER,
           2 * FLIP_NAM_WEIGHTS);
    put32(binary + 132,
          flip_nam_crc32(joined, sizeof(joined)));
}

/* Float reference: causal cross-correlation, stream order. */
static double ref_hist[23][1200][3];
static int ref_widx[23];
static double ref_head[16][3];
static int ref_hp;
static void ref_reset(void)
{
    memset(ref_hist, 0, sizeof(ref_hist));
    memset(ref_widx, 0, sizeof(ref_widx));
    memset(ref_head, 0, sizeof(ref_head));
    ref_hp = 0;
}
static double ref_sample(double in)
{
    double x[3], head_sum[3] = { 0, 0, 0 };
    for (int c = 0; c < 3; c++) x[c] = in * weights[c];
    for (int layer = 0; layer < 23; layer++) {
        int base = layer_off(layer), k = kernel_[layer];
        int d = dilation_[layer];
        int len = (k - 1) * d + 1;
        int wi = ref_widx[layer];
        for (int c = 0; c < 3; c++) ref_hist[layer][wi][c] = x[c];
        double a[3];
        for (int oc = 0; oc < 3; oc++) {
            double s = weights[base + 9 * k + oc];
            for (int ic = 0; ic < 3; ic++)
                for (int tap = 0; tap < k; tap++) {
                    int back = (k - 1 - tap) * d;
                    int idx = ((wi - back) % len + len) % len;
                    s += ref_hist[layer][idx][ic] *
                         weights[base + (oc * 3 + ic) * k + tap];
                }
            s += in * weights[base + 9 * k + 3 + oc];
            a[oc] = s >= 0 ? s : s * 0.01;
            head_sum[oc] += a[oc];
        }
        ref_widx[layer] = (wi + 1) % len;
        double nx[3];
        for (int oc = 0; oc < 3; oc++) {
            double s = x[oc] + weights[base + 9 * k + 15 + oc];
            for (int ic = 0; ic < 3; ic++)
                s += a[ic] *
                     weights[base + 9 * k + 6 + oc * 3 + ic];
            nx[oc] = s;
        }
        x[0] = nx[0]; x[1] = nx[1]; x[2] = nx[2];
    }
    for (int c = 0; c < 3; c++) ref_head[ref_hp][c] = head_sum[c];
    double y = weights[1821 + 48];
    for (int ic = 0; ic < 3; ic++)
        for (int tap = 0; tap < 16; tap++) {
            int idx = ((ref_hp - (15 - tap)) % 16 + 16) % 16;
            y += ref_head[idx][ic] * weights[1821 + ic * 16 + tap];
        }
    ref_hp = (ref_hp + 1) & 15;
    return y * weights[1821 + 49];
}

int main(void)
{
    flip_tools_init();
    flip_nam_init();
    CHECK(flip_nam_macs_per_sample() == 1731u, "1731 MAC/sample");
    CHECK(flip_nam_arena_bytes() > 37000u &&
          flip_nam_arena_bytes() < 40000u, "arena ~38 KiB");
    CHECK(!flip_nam_status()->loaded, "no model at init");
    CHECK(flip_nam_set_dedicated(true) != 0,
          "enable without model fails");

    /* Passthrough while dedicated is off. */
    {
        int16_t in = 1234, ol = 0, orr = 0;
        flip_nam_process(&in, &in, &ol, &orr, 1);
        CHECK(ol == 1234 && orr == 1234, "passthrough when off");
    }

    gen_weights();
    build_binary();
    CHECK(flip_nam_validate_binary(binary, sizeof(binary)) == 0,
          "generated binary validates");
    {
        static uint8_t bad[FLIP_NAM_BINARY_SIZE];
        memcpy(bad, binary, sizeof(bad));
        bad[200] ^= 0xFF;
        CHECK(flip_nam_validate_binary(bad, sizeof(bad)) != 0,
              "corrupt binary rejected (CRC)");
        memcpy(bad, binary, sizeof(bad));
        bad[0] = 'X';
        CHECK(flip_nam_validate_binary(bad, sizeof(bad)) != 0,
              "bad magic rejected");
        CHECK(flip_nam_validate_binary(binary, 100) != 0,
              "short binary rejected");
        /* Hostile q beyond the overflow-proof bound, CRC fixed
         * up so only the q check can catch it. */
        memcpy(bad, binary, sizeof(bad));
        put16(bad + FLIP_NAM_BINARY_HEADER, 30000u);
        static uint8_t joined[132 + 2 * FLIP_NAM_WEIGHTS];
        memcpy(joined, bad, 132);
        memcpy(joined + 132, bad + FLIP_NAM_BINARY_HEADER,
               2 * FLIP_NAM_WEIGHTS);
        put32(bad + 132, flip_nam_crc32(joined, sizeof(joined)));
        CHECK(flip_nam_validate_binary(bad, sizeof(bad)) != 0,
              "oversize q rejected");
    }

    /* Staged upload path (editor chunks), then enable. */
    flip_nam_stage_begin();
    for (uint32_t off = 0; off < sizeof(binary); off += 200) {
        uint32_t n = (uint32_t)sizeof(binary) - off > 200
                         ? 200 : (uint32_t)sizeof(binary) - off;
        CHECK(flip_nam_stage_write(off, binary + off, n) == 0,
              "stage write");
    }
    uint32_t staged = 0;
    const uint8_t *bin = flip_nam_stage_data(&staged);
    CHECK(bin && staged == sizeof(binary), "staged length");
    CHECK(flip_nam_load_binary(bin, staged) == 0, "load staged");
    flip_nam_stage_end();
    CHECK(flip_nam_status()->loaded, "model loaded");
    CHECK(strcmp(flip_nam_status()->name, "GENERATED TEST") == 0,
          "model name");
    CHECK(!flip_looper_arena_claimed(),
          "arena released after staging");

    /* Looper claim semantics: a loop exists, NAM takes arena. */
    flip_looper_transport(); /* REC */
    {
        int16_t buf[64];
        for (int i = 0; i < 64; i++) buf[i] = 1000;
        for (int r = 0; r < 200; r++)
            flip_looper_audio(buf, buf, 64);
    }
    flip_looper_transport(); /* PLAY */
    CHECK(flip_looper_length_ms() > 0, "loop recorded");
    CHECK(flip_nam_set_dedicated(true) == 0, "enable dedicated");
    CHECK(flip_looper_arena_claimed(), "arena claimed");
    CHECK(flip_looper_length_ms() == 0, "loop cleared by claim");
    flip_looper_transport();
    CHECK(flip_looper_state() == FLIP_LOOP_STOP,
          "looper transport no-op while claimed");

    /* Fixed-point vs float reference. */
    ref_reset();
    double sxy = 0, sxx = 0, syy = 0, max_err = 0;
    int n = 44118, warm = 8000;
    uint32_t s = 999;
    for (int i = 0; i < n; i++) {
        s = s * 1664525u + 1013904223u;
        double noise = ((double)(s >> 8) / 16777216.0 - 0.5) * 0.3;
        double in_f = 0.35 * sin(2 * NAM_PI * 110.0 * i / 44118.0) *
                          exp(-i / 30000.0) + noise;
        int16_t in = (int16_t)(in_f * 32767.0);
        int16_t ol, orr;
        flip_nam_process(&in, &in, &ol, &orr, 1);
        double want = ref_sample(in / 32768.0);
        if (i >= warm) {
            double got = ol / 32768.0;
            sxy += got * want; sxx += got * got; syy += want * want;
            double err = fabs(got - want);
            if (err > max_err) max_err = err;
        }
    }
    double corr = sxy / sqrt(sxx * syy);
    double rms_ratio = sqrt(sxx / syy);
    printf("nam vs float ref: corr %.5f rms ratio %.4f "
           "max err %.4f FS\n", corr, rms_ratio, max_err);
    CHECK(corr > 0.99, "fixed-point tracks float reference");
    CHECK(rms_ratio > 0.92 && rms_ratio < 1.08, "RMS ratio");
    CHECK(max_err < 0.05, "max error bounded");
    CHECK(flip_nam_status()->samples == (uint32_t)n,
          "sample counter");

    /* Determinism: re-enable zeroes history, same output. */
    {
        int16_t first[256], second[256];
        for (int run = 0; run < 2; run++) {
            (void)flip_nam_set_dedicated(false);
            CHECK(flip_nam_set_dedicated(true) == 0, "re-enable");
            for (int i = 0; i < 256; i++) {
                int16_t in = (int16_t)(8000 *
                    sin(2 * NAM_PI * 220.0 * i / 44118.0));
                int16_t ol, orr;
                flip_nam_process(&in, &in, &ol, &orr, 1);
                (run ? second : first)[i] = ol;
            }
        }
        CHECK(memcmp(first, second, sizeof(first)) == 0,
              "deterministic across re-enable");
    }

    /* Gains clamp; clear drops the model. */
    flip_nam_set_gains(1, 9999);
    CHECK(flip_nam_status()->input_gain_pct == 10 &&
          flip_nam_status()->output_gain_pct == 400,
          "gain clamps");
    flip_nam_clear();
    CHECK(!flip_nam_status()->loaded && !flip_nam_dedicated(),
          "clear drops model + dedicated");
    CHECK(!flip_looper_arena_claimed(), "arena released on clear");

    /* Synthetic built-in: audible, no clipping, silent tail. */
    CHECK(flip_nam_load_synthetic() == 0, "synthetic loads");
    CHECK(flip_nam_status()->synthetic, "synthetic flag");
    CHECK(flip_nam_set_dedicated(true) == 0, "synthetic on");
    {
        double sum = 0;
        int peak = 0, clip = 0, m = 44118;
        for (int i = 0; i < m; i++) {
            int16_t in = (int16_t)(12000 *
                sin(2 * NAM_PI * 110.0 * i / 44118.0) *
                exp(-i / 30000.0));
            int16_t ol, orr;
            flip_nam_process(&in, &in, &ol, &orr, 1);
            if (i > 8000) {
                sum += (double)ol * ol;
                if (abs(ol) > peak) peak = abs(ol);
                if (abs(ol) >= 32767) clip++;
            }
        }
        double rms = sqrt(sum / (m - 8000));
        printf("synthetic: rms %.0f peak %d clip %d\n",
               rms, peak, clip);
        CHECK(rms > 1000 && rms < 12000, "synthetic level sane");
        CHECK(clip == 0, "synthetic does not clip");
        int16_t z = 0, ol = 1, orr = 1;
        for (int i = 0; i < 30000; i++)
            flip_nam_process(&z, &z, &ol, &orr, 1);
        CHECK(abs(ol) < 64, "synthetic tail decays to silence");
    }
    (void)flip_nam_set_dedicated(false);

    /* In-chain lite: mutually exclusive with dedicated,
     * claims the arena (looper out), processes audio. */
    CHECK(flip_nam_set_inchain(true) == 0, "inchain on");
    CHECK(flip_nam_inchain() && !flip_nam_dedicated(),
          "inchain excludes dedicated");
    CHECK(flip_looper_arena_claimed(), "inchain claims arena");
    {
        double sum = 0;
        for (int i = 0; i < 22050; i++) {
            int16_t in = (int16_t)(10000 *
                sin(2 * NAM_PI * 220.0 * i / 44118.0));
            int16_t ol, orr;
            flip_nam_process(&in, &in, &ol, &orr, 1);
            if (i > 8000) sum += (double)ol * ol;
        }
        CHECK(sqrt(sum / 14050) > 500, "inchain renders");
    }
    CHECK(flip_nam_set_dedicated(true) == 0,
          "dedicated takes over from inchain");
    CHECK(flip_nam_dedicated() && !flip_nam_inchain(),
          "dedicated excludes inchain");
    (void)flip_nam_set_dedicated(false);
    CHECK(!flip_looper_arena_claimed(),
          "arena released after inchain/dedicated off");

    printf(failures ? "NAM FAIL (%d)\n" : "NAM PASS\n", failures);
    return failures ? 1 : 0;
}
