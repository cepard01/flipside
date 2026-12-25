/*
 * flip_morph.c — A<->B morph engine (original implementation).
 * Adapted from the parked morph-a-b core, reworked for the
 * scene-based app: sides stay with the app, interpolation reads
 * the flip_param morphable metadata instead of a hand-kept field
 * list, and every control (knob, expression, CC, ramp, hold,
 * auto) funnels through the same smoothed position.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_morph.h"
#include "flip_param.h"
#include <string.h>

#define FS 44118u
#define Q16_ONE 65536

static int32_t clamp_pos(int64_t v)
{
    if (v < 0) return 0;
    if (v > Q16_ONE) return Q16_ONE;
    return (int32_t)v;
}
static uint32_t q16_to_permille(int32_t q)
{
    /* q in 0..65536: q*1000 fits int32, /65536 is a shift. */
    return (uint32_t)((q * 1000 + Q16_ONE / 2) >> 16);
}

void flip_morph_config_default(flip_morph_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->block_mask = FLIP_MORPH_BLOCK_MASK_ALL;
    for (int i = 0; i < FLIP_MORPH_BLOCK_COUNT; i++)
        cfg->amount[i] = 100;
    /* scene targets 0%, disabled: legacy reset-to-A behaviour */
}
void flip_morph_config_sanitize(flip_morph_config_t *cfg)
{
    cfg->block_mask &= FLIP_MORPH_BLOCK_MASK_ALL;
    for (int i = 0; i < FLIP_MORPH_BLOCK_COUNT; i++)
        if (cfg->amount[i] > FLIP_MORPH_AMOUNT_MAX)
            cfg->amount[i] = (uint8_t)FLIP_MORPH_AMOUNT_MAX;
    for (int i = 0; i < FLIP_MORPH_SCENE_COUNT; i++)
        if (cfg->scene_target_pct[i] > 100)
            cfg->scene_target_pct[i] = 100;
    cfg->scene_target_enabled &= 0x0Fu;
}
bool flip_morph_config_is_unset(const flip_morph_config_t *cfg)
{
    static const flip_morph_config_t zero;
    return !cfg || memcmp(cfg, &zero, sizeof(zero)) == 0;
}
const char *flip_morph_block_name(uint8_t block)
{
    static const char *names[FLIP_MORPH_BLOCK_COUNT] = {
        "GATE", "COMP", "DRIVE", "AMP", "MOD", "CAB",
        "DLY", "REV", "MASTER"
    };
    return block < FLIP_MORPH_BLOCK_COUNT ? names[block] : "?";
}

