#ifndef FLIP_APP_H
#define FLIP_APP_H

/*
 * flip_app.h — Application: presets, parameter editing, UI, audio
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * UI: eleven screens (ui_mode_t below; docs/ui-foundation.md).
 * Faithful-mockup plan: stage 0 foundation (2bpp Archivo/Plex
 * fonts, exact tokens, status bar/topbar/hint pill), stage 1
 * HOME and stage A lists (CHAIN blocks, PRESETS, MODEL,
 * SETTINGS) landed 2026-12-23; PARAM/TUNER/METRO/LOOPER/
 * SCENE/STAGE bodies still use the legacy 5x7 font until
 * their stage.
 * HOME (boot) is the play screen, CHAIN the block list,
 * PRESETS the 40-slot list, MODEL the per-block model list,
 * PARAM the large-value editor; TUNER (autocorrelation pitch)
 * METRO (click audio) and LOOPER (3 s mu-law loop) are real
 * DSP (flip_tools.h); SCENE is a shell over stub state until
 * morph lands (never faked), SETTINGS edits real
 * output/dither plus stub
 * brightness, STAGE is a high-contrast HOME. Original FLIPSIDE
 * design; stock panel behavior was study-only input to the
 * semantics (docs/parity-map.md), no stock UI/code/assets copied.
 *
 * Controls (emulator keys in parentheses):
 *   HOME (h)              cycle top modes HOME -> CHAIN -> TUNER
 *                         -> METRO -> LOOPER -> SCENE -> SETTINGS
 *                         -> STAGE -> PRESETS -> HOME; in PARAM
 *                         or MODEL, HOME returns to CHAIN. (Divergence from the earlier
 *                         PLAY<->CHAIN toggle and from stock HOME:
 *                         first press still opens the chain list.)
 *   PUSH (Enter)          HOME/STAGE/CHAIN: open PARAM editor on
 *                         the selected parameter (EQ/CAB in
 *                         CHAIN open MODEL: no editable param);
 *                         PARAM/MODEL: back to CHAIN (MODEL
 *                         applies the picked drive model);
 *                         PRESETS: load slot, back to HOME;
 *                         TUNER: mute toggle;
 *                         METRO: tap tempo; LOOPER:
 *                         transport rec/play/overdub;
 *                         SCENE: next
 *                         scene (stub); SETTINGS: toggle edit.
 *   LEFT / RIGHT          HOME/STAGE: previous / next preset;
 *                         CHAIN/PARAM: move parameter selection;
 *                         PRESETS: page -/+ 6 slots; MODEL:
 *                         toggle block on/off; METRO: BPM -/+ 1;
 *                         LOOPER: speed -/+ 5; SCENE: scene -/+;
 *                         SETTINGS: scroll.
 *   PARA (p)              HOME/STAGE: next preset (legacy
 *                         emulator alias; no PARA pin on chip);
 *                         CHAIN: open MODEL for the selected
 *                         block; MODEL: next block; PARAM on
 *                         DRIVE: cycle drive model; LOOPER:
 *                         reverse toggle; ignored elsewhere.
 *   encoder (up/down)     HOME/STAGE quick-edit and PARAM: edit
 *                         the selected parameter; CHAIN: move
 *                         block row (wraps); PRESETS: scroll
 *                         slots; MODEL: pick model; METRO: BPM;
 *                         LOOPER:
 *                         speed; SCENE: morph % (stub);
 *                         SETTINGS: scroll, or edit when editing.
 *   VOL- / VOL+ (- / +)   preset master -/+ 5, every screen
 *   LEFT+RIGHT chord      CHAIN/PARAM only: save current preset
 *                         to the flash bank (latched once,
 *                         selection/nav suppressed while held).
 *                         Elsewhere the chord is just its two
 *                         navigation edges; save from CHAIN/PARAM.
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
#include "flip_tools.h"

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
/* UI screens. PARAM is a sub-screen of CHAIN (not in the HOME
 * cycle). flip_app_screen()/flip_app_edit_mode() are compat
 * shims: PLAY for HOME/STAGE, CHAIN otherwise; EDIT in PARAM
 * (and SETTINGS while editing), SELECT otherwise. */
typedef enum {
    UI_HOME = 0, UI_CHAIN, UI_PARAM, UI_TUNER, UI_METRO,
    UI_LOOPER, UI_SCENE, UI_SETTINGS, UI_STAGE, UI_PRESETS,
    UI_MODEL, UI_MODE_COUNT
} ui_mode_t;
typedef enum { FLIP_SCREEN_PLAY = 0, FLIP_SCREEN_CHAIN } flip_screen_t;
typedef enum { FLIP_MODE_SELECT = 0, FLIP_MODE_EDIT } flip_edit_mode_t;
ui_mode_t flip_app_ui_mode(void);
flip_screen_t flip_app_screen(void);
flip_edit_mode_t flip_app_edit_mode(void);
/* Shell state for screens whose DSP feature does not exist yet
 * (tuner/metronome/looper/scene morph) plus settings UI state.
 * Rendered clearly as shells; never presented as live DSP. */
typedef struct {
    bool tuner_mute;
    uint16_t metro_bpm;    /* 40..240 */
    uint8_t metro_sig;     /* beats per bar, 4 */
    uint8_t looper_state;  /* flip_looper_state_t mirror */
    uint8_t looper_speed;  /* percent 50..150 varispeed */
    bool looper_reverse;
    uint8_t scene;         /* 0..3 = A..D (stub selection) */
    uint8_t morph_pct;     /* 0..100 (stub) */
    uint8_t settings_sel;
    bool settings_edit;
    uint8_t chain_sel;    /* CHAIN row 0..7 blocks (chain order), 8 = MASTER */
    uint8_t presets_sel;  /* PRESETS cursor slot 0..39 */
    uint8_t model_sel;    /* MODEL cursor (DRIVE models; else 0) */
    uint8_t brightness;    /* 0..100 stub, no backlight driver yet */
} flip_ui_stub_t;
const flip_ui_stub_t *flip_app_ui_stub(void);
/* Latest tuner reading (runs pending analysis; main loop only). */
const flip_tuner_result_t *flip_app_tuner(void);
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
