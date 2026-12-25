/*
 * flip_nam.c — NAM A2-Lite dedicated mode, original fixed-point
 * inference (flip_nam.h has the format + resource contract).
 *
 * Overflow proof (int32 accumulators, no int64 in the hot loop):
 * activations are Q11 int16 clamped to |a| <= 16383 (8.0);
 * quantized weights satisfy |q| <= 4095, except the k=15 conv
 * groups where validation enforces |q| <= 2047. A k=6 conv sums
 * 18 products <= 18 * 16383 * 4095 = 1.21e9 < 2^31. A k=15 conv
 * sums 45 <= 45 * 16383 * 2047 = 1.51e9. 1x1 sums 3, mixin and
 * rechannel are single products with |input| <= 8192 (gain
 * capped at 400%). The head pre-shifts its int32 history by 6,
 * so 48 products <= 48 * 5888 * 4095 = 1.16e9. Crafted
 * binaries that break the q bounds are rejected at load, so
 * the ISR can never overflow on hostile weights.
 *
 * Weight layout in RAM is transposed for the inner loop
 * (conv [tap][ic][oc], head [tap][ic]) inside the same segment
 * offsets as the stream order, so one offset table serves both.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_nam.h"
#include "flip_tools.h" /* looper arena */
#include <string.h>

#define NAM_HIST_SAMPLES 6354u
#define NAM_STAGE_OFFSET 65536u /* arena tail, clear of history */
#define NAM_ACT_CLAMP 16383     /* Q11: +-8.0 (minus 1 LSB) */

static const uint8_t nam_kernel[FLIP_NAM_LAYERS] = {
    6,6,6,6,6,6,6, 6,6,6,6,6,6,6, 15,15, 6,6,6,6,6,6,6
};
static const uint16_t nam_dilation[FLIP_NAM_LAYERS] = {
    1,3,7,17,41,101,239, 1,3,7,17,41,101,239, 1,13,
    1,3,7,17,41,101,239
};
/* History ring per layer: (kernel-1)*dilation+1 samples. */
static const uint16_t nam_hist_off[FLIP_NAM_LAYERS] = {
    0,6,22,58,144,350,856, 2052,2058,2074,2110,2196,2402,2908,
    4104,4119, 4302,4308,4324,4360,4446,4652,5158
};
static const uint16_t nam_hist_len[FLIP_NAM_LAYERS] = {
    6,16,36,86,206,506,1196, 6,16,36,86,206,506,1196,
    15,183, 6,16,36,86,206,506,1196
};
/* Weight segment offset per layer (stream order = RAM order). */
static const uint16_t nam_w_off[FLIP_NAM_LAYERS] = {
    3,75,147,219,291,363,435, 507,579,651,723,795,867,939,
    1011,1164, 1317,1389,1461,1533,1605,1677,1749
};
#define NAM_W_HEAD 1821u /* head[48], head_bias, head_scale */

typedef struct {
    int16_t hist[NAM_HIST_SAMPLES][FLIP_NAM_CHANNELS];
    int32_t head_hist[16][FLIP_NAM_CHANNELS];
    uint16_t widx[FLIP_NAM_LAYERS];
    uint8_t head_pos;
    uint8_t reserved[3];
} nam_state_t;

/* Resident weights in plain .bss (72 KiB RAM window), not
 * POOL: POOL capacity is 368,384 B and flip_fx + fb + loop_buf
 * leave only ~320 B free, while cross .bss uses ~31 KiB of
 * 72 KiB (QA audit 2026-12-25, docs/memory-map.md). The 37.2 KiB
 * activation history still overlays the looper arena. */
static int16_t nam_w[FLIP_NAM_WEIGHTS];
static int8_t nam_exp[FLIP_NAM_GROUPS];
static flip_nam_status_t nam_status;
static volatile bool nam_dedicated_flag;
static volatile bool nam_inchain_flag;
static nam_state_t *nam_state; /* in the looper arena */
static uint32_t nam_in_gain_q8 = 256, nam_out_gain_q8 = 256;
static bool nam_staging;
static uint32_t nam_stage_len;

uint32_t flip_nam_macs_per_sample(void)
{
    /* rechannel 3 + 21 layers x (54+3+9) + 2 x (135+3+9)
     * + head 48 = 3 + 1386 + 294 + 48. */
    return 1731u;
}
uint32_t flip_nam_arena_bytes(void)
{
    return (uint32_t)sizeof(nam_state_t);
}

