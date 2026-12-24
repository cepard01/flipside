#ifndef FLIP_FX_H
#define FLIP_FX_H

/*
 * flip_fx.h — FLIPSIDE effects chain (original implementation)
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * Signal chain (per channel unless noted):
 *   input gain -> DC blocker -> noise gate -> compressor -> preamp/drive
 *   -> amp model (tone stack + 3-band EQ) -> modulation -> cab simulation
 *   -> stereo delay (tap tempo) -> stereo reverb -> global 5-band EQ
 *   -> master volume
 *   -> soft ceiling/limiter -> DC blocker -> optional TPDF dither
 *
 * Host samples are int16 Q15; internally everything is Q21 fixed point with
 * headroom above 1.0 so drive stages can saturate musically instead of
 * clipping at full scale. The same source compiles for the PC emulator and
 * for the pi32v2 chip; only the HAL differs.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include <stdint.h>
#include <stdbool.h>
#include "flip_dsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Drive pedal models (mockup DRIVE block). Legacy names are
 * aliases for the first three voicings. */
enum {
    FLIP_DRIVE_BOOST = 0,
    FLIP_DRIVE_OD = 1,
    FLIP_DRIVE_DIST = 2,
    FLIP_DRIVE_FUZZ = 3,
    FLIP_DRIVE_MODEL_COUNT = 4,
    FLIP_DRIVE_CLEAN = FLIP_DRIVE_BOOST,
    FLIP_DRIVE_CRUNCH = FLIP_DRIVE_OD,
    FLIP_DRIVE_HIGH_GAIN = FLIP_DRIVE_DIST
};
/* Amp models (mockup AMP block): gain structure + tone-stack
 * voicing. 20 original voicings, generic names only. IDs 0..5
 * are the original six and never renumber (stored presets and
 * editor values keep their meaning); new models append. */
enum {
    FLIP_AMP_CLEAN = 0, FLIP_AMP_CRUNCH = 1, FLIP_AMP_LEAD = 2,
    FLIP_AMP_BRIT = 3, FLIP_AMP_TWEED = 4, FLIP_AMP_RECTO = 5,
    FLIP_AMP_CHIME = 6, FLIP_AMP_WARM = 7, FLIP_AMP_JAZZ = 8,
    FLIP_AMP_SURF = 9, FLIP_AMP_EDGE = 10, FLIP_AMP_BLUES = 11,
    FLIP_AMP_STACK = 12, FLIP_AMP_GRIT = 13, FLIP_AMP_SLUDGE = 14,
    FLIP_AMP_THRASH = 15, FLIP_AMP_TIGHT = 16, FLIP_AMP_DOOM = 17,
    FLIP_AMP_SOLO = 18, FLIP_AMP_ACOUSTIC = 19,
    FLIP_AMP_MODEL_COUNT = 20
};
/* Modulation models (mockup MOD block). IDs 0..3 are the
 * original four and never renumber; 4..6 append (block I,
 * stock-like count of 7, original implementations). */
enum {
    FLIP_MOD_CHORUS = 0, FLIP_MOD_PHASER = 1,
    FLIP_MOD_TREMOLO = 2, FLIP_MOD_FLANGER = 3,
    FLIP_MOD_VIBRATO = 4, FLIP_MOD_ROTARY = 5,
    FLIP_MOD_AUTO_WAH = 6,
    FLIP_MOD_MODEL_COUNT = 7
};
/* Delay models: DIGITAL ping-pong taps, ANALOG dark feedback,
 * TAPE saturated feedback, PING-PONG full L/R alternation,
 * DUCKING (repeats duck under the dry signal), DOTTED (3/4 +
 * full rhythmic taps), DUAL (1/2 + full taps both sides),
 * REVERSE (previous segment played backwards), MODULATED
 * (chorused repeats). IDs 0..3 never renumber; 4..8 append
 * (stock-like count of 9). */
