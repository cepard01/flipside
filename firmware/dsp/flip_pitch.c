/*
 * flip_pitch.c — Monophonic pitch / harmonizer (original DSP).
 * Dual-tap crossfaded delay-line pitch shifter; see
 * flip_pitch.h for the design, latency and honest limits.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_pitch.h"
#include "flip_dsp.h"
#include <string.h>

#define BASE_DELAY 64u /* samples; keeps taps off the write head */

/* 2^(s/12) in Q16 for s = -12..+12 (index s + 12). */
static const int32_t ratio_q16[25] = {
    32768, 34716, 36781, 38968, 41285, 43740, 46341, 49097,
    52016, 55109, 58386, 61858, 65536, 69433, 73562, 77936,
    82570, 87481, 92682, 98193, 104032, 110218, 116772,
    123715, 131072
};

/* Scale pitch classes relative to the key (7-note scales). */
static const uint8_t scale_major[7] = { 0, 2, 4, 5, 7, 9, 11 };
static const uint8_t scale_minor[7] = { 0, 2, 3, 5, 7, 8, 10 };

static bool in_scale(uint8_t scale, uint8_t rel_pc)
{
    const uint8_t *set = scale == FLIP_PITCH_SCALE_MINOR
                             ? scale_minor : scale_major;
    for (int i = 0; i < 7; i++)
        if (set[i] == rel_pc) return true;
    return false;
}

int flip_pitch_interval_semitones(uint8_t mode, uint8_t key,
                                  uint8_t scale, uint8_t midi,
                                  bool valid)
{
    if (mode >= FLIP_PITCH_MODE_COUNT) mode = FLIP_PITCH_OCT_UP;
    if (key > 11u) key = 0;
    if (scale >= FLIP_PITCH_SCALE_COUNT) scale = FLIP_PITCH_SCALE_MAJOR;
    switch (mode) {
    case FLIP_PITCH_WHAMMY:
    case FLIP_PITCH_RETUNE: return 0; /* continuous/retune: see
                                         retarget(), not a fixed
                                         harmony interval */
    case FLIP_PITCH_OCT_DOWN: return -12;
    case FLIP_PITCH_OCT_UP: return 12;
    case FLIP_PITCH_FIFTH_UP: return 7;
    case FLIP_PITCH_FIFTH_DOWN: return -7;
    default: break; /* thirds below */
    }
    int dir = mode == FLIP_PITCH_THIRD_UP ? 1 : -1;
    if (!valid || scale == FLIP_PITCH_SCALE_CHROMATIC)
        return 4 * dir; /* major third fallback */
    uint8_t pc = (uint8_t)(midi % 12u);
    /* Prefer the minor third when both land in the scale (the
     * diatonic answer is then unambiguous in quality); exactly
     * one lands for scale notes, which is the normal case. */
    for (int step = 3; step <= 4; step++) {
        int rel_i = ((int)pc + dir * step - (int)key) % 12;
        uint8_t rel = (uint8_t)(rel_i < 0 ? rel_i + 12 : rel_i);
        if (in_scale(scale, rel)) return dir * step;
    }
    return 4 * dir;
}

bool flip_pitch_needs_note(const flip_pitch_params_t *cfg)
{
    return cfg && cfg->on &&
           (cfg->mode == FLIP_PITCH_THIRD_UP ||
            cfg->mode == FLIP_PITCH_THIRD_DOWN) &&
           cfg->scale != FLIP_PITCH_SCALE_CHROMATIC;
}

static flip_pitch_params_t clamp_cfg(const flip_pitch_params_t *cfg)
{
    flip_pitch_params_t c;
    if (cfg) c = *cfg;
    else memset(&c, 0, sizeof(c));
    c.on = c.on ? 1 : 0;
    if (c.mode >= FLIP_PITCH_MODE_COUNT) c.mode = FLIP_PITCH_OCT_UP;
    if (c.mix > 100u) c.mix = 100;
    if (c.key > 11u) c.key = 0;
    if (c.scale >= FLIP_PITCH_SCALE_COUNT) c.scale = FLIP_PITCH_SCALE_MAJOR;
    if (c.bend > 100u) c.bend = 100;
    if (c.retune > 12) c.retune = 12;
    if (c.retune < -12) c.retune = -12;
    return c;
}

/* Recompute interval + glide/gain targets from cfg + last note.
 * Runs at parameter/note-change time only: the one division
 * here never reaches the audio path. */
