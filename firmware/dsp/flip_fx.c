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
#define CAB_TAPS 48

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
    /* CHIME    */ { 1.05, 0.01, 0.95, 0.98, 170, -1.0,  700, -1.0, 4200,  2.5 },
    /* WARM     */ { 1.15, 0.03, 0.72, 0.97, 160,  2.5,  520,  1.0, 2600, -1.5 },
    /* JAZZ     */ { 1.00, 0.02, 0.65, 1.00, 150,  1.5,  480,  2.0, 2100, -3.0 },
    /* SURF     */ { 1.10, 0.01, 0.90, 0.97, 190, -0.5,  750, -2.0, 4000,  2.0 },
    /* EDGE     */ { 1.55, 0.05, 0.82, 0.93, 175,  0.5,  720,  1.8, 3300,  0.5 },
    /* BLUES    */ { 1.65, 0.09, 0.68, 0.92, 155,  2.0,  560,  2.2, 2500, -1.0 },
    /* STACK    */ { 2.30, 0.05, 0.88, 0.88, 210,  0.0, 1000,  3.0, 3900,  1.8 },
    /* GRIT     */ { 2.00, 0.12, 0.60, 0.90, 200, -1.0,  850,  1.0, 3000, -0.5 },
    /* SLUDGE   */ { 3.00, 0.16, 0.50, 0.82, 130,  3.5,  420,  1.5, 2200, -2.5 },
    /* THRASH   */ { 3.80, 0.04, 0.82, 0.78, 150,  1.0,  600, -4.0, 3800,  2.5 },
    /* TIGHT    */ { 3.20, 0.03, 0.90, 0.80, 230, -2.0,  800, -1.0, 3600,  1.5 },
    /* DOOM     */ { 2.80, 0.18, 0.45, 0.80, 120,  4.0,  380,  2.0, 1900, -3.0 },
    /* SOLO     */ { 2.90, 0.07, 0.78, 0.84, 185,  0.0, 1050,  4.0, 3400,  1.2 },
    /* ACOUSTIC */ { 0.90, 0.00, 0.98, 1.02, 140,  1.0,  900, -1.5, 5200,  2.0 },
};

/* Cab voicings, indexed by FLIP_CAB_*: high-pass corner, body
 * resonance peak, presence peak and FIR low-pass cutoff. Rows
 * 0..3 reproduce the original voicings exactly (body flat =
 * bypassed; IR row is the no-IR-loaded fallback guard). Rows
 * 4..20 are new original voicings. */
typedef struct {
    double hp_hz, body_hz, body_q, body_db;
    double pres_hz, pres_db, fir_hz;
} cab_voicing_t;
static const cab_voicing_t cab_voicing[FLIP_CAB_MODEL_COUNT] = {
    /* 2X12         */ {  85, 300, 1.0, 0.0, 2800, 3.0, 5600 },
    /* 1X12         */ { 110, 300, 1.0, 0.0, 2400, 1.5, 4800 },
    /* 4X12         */ {  70, 300, 1.0, 0.0, 3200, 4.0, 6200 },
    /* IR CUSTOM    */ {  85, 300, 1.0, 0.0, 2800, 3.0, 5600 },
    /* 1X10         */ { 130, 700, 1.2, 2.0, 2600, 1.0, 4400 },
    /* 2X10         */ { 105, 550, 1.0, 1.0, 3000, 2.5, 5200 },
    /* 4X10         */ {  80, 420, 0.9, 2.0, 2900, 2.0, 5000 },
    /* 1X15         */ {  60, 180, 0.8, 2.5, 2100, 0.5, 4200 },
    /* 2X15         */ {  55, 150, 0.8, 3.5, 2000, 0.0, 4000 },
    /* OPEN 1X12    */ {  95, 350, 1.0,-1.5, 2700, 2.0, 5400 },
    /* OPEN 2X12    */ {  80, 300, 0.9,-1.0, 3000, 3.0, 5800 },
    /* CLOSED 2X12  */ {  90, 240, 1.1, 2.0, 2600, 2.0, 5200 },
    /* VINTAGE 4X12 */ {  75, 220, 0.9, 1.5, 2500, 1.5, 4800 },
    /* MODERN 4X12  */ {  65, 200, 1.0, 1.0, 3400, 4.5, 6400 },
    /* BRIGHT 1X12  */ { 115, 600, 1.0, 0.0, 3600, 4.0, 6600 },
    /* DARK 2X12    */ {  85, 260, 1.0, 2.0, 2200, 0.0, 4400 },
    /* SCOOP 4X12   */ {  70, 180, 1.0, 3.0, 3300, 4.0, 6000 },
    /* MID 2X12     */ {  95, 800, 1.1, 3.0, 2700, 2.0, 5200 },
    /* SMALL 1X8    */ { 180, 900, 1.4, 3.0, 2400, 0.0, 3600 },
    /* SUB 2X12     */ {  50, 120, 0.8, 4.0, 2400, 1.0, 4800 },
    /* AIR 2X12     */ {  75, 320, 0.9,-0.5, 3800, 4.0, 7000 },
};

