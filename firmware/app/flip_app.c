/*
 * flip_app.c — Application base (main loop, audio, state)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_app.h"
#include "flip_hal.h"
#include "flip_dsp.h"
#include <string.h>
#include <stdio.h>

/* ========================================================================
 *  Application state
 * ======================================================================== */

uint8_t flip_preset_slot = 0;
uint32_t flip_master_volume = 1000; /* 0..1000 */

flip_audio_chain_t flip_chain;

/* ========================================================================
 *  Tone stack coefficient helpers
 * ======================================================================== */

/* Simple biquad low-shelf / high-shelf coefficient generation (Q21).
 * These are placeholders; replace with proper RBJ formulas as needed. */
static void flip_make_lowshelf(int32_t freq_hz, int32_t gain_db,
                               flip_biquad_t *bq)
{
    /* Placeholder: gentle shelf, flat response */
    flip_biquad_init(bq,
                     FLIP_Q21_ONE, 0, 0,
                     0, 0);
    (void)freq_hz;
    (void)gain_db;
}

static void flip_make_highshelf(int32_t freq_hz, int32_t gain_db,
                                flip_biquad_t *bq)
{
    flip_biquad_init(bq,
                     FLIP_Q21_ONE, 0, 0,
                     0, 0);
    (void)freq_hz;
    (void)gain_db;
}

/* ========================================================================
 *  Initialization
 * ======================================================================== */

void flip_app_init(void)
{
    /* DC blockers: r = 0.9978 in Q21 = 2092558 */
    flip_dc_blocker_init(&flip_chain.dc_in,  2092558);
    flip_dc_blocker_init(&flip_chain.dc_out, 2086663);

    /* Tone stack: bass 300 Hz, treble 5000 Hz, neutral gain */
    flip_make_lowshelf(300, 0, &flip_chain.bass);
    flip_make_highshelf(5000, 0, &flip_chain.treble);

    flip_chain.gain_q21  = FLIP_Q21_ONE;   /* 0 dB */
    flip_chain.master_q21 = FLIP_Q21_ONE;  /* 0 dB */
    flip_chain.knee_q21   = (int32_t)(0.891 * FLIP_Q21_ONE);
    flip_chain.ceil_q21   = FLIP_Q21_ONE - 1;

    flip_log("flip_app: initialized (preset %u)\n", flip_preset_slot);
}

/* ========================================================================
 *  Audio block processing
 * ======================================================================== */

void flip_app_process_block(const int16_t *in_l, const int16_t *in_r,
                            int16_t *out_l, int16_t *out_r,
                            uint32_t nframes)
{
    uint32_t i;

    for (i = 0; i < nframes; i++) {
        /* --- Input: convert Q15 -> Q21, default to silence if NULL --- */
        int32_t x_l = in_l ? flip_q15_to_q21(in_l[i]) : 0;
        int32_t x_r = in_r ? flip_q15_to_q21(in_r[i]) : 0;

        /* --- DC blocker (input) --- */
        x_l = flip_dc_blocker_process(&flip_chain.dc_in, x_l);
        x_r = flip_dc_blocker_process(&flip_chain.dc_in, x_r);

        /* --- Preamp gain --- */
        x_l = flip_apply_gain(x_l, flip_chain.gain_q21);
        x_r = flip_apply_gain(x_r, flip_chain.gain_q21);

        /* --- Tone stack (bass / treble) --- */
        x_l = flip_biquad_process(&flip_chain.bass, x_l);
        x_r = flip_biquad_process(&flip_chain.bass, x_r);
        x_l = flip_biquad_process(&flip_chain.treble, x_l);
        x_r = flip_biquad_process(&flip_chain.treble, x_r);

        /* --- Soft ceiling / limiter --- */
        x_l = flip_soft_ceiling(x_l, flip_chain.knee_q21, flip_chain.ceil_q21);
        x_r = flip_soft_ceiling(x_r, flip_chain.knee_q21, flip_chain.ceil_q21);

        /* --- Master volume --- */
        x_l = flip_apply_gain(x_l, flip_chain.master_q21);
        x_r = flip_apply_gain(x_r, flip_chain.master_q21);

        /* --- DC blocker (output) --- */
        x_l = flip_dc_blocker_process(&flip_chain.dc_out, x_l);
        x_r = flip_dc_blocker_process(&flip_chain.dc_out, x_r);

        /* --- Output: Q21 -> Q15 --- */
        out_l[i] = flip_q21_to_q15(x_l);
        out_r[i] = flip_q21_to_q15(x_r);
    }
}

/* ========================================================================
 *  Input handling
 * ======================================================================== */

void flip_app_handle_input(uint32_t buttons, int32_t encoder_delta)
{
    (void)buttons;
    (void)encoder_delta;
    /* TODO: implement preset navigation, parameter editing, save, etc. */
}

/* ========================================================================
 *  UI rendering (placeholder)
 * ======================================================================== */

void flip_app_render_ui(void)
{
    /* TODO: draw preset name, level meters, parameter values on LCD */
    static uint32_t frame = 0;
    frame++;
    if ((frame % 60) == 0) {
        flip_log("flip_app: preset %u, volume %u\n",
                 flip_preset_slot, flip_master_volume);
    }
}

/* ========================================================================
 *  Main loop iteration
 * ======================================================================== */

int flip_app_main_iter(void)
{
    uint32_t buttons = flip_hal_read_buttons();
    int32_t  enc = flip_hal_read_encoder_delta();

    flip_app_handle_input(buttons, enc);
    flip_app_render_ui();

    /* Feed watchdog */
    flip_hal_wdt_feed();

    return 0;
}
