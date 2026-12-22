#ifndef FLIP_APP_H
#define FLIP_APP_H

/*
 * flip_app.h — Application base (main loop, audio, state)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_hal.h"
#include "flip_dsp.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 *  Application state
 * ======================================================================== */

/* Current preset slot (0..79) */
extern uint8_t flip_preset_slot;

/* Master volume (0..1000) from physical pot */
extern uint32_t flip_master_volume;

/* Global audio processing chain state */
typedef struct {
    flip_dc_blocker_t dc_in;
    flip_dc_blocker_t dc_out;
    flip_biquad_t     bass;
    flip_biquad_t     treble;
    int32_t           gain_q21;      /* preamp gain */
    int32_t           master_q21;    /* master volume */
    int32_t           knee_q21;      /* soft ceiling knee */
    int32_t           ceil_q21;      /* soft ceiling ceiling */
} flip_audio_chain_t;

extern flip_audio_chain_t flip_chain;

/* ========================================================================
 *  Application lifecycle
 * ======================================================================== */

/* Initialize app state (called once at boot). */
void flip_app_init(void);

/* Process one audio block. Called from the HAL audio ISR / emulator callback. */
void flip_app_process_block(const int16_t *in_l, const int16_t *in_r,
                            int16_t *out_l, int16_t *out_r,
                            uint32_t nframes);

/* Handle UI input (buttons / encoder). Called from main loop. */
void flip_app_handle_input(uint32_t buttons, int32_t encoder_delta);

/* Render current UI to the display. Called from main loop. */
void flip_app_render_ui(void);

/* Run one iteration of the main loop. Returns 0 to continue, <0 to exit. */
int flip_app_main_iter(void);

#ifdef __cplusplus
}
#endif

#endif /* FLIP_APP_H */