static void design_filters(flip_fx_chain_t *fx)
{
    const flip_fx_params_t *p = &fx->params;
    for (int c = 0; c < 2; c++) {
        /* Preserve filter state across redesigns to avoid clicks. */
        int32_t st[9][2];
        flip_biquad_t *all[9] = { &fx->ch[c].tone[0], &fx->ch[c].tone[1],
            &fx->ch[c].tone[2], &fx->ch[c].eq[0], &fx->ch[c].eq[1],
            &fx->ch[c].eq[2], &fx->ch[c].cab_hp, &fx->ch[c].cab_body,
            &fx->ch[c].cab_pres };
        for (int i = 0; i < 9; i++) { st[i][0] = all[i]->s1; st[i][1] = all[i]->s2; }

        /* Amp model voicing from the table (clamped in
         * set_params, so the index is always in range). */
        const amp_voicing_t *av = &amp_voicing[p->amp_model];
        biquad_design(&fx->ch[c].tone[0], BQ_LOWSHELF, av->bass_hz, 0.7,
                      knob_db(p->bass, 12.0) + av->bass_db);
        biquad_design(&fx->ch[c].tone[1], BQ_PEAKING, av->mid_hz, 0.8,
                      knob_db(p->mid, 12.0) + av->mid_db);
        biquad_design(&fx->ch[c].tone[2], BQ_HIGHSHELF, av->treb_hz, 0.7,
                      knob_db(p->treble, 12.0) + av->treb_db);
        biquad_design(&fx->ch[c].eq[0], BQ_LOWSHELF, 120.0, 0.9,
                      knob_db(p->eq_low, 15.0));
        biquad_design(&fx->ch[c].eq[1], BQ_PEAKING, 1000.0, 1.0,
                      knob_db(p->eq_mid, 15.0));
        /* Output profile voicing: amp/cab input is already dark,
         * mixer/PA gets presence; headphones flat. */
        double prof_db = (p->output_profile == 1) ? -4.0 :
                         (p->output_profile == 2) ? 2.0 : 0.0;
        biquad_design(&fx->ch[c].eq[2], BQ_HIGHSHELF, 6000.0, 0.9,
                      knob_db(p->eq_high, 15.0) + prof_db);
        /* Cab model voicing from the table. User IR replaces
         * the FIR; hp/body/presence stay as guard (body flat
         * for the legacy rows and the IR fallback). */
        const cab_voicing_t *cv = &cab_voicing[p->cab_model];
        fx->cab_body_active = cv->body_db != 0.0;
        biquad_design(&fx->ch[c].cab_hp, BQ_HIGHPASS, cv->hp_hz, 0.707, 0.0);
        biquad_design(&fx->ch[c].cab_body, BQ_PEAKING, cv->body_hz,
                      cv->body_q, cv->body_db);
        biquad_design(&fx->ch[c].cab_pres, BQ_PEAKING, cv->pres_hz, 1.1,
                      cv->pres_db);

        for (int i = 0; i < 9; i++) { all[i]->s1 = st[i][0]; all[i]->s2 = st[i][1]; }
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
    for (int c = 0; c < 2; c++)
        for (int b = 0; b < FLIP_GEQ_BANDS; b++) {
            int32_t s1 = fx->geq_biquad[c][b].s1;
            int32_t s2 = fx->geq_biquad[c][b].s2;
            biquad_design(&fx->geq_biquad[c][b], types[b],
                          (double)flip_geq_freq_hz[b], qs[b],
                          fx->geq.gain_x2[b] / 2.0);
            fx->geq_biquad[c][b].s1 = s1;
            fx->geq_biquad[c][b].s2 = s2;
        }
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

static void design_cab(flip_fx_chain_t *fx)
{
    double fc_hz = cab_voicing[fx->params.cab_model].fir_hz;
    const double fc = fc_hz / FS;
    double sum = 0.0;
    double taps[CAB_TAPS];
    for (int i = 0; i < CAB_TAPS; i++) {
        double n = (double)i - (CAB_TAPS - 1) / 2.0;
        double sinc = (n == 0.0) ? 2.0 * fc
                                 : sin(2.0 * 3.141592653589793 * fc * n) /
                                       (3.141592653589793 * n);
        double win = 0.54 - 0.46 * cos(2.0 * 3.141592653589793 * i /
                                       (CAB_TAPS - 1));
        taps[i] = sinc * win;
        sum += taps[i];
    }
    for (int i = 0; i < CAB_TAPS; i++)
        fx->cab_taps[i] = q21_of(taps[i] / sum);
}

static void precompute_coefs(flip_fx_chain_t *fx)
{
    const flip_fx_params_t *p = &fx->params;
    fx->coef_in_gain = q21_of(pow(2.0, ((double)p->input_gain - 50.0) / 25.0));
    double mv = p->master / 100.0;
    fx->coef_master = q21_of(mv * mv * 1.4);
    fx->coef_dly_mix = q21_of(p->delay_mix / 100.0 * 0.8);
    fx->coef_dly_fb = q21_of(p->delay_fb / 100.0);
    fx->coef_rev_mix = q21_of(p->reverb_mix / 100.0 * 0.9);
    fx->coef_gate_thr = q21_of(pow(10.0, (-70.0 + 0.45 * p->gate) / 20.0));
    double amt = p->comp / 100.0;
    fx->coef_comp_thr = q21_of(pow(10.0, (-30.0 + 24.0 * amt) / 20.0));
    fx->coef_comp_makeup = q21_of(1.0 + amt * 0.5);
    double t = p->drive / 100.0;
    double gain, bias, post_lp, level;
    /* DRIVE pedal into AMP: one shared saturation stage whose
     * gain/bias/fizz follow both models (realtime budget: a
     * second soft_shape per sample is not free on chip). */
    switch (p->drive_model) {
    case FLIP_DRIVE_OD:
        gain = 1.6 * pow(7.0, t); bias = 0.06; post_lp = 0.5; level = 0.62;
        break;
    case FLIP_DRIVE_DIST:
        gain = 4.0 * pow(10.0, t); bias = 0.10; post_lp = 0.36; level = 0.55;
        break;
    case FLIP_DRIVE_FUZZ:
        gain = 8.0 * pow(12.0, t); bias = 0.22; post_lp = 0.28; level = 0.48;
        break;
    default: /* BOOST */
        gain = 0.8 * pow(3.75, t); bias = 0.0; post_lp = 0.8; level = 1.0;
        break;
    }
    {
        const amp_voicing_t *av = &amp_voicing[p->amp_model];
        gain *= av->gain; bias += av->bias;
        post_lp *= av->post_lp; level *= av->level;
    }
    if (post_lp > 0.9) post_lp = 0.9;
    fx->coef_drive_gain = q21_of(gain);
    fx->coef_drive_bias = q21_of(bias);
    fx->coef_drive_lp = q21_of(post_lp);
    fx->coef_drive_level = q21_of(level);
    {
        double fb = 0.70 + 0.22 * (p->reverb_decay / 100.0);
        double damp = 0.35;
        switch (p->reverb_model) {
        case FLIP_REVERB_ROOM:   fb *= 0.82; damp = 0.45; break;
        case FLIP_REVERB_PLATE:  fb *= 0.94; damp = 0.18; break;
        case FLIP_REVERB_SPRING: fb *= 0.88; damp = 0.55; break;
        default: break; /* HALL */
        }
        fx->coef_rev_fb = q21_of(fb);
        fx->coef_rev_damp = q21_of(damp);
    }
    {
        /* Rate 0..100 -> 0.05..8 Hz exponential. */
        double hz = 0.05 * pow(160.0, p->mod_rate / 100.0);
        fx->coef_mod_inc = (uint32_t)(hz / FS * 4294967296.0);
        fx->coef_mod_depth = q21_of(p->mod_depth / 100.0);
        fx->coef_mod_mix = q21_of(p->mod_mix / 100.0);
    }
}

void flip_fx_set_params(flip_fx_chain_t *fx, const flip_fx_params_t *params)
{
    if (!fx || !params) return;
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
    design_filters(fx);
    precompute_coefs(fx);
    design_cab(fx); /* cutoff follows cab_model */
}

int flip_fx_load_ir(flip_fx_chain_t *fx, const int16_t *taps, uint32_t len)
{
    if (!fx || !taps || len == 0 || len > FLIP_IR_MAX_TAPS) return -1;
    int64_t sum_abs = 0;
    for (uint32_t i = 0; i < len; i++)
        sum_abs += taps[i] < 0 ? -(int64_t)taps[i] : taps[i];
    if (sum_abs == 0) return -1; /* silent IR rejected, old kept */
    /* Gain-stage: sum|taps| <= 2.0 (Q15) so a hot IR cannot
     * explode the wide path; quiet IRs are left as authored. */
    for (uint32_t i = 0; i < len; i++) {
        int64_t v = taps[i];
        if (sum_abs > 65536) v = v * 65536 / sum_abs;
        fx->ir_taps[i] = (int16_t)v;
    }
    fx->ir_len = (uint16_t)len;
    for (int c = 0; c < 2; c++) {
        memset(fx->ch[c].cab_hist, 0, sizeof(fx->ch[c].cab_hist));
        fx->ch[c].cab_pos = 0;
    }
    return 0;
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
            .delay_ms = 380, .master = 80
        };
        params = &safe_default;
    }
    fx->rng = 0x12345678u;
    for (int c = 0; c < 2; c++) {
        fx->ch[c].gate_gain = FLIP_Q21_ONE;
        fx->ch[c].comp_gain = FLIP_Q21_ONE;
    }
    fx->geq.enabled = true; /* flat until app loads stored EQ */
    design_geq(fx);
    design_cab(fx);
    flip_fx_set_params(fx, params);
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
    for (int c = 0; c < 2; c++)
        for (int b = 0; b < FLIP_GEQ_BANDS; b++)
            fx->geq_biquad[c][b].s1 = fx->geq_biquad[c][b].s2 = 0;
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
        target = FLIP_Q21_ONE -
                 (int32_t)(((int64_t)(FLIP_Q21_ONE - ratio) *
                            fx->params.comp * 4) / 500);
    }
    fx->ch[c].comp_gain += (target - fx->ch[c].comp_gain) >> 7;
    int32_t makeup = fx->coef_comp_makeup;
    return mul_wide(mul_wide(x, fx->ch[c].comp_gain), makeup);
}