bool flip_pitch_replaces_dry(uint8_t mode)
{
    return mode == FLIP_PITCH_WHAMMY || mode == FLIP_PITCH_RETUNE;
}
int32_t flip_pitch_dry_gain_q21(const flip_pitch_t *p)
{
    if (!p || !flip_pitch_replaces_dry(p->cfg.mode))
        return FLIP_Q21_ONE;
    int32_t g = FLIP_Q21_ONE - p->gain_q21;
    return g < 0 ? 0 : g;
}
static void retarget(flip_pitch_t *p)
{
    int semi_x100;
    if (p->cfg.mode == FLIP_PITCH_WHAMMY)
        semi_x100 = (int)p->cfg.bend * 12; /* 0..100 -> 0..12.00 st */
    else if (p->cfg.mode == FLIP_PITCH_RETUNE)
        semi_x100 = (int)p->cfg.retune * 100;
    else
        semi_x100 = 100 * flip_pitch_interval_semitones(
            p->cfg.mode, p->cfg.key, p->cfg.scale,
            p->note_midi > 0 ? (uint8_t)p->note_midi : 0,
            p->note_midi >= 0);
    p->semitones_x100 = (int16_t)semi_x100;
    p->semitones = (int8_t)((semi_x100 >= 0 ? semi_x100 + 50
                                            : semi_x100 - 50) / 100);
    /* Fractional ratio: linear interpolation between the
     * semitone table entries (error < 0.1% of ratio, inaudible
     * next to the crossfade; no libm in the control path). */
    int lo = semi_x100 / 100, frac = semi_x100 % 100;
    if (frac < 0) { lo--; frac += 100; }
    if (lo < -12) { lo = -12; frac = 0; }
    if (lo > 11) { lo = 11; frac = 100; }
    int32_t ratio = ratio_q16[lo + 12] +
        (ratio_q16[lo + 13] - ratio_q16[lo + 12]) * frac / 100;
    /* Window phase increment per sample, turns Q24:
     * d(delay)/dt = 1 - ratio samples, phase = delay / WINDOW. */
    p->inc_target_q24 =
        (65536 - ratio) * 256 / (int32_t)FLIP_PITCH_WINDOW;
    p->gain_target_q21 = p->cfg.on
        ? (int32_t)(((int64_t)p->cfg.mix * FLIP_Q21_ONE) / 100)
        : 0;
    /* Enabling from silence: snap the glide so the first note
     * is already at pitch instead of portamento-ing from the
     * previous preset's interval. */
    if (p->gain_q21 == 0 && p->gain_target_q21 > 0)
        p->inc_q24 = p->inc_target_q24;
}

void flip_pitch_init(flip_pitch_t *p, const flip_pitch_params_t *cfg)
{
    if (!p) return;
    memset(p, 0, sizeof(*p));
    p->note_midi = -1;
    p->cfg = clamp_cfg(cfg);
    retarget(p);
    p->inc_q24 = p->inc_target_q24;
    p->gain_q21 = p->gain_target_q21;
}

void flip_pitch_set_params(flip_pitch_t *p,
                           const flip_pitch_params_t *cfg)
{
    if (!p) return;
    p->cfg = clamp_cfg(cfg);
    retarget(p);
}

void flip_pitch_reset(flip_pitch_t *p)
{
    if (!p) return;
    memset(p->buf, 0, sizeof(p->buf));
    p->pos = 0;
    p->phase_q24 = 0;
    p->dc_x = p->dc_y = 0;
    p->inc_q24 = p->inc_target_q24;
    p->gain_q21 = p->gain_target_q21;
}

void flip_pitch_set_note(flip_pitch_t *p, uint8_t midi, bool valid)
{
    if (!p) return;
    p->note_valid = valid;
    if (!valid) return; /* hold the last interval on dropout */
    if (p->note_midi == (int16_t)midi) return;
    p->note_midi = (int16_t)midi;
    retarget(p);
}

static int32_t clamp_wide(int64_t v)
{
    const int64_t lim = (int64_t)32 << 21;
    if (v > lim) return (int32_t)lim;
    if (v < -lim) return (int32_t)-lim;
    return (int32_t)v;
}
static int32_t mul_wide(int32_t a, int32_t b)
{
    return clamp_wide(((int64_t)a * (int64_t)b) >> 21);
}

/* Fractional-delay read, delay in Q16 samples behind the write
 * head (which already holds the current sample). Linear
 * interpolation: at guitar fundamentals the image error sits
 * far below the crossfade artefacts. */