enum {
    FLIP_DELAY_DIGITAL = 0, FLIP_DELAY_ANALOG = 1,
    FLIP_DELAY_TAPE = 2, FLIP_DELAY_PINGPONG = 3,
    FLIP_DELAY_DUCKING = 4, FLIP_DELAY_DOTTED = 5,
    FLIP_DELAY_DUAL = 6, FLIP_DELAY_REVERSE = 7,
    FLIP_DELAY_MODULATED = 8,
    FLIP_DELAY_MODEL_COUNT = 9
};
/* Cab models: 20 original FIR voicings + user short IR
 * (<=128 taps, loaded via flip_fx_load_ir / editor protocol and
 * persisted by the app in spare bank slot 124 -- selecting IR
 * with none loaded falls back to 2X12, never silence). Default 2X12
 * = original voicing. IDs 0..3 are the original four (IR stays
 * at 3 so stored presets keep their meaning); the other 17
 * built-in voicings append at 4..20, so FLIP_CAB_MODEL_COUNT
 * (21 selectable) = FLIP_CAB_BUILTIN_COUNT (20) + user IR. */
enum {
    FLIP_CAB_2X12 = 0, FLIP_CAB_1X12 = 1, FLIP_CAB_4X12 = 2,
    FLIP_CAB_IR = 3,
    FLIP_CAB_1X10 = 4, FLIP_CAB_2X10 = 5, FLIP_CAB_4X10 = 6,
    FLIP_CAB_1X15 = 7, FLIP_CAB_2X15 = 8,
    FLIP_CAB_OPEN_1X12 = 9, FLIP_CAB_OPEN_2X12 = 10,
    FLIP_CAB_CLOSED_2X12 = 11, FLIP_CAB_VINTAGE_4X12 = 12,
    FLIP_CAB_MODERN_4X12 = 13, FLIP_CAB_BRIGHT_1X12 = 14,
    FLIP_CAB_DARK_2X12 = 15, FLIP_CAB_SCOOP_4X12 = 16,
    FLIP_CAB_MID_2X12 = 17, FLIP_CAB_SMALL_1X8 = 18,
    FLIP_CAB_SUB_2X12 = 19, FLIP_CAB_AIR_2X12 = 20,
    FLIP_CAB_MODEL_COUNT = 21,
    FLIP_CAB_BUILTIN_COUNT = 20
};
#define FLIP_IR_MAX_TAPS 128
/* Reverb models: HALL long, ROOM short, PLATE bright, SPRING
 * boingy, SWELL (slow-attack wet), SHIMMER (octave sheen from
 * a rectified, low-passed tail -- not a true pitch shift),
 * CLOUD (very long, dark, extra-diffused). IDs 0..3 never
 * renumber; 4..6 append (stock-like count of 7). */
enum {
    FLIP_REVERB_HALL = 0, FLIP_REVERB_ROOM = 1,
    FLIP_REVERB_PLATE = 2, FLIP_REVERB_SPRING = 3,
    FLIP_REVERB_SWELL = 4, FLIP_REVERB_SHIMMER = 5,
    FLIP_REVERB_CLOUD = 6,
    FLIP_REVERB_MODEL_COUNT = 7
};

/* Effect enable bits (flip_fx_params_t.enabled) */
#define FLIP_FX_GATE    (1u << 0)
#define FLIP_FX_COMP    (1u << 1)
#define FLIP_FX_DRIVE   (1u << 2)
#define FLIP_FX_AMP     (1u << 3)
#define FLIP_FX_MOD     (1u << 4)
#define FLIP_FX_TONE    FLIP_FX_AMP /* legacy alias */
#define FLIP_FX_EQ      FLIP_FX_MOD /* legacy alias: EQ lives in AMP */
#define FLIP_FX_CAB     (1u << 5)
#define FLIP_FX_DELAY   (1u << 6)
#define FLIP_FX_REVERB  (1u << 7)
#define FLIP_FX_ALL     0xFFu

