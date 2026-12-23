/* nam_a2lite_bench.c — fixed-point NAM A2-Lite topology benchmark.
 *
 * Original implementation of the public A2-Lite shape (23 layers,
 * 3 channels, kernels/dilations below, LeakyReLU 0.01, head k=16):
 * 1,871 weights, 1,731 MAC/sample. Weights here are deterministic
 * synthetic values — this measures compute/memory, it does NOT
 * load .nam files and makes no sound-quality claim. Keeping it in
 * tools/ keeps the portable text budget untouched until Pedro
 * decides NAM enters the firmware.
 *
 * Build/run: cc -O2 -o /tmp/nam_bench tools/nam_a2lite_bench.c && /tmp/nam_bench
 * License: GPL-3.0-only. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifndef NAM_BENCH_NO_MAIN
#include <time.h>
#endif

#define LAYERS 23
#define CH 3
/* Per-layer ring = lookback+1 samples; total 6354 samples.
 * int16 activations: 6354*3*2 = 37.2 KiB (POOL headroom today
 * is ~19 KiB, so NAM would trade against the looper buffer). */
static const uint8_t kernel[LAYERS] = {
    6,6,6,6,6,6,6, 6,6,6,6,6,6,6, 15,15, 6,6,6,6,6,6,6};
static const uint16_t dilation[LAYERS] = {
    1,3,7,17,41,101,239, 1,3,7,17,41,101,239, 1,13,
    1,3,7,17,41,101,239};

/* Weights in .nam stream order: rechannel, per layer
 * (conv, mixin, 1x1), head, head_scale. Q14 int16. */
static int16_t weights[1871];
static int16_t hist[6354][CH];
static uint16_t hist_off[LAYERS], hist_len[LAYERS];
static int32_t head_hist[16][CH];
static uint32_t pos;
static uint64_t macs;

static int32_t leaky(int32_t x) { return x >= 0 ? x : x / 100; }
static int32_t clamp_q15(int64_t x)
{ return x > 32767 ? 32767 : x < -32768 ? -32768 : (int32_t)x; }

void nam_a2lite_init(void)
{
    uint32_t s = 0x12345678u;
    for (int i = 0; i < 1871; i++) {
        s = s * 1664525u + 1013904223u;
        weights[i] = (int16_t)((int32_t)(s >> 18) - 8192); /* +-0.5 Q14 */
    }
    memset(hist, 0, sizeof(hist));
    { uint32_t off = 0;
      for (int i = 0; i < LAYERS; i++) {
          hist_off[i] = (uint16_t)off;
          hist_len[i] = (uint16_t)((kernel[i] - 1) * dilation[i] + 1);
          off += hist_len[i];
      } }
    memset(head_hist, 0, sizeof(head_hist));
    pos = 0; macs = 0;
}

int32_t nam_a2lite_process(int32_t in_q15)
{
    const int16_t *w = weights;
    int32_t x[CH], head_sum[CH] = {0, 0, 0};
    for (int c = 0; c < CH; c++) { x[c] = (in_q15 * w[c]) >> 14; macs++; }
    w += CH;
    for (int layer = 0; layer < LAYERS; layer++) {
        int k = kernel[layer], d = dilation[layer];
        /* Store residual-stream input for dilated taps. */
        for (int c = 0; c < CH; c++)
            hist[hist_off[layer] + pos % hist_len[layer]][c] =
                (int16_t)x[c];
        int32_t a[CH];
        for (int oc = 0; oc < CH; oc++) {
            int64_t acc = 0;
            for (int ic = 0; ic < CH; ic++)
                for (int tap = 0; tap < k; tap++) {
                    uint32_t back = (uint32_t)(k - 1 - tap) * (uint32_t)d;
                    int32_t hv = hist[hist_off[layer] + (pos - back) % hist_len[layer]][ic];
                    acc += (int64_t)hv * w[(oc * CH + ic) * k + tap];
                    macs++;
                }
            a[oc] = (int32_t)(acc >> 14);
        }
        w += CH * CH * k;
        for (int c = 0; c < CH; c++) a[c] += w[c]; /* conv bias Q14~Q15/2 */
        w += CH;
        for (int c = 0; c < CH; c++) { /* mixin from raw input */
            a[c] += (in_q15 * w[c]) >> 14; macs++;
            a[c] = clamp_q15(leaky(a[c]));
            head_sum[c] += a[c];
        }
        w += CH;
        for (int oc = 0; oc < CH; oc++) { /* residual 1x1 */
            int64_t acc = 0;
            for (int ic = 0; ic < CH; ic++) {
                acc += (int64_t)a[ic] * w[oc * CH + ic]; macs++;
            }
            x[oc] = clamp_q15(x[oc] + (acc >> 14) + w[CH * CH + oc]);
        }
        w += CH * CH + CH;
    }
    for (int c = 0; c < CH; c++)
        head_hist[pos & 15][c] = head_sum[c];
    int64_t acc = 0;
    for (int c = 0; c < CH; c++)
        for (int tap = 0; tap < 16; tap++) {
            acc += (int64_t)head_hist[(pos - (15 - tap)) & 15][c] *
                   w[c * 16 + tap];
            macs++;
        }
    w += CH * 16;
    int32_t y = clamp_q15(((acc >> 14) + w[0]) * w[1] >> 14);
    pos++;
    return y;
}

#ifndef NAM_BENCH_NO_MAIN
int main(void)
{
    nam_a2lite_init();
    const int seconds = 5, sr = 44118, n = seconds * sr;
    int64_t energy = 0; int32_t peak = 0;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint32_t s = 999;
    for (int i = 0; i < n; i++) {
        s = s * 1664525u + 1013904223u;
        int32_t in = (int32_t)(s >> 17) - 16384;
        int32_t y = nam_a2lite_process(in);
        energy += (int64_t)y * y;
        if (y > peak) peak = y;
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double wall = (t1.tv_sec - t0.tv_sec) +
                  (t1.tv_nsec - t0.tv_nsec) / 1e9;
    printf("A2-Lite fixed-point: %d samples, %.3f s wall, "
           "%.1fx realtime (host), %llu MAC/sample, peak %d, "
           "hist RAM %zu KiB, weights %zu B int16\n",
           n, wall, seconds / wall,
           (unsigned long long)(macs / (uint64_t)n), peak,
           sizeof(hist) / 1024, sizeof(weights));
    printf("At 44118 Hz: %.1f MMAC/s; 360 MHz pi32v2 budget "
           "= %.2f cycles/MAC for NAM alone (chain excluded)\n",
           1731.0 * sr / 1e6, 360e6 / (1731.0 * sr));
    return (macs / (uint64_t)n == 1731 && energy > 0) ? 0 : 1;
}
#endif