static int32_t tap_read(const flip_pitch_t *p, uint32_t delay_q16)
{
    uint32_t whole = delay_q16 >> 16;
    uint32_t frac = delay_q16 & 0xFFFFu;
    uint32_t i0 = (p->pos + FLIP_PITCH_RING - whole) &
                  (FLIP_PITCH_RING - 1u);
    uint32_t i1 = (i0 + FLIP_PITCH_RING - 1u) &
                  (FLIP_PITCH_RING - 1u);
    int32_t s0 = flip_q15_to_q21(p->buf[i0]);
    int32_t s1 = flip_q15_to_q21(p->buf[i1]);
    return s0 + (int32_t)(((int64_t)(s1 - s0) * (int32_t)frac) >> 16);
}

int32_t flip_pitch_process(flip_pitch_t *p, int32_t x_q21)
{
    if (!p) return 0;
    /* Feed: DC block + soft ceiling into int16 ring storage,
     * flush-to-zero so silence in stays silence out. Written
     * every sample, even while off (history ready on enable). */
    /* r = 1 - 1/512, int32 only (no int64 in the feed path). */
    int32_t y = x_q21 - p->dc_x + p->dc_y - (p->dc_y >> 9);
    p->dc_x = x_q21;
    p->dc_y = y;
    int32_t stored = flip_soft_ceiling(y, 1887437, FLIP_Q21_ONE - 1);
    p->buf[p->pos] = (stored < (8 << 6) && stored > -(8 << 6))
                         ? 0 : flip_q21_to_q15(stored);

    /* Smooth wet gain (~256-sample constant) and ratio glide
     * (~1024-sample constant) toward their targets. */
    int32_t dg = p->gain_target_q21 - p->gain_q21;
    int32_t step = dg >> 8;
    if (step == 0 && dg != 0) step = dg > 0 ? 1 : -1;
    p->gain_q21 += step;
    int32_t di = p->inc_target_q24 - p->inc_q24;
    step = di >> 10;
    if (step == 0 && di != 0) step = di > 0 ? 1 : -1;
    p->inc_q24 += step;

    int32_t wet = 0;
    if (p->gain_q21 != 0) {
        uint32_t u_q16 = p->phase_q24 >> 8; /* window phase 0..1 */
        uint32_t delay_a = (BASE_DELAY << 16) +
                           u_q16 * FLIP_PITCH_WINDOW;
        uint32_t u_b = u_q16 + 32768u;
        if (u_b >= 65536u) u_b -= 65536u;
        uint32_t delay_b = (BASE_DELAY << 16) +
                           u_b * FLIP_PITCH_WINDOW;
        /* Smoothstep crossfade: s folds the phase to 0..1 with
         * the peak at mid-window; w(s) + w(1-s) = 1 exactly,
         * and the tap that wraps is the one at weight 0. */
        uint32_t s = u_q16 < 32768u ? u_q16 * 2u
                                    : (65536u - u_q16) * 2u;
        uint32_t s15 = s >> 1; /* 0..32768 */
        uint32_t w15 = (uint32_t)(((uint64_t)s15 * s15 *
                                   (98304u - 2u * s15)) >> 30);
        if (w15 > 32768u) w15 = 32768u;
        int32_t ta = tap_read(p, delay_a);
        int32_t tb = tap_read(p, delay_b);
        wet = (int32_t)(((int64_t)ta * (int32_t)w15 +
                         (int64_t)tb * (int32_t)(32768u - w15)) >> 15);
        wet = mul_wide(wet, p->gain_q21);
        /* Advance the window phase (wrap in turns Q24). */
        p->phase_q24 = (uint32_t)((int32_t)p->phase_q24 + p->inc_q24) &
                       0xFFFFFFu;
    }
    p->pos = (p->pos + 1u) & (FLIP_PITCH_RING - 1u);
    return wet;
}

const char *flip_pitch_mode_name(uint8_t mode)
{
    static const char *names[FLIP_PITCH_MODE_COUNT] = {
        "OCT DOWN", "OCT UP", "FIFTH UP", "FIFTH DOWN",
        "THIRD UP", "THIRD DOWN", "WHAMMY", "RETUNE"
    };
    return mode < FLIP_PITCH_MODE_COUNT ? names[mode] : "?";
}
const char *flip_pitch_key_name(uint8_t key)
{
    static const char *names[12] = {
        "C", "C#", "D", "D#", "E", "F",
        "F#", "G", "G#", "A", "A#", "B"
    };
    return key < 12u ? names[key] : "?";
}
const char *flip_pitch_scale_name(uint8_t scale)
{
    static const char *names[FLIP_PITCH_SCALE_COUNT] = {
        "MAJOR", "MINOR", "CHROMATIC"
    };
    return scale < FLIP_PITCH_SCALE_COUNT ? names[scale] : "?";
}
