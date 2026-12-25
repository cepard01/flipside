#ifndef FLIP_FX_H
#define FLIP_FX_H

/*
 * flip_fx.h — FLIPSIDE effects chain (original implementation)
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * Signal chain (per channel unless noted):
 *   input gain -> DC blocker -> pitch/harmonizer wet (mono,
 *   pre-chain, flip_pitch.h) added to both channels
 *   -> noise gate -> compressor -> preamp/drive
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
#include "flip_pitch.h"
#include "flip_auto.h"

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
    FLIP_DRIVE_TAPE_BOOST = 4,   /* appended: warm saturated push,
                                    dark top, slight bass trim */
    FLIP_DRIVE_TREBLE_BOOST = 5, /* appended: bass-cut bright push
                                    into the amp (original voicing) */
    FLIP_DRIVE_PREAMP = 6,       /* appended: preamp-style drive,
                                    tighter/brighter than OD */
    FLIP_DRIVE_MODEL_COUNT = 7,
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
 * original four and never renumber; 4..6 append (block I),
 * 7 appends later (DOUBLER: short stereo widening delay,
 * opposite LFO per side), 8 appends after that (OBI WAH).
 * 9..12 append the SFX set (feature-level gap vs OpenPocket,
 * docs/openpocket-gap-map.md; original implementations, no
 * copied code/assets): RING MOD (RATE = carrier, DEPTH =
 * modulation amount), BITCRUSHER (RATE = sample hold,
 * DEPTH = bit reduction), SLICER (RATE = 8-step pattern
 * cycle, DEPTH = gate depth), LO-FI RADIO (RATE = band
 * tuning, DEPTH = dirt). All reuse RATE/DEPTH/MIX and the
 * existing mod_ap state slots: no new chain state, no POOL
 * growth, schema unchanged (same u8 field, wider range). */
enum {
    FLIP_MOD_CHORUS = 0, FLIP_MOD_PHASER = 1,
    FLIP_MOD_TREMOLO = 2, FLIP_MOD_FLANGER = 3,
    FLIP_MOD_VIBRATO = 4, FLIP_MOD_ROTARY = 5,
    FLIP_MOD_AUTO_WAH = 6, FLIP_MOD_DOUBLER = 7,
    FLIP_MOD_OBI_WAH = 8, /* appended: sample-and-hold wah, filter
                             jumps to a random step each LFO cycle
                             (set RATE to the beat: 2 Hz = 120 BPM) */
    FLIP_MOD_RING_MOD = 9,    /* appended SFX: ring modulator */
    FLIP_MOD_BITCRUSHER = 10, /* appended SFX: hold + quantize */
    FLIP_MOD_SLICER = 11,     /* appended SFX: rhythmic gate */
    FLIP_MOD_LOFI_RADIO = 12, /* appended SFX: band-pass dirt */
    FLIP_MOD_MODEL_COUNT = 13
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
 * persisted by the app in spare bank slot 123 -- selecting IR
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
/* User IR length: 256 taps (5.8 ms) direct convolution.
 * Feasibility (docs/ultrarig-gap-map.md): 512 MAC/frame stereo
 * worst case; 85 ms direct would be 7500 MAC/frame (infeasible).
 * The 85 ms mono partitioned-convolution DSP is implemented
 * standalone in flip_ir85.h (docs/ir85.md) but not yet wired
 * into this cab slot. Cab history is
 * int16 Q14 so doubling taps costs no POOL for history. */
#define FLIP_IR_MAX_TAPS 256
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
    FLIP_REVERB_DRIP_SPRING = 7, /* appended: spring voicing with
                                    attack-triggered resonant drip */
    FLIP_REVERB_MODEL_COUNT = 8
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

/* Split path B lite-mod models (duplicate MOD, no delay ring:
 * tremolo = LFO gain, phaser = 2 allpass stages, wah =
 * envelope state-variable band-pass; chorus/flanger/doubler
 * need the 2 KiB mono ring and do not fit, docs/split16.md). */
enum {
    FLIP_SPLIT_MOD_OFF = 0, FLIP_SPLIT_MOD_TREMOLO,
    FLIP_SPLIT_MOD_PHASER, FLIP_SPLIT_MOD_WAH,
    FLIP_SPLIT_MOD_COUNT
};

/* Block-instance accounting (split/16): main chain 8 slots +
 * split path B drive/amp-tone/cab (3) + up to 5 duplicate
 * lightweight blocks (gate/comp/drive2/EQ/mod) = 16 maximum
 * instances, fixed topology -- not 16 arbitrary blocks. */
#define FLIP_BLOCK_MAX 16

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
    /* Pitch/harmonizer (flip_pitch.h): preset state, persisted
     * in the "PH" record extension (flip_param.h), PIDs 26..30.
     * Not a slot-graph block: fixed pre-chain, mono wet added
     * before the reorderable slots. */
    flip_pitch_params_t pitch;
    /* Automation (flip_auto.h): assignable LFO/envelope,
     * preset state persisted in the "AU" record extension
     * (flip_param.h), PIDs 31..42. Applied by the app at
     * block rate over the morph-live set; the DSP chain
     * itself never reads it. */
    flip_auto_params_t auto_cfg;
    /* Parallel split A/B lite (gap-map block): a second mono
     * drive->amp-tone->cab path fed from the raw input, mixed
     * against the main chain before the tails bus. Mode 0 =
     * off (bit-identical legacy render). Persisted in the
     * "SP" record extension, PIDs 45..50. */
    struct {
        uint8_t mode;        /* 0 off, 1 MIX, 2 LR, 3 WIDE */
        uint8_t mix;         /* split level 0..100 */
        uint8_t drive_model; /* FLIP_DRIVE_* for path B */
        uint8_t drive;       /* path B drive 0..100 */
        uint8_t amp_model;   /* FLIP_AMP_* voicing for path B */
        uint8_t cab_model;   /* FLIP_CAB_* voicing (no user IR) */
        /* Duplicate lightweight blocks on path B (split/16,
         * docs/split16.md): second instances of the block
         * types whose state is O(1) -- gate, comp, a stacked
         * second drive, a mid EQ band and a lite mod
         * (tremolo / 2-stage phaser / auto-wah, no delay
         * ring). All default off (eq_mid 50 = flat = off),
         * so extras-off renders bit-identical to split lite.
         * Persisted in the "S2" record extension, PIDs
         * 51..61. Delay/reverb/cab-FIR duplicates do NOT
         * fit (buffers, docs/split16.md) and are not faked. */
        uint8_t gate_on;     /* duplicate GATE on path B */
        uint8_t gate;        /* threshold amount 0..100 */
        uint8_t comp_on;     /* duplicate COMP on path B */
        uint8_t comp;        /* compression amount 0..100 */
        uint8_t drive2_on;   /* stacked second DRIVE */
        uint8_t drive2_model;/* FLIP_DRIVE_* for drive 2 */
        uint8_t drive2;      /* drive 2 amount 0..100 */
        uint8_t eq_mid;      /* duplicate EQ mid band, 50=flat=off */
        uint8_t mod_model;   /* FLIP_SPLIT_MOD_* (0 = off) */
        uint8_t mod_rate;    /* 0..100 -> ~0.05..8 Hz */
        uint8_t mod_depth;   /* 0..100 */
    } split;
} flip_fx_params_t;