/* Preset parameters. Knob-style values are 0..100 unless noted. */
typedef struct {
    uint8_t  enabled;        /* FLIP_FX_* bitmask */
    uint8_t  drive_model;    /* FLIP_DRIVE_* */
    uint8_t  input_gain;     /* 0..100, 50 = unity */
    uint8_t  gate;           /* threshold amount 0..100 */
    uint8_t  comp;           /* compression amount 0..100 */
    uint8_t  drive;          /* preamp gain 0..100 */
    uint8_t  bass;           /* tone stack, 50 = flat */
    uint8_t  mid;
    uint8_t  treble;
    uint8_t  eq_low;         /* parametric EQ, 50 = flat */
    uint8_t  eq_mid;
    uint8_t  eq_high;
    uint16_t delay_ms;       /* 30..900 ms */
    uint8_t  delay_fb;       /* feedback 0..95 */
    uint8_t  delay_mix;      /* 0..100 */
    uint8_t  reverb_mix;     /* 0..100 */
    uint8_t  reverb_decay;   /* 0..100 */
    uint8_t  master;         /* master volume 0..100 */
    bool     dither;         /* TPDF dither on Q21 -> Q15 output */
    uint8_t  output_profile; /* 0 headphones, 1 amp/cab, 2 mixer/PA */
    uint8_t  delay_model;    /* FLIP_DELAY_* */
    uint8_t  reverb_model;   /* FLIP_REVERB_* */
    uint8_t  amp_model;      /* FLIP_AMP_* */
    uint8_t  mod_model;      /* FLIP_MOD_* */
    uint8_t  mod_rate;       /* 0..100 -> ~0.05..8 Hz */
    uint8_t  mod_depth;      /* 0..100 */
    uint8_t  mod_mix;        /* 0..100 */
    uint8_t  cab_model;      /* FLIP_CAB_* */
    /* Slot graph order: permutation of module IDs 0..7
     * (GATE,COMP,DRIVE,AMP,MOD,CAB,DELAY/REVERB tails bus).
     * Invalid permutation -> default order in set_params. */
    uint8_t  order[8];
} flip_fx_params_t;

/* Global 5-band output EQ: room/output correction, NOT preset
 * state. It sits post-chain (after stereo reverb) and pre-master,
 * so it survives preset changes and the master knob/ceiling still
 * bound the result. Bands: 80 Hz low shelf, 250/800/2500 Hz
 * peaking, 8 kHz high shelf. Gains are half-dB steps, -24..+24
 * (+/-12 dB). Flat or disabled bypasses the biquads entirely
 * (bit-identical output, zero realtime cost). */
#define FLIP_GEQ_BANDS 5
#define FLIP_GEQ_GAIN_X2_MAX 24
typedef struct {
    bool enabled;
    int8_t gain_x2[FLIP_GEQ_BANDS]; /* half-dB, -24..+24 */
} flip_global_eq_t;
extern const uint16_t flip_geq_freq_hz[FLIP_GEQ_BANDS];

/* Opaque-ish chain state; allocate statically (delay/reverb buffers inside).
 * Size is a few tens of KiB, intended for the chip POOL / emulator BSS. */
#define FLIP_FX_DELAY_MAX_MS 900u
#define FLIP_FX_DELAY_SAMPLES ((FLIP_FX_DELAY_MAX_MS * 44118u) / 1000u)

typedef struct flip_fx_chain flip_fx_chain_t;
struct flip_fx_chain {
    flip_fx_params_t params;
    flip_global_eq_t geq;                 /* global, not per-preset */
    flip_biquad_t geq_biquad[2][FLIP_GEQ_BANDS];
    bool geq_active;                      /* enabled && any gain != 0 */

