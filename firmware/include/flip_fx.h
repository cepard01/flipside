#ifndef FLIP_FX_H
#define FLIP_FX_H

/*
 * flip_fx.h — FLIPSIDE effects chain (original implementation)
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * Signal chain (per channel unless noted):
 *   input gain -> DC blocker -> noise gate -> compressor -> preamp/drive
 *   -> Bass/Mid/Treble tone stack -> 3-band parametric EQ -> cab simulation
 *   -> stereo delay (tap tempo) -> stereo reverb -> master volume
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

/* Drive models */
enum {
    FLIP_DRIVE_CLEAN = 0,
    FLIP_DRIVE_CRUNCH = 1,
    FLIP_DRIVE_HIGH_GAIN = 2,
    FLIP_DRIVE_MODEL_COUNT = 3
};

/* Effect enable bits (flip_fx_params_t.enabled) */
#define FLIP_FX_GATE    (1u << 0)
#define FLIP_FX_COMP    (1u << 1)
#define FLIP_FX_DRIVE   (1u << 2)
#define FLIP_FX_TONE    (1u << 3)
#define FLIP_FX_EQ      (1u << 4)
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
    /* Slot graph order: permutation of module IDs 0..7
     * (GATE,COMP,DRIVE,TONE,EQ,CAB,MOD,DELAY/REVERB tails bus).
     * Invalid permutation -> default order in set_params. */
    uint8_t  order[8];
} flip_fx_params_t;

/* Opaque-ish chain state; allocate statically (delay/reverb buffers inside).
 * Size is a few tens of KiB, intended for the chip POOL / emulator BSS. */
#define FLIP_FX_DELAY_MAX_MS 900u
#define FLIP_FX_DELAY_SAMPLES ((FLIP_FX_DELAY_MAX_MS * 44118u) / 1000u)

typedef struct flip_fx_chain flip_fx_chain_t;
struct flip_fx_chain {
    flip_fx_params_t params;

    /* Per-channel filter/dynamics state (Q21 wide). */
    struct {
        int32_t dc_in_x, dc_in_y, dc_out_x, dc_out_y;
        int32_t gate_env, gate_gain;
        int32_t comp_env, comp_gain;
        int32_t drive_lp;              /* post-drive one-pole state */
        flip_biquad_t tone[3];         /* bass shelf, mid peak, treble shelf */
        flip_biquad_t eq[3];           /* low shelf, mid peak, high shelf */
        flip_biquad_t cab_hp;          /* cab high-pass */
        flip_biquad_t cab_pres;        /* cab presence peak */
        int32_t cab_hist[48];          /* cab FIR history ring */
        uint32_t cab_pos;
    } ch[2];

    int32_t cab_taps[48];              /* cab FIR coefficients (Q21) */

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
    uint32_t rng;                      /* dither LCG state */
    int32_t peak_in;                   /* Q21 peak meters, decayed by app */
    int32_t peak_out;
};

/* Initialize chain state and coefficients from params. */
void flip_fx_init(flip_fx_chain_t *fx, const flip_fx_params_t *params);

/* Apply new parameters (recomputes filter coefficients, keeps delay/reverb
 * tails running so live edits do not click or cut ambience). */
void flip_fx_set_params(flip_fx_chain_t *fx, const flip_fx_params_t *params);

/* Clear delay/reverb/filter state (e.g. on preset change if desired). */
void flip_fx_reset_tails(flip_fx_chain_t *fx);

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
