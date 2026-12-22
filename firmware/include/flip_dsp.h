#ifndef FLIP_DSP_H
#define FLIP_DSP_H

/*
 * flip_dsp.h — DSP primitives (fixed-point Q21 / Q15)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include <stdint.h>
#include <stddef.h>

/* ========================================================================
 *  Fixed-point formats
 * ======================================================================== */

/* Q21: 1.0 = 1 << 21 = 2097152 */
#define FLIP_Q21_ONE   (1 << 21)
#define FLIP_Q21_SHIFT 21

/* Q15: 1.0 = 1 << 15 = 32768 */
#define FLIP_Q15_ONE   (1 << 15)
#define FLIP_Q15_SHIFT 15

/* Convert int16 Q15 sample to Q21 */
static inline int32_t flip_q15_to_q21(int16_t s)
{
    return (int32_t)s * 64; /* 15 + 6 = 21; multiply: left-shifting a
                               negative value is UB */
}

/* Convert Q21 to int16 Q15 with saturation */
static inline int16_t flip_q21_to_q15(int32_t q21)
{
    /* Round and shift right by 6 (int64: no overflow at INT32_MAX) */
    int64_t v = ((int64_t)q21 + (1 << 5)) >> 6;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    return (int16_t)v;
}

/* Q21 multiplication with rounding and saturation */
static inline int32_t flip_q21_mul(int32_t a, int32_t b)
{
    int64_t r = (int64_t)a * (int64_t)b;
    r += (1 << 20);            /* round */
    r >>= 21;
    if (r >  FLIP_Q21_ONE) r =  FLIP_Q21_ONE;
    if (r < -FLIP_Q21_ONE) r = -FLIP_Q21_ONE;
    return (int32_t)r;
}

/* Q21 addition with saturation */
static inline int32_t flip_q21_add(int32_t a, int32_t b)
{
    int64_t r = (int64_t)a + (int64_t)b;
    if (r >  FLIP_Q21_ONE) r =  FLIP_Q21_ONE;
    if (r < -FLIP_Q21_ONE) r = -FLIP_Q21_ONE;
    return (int32_t)r;
}

/* Q21 subtraction with saturation */
int32_t flip_q21_sub(int32_t a, int32_t b);

/* ========================================================================
 *  Biquad filter (Q21 coefficients, Direct Form II transposed)
 * ======================================================================== */

typedef struct {
    int32_t b0, b1, b2;   /* feedforward coefficients (Q21) */
    int32_t a1, a2;       /* feedback   coefficients (Q21) */
    int32_t s1, s2;       /* state      (Q21)       */
} flip_biquad_t;

/* Initialize biquad with coefficients (Q21). */
void flip_biquad_init(flip_biquad_t *bq,
                      int32_t b0, int32_t b1, int32_t b2,
                      int32_t a1, int32_t a2);

/* Process one sample (Q21 in/out). */
static inline int32_t flip_q21_neg_sat(int32_t v)
{
    /* Saturating negation: -INT32_MIN is UB in two's complement C. */
    return v == INT32_MIN ? INT32_MAX : -v;
}

static inline int32_t flip_biquad_process(flip_biquad_t *bq, int32_t x)
{
    if (!bq) return 0;
    /* Direct Form II transposed */
    int32_t y = flip_q21_add(flip_q21_mul(bq->b0, x), bq->s1);
    bq->s1 = flip_q21_add(flip_q21_mul(bq->b1, x),
                          flip_q21_add(bq->s2,
                                       flip_q21_mul(flip_q21_neg_sat(bq->a1), y)));
    bq->s2 = flip_q21_add(flip_q21_mul(bq->b2, x),
                          flip_q21_mul(flip_q21_neg_sat(bq->a2), y));
    return y;
}

/* ========================================================================
 *  DC blocker (first-order high-pass)
 * ======================================================================== */

typedef struct {
    int32_t x_prev;  /* previous input  (Q21) */
    int32_t y_prev;  /* previous output (Q21) */
    int32_t r;       /* pole, Q21 (e.g. 0.9978 = 2092558) */
} flip_dc_blocker_t;

void flip_dc_blocker_init(flip_dc_blocker_t *dc, int32_t r);
static inline int32_t flip_dc_blocker_process(flip_dc_blocker_t *dc, int32_t x)
{
    if (!dc) return 0;
    int32_t y = flip_q21_add(x, flip_q21_neg_sat(dc->x_prev));
    y = flip_q21_add(y, flip_q21_mul(dc->y_prev, dc->r));
    dc->x_prev = x;
    dc->y_prev = y;
    return y;
}

/* ========================================================================
 *  Soft limiter / ceiling (tanh-like, Q21)
 * ======================================================================== */

/* Apply soft ceiling: input Q21, output Q21. knee and ceil in Q21. */
int32_t flip_soft_ceiling(int32_t x, int32_t knee, int32_t ceil);

/* ========================================================================
 *  Gain (linear, Q21)
 * ======================================================================== */

/* Apply gain (Q21) to a Q21 sample, saturating. */
static inline int32_t flip_apply_gain(int32_t x, int32_t gain_q21)
{
    return flip_q21_mul(x, gain_q21);
}

#endif /* FLIP_DSP_H */
