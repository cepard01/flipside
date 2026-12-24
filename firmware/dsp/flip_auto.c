/* flip_auto.c - assignable LFO/envelope automation
 * (see flip_auto.h). Integer only; runs once per audio block,
 * never per sample. License: GPL-3.0-only. */
#include "flip_auto.h"
#include "flip_param.h"
#include <string.h>

#define AUTO_FS 44118u

void flip_auto_init(flip_auto_state_t *st)
{
    memset(st, 0, sizeof(*st));
    st->rng = 0x4155544Fu; /* "AUTO" */
}
void flip_auto_params_default(flip_auto_params_t *p)
{
    memset(p, 0, sizeof(*p));
    p->lfo_shape = FLIP_AUTO_SINE;
    p->lfo_rate = 35;
    p->lfo_depth = 50;
    p->lfo_target = FLIP_PID_DELAY_MIX;
    p->env_depth = 100 + 50; /* +50 */
    p->env_target = FLIP_PID_DRIVE;
    p->env_attack = 20;
    p->env_release = 40;
    p->env_sens = 60;
}
bool flip_auto_target_valid(uint16_t pid)
{
    const flip_param_meta_t *m = flip_param_meta(pid);
    /* Continuous (morphable) params only, and never the
     * automation config itself. */
    return m && m->morphable && pid < FLIP_PID_AUTO_LFO_ON;
}
uint8_t flip_auto_target_step(uint8_t pid, int dir)
{
    int step = dir < 0 ? -1 : 1;
    int cur = pid;
    for (int i = 0; i < FLIP_PID_COUNT; i++) {
        cur = (cur + step + FLIP_PID_COUNT) % FLIP_PID_COUNT;
        if (flip_auto_target_valid((uint16_t)cur))
            return (uint8_t)cur;
    }
    return FLIP_PID_DELAY_MIX;
}
static uint8_t clamp_u8(int v, int lo, int hi)
{ return (uint8_t)(v < lo ? lo : v > hi ? hi : v); }
void flip_auto_sanitize(flip_auto_params_t *p)
{
    p->lfo_on = p->lfo_on ? 1 : 0;
    p->lfo_shape = clamp_u8(p->lfo_shape, 0, FLIP_AUTO_SHAPE_COUNT - 1);
    p->lfo_rate = clamp_u8(p->lfo_rate, 0, 100);
    p->lfo_sync = clamp_u8(p->lfo_sync, 0, FLIP_AUTO_SYNC_COUNT - 1);
    p->lfo_depth = clamp_u8(p->lfo_depth, 0, 100);
    if (!flip_auto_target_valid(p->lfo_target))
        p->lfo_target = FLIP_PID_DELAY_MIX;
    p->env_on = p->env_on ? 1 : 0;
    p->env_depth = clamp_u8(p->env_depth, 0, 200);
    if (!flip_auto_target_valid(p->env_target))
        p->env_target = FLIP_PID_DRIVE;
    p->env_attack = clamp_u8(p->env_attack, 0, 100);
    p->env_release = clamp_u8(p->env_release, 0, 100);
    p->env_sens = clamp_u8(p->env_sens, 0, 100);
}
const char *flip_auto_shape_name(uint8_t shape)
{
    static const char *names[FLIP_AUTO_SHAPE_COUNT] = {
        "SINE", "TRI", "SQUARE", "SAW", "RANDOM"
    };
    return shape < FLIP_AUTO_SHAPE_COUNT ? names[shape] : "?";
}
const char *flip_auto_sync_name(uint8_t sync)
{
    static const char *names[FLIP_AUTO_SYNC_COUNT] = {
        "FREE", "2BAR", "1BAR", "1/2", "1/4", "1/8", "1/16"
    };
    return sync < FLIP_AUTO_SYNC_COUNT ? names[sync] : "?";
}
/* Free rate: 0.05 Hz at 0 to 12 Hz at 100, exponential via
 * 11-point table + linear interpolation. */
uint32_t flip_auto_rate_millihz(uint8_t rate)
{
    /* 0.05..12 Hz in 10 exponential steps of x1.73. */
    static const uint32_t hz[11] = {
        50, 87, 150, 259, 448, 775, 1340, 2317, 4007, 6928, 12000
    };
    if (rate > 100) rate = 100;
    uint32_t i = rate / 10u, f = rate % 10u;
    if (i >= 10) return hz[10];
    return hz[i] + (hz[i + 1] - hz[i]) * f / 10u;
}
/* Sine via 5th-order polynomial on the first quadrant
 * (max error ~0.001 FS), mirrored by quadrant. */
