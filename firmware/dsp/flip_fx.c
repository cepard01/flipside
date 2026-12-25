/*
 * flip_fx.c — FLIPSIDE effects chain (original implementation)
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * First complete chain: gate, compressor, three drive models, tone stack,
 * 3-band parametric EQ, FIR cab simulation, tap-tempo delay, Schroeder
 * reverb, master volume, soft ceiling and optional TPDF dither.
 * Coefficients are computed with double math at init/parameter-change time
 * only; the per-sample path is pure Q21 fixed point with headroom.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_fx.h"
#include <string.h>
#include <stddef.h>
#include <math.h>

#define FS 44118.0
#define WIDE_MAX (32 << 21)          /* Q21 headroom clamp: +/-32.0 */
/* Built-in cab FIR length (block I study, docs/dsp-quality.md):
 * 48 -> 64 taps. At the darkest voicing (fc 4 kHz) passband
 * ripple drops 0.28 -> 0.04 dB and the transition sharpens;
 * 96 taps gains <0.1 dB more for double the MACs of 48, so 64
 * (32 symmetric MAC/ch, +0.18 ms latency) is the sweet spot.
 * User IR is <=256 taps direct (512 MAC/frame stereo worst
 * case, history int16 Q14 in the same POOL bytes the old
 * int32[128] used); 85 ms needs partitioned FFT (gap map). */
#define CAB_TAPS 64

/* ------------------------------------------------------------------ */
/* Wide Q21 helpers (existing flip_q21_* saturate at +/-1.0, which is */
/* right for the output stage but not inside a drive chain).          */
/* ------------------------------------------------------------------ */

/* Branch-light clamp: one unsigned range test instead of two
 * signed 64-bit compares (the old form dominated the chip ISR:
 * every mul/add paid ~15 instructions of clamp). Bit-identical. */
static inline int32_t clamp_wide(int64_t v)
{
    if ((uint64_t)(v + WIDE_MAX) > (uint64_t)(2 * WIDE_MAX))
        return v > 0 ? WIDE_MAX : -WIDE_MAX;
    return (int32_t)v;
}

static inline int32_t mul_wide(int32_t a, int32_t b)
{
    return clamp_wide(((int64_t)a * (int64_t)b) >> 21);
}

static inline int32_t add_wide(int32_t a, int32_t b)
{
    return clamp_wide((int64_t)a + (int64_t)b);
}

static int32_t abs32(int32_t v)
{
    return v == INT32_MIN ? INT32_MAX : (v < 0 ? -v : v);
}

/* Flush-to-zero for feedback buffers: below ~8 Q15 LSBs the signal is
 * quantization noise; storing it creates a fixed-point limit cycle that
 * never decays (measured: permanent peak-8 floor). Zeroing it guarantees
 * silence in -> silence out in finite time. */
static int16_t tail_store(int32_t q21)
{
    if (q21 < (8 << 6) && q21 > -(8 << 6)) return 0;
    return flip_q21_to_q15(q21);
}

/* Per-sample Q21 constants (q21_of values, precomputed so the
 * audio path never touches double math on chip). */
#define Q21_0_25 524288
#define Q21_0_35 734003
#define Q21_0_5  1048576
#define Q21_0_6  1258291
#define Q21_0_7  1468006
#define Q21_0_85 1782579
#define Q21_0_9  1887437

static int32_t q21_of(double v)
{
    double s = v * (double)FLIP_Q21_ONE;
    if (s > (double)WIDE_MAX) s = (double)WIDE_MAX;
    if (s < -(double)WIDE_MAX) s = -(double)WIDE_MAX;
    return (int32_t)(s >= 0 ? s + 0.5 : s - 0.5);
}

