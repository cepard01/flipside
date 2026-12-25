/*
 * flip_ir85.c — Long cab IR (85 ms), hybrid partitioned
 * convolution. Original fixed-point implementation; design,
 * scaling and honest limits in flip_ir85.h / docs/ir85.md.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ir85.h"
#include <string.h>

/* Arena offsets (see FLIP_IR85_ARENA_BYTES). Spectra and FDL
 * are [partition][bin][re,im] int32; scratch is [256][re,im]
 * int32; head taps/history and prev/in blocks are int16;
 * the tail output block is int32 Q21. */
#define OFF_H       0u
#define OFF_FDL     (OFF_H + FLIP_IR85_SPECTRA_BYTES)
#define OFF_SCRATCH (OFF_FDL + FLIP_IR85_SPECTRA_BYTES)
#define OFF_HEAD_TAPS (OFF_SCRATCH + FLIP_IR85_FFT_SIZE * 2u * 4u)
#define OFF_HEAD_HIST (OFF_HEAD_TAPS + FLIP_IR85_HEAD_TAPS * 2u)
#define OFF_PREV    (OFF_HEAD_HIST + FLIP_IR85_HEAD_TAPS * 2u)
#define OFF_IN      (OFF_PREV + FLIP_IR85_PARTITION * 2u)
#define OFF_OUT     (OFF_IN + FLIP_IR85_PARTITION * 2u)

static int32_t *arena_i32(const flip_ir85_t *st, uint32_t off)
{
    return (int32_t *)(void *)(st->arena + off);
}
static int16_t *arena_i16(const flip_ir85_t *st, uint32_t off)
{
    return (int16_t *)(void *)(st->arena + off);
}

/* Twiddles exp(-2*pi*i*k/256), k = 0..127, Q15. Mathematical
 * constants of the DFT definition, tabulated so neither the
 * audio path nor load needs libm. */
static const int16_t twiddle[FLIP_IR85_FFT_SIZE / 2u][2] = {
    { 32767,      0},
    { 32757,   -804},
    { 32728,  -1608},
    { 32678,  -2410},
    { 32609,  -3212},
    { 32521,  -4011},
    { 32412,  -4808},
    { 32285,  -5602},
    { 32137,  -6393},
    { 31971,  -7179},
    { 31785,  -7962},
    { 31580,  -8739},
    { 31356,  -9512},
    { 31113, -10278},
    { 30852, -11039},
    { 30571, -11793},
    { 30273, -12539},
    { 29956, -13279},
    { 29621, -14010},
    { 29268, -14732},
    { 28898, -15446},
    { 28510, -16151},
    { 28105, -16846},
    { 27683, -17530},
    { 27245, -18204},
    { 26790, -18868},
    { 26319, -19519},
    { 25832, -20159},
    { 25329, -20787},
    { 24811, -21403},
    { 24279, -22005},
    { 23731, -22594},
    { 23170, -23170},
    { 22594, -23731},
    { 22005, -24279},
    { 21403, -24811},
    { 20787, -25329},
    { 20159, -25832},
    { 19519, -26319},
    { 18868, -26790},
    { 18204, -27245},
    { 17530, -27683},
    { 16846, -28105},
    { 16151, -28510},
    { 15446, -28898},
    { 14732, -29268},
    { 14010, -29621},
    { 13279, -29956},
    { 12539, -30273},
    { 11793, -30571},
    { 11039, -30852},
    { 10278, -31113},
    {  9512, -31356},
    {  8739, -31580},
    {  7962, -31785},
    {  7179, -31971},
    {  6393, -32137},
    {  5602, -32285},
    {  4808, -32412},
    {  4011, -32521},
    {  3212, -32609},
    {  2410, -32678},
    {  1608, -32728},
    {   804, -32757},
    {     0, -32767},
    {  -804, -32757},
    { -1608, -32728},
    { -2410, -32678},
    { -3212, -32609},
    { -4011, -32521},
    { -4808, -32412},
    { -5602, -32285},
    { -6393, -32137},
    { -7179, -31971},
    { -7962, -31785},
    { -8739, -31580},
    { -9512, -31356},
    {-10278, -31113},
    {-11039, -30852},
    {-11793, -30571},
    {-12539, -30273},
    {-13279, -29956},
    {-14010, -29621},
    {-14732, -29268},
    {-15446, -28898},
    {-16151, -28510},
    {-16846, -28105},
    {-17530, -27683},
    {-18204, -27245},
    {-18868, -26790},
    {-19519, -26319},
    {-20159, -25832},
    {-20787, -25329},
    {-21403, -24811},
    {-22005, -24279},
    {-22594, -23731},
    {-23170, -23170},
    {-23731, -22594},
    {-24279, -22005},
    {-24811, -21403},
    {-25329, -20787},
    {-25832, -20159},
    {-26319, -19519},
    {-26790, -18868},
    {-27245, -18204},
    {-27683, -17530},
    {-28105, -16846},
    {-28510, -16151},
    {-28898, -15446},
    {-29268, -14732},
    {-29621, -14010},
    {-29956, -13279},
    {-30273, -12539},
    {-30571, -11793},
    {-30852, -11039},
    {-31113, -10278},
    {-31356,  -9512},
    {-31580,  -8739},
    {-31785,  -7962},
    {-31971,  -7179},
    {-32137,  -6393},
    {-32285,  -5602},
    {-32412,  -4808},
    {-32521,  -4011},
    {-32609,  -3212},
    {-32678,  -2410},
    {-32728,  -1608},
    {-32757,   -804},
};