void flip_morph_init(flip_morph_t *m)
{
    memset(m, 0, sizeof(*m));
    m->mode = FLIP_MORPH_MANUAL;
    m->ramp_dir = 1;
    m->ramp_end_q16 = Q16_ONE;
    m->ramp_ms = (uint16_t)FLIP_MORPH_RAMP_MS_DEFAULT;
    m->auto_bars = (uint8_t)FLIP_MORPH_AUTO_BARS_DEFAULT;
    m->applied_q16 = -1;
}
void flip_morph_reset(flip_morph_t *m)
{
    uint16_t ramp_ms = m->ramp_ms;
    uint8_t bars = m->auto_bars;
    flip_morph_init(m);
    m->ramp_ms = ramp_ms;
    m->auto_bars = bars;
}
void flip_morph_set_permille(flip_morph_t *m, uint32_t permille)
{
    if (permille > 1000u) permille = 1000u;
    m->mode = FLIP_MORPH_MANUAL;
    m->hold_active = false;
    m->target_q16 = (int32_t)((permille * (uint32_t)Q16_ONE) / 1000u);
}
uint32_t flip_morph_permille(const flip_morph_t *m)
{
    return q16_to_permille(m->smooth_q16);
}
uint32_t flip_morph_target_permille(const flip_morph_t *m)
{
    return q16_to_permille(m->target_q16);
}
void flip_morph_toggle_ramp(flip_morph_t *m)
{
    /* Head for the opposite side from where the ramp is
     * commanded now, so a mid-ramp tap reverses. */
    m->ramp_dir = m->target_q16 < Q16_ONE / 2 ? 1 : -1;
    m->ramp_end_q16 = m->ramp_dir > 0 ? Q16_ONE : 0;
    m->mode = FLIP_MORPH_RAMP;
    m->hold_active = false;
}
void flip_morph_ramp_to(flip_morph_t *m, uint32_t permille)
{
    if (permille > 1000u) permille = 1000u;
    m->ramp_end_q16 = (int32_t)((permille * (uint32_t)Q16_ONE) / 1000u);
    m->ramp_dir = m->ramp_end_q16 >= m->target_q16 ? 1 : -1;
    m->mode = FLIP_MORPH_RAMP;
    m->hold_active = false;
    if (m->target_q16 == m->ramp_end_q16)
        m->mode = FLIP_MORPH_MANUAL; /* already there */
}
void flip_morph_hold(flip_morph_t *m, bool held)
{
    if (held && !m->hold_active) {
        m->ramp_dir = m->target_q16 < Q16_ONE / 2 ? 1 : -1;
        m->ramp_end_q16 = m->ramp_dir > 0 ? Q16_ONE : 0;
        m->mode = FLIP_MORPH_HOLD;
    } else if (!held && m->mode == FLIP_MORPH_HOLD) {
        m->mode = FLIP_MORPH_MANUAL; /* freeze commanded here */
    }
    m->hold_active = held;
}
void flip_morph_set_auto(flip_morph_t *m, bool enabled)
{
    if (enabled) {
        /* Anchor the cycle at the heard position on the rising
         * (A->B) half; advance() derives the exact cycle length
         * from BPM, so store phase as a fraction of a nominal
         * cycle and rescale there via auto_phase_frac. Here we
         * simply remember permille in auto_phase (0..1000) and
         * let the first advance convert it. */
        m->auto_phase = flip_morph_permille(m);
        m->auto_anchor = true;
        m->mode = FLIP_MORPH_AUTO;
        m->hold_active = false;
    } else if (m->mode == FLIP_MORPH_AUTO) {
        m->mode = FLIP_MORPH_MANUAL;
        m->target_q16 = m->smooth_q16; /* freeze where heard */
    }
}
void flip_morph_set_ramp_ms(flip_morph_t *m, uint32_t ms)
{
    if (ms < FLIP_MORPH_RAMP_MS_MIN) ms = FLIP_MORPH_RAMP_MS_MIN;
    if (ms > FLIP_MORPH_RAMP_MS_MAX) ms = FLIP_MORPH_RAMP_MS_MAX;
    m->ramp_ms = (uint16_t)ms;
}
void flip_morph_set_auto_bars(flip_morph_t *m, uint32_t bars)
{
    if (bars < 1u) bars = 1u;
    if (bars > FLIP_MORPH_AUTO_BARS_MAX) bars = FLIP_MORPH_AUTO_BARS_MAX;
    m->auto_bars = (uint8_t)bars;
}

/* Apply cadence: at most one DSP re-apply per this many frames
 * while smoothing (endpoints/first apply bypass). 128 frames =
 * two DMA halves; with the set_params dirty-check an apply that
 * only moves continuous knobs costs a handful of biquad/pow
 * redesigns, and spacing them keeps any single half's budget. */
#define MORPH_APPLY_MIN_FRAMES 128u
#define MORPH_APPLY_MIN_Q16 328 /* ~5 permille */

