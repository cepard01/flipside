#ifndef FLIP_APP_H
#define FLIP_APP_H

/*
 * flip_app.h — Application: presets, parameter editing, UI, audio
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * Controls (emulator keys in parentheses):
 *   HOME (h) / PARA (p)   previous / next preset
 *   LEFT / RIGHT arrows   select parameter
 *   encoder (up/down)     edit selected parameter
 *   VOL- / VOL+ (- / +)   master volume
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_hal.h"
#include "flip_dsp.h"
#include "flip_fx.h"
#include "flip_morph.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_PRESET_NAME_LEN 16
#define FLIP_FACTORY_PRESET_COUNT 4

typedef struct {
    char name[FLIP_PRESET_NAME_LEN];
    flip_fx_params_t fx;    /* morph side A */
    flip_fx_params_t fx_b;  /* morph side B */
} flip_preset_t;

/* Editable parameters (encoder target). */
enum {
    FLIP_PARAM_DRIVE = 0,
    FLIP_PARAM_BASS,
    FLIP_PARAM_MID,
    FLIP_PARAM_TREBLE,
    FLIP_PARAM_GATE,
    FLIP_PARAM_COMP,
    FLIP_PARAM_DELAY_MS,
    FLIP_PARAM_DELAY_MIX,
    FLIP_PARAM_REVERB_MIX,
    FLIP_PARAM_MASTER,
    FLIP_PARAM_COUNT
};

extern uint8_t flip_preset_slot;       /* current preset index */
extern uint32_t flip_master_volume;    /* 0..1000 mirror of master param */
extern flip_fx_chain_t flip_fx;        /* live effects chain */
extern flip_morph_t flip_morph;         /* A<->B morph state */

void flip_app_init(void);

/* Process one audio block. */
void flip_app_process_block(const int16_t *in_l, const int16_t *in_r,
                            int16_t *out_l, int16_t *out_r,
                            uint32_t nframes);

/* Handle UI input: button mask (edge-detected internally) + encoder delta. */
void flip_app_handle_input(uint32_t buttons, int32_t encoder_delta);

/* Render current UI to the 240x240 display via HAL. */
void flip_app_render_ui(void);

/* One main-loop iteration. Returns 0 to continue, <0 to exit. */
int flip_app_main_iter(void);

/* Preset / parameter access (UI, tests, future editor protocol). */
uint8_t flip_app_preset_count(void);
const flip_preset_t *flip_app_current_preset(void);
void flip_app_load_preset(uint8_t slot);
uint8_t flip_app_selected_param(void);
const char *flip_app_param_name(uint8_t param);
int flip_app_param_value(uint8_t param);
void flip_app_edit_param(int32_t delta);
void flip_app_tap_tempo(uint32_t now_ms);
/* Morph controls (PARA knob, hold-switch, auto, MIDI CC). */
void flip_app_morph_knob(uint32_t permille);
void flip_app_morph_hold(bool held);
void flip_app_morph_auto(bool enabled, uint16_t bpm);
bool flip_app_morph_midi_cc(uint8_t cc, uint8_t value);
uint32_t flip_app_morph_permille(void);

#ifdef __cplusplus
}
#endif

#endif /* FLIP_APP_H */