/* Rational tanh approximation, input pre-clamped to +/-8. */
static inline int32_t soft_shape(int32_t x)
{
    const int32_t lim = 8 << 21;
    if (x > lim) x = lim;
    if (x < -lim) x = -lim;
    int32_t x2 = mul_wide(x, x);                       /* 0..64 */
    int32_t num = mul_wide(x, (27 << 21) + x2);
    int32_t den = (27 << 21) + mul_wide(x2, 9 << 21);
    /* num/den in Q21 via 32-bit division: both pre-shifted so the
     * quotient keeps ~11 bits of precision (voicing-identical to
     * <0.1%; avoids a 64-bit division libcall per sample). */
    return clamp_wide(((int64_t)(num >> 10) * FLIP_Q21_ONE) / (den >> 10));
}

static inline int32_t drive_process(flip_fx_chain_t *fx, int c, int32_t x)
{
    int32_t y = mul_wide(x, fx->coef_drive_gain);
    y = add_wide(y, fx->coef_drive_bias);
    y = soft_shape(y);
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
    int32_t y = mul_wide(x, (2 << 21) - ax); /* parabola peak 0.75 */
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
            mul_wide(mul_wide(depth, FLIP_Q21_ONE + lfo), Q21_0_5);
        wet = mul_wide(x, g);
        return add_wide(mul_wide(x, FLIP_Q21_ONE - mix),
                        mul_wide(wet, mix));
    }
    if (p->mod_model == FLIP_MOD_PHASER) {
        /* 4 first-order allpasses, coefficient swept by LFO. */
        int32_t g = Q21_0_35 + mul_wide(mul_wide(lfo, depth), Q21_0_35);
        wet = x;
        for (int s = 0; s < 4; s++) {
            int32_t y = add_wide(add_wide(-mul_wide(g, wet),
                                          fx->mod_ap_x[c][s]),
                                 mul_wide(g, fx->mod_ap_y[c][s]));
            fx->mod_ap_x[c][s] = wet;
            fx->mod_ap_y[c][s] = y;
            wet = y;
        }
        return add_wide(mul_wide(x, FLIP_Q21_ONE - mul_wide(mix, Q21_0_5)),
                        mul_wide(wet, mul_wide(mix, Q21_0_5)));
    }
    /* CHORUS / FLANGER: modulated fractional delay. Chorus centre
     * ~12 ms depth +-5 ms; flanger centre ~2.5 ms depth +-2 ms
     * with feedback for the comb sweep. */
    bool flanger = p->mod_model == FLIP_MOD_FLANGER;
    int32_t centre = flanger ? 110 : 530;
    int32_t swing = mul_wide(depth, flanger ? (90 << 21) : (220 << 21));
    int32_t delay_q21 = (centre << 21) + mul_wide(lfo, swing);
    if (delay_q21 < (8 << 21)) delay_q21 = 8 << 21;
    if (delay_q21 > (1000 << 21)) delay_q21 = 1000 << 21;
    uint32_t d0 = (uint32_t)(delay_q21 >> 21);
    int32_t frac = delay_q21 & (FLIP_Q21_ONE - 1);
    uint32_t r0 = (fx->mod_pos + MOD_RING - d0) & (MOD_RING - 1);
    uint32_t r1 = (r0 + MOD_RING - 1) & (MOD_RING - 1);
    int32_t s0 = flip_q15_to_q21(fx->mod_buf[c][r0]);
    int32_t s1 = flip_q15_to_q21(fx->mod_buf[c][r1]);
    wet = add_wide(s0, mul_wide(add_wide(s1, -s0), frac));
    int32_t write = x;
    if (flanger)
        write = add_wide(x, mul_wide(wet, Q21_0_5));
    fx->mod_buf[c][fx->mod_pos] = tail_store(
        flip_soft_ceiling(write, Q21_0_9, FLIP_Q21_ONE - 1));
    return add_wide(mul_wide(x, FLIP_Q21_ONE - mul_wide(mix, Q21_0_5)),
                    mul_wide(wet, mul_wide(mix, Q21_0_5)));
}