bool flip_morph_advance(flip_morph_t *m, uint32_t nframes, uint16_t bpm)
{
    if (m->mode == FLIP_MORPH_RAMP ||
        (m->mode == FLIP_MORPH_HOLD && m->hold_active)) {
        /* Step per block, cached on (ramp_ms, nframes): the
         * division runs on config change, not per block. */
        if (m->ramp_key_ms != m->ramp_ms ||
            m->ramp_key_frames != nframes) {
            m->ramp_key_ms = m->ramp_ms;
            m->ramp_key_frames = nframes;
            int64_t step = ((int64_t)Q16_ONE * (int64_t)nframes *
                            1000) /
                           ((int64_t)m->ramp_ms * FS);
            m->ramp_step = step < 1 ? 1
                           : step > Q16_ONE ? Q16_ONE
                                             : (int32_t)step;
        }
        int32_t next = m->target_q16 + m->ramp_dir * m->ramp_step;
        /* Scene-target ramps stop at their destination, not
         * only at the A/B ends; toggle/hold set ramp_end to
         * the far side, so their behaviour is unchanged. */
        if (m->ramp_dir > 0 && next > m->ramp_end_q16)
            next = m->ramp_end_q16;
        if (m->ramp_dir < 0 && next < m->ramp_end_q16)
            next = m->ramp_end_q16;
        m->target_q16 = clamp_pos(next);
        if (m->mode == FLIP_MORPH_RAMP &&
            m->target_q16 == m->ramp_end_q16)
            m->mode = FLIP_MORPH_MANUAL; /* arrived */
    } else if (m->mode == FLIP_MORPH_AUTO) {
        if (bpm < 30u) bpm = 30u;
        if (bpm > 300u) bpm = 300u;
        /* One A->B->A cycle per auto_bars bars (4 beats each).
         * Cycle length + reciprocal cached on (bpm, bars). */
        if (m->auto_key_bpm != bpm ||
            m->auto_key_bars != m->auto_bars || m->auto_cycle == 0) {
            m->auto_key_bpm = bpm;
            m->auto_key_bars = m->auto_bars;
            uint32_t cycle = (uint32_t)(((uint64_t)FS * 60u * 4u *
                                         m->auto_bars) / bpm);
            if (cycle < 2u) cycle = 2u;
            m->auto_cycle = cycle;
            m->auto_recip_q24 =
                (int32_t)(((uint64_t)Q16_ONE << 24) / (cycle / 2u));
            if (m->auto_phase >= cycle)
                m->auto_phase %= cycle;
        }
        uint32_t cycle = m->auto_cycle;
        uint32_t half = cycle / 2u;
        if (m->auto_anchor) {
            /* First advance after set_auto: convert the anchored
             * permille into a sample phase on the rising half. */
            m->auto_anchor = false;
            m->auto_phase = (uint32_t)(((uint64_t)m->auto_phase *
                                        half) / 1000u);
        }
        m->auto_phase += nframes;
        if (m->auto_phase >= cycle)
            m->auto_phase %= cycle;
        uint32_t ph = m->auto_phase;
        uint32_t tri_src = ph < half ? ph : cycle - ph;
        /* tri = tri_src * Q16_ONE / half via cached reciprocal
         * (multiply-shift, error < 1 Q16 LSB). */
        int32_t tri = (int32_t)(((int64_t)tri_src *
                                 m->auto_recip_q24) >> 24);
        if (tri > Q16_ONE) tri = Q16_ONE;
        /* Raised-cosine ease t*t*(3-2t): slow at both sides,
         * no corner click in parameter space at the turn. */
        int64_t t = tri;
        m->target_q16 = (int32_t)((t * t * (3 * Q16_ONE - 2 * t)) >> 32);
    }
    /* Smoothing: one-pole, ~25 ms time constant (1100 samples),
     * scaled by block length. This is the anti-zipper stage for
     * every control source; the DSP additionally smooths
     * master/delay-mix/reverb-mix per sample. Coefficient
     * nframes/(nframes+1100) cached in Q16: per block this is
     * one multiply-shift, no division. */
    if (m->smooth_nframes != nframes) {
        m->smooth_nframes = nframes;
        m->smooth_k_q16 = nframes >= (1u << 16)
            ? Q16_ONE
            : (int32_t)((nframes << 16) / (nframes + 1100u));
    }
    int32_t diff = m->target_q16 - m->smooth_q16;
    int32_t step = (int32_t)(((int64_t)diff * m->smooth_k_q16) >> 16);
    if (step == 0 && diff != 0) step = diff > 0 ? 1 : -1;
    /* Snap the last ~0.1% so endpoints are reached exactly. */
    if (diff > -64 && diff < 64) step = diff;
    m->smooth_q16 = clamp_pos(m->smooth_q16 + step);
    if (m->apply_wait < MORPH_APPLY_MIN_FRAMES) {
        uint32_t w = (uint32_t)m->apply_wait + nframes;
        m->apply_wait = (uint16_t)(w > MORPH_APPLY_MIN_FRAMES
                                       ? MORPH_APPLY_MIN_FRAMES : w);
    }
    if (m->applied_q16 < 0) {
        m->applied_q16 = m->smooth_q16;
        m->apply_wait = 0;
        return true;
    }
    int32_t d = m->smooth_q16 - m->applied_q16;
    if (d < 0) d = -d;
    bool crossed_mid = (m->applied_q16 < Q16_ONE / 2) !=
                       (m->smooth_q16 < Q16_ONE / 2);
    bool endpoint = m->smooth_q16 == m->target_q16 &&
                    m->smooth_q16 != m->applied_q16;
    if ((d >= MORPH_APPLY_MIN_Q16 || crossed_mid || endpoint) &&
        (endpoint || m->apply_wait >= MORPH_APPLY_MIN_FRAMES)) {
        m->applied_q16 = m->smooth_q16;
        m->apply_wait = 0;
        return true;
    }
    return false;
}

/* Parameter module -> morph block. EQ lives in AMP; pitch/
 * harmonizer follows MOD (masking MOD pins the harmony);
 * input gain, master and output profile are MASTER. */