/* Iterative radix-2 DIT FFT, in place on 256 complex int32,
 * scaling >>1 per stage (total /256) so magnitudes never grow
 * past the largest input magnitude (butterfly (a +- W*b)/2).
 * Inverse conjugates the twiddles; with the same per-stage
 * scaling, ifft(fft(x)) = x/256, which the caller's shifts
 * account for (docs/ir85.md scaling table). */
static void fft256(int32_t *a, bool inverse)
{
    const uint32_t n = FLIP_IR85_FFT_SIZE;
    uint32_t j = 0;
    for (uint32_t i = 1; i < n; i++) {
        uint32_t bit = n >> 1;
        while (j & bit) { j ^= bit; bit >>= 1; }
        j |= bit;
        if (i < j) {
            int32_t tr = a[2u * i], ti = a[2u * i + 1u];
            a[2u * i] = a[2u * j]; a[2u * i + 1u] = a[2u * j + 1u];
            a[2u * j] = tr;        a[2u * j + 1u] = ti;
        }
    }
    for (uint32_t len = 2; len <= n; len <<= 1) {
        uint32_t half = len >> 1;
        uint32_t step = n / len;
        for (uint32_t i = 0; i < n; i += len) {
            for (uint32_t k = 0; k < half; k++) {
                int32_t wr = twiddle[k * step][0];
                int32_t wi = twiddle[k * step][1];
                if (inverse) wi = -wi;
                uint32_t u = 2u * (i + k);
                uint32_t v = 2u * (i + k + half);
                int32_t ur = a[u], ui = a[u + 1u];
                int64_t vr = a[v], vi = a[v + 1u];
                int32_t tr = (int32_t)((vr * wr - vi * wi) >> 15);
                int32_t ti = (int32_t)((vr * wi + vi * wr) >> 15);
                a[u]      = (ur + tr) >> 1;
                a[u + 1u] = (ui + ti) >> 1;
                a[v]      = (ur - tr) >> 1;
                a[v + 1u] = (ui - ti) >> 1;
            }
        }
    }
}

int flip_ir85_init(flip_ir85_t *st, uint8_t *arena, uint32_t cap)
{
    if (!st || !arena || cap < FLIP_IR85_ARENA_BYTES) return -1;
    if (((uintptr_t)(void *)arena & 3u) != 0u) return -1;
    memset(arena, 0, FLIP_IR85_ARENA_BYTES);
    memset(st, 0, sizeof(*st));
    st->arena = arena;
    return 0;
}

uint32_t flip_ir85_arena_bytes(void) { return FLIP_IR85_ARENA_BYTES; }
bool flip_ir85_active(const flip_ir85_t *st)
{
    return st && st->loaded;
}
uint16_t flip_ir85_taps(const flip_ir85_t *st)
{
    return st && st->loaded ? st->taps : 0;
}

void flip_ir85_clear(flip_ir85_t *st)
{
    if (!st) return;
    st->loaded = false;
    st->taps = 0;
    st->partitions = 0;
    st->head_len = 0;
    st->fdl_pos = 0;
    st->head_pos = 0;
    st->in_pos = 0;
    st->out_pos = 0;
}

/* Gain-staged tap value (same rule as flip_fx_load_ir):
 * scale down only, so sum|taps| <= 2.0 in Q15. */
static int32_t staged_tap(int16_t tap, int32_t sum_abs)
{
    int32_t v = tap;
    if (sum_abs > 65536) v = (v * 65536) / sum_abs;
    return v;
}