/* Enabled block instances in this param set, 0..FLIP_BLOCK_MAX
 * (see above). NULL = 0. Split extras count only while the
 * split path itself is on; EQ counts when eq_mid != 50. */
uint8_t flip_fx_block_count(const flip_fx_params_t *p);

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
        int32_t drive_hp_lp;           /* pre-drive bass-trim state */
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
        int16_t cab_hist[FLIP_IR_MAX_TAPS]; /* cab/IR history ring, Q14 (x>>7, sat +-2.0) */
        uint32_t cab_pos;
    } ch[2];

    int32_t cab_taps[64];              /* cab FIR coefficients (Q21) */
    int16_t ir_taps[FLIP_IR_MAX_TAPS]; /* user IR, Q15 (slot 123) */
    uint16_t ir_len;                   /* 0 = none loaded */
    bool cab_body_active; /* body peak non-flat (legacy cabs: off,
                           * bit-identical, zero realtime cost) */
    bool coefs_valid;     /* coefficients match params (set_params
                           * dirty-check: morph applies in the audio
                           * ISR only redesign what actually changed;
                           * false after init/memset = redesign all) */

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
    int32_t coef_drive_hp;   /* pre-drive bass trim 0..1 (0 = legacy) */
    /* Obi wah sample-and-hold state (runtime): deterministic LCG
     * picks the next filter step on each LFO phase wrap; the
     * coefficient glides to it so jumps chirp instead of click. */
    uint32_t obi_rng;
    int32_t obi_f, obi_f_target;
    uint32_t obi_last_phase;
    /* Drip spring state (runtime): attack envelope + resonant
     * band-pass ping whose centre glides down as it decays. */
    int32_t drip_env, drip_lp, drip_bp, drip_slow;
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
    /* Freeze (runtime, not preset state): while held, the
     * first FLIP_FX_FREEZE_FRAMES of processed output are
     * captured (mono mix: the chip POOL region has ~3 KiB
     * margin, a stereo buffer does not fit the cross link),
     * then looped with a crossfade under the live signal as
     * a sustained pad; release fades it out over ~12 ms.
     * Capture/playback share freeze_pos. */
    int16_t freeze_buf[1024];
    uint32_t freeze_pos;
    int32_t freeze_gain;      /* Q21 pad gain, ramped */
    int32_t freeze_lp[2];     /* playback smoothing state */
    bool freeze_held;         /* switch currently down */
    bool freeze_captured;     /* loop buffer is full */
    /* Relieve (runtime): true drops drive saturation to 1x
     * (no 2x oversampling) to save CPU without disabling
     * any effect. Default false = full quality. */
    bool relieve;
    bool nam_insert; /* runtime: NAM in-chain replaces DRIVE+AMP+split */
    /* Parallel split path B state (mono, lite): DC blocker,
     * 1x saturation post-LP, bass/treble shelves from the
     * split amp voicing, cab HP + presence + one-pole rolloff.
     * ~200 B: a second full chain (delay line + reverb alone
     * are ~90 KiB) cannot fit the POOL headroom (~0.5 KiB);
     * this is the proven-feasible subset. Runtime only. */
    int32_t split_dc_x, split_dc_y, split_lp, split_cab_lp;
    flip_biquad_t split_tone[2]; /* bass shelf, treble shelf */
    flip_biquad_t split_cab_hp, split_cab_pres;
    int32_t coef_split_gain, coef_split_bias, coef_split_post_lp;
    int32_t coef_split_level, coef_split_mix, coef_split_cab_lp;
    /* Duplicate-block state/coefs (split/16): 68 B state +
     * 36 B coefs = 104 B, inside the ~160 B POOL headroom
     * (docs/split16.md). mod_state is shared by the three
     * lite mod models (phaser x/y pairs / wah lp/bp/env);
     * only one model runs at a time. */
    int32_t split_gate_env, split_gate_gain;
    int32_t split_comp_env, split_comp_gain;
    int32_t split_drive2_lp;
    flip_biquad_t split_eq;      /* duplicate EQ mid peaking */
    int32_t split_mod_state[4];
    uint32_t split_mod_phase;
    int32_t coef_split_gate_thr;
    int32_t coef_split_comp_thr, coef_split_comp_makeup;
    int32_t coef_split_drive2_gain, coef_split_drive2_bias;
    int32_t coef_split_drive2_lp, coef_split_drive2_level;
    uint32_t coef_split_mod_inc;
    int32_t coef_split_mod_depth;
    int32_t peak_in;                   /* Q21 peak meters, decayed by app */
    int32_t peak_out;
    flip_pitch_t pitch;                /* harmonizer state + ring */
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
 * the crossfade covers the discontinuity. Retriggering while
 * a fade is still running restarts it at its midpoint instead
 * of zero, so switching faster than the fade cannot pin the
 * output to the frozen sample (audible gap under rapid
 * scrolling); an isolated switch gets the full fade. */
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
 * The app persists the authored taps in spare bank slot 123
 * (not in presets; the schema stores only cab_model). */