    /* Per-channel filter/dynamics state (Q21 wide). */
    struct {
        int32_t dc_in_x, dc_in_y, dc_out_x, dc_out_y;
        int32_t gate_env, gate_gain;
        int32_t comp_env, comp_gain;
        int32_t drive_lp;              /* post-drive one-pole state */
        /* 2x-oversampled saturation state (block I): previous
         * gained inputs for midpoint interpolation and previous
         * shaped midpoint/sample for [1 2 1]/4 decimation. */
        int32_t drive_os_x1, drive_os_x2;
        int32_t drive_os_sm, drive_os_sx;
        flip_biquad_t tone[3];         /* bass shelf, mid peak, treble shelf */
        flip_biquad_t eq[3];           /* low shelf, mid peak, high shelf */
        flip_biquad_t cab_hp;          /* cab high-pass */
        flip_biquad_t cab_body;        /* cab body resonance peak */
        flip_biquad_t cab_pres;        /* cab presence peak */
        int32_t cab_hist[FLIP_IR_MAX_TAPS]; /* cab/IR history ring */
        uint32_t cab_pos;
    } ch[2];

    int32_t cab_taps[64];              /* cab FIR coefficients (Q21) */
    int16_t ir_taps[FLIP_IR_MAX_TAPS]; /* user IR, Q15 (slot 124) */
    uint16_t ir_len;                   /* 0 = none loaded */
    bool cab_body_active; /* body peak non-flat (legacy cabs: off,
                           * bit-identical, zero realtime cost) */

    /* Mono delay line (int16 storage) with stereo ping-pong taps. */
    int16_t delay_buf[FLIP_FX_DELAY_SAMPLES];
    uint32_t delay_pos;
    uint32_t delay_len;                /* current delay in samples */
    uint32_t last_tap_ms;              /* tap-tempo state, 0 = none */

    /* Schroeder reverb: 4 feedback combs + 2 series allpasses, per channel
     * via offset reads into shared buffers. */
    /* Exact-length flat buffers (comb 1557+1617+1491+1422, allpass
     * 556+441): the old [4][1700]/[2][640] rectangles wasted ~2 KiB
     * of SRAM. Offsets live in dsp/flip_fx.c beside the lengths. */
    int16_t comb_buf[1557 + 1617 + 1491 + 1422];
    uint32_t comb_pos[4];
    int32_t comb_lp[4];
    int16_t ap_buf[556 + 441];
    uint32_t ap_pos[2];

    /* Coefficients precomputed in flip_fx_set_params (Q21): the audio
     * path must never call pow()/exp()/log() per sample. */
    int32_t coef_in_gain, coef_master, coef_dly_mix, coef_dly_fb;
    int32_t coef_rev_mix, coef_gate_thr, coef_comp_thr, coef_comp_makeup;
    int32_t coef_drive_gain, coef_drive_bias, coef_drive_lp, coef_drive_level;
    int32_t coef_rev_fb;
    int32_t coef_rev_damp;   /* comb low-pass amount by model */
    /* Modulation: stereo modulated delay (chorus/flanger),
     * 4-stage allpass (phaser), LFO gain (tremolo). 1024-sample
     * ring = 23 ms, enough for chorus centre + depth. */
    int16_t mod_buf[2][1024];
    uint32_t mod_pos;
    uint32_t mod_phase;      /* LFO phase accumulator (turns) */
    uint32_t coef_mod_inc;   /* phase increment per sample */
    int32_t coef_mod_depth, coef_mod_mix;
    int32_t mod_ap_x[2][4], mod_ap_y[2][4];
    int32_t delay_lp;        /* analog/tape feedback filter state */
    int32_t delay_env;       /* DUCKING dry-envelope follower */
    uint32_t delay_rev_pos;  /* REVERSE segment position counter */
    uint32_t delay_mod_phase; /* MODULATED repeat LFO phase */
    int32_t rev_swell_gain;  /* SWELL wet attack gain (Q21) */
    int32_t rev_shimmer_lp;  /* SHIMMER/CLOUD wet low-pass */
    int32_t rev_shimmer_dc;  /* SHIMMER rectified-tail DC tracker */
    /* Preset-switch spillover + gapless crossfade (block L):
     * when the new preset disables delay/reverb, the old tails
     * keep running on silence input at the old mix/feedback for
     * FLIP_FX_SPILL_SAMPLES with a final fade, instead of being
     * cut at the switch. fade_* blends the first samples after
     * a switch from the last pre-switch output sample, so a
     * master/drive/model jump cannot click. smooth_* are the
     * per-sample one-pole versions of master/delay-mix/reverb-
     * mix (targets stay in coef_*), so live edits and preset
     * loads ramp over ~3 ms instead of stepping. */
    int32_t smooth_master, smooth_dly_mix, smooth_rev_mix;
    int32_t spill_dly_mix, spill_dly_fb;
    uint32_t spill_dly_len, spill_dly_left;
    int32_t spill_rev_mix, spill_rev_fb, spill_rev_damp;
    uint32_t spill_rev_left;
    int32_t fade_from[2];
    uint32_t fade_pos;                 /* >= FLIP_FX_FADE_SAMPLES: idle */
    int32_t last_out[2];               /* Q21, pre-dither */
    uint32_t rng;                      /* dither LCG state */
    int32_t peak_in;                   /* Q21 peak meters, decayed by app */
    int32_t peak_out;
};

