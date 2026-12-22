#ifndef FLIP_APP_H
#define FLIP_APP_H

/*
 * flip_app.h — Application: presets, parameter editing, UI, audio
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * UI: two screens, PLAY (boot) and CHAIN (parameter list), with
 * SELECT/EDIT modes inside CHAIN. Original FLIPSIDE design; stock
 * panel behavior was study-only input to the semantics
 * (docs/parity-map.md), no stock UI/code/assets are copied.
 *
 * Controls (emulator keys in parentheses):
 *   HOME (h)              toggle PLAY <-> CHAIN (entering = SELECT)
 *   PUSH (Enter)          PLAY: open CHAIN in EDIT on the selected
 *                         parameter; CHAIN: toggle SELECT <-> EDIT
 *   LEFT / RIGHT          PLAY: previous / next preset;
 *                         CHAIN: move parameter selection (in EDIT
 *                         the mode stays EDIT)
 *   PARA (p)              PLAY only: next preset (legacy emulator
 *                         alias; no PARA pin on chip, ignored in CHAIN)
 *   encoder (up/down)     PLAY (quick edit) and CHAIN EDIT: edit the
 *                         selected parameter; CHAIN SELECT: move
 *                         the selection, one entry per detent, wraps
 *   VOL- / VOL+ (- / +)   preset master -/+ 5, both screens
 *   LEFT+RIGHT chord      CHAIN only: save current preset to the
 *                         flash bank (latched once, selection/nav
 *                         suppressed while held). In PLAY the chord
 *                         is just the two navigation edges; save
 *                         from CHAIN.
 *
 * Same-frame order is defined: save-chord latch, HOME, PUSH,
 * LEFT/RIGHT/PARA, VOL-/+, then the encoder in the resulting
 * screen/mode (so PUSH+encoder edits in the new mode, and
 * HOME+encoder acts on the new screen). Raw rising edges only;
 * a held button fires once (flip_control wiring is a later block).
 *
 * Volume pot (runtime, not preset state): flip_app_main_iter
 * samples flip_hal_read_volume_pct() (0..1000 permille). The first
 * sample after flip_app_init is the baseline: it adopts the pot
 * position as the runtime output trim with no overlay and no gain
 * jump (emulator baseline 1000 = unity, so untouched audio hashes
 * are unchanged; chip baseline adopts the real pot position).
 * Later samples update the stored reading silently; only a move
 * of more than 12 permille from the accepted runtime gain updates
 * the gain and shows the VOL overlay for 1200 ms (slow drift
 * accumulates against the accepted gain, so it still triggers).
 * VOL-/+ shows the same overlay with the preset master percent.
 * The runtime trim is separate from the preset MASTER parameter
 * (flip_master_volume mirrors the preset only) and is applied as
 * an integer output trim in flip_app_process_block.
 *
 * Presets persist in the flash bank (flip_bank.h): boot/navigation
 * loads the stored record, falling back to the factory preset when
 * the slot is empty or corrupt. Edits are explicit-save only: an
 * unsaved edit (UI shows "*") is discarded by navigating away.
 * 40 user slots are exposed (P01..P40, stock user-slot parity);
 * only 4 factory voicings exist, so an empty/corrupt slot N falls
 * back to voicing N mod 4 (P01/P05/... CLEAN, P02/P06/... CRUNCH,
 * P03/P07/... HIGH GAIN, P04/P08/... LEAD). Slots past P04 are
 * named "USER NN" until saved; no 40-preset factory table is
 * invented. The bank journal itself holds 128 slots; the app
 * exposes the first 40.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_hal.h"
#include "flip_dsp.h"
#include "flip_fx.h"
#include "flip_bank.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_PRESET_NAME_LEN 16
#define FLIP_FACTORY_PRESET_COUNT 4
#define FLIP_USER_PRESET_COUNT 40

typedef struct {
    char name[FLIP_PRESET_NAME_LEN];
    flip_fx_params_t fx;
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
/* Save current preset to its bank slot. 0 ok, <0 bank unavailable
 * or write failed (old record stays readable; see flip_bank.h). */
int flip_app_save_preset(void);
/* True when the current preset has unsaved edits. */
bool flip_app_preset_dirty(void);
/* Open bank for tests/editor, NULL when unavailable (factory-only). */
flip_bank_t *flip_app_bank(void);
uint8_t flip_app_selected_param(void);
/* UI screen/mode. Mode is meaningful in CHAIN; PLAY is quick-edit
 * (encoder edits immediately) and reports FLIP_MODE_SELECT. */
typedef enum { FLIP_SCREEN_PLAY = 0, FLIP_SCREEN_CHAIN } flip_screen_t;
typedef enum { FLIP_MODE_SELECT = 0, FLIP_MODE_EDIT } flip_edit_mode_t;
flip_screen_t flip_app_screen(void);
flip_edit_mode_t flip_app_edit_mode(void);
/* Runtime volume-pot trim in permille (0..1000, 1000 = unity
 * before the first main-iteration sample) and VOL overlay
 * visibility (expiry is evaluated in flip_app_main_iter). */
uint32_t flip_app_pot_permille(void);
bool flip_app_overlay_visible(void);
const char *flip_app_param_name(uint8_t param);
int flip_app_param_value(uint8_t param);
void flip_app_edit_param(int32_t delta);
void flip_app_tap_tempo(uint32_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* FLIP_APP_H */