int flip_fx_load_ir(flip_fx_chain_t *fx, const int16_t *taps, uint32_t len);
/* Drop the user IR (cab model FLIP_CAB_IR falls back to a
 * built-in voicing); clears cab history like a load. */
void flip_fx_clear_ir(flip_fx_chain_t *fx);
uint16_t flip_fx_ir_len(const flip_fx_chain_t *fx);

/* Pitch/harmonizer note feed (main loop): the app forwards
 * the tuner detector's confident note so diatonic thirds pick
 * major/minor correctly. valid=false holds the last interval.
 * flip_fx_pitch_semitones reports the interval currently
 * sounding; flip_fx_pitch_note the last confident MIDI note
 * (-1 = none yet), for the PITCH screen. */
void flip_fx_set_pitch_note(flip_fx_chain_t *fx, uint8_t midi,
                            bool valid);
int flip_fx_pitch_semitones(const flip_fx_chain_t *fx);
int flip_fx_pitch_note(const flip_fx_chain_t *fx);
bool flip_fx_pitch_note_valid(const flip_fx_chain_t *fx);

#define FLIP_FX_FREEZE_FRAMES 1024u
/* Freeze pad: flip_fx_freeze_set(true) on switch press starts
 * capture of the processed output; once captured the loop
 * sustains under the live signal until set(false) fades it
 * out. Re-press re-captures. Runtime only, never persisted. */
void flip_fx_freeze_set(flip_fx_chain_t *fx, bool held);
bool flip_fx_freeze_active(const flip_fx_chain_t *fx);
/* Relieve: disable drive 2x oversampling (CPU saving, all
 * effects stay on). Runtime only. */
void flip_fx_set_relieve(flip_fx_chain_t *fx, bool relieve);
/* NAM in-chain lite: while on, DRIVE/AMP slots and the
 * parallel split are skipped (the app feeds NAM output into
 * the chain); gate/comp/mod/cab/delay/reverb still run. */
void flip_fx_set_nam_insert(flip_fx_chain_t *fx, bool on);
bool flip_fx_relieve(const flip_fx_chain_t *fx);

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