static uint8_t block_of_module(uint8_t module)
{
    switch (module) {
    case FLIP_MOD_GATE: return FLIP_MORPH_BLOCK_GATE;
    case FLIP_MOD_COMP: return FLIP_MORPH_BLOCK_COMP;
    case FLIP_MOD_DRIVE: return FLIP_MORPH_BLOCK_DRIVE;
    case FLIP_MOD_TONE: case FLIP_MOD_EQ:
        return FLIP_MORPH_BLOCK_AMP;
    case FLIP_MOD_CAB: return FLIP_MORPH_BLOCK_CAB;
    case FLIP_MOD_MOD: case FLIP_MOD_PITCH:
        return FLIP_MORPH_BLOCK_MOD; /* harmony morphs with MOD */
    case FLIP_MOD_DELAY: return FLIP_MORPH_BLOCK_DLY;
    case FLIP_MOD_REVERB: return FLIP_MORPH_BLOCK_REV;
    default: return FLIP_MORPH_BLOCK_MASTER;
    }
}
/* Block-enable bit -> morph block (bits 0..7 = GATE..REV). */
static const uint8_t enable_block[8] = {
    FLIP_MORPH_BLOCK_GATE, FLIP_MORPH_BLOCK_COMP,
    FLIP_MORPH_BLOCK_DRIVE, FLIP_MORPH_BLOCK_AMP,
    FLIP_MORPH_BLOCK_MOD, FLIP_MORPH_BLOCK_CAB,
    FLIP_MORPH_BLOCK_DLY, FLIP_MORPH_BLOCK_REV
};

void flip_morph_interpolate_cfg(const flip_fx_params_t *a,
                                const flip_fx_params_t *b,
                                uint32_t permille,
                                const flip_morph_config_t *cfg_in,
                                flip_fx_params_t *out)
{
    if (permille > 1000u) permille = 1000u;
    if (permille == 0u) { *out = *a; return; }
    flip_morph_config_t cfg;
    if (flip_morph_config_is_unset(cfg_in))
        flip_morph_config_default(&cfg);
    else {
        cfg = *cfg_in;
        flip_morph_config_sanitize(&cfg);
    }
    /* Effective per-block position, computed once per apply
     * (9 divisions) so the audio path stays cheap. */
    uint32_t eff[FLIP_MORPH_BLOCK_COUNT] = { 0 };
    for (int i = 0; i < FLIP_MORPH_BLOCK_COUNT; i++) {
        if (!(cfg.block_mask & (uint16_t)(1u << i))) {
            eff[i] = 0; /* masked: stays on side A */
            continue;
        }
        uint32_t e = (permille * cfg.amount[i]) / 100u;
        eff[i] = e > 1000u ? 1000u : e;
    }
    /* Start from A; every field below moves toward B only as
     * far as its block's effective position allows. */
    *out = *a;
    for (uint16_t id = 0; id < FLIP_PID_COUNT; id++) {
        const flip_param_meta_t *meta = flip_param_meta(id);
        int32_t va = 0, vb = 0;
        if (!meta || flip_param_get(a, id, &va) != 0 ||
            flip_param_get(b, id, &vb) != 0)
            continue;
        uint32_t e = eff[block_of_module(meta->module)];
        if (e == 0u || va == vb) continue; /* already A's value */
        if (!meta->morphable) {
            /* Discrete: B from this block's midpoint on. */
            if (e >= 500u) (void)flip_param_set(out, id, vb);
            continue;
        }
        /* int32 throughout: |vb-va| <= 870 (delay_ms; every
         * other morphable range is 0..100) and e <= 1000, so
         * the product fits with wide margin. No int64
         * division per PID in the audio path. */
        int32_t num = (vb - va) * (int32_t)e;
        int32_t rounded = num >= 0 ? (num + 500) / 1000
                                   : (num - 500) / 1000;
        (void)flip_param_set(out, id, va + rounded);
    }
    /* Non-PID fields: per-block enable bits flip with their
     * block; dither follows MASTER; the slot order flips only
     * when every reorderable block (GATE..CAB) is past its
     * midpoint, so masking any of them pins A's order. */
    out->enabled = a->enabled;
    for (int bit = 0; bit < 8; bit++) {
        if (eff[enable_block[bit]] >= 500u) {
            if (b->enabled & (uint8_t)(1u << bit))
                out->enabled |= (uint8_t)(1u << bit);
            else
                out->enabled &= (uint8_t)~(1u << bit);
        }
    }
    if (eff[FLIP_MORPH_BLOCK_MASTER] >= 500u)
        out->dither = b->dither;
    bool order_b = true;
    for (int i = FLIP_MORPH_BLOCK_GATE; i <= FLIP_MORPH_BLOCK_CAB;
         i++)
        if (eff[i] < 500u) order_b = false;
    if (order_b) memcpy(out->order, b->order, sizeof(out->order));
}

void flip_morph_interpolate(const flip_fx_params_t *a,
                            const flip_fx_params_t *b,
                            uint32_t permille,
                            flip_fx_params_t *out)
{
    if (permille > 1000u) permille = 1000u;
    if (permille == 1000u) { *out = *b; return; }
    flip_morph_interpolate_cfg(a, b, permille, NULL, out);
}

const char *flip_morph_mode_name(uint8_t mode)
{
    static const char *names[] = { "MAN", "RAMP", "HOLD", "AUTO" };
    return mode <= FLIP_MORPH_AUTO ? names[mode] : "?";
}