static uint8_t clamp_u8(int v, int lo, int hi)
{
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

/* ------------------------------------------------------------------ */
/* Biquad design (RBJ cookbook) + wide DF-II transposed processing    */
/* ------------------------------------------------------------------ */

enum { BQ_LOWSHELF, BQ_HIGHSHELF, BQ_PEAKING, BQ_HIGHPASS };

static void biquad_design(flip_biquad_t *bq, int type, double freq,
                          double q, double gain_db)
{
    double w = 2.0 * 3.141592653589793 * freq / FS;
    double cw = cos(w), sw = sin(w);
    double alpha = sw / (2.0 * q);
    double a = pow(10.0, gain_db / 40.0);
    double b0, b1, b2, a0, a1, a2;

    switch (type) {
    case BQ_LOWSHELF: {
        double t = 2.0 * sqrt(a) * alpha;
        b0 = a * ((a + 1) - (a - 1) * cw + t);
        b1 = 2 * a * ((a - 1) - (a + 1) * cw);
        b2 = a * ((a + 1) - (a - 1) * cw - t);
        a0 = (a + 1) + (a - 1) * cw + t;
        a1 = -2 * ((a - 1) + (a + 1) * cw);
        a2 = (a + 1) + (a - 1) * cw - t;
        break;
    }
    case BQ_HIGHSHELF: {
        double t = 2.0 * sqrt(a) * alpha;
        b0 = a * ((a + 1) + (a - 1) * cw + t);
        b1 = -2 * a * ((a - 1) + (a + 1) * cw);
        b2 = a * ((a + 1) + (a - 1) * cw - t);
        a0 = (a + 1) - (a - 1) * cw + t;
        a1 = 2 * ((a - 1) - (a + 1) * cw);
        a2 = (a + 1) - (a - 1) * cw - t;
        break;
    }
    case BQ_HIGHPASS:
        b0 = (1 + cw) / 2; b1 = -(1 + cw); b2 = (1 + cw) / 2;
        a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha;
        break;
    default: /* peaking */
        b0 = 1 + alpha * a; b1 = -2 * cw; b2 = 1 - alpha * a;
        a0 = 1 + alpha / a; a1 = -2 * cw; a2 = 1 - alpha / a;
        break;
    }
    flip_biquad_init(bq, q21_of(b0 / a0), q21_of(b1 / a0), q21_of(b2 / a0),
                     q21_of(a1 / a0), q21_of(a2 / a0));
}

/* Unclamped Q21 multiply for bounded operands: biquad coefficients
 * are <= ~2.5 and signals are wide-clamped to +/-32, so products
 * stay under +/-80 (fits int32 Q21); only state/output clamps. */
static inline int32_t mul_nc(int32_t a, int32_t b)
{
    return (int32_t)(((int64_t)a * (int64_t)b) >> 21);
}

static inline int32_t biquad_wide(flip_biquad_t *bq, int32_t x)
{
    int32_t y = clamp_wide((int64_t)mul_nc(bq->b0, x) + bq->s1);
    bq->s1 = clamp_wide((int64_t)mul_nc(bq->b1, x) + bq->s2 -
                        mul_nc(bq->a1, y));
    bq->s2 = clamp_wide((int64_t)mul_nc(bq->b2, x) - mul_nc(bq->a2, y));
    return y;
}

/* ------------------------------------------------------------------ */
/* Coefficient / parameter setup                                      */
/* ------------------------------------------------------------------ */

static double knob_db(uint8_t v, double range_db)
{
    return ((double)v - 50.0) / 50.0 * range_db;
}

/* Amp voicings, indexed by FLIP_AMP_*: saturation gain/bias/
 * post-LP/level multipliers for the shared drive stage plus
 * tone-stack centres (Hz) and offsets (dB) added to the knobs.
 * Rows 0..5 reproduce the original six voicings exactly; rows
 * 6..19 are new original voicings (generic names, no cloned
 * stock values). Table-driven so design_filters and
 * precompute_coefs can never disagree about a model. */
typedef struct {
    double gain, bias, post_lp, level;
    double bass_hz, bass_db, mid_hz, mid_db, treb_hz, treb_db;
} amp_voicing_t;
static const amp_voicing_t amp_voicing[FLIP_AMP_MODEL_COUNT] = {
    /* CLEAN    */ { 1.00, 0.00, 1.00, 1.00, 180,  0.0,  650,  0.0, 3200,  0.0 },
    /* CRUNCH   */ { 1.80, 0.04, 0.85, 0.90, 180,  0.0,  800,  1.5, 3200,  0.0 },
    /* LEAD     */ { 2.60, 0.06, 0.80, 0.85, 180,  0.0,  900,  3.0, 3200,  1.0 },
    /* BRIT     */ { 2.00, 0.05, 0.90, 0.90, 220,  0.0, 1100,  2.5, 3800,  1.5 },
    /* TWEED    */ { 1.40, 0.08, 0.70, 0.95, 150,  2.0,  500,  0.0, 2400, -2.0 },
    /* RECTO    */ { 3.40, 0.08, 0.75, 0.80, 140,  1.5,  550, -3.5, 3600,  2.0 },
    /* CHIME    */ { 0.95, 0.01, 0.98, 1.05, 170, -2.5,  700, -2.0, 4600,  3.5 },
    /* WARM     */ { 1.25, 0.01, 0.72, 0.97, 180,  1.0,  600,  1.5, 2300, -2.5 },
    /* JAZZ     */ { 1.00, 0.02, 0.65, 1.00, 150,  1.5,  480,  2.0, 2100, -3.0 },
    /* SURF     */ { 1.20, 0.01, 0.95, 0.97, 190,  1.5,  750, -3.5, 4300,  3.0 },
    /* EDGE     */ { 1.35, 0.03, 0.82, 0.93, 175,  0.5,  720,  2.4, 3300,  0.5 },
    /* BLUES    */ { 1.65, 0.09, 0.68, 0.92, 155,  2.0,  560,  2.2, 2500, -1.0 },
    /* STACK    */ { 2.50, 0.05, 0.88, 0.88, 210, -1.0, 1000,  3.0, 4100,  2.4 },
    /* GRIT     */ { 2.00, 0.12, 0.60, 0.90, 200, -1.0,  850,  1.0, 3000, -0.5 },
    /* SLUDGE   */ { 3.00, 0.16, 0.50, 0.82, 130,  3.5,  420,  2.5, 2200, -1.5 },
    /* THRASH   */ { 3.80, 0.04, 0.82, 0.78, 150,  1.0,  600, -4.0, 3800,  2.5 },
    /* TIGHT    */ { 3.20, 0.03, 0.90, 0.80, 230, -2.0,  800, -1.0, 3600,  1.5 },
    /* DOOM     */ { 2.80, 0.18, 0.38, 0.80, 120,  4.5,  380,  2.0, 1900, -4.0 },
    /* SOLO     */ { 2.90, 0.07, 0.78, 0.84, 185,  0.0, 1050,  4.0, 3400,  1.2 },
    /* ACOUSTIC */ { 0.90, 0.00, 0.98, 1.02, 140,  1.0,  900, -1.5, 5200,  2.0 },
};

/* Cab voicings, indexed by FLIP_CAB_*: high-pass corner, body
 * resonance peak, presence peak and FIR low-pass cutoff. Rows
 * 0..2 reproduce the original voicings exactly (body flat =
 * bypassed). The IR row is the no-IR-loaded fallback guard:
 * deliberately a neutral, brighter-than-any-cab voicing, not
 * a clone of 2X12, so selecting IR CUSTOM with nothing loaded
 * is audibly "no cab yet" instead of a duplicate model. Rows
 * 4..20 are new original voicings. */
typedef struct {
    double hp_hz, body_hz, body_q, body_db;
    double pres_hz, pres_db, fir_hz;
} cab_voicing_t;
static const cab_voicing_t cab_voicing[FLIP_CAB_MODEL_COUNT] = {
    /* 2X12         */ {  85, 300, 1.0, 0.0, 2800, 3.0, 5600 },
    /* 1X12         */ { 110, 300, 1.0, 0.0, 2400, 1.5, 4800 },
    /* 4X12         */ {  70, 300, 1.0, 0.0, 3200, 4.0, 6200 },
    /* IR CUSTOM    */ {  60, 300, 1.0, 0.0, 2800, 0.0, 8000 },
    /* 1X10         */ { 130, 700, 1.2, 2.0, 2600, 1.0, 4400 },
    /* 2X10         */ { 100, 650, 1.0, 2.0, 3200, 3.5, 5600 },
    /* 4X10         */ {  80, 420, 0.9, 2.0, 2900, 2.0, 5000 },
    /* 1X15         */ {  60, 180, 0.8, 2.5, 2100, 0.5, 4200 },
    /* 2X15         */ {  55, 150, 0.8, 3.5, 2000, 0.0, 4000 },
    /* OPEN 1X12    */ {  95, 350, 1.0,-2.5, 2900, 2.5, 5800 },
    /* OPEN 2X12    */ {  80, 300, 0.9,-1.0, 3000, 3.0, 5800 },
    /* CLOSED 2X12  */ {  90, 240, 1.1, 2.0, 2600, 2.0, 5200 },
    /* VINTAGE 4X12 */ {  75, 220, 0.9, 1.5, 2500, 1.5, 4800 },
    /* MODERN 4X12  */ {  65, 170, 1.0, 0.5, 3600, 5.5, 6800 },
    /* BRIGHT 1X12  */ { 115, 600, 1.0, 0.0, 3600, 4.0, 6600 },
    /* DARK 2X12    */ {  85, 300, 1.0, 2.5, 2000,-1.0, 4000 },
    /* SCOOP 4X12   */ {  70, 180, 1.0, 3.0, 3300, 4.0, 6000 },
    /* MID 2X12     */ {  95, 800, 1.1, 3.0, 2700, 2.0, 5200 },
    /* SMALL 1X8    */ { 180, 900, 1.4, 3.0, 2400, 0.0, 3600 },
    /* SUB 2X12     */ {  50, 120, 0.8, 4.0, 2400, 1.0, 4800 },
    /* AIR 2X12     */ {  75, 320, 0.9,-0.5, 4000, 4.5, 7000 },
};

/* Coefficient dirty mask (flip_fx_set_params): every coefficient
 * group is a pure function of a few parameter fields, so an apply
 * that leaves those fields untouched keeps the exact coefficients
 * it already has. This is what makes morph/automation applies
 * affordable inside the audio ISR: the old path redesigned 23
 * biquads (cos/sin/pow/sqrt in double), the 64-tap cab FIR
 * (128 sin/cos) and ~11 pow() coefficients on every 32-frame
 * block while the morph smoothed, overrunning the 64-frame DMA
 * half (measured 3424/8051 starved halves under a CC24 sweep).
 * Bit-identical: a skipped group would have recomputed the same
 * values from the same inputs. */
enum {
    DF_TONE0 = 1u << 0, DF_TONE1 = 1u << 1, DF_TONE2 = 1u << 2,
    DF_EQ0 = 1u << 3, DF_EQ1 = 1u << 4, DF_EQ2 = 1u << 5,
    DF_CAB = 1u << 6, /* cab biquads + cab FIR taps */
    DF_SPLIT_TONE0 = 1u << 7, DF_SPLIT_TONE1 = 1u << 8,
    DF_SPLIT_CAB = 1u << 9, DF_SPLIT_EQ = 1u << 10,
    PC_IN_GAIN = 1u << 11, PC_GATE = 1u << 12, PC_COMP = 1u << 13,
    PC_DRIVE = 1u << 14, PC_SPLIT_DRIVE = 1u << 15,
    PC_SPLIT_CAB_LP = 1u << 16, PC_SPLIT_GATE = 1u << 17,
    PC_SPLIT_COMP = 1u << 18, PC_SPLIT_DRIVE2 = 1u << 19,
    PC_SPLIT_MOD = 1u << 20, PC_MOD = 1u << 21
};

/* Redesign one biquad, preserving its state (no click), and
 * mirror the coefficients to the other channel when given:
 * both channels always share coefficients, so designing twice
 * was pure waste. */
static void design_both(flip_biquad_t *bq, flip_biquad_t *mirror,
                        int type, double freq, double q,
                        double gain_db)
{
    int32_t s1 = bq->s1, s2 = bq->s2;
    biquad_design(bq, type, freq, q, gain_db);
    bq->s1 = s1;
    bq->s2 = s2;
    if (mirror) {
        mirror->b0 = bq->b0;
        mirror->b1 = bq->b1;
        mirror->b2 = bq->b2;
        mirror->a1 = bq->a1;
        mirror->a2 = bq->a2;
    }
}

static void design_filters(flip_fx_chain_t *fx, uint32_t dirty)
{
    const flip_fx_params_t *p = &fx->params;
    /* Amp model voicing from the table (clamped in
     * set_params, so the index is always in range). */
    const amp_voicing_t *av = &amp_voicing[p->amp_model];
    if (dirty & DF_TONE0)
        design_both(&fx->ch[0].tone[0], &fx->ch[1].tone[0],
                    BQ_LOWSHELF, av->bass_hz, 0.7,
                    knob_db(p->bass, 12.0) + av->bass_db);
    if (dirty & DF_TONE1)
        design_both(&fx->ch[0].tone[1], &fx->ch[1].tone[1],
                    BQ_PEAKING, av->mid_hz, 0.8,
                    knob_db(p->mid, 12.0) + av->mid_db);
    if (dirty & DF_TONE2)
        design_both(&fx->ch[0].tone[2], &fx->ch[1].tone[2],
                    BQ_HIGHSHELF, av->treb_hz, 0.7,
                    knob_db(p->treble, 12.0) + av->treb_db);
    if (dirty & DF_EQ0)
        design_both(&fx->ch[0].eq[0], &fx->ch[1].eq[0],
                    BQ_LOWSHELF, 120.0, 0.9, knob_db(p->eq_low, 15.0));
    if (dirty & DF_EQ1)
        design_both(&fx->ch[0].eq[1], &fx->ch[1].eq[1],
                    BQ_PEAKING, 1000.0, 1.0, knob_db(p->eq_mid, 15.0));
    if (dirty & DF_EQ2) {
        /* Output profile voicing: amp/cab input is already dark,
         * mixer/PA gets presence; headphones flat. */
        double prof_db = (p->output_profile == 1) ? -4.0 :
                         (p->output_profile == 2) ? 2.0 : 0.0;
        design_both(&fx->ch[0].eq[2], &fx->ch[1].eq[2],
                    BQ_HIGHSHELF, 6000.0, 0.9,
                    knob_db(p->eq_high, 15.0) + prof_db);
    }
    if (dirty & DF_CAB) {
        /* Cab model voicing from the table. User IR replaces
         * the FIR; hp/body/presence stay as guard (body flat
         * for the legacy rows and the IR fallback). */
        const cab_voicing_t *cv = &cab_voicing[p->cab_model];
        fx->cab_body_active = cv->body_db != 0.0;
        design_both(&fx->ch[0].cab_hp, &fx->ch[1].cab_hp,
                    BQ_HIGHPASS, cv->hp_hz, 0.707, 0.0);
        design_both(&fx->ch[0].cab_body, &fx->ch[1].cab_body,
                    BQ_PEAKING, cv->body_hz, cv->body_q, cv->body_db);
        design_both(&fx->ch[0].cab_pres, &fx->ch[1].cab_pres,
                    BQ_PEAKING, cv->pres_hz, 1.1, cv->pres_db);
    }
    /* Parallel split path B filters (mono lite): bass/treble
     * shelves from the split amp voicing (shared bass/treble
     * knobs), cab HP + presence from the split cab voicing. */
    {
        const amp_voicing_t *sav = &amp_voicing[p->split.amp_model];
        const cab_voicing_t *scv = &cab_voicing[p->split.cab_model];
        if (dirty & DF_SPLIT_TONE0)
            design_both(&fx->split_tone[0], NULL, BQ_LOWSHELF,
                        sav->bass_hz, 0.7,
                        knob_db(p->bass, 12.0) + sav->bass_db);
        if (dirty & DF_SPLIT_TONE1)
            design_both(&fx->split_tone[1], NULL, BQ_HIGHSHELF,
                        sav->treb_hz, 0.7,
                        knob_db(p->treble, 12.0) + sav->treb_db);
        if (dirty & DF_SPLIT_CAB) {
            design_both(&fx->split_cab_hp, NULL, BQ_HIGHPASS,
                        scv->hp_hz, 0.707, 0.0);
            design_both(&fx->split_cab_pres, NULL, BQ_PEAKING,
                        scv->pres_hz, 1.1, scv->pres_db);
        }
        /* Duplicate EQ mid band (split/16): same centre/Q/range
         * as the main EQ mid; 50 = flat and the stage is
         * skipped entirely at runtime (bit-identical). */
        if (dirty & DF_SPLIT_EQ)
            design_both(&fx->split_eq, NULL, BQ_PEAKING, 1000.0, 1.0,
                        knob_db(p->split.eq_mid, 15.0));
    }
}

/* Cab FIR: Hamming-windowed sinc low-pass — the classic guitar
 * speaker roll-off — normalized to unity DC gain. Cutoff follows
 * the cab voicing table (3.6 kHz small 1x8 .. 7 kHz air 2x12). */
const uint16_t flip_geq_freq_hz[FLIP_GEQ_BANDS] = {
    80, 250, 800, 2500, 8000
};
static void design_geq(flip_fx_chain_t *fx)
{
    static const int types[FLIP_GEQ_BANDS] = {
        BQ_LOWSHELF, BQ_PEAKING, BQ_PEAKING, BQ_PEAKING, BQ_HIGHSHELF
    };
    static const double qs[FLIP_GEQ_BANDS] = { 0.7, 1.0, 1.0, 1.0, 0.7 };
    fx->geq_active = false;
    for (int b = 0; b < FLIP_GEQ_BANDS; b++)
        if (fx->geq.gain_x2[b] != 0) fx->geq_active = fx->geq.enabled;
    for (int b = 0; b < FLIP_GEQ_BANDS; b++)
        design_both(&fx->geq_biquad[0][b], &fx->geq_biquad[1][b],
                    types[b], (double)flip_geq_freq_hz[b], qs[b],
                    fx->geq.gain_x2[b] / 2.0);
}
void flip_fx_set_global_eq(flip_fx_chain_t *fx,
                           const flip_global_eq_t *eq)
{
    if (!fx || !eq) return;
    fx->geq.enabled = eq->enabled;
    for (int b = 0; b < FLIP_GEQ_BANDS; b++) {
        int g = eq->gain_x2[b];
        if (g > FLIP_GEQ_GAIN_X2_MAX) g = FLIP_GEQ_GAIN_X2_MAX;
        if (g < -FLIP_GEQ_GAIN_X2_MAX) g = -FLIP_GEQ_GAIN_X2_MAX;
        fx->geq.gain_x2[b] = (int8_t)g;
    }
    design_geq(fx);
}
const flip_global_eq_t *flip_fx_global_eq(const flip_fx_chain_t *fx)
{
    return fx ? &fx->geq : NULL;
}

static double cab_tap(double fc, int i)
{
    double n = (double)i - (CAB_TAPS - 1) / 2.0;
    double sinc = (n == 0.0) ? 2.0 * fc
                             : sin(2.0 * 3.141592653589793 * fc * n) /
                                   (3.141592653589793 * n);
    double win = 0.54 - 0.46 * cos(2.0 * 3.141592653589793 * i /
                                   (CAB_TAPS - 1));
    return sinc * win;
}
static void design_cab(flip_fx_chain_t *fx)
{
    double fc_hz = cab_voicing[fx->params.cab_model].fir_hz;
    const double fc = fc_hz / FS;
    /* Two passes, no tap array on the stack: 64 doubles would
     * bust the 512 B per-function stack budget (check_base).
     * Only on cab_model change (DF_CAB): 128 sin/cos in
     * double per apply was the morph starvation. */
    double sum = 0.0;
    for (int i = 0; i < CAB_TAPS; i++) sum += cab_tap(fc, i);
    for (int i = 0; i < CAB_TAPS; i++)
        fx->cab_taps[i] = q21_of(cab_tap(fc, i) / sum);
}

/* Drive-model recipe shared by the main stage, split path B
 * and the stacked split drive 2 (split/16): gain/bias/post-LP/
 * level (+ pre-drive bass-trim hp, main stage only) for a
 * model at amount t = drive/100. One copy of the table so the
 * three instances can never drift apart. */
static void drive_recipe(uint8_t model, double t, double *gain,
                         double *bias, double *post_lp,
                         double *level, double *hp)
{
    *hp = 0.0;
    switch (model) {
    case FLIP_DRIVE_OD:
        *gain = 1.6 * pow(7.0, t); *bias = 0.06; *post_lp = 0.5;
        *level = 0.62; break;
    case FLIP_DRIVE_DIST:
        *gain = 4.0 * pow(10.0, t); *bias = 0.10; *post_lp = 0.36;
        *level = 0.55; break;
    case FLIP_DRIVE_FUZZ:
        *gain = 8.0 * pow(12.0, t); *bias = 0.22; *post_lp = 0.28;
        *level = 0.48; break;
    case FLIP_DRIVE_TAPE_BOOST: /* warm saturated push */
        *gain = 1.1 * pow(4.5, t); *bias = 0.14; *post_lp = 0.42;
        *level = 0.92; *hp = 0.25; break;
    case FLIP_DRIVE_TREBLE_BOOST: /* bass-cut bright push */
        *gain = 1.4 * pow(5.0, t); *bias = 0.02; *post_lp = 0.92;
        *level = 0.95; *hp = 0.85; break;
    case FLIP_DRIVE_PREAMP: /* tighter/brighter than OD */
        *gain = 2.6 * pow(8.0, t); *bias = 0.08; *post_lp = 0.58;
        *level = 0.68; *hp = 0.45; break;
    default: /* BOOST */
        *gain = 0.8 * pow(3.75, t); *bias = 0.0; *post_lp = 0.8;
        *level = 1.0; break;
    }
}

static void precompute_coefs(flip_fx_chain_t *fx, uint32_t dirty)
{
    const flip_fx_params_t *p = &fx->params;
    /* Cheap arithmetic coefficients always refresh; the pow()
     * groups only when their inputs moved (dirty mask above). */
    if (dirty & PC_IN_GAIN)
        fx->coef_in_gain =
            q21_of(pow(2.0, ((double)p->input_gain - 50.0) / 25.0));
    double mv = p->master / 100.0;
    fx->coef_master = q21_of(mv * mv * 1.4);
    fx->coef_dly_mix = q21_of(p->delay_mix / 100.0 * 0.8);
    fx->coef_dly_fb = q21_of(p->delay_fb / 100.0);
    fx->coef_rev_mix = q21_of(p->reverb_mix / 100.0 * 0.9);
    if (dirty & PC_GATE)
        fx->coef_gate_thr =
            q21_of(pow(10.0, (-70.0 + 0.45 * p->gate) / 20.0));
    if (dirty & PC_COMP) {
        double amt = p->comp / 100.0;
        fx->coef_comp_thr =
            q21_of(pow(10.0, (-30.0 + 24.0 * amt) / 20.0));
        fx->coef_comp_makeup = q21_of(1.0 + amt * 0.5);
    }
    if (dirty & PC_DRIVE) {
        double gain, bias, post_lp, level, hp;
        drive_recipe(p->drive_model, p->drive / 100.0,
                     &gain, &bias, &post_lp, &level, &hp);
        const amp_voicing_t *av = &amp_voicing[p->amp_model];
        gain *= av->gain; bias += av->bias;
        post_lp *= av->post_lp; level *= av->level;
        if (post_lp > 0.9) post_lp = 0.9;
        fx->coef_drive_gain = q21_of(gain);
        fx->coef_drive_bias = q21_of(bias);
        fx->coef_drive_lp = q21_of(post_lp);
        fx->coef_drive_level = q21_of(level);
        fx->coef_drive_hp = q21_of(hp);
    }
    /* Parallel split path B coefficients: same drive-model
     * recipes as the main stage (1x saturation at runtime,
     * no oversampling state), split amp voicing multipliers,
     * one-pole cab rolloff at the split cab FIR cutoff. */
    if (dirty & PC_SPLIT_DRIVE) {
        double sg, sb, slp, slev, shp;
        drive_recipe(p->split.drive_model, p->split.drive / 100.0,
                     &sg, &sb, &slp, &slev, &shp);
        const amp_voicing_t *av = &amp_voicing[p->split.amp_model];
        sg *= av->gain; sb += av->bias; slp *= av->post_lp;
        slev *= av->level;
        if (slp > 0.9) slp = 0.9;
        fx->coef_split_gain = q21_of(sg);
        fx->coef_split_bias = q21_of(sb);
        fx->coef_split_post_lp = q21_of(slp);
        fx->coef_split_level = q21_of(slev);
    }
    fx->coef_split_mix = q21_of(p->split.mix / 100.0);
    if (dirty & PC_SPLIT_CAB_LP) {
        double fc = cab_voicing[p->split.cab_model].fir_hz;
        fx->coef_split_cab_lp = q21_of(1.0 - pow(0.5, (2.0 * 3.141592653589793 * fc / FS) / 0.6931471805599453)); /* exp via pow: exp() alone pulls ~5 KiB of libm into the cross image */
    }
    /* Duplicate blocks on path B (split/16): gate/comp use the
     * main-stage threshold recipes at their own amounts; drive
     * 2 is a plain second drive instance (no amp-voicing
     * multiplier -- the amp tone already ran); lite-mod rate
     * follows the main MOD 0.05..8 Hz curve. */
    if (dirty & PC_SPLIT_GATE)
        fx->coef_split_gate_thr =
            q21_of(pow(10.0, (-70.0 + 0.45 * p->split.gate) / 20.0));
    if (dirty & PC_SPLIT_COMP) {
        double samt = p->split.comp / 100.0;
        fx->coef_split_comp_thr =
            q21_of(pow(10.0, (-30.0 + 24.0 * samt) / 20.0));
        fx->coef_split_comp_makeup = q21_of(1.0 + samt * 0.5);
    }
    if (dirty & PC_SPLIT_DRIVE2) {
        double g, b, lp, lev, hp2;
        drive_recipe(p->split.drive2_model, p->split.drive2 / 100.0,
                     &g, &b, &lp, &lev, &hp2);
        if (lp > 0.9) lp = 0.9;
        fx->coef_split_drive2_gain = q21_of(g);
        fx->coef_split_drive2_bias = q21_of(b);
        fx->coef_split_drive2_lp = q21_of(lp);
        fx->coef_split_drive2_level = q21_of(lev);
    }
    if (dirty & PC_SPLIT_MOD) {
        double hz = 0.05 * pow(160.0, p->split.mod_rate / 100.0);
        fx->coef_split_mod_inc = (uint32_t)(hz / FS * 4294967296.0);
    }
    fx->coef_split_mod_depth = q21_of(p->split.mod_depth / 100.0);
    {
        double fb = 0.70 + 0.22 * (p->reverb_decay / 100.0);
        double damp = 0.35;
        switch (p->reverb_model) {
        case FLIP_REVERB_ROOM:   fb *= 0.82; damp = 0.45; break;
        case FLIP_REVERB_PLATE:  fb *= 0.94; damp = 0.18; break;
        case FLIP_REVERB_SPRING: fb *= 0.88; damp = 0.55; break;
        case FLIP_REVERB_SWELL:  fb *= 1.02; damp = 0.30; break;
        case FLIP_REVERB_SHIMMER: fb *= 0.96; damp = 0.22; break;
        case FLIP_REVERB_DRIP_SPRING: fb *= 0.90; damp = 0.48; break;
        case FLIP_REVERB_CLOUD:
            /* Longest tail: feedback above HALL but capped so
             * the loop stays stable at decay=100 (0.92*1.04). */
            fb *= 1.04; if (fb > 0.955) fb = 0.955;
            damp = 0.16; break;
        default: break; /* HALL */
        }
        fx->coef_rev_fb = q21_of(fb);
        fx->coef_rev_damp = q21_of(damp);
    }
    if (dirty & PC_MOD) {
        /* Rate 0..100 -> 0.05..8 Hz exponential. */
        double hz = 0.05 * pow(160.0, p->mod_rate / 100.0);
        fx->coef_mod_inc = (uint32_t)(hz / FS * 4294967296.0);
    }
    fx->coef_mod_depth = q21_of(p->mod_depth / 100.0);
    fx->coef_mod_mix = q21_of(p->mod_mix / 100.0);
}

uint8_t flip_fx_block_count(const flip_fx_params_t *p)
{
    if (!p) return 0;
    uint8_t n = 0;
    for (int i = 0; i < 8; i++)
        if (p->enabled & (1u << i)) n++;
    if (p->split.mode) {
        n = (uint8_t)(n + 3); /* path B drive + amp tone + cab */
        if (p->split.gate_on) n++;
        if (p->split.comp_on) n++;
        if (p->split.drive2_on) n++;
        if (p->split.eq_mid != 50) n++;
        if (p->split.mod_model) n++;
    }
    return n > FLIP_BLOCK_MAX ? FLIP_BLOCK_MAX : n;
}

void flip_fx_set_params(flip_fx_chain_t *fx, const flip_fx_params_t *params)
{
    if (!fx || !params) return;
    /* Dirty mask vs the currently-applied (clamped) params,
     * computed before the overwrite. Comparing the unclamped
     * input can only over-mark (a wild value that clamps back
     * to the current one redesigns needlessly), never skip a
     * group whose clamped input actually changed. */
    uint32_t dirty = ~0u;
    if (fx->coefs_valid) {
        const flip_fx_params_t *o = &fx->params;
        dirty = 0;
        if (o->amp_model != params->amp_model || o->bass != params->bass)
            dirty |= DF_TONE0;
        if (o->amp_model != params->amp_model || o->mid != params->mid)
            dirty |= DF_TONE1;
        if (o->amp_model != params->amp_model ||
            o->treble != params->treble)
            dirty |= DF_TONE2;
        if (o->eq_low != params->eq_low) dirty |= DF_EQ0;
        if (o->eq_mid != params->eq_mid) dirty |= DF_EQ1;
        if (o->eq_high != params->eq_high ||
            o->output_profile != params->output_profile)
            dirty |= DF_EQ2;
        if (o->cab_model != params->cab_model) dirty |= DF_CAB;
        if (o->split.amp_model != params->split.amp_model ||
            o->bass != params->bass)
            dirty |= DF_SPLIT_TONE0;
        if (o->split.amp_model != params->split.amp_model ||
            o->treble != params->treble)
            dirty |= DF_SPLIT_TONE1;
        if (o->split.cab_model != params->split.cab_model)
            dirty |= DF_SPLIT_CAB | PC_SPLIT_CAB_LP;
        if (o->split.eq_mid != params->split.eq_mid)
            dirty |= DF_SPLIT_EQ;
        if (o->input_gain != params->input_gain) dirty |= PC_IN_GAIN;
        if (o->gate != params->gate) dirty |= PC_GATE;
        if (o->comp != params->comp) dirty |= PC_COMP;
        if (o->drive_model != params->drive_model ||
            o->drive != params->drive ||
            o->amp_model != params->amp_model)
            dirty |= PC_DRIVE;
        if (o->split.drive_model != params->split.drive_model ||
            o->split.drive != params->split.drive ||
            o->split.amp_model != params->split.amp_model)
            dirty |= PC_SPLIT_DRIVE;
        if (o->split.gate != params->split.gate)
            dirty |= PC_SPLIT_GATE;
        if (o->split.comp != params->split.comp)
            dirty |= PC_SPLIT_COMP;
        if (o->split.drive2_model != params->split.drive2_model ||
            o->split.drive2 != params->split.drive2)
            dirty |= PC_SPLIT_DRIVE2;
        if (o->split.mod_rate != params->split.mod_rate)
            dirty |= PC_SPLIT_MOD;
        if (o->mod_rate != params->mod_rate) dirty |= PC_MOD;
    }
    fx->params = *params;
    /* Clamp every field: callers (UI, editor, fuzz, corrupt storage)
     * can never push the chain outside its designed ranges. */
    flip_fx_params_t *p = &fx->params;
    p->enabled &= FLIP_FX_ALL;
    p->drive_model = clamp_u8(p->drive_model, 0, FLIP_DRIVE_MODEL_COUNT - 1);
    p->input_gain = clamp_u8(p->input_gain, 0, 100);
    p->gate = clamp_u8(p->gate, 0, 100);
    p->comp = clamp_u8(p->comp, 0, 100);
    p->drive = clamp_u8(p->drive, 0, 100);
    p->bass = clamp_u8(p->bass, 0, 100);
    p->mid = clamp_u8(p->mid, 0, 100);
    p->treble = clamp_u8(p->treble, 0, 100);
    p->eq_low = clamp_u8(p->eq_low, 0, 100);
    p->eq_mid = clamp_u8(p->eq_mid, 0, 100);
    p->eq_high = clamp_u8(p->eq_high, 0, 100);
    p->delay_fb = clamp_u8(p->delay_fb, 0, 95);
    p->delay_mix = clamp_u8(p->delay_mix, 0, 100);
    p->reverb_mix = clamp_u8(p->reverb_mix, 0, 100);
    p->reverb_decay = clamp_u8(p->reverb_decay, 0, 100);
    p->master = clamp_u8(p->master, 0, 100);
    /* Normalize bool via byte read: a corrupt/storage-loaded struct may
     * hold a non-0/1 byte, and loading it as _Bool is UB. */
    p->dither = ((const uint8_t *)params)[offsetof(flip_fx_params_t, dither)] != 0;
    p->output_profile = clamp_u8(p->output_profile, 0, 2);
    p->delay_model = clamp_u8(p->delay_model, 0, FLIP_DELAY_MODEL_COUNT - 1);
    p->reverb_model = clamp_u8(p->reverb_model, 0, FLIP_REVERB_MODEL_COUNT - 1);
    p->amp_model = clamp_u8(p->amp_model, 0, FLIP_AMP_MODEL_COUNT - 1);
    p->mod_model = clamp_u8(p->mod_model, 0, FLIP_MOD_MODEL_COUNT - 1);
    p->mod_rate = clamp_u8(p->mod_rate, 0, 100);
    p->mod_depth = clamp_u8(p->mod_depth, 0, 100);
    p->mod_mix = clamp_u8(p->mod_mix, 0, 100);
    p->cab_model = clamp_u8(p->cab_model, 0, FLIP_CAB_MODEL_COUNT - 1);
    p->split.mode = clamp_u8(p->split.mode, 0, 3);
    p->split.mix = clamp_u8(p->split.mix, 0, 100);
    p->split.drive_model = clamp_u8(p->split.drive_model, 0, FLIP_DRIVE_MODEL_COUNT - 1);
    p->split.drive = clamp_u8(p->split.drive, 0, 100);
    p->split.amp_model = clamp_u8(p->split.amp_model, 0, FLIP_AMP_MODEL_COUNT - 1);
    /* Split cab is voicing-only (no user IR on path B): the
     * IR row index maps to the neutral guard voicing. */
    p->split.cab_model = clamp_u8(p->split.cab_model, 0, FLIP_CAB_MODEL_COUNT - 1);
    p->split.gate_on = clamp_u8(p->split.gate_on, 0, 1);
    p->split.gate = clamp_u8(p->split.gate, 0, 100);
    p->split.comp_on = clamp_u8(p->split.comp_on, 0, 1);
    p->split.comp = clamp_u8(p->split.comp, 0, 100);
    p->split.drive2_on = clamp_u8(p->split.drive2_on, 0, 1);
    p->split.drive2_model = clamp_u8(p->split.drive2_model, 0, FLIP_DRIVE_MODEL_COUNT - 1);
    p->split.drive2 = clamp_u8(p->split.drive2, 0, 100);
    p->split.eq_mid = clamp_u8(p->split.eq_mid, 0, 100);
    p->split.mod_model = clamp_u8(p->split.mod_model, 0, FLIP_SPLIT_MOD_COUNT - 1);
    p->split.mod_rate = clamp_u8(p->split.mod_rate, 0, 100);
    p->split.mod_depth = clamp_u8(p->split.mod_depth, 0, 100);
    {   /* Validate slot order is a permutation of 0..7, else default. */
        uint8_t seen = 0;
        bool ok = true;
        for (int i = 0; i < 8; i++) {
            if (p->order[i] > 7 || (seen & (1u << p->order[i]))) ok = false;
            else seen |= (uint8_t)(1u << p->order[i]);
        }
        if (!ok) {
            static const uint8_t def[8] = {0,1,2,3,4,5,6,7};
            memcpy(p->order, def, 8);
        }
    }
    uint32_t ms = params->delay_ms;
    if (ms < 30) ms = 30;
    if (ms > FLIP_FX_DELAY_MAX_MS) ms = FLIP_FX_DELAY_MAX_MS;
    fx->params.delay_ms = (uint16_t)ms;
    fx->delay_len = (ms * 44118u) / 1000u;
    if (fx->delay_len >= FLIP_FX_DELAY_SAMPLES)
        fx->delay_len = FLIP_FX_DELAY_SAMPLES - 1;
    design_filters(fx, dirty);
    precompute_coefs(fx, dirty);
    if (dirty & DF_CAB)
        design_cab(fx); /* taps follow cab_model only */
    fx->coefs_valid = true;
    /* Harmonizer: clamps its own config; mirror the clamped
     * values back so params never claim an out-of-range mode. */
    flip_pitch_set_params(&fx->pitch, &p->pitch);
    p->pitch = fx->pitch.cfg;
}

int flip_fx_load_ir(flip_fx_chain_t *fx, const int16_t *taps, uint32_t len)
{
    if (!fx || !taps || len == 0 || len > FLIP_IR_MAX_TAPS) return -1;
    int32_t sum_abs = 0;   /* <= 256*32768, fits int32 */
    for (uint32_t i = 0; i < len; i++)
        sum_abs += taps[i] < 0 ? -(int32_t)taps[i] : taps[i];
    if (sum_abs == 0) return -1; /* silent IR rejected, old kept */
    /* Gain-stage: sum|taps| <= 2.0 (Q15) so a hot IR cannot
     * explode the wide path; quiet IRs are left as authored. */
    for (uint32_t i = 0; i < len; i++) {
        int32_t v = taps[i];
        /* |v|*65536 <= 2^31 fits int32 (v=-32768 gives
         * INT32_MIN exactly); multiply, not shift: left
         * shift of a negative is UB (UBSan, split/16). */
        if (sum_abs > 65536) v = (v * 65536) / sum_abs;
        fx->ir_taps[i] = (int16_t)v;
    }
    fx->ir_len = (uint16_t)len;
    for (int c = 0; c < 2; c++) {
        memset(fx->ch[c].cab_hist, 0, sizeof(fx->ch[c].cab_hist));
        fx->ch[c].cab_pos = 0;
    }
    return 0;
}
void flip_fx_clear_ir(flip_fx_chain_t *fx)
{
    if (!fx) return;
    fx->ir_len = 0;
    for (int c = 0; c < 2; c++) {
        memset(fx->ch[c].cab_hist, 0, sizeof(fx->ch[c].cab_hist));
        fx->ch[c].cab_pos = 0;
    }
}
uint16_t flip_fx_ir_len(const flip_fx_chain_t *fx)
{
    return fx ? fx->ir_len : 0;
}

void flip_fx_init(flip_fx_chain_t *fx, const flip_fx_params_t *params)
{
    if (!fx) return;
    memset(fx, 0, sizeof(*fx));
    if (!params) {
        static const flip_fx_params_t safe_default = {
            .enabled = FLIP_FX_ALL, .input_gain = 50, .bass = 50, .mid = 50,
            .treble = 50, .eq_low = 50, .eq_mid = 50, .eq_high = 50,
            .delay_ms = 380, .master = 80,
            .pitch = { 0, FLIP_PITCH_OCT_UP, 50, 0,
                       FLIP_PITCH_SCALE_MAJOR, 0, -2 }
        };
        params = &safe_default;
    }
    fx->rng = 0x12345678u;
    fx->obi_rng = 0x2A6F3659u;
    fx->obi_f = fx->obi_f_target = 200000;
    for (int c = 0; c < 2; c++) {
        fx->ch[c].gate_gain = FLIP_Q21_ONE;
        fx->ch[c].comp_gain = FLIP_Q21_ONE;
    }
    fx->split_gate_gain = FLIP_Q21_ONE;
    fx->split_comp_gain = FLIP_Q21_ONE;
    flip_pitch_init(&fx->pitch, &params->pitch);
    fx->geq.enabled = true; /* flat until app loads stored EQ */
    design_geq(fx);
    flip_fx_set_params(fx, params); /* coefs_valid=false: full design */
    fx->smooth_master = fx->coef_master;
    fx->smooth_dly_mix = fx->coef_dly_mix;
    fx->smooth_rev_mix = fx->coef_rev_mix;
    fx->fade_pos = FLIP_FX_FADE_SAMPLES;
}

void flip_fx_preset_switch(flip_fx_chain_t *fx,
                           const flip_fx_params_t *params)
{
    if (!fx || !params) return;
    /* Snapshot the outgoing tails before params/coefs change.
     * Only a hard disable needs spillover: a still-enabled
     * delay/reverb keeps its buffer and feedback running under
     * the new mix (smoothed), which already spills. */
    bool old_dly = (fx->params.enabled & FLIP_FX_DELAY) &&
                   fx->coef_dly_mix > 0;
    bool old_rev = (fx->params.enabled & FLIP_FX_REVERB) &&
                   fx->coef_rev_mix > 0;
    int32_t dly_mix = fx->coef_dly_mix, dly_fb = fx->coef_dly_fb;
    uint32_t dly_len = fx->delay_len;
    int32_t rev_mix = fx->coef_rev_mix, rev_fb = fx->coef_rev_fb;
    int32_t rev_damp = fx->coef_rev_damp;
    flip_fx_set_params(fx, params);
    if (old_dly && !(fx->params.enabled & FLIP_FX_DELAY)) {
        fx->spill_dly_mix = dly_mix;
        fx->spill_dly_fb = dly_fb;
        fx->spill_dly_len = dly_len;
        fx->spill_dly_left = FLIP_FX_SPILL_SAMPLES;
    } else if (fx->params.enabled & FLIP_FX_DELAY) {
        fx->spill_dly_left = 0; /* live delay owns the line again */
    }
    if (old_rev && !(fx->params.enabled & FLIP_FX_REVERB)) {
        fx->spill_rev_mix = rev_mix;
        fx->spill_rev_fb = rev_fb;
        fx->spill_rev_damp = rev_damp;
        fx->spill_rev_left = FLIP_FX_SPILL_SAMPLES;
    } else if (fx->params.enabled & FLIP_FX_REVERB) {
        fx->spill_rev_left = 0;
    }
    fx->fade_from[0] = fx->last_out[0];
    fx->fade_from[1] = fx->last_out[1];
    /* Retriggering mid-fade (rapid preset/scene scrolling,
     * MIDI PC storm) must not restart the blend at t=0:
     * switching faster than the 512-sample fade would pin
     * the output to the frozen pre-switch sample (measured
     * RMS collapse to ~17% of steady at one switch per
     * 32-frame block, tests/flip_switch_stress_test.c).
     * Restarting at the midpoint keeps the first sample
     * half-blended from the actual last output -- still no
     * step to the new sound -- while the live signal keeps
     * at least half weight however fast switches arrive.
     * An isolated switch (fade idle) keeps the full fade. */
    if (fx->fade_pos >= FLIP_FX_FADE_SAMPLES)
        fx->fade_pos = 0;
    else if (fx->fade_pos < FLIP_FX_FADE_SAMPLES / 2u)
        fx->fade_pos = FLIP_FX_FADE_SAMPLES / 2u;
}
bool flip_fx_spillover_active(const flip_fx_chain_t *fx)
{
    return fx && (fx->spill_dly_left > 0 || fx->spill_rev_left > 0);
}

void flip_fx_reset_tails(flip_fx_chain_t *fx)
{
    if (!fx) return;
    memset(fx->delay_buf, 0, sizeof(fx->delay_buf));
    memset(fx->comb_buf, 0, sizeof(fx->comb_buf));
    memset(fx->ap_buf, 0, sizeof(fx->ap_buf));
    memset(fx->mod_buf, 0, sizeof(fx->mod_buf));
    memset(fx->mod_ap_x, 0, sizeof(fx->mod_ap_x));
    memset(fx->mod_ap_y, 0, sizeof(fx->mod_ap_y));
    for (int i = 0; i < 4; i++) fx->comb_lp[i] = 0;
    fx->delay_lp = 0;
    fx->delay_env = 0;
    fx->delay_rev_pos = 0;
    fx->rev_swell_gain = 0;
    fx->rev_shimmer_lp = 0;
    fx->rev_shimmer_dc = 0;
    fx->drip_env = fx->drip_lp = fx->drip_bp = fx->drip_slow = 0;
    fx->obi_f = fx->obi_f_target = 200000;
    fx->obi_last_phase = 0;
    for (int c = 0; c < 2; c++) {
        fx->ch[c].drive_os_x1 = fx->ch[c].drive_os_x2 = 0;
        fx->ch[c].drive_os_sm = fx->ch[c].drive_os_sx = 0;
        fx->ch[c].drive_lp = 0;
        fx->ch[c].drive_hp_lp = 0;
        memset(fx->ch[c].cab_hist, 0, sizeof(fx->ch[c].cab_hist));
        fx->ch[c].cab_pos = 0;
    }
    for (int c = 0; c < 2; c++)
        for (int b = 0; b < FLIP_GEQ_BANDS; b++)
            fx->geq_biquad[c][b].s1 = fx->geq_biquad[c][b].s2 = 0;
    flip_pitch_reset(&fx->pitch);
    fx->split_gate_env = 0;
    fx->split_gate_gain = FLIP_Q21_ONE;
    fx->split_comp_env = 0;
    fx->split_comp_gain = FLIP_Q21_ONE;
    fx->split_drive2_lp = 0;
    fx->split_eq.s1 = fx->split_eq.s2 = 0;
    memset(fx->split_mod_state, 0, sizeof(fx->split_mod_state));
    fx->split_mod_phase = 0;
    fx->spill_dly_left = 0;
    fx->spill_rev_left = 0;
    fx->freeze_held = false;
    fx->freeze_captured = false;
    fx->freeze_gain = 0;
    fx->freeze_pos = 0;
    fx->freeze_lp[0] = fx->freeze_lp[1] = 0;
    fx->fade_pos = FLIP_FX_FADE_SAMPLES;
    fx->last_out[0] = fx->last_out[1] = 0;
    fx->smooth_master = fx->coef_master;
    fx->smooth_dly_mix = fx->coef_dly_mix;
    fx->smooth_rev_mix = fx->coef_rev_mix;
}

void flip_fx_set_pitch_note(flip_fx_chain_t *fx, uint8_t midi,
                            bool valid)
{
    if (fx) flip_pitch_set_note(&fx->pitch, midi, valid);
}
int flip_fx_pitch_semitones(const flip_fx_chain_t *fx)
{
    return fx ? fx->pitch.semitones : 0;
}
int flip_fx_pitch_note(const flip_fx_chain_t *fx)
{
    return fx ? fx->pitch.note_midi : -1;
}
bool flip_fx_pitch_note_valid(const flip_fx_chain_t *fx)
{
    return fx && fx->pitch.note_valid;
}

uint16_t flip_fx_tap_tempo(flip_fx_chain_t *fx, uint32_t now_ms)
{
    if (!fx) return 0;
    if (fx->last_tap_ms != 0) {
        uint32_t interval = now_ms - fx->last_tap_ms;
        if (interval >= 30 && interval <= 2000) {
            flip_fx_params_t p = fx->params;
            p.delay_ms = (uint16_t)(interval > FLIP_FX_DELAY_MAX_MS
                                        ? FLIP_FX_DELAY_MAX_MS : interval);
            flip_fx_set_params(fx, &p);
        }
    }
    fx->last_tap_ms = now_ms;
    return fx->params.delay_ms;
}

/* ------------------------------------------------------------------ */
/* Dynamics + drive                                                   */
/* ------------------------------------------------------------------ */

static inline int32_t envelope(int32_t env, int32_t x, int attack_shift,
                        int release_shift)
{
    int32_t target = abs32(x);
    int shift = (target > env) ? attack_shift : release_shift;
    int64_t diff = (int64_t)target - (int64_t)env;
    int64_t next = (int64_t)env + (diff >> shift);
    if (next < 0) next = 0;
    if (next > INT32_MAX) next = INT32_MAX;
    return (int32_t)next;
}

static inline int32_t gate_process(flip_fx_chain_t *fx, int c, int32_t x)
{
    int32_t thr = fx->coef_gate_thr;
    fx->ch[c].gate_env = envelope(fx->ch[c].gate_env, x, 4, 11);
    int32_t target = (fx->ch[c].gate_env > thr) ? FLIP_Q21_ONE : 0;
    fx->ch[c].gate_gain += (target - fx->ch[c].gate_gain) >> 8;
    return mul_wide(x, fx->ch[c].gate_gain);
}

static inline int32_t comp_process(flip_fx_chain_t *fx, int c, int32_t x)
{
    int32_t thr = fx->coef_comp_thr;
    fx->ch[c].comp_env = envelope(fx->ch[c].comp_env, x, 5, 10);
    int32_t target = FLIP_Q21_ONE;
    if (fx->ch[c].comp_env > thr && fx->ch[c].comp_env > 0) {
        /* Blend toward thr/env by amount: simple soft-knee reduction. */
        /* 32-bit ratio: pre-shift both sides (env > thr here, so
         * ratio < 1.0; 11 bits of shift keeps >1e-3 accuracy and
         * avoids a 64-bit division libcall per sample). */
        int32_t ratio = (int32_t)(((uint32_t)thr << 10) /
                                  ((uint32_t)fx->ch[c].comp_env >> 11));
        if (ratio > FLIP_Q21_ONE) ratio = FLIP_Q21_ONE;
        /* Numerator <= ONE*100*4 < 2^31: 32-bit division,
         * no __divdi3 libcall in the audio path. */
        target = FLIP_Q21_ONE -
                 ((FLIP_Q21_ONE - ratio) * fx->params.comp * 4) / 500;
    }
    fx->ch[c].comp_gain += (target - fx->ch[c].comp_gain) >> 7;
    int32_t makeup = fx->coef_comp_makeup;
    return mul_wide(mul_wide(x, fx->ch[c].comp_gain), makeup);
}

/* Rational tanh approximation, input pre-clamped to +/-8:
 * f(x) = x(27+x^2)/(27+9x^2). Block I: the old form divided
 * in 64 bits -- a __divdi3 libcall per sample per channel on
 * pi32v2, where 32-bit division is a single instruction.
 * Two-step unsigned division recovers full Q21 precision:
 * ua = |num|>>10 (<= 32<<11), ub = den>>10 (>= 27<<11);
 * q1 = (ua<<11)/ub is f in Q11, the remainder step adds the
 * low 10 bits. Truncating num/den by 10 bits costs <1 Q15 LSB
 * at the output (host-pinned against the double formula). */
static inline int32_t soft_shape(int32_t x)
{
    const int32_t lim = 8 << 21;
    if (x > lim) x = lim;
    if (x < -lim) x = -lim;
    /* Bounded operands (|x|<=8): mul_nc, no clamp checks in
     * the multiplies. The explicit +/-32 clamps on num/den
     * preserve the legacy voicing exactly: the old mul_wide
     * form clamped num and the 9x^2 term to WIDE_MAX, so the
     * shape saturates near 0.54..1.0 instead of following
     * the rational curve to 1.21 at x=8. Factory level trims are tuned to
     * the clamped curve; do not "fix" it silently. */
    int32_t x2 = mul_nc(x, x);                         /* 0..64 */
    if (x2 > WIDE_MAX) x2 = WIDE_MAX;   /* legacy mul_wide clamp */
    int32_t num = mul_nc(x, (27 << 21) + x2);
    int32_t den_term = mul_nc(x2, 9 << 21);
    if (num > WIDE_MAX) num = WIDE_MAX;
    if (num < -WIDE_MAX) num = -WIDE_MAX;
    if (den_term > WIDE_MAX) den_term = WIDE_MAX;
    int32_t den = (27 << 21) + den_term;  /* 27..59, not clamped */
    uint32_t ua = (uint32_t)(num < 0 ? -num : num) >> 10;
    uint32_t ub = (uint32_t)den >> 10;
    uint32_t scaled = ua << 11;               /* <= 1.34e8, fits u32 */
    uint32_t q = scaled / ub;                 /* f in Q11 */
    uint32_t r = scaled - q * ub;
    q = (q << 10) + ((r << 10) / ub);         /* f in Q21 */
    return num < 0 ? -(int32_t)q : (int32_t)q;
}

/* 2x-oversampled saturation (block I anti-aliasing). The
 * gained signal is interpolated at the midpoint between the
 * previous and current sample (3-point Lagrange through
 * x[n-2], x[n-1], x[n] evaluated at n-1/2: weights
 * -1/8, 3/4, 3/8), shaped at 88.2 kHz, and decimated with
 * the [1 2 1]/4 kernel (null at fs, so fold-down images
 * near fs are strongly attenuated). Output is delayed one
 * sample (23 us, inaudible next to the cab FIR). Measured
 * alias suppression vs the old 1x path: 6-14 dB depending
 * on pitch/gain (docs/dsp-quality.md). Cost: one extra
 * soft_shape per channel -- paid for by the 32-bit-division
 * soft_shape above (no more __divdi3 in the audio path). */
static inline int32_t drive_process(flip_fx_chain_t *fx, int c, int32_t x)
{
    /* Pre-drive bass trim (tape/treble/preamp voicings): blend
     * toward the one-pole high-passed signal. coef 0 for the
     * legacy models = bit-identical legacy path. */
    if (fx->coef_drive_hp) {
        fx->ch[c].drive_hp_lp = add_wide(fx->ch[c].drive_hp_lp,
            mul_wide(add_wide(x, -fx->ch[c].drive_hp_lp), 41943));
        int32_t hp_sig = add_wide(x, -fx->ch[c].drive_hp_lp);
        x = add_wide(x, mul_wide(add_wide(hp_sig, -x),
                                 fx->coef_drive_hp));
    }
    int32_t u = add_wide(mul_wide(x, fx->coef_drive_gain),
                         fx->coef_drive_bias);
    if (fx->relieve) {
        /* Relieve: 1x saturation, one soft_shape instead of
         * two + interpolation/decimation. Same gain/bias/
         * level voicing; aliasing returns (the documented
         * trade), no effect is disabled. Keep the oversample
         * state tracking so un-relieving does not click. */
        fx->ch[c].drive_os_x2 = fx->ch[c].drive_os_x1;
        fx->ch[c].drive_os_x1 = u;
        int32_t y1 = soft_shape(u);
        fx->ch[c].drive_os_sm = fx->ch[c].drive_os_sx = y1;
        y1 = add_wide(y1, -mul_wide(fx->coef_drive_bias, Q21_0_6));
        fx->ch[c].drive_lp = add_wide(fx->ch[c].drive_lp,
            mul_wide(add_wide(y1, -fx->ch[c].drive_lp),
                     fx->coef_drive_lp));
        return mul_wide(fx->ch[c].drive_lp, fx->coef_drive_level);
    }
    int32_t mid = add_wide(
        add_wide(-(fx->ch[c].drive_os_x2 >> 3),
                 fx->ch[c].drive_os_x1 -
                     (fx->ch[c].drive_os_x1 >> 2)),
        (u >> 2) + (u >> 3));
    int32_t sm = soft_shape(mid);
    int32_t sx = soft_shape(u);
    int32_t y = (fx->ch[c].drive_os_sm >> 2) +
                (fx->ch[c].drive_os_sx >> 1) + (sm >> 2);
    fx->ch[c].drive_os_x2 = fx->ch[c].drive_os_x1;
    fx->ch[c].drive_os_x1 = u;
    fx->ch[c].drive_os_sm = sm;
    fx->ch[c].drive_os_sx = sx;
    y = add_wide(y, -mul_wide(fx->coef_drive_bias, Q21_0_6));
    /* Post-drive one-pole low-pass (fizz control). */
    fx->ch[c].drive_lp = add_wide(fx->ch[c].drive_lp,
        mul_wide(add_wide(y, -fx->ch[c].drive_lp), fx->coef_drive_lp));
    return mul_wide(fx->ch[c].drive_lp, fx->coef_drive_level);
}

/* ------------------------------------------------------------------ */
/* Modulation (MOD block)                                             */
/* ------------------------------------------------------------------ */

/* Parabolic sine, phase in turns (uint32 wrap), Q21 out -1..1.
 * Cheap and smooth enough for an LFO; no table, no libm. */
static inline int32_t lfo_sine(uint32_t phase)
{
    int32_t x = (int32_t)(phase >> 10); /* 0..2^22 */
    if (x >= (2 << 21)) x -= (4 << 21); /* -2..2 in Q21 */
    int32_t ax = x < 0 ? -x : x;
    int32_t y = mul_nc(x, (2 << 21) - ax); /* parabola peak 0.75 */
    y = add_wide(y, (y >> 2) + (y >> 4));    /* x1.328, no division */
    if (y > FLIP_Q21_ONE) y = FLIP_Q21_ONE;
    if (y < -FLIP_Q21_ONE) y = -FLIP_Q21_ONE;
    return y;
}

#define MOD_RING 1024u
static inline int32_t mod_process(flip_fx_chain_t *fx, int c,
                                  uint32_t i, int32_t x)
{
    const flip_fx_params_t *p = &fx->params;
    /* Stereo LFO: right channel a quarter turn behind. Phase is
     * derived from the block sample index so both channels agree
     * without advancing state twice. */
    uint32_t phase = fx->mod_phase + i * fx->coef_mod_inc +
                     (c ? 0x40000000u : 0u);
    int32_t lfo = lfo_sine(phase); /* -1..1 Q21 */
    int32_t depth = fx->coef_mod_depth;
    int32_t mix = fx->coef_mod_mix;
    int32_t wet;
    if (p->mod_model == FLIP_MOD_TREMOLO) {
        int32_t g = FLIP_Q21_ONE -
            mul_nc(mul_nc(depth, FLIP_Q21_ONE + lfo), Q21_0_5);
        wet = mul_nc(x, g);
        return add_wide(mul_nc(x, FLIP_Q21_ONE - mix),
                        mul_nc(wet, mix));
    }
    if (p->mod_model == FLIP_MOD_PHASER) {
        /* 4 first-order allpasses, coefficient swept by LFO. */
        /* g in [0, 0.7] and every state is wide-clamped by
         * add_wide, so mul_nc products always fit int32. */
        int32_t g = Q21_0_35 + mul_nc(mul_nc(lfo, depth), Q21_0_35);
        wet = x;
        for (int s = 0; s < 4; s++) {
            int32_t y = add_wide(add_wide(-mul_nc(g, wet),
                                          fx->mod_ap_x[c][s]),
                                 mul_nc(g, fx->mod_ap_y[c][s]));
            fx->mod_ap_x[c][s] = wet;
            fx->mod_ap_y[c][s] = y;
            wet = y;
        }
        return add_wide(mul_nc(x, FLIP_Q21_ONE - mul_nc(mix, Q21_0_5)),
                        mul_nc(wet, mul_nc(mix, Q21_0_5)));
    }
    if (p->mod_model == FLIP_MOD_OBI_WAH) {
        /* Sample-and-hold wah: on each LFO phase wrap (RATE =
         * jumps/second; ~2 Hz tracks 120 BPM quarter notes) the
         * band-pass centre jumps to a random step from a fixed
         * musical ladder, gliding fast enough to chirp. Both
         * channels share the step (mono jump, stereo signal);
         * channel 0 advances the state. DEPTH = resonance/
         * sweep width, MIX = wet blend. Deterministic LCG:
         * same seed at init, renders are reproducible. */
        if (c == 0) {
            uint32_t ph = fx->mod_phase + i * fx->coef_mod_inc;
            if (ph < fx->obi_last_phase) {
                static const int32_t ladder[8] = {
                    90000, 140000, 200000, 280000,
                    380000, 500000, 640000, 800000
                }; /* f = 2*pi*fc/fs, fc ~300 Hz..2.7 kHz */
                fx->obi_rng = fx->obi_rng * 1664525u + 1013904223u;
                fx->obi_f_target =
                    ladder[(fx->obi_rng >> 24) & 7u];
            }
            fx->obi_last_phase = ph;
            fx->obi_f += (fx->obi_f_target - fx->obi_f) >> 6;
            if (fx->obi_f == 0) fx->obi_f = fx->obi_f_target;
        }
        int32_t f = fx->obi_f ? fx->obi_f : 200000;
        /* Depth scales how far the step travels from centre. */
        f = 200000 + mul_wide(add_wide(f, -200000),
                              Q21_0_25 + mul_wide(depth, 1572864));
        int32_t damp = FLIP_Q21_ONE -
            mul_wide(depth, 1782579); /* 1.0..0.15: depth=resonance */
        int32_t lp = fx->mod_ap_x[c][0];
        int32_t bp = fx->mod_ap_x[c][1];
        int32_t hpv = add_wide(add_wide(x, -lp),
                               -mul_wide(bp, damp));
        bp = add_wide(bp, mul_wide(f, hpv));
        lp = add_wide(lp, mul_wide(f, bp));
        fx->mod_ap_x[c][0] = lp;
        fx->mod_ap_x[c][1] = bp;
        wet = mul_wide(bp, Q21_0_85);
        return add_wide(mul_wide(x, FLIP_Q21_ONE - mix),
                        mul_wide(wet, mix));
    }
    if (p->mod_model == FLIP_MOD_AUTO_WAH) {
        /* Envelope-followed state-variable band-pass. State
         * reuses the phaser allpass slots (lp/bp/env), which
         * reset_tails already clears. DEPTH = sweep amount,
         * RATE = envelope release speed, MIX = wet blend. */
        int32_t env = fx->mod_ap_x[c][2];
        int32_t target = abs32(x);
        int rel = 12 - (p->mod_rate >> 4);   /* 12..6 */
        env += (target > env) ? ((target - env) >> 4)
                              : ((target - env) >> rel);
        if (env < 0) env = 0;
        fx->mod_ap_x[c][2] = env;
        int32_t env_n = env > FLIP_Q21_ONE ? FLIP_Q21_ONE : env;
        /* f = 2*pi*fc/fs, fc ~250 Hz + up to ~1.6 kHz sweep. */
        int32_t f = 75497 + mul_wide(mul_wide(env_n, depth), 482344);
        int32_t lp = fx->mod_ap_x[c][0];
        int32_t bp = fx->mod_ap_x[c][1];
        int32_t hp = add_wide(add_wide(x, -lp),
                              -mul_wide(bp, 629146)); /* damp 0.3 */
        bp = add_wide(bp, mul_wide(f, hp));
        lp = add_wide(lp, mul_wide(f, bp));
        fx->mod_ap_x[c][0] = lp;
        fx->mod_ap_x[c][1] = bp;
        wet = mul_wide(bp, Q21_0_7);
        return add_wide(mul_wide(x, FLIP_Q21_ONE - mix),
                        mul_wide(wet, mix));
    }
    if (p->mod_model == FLIP_MOD_RING_MOD) {
        /* Ring modulator (SFX set, original): the LFO phase
         * scaled x96 is the carrier, so RATE sweeps it
         * ~4.8 Hz (slow tremolo-like) to ~768 Hz (metallic
         * sidebands) on the same exponential knob; right
         * channel carrier is a quarter turn behind, so the
         * sidebands image differently per side. DEPTH is the
         * modulation amount: wet = x*((1-depth)+depth*carrier),
         * full depth suppresses the fundamental. Stateless. */
        uint32_t cphase = (fx->mod_phase +
                           i * fx->coef_mod_inc) * 96u +
                          (c ? 0x40000000u : 0u);
        /* lfo_sine is a unipolar bump (0..1); the difference
         * against its half-turn shift is the bipolar carrier
         * (zero mean, fundamental-dominant, a little 3rd
         * harmonic clang). Without this the DC term would
         * leak the fundamental straight through. */
        int32_t carrier = add_wide(lfo_sine(cphase),
                                   -lfo_sine(cphase +
                                             0x80000000u));
        int32_t g = add_wide(FLIP_Q21_ONE - depth,
                             mul_wide(depth, carrier));
        wet = mul_wide(x, g);
        return add_wide(mul_wide(x, FLIP_Q21_ONE - mix),
                        mul_wide(wet, mix));
    }
    if (p->mod_model == FLIP_MOD_BITCRUSHER) {
        /* Bitcrusher (SFX set, original): RATE = sample hold
         * length 1..64 samples (rate reduction, quadratic knob
         * so the musical end gets the travel), DEPTH = bit
         * reduction 16 -> 2 bits (symmetric magnitude
         * quantization, no DC bias). State reuses the phaser
         * slots (held sample / hold counter); a stale counter
         * from another model is clamped back into range.
         * Silence in stays silence out. */
        int32_t hold = 1 + (int32_t)p->mod_rate *
                           (int32_t)p->mod_rate / 157;
        int shift = 5 + (int)p->mod_depth * 14 / 100; /* 5..19 */
        int32_t count = fx->mod_ap_x[c][1];
        if (count < 0 || count > 63) count = 0;
        if (count == 0) {
            int32_t mag = abs32(x);
            int32_t q = ((mag + (1 << (shift - 1))) >> shift)
                        << shift;
            fx->mod_ap_x[c][0] = x < 0 ? -q : q;
            count = hold - 1;
        } else {
            count--;
        }
        fx->mod_ap_x[c][1] = count;
        wet = fx->mod_ap_x[c][0];
        return add_wide(mul_wide(x, FLIP_Q21_ONE - mix),
                        mul_wide(wet, mix));
    }
    if (p->mod_model == FLIP_MOD_SLICER) {
        /* Slicer (SFX set, original): 8-step rhythmic gate,
         * one pattern cycle per LFO period (RATE ~2 Hz puts
         * 16 steps/s under the fingers; both channels share
         * the step so the rhythm stays coherent). DEPTH is
         * gate depth: closed steps fall to (1-depth), full
         * depth is a hard chop. Gain is one-pole smoothed
         * (~64 samples) so steps chirp instead of clicking;
         * state reuses a phaser slot. */
        static const int32_t pattern[8] = {
            FLIP_Q21_ONE, 0, Q21_0_7, 0,
            FLIP_Q21_ONE, Q21_0_35, 0, Q21_0_85
        };
        uint32_t step = (fx->mod_phase +
                         i * fx->coef_mod_inc) >> 29;
        int32_t target = add_wide(FLIP_Q21_ONE - depth,
                                  mul_wide(depth, pattern[step]));
        int32_t g = fx->mod_ap_x[c][0];
        if (g < 0 || g > FLIP_Q21_ONE) g = target;
        g += (target - g) >> 6;
        fx->mod_ap_x[c][0] = g;
        wet = mul_wide(x, g);
        return add_wide(mul_wide(x, FLIP_Q21_ONE - mix),
                        mul_wide(wet, mix));
    }
    if (p->mod_model == FLIP_MOD_LOFI_RADIO) {
        /* Lo-fi radio (SFX set, original): one-pole low-pass
         * cascaded with a one-pole high-pass (subtract the
         * slow tracker) makes a small-speaker band; RATE
         * tunes the top of the band ~300 Hz..3.4 kHz
         * (quadratic knob), DEPTH adds soft saturation gain
         * plus mild quantization (16 -> 9 bits). No added
         * hiss: silence in stays silence out. State reuses
         * the phaser slots (lp / hp tracker); stale state
         * outside +-2.0 is dropped instead of thumping. */
        int32_t lp = fx->mod_ap_x[c][0];
        int32_t hp_lp = fx->mod_ap_x[c][1];
        if (lp > 2 * FLIP_Q21_ONE || lp < -2 * FLIP_Q21_ONE)
            lp = 0;
        if (hp_lp > 2 * FLIP_Q21_ONE ||
            hp_lp < -2 * FLIP_Q21_ONE)
            hp_lp = 0;
        int32_t k_lp = 90000 + (int32_t)p->mod_rate *
                               (int32_t)p->mod_rate * 92;
        lp = add_wide(lp, mul_wide(add_wide(x, -lp), k_lp));
        hp_lp = add_wide(hp_lp,
                         mul_wide(add_wide(lp, -hp_lp), 62915));
        fx->mod_ap_x[c][0] = lp;
        fx->mod_ap_x[c][1] = hp_lp;
        int32_t band = add_wide(lp, -hp_lp);
        int32_t driven = mul_wide(band,
                                  FLIP_Q21_ONE + (depth << 1));
        int32_t shaped = soft_shape(driven);
        int shift = 5 + (int)p->mod_depth * 7 / 100; /* 5..12 */
        int32_t mag = abs32(shaped);
        int32_t q = ((mag + (1 << (shift - 1))) >> shift)
                    << shift;
        wet = mul_wide(shaped < 0 ? -q : q, 2516582); /* x1.2 */
        return add_wide(mul_wide(x, FLIP_Q21_ONE - mix),
                        mul_wide(wet, mix));
    }
    /* CHORUS / FLANGER / VIBRATO / ROTARY: modulated fractional
     * delay. Chorus centre ~12 ms depth +-5 ms; flanger centre
     * ~2.5 ms depth +-2 ms with feedback for the comb sweep;
     * vibrato centre ~6.8 ms, full wet at MIX=100 (no dry
     * comb); rotary centre ~3.6 ms + feedback + amplitude LFO
     * in quadrature per channel (speaker rotation illusion). */
    bool flanger = p->mod_model == FLIP_MOD_FLANGER;
    bool vibrato = p->mod_model == FLIP_MOD_VIBRATO;
    bool rotary = p->mod_model == FLIP_MOD_ROTARY;
    bool doubler = p->mod_model == FLIP_MOD_DOUBLER;
    /* Doubler: ~17 ms centre, +-6 ms slow detune, channels in
     * quadrature (phase offset above) so the copy widens
     * instead of combing mono; dry stays dominant. */
    int32_t centre = flanger ? 110 : vibrato ? 300 : rotary ? 160
                     : doubler ? 750 : 530;
    int32_t swing_max = flanger ? 90 : vibrato ? 180 : rotary ? 70
                        : doubler ? 260 : 220;
    int32_t swing = mul_wide(depth, swing_max << 21);
    int32_t delay_q21 = (centre << 21) + mul_wide(lfo, swing);
    if (delay_q21 < (8 << 21)) delay_q21 = 8 << 21;
    if (delay_q21 > (1000 << 21)) delay_q21 = 1000 << 21;
    uint32_t d0 = (uint32_t)(delay_q21 >> 21);
    int32_t frac = delay_q21 & (FLIP_Q21_ONE - 1);
    uint32_t r0 = (fx->mod_pos + MOD_RING - d0) & (MOD_RING - 1);
    uint32_t r1 = (r0 + MOD_RING - 1) & (MOD_RING - 1);
    int32_t s0 = flip_q15_to_q21(fx->mod_buf[c][r0]);
    int32_t s1 = flip_q15_to_q21(fx->mod_buf[c][r1]);
    wet = add_wide(s0, mul_nc(add_wide(s1, -s0), frac));
    int32_t write = x;
    if (flanger)
        write = add_wide(x, mul_wide(wet, Q21_0_5));
    else if (rotary)
        write = add_wide(x, mul_wide(wet, Q21_0_35));
    fx->mod_buf[c][fx->mod_pos] = tail_store(
        flip_soft_ceiling(write, Q21_0_9, FLIP_Q21_ONE - 1));
    if (vibrato)
        return add_wide(mul_nc(x, FLIP_Q21_ONE - mix),
                        mul_nc(wet, mix));
    if (doubler)
        return add_wide(x, mul_nc(wet, mul_nc(mix, Q21_0_7)));
    int32_t out = add_wide(
        mul_nc(x, FLIP_Q21_ONE - mul_nc(mix, Q21_0_5)),
        mul_nc(wet, mul_nc(mix, Q21_0_5)));
    if (rotary) {
        /* Amplitude LFO opposite the delay sweep per channel
         * (phase already quadrature): depth-scaled tremolo. */
        int32_t g = FLIP_Q21_ONE -
            mul_nc(mul_nc(depth, FLIP_Q21_ONE - lfo), 419430);
        out = mul_nc(out, g);     /* up to 0.4 dip at full depth */
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* Cab, delay, reverb                                                 */
/* ------------------------------------------------------------------ */

static inline int32_t cab_process(flip_fx_chain_t *fx, int c, int32_t x)
{
    x = biquad_wide(&fx->ch[c].cab_hp, x);
    if (fx->cab_body_active)
        x = biquad_wide(&fx->ch[c].cab_body, x);
    /* History stored Q14 int16 (sat +-2.0): same POOL bytes
     * as the old int32[128], room for 256 IR taps. */
    int32_t xq = x >> 7;
    if (xq > 32767) xq = 32767;
    if (xq < -32768) xq = -32768;
    if (fx->params.cab_model == FLIP_CAB_IR && fx->ir_len > 0) {
        /* User IR: direct convolution, taps Q15 x hist Q14,
         * acc >> 14 back to Q21. <=256 taps stereo. */
        uint32_t len = fx->ir_len;
        if (fx->ch[c].cab_pos >= FLIP_IR_MAX_TAPS)
            fx->ch[c].cab_pos = 0;
        fx->ch[c].cab_hist[fx->ch[c].cab_pos] = (int16_t)xq;
        int64_t acc = 0;
        for (uint32_t i = 0; i < len; i++) {
            uint32_t a = fx->ch[c].cab_pos + FLIP_IR_MAX_TAPS - i;
            if (a >= FLIP_IR_MAX_TAPS) a -= FLIP_IR_MAX_TAPS;
            acc += (int64_t)fx->ir_taps[i] * fx->ch[c].cab_hist[a];
        }
        fx->ch[c].cab_pos = fx->ch[c].cab_pos + 1 == FLIP_IR_MAX_TAPS
                                ? 0 : fx->ch[c].cab_pos + 1;
        return biquad_wide(&fx->ch[c].cab_pres,
                           clamp_wide(acc >> 14));
    }
    if (fx->ch[c].cab_pos >= CAB_TAPS) fx->ch[c].cab_pos = 0;
    fx->ch[c].cab_hist[fx->ch[c].cab_pos] = (int16_t)xq;
    /* Taps are symmetric (windowed sinc): pair history samples so
     * 24 multiplies replace 48, and accumulate unshifted (one
     * final >>21). Rounding differs from per-tap shifts by <1 LSB
     * of Q21; voicing unchanged. */
    int64_t acc = 0;
    uint32_t a = fx->ch[c].cab_pos;                 /* newest */
    uint32_t b = a + 1 == CAB_TAPS ? 0 : a + 1;     /* oldest */
    for (int i = 0; i < CAB_TAPS / 2; i++) {
        acc += (int64_t)fx->cab_taps[i] *
               ((int64_t)fx->ch[c].cab_hist[a] + fx->ch[c].cab_hist[b]);
        a = a == 0 ? CAB_TAPS - 1 : a - 1;
        b = b + 1 == CAB_TAPS ? 0 : b + 1;
    }
    acc >>= 14; /* taps Q21 x hist Q14 -> Q21 */
    fx->ch[c].cab_pos = fx->ch[c].cab_pos + 1 == CAB_TAPS ? 0 : fx->ch[c].cab_pos + 1;
    return biquad_wide(&fx->ch[c].cab_pres, clamp_wide(acc));
}

static const uint16_t comb_len[4] = { 1557, 1617, 1491, 1422 };
static const uint16_t comb_off[4] = { 0, 1557, 1557 + 1617, 1557 + 1617 + 1491 };
static const uint16_t ap_len[2] = { 556, 441 };
static const uint16_t ap_off[2] = { 0, 556 };

/* Stereo Schroeder reverb in one pass: the old per-channel calls
 * each walked all 4 combs + 2 allpasses (channel 1 re-reading what
 * channel 0 wrote), doubling the tail cost in the ISR. Same math,
 * same state updates, computed once. */
static void reverb_process_stereo(flip_fx_chain_t *fx, int32_t in,
                                  int32_t *out_l, int32_t *out_r)
{
    int32_t fb = fx->coef_rev_fb;
    int64_t sum_l = 0, sum_r = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t pos = fx->comb_pos[i];
        int32_t out = flip_q15_to_q21(fx->comb_buf[comb_off[i] + pos]);
        fx->comb_lp[i] = add_wide(fx->comb_lp[i],
                                  mul_wide(out - fx->comb_lp[i],
                                           fx->coef_rev_damp));
        int32_t write = add_wide(mul_wide(in, Q21_0_25),
                                 mul_wide(fx->comb_lp[i], fb));
        fx->comb_buf[comb_off[i] + pos] = tail_store(
            flip_soft_ceiling(write, Q21_0_9, FLIP_Q21_ONE - 1));
        fx->comb_pos[i] = pos + 1 == comb_len[i] ? 0 : pos + 1;
        if ((i & 1) == 0) sum_l += out; else sum_r += out;
    }
    /* >>1, not /2: int64 division is a __divdi3 libcall. */
    int32_t y[2] = { clamp_wide(sum_l >> 1), clamp_wide(sum_r >> 1) };
    for (int i = 0; i < 2; i++) {
        uint32_t pos = fx->ap_pos[i];
        int32_t buf = flip_q15_to_q21(fx->ap_buf[ap_off[i] + pos]);
        int32_t write = add_wide(y[0], mul_wide(buf, Q21_0_5));
        fx->ap_buf[ap_off[i] + pos] = tail_store(
            flip_soft_ceiling(write, Q21_0_9, FLIP_Q21_ONE - 1));
        fx->ap_pos[i] = pos + 1 == ap_len[i] ? 0 : pos + 1;
        y[0] = add_wide(-y[0], buf);
        y[1] = add_wide(-y[1], buf);
    }
    *out_l = y[0];
    *out_r = y[1];
}

/* ------------------------------------------------------------------ */
/* Main block processing                                              */
/* ------------------------------------------------------------------ */

static inline int32_t dc_block(int32_t *x_prev, int32_t *y_prev, int32_t x)
{
    int32_t y = add_wide(add_wide(x, flip_q21_neg_sat(*x_prev)),
                         mul_wide(*y_prev, 2092558)); /* r = 0.9978 */
    *x_prev = x;
    *y_prev = y;
    return y;
}

static int32_t dither_tpdf(flip_fx_chain_t *fx)
{
    fx->rng = fx->rng * 1664525u + 1013904223u;
    int32_t a = (int32_t)((fx->rng >> 16) & 0x7F) - 64;
    fx->rng = fx->rng * 1664525u + 1013904223u;
    int32_t b = (int32_t)((fx->rng >> 16) & 0x7F) - 64;
    return (a + b) / 2;   /* Q21 units; 64 = 1 LSB of Q15 */
}

/* Delay-line read at a sample offset behind the write head.
 * Caller guarantees offset < FLIP_FX_DELAY_SAMPLES. */
static inline int32_t delay_read(const flip_fx_chain_t *fx,
                                 uint32_t offset)
{
    uint32_t r = fx->delay_pos + FLIP_FX_DELAY_SAMPLES - offset;
    if (r >= FLIP_FX_DELAY_SAMPLES) r -= FLIP_FX_DELAY_SAMPLES;
    return flip_q15_to_q21(fx->delay_buf[r]);
}

void flip_fx_freeze_set(flip_fx_chain_t *fx, bool held)
{
    if (!fx) return;
    if (held && !fx->freeze_held) {
        fx->freeze_pos = 0;      /* re-capture on each press */
        fx->freeze_captured = false;
        fx->freeze_lp[0] = fx->freeze_lp[1] = 0;
    }
    fx->freeze_held = held;
}
bool flip_fx_freeze_active(const flip_fx_chain_t *fx)
{
    return fx && (fx->freeze_held || fx->freeze_gain > 0);
}
void flip_fx_set_relieve(flip_fx_chain_t *fx, bool relieve)
{
    if (fx) fx->relieve = relieve;
}
void flip_fx_set_nam_insert(flip_fx_chain_t *fx, bool on)
{
    if (fx) fx->nam_insert = on;
}
bool flip_fx_relieve(const flip_fx_chain_t *fx)
{
    return fx && fx->relieve;
}

/* Freeze pad step, on the post-reverb/pre-master wet pair.
 * Capture: store FLIP_FX_FREEZE_FRAMES while held, live
 * signal passes untouched. Sustain: loop the capture with a
 * 512-frame crossfade at the wrap (mono capture, POOL),
 * one-pole smoothed, gain ramped to 0.7; live signal still
 * passes on top. Release: gain ramps to zero (~12 ms) and
 * the pad stops; no click, no stuck drone. */
static inline void freeze_process(flip_fx_chain_t *fx, int32_t wet[2])
{
    if (fx->freeze_held && !fx->freeze_captured) {
        int32_t mono = clamp_wide(((int64_t)wet[0] + wet[1]) >> 1);
        fx->freeze_buf[fx->freeze_pos] = tail_store(
            flip_soft_ceiling(mono, Q21_0_9, FLIP_Q21_ONE - 1));
        if (++fx->freeze_pos >= FLIP_FX_FREEZE_FRAMES) {
            fx->freeze_pos = 0;
            fx->freeze_captured = true;
        }
        return;
    }
    int32_t target = (fx->freeze_held && fx->freeze_captured)
                         ? 1468006 /* 0.7 Q21 */ : 0;
    if (fx->freeze_gain < target) {
        fx->freeze_gain += (target - fx->freeze_gain) >> 8;
        if (fx->freeze_gain < target &&
            target - fx->freeze_gain < 4096)
            fx->freeze_gain = target;
    } else if (fx->freeze_gain > target) {
        fx->freeze_gain -= (fx->freeze_gain - target) >> 7;
        if (fx->freeze_gain < 4096) fx->freeze_gain = 0;
    }
    if (!fx->freeze_captured || fx->freeze_gain == 0) return;
    uint32_t pos = fx->freeze_pos;
    int32_t s0 = flip_q15_to_q21(fx->freeze_buf[pos]);
    if (pos < 512u) {
        /* Crossfade with the loop tail at the wrap. */
        int32_t tail = flip_q15_to_q21(
            fx->freeze_buf[pos + FLIP_FX_FREEZE_FRAMES - 512u]);
        int32_t t = (int32_t)(pos << 12); /* 0..1 Q21 /512 */
        s0 = add_wide(mul_wide(tail, FLIP_Q21_ONE - t),
                      mul_wide(s0, t));
    }
    for (int c = 0; c < 2; c++) {
        fx->freeze_lp[c] = add_wide(fx->freeze_lp[c],
            mul_wide(add_wide(s0, -fx->freeze_lp[c]), Q21_0_25));
        wet[c] = add_wide(wet[c],
                          mul_wide(fx->freeze_lp[c],
                                   fx->freeze_gain));
    }
    fx->freeze_pos = pos + 1 >= FLIP_FX_FREEZE_FRAMES ? 0 : pos + 1;
}

void flip_fx_process(flip_fx_chain_t *fx,
                     const int16_t *in_l, const int16_t *in_r,
                     int16_t *out_l, int16_t *out_r,
                     uint32_t nframes)
{
    if (!fx || !out_l || !out_r) return;
    const flip_fx_params_t *p = &fx->params;
    int32_t in_gain = fx->coef_in_gain;
    int32_t dly_fb = fx->coef_dly_fb;
    /* Smoothed master/mixes: targets in coef_*, one-pole per
     * sample (~128-sample time constant) so preset loads and
     * expression sweeps ramp instead of stepping/clicking. */
    int32_t master = fx->smooth_master;
    int32_t dly_mix = fx->smooth_dly_mix;
    int32_t rev_mix = fx->smooth_rev_mix;

    for (uint32_t i = 0; i < nframes; i++) {
#define FLIP_SMOOTH(cur, target) do { \
            int32_t d_ = (target) - (cur); \
            int32_t st_ = d_ >> 7; \
            if (st_ == 0 && d_ != 0) st_ = d_ > 0 ? 1 : -1; \
            (cur) += st_; } while (0)
        FLIP_SMOOTH(master, fx->coef_master);
        FLIP_SMOOTH(dly_mix, fx->coef_dly_mix);
        FLIP_SMOOTH(rev_mix, fx->coef_rev_mix);
#undef FLIP_SMOOTH
        /* Harmonizer wet (mono, pre-chain): fed from the raw
         * mono input at input gain, added to both channels
         * after their DC blockers so gate/drive/amp process
         * dry+harmony together. Exactly 0 while off/faded, so
         * pitch-off renders stay bit-identical. */
        int32_t pitch_mono = 0;
        if (in_l && in_r)
            pitch_mono = ((int32_t)in_l[i] + in_r[i]) / 2;
        else if (in_l) pitch_mono = in_l[i];
        else if (in_r) pitch_mono = in_r[i];
        int32_t pitch_wet = 0;
        if (flip_pitch_idle(&fx->pitch))
            flip_pitch_feed(&fx->pitch, (int16_t)pitch_mono);
        else
            pitch_wet = flip_pitch_process(
                &fx->pitch,
                mul_wide(flip_q15_to_q21((int16_t)pitch_mono),
                         in_gain));
        int32_t wet[2];
        for (int c = 0; c < 2; c++) {
            const int16_t *in = (c == 0) ? in_l : in_r;
            int32_t x = in ? flip_q15_to_q21(in[i]) : 0;
            if (abs32(x) > fx->peak_in) fx->peak_in = abs32(x);

            x = mul_wide(x, in_gain);
            x = dc_block(&fx->ch[c].dc_in_x, &fx->ch[c].dc_in_y, x);
            if (flip_pitch_replaces_dry(p->pitch.mode) &&
                !flip_pitch_idle(&fx->pitch))
                x = mul_wide(x, flip_pitch_dry_gain_q21(&fx->pitch));
            if (pitch_wet) x = add_wide(x, pitch_wet);
            /* Slot graph: pre-tails modules run in preset order.
             * DELAY/REVERB live on the tails bus after the slots so
             * scene/preset changes never cut ambience. MOD slot is
             * reserved (bypass until the modulation feature lands). */
            for (int slot = 0; slot < 8; slot++) {
                switch (p->order[slot]) {
                case 0: if (p->enabled & FLIP_FX_GATE)
                                x = gate_process(fx, c, x);
                            break;
                case 1: if (p->enabled & FLIP_FX_COMP)
                                x = comp_process(fx, c, x);
                            break;
                case 2: if (!fx->nam_insert &&
                            (p->enabled & FLIP_FX_DRIVE))
                                x = drive_process(fx, c, x);
                            break;
                case 3: if (!fx->nam_insert &&
                            (p->enabled & FLIP_FX_AMP)) {
                            /* AMP block: tone stack + 3-band EQ. */
                            x = biquad_wide(&fx->ch[c].tone[0], x);
                            x = biquad_wide(&fx->ch[c].tone[1], x);
                            x = biquad_wide(&fx->ch[c].tone[2], x);
                            x = biquad_wide(&fx->ch[c].eq[0], x);
                            x = biquad_wide(&fx->ch[c].eq[1], x);
                            x = biquad_wide(&fx->ch[c].eq[2], x);
                        } break;
                case 4: if (p->enabled & FLIP_FX_MOD)
                                x = mod_process(fx, c, i, x);
                            break;
                case 5: if (p->enabled & FLIP_FX_CAB)
                                x = cab_process(fx, c, x);
                            break;
                default: break; /* MOD reserved, tails bus below */
                }
            }
            wet[c] = x;
        }
        if (p->enabled & FLIP_FX_MOD)
            fx->mod_pos = (fx->mod_pos + 1) & (MOD_RING - 1);

        /* Parallel split A/B lite: path B (mono drive -> tone
         * -> cab voicing) fed from the raw mono input at input
         * gain, mixed against the main chain before the tails
         * bus so delay/reverb hear the blend. Mode 0 skips
         * entirely (bit-identical legacy render). MIX blends
         * into both sides, LR crossfades the right side to
         * path B, WIDE adds path B in phase left / inverted
         * right for stereo width. 1x saturation (relieve-grade
         * aliasing on path B only) keeps the added cost at
         * ~1 soft_shape + 4 biquads + 2 one-poles per frame. */
        if (p->split.mode && !fx->nam_insert) {
            int32_t sx = mul_wide(flip_q15_to_q21((int16_t)pitch_mono),
                                  in_gain);
            sx = dc_block(&fx->split_dc_x, &fx->split_dc_y, sx);
            /* Duplicate GATE (split/16): main-stage recipe,
             * mono. Off = skipped, bit-identical. */
            if (p->split.gate_on) {
                fx->split_gate_env = envelope(fx->split_gate_env,
                                              sx, 4, 11);
                int32_t tgt = fx->split_gate_env >
                              fx->coef_split_gate_thr
                                  ? FLIP_Q21_ONE : 0;
                fx->split_gate_gain +=
                    (tgt - fx->split_gate_gain) >> 8;
                sx = mul_wide(sx, fx->split_gate_gain);
            }
            /* Duplicate COMP: same soft-knee recipe as main. */
            if (p->split.comp_on) {
                fx->split_comp_env = envelope(fx->split_comp_env,
                                              sx, 5, 10);
                int32_t thr = fx->coef_split_comp_thr;
                int32_t tgt = FLIP_Q21_ONE;
                if (fx->split_comp_env > thr &&
                    fx->split_comp_env > 0) {
                    int32_t ratio = (int32_t)(
                        ((uint32_t)thr << 10) /
                        ((uint32_t)fx->split_comp_env >> 11));
                    if (ratio > FLIP_Q21_ONE) ratio = FLIP_Q21_ONE;
                    tgt = FLIP_Q21_ONE -
                          ((FLIP_Q21_ONE - ratio) *
                           p->split.comp * 4) / 500;
                }
                fx->split_comp_gain +=
                    (tgt - fx->split_comp_gain) >> 7;
                sx = mul_wide(mul_wide(sx, fx->split_comp_gain),
                              fx->coef_split_comp_makeup);
            }
            int32_t u = add_wide(mul_wide(sx, fx->coef_split_gain),
                                 fx->coef_split_bias);
            int32_t y = soft_shape(u);
            y = add_wide(y, -mul_wide(fx->coef_split_bias, Q21_0_6));
            fx->split_lp = add_wide(fx->split_lp,
                mul_wide(add_wide(y, -fx->split_lp),
                         fx->coef_split_post_lp));
            y = mul_wide(fx->split_lp, fx->coef_split_level);
            /* Stacked duplicate DRIVE 2 (1x saturation, like
             * path B drive 1): a second pedal into the tone
             * stack. Off = skipped, bit-identical. */
            if (p->split.drive2_on) {
                int32_t u2 = add_wide(
                    mul_wide(y, fx->coef_split_drive2_gain),
                    fx->coef_split_drive2_bias);
                int32_t y2 = soft_shape(u2);
                y2 = add_wide(y2, -mul_wide(
                    fx->coef_split_drive2_bias, Q21_0_6));
                fx->split_drive2_lp = add_wide(
                    fx->split_drive2_lp,
                    mul_wide(add_wide(y2, -fx->split_drive2_lp),
                             fx->coef_split_drive2_lp));
                y = mul_wide(fx->split_drive2_lp,
                             fx->coef_split_drive2_level);
            }
            y = biquad_wide(&fx->split_tone[0], y);
            y = biquad_wide(&fx->split_tone[1], y);
            /* Duplicate EQ mid band; flat (50) = skipped. */
            if (p->split.eq_mid != 50)
                y = biquad_wide(&fx->split_eq, y);
            /* Duplicate lite MOD (no delay ring): tremolo LFO
             * gain, 2-stage phaser, envelope wah -- the three
             * main MOD models whose state is O(1). Chorus/
             * flanger/vibrato/rotary/doubler need the ring
             * (2 KiB mono) and stay main-only. Depth doubles
             * as mix so the block needs no extra knob/state. */
            if (p->split.mod_model) {
                int32_t depth = fx->coef_split_mod_depth;
                if (p->split.mod_model == FLIP_SPLIT_MOD_WAH) {
                    int32_t env = fx->split_mod_state[2];
                    int32_t tgt = abs32(y);
                    int rel = 12 - (p->split.mod_rate >> 4);
                    env += tgt > env ? ((tgt - env) >> 4)
                                     : ((tgt - env) >> rel);
                    if (env < 0) env = 0;
                    fx->split_mod_state[2] = env;
                    int32_t env_n = env > FLIP_Q21_ONE
                                        ? FLIP_Q21_ONE : env;
                    int32_t f = 75497 + mul_wide(
                        mul_wide(env_n, depth), 482344);
                    int32_t lp = fx->split_mod_state[0];
                    int32_t bp = fx->split_mod_state[1];
                    int32_t hpv = add_wide(add_wide(y, -lp),
                                           -mul_wide(bp, 629146));
                    bp = add_wide(bp, mul_wide(f, hpv));
                    lp = add_wide(lp, mul_wide(f, bp));
                    fx->split_mod_state[0] = lp;
                    fx->split_mod_state[1] = bp;
                    y = add_wide(mul_wide(y, FLIP_Q21_ONE - depth),
                                 mul_wide(mul_wide(bp, Q21_0_7),
                                          depth));
                } else {
                    int32_t lfo = lfo_sine(fx->split_mod_phase);
                    fx->split_mod_phase += fx->coef_split_mod_inc;
                    if (p->split.mod_model ==
                        FLIP_SPLIT_MOD_TREMOLO) {
                        int32_t g = FLIP_Q21_ONE - mul_nc(
                            mul_nc(depth, FLIP_Q21_ONE + lfo),
                            Q21_0_5);
                        y = add_wide(
                            mul_nc(y, FLIP_Q21_ONE - depth),
                            mul_nc(mul_nc(y, g), depth));
                    } else { /* PHASER, 2 allpass stages */
                        int32_t g = Q21_0_35 + mul_nc(
                            mul_nc(lfo, depth), Q21_0_35);
                        int32_t wet2 = y;
                        for (int stg = 0; stg < 2; stg++) {
                            int32_t yy = add_wide(
                                add_wide(-mul_nc(g, wet2),
                                         fx->split_mod_state[stg]),
                                mul_nc(g,
                                       fx->split_mod_state[2 + stg]));
                            fx->split_mod_state[stg] = wet2;
                            fx->split_mod_state[2 + stg] = yy;
                            wet2 = yy;
                        }
                        y = add_wide(
                            mul_nc(y, FLIP_Q21_ONE -
                                          mul_nc(depth, Q21_0_5)),
                            mul_nc(wet2, mul_nc(depth, Q21_0_5)));
                    }
                }
            }
            y = biquad_wide(&fx->split_cab_hp, y);
            y = biquad_wide(&fx->split_cab_pres, y);
            fx->split_cab_lp = add_wide(fx->split_cab_lp,
                mul_wide(add_wide(y, -fx->split_cab_lp),
                         fx->coef_split_cab_lp));
            int32_t sb = mul_wide(fx->split_cab_lp, fx->coef_split_mix);
            if (p->split.mode == 1) { /* MIX */
                wet[0] = add_wide(wet[0], sb);
                wet[1] = add_wide(wet[1], sb);
            } else if (p->split.mode == 2) { /* LR */
                wet[1] = add_wide(
                    mul_wide(wet[1],
                             add_wide(FLIP_Q21_ONE, -fx->coef_split_mix)),
                    sb);
            } else { /* WIDE */
                wet[0] = add_wide(wet[0], sb);
                wet[1] = add_wide(wet[1], -sb);
            }
        }

        /* Stereo delay from a mono line (ping-pong taps). */
        if (p->enabled & FLIP_FX_DELAY) {
            /* delay_pos and delay_len are both < DELAY_SAMPLES:
             * conditional subtract instead of per-sample modulo. */
            uint32_t read = fx->delay_pos + FLIP_FX_DELAY_SAMPLES -
                            fx->delay_len;
            if (read >= FLIP_FX_DELAY_SAMPLES)
                read -= FLIP_FX_DELAY_SAMPLES;
            uint32_t read_half = fx->delay_pos + FLIP_FX_DELAY_SAMPLES -
                                 fx->delay_len / 2;
            if (read_half >= FLIP_FX_DELAY_SAMPLES)
                read_half -= FLIP_FX_DELAY_SAMPLES;
            int32_t d = flip_q15_to_q21(fx->delay_buf[read]);
            int32_t d_half = flip_q15_to_q21(fx->delay_buf[read_half]);
            int32_t mono = clamp_wide(((int64_t)wet[0] + wet[1]) >> 1);
            int32_t fb_sig = d;
            if (p->delay_model == FLIP_DELAY_ANALOG ||
                p->delay_model == FLIP_DELAY_TAPE) {
                /* Dark feedback: one-pole in the loop; TAPE also
                 * saturates the recirculating signal. */
                int32_t k = p->delay_model == FLIP_DELAY_TAPE
                                ? Q21_0_35 : Q21_0_25;
                fx->delay_lp = add_wide(fx->delay_lp,
                    mul_wide(add_wide(d, -fx->delay_lp), k));
                fb_sig = fx->delay_lp;
                if (p->delay_model == FLIP_DELAY_TAPE)
                    fb_sig = soft_shape(mul_wide(fb_sig,
                                                 FLIP_Q21_ONE + Q21_0_5));
            }
            int32_t write = add_wide(mono, mul_wide(fb_sig, dly_fb));
            fx->delay_buf[fx->delay_pos] = tail_store(
                flip_soft_ceiling(write, Q21_0_9, FLIP_Q21_ONE - 1));
            fx->delay_pos = fx->delay_pos + 1 == FLIP_FX_DELAY_SAMPLES ? 0 : fx->delay_pos + 1;
            if (p->delay_model == FLIP_DELAY_PINGPONG) {
                wet[0] = add_wide(wet[0], mul_wide(d_half, dly_mix));
                wet[1] = add_wide(wet[1], mul_wide(d, dly_mix));
            } else if (p->delay_model == FLIP_DELAY_DIGITAL) {
                wet[0] = add_wide(wet[0], mul_wide(d, dly_mix));
                wet[1] = add_wide(wet[1],
                                  mul_wide(d_half, mul_wide(dly_mix, Q21_0_7)));
            } else if (p->delay_model == FLIP_DELAY_DUCKING) {
                /* Repeats duck under the dry signal: fast-attack,
                 * slow-release envelope on the mono input scales
                 * the return down while playing, blooms in gaps. */
                int32_t target = abs32(mono);
                fx->delay_env += (target > fx->delay_env)
                    ? ((target - fx->delay_env) >> 5)
                    : ((target - fx->delay_env) >> 12);
                if (fx->delay_env < 0) fx->delay_env = 0;
                int32_t env_n = fx->delay_env > FLIP_Q21_ONE
                                    ? FLIP_Q21_ONE : fx->delay_env;
                int32_t duck = FLIP_Q21_ONE -
                               mul_wide(env_n, 1782579); /* x0.85 */
                int32_t m = mul_wide(mul_wide(d, dly_mix), duck);
                wet[0] = add_wide(wet[0], m);
                wet[1] = add_wide(wet[1],
                                  mul_wide(m, Q21_0_85));
            } else if (p->delay_model == FLIP_DELAY_DOTTED) {
                /* Dotted-eighth feel: 3/4 tap left, full right. */
                int32_t d_3q = delay_read(
                    fx, fx->delay_len - fx->delay_len / 4);
                wet[0] = add_wide(wet[0], mul_wide(d_3q, dly_mix));
                wet[1] = add_wide(wet[1], mul_wide(d, dly_mix));
            } else if (p->delay_model == FLIP_DELAY_DUAL) {
                /* 1/2 + full taps summed on both sides, the
                 * half tap weighted opposite per channel. */
                int32_t ml = mul_wide(add_wide(
                    mul_wide(d_half, Q21_0_7), d), dly_mix);
                int32_t mr = mul_wide(add_wide(
                    d_half, mul_wide(d, Q21_0_7)), dly_mix);
                wet[0] = add_wide(wet[0], mul_wide(ml, Q21_0_7));
                wet[1] = add_wide(wet[1], mul_wide(mr, Q21_0_7));
            } else if (p->delay_model == FLIP_DELAY_REVERSE) {
                /* Previous segment played backwards. Segment is
                 * capped at half the line (two segments must
                 * coexist); a triangular edge fade hides the
                 * segment-boundary discontinuity. */
                uint32_t seg = fx->delay_len;
                if (seg > FLIP_FX_DELAY_SAMPLES / 2)
                    seg = FLIP_FX_DELAY_SAMPLES / 2;
                if (fx->delay_rev_pos >= seg) fx->delay_rev_pos = 0;
                uint32_t rp = fx->delay_rev_pos;
                int32_t rev = delay_read(fx, 2 * rp + 1);
                uint32_t edge = rp < seg - rp ? rp : seg - rp;
                uint32_t fade = seg / 8 + 1;
                /* (edge<<11)/fade <<10: Q21 gain, no overflow
                 * (edge < fade <= 2482) and no 64-bit division. */
                int32_t g = edge >= fade ? FLIP_Q21_ONE
                    : (int32_t)(((edge << 11) / fade) << 10);
                int32_t m = mul_wide(mul_wide(rev, dly_mix), g);
                wet[0] = add_wide(wet[0], m);
                wet[1] = add_wide(wet[1], mul_wide(m, Q21_0_85));
                fx->delay_rev_pos = rp + 1;
            } else if (p->delay_model == FLIP_DELAY_MODULATED) {
                /* Chorused repeats: read offset swept +-4 ms at
                 * ~0.7 Hz, opposite phase per channel, linearly
                 * interpolated so the sweep does not zipper. */
                fx->delay_mod_phase += 68100u;
                for (int c = 0; c < 2; c++) {
                    int32_t lfo = lfo_sine(fx->delay_mod_phase +
                        (c ? 0x80000000u : 0u));
                    /* Offset in samples + Q21 fraction kept
                     * separate: delay_len<<21 would overflow. */
                    int32_t delta = mul_wide(lfo, 180 << 21);
                    int32_t off_i = (int32_t)fx->delay_len +
                                    (delta >> 21);
                    if (off_i < 8) off_i = 8;
                    if (off_i > (int32_t)FLIP_FX_DELAY_SAMPLES - 2)
                        off_i = (int32_t)FLIP_FX_DELAY_SAMPLES - 2;
                    uint32_t off = (uint32_t)off_i;
                    int32_t frac = delta & (FLIP_Q21_ONE - 1);
                    int32_t s0 = delay_read(fx, off);
                    int32_t s1 = delay_read(fx, off + 1);
                    int32_t m = mul_wide(add_wide(s0,
                        mul_wide(add_wide(s1, -s0), frac)), dly_mix);
                    wet[c] = add_wide(wet[c], m);
                }
            } else { /* ANALOG/TAPE: mono return, darker */
                int32_t m = mul_wide(fx->delay_lp, dly_mix);
                wet[0] = add_wide(wet[0], m);
                wet[1] = add_wide(wet[1], m);
            }
        }

        /* Spillover delay: new preset disabled delay, old tail
         * recirculates on silence input at the old time/mix/
         * feedback, fading out over the last ~0.25 s. */
        if (!(p->enabled & FLIP_FX_DELAY) && fx->spill_dly_left > 0) {
            uint32_t len = fx->spill_dly_len;
            if (len == 0 || len >= FLIP_FX_DELAY_SAMPLES)
                len = FLIP_FX_DELAY_SAMPLES - 1;
            int32_t d = delay_read(fx, len);
            int32_t d_half = delay_read(fx, len / 2 + 1);
            fx->delay_buf[fx->delay_pos] = tail_store(
                flip_soft_ceiling(mul_wide(d, fx->spill_dly_fb),
                                  Q21_0_9, FLIP_Q21_ONE - 1));
            fx->delay_pos = fx->delay_pos + 1 == FLIP_FX_DELAY_SAMPLES
                                ? 0 : fx->delay_pos + 1;
            int32_t g = fx->spill_dly_left >= 11025u ? FLIP_Q21_ONE
                : (int32_t)((fx->spill_dly_left << 11) / 11025u << 10);
            int32_t m = mul_wide(mul_wide(d, fx->spill_dly_mix), g);
            wet[0] = add_wide(wet[0], m);
            wet[1] = add_wide(wet[1], add_wide(
                mul_wide(m, Q21_0_5),
                mul_wide(mul_wide(d_half, fx->spill_dly_mix),
                         mul_wide(g, Q21_0_5))));
            fx->spill_dly_left--;
        }

        /* Stereo reverb. */
        if (p->enabled & FLIP_FX_REVERB) {
            int32_t mono = clamp_wide(((int64_t)wet[0] + wet[1]) >> 1);
            int32_t rl, rr;
            reverb_process_stereo(fx, mono, &rl, &rr);
            if (p->reverb_model == FLIP_REVERB_SWELL) {
                /* Wet fades in under a sustained note (slow
                 * rise while input is present, faster fall in
                 * silence so the next note swells again). */
                if (abs32(mono) > (FLIP_Q21_ONE >> 5))
                    fx->rev_swell_gain +=
                        (FLIP_Q21_ONE - fx->rev_swell_gain) >> 13;
                else
                    fx->rev_swell_gain -= fx->rev_swell_gain >> 10;
                if (fx->rev_swell_gain < 0) fx->rev_swell_gain = 0;
                rl = mul_wide(rl, fx->rev_swell_gain);
                rr = mul_wide(rr, fx->rev_swell_gain);
            } else if (p->reverb_model == FLIP_REVERB_SHIMMER) {
                /* Octave sheen: full-wave rectified tail,
                 * low-passed, DC tracked out, blended over the
                 * normal tail. Not a true pitch shift (that
                 * needs a second delay line the budget does
                 * not have); honest approximation, documented. */
                int32_t rect = (abs32(rl) + abs32(rr)) >> 1;
                fx->rev_shimmer_lp = add_wide(fx->rev_shimmer_lp,
                    mul_wide(add_wide(rect, -fx->rev_shimmer_lp),
                             377487));        /* k = 0.18 */
                fx->rev_shimmer_dc = add_wide(fx->rev_shimmer_dc,
                    mul_wide(add_wide(fx->rev_shimmer_lp,
                                      -fx->rev_shimmer_dc),
                             20972));         /* k = 0.01 */
                int32_t sheen = mul_wide(add_wide(fx->rev_shimmer_lp,
                    -fx->rev_shimmer_dc), Q21_0_7);
                rl = add_wide(rl, sheen);
                rr = add_wide(rr, sheen);
            } else if (p->reverb_model == FLIP_REVERB_DRIP_SPRING) {
                /* Drip: a pick attack (fast envelope well above
                 * the slow envelope) excites a resonant band-
                 * pass ping; its centre glides down as the
                 * excitation decays, the classic spring "drip"
                 * chirp, summed over the spring-voiced tail. */
                int32_t a = abs32(mono);
                fx->drip_env += (a > fx->drip_env)
                    ? ((a - fx->drip_env) >> 3)
                    : ((a - fx->drip_env) >> 11);
                fx->drip_slow += (a - fx->drip_slow) >> 12;
                int32_t excite = fx->drip_env - fx->drip_slow;
                if (excite < 0) excite = 0;
                if (excite > FLIP_Q21_ONE) excite = FLIP_Q21_ONE;
                /* f: ~1.9 kHz fresh attack -> ~700 Hz decayed */
                int32_t f = 210000 + mul_wide(excite, 360000);
                int32_t hpv = add_wide(add_wide(mono, -fx->drip_lp),
                                       -mul_wide(fx->drip_bp, 209715));
                fx->drip_bp = add_wide(fx->drip_bp,
                                       mul_wide(f, hpv));
                fx->drip_lp = add_wide(fx->drip_lp,
                                       mul_wide(f, fx->drip_bp));
                int32_t drip = mul_wide(mul_wide(fx->drip_bp,
                                                 excite), Q21_0_85);
                rl = add_wide(rl, drip);
                rr = add_wide(rr, mul_wide(drip, Q21_0_85));
            } else if (p->reverb_model == FLIP_REVERB_CLOUD) {
                /* Extra-dark wet: one-pole over the summed
                 * tail blended back, on top of the longest
                 * feedback/damping voicing in precompute. */
                int32_t sum = clamp_wide(((int64_t)rl + rr) >> 1);
                fx->rev_shimmer_lp = add_wide(fx->rev_shimmer_lp,
                    mul_wide(add_wide(sum, -fx->rev_shimmer_lp),
                             Q21_0_25));
                rl = add_wide(mul_wide(rl, Q21_0_5),
                              fx->rev_shimmer_lp);
                rr = add_wide(mul_wide(rr, Q21_0_5),
                              fx->rev_shimmer_lp);
            }
            wet[0] = add_wide(wet[0], mul_wide(rl, rev_mix));
            wet[1] = add_wide(wet[1], mul_wide(rr, rev_mix));
        }

        /* Spillover reverb: same idea, old feedback/damping/
         * mix, silence input, final fade. */
        if (!(p->enabled & FLIP_FX_REVERB) && fx->spill_rev_left > 0) {
            int32_t keep_fb = fx->coef_rev_fb;
            int32_t keep_damp = fx->coef_rev_damp;
            fx->coef_rev_fb = fx->spill_rev_fb;
            fx->coef_rev_damp = fx->spill_rev_damp;
            int32_t rl, rr;
            reverb_process_stereo(fx, 0, &rl, &rr);
            fx->coef_rev_fb = keep_fb;
            fx->coef_rev_damp = keep_damp;
            int32_t g = fx->spill_rev_left >= 11025u ? FLIP_Q21_ONE
                : (int32_t)((fx->spill_rev_left << 11) / 11025u << 10);
            int32_t m = mul_wide(fx->spill_rev_mix, g);
            wet[0] = add_wide(wet[0], mul_wide(rl, m));
            wet[1] = add_wide(wet[1], mul_wide(rr, m));
            fx->spill_rev_left--;
        }

        /* Global EQ: post-reverb, pre-master. Bypassed entirely
         * when flat/disabled (bit-identical, zero cost). */
        if (fx->geq_active)
            for (int c = 0; c < 2; c++)
                for (int b = 0; b < FLIP_GEQ_BANDS; b++)
                    wet[c] = biquad_wide(&fx->geq_biquad[c][b], wet[c]);

        if (fx->freeze_held || fx->freeze_gain > 0)
            freeze_process(fx, wet);

        for (int c = 0; c < 2; c++) {
            int32_t x = mul_wide(wet[c], master);
            x = flip_soft_ceiling(x, Q21_0_85, FLIP_Q21_ONE - 1);
            x = dc_block(&fx->ch[c].dc_out_x, &fx->ch[c].dc_out_y, x);
            /* Gapless crossfade: blend from the frozen
             * pre-switch sample over FLIP_FX_FADE_SAMPLES. */
            if (fx->fade_pos < FLIP_FX_FADE_SAMPLES) {
                int32_t t = (int32_t)((fx->fade_pos << 13) /
                                      FLIP_FX_FADE_SAMPLES << 8);
                x = add_wide(mul_wide(fx->fade_from[c],
                                      FLIP_Q21_ONE - t),
                             mul_wide(x, t));
            }
            fx->last_out[c] = x;
            if (abs32(x) > fx->peak_out) fx->peak_out = abs32(x);
            if (p->dither) x = add_wide(x, dither_tpdf(fx));
            int16_t s = flip_q21_to_q15(x);
            if (c == 0) out_l[i] = s; else out_r[i] = s;
        }
        if (fx->fade_pos < FLIP_FX_FADE_SAMPLES) fx->fade_pos++;
    }
    fx->smooth_master = master;
    fx->smooth_dly_mix = dly_mix;
    fx->smooth_rev_mix = rev_mix;
    if (p->enabled & FLIP_FX_MOD)
        fx->mod_phase += nframes * fx->coef_mod_inc;
}