/* ------------------------------------------------------------------ */
/* Cab, delay, reverb                                                 */
/* ------------------------------------------------------------------ */

static inline int32_t cab_process(flip_fx_chain_t *fx, int c, int32_t x)
{
    x = biquad_wide(&fx->ch[c].cab_hp, x);
    if (fx->cab_body_active)
        x = biquad_wide(&fx->ch[c].cab_body, x);
    if (fx->params.cab_model == FLIP_CAB_IR && fx->ir_len > 0) {
        /* User short IR: direct convolution, Q21 x Q15 >> 15.
         * <=128 taps; realtime-check gates the worst case. */
        uint32_t len = fx->ir_len;
        fx->ch[c].cab_hist[fx->ch[c].cab_pos] = x;
        int64_t acc = 0;
        for (uint32_t i = 0; i < len; i++) {
            uint32_t a = fx->ch[c].cab_pos + FLIP_IR_MAX_TAPS - i;
            if (a >= FLIP_IR_MAX_TAPS) a -= FLIP_IR_MAX_TAPS;
            acc += (int64_t)fx->ir_taps[i] * fx->ch[c].cab_hist[a];
        }
        fx->ch[c].cab_pos = fx->ch[c].cab_pos + 1 == FLIP_IR_MAX_TAPS
                                ? 0 : fx->ch[c].cab_pos + 1;
        return biquad_wide(&fx->ch[c].cab_pres,
                           clamp_wide(acc >> 15));
    }
    if (fx->ch[c].cab_pos >= CAB_TAPS) fx->ch[c].cab_pos = 0;
    fx->ch[c].cab_hist[fx->ch[c].cab_pos] = x;
    /* Taps are symmetric (windowed sinc): pair history samples so
     * 24 multiplies replace 48, and accumulate unshifted (one
     * final >>21). Rounding differs from per-tap shifts by <1 LSB
     * of Q21; voicing unchanged. */
    int64_t acc = 0;
    for (int i = 0; i < CAB_TAPS / 2; i++) {
        uint32_t a = fx->ch[c].cab_pos + CAB_TAPS - (uint32_t)i;
        if (a >= CAB_TAPS) a -= CAB_TAPS;
        uint32_t b = fx->ch[c].cab_pos + 1 + (uint32_t)i;
        if (b >= CAB_TAPS) b -= CAB_TAPS;
        acc += (int64_t)fx->cab_taps[i] *
               ((int64_t)fx->ch[c].cab_hist[a] + fx->ch[c].cab_hist[b]);
    }
    acc >>= 21;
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
    int32_t y[2] = { clamp_wide(sum_l / 2), clamp_wide(sum_r / 2) };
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

void flip_fx_process(flip_fx_chain_t *fx,
                     const int16_t *in_l, const int16_t *in_r,
                     int16_t *out_l, int16_t *out_r,
                     uint32_t nframes)
{
    if (!fx || !out_l || !out_r) return;
    const flip_fx_params_t *p = &fx->params;
    int32_t in_gain = fx->coef_in_gain;
    int32_t master = fx->coef_master;
    int32_t dly_mix = fx->coef_dly_mix;
    int32_t dly_fb = fx->coef_dly_fb;
    int32_t rev_mix = fx->coef_rev_mix;

    for (uint32_t i = 0; i < nframes; i++) {
        int32_t wet[2];
        for (int c = 0; c < 2; c++) {
            const int16_t *in = (c == 0) ? in_l : in_r;
            int32_t x = in ? flip_q15_to_q21(in[i]) : 0;
            if (abs32(x) > fx->peak_in) fx->peak_in = abs32(x);

            x = mul_wide(x, in_gain);
            x = dc_block(&fx->ch[c].dc_in_x, &fx->ch[c].dc_in_y, x);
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
                case 2: if (p->enabled & FLIP_FX_DRIVE)
                                x = drive_process(fx, c, x);
                            break;
                case 3: if (p->enabled & FLIP_FX_AMP) {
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
            int32_t mono = clamp_wide(((int64_t)wet[0] + wet[1]) / 2);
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
            } else { /* ANALOG/TAPE: mono return, darker */
                int32_t m = mul_wide(fx->delay_lp, dly_mix);
                wet[0] = add_wide(wet[0], m);
                wet[1] = add_wide(wet[1], m);
            }
        }

        /* Stereo reverb. */
        if (p->enabled & FLIP_FX_REVERB) {
            int32_t mono = clamp_wide(((int64_t)wet[0] + wet[1]) / 2);
            int32_t rl, rr;
            reverb_process_stereo(fx, mono, &rl, &rr);
            wet[0] = add_wide(wet[0], mul_wide(rl, rev_mix));
            wet[1] = add_wide(wet[1], mul_wide(rr, rev_mix));
        }

        /* Global EQ: post-reverb, pre-master. Bypassed entirely
         * when flat/disabled (bit-identical, zero cost). */
        if (fx->geq_active)
            for (int c = 0; c < 2; c++)
                for (int b = 0; b < FLIP_GEQ_BANDS; b++)
                    wet[c] = biquad_wide(&fx->geq_biquad[c][b], wet[c]);

        for (int c = 0; c < 2; c++) {
            int32_t x = mul_wide(wet[c], master);
            x = flip_soft_ceiling(x, Q21_0_85, FLIP_Q21_ONE - 1);
            x = dc_block(&fx->ch[c].dc_out_x, &fx->ch[c].dc_out_y, x);
            if (abs32(x) > fx->peak_out) fx->peak_out = abs32(x);
            if (p->dither) x = add_wide(x, dither_tpdf(fx));
            int16_t s = flip_q21_to_q15(x);
            if (c == 0) out_l[i] = s; else out_r[i] = s;
        }
    }
    if (p->enabled & FLIP_FX_MOD)
        fx->mod_phase += nframes * fx->coef_mod_inc;
}
