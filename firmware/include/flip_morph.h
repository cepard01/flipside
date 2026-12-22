#ifndef FLIP_MORPH_H
#define FLIP_MORPH_H
/*
 * flip_morph.h — A<->B morph: the FLIPSIDE differentiator.
 * Every preset has two sides; morph continuously interpolates all
 * continuous parameters between them. Controls: PARA knob, hold-switch
 * ramp, tempo-synced auto-morph, MIDI CC (expression pedal via Chocolate
 * Plus or any controller). Per-parameter smoothing avoids zipper noise.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_fx.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { FLIP_MORPH_MANUAL=0, FLIP_MORPH_RAMP, FLIP_MORPH_AUTO };

typedef struct {
    flip_fx_params_t a, b;      /* the two sides */
    int32_t pos_q16;            /* commanded position 0..65536 */
    int32_t smooth_q16;         /* smoothed position actually applied */
    uint8_t mode;
    bool    hold_active;        /* hold-switch currently held */
    int8_t  ramp_dir;           /* +1 toward B, -1 toward A */
    uint32_t ramp_ms;           /* full A->B ramp time, default 1200 */
    uint16_t auto_bpm;          /* auto-morph tempo, default 120 */
    uint32_t auto_phase;        /* samples into the auto cycle */
    uint8_t midi_cc;            /* learned CC number, 0xFF = none */
    bool    midi_learn;         /* next CC received becomes morph CC */
    int32_t last_applied_q16;   /* for change detection */
} flip_morph_t;

void flip_morph_init(flip_morph_t *m, const flip_fx_params_t *a,
                     const flip_fx_params_t *b);
/* Replace sides, keeping position (preset/scene change). */
void flip_morph_set_sides(flip_morph_t *m, const flip_fx_params_t *a,
                          const flip_fx_params_t *b);
/* PARA knob / expression: permille 0..1000. Cancels ramp/auto. */
void flip_morph_set_knob(flip_morph_t *m, uint32_t permille);
/* Hold-switch: press starts ramp toward the opposite side, release stops
 * mid-way (that in-between tone is a feature). */
void flip_morph_hold(flip_morph_t *m, bool held);
void flip_morph_set_ramp_ms(flip_morph_t *m, uint32_t ms);
void flip_morph_set_auto(flip_morph_t *m, bool enabled, uint16_t bpm);
/* MIDI CC input. In learn mode the first CC seen is bound. Returns true
 * if this CC drove the morph. */
bool flip_morph_midi_cc(flip_morph_t *m, uint8_t cc, uint8_t value);
void flip_morph_midi_learn(flip_morph_t *m, bool learn);
/* Advance time by nframes (call once per audio block). Returns true when
 * the smoothed position moved enough to re-apply parameters. */
bool flip_morph_advance(flip_morph_t *m, uint32_t nframes);
/* Interpolated parameters at the current smoothed position. */
void flip_morph_current_params(const flip_morph_t *m, flip_fx_params_t *out);
uint32_t flip_morph_permille(const flip_morph_t *m); /* smoothed 0..1000 */
#ifdef __cplusplus
}
#endif
#endif