int flip_ir85_load(flip_ir85_t *st, const int16_t *taps, uint32_t len)
{
    if (!st || !st->arena || !taps || len == 0 ||
        len > FLIP_IR85_MAX_TAPS)
        return -1;
    int32_t sum_abs = 0; /* <= 3750*32768, fits int32 */
    for (uint32_t i = 0; i < len; i++)
        sum_abs += taps[i] < 0 ? -(int32_t)taps[i] : taps[i];
    if (sum_abs == 0) return -1; /* silent: old IR kept */

    /* Validation passed; only now touch the arena. */
    int32_t *scratch = arena_i32(st, OFF_SCRATCH);
    int32_t *spec = arena_i32(st, OFF_H);
    int16_t *head_taps = arena_i16(st, OFF_HEAD_TAPS);
    uint32_t head_len = len < FLIP_IR85_HEAD_TAPS
                            ? len : FLIP_IR85_HEAD_TAPS;
    for (uint32_t i = 0; i < FLIP_IR85_HEAD_TAPS; i++)
        head_taps[i] = i < head_len
            ? (int16_t)staged_tap(taps[i], sum_abs) : 0;

    uint32_t partitions = 0;
    if (len > FLIP_IR85_HEAD_TAPS)
        partitions = (len - FLIP_IR85_HEAD_TAPS +
                      FLIP_IR85_PARTITION - 1u) / FLIP_IR85_PARTITION;
    for (uint32_t k = 0; k < partitions; k++) {
        /* Tail partition k = taps[128 + k*128 .. +127],
         * zero-padded to the FFT size. Tap <<14 (Q15 -> Q29)
         * balances the input <<4 so the spectral accumulator
         * shift lands the output in Q15 (docs/ir85.md). */
        for (uint32_t i = 0; i < FLIP_IR85_FFT_SIZE; i++) {
            uint32_t idx = FLIP_IR85_HEAD_TAPS +
                           k * FLIP_IR85_PARTITION + i;
            int32_t v = 0;
            if (i < FLIP_IR85_PARTITION && idx < len)
                v = staged_tap(taps[idx], sum_abs) * 16384;
            scratch[2u * i] = v;
            scratch[2u * i + 1u] = 0;
        }
        fft256(scratch, false);
        memcpy(spec + k * FLIP_IR85_BINS * 2u, scratch,
               FLIP_IR85_BINS * 2u * sizeof(int32_t));
    }

    /* Clean convolution state: FDL, history, queues. */
    memset(arena_i32(st, OFF_FDL), 0, FLIP_IR85_SPECTRA_BYTES);
    memset(arena_i16(st, OFF_HEAD_HIST), 0,
           FLIP_IR85_HEAD_TAPS * sizeof(int16_t));
    memset(arena_i16(st, OFF_PREV), 0,
           FLIP_IR85_PARTITION * sizeof(int16_t));
    memset(arena_i16(st, OFF_IN), 0,
           FLIP_IR85_PARTITION * sizeof(int16_t));
    memset(arena_i32(st, OFF_OUT), 0,
           FLIP_IR85_PARTITION * sizeof(int32_t));
    st->taps = (uint16_t)len;
    st->partitions = (uint8_t)partitions;
    st->head_len = (uint8_t)head_len;
    st->fdl_pos = 0;
    st->head_pos = 0;
    st->in_pos = 0;
    st->out_pos = 0;
    st->loaded = true;
    return 0;
}

/* Compute the next tail output block from the just-completed
 * input block (overlap-save: segment = prev block + current
 * block, keep the last partition of the IFFT). The result is
 * emitted over the following block, which is exactly the
 * 128-sample delay the tail tap offset requires. */