uint32_t flip_nam_crc32(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return crc ^ 0xFFFFFFFFu;
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static int16_t stream_w(const uint8_t *buf, uint32_t idx)
{
    return (int16_t)rd16(buf + FLIP_NAM_BINARY_HEADER + 2u * idx);
}

/* Group index for a stream weight, or -1 for a bias (plain Q11,
 * no exponent, no q bound beyond int16). */
static int group_of(uint32_t idx)
{
    if (idx < 3u) return 0; /* rechannel */
    if (idx >= NAM_W_HEAD) {
        if (idx < NAM_W_HEAD + 48u) return 70;      /* head */
        return idx == NAM_W_HEAD + 49u ? 71 : -1;   /* scale/bias */
    }
    for (int layer = 0; layer < FLIP_NAM_LAYERS; layer++) {
        uint32_t base = nam_w_off[layer];
        uint32_t conv = 9u * nam_kernel[layer];
        if (idx < base || idx >= base + conv + 18u) continue;
        uint32_t at = idx - base;
        if (at < conv) return 1 + layer * 3;        /* conv */
        if (at < conv + 3u) return -1;              /* conv bias */
        if (at < conv + 6u) return 2 + layer * 3;   /* mixin */
        if (at < conv + 15u) return 3 + layer * 3;  /* 1x1 */
        return -1;                                  /* 1x1 bias */
    }
    return -1;
}

int flip_nam_validate_binary(const uint8_t *buf, uint32_t len)
{
    if (!buf || len != FLIP_NAM_BINARY_SIZE) return -1;
    if (memcmp(buf, "FNM1", 4) != 0 || buf[4] != 1u) return -1;
    if (rd16(buf + 10) != FLIP_NAM_WEIGHTS) return -1;
    uint32_t sr = rd32(buf + 6);
    if (sr < 8000u || sr > 192000u) return -1;
    for (int g = 0; g < FLIP_NAM_GROUPS; g++) {
        int8_t e = (int8_t)buf[40 + g];
        if (e < -8 || e > 8) return -1;
    }
    /* q bounds are the ISR overflow proof: enforce them here. */
    for (uint32_t i = 0; i < FLIP_NAM_WEIGHTS; i++) {
        int g = group_of(i);
        if (g < 0) continue; /* bias */
        int32_t q = stream_w(buf, i);
        if (q < 0) q = -q;
        bool k15_conv = (g == 1 + 14 * 3) || (g == 1 + 15 * 3);
        if (q > (k15_conv ? 2047 : 4095)) return -1;
    }
    /* CRC over header[0..132) + weight bytes. */
    uint32_t crc = flip_nam_crc32(buf, 132u) ^ 0xFFFFFFFFu;
    const uint8_t *w = buf + FLIP_NAM_BINARY_HEADER;
    for (uint32_t i = 0; i < 2u * FLIP_NAM_WEIGHTS; i++) {
        crc ^= w[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^
                (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    if ((crc ^ 0xFFFFFFFFu) != rd32(buf + 132)) return -1;
    return 0;
}

static uint16_t clamp_gain(uint16_t pct)
{
    if (pct < FLIP_NAM_GAIN_MIN_PCT) return FLIP_NAM_GAIN_MIN_PCT;
    if (pct > FLIP_NAM_GAIN_MAX_PCT) return FLIP_NAM_GAIN_MAX_PCT;
    return pct;
}

void flip_nam_set_gains(uint16_t input_pct, uint16_t output_pct)
{
    nam_status.input_gain_pct = clamp_gain(input_pct);
    nam_status.output_gain_pct = clamp_gain(output_pct);
    nam_in_gain_q8 = (uint32_t)nam_status.input_gain_pct * 256u / 100u;
    nam_out_gain_q8 = (uint32_t)nam_status.output_gain_pct * 256u / 100u;
}

static int load_binary_internal(const uint8_t *buf, uint32_t len,
                                bool validate)
{
    if (validate && flip_nam_validate_binary(buf, len) != 0)
        return -1;
    bool was_dedicated = nam_dedicated_flag || nam_inchain_flag;
    nam_dedicated_flag = false; /* ISR leaves NAM next block */
    nam_inchain_flag = false;
    nam_status.dedicated = false;
    nam_status.inchain = false;

    for (int i = 0; i < 3; i++) nam_w[i] = stream_w(buf, (uint32_t)i);
    for (int layer = 0; layer < FLIP_NAM_LAYERS; layer++) {
        uint32_t base = nam_w_off[layer];
        uint32_t k = nam_kernel[layer];
        /* conv [oc][ic][tap] -> [age][ic][oc], where age 0 is
         * the newest sample: stream tap 0 multiplies the oldest
         * sample in the causal window (cross-correlation), so
         * RAM age a takes stream tap k-1-a. */
        for (uint32_t age = 0; age < k; age++)
            for (uint32_t ic = 0; ic < 3u; ic++)
                for (uint32_t oc = 0; oc < 3u; oc++)
                    nam_w[base + (age * 3u + ic) * 3u + oc] =
                        stream_w(buf, base + (oc * 3u + ic) * k +
                                      (k - 1u - age));
        for (uint32_t i = 9u * k; i < 9u * k + 18u; i++)
            nam_w[base + i] = stream_w(buf, base + i);
    }
    /* head [ic][tap] -> [age][ic] (age 0 = newest, as above);
     * bias + scale copy straight. */
    for (uint32_t age = 0; age < 16u; age++)
        for (uint32_t ic = 0; ic < 3u; ic++)
            nam_w[NAM_W_HEAD + age * 3u + ic] =
                stream_w(buf, NAM_W_HEAD + ic * 16u + (15u - age));
    nam_w[NAM_W_HEAD + 48u] = stream_w(buf, NAM_W_HEAD + 48u);
    nam_w[NAM_W_HEAD + 49u] = stream_w(buf, NAM_W_HEAD + 49u);
    memcpy(nam_exp, buf + 40, FLIP_NAM_GROUPS);

    nam_status.loaded = true;
    nam_status.synthetic = (buf[5] & 1u) != 0;
    nam_status.persisted = false;
    nam_status.sample_rate = rd32(buf + 6);
    nam_status.samples = 0;
    nam_status.peak_in = nam_status.peak_out = 0;
    memset(nam_status.name, 0, sizeof(nam_status.name));
    for (int i = 0; i < FLIP_NAM_NAME_LEN && buf[16 + i]; i++) {
        uint8_t c = buf[16 + i];
        nam_status.name[i] = (c >= 32u && c < 127u) ? (char)c : '?';
    }
    if (!nam_status.name[0])
        memcpy(nam_status.name, "NAM MODEL", 10);
    flip_nam_set_gains(rd16(buf + 12), rd16(buf + 14));
    /* Staging owns the arena until stage_end; a direct load
     * hands it back to the looper right away. */
    if (was_dedicated && !nam_staging)
        flip_looper_arena_release();
    return 0;
}

int flip_nam_load_binary(const uint8_t *buf, uint32_t len)
{
    return load_binary_internal(buf, len, true);
}

void flip_nam_stage_begin(void)
{
    nam_dedicated_flag = false;
    nam_inchain_flag = false;
    nam_status.dedicated = false;
    nam_status.inchain = false;
    (void)flip_looper_arena_claim(NULL);
    nam_staging = true;
    nam_stage_len = 0;
}

int flip_nam_stage_write(uint32_t offset, const uint8_t *data,
                         uint32_t len)
{
    if (!nam_staging || !data) return -1;
    if (offset > FLIP_NAM_BINARY_SIZE ||
        len > FLIP_NAM_BINARY_SIZE - offset) return -1;
    uint8_t *buf = flip_looper_arena_claim(NULL) + NAM_STAGE_OFFSET;
    memcpy(buf + offset, data, len);
    if (offset + len > nam_stage_len)
        nam_stage_len = offset + len;
    return 0;
}

const uint8_t *flip_nam_stage_data(uint32_t *len_out)
{
    if (len_out) *len_out = nam_stage_len;
    return flip_looper_arena_claim(NULL) + NAM_STAGE_OFFSET;
}

void flip_nam_stage_end(void)
{
    nam_staging = false;
    nam_stage_len = 0;
    if (!nam_dedicated_flag && !nam_inchain_flag) flip_looper_arena_release();
}

int flip_nam_load_synthetic(void)
{
    /* Deterministic structured recipe (same floats as
     * tools/nam_convert.py --synthetic): identity-ish dilated
     * layers with cross-talk and a decaying head, so the test
     * model sounds like a mild nonlinear amp, not noise. All
     * exponents 0 (value = q/2048); biases Q11. */
    flip_nam_stage_begin();
    uint8_t *buf = flip_looper_arena_claim(NULL) + NAM_STAGE_OFFSET;
    memset(buf, 0, FLIP_NAM_BINARY_SIZE);
    memcpy(buf, "FNM1", 4);
    buf[4] = 1; buf[5] = 1; /* synthetic */
    wr32(buf + 6, 48000u);
    wr16(buf + 10, FLIP_NAM_WEIGHTS);
    wr16(buf + 12, 100u);
    wr16(buf + 14, 100u);
    memcpy(buf + 16, "SYNTHETIC TEST", 15);
    /* Write stream weights as LE bytes (alignment-safe). */
    #define SW(idx, val) wr16(buf + FLIP_NAM_BINARY_HEADER + \
                              2u * (uint32_t)(idx), (uint16_t)(val))
    SW(0, 1600); SW(1, 900); SW(2, -500); /* rechannel */
    for (int layer = 0; layer < FLIP_NAM_LAYERS; layer++) {
        uint32_t base = nam_w_off[layer];
        uint32_t k = nam_kernel[layer];
        for (uint32_t oc = 0; oc < 3u; oc++)
            for (uint32_t ic = 0; ic < 3u; ic++)
                for (uint32_t tap = 0; tap < k; tap++) {
                    /* Stream tap k-1 is the newest sample. */
                    uint32_t age = k - 1u - tap;
                    int32_t q;
                    if (oc == ic && age == 0) q = 370;
                    else if (oc == ic)
                        q = (age & 1u) ? -(int32_t)(70u / age)
                                       : (int32_t)(70u / age);
                    else if (age == 0) q = 60;
                    else q = (int32_t)((layer * 37 + (int)oc * 17 +
                                        (int)ic * 11 + (int)tap * 7) % 61) - 30;
                    SW(base + (oc * 3u + ic) * k + tap, q);
                }
        uint32_t at = base + 9u * k;
        SW(at + 0, 0); SW(at + 1, 0); SW(at + 2, 0);       /* bias */
        SW(at + 3, 160); SW(at + 4, 80); SW(at + 5, -40);  /* mixin */
        for (uint32_t oc = 0; oc < 3u; oc++)
            for (uint32_t ic = 0; ic < 3u; ic++)
                SW(at + 6u + oc * 3u + ic, oc == ic ? 245 : 40);
        SW(at + 15, 0); SW(at + 16, 0); SW(at + 17, 0); /* 1x1 bias */
    }
    {
        static const int16_t head0[16] = {
            130,90,60,40,28,19,13,9,6,4,3,2,2,1,1,1
        };
        for (uint32_t age = 0; age < 16u; age++) {
            uint32_t tap = 15u - age; /* stream tap, newest last */
            SW(NAM_W_HEAD + tap, head0[age]);
            SW(NAM_W_HEAD + 16u + tap, head0[age] / 2);
            SW(NAM_W_HEAD + 32u + tap, -head0[age] / 4);
        }
        SW(NAM_W_HEAD + 48u, 0);    /* head bias */
        SW(NAM_W_HEAD + 49u, 2048); /* head_scale 1.0 */
    }
    #undef SW
    nam_stage_len = FLIP_NAM_BINARY_SIZE;
    /* Trusted built-in: skip CRC+validation (the bitwise CRC
     * passes cost ~300 ms of main-loop time on chip, audible
     * as a dropout when PUSH loads the synthetic model). */
    int r = load_binary_internal(buf, FLIP_NAM_BINARY_SIZE,
                                 false);
    flip_nam_stage_end();
    return r;
}

void flip_nam_clear(void)
{
    nam_dedicated_flag = false;
    nam_inchain_flag = false;
    nam_status.dedicated = false;
    nam_status.inchain = false;
    nam_status.loaded = false;
    nam_status.synthetic = false;
    nam_status.persisted = false;
    nam_status.sample_rate = 0;
    nam_status.name[0] = '\0';
    if (!nam_staging) flip_looper_arena_release();
}

int flip_nam_set_dedicated(bool on)
{
    if (!on) {
        nam_dedicated_flag = false;
        nam_status.dedicated = false;
        if (!nam_staging) flip_looper_arena_release();
        return 0;
    }
    if (!nam_status.loaded || nam_staging) return -1;
    uint8_t *arena = flip_looper_arena_claim(NULL);
    nam_state = (nam_state_t *)(void *)arena;
    memset(nam_state, 0, sizeof(*nam_state));
    nam_status.samples = 0;
    nam_status.peak_in = nam_status.peak_out = 0;
    nam_status.dedicated = true;
    nam_status.inchain = false;
    nam_inchain_flag = false;
    nam_dedicated_flag = true; /* last: ISR sees a zeroed state */
    return 0;
}
bool flip_nam_dedicated(void) { return nam_dedicated_flag; }
int flip_nam_set_inchain(bool on)
{
    if (!on) {
        nam_inchain_flag = false;
        nam_status.inchain = false;
        if (!nam_staging && !nam_dedicated_flag)
            flip_looper_arena_release();
        return 0;
    }
    if (!nam_status.loaded || nam_staging) return -1;
    uint8_t *arena = flip_looper_arena_claim(NULL);
    nam_state = (nam_state_t *)(void *)arena;
    memset(nam_state, 0, sizeof(*nam_state));
    nam_status.samples = 0;
    nam_status.peak_in = nam_status.peak_out = 0;
    nam_status.inchain = true;
    nam_status.dedicated = false;
    nam_dedicated_flag = false;
    nam_inchain_flag = true; /* last: ISR sees a zeroed state */
    return 0;
}
bool flip_nam_inchain(void) { return nam_inchain_flag; }
const flip_nam_status_t *flip_nam_status(void) { return &nam_status; }
void flip_nam_set_persisted(bool persisted)
{
    nam_status.persisted = persisted;
}
void flip_nam_decay_peaks(void)
{
    nam_status.peak_in = (uint16_t)(nam_status.peak_in * 7u / 8u);
    nam_status.peak_out = (uint16_t)(nam_status.peak_out * 7u / 8u);
}

void flip_nam_init(void)
{
    nam_dedicated_flag = false;
    nam_inchain_flag = false;
    nam_staging = false;
    nam_stage_len = 0;
    nam_state = NULL;
    memset(&nam_status, 0, sizeof(nam_status));
    flip_nam_set_gains(100u, 100u);
    flip_looper_arena_release();
}

static int32_t clamp_act(int32_t v)
{
    if (v > NAM_ACT_CLAMP) return NAM_ACT_CLAMP;
    if (v < -NAM_ACT_CLAMP) return -NAM_ACT_CLAMP;
    return v;
}
/* Rounding right shift (shift >= 1): plain floor shifts biased
 * every layer negative and cost ~10% RMS against the float
 * reference; rounding removes the DC bias for one add. */
static int32_t rshift(int32_t v, int shift)
{
    return (v + (1 << (shift - 1))) >> shift;
}

/* One mono sample, Q15 in/out. See the header for scaling:
 * value = q/2048 * 2^e, activations Q11, so a product sum
 * converts with >> (11 - e); the head history is pre-shifted
 * by 6, hence >> (5 - e) there. */
static int16_t nam_sample(int32_t mono_q15)
{
    nam_state_t *st = nam_state;
    int32_t in = rshift(rshift(mono_q15, 4) *
                        (int32_t)nam_in_gain_q8, 8);
    int32_t x[3] = { 0, 0, 0 }, head_sum[3] = { 0, 0, 0 };
    {
        int shift = 11 - nam_exp[0];
        for (int c = 0; c < 3; c++)
            x[c] = clamp_act(rshift(in * nam_w[c], shift));
    }
    for (int layer = 0; layer < FLIP_NAM_LAYERS; layer++) {
        uint32_t base = nam_w_off[layer];
        uint32_t k = nam_kernel[layer];
        uint32_t d = nam_dilation[layer];
        uint32_t len = nam_hist_len[layer];
        uint32_t widx = st->widx[layer];
        int16_t *ring = &st->hist[nam_hist_off[layer]][0];
        ring[widx * 3u + 0] = (int16_t)x[0];
        ring[widx * 3u + 1] = (int16_t)x[1];
        ring[widx * 3u + 2] = (int16_t)x[2];
        const int16_t *w = &nam_w[base];
        int32_t acc0 = 0, acc1 = 0, acc2 = 0;
        for (uint32_t tap = 0; tap < k; tap++) {
            uint32_t back = tap * d;
            uint32_t idx = widx >= back ? widx - back
                                        : widx + len - back;
            const int16_t *h = &ring[idx * 3u];
            int32_t hv = h[0];
            acc0 += hv * w[0]; acc1 += hv * w[1]; acc2 += hv * w[2];
            hv = h[1];
            acc0 += hv * w[3]; acc1 += hv * w[4]; acc2 += hv * w[5];
            hv = h[2];
            acc0 += hv * w[6]; acc1 += hv * w[7]; acc2 += hv * w[8];
            w += 9;
        }
        st->widx[layer] = (uint16_t)(widx + 1u >= len ? 0 : widx + 1u);
        int shift = 11 - nam_exp[1 + layer * 3];
        const int16_t *bias = &nam_w[base + 9u * k];
        const int16_t *mixin = bias + 3;
        int mshift = 11 - nam_exp[2 + layer * 3];
        int32_t a[3];
        a[0] = rshift(acc0, shift) + bias[0] +
               rshift(in * mixin[0], mshift);
        a[1] = rshift(acc1, shift) + bias[1] +
               rshift(in * mixin[1], mshift);
        a[2] = rshift(acc2, shift) + bias[2] +
               rshift(in * mixin[2], mshift);
        for (int c = 0; c < 3; c++) {
            if (a[c] < 0) a[c] = (a[c] * 41) >> 12; /* ~0.01 */
            a[c] = clamp_act(a[c]);
            head_sum[c] += a[c];
        }
        const int16_t *one = mixin + 3;
        const int16_t *one_bias = one + 9;
        int oshift = 11 - nam_exp[3 + layer * 3];
        int32_t nx[3];
        for (int oc = 0; oc < 3; oc++) {
            int32_t s = a[0] * one[oc * 3 + 0] +
                        a[1] * one[oc * 3 + 1] +
                        a[2] * one[oc * 3 + 2];
            nx[oc] = clamp_act(x[oc] + rshift(s, oshift) +
                               one_bias[oc]);
        }
        x[0] = nx[0]; x[1] = nx[1]; x[2] = nx[2];
    }
    uint32_t hp = st->head_pos;
    st->head_hist[hp][0] = head_sum[0];
    st->head_hist[hp][1] = head_sum[1];
    st->head_hist[hp][2] = head_sum[2];
    st->head_pos = (uint8_t)((hp + 1u) & 15u);
    const int16_t *hw = &nam_w[NAM_W_HEAD];
    int32_t acc = 0;
    for (uint32_t tap = 0; tap < 16u; tap++) {
        const int32_t *h = st->head_hist[(hp - tap) & 15u];
        acc += rshift(h[0], 6) * hw[0] + rshift(h[1], 6) * hw[1] +
               rshift(h[2], 6) * hw[2];
        hw += 3;
    }
    int64_t y = (int64_t)acc;
    int hshift = 5 - nam_exp[70];
    if (hshift > 0) y = (y + (1 << (hshift - 1))) >> hshift;
    else if (hshift < 0) y <<= -hshift;
    y += nam_w[NAM_W_HEAD + 48u]; /* head bias, Q11 */
    {
        int sshift = 11 - nam_exp[71];
        y = (y * nam_w[NAM_W_HEAD + 49u] +
             (1 << (sshift - 1))) >> sshift;
    }
    if (y > 65536) y = 65536;
    if (y < -65536) y = -65536;
    int32_t out = (int32_t)rshift(
        (int32_t)(y * (int32_t)nam_out_gain_q8), 4);
    if (out > 32767) out = 32767;
    if (out < -32768) out = -32768;
    return (int16_t)out;
}

void flip_nam_process(const int16_t *in_l, const int16_t *in_r,
                      int16_t *out_l, int16_t *out_r,
                      uint32_t nframes)
{
    if (!out_l || !out_r) return;
    if ((!nam_dedicated_flag && !nam_inchain_flag) || !nam_state) {
        for (uint32_t i = 0; i < nframes; i++) {
            out_l[i] = in_l ? in_l[i] : 0;
            out_r[i] = in_r ? in_r[i] : 0;
        }
        return;
    }
    uint32_t pin = nam_status.peak_in, pout = nam_status.peak_out;
    for (uint32_t i = 0; i < nframes; i++) {
        int32_t mono = 0;
        if (in_l && in_r) mono = ((int32_t)in_l[i] + in_r[i]) / 2;
        else if (in_l) mono = in_l[i];
        else if (in_r) mono = in_r[i];
        int16_t y = nam_sample(mono);
        out_l[i] = y;
        out_r[i] = y;
        uint32_t ai = (uint32_t)(mono < 0 ? -mono : mono);
        uint32_t ao = (uint32_t)(y < 0 ? -(int32_t)y : y);
        if (ai > pin) pin = ai;
        if (ao > pout) pout = ao;
    }
    nam_status.peak_in = (uint16_t)(pin > 32768u ? 32768u : pin);
    nam_status.peak_out = (uint16_t)(pout > 32768u ? 32768u : pout);
    nam_status.samples += nframes;
}
