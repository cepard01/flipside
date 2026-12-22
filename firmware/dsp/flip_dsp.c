/*
 * flip_dsp.c — DSP primitives implementation (fixed-point Q21 / Q15)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_dsp.h"
#include <math.h>

void flip_biquad_init(flip_biquad_t *bq,
                      int32_t b0, int32_t b1, int32_t b2,
                      int32_t a1, int32_t a2)
{
    if (!bq) return;
    bq->b0 = b0;
    bq->b1 = b1;
    bq->b2 = b2;
    bq->a1 = a1;
    bq->a2 = a2;
    bq->s1 = 0;
    bq->s2 = 0;
}

void flip_dc_blocker_init(flip_dc_blocker_t *dc, int32_t r)
{
    if (!dc) return;
    dc->x_prev = 0;
    dc->y_prev = 0;
    dc->r = r;
}

/* Q21 subtraction with saturation */
int32_t flip_q21_sub(int32_t a, int32_t b)
{
    int64_t r = (int64_t)a - (int64_t)b;
    if (r >  FLIP_Q21_ONE) r =  FLIP_Q21_ONE;
    if (r < -FLIP_Q21_ONE) r = -FLIP_Q21_ONE;
    return (int32_t)r;
}

/* Soft limiter / ceiling (tanh-like, Q21).
 * All values in Q21. knee ~ 0.89 * ONE, ceil ~ ONE - 1.
 * Below knee: linear. Above knee: smooth tanh compression toward ceil.
 */
int32_t flip_soft_ceiling(int32_t x, int32_t knee, int32_t ceil)
{
    int32_t ax = x == INT32_MIN ? INT32_MAX : (x < 0 ? -x : x);

    if (ax <= knee) {
        return x;
    }

    int32_t over = ax - knee;                 /* how far past knee */
    int32_t range = ceil - knee;              /* available headroom */
    if (range <= 0) {
        return x < 0 ? -ceil : ceil;
    }

    /* t = over / range, scaled to Q21, clamped to [0, ONE] */
    int32_t t;
    if (over >= range) {
        t = FLIP_Q21_ONE;
    } else {
        int64_t num = (int64_t)over * FLIP_Q21_ONE;
        t = (int32_t)(num / range);
    }

    /* tanh approximation: t * (1 - t/4) */
    int32_t t_div4 = t >> 2;
    int32_t one_minus_t4 = FLIP_Q21_ONE - t_div4;
    int32_t tanh_t = flip_q21_mul(t, one_minus_t4);

    int32_t compressed = knee + flip_q21_mul(tanh_t, range);
    return x < 0 ? -compressed : compressed;
}