static void tail_block(flip_ir85_t *st)
{
    int16_t *prev = arena_i16(st, OFF_PREV);
    int16_t *in = arena_i16(st, OFF_IN);
    int32_t *out = arena_i32(st, OFF_OUT);
    if (st->partitions == 0) {
        memset(out, 0, FLIP_IR85_PARTITION * sizeof(int32_t));
        memcpy(prev, in, FLIP_IR85_PARTITION * sizeof(int16_t));
        return;
    }
    int32_t *scratch = arena_i32(st, OFF_SCRATCH);
    int32_t *fdl = arena_i32(st, OFF_FDL);
    const int32_t *spec = arena_i32(st, OFF_H);
    for (uint32_t i = 0; i < FLIP_IR85_PARTITION; i++) {
        scratch[2u * i] = (int32_t)prev[i] * 16; /* Q14 -> Q18 */
        scratch[2u * i + 1u] = 0;
        scratch[2u * (i + FLIP_IR85_PARTITION)] =
            (int32_t)in[i] * 16;
        scratch[2u * (i + FLIP_IR85_PARTITION) + 1u] = 0;
    }
    memcpy(prev, in, FLIP_IR85_PARTITION * sizeof(int16_t));
    fft256(scratch, false);
    memcpy(fdl + (uint32_t)st->fdl_pos * FLIP_IR85_BINS * 2u,
           scratch, FLIP_IR85_BINS * 2u * sizeof(int32_t));

    /* FDL order, newest first, resolved once per block so the
     * inner loop needs no modulo. */
    uint8_t order[FLIP_IR85_MAX_PARTITIONS];
    for (uint32_t k = 0; k < st->partitions; k++) {
        int32_t idx = (int32_t)st->fdl_pos - (int32_t)k;
        if (idx < 0) idx += st->partitions;
        order[k] = (uint8_t)idx;
    }
    for (uint32_t bin = 0; bin < FLIP_IR85_BINS; bin++) {
        int64_t acc_r = 0, acc_i = 0;
        for (uint32_t k = 0; k < st->partitions; k++) {
            const int32_t *x = fdl +
                ((uint32_t)order[k] * FLIP_IR85_BINS + bin) * 2u;
            const int32_t *h = spec +
                (k * FLIP_IR85_BINS + bin) * 2u;
            acc_r += (int64_t)x[0] * h[0] - (int64_t)x[1] * h[1];
            acc_i += (int64_t)x[0] * h[1] + (int64_t)x[1] * h[0];
        }
        /* >>16: with input <<4 and taps <<14 this lands the
         * IFFT output in Q15 (scaling table in docs/ir85.md).
         * Worst-case |acc| <= 2.2e12 (sum|taps| <= 2, input
         * saturates at 2.0), so >>16 fits int32 with margin. */
        int32_t yr = (int32_t)(acc_r >> 16);
        int32_t yi = (int32_t)(acc_i >> 16);
        scratch[2u * bin] = yr;
        scratch[2u * bin + 1u] = yi;
        if (bin > 0 && bin < FLIP_IR85_FFT_SIZE / 2u) {
            uint32_t mirror = FLIP_IR85_FFT_SIZE - bin;
            scratch[2u * mirror] = yr;
            scratch[2u * mirror + 1u] = -yi;
        }
    }
    fft256(scratch, true);
    for (uint32_t i = 0; i < FLIP_IR85_PARTITION; i++)
        out[i] = scratch[2u * (i + FLIP_IR85_PARTITION)] * 64;
    st->fdl_pos = (uint8_t)(st->fdl_pos + 1u == st->partitions
                                ? 0 : st->fdl_pos + 1u);
}

int32_t flip_ir85_process(flip_ir85_t *st, int32_t x_q21)
{
    if (!st || !st->loaded) return 0;
    /* Q21 -> Q14 saturating at +-2.0, like the cab history. */
    int32_t xq = x_q21 >> 7;
    if (xq > 32767) xq = 32767;
    if (xq < -32768) xq = -32768;

    /* Head: direct convolution, zero latency. Taps Q15 x
     * history Q14, acc >>8 back to Q21. */
    int16_t *hist = arena_i16(st, OFF_HEAD_HIST);
    const int16_t *head_taps = arena_i16(st, OFF_HEAD_TAPS);
    hist[st->head_pos] = (int16_t)xq;
    int64_t acc = 0;
    for (uint32_t i = 0; i < st->head_len; i++) {
        uint32_t a = (uint32_t)st->head_pos + FLIP_IR85_HEAD_TAPS - i;
        if (a >= FLIP_IR85_HEAD_TAPS) a -= FLIP_IR85_HEAD_TAPS;
        acc += (int64_t)head_taps[i] * hist[a];
    }
    st->head_pos = (uint8_t)(st->head_pos + 1u == FLIP_IR85_HEAD_TAPS
                                 ? 0 : st->head_pos + 1u);
    int32_t y = (int32_t)(acc >> 8);

    /* Tail: emit the queued block sample, collect input, and
     * compute the next tail block when this block completes. */
    const int32_t *out = arena_i32(st, OFF_OUT);
    y += out[st->out_pos];
    st->out_pos++;
    arena_i16(st, OFF_IN)[st->in_pos] = (int16_t)xq;
    st->in_pos++;
    if (st->in_pos == FLIP_IR85_PARTITION) {
        tail_block(st);
        st->in_pos = 0;
        st->out_pos = 0;
    }
    /* |y| <= sum|taps| * 2.0 <= 4.0 by gain staging; clamp to
     * a wide bound anyway so a corrupt arena cannot wrap. */
    if (y > (4 << 21)) y = 4 << 21;
    if (y < -(4 << 21)) y = -(4 << 21);
    return y;
}