static int32_t sine_q15(uint32_t phase)
{
    uint32_t quad = phase >> 30;
    uint32_t x = phase & 0x3FFFFFFFu; /* 0..1 in Q30 */
    if (quad & 1u) x = 0x40000000u - x;
    /* sin(pi/2 * x): x in Q30, work in Q15 */
    int64_t t = x >> 15;              /* 0..32768 */
    int64_t t2 = (t * t) >> 15;
    int64_t t3 = (t2 * t) >> 15;
    int64_t t5 = ((t3 * t2) >> 15);
    int64_t y = (t * 51472 >> 15) - (t3 * 21165 >> 15) +
                (t5 * 2603 >> 15);
    if (y > 32767) y = 32767;
    return (quad & 2u) ? -(int32_t)y : (int32_t)y;
}
static int32_t shape_q15(flip_auto_state_t *st, uint8_t shape)
{
    uint32_t ph = st->phase;
    switch (shape) {
    case FLIP_AUTO_TRI:
        return ph < 0x80000000u
            ? (int32_t)(ph >> 15) - 32768
            : 98304 - (int32_t)(ph >> 15);
    case FLIP_AUTO_SQUARE:
        return ph < 0x80000000u ? 32767 : -32767;
    case FLIP_AUTO_SAW:
        return (int32_t)(ph >> 15) - 32768;
    case FLIP_AUTO_RANDOM:
        return st->random_q15;
    default:
        return sine_q15(ph);
    }
}
bool flip_auto_active(const flip_auto_params_t *cfg)
{
    return cfg && ((cfg->lfo_on && cfg->lfo_depth > 0) ||
                   (cfg->env_on && cfg->env_depth != 100));
}
void flip_auto_advance(flip_auto_state_t *st,
                       const flip_auto_params_t *cfg,
                       int32_t in_peak, uint32_t nframes,
                       uint16_t bpm)
{
    if (!st || !cfg) return;
    if (cfg->lfo_on) {
        uint32_t millihz;
        if (cfg->lfo_sync == FLIP_AUTO_SYNC_OFF) {
            millihz = flip_auto_rate_millihz(cfg->lfo_rate);
        } else {
            /* cycles/beat x1000: 2BAR 125, 1BAR 250, 1/2 500,
             * 1/4 1000, 1/8 2000, 1/16 4000 (4/4 assumed). */
            static const uint16_t cpb[FLIP_AUTO_SYNC_COUNT] = {
                0, 125, 250, 500, 1000, 2000, 4000
            };
            uint32_t b = bpm < 40 ? 40 : bpm > 240 ? 240 : bpm;
            millihz = b * cpb[cfg->lfo_sync] / 60u;
        }
        uint32_t inc = (uint32_t)(((uint64_t)millihz << 32) /
                                  (1000ull * AUTO_FS));
        uint32_t before = st->phase;
        st->phase += inc * nframes;
        if (st->phase < before) { /* wrapped: new S&H value */
            st->rng = st->rng * 1664525u + 1013904223u;
            st->random_q15 =
                (int32_t)((st->rng >> 16) & 0xFFFFu) - 32768;
            if (st->random_q15 > 32767) st->random_q15 = 32767;
        }
        st->lfo_q15 = shape_q15(st, cfg->lfo_shape);
    } else {
        st->lfo_q15 = 0;
    }
    if (cfg->env_on) {
        if (in_peak < 0) in_peak = -in_peak;
        if (in_peak > 32767) in_peak = 32767;
        /* Attack/release one-pole per block: time constants
         * attack 1..200 ms, release 30..2000 ms (exp-ish via
         * squared knob), coefficient = block/(block+tau). */
        uint32_t atk_ms = 1u + (uint32_t)cfg->env_attack *
                          cfg->env_attack / 50u;
        uint32_t rel_ms = 30u + (uint32_t)cfg->env_release *
                          cfg->env_release / 5u;
        uint32_t tau_ms = in_peak > st->env_q15 ? atk_ms : rel_ms;
        uint32_t tau = tau_ms * AUTO_FS / 1000u;
        int32_t diff = in_peak - st->env_q15;
        int32_t step = (int32_t)(((int64_t)diff * nframes) /
                                 (int64_t)(nframes + tau));
        if (step == 0 && diff != 0) step = diff > 0 ? 1 : -1;
        st->env_q15 += step;
        /* Sensitivity: threshold falls as sens rises; full
         * scale at sens 100 is -24 dBFS peak, at 0 is 0 dBFS. */
        int32_t thr = (100 - cfg->env_sens) * 32767 / 100;
        int32_t span = 32767 - thr;
        int32_t over = st->env_q15 - thr;
        st->env_norm_q15 = over <= 0 ? 0
            : over >= span ? 32767 : over * 32767 / span;
    } else {
        st->env_q15 = 0;
        st->env_norm_q15 = 0;
    }
}
int32_t flip_auto_lfo_offset(const flip_auto_state_t *st,
                             const flip_auto_params_t *cfg,
                             int32_t span)
{
    if (!st || !cfg || !cfg->lfo_on || span <= 0) return 0;
    /* depth 100 -> +-span/2 at shape extremes */
    return (int32_t)(((int64_t)st->lfo_q15 * cfg->lfo_depth *
                      span) / (32767 * 200));
}
int32_t flip_auto_env_offset(const flip_auto_state_t *st,
                             const flip_auto_params_t *cfg,
                             int32_t span)
{
    if (!st || !cfg || !cfg->env_on || span <= 0) return 0;
    int32_t depth = (int32_t)cfg->env_depth - 100; /* -100..100 */
    return (int32_t)(((int64_t)st->env_norm_q15 * depth * span) /
                     (32767 * 100));
}