/* Initialize chain state and coefficients from params. */
void flip_fx_init(flip_fx_chain_t *fx, const flip_fx_params_t *params);

/* Apply new parameters (recomputes filter coefficients, keeps delay/reverb
 * tails running so live edits do not click or cut ambience). */
void flip_fx_set_params(flip_fx_chain_t *fx, const flip_fx_params_t *params);

/* Preset/scene switch: set_params plus spillover (old delay/
 * reverb tails survive a switch to a preset that disables them,
 * decaying on silence input) and a short output crossfade from
 * the last pre-switch sample (gapless switching). A single
 * delay line means a delay-time change still retimes repeats;
 * the crossfade covers the discontinuity. */
#define FLIP_FX_SPILL_SAMPLES (3u * 44118u)
#define FLIP_FX_FADE_SAMPLES 512u
void flip_fx_preset_switch(flip_fx_chain_t *fx,
                           const flip_fx_params_t *params);
bool flip_fx_spillover_active(const flip_fx_chain_t *fx);

/* Global EQ: set (clamps gains, redesigns biquads preserving
 * state) / read. flip_fx_set_params never touches it, so preset
 * loads keep the output correction. */
void flip_fx_set_global_eq(flip_fx_chain_t *fx,
                           const flip_global_eq_t *eq);
const flip_global_eq_t *flip_fx_global_eq(const flip_fx_chain_t *fx);

/* Clear delay/reverb/filter state (e.g. on preset change if desired). */
void flip_fx_reset_tails(flip_fx_chain_t *fx);

/* Load a user cab IR (int16 Q15 taps, 1..FLIP_IR_MAX_TAPS).
 * Validates (non-NULL, non-silent), gain-stages so sum|taps| <= 2.0,
 * clears cab history. Returns 0 ok, -1 rejected (old IR kept).
 * The app persists the authored taps in spare bank slot 124
 * (not in presets; the schema stores only cab_model). */
int flip_fx_load_ir(flip_fx_chain_t *fx, const int16_t *taps, uint32_t len);
/* Drop the user IR (cab model FLIP_CAB_IR falls back to a
 * built-in voicing); clears cab history like a load. */
void flip_fx_clear_ir(flip_fx_chain_t *fx);
uint16_t flip_fx_ir_len(const flip_fx_chain_t *fx);

/* Tap tempo: call on each tap with a monotonic millisecond clock.
 * Returns the resulting delay time in ms (unchanged on first tap). */
uint16_t flip_fx_tap_tempo(flip_fx_chain_t *fx, uint32_t now_ms);

/* Process one stereo block: int16 Q15 in, int16 Q15 out.
 * in_l/in_r may be NULL for silence. nframes <= FLIP_BLOCK_SIZE expected
 * but any count works. */
void flip_fx_process(flip_fx_chain_t *fx,
                     const int16_t *in_l, const int16_t *in_r,
                     int16_t *out_l, int16_t *out_r,
                     uint32_t nframes);

#ifdef __cplusplus
}
#endif

#endif /* FLIP_FX_H */
