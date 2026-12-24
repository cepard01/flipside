#ifndef FLIP_APP_H
#define FLIP_APP_H

/*
 * flip_app.h — Application: presets, parameter editing, UI, audio
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * UI: sixteen screens (ui_mode_t below; docs/ui-foundation.md).
 * Faithful-mockup plan: stage 0 foundation (2bpp Archivo/Plex
 * fonts, exact tokens, status bar/topbar/hint pill), stage 1
 * HOME, stage A lists (CHAIN blocks, PRESETS, MODEL,
 * SETTINGS), stage B PARAM and stage C TUNER/METRO/LOOPER/
 * SCENE/STAGE landed 2026-12-23; every screen renders in the
 * foundation system (legacy 5x7 font removed).
 * HOME (boot) is the play screen, CHAIN the block list,
 * PRESETS the 80-slot list, MODEL the per-block model list,
 * PARAM the large-value editor; TUNER (autocorrelation pitch)
 * METRO (click audio) and LOOPER (3 s mu-law loop) are real
 * DSP (flip_tools.h); SCENE applies the real A-D parameter
 * snapshots (morph parked, never faked), SETTINGS edits real
 * output/dither plus stub
 * brightness, STAGE is a high-contrast HOME. Original FLIPSIDE
 * design; stock panel behavior was study-only input to the
 * semantics (docs/parity-map.md), no stock UI/code/assets copied.
 *
 * Controls (emulator keys in parentheses):
 *   HOME (h)              cycle top modes HOME -> CHAIN -> TUNER
 *                         -> METRO -> LOOPER -> SCENE -> SETTINGS
 *                         -> STAGE -> PRESETS -> GLOBAL EQ
 *                         -> SETLIST -> CONNECT -> SYSTEM
 *                         -> HOME; in PARAM
 *                         or MODEL, HOME returns to CHAIN. (Divergence from the earlier
 *                         PLAY<->CHAIN toggle and from stock HOME:
 *                         first press still opens the chain list.)
 *   PUSH (Enter)          HOME/STAGE: open MODEL of the selected
 *                         block (mockup semantics; short action
 *                         on release, long-press >=600 ms opens
 *                         RENAME); CHAIN: open PARAM editor
 *                         (CAB opens MODEL: no editable param);
 *                         PARAM: back to CHAIN; MODEL: apply
 *                         model, back to the opening screen;
 *                         PRESETS: load slot, back to HOME;
 *                         TUNER: mute toggle;
 *                         METRO: tap tempo; LOOPER:
 *                         transport rec/play/overdub;
 *                         GLOBAL EQ: on/off toggle;
 *                         SETLIST: play entry (long: remove);
 *                         SCENE: apply next scene;
 *                         SETTINGS: toggle edit.
 *   LEFT / RIGHT          HOME/STAGE: previous / next preset;
 *                         CHAIN/PARAM: move parameter selection;
 *                         PRESETS: page -/+ 6 slots; MODEL:
 *                         toggle block on/off; METRO: BPM -/+ 1;
 *                         LOOPER: speed -/+ 5; SCENE: apply
 *                         prev/next scene;
 *                         GLOBAL EQ: select band;
 *                         SETLIST: move entry up/down;
 *                         SETTINGS: scroll.
 *   PARA (p)              HOME/STAGE: next preset (legacy
 *                         emulator alias; no PARA pin on chip);
 *                         CHAIN: open MODEL for the selected
 *                         block; MODEL: next block; PARAM on
 *                         DRIVE: cycle drive model;
 *                         GLOBAL EQ: reset flat;
 *                         SETLIST: append current preset; LOOPER:
 *                         reverse toggle; SCENE: snapshot live
 *                         sound into next scene; ignored elsewhere.
 *   encoder (up/down)     HOME/STAGE/CHAIN: move block row
 *                         (mockup enc=block); PARAM: edit
 *                         the selected parameter;
 *                         block row (wraps); PRESETS: scroll
 *                         slots; MODEL: pick model; METRO: BPM;
 *                         GLOBAL EQ: edit band gain;
 *                         SETLIST: scroll entries; LOOPER:
 *                         speed; SCENE: morph % (parked);
 *                         SETTINGS: scroll, or edit when editing.
 *   VOL- / VOL+ (- / +)   preset master -/+ 5, every screen
 *   LEFT+RIGHT chord      CHAIN/PARAM only: save current preset
 *                         to the flash bank (latched once,
 *                         selection/nav suppressed while held).
 *                         Elsewhere the chord is just its two
 *                         navigation edges; save from CHAIN/PARAM.
 *
 * Long HOME (>=600 ms) opens the save menu (Save/Rename/
 * Cancel); short HOME cycles on release. Preset change with
 * unsaved edits opens the unsaved dialog (Save and switch /
 * Discard / Cancel) instead of silently discarding. DRIVE,
 * DLY (DIGITAL/ANALOG/TAPE/PING-PONG) and REV (HALL/ROOM/
 * PLATE/SPRING) and MOD (CHORUS/PHASER/TREMOLO/FLANGER)
 * have real DSP models.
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
 * unsaved edit (UI shows UNSAVED) guards navigation via dialog.
 * 80 user slots are exposed (P01..P80, stock preset-count parity),
 * each with an original factory voicing: P01..P04 are the
 * original CLEAN/CRUNCH/HIGH GAIN/LEAD, P05..P80 are generated
 * varied factory presets covering all 20 amp models and all
 * 20 built-in cab models. An empty/corrupt slot falls back to
 * its factory preset; a saved record always wins. The bank
 * journal holds 128 slots: presets 0..79,
 * spare 80..123, user IR 124, reserved globals 125..127.
 * A bank written
 * by the 40-preset build opens unchanged (same region, record
 * format and slot numbering); P41..P80 start at their factory
 * presets until saved.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_hal.h"
#include "flip_dsp.h"
#include "flip_fx.h"
#include "flip_bank.h"
#include "flip_tools.h"
#include "flip_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_PRESET_NAME_LEN 16
#define FLIP_FACTORY_PRESET_COUNT 80
#define FLIP_USER_PRESET_COUNT 80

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
    FLIP_PARAM_MOD_RATE,
    FLIP_PARAM_MOD_DEPTH,
    FLIP_PARAM_MOD_MIX,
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
/* Scenes A-D: parameter snapshots inside the preset record.
 * Scene A is the preset base (schema fx); loading a preset
 * starts on A. Selecting a scene writes the live parameters
 * back into the active snapshot, then applies the target set
 * (delay/reverb tails keep running); a never-used scene clones
 * the live sound on first select and marks the preset dirty,
 * while switching between enabled scenes dirties nothing by
 * itself. Edits belong to the active scene and persist with
 * the preset on save; the active scene itself is runtime only.
 * Morph A<->B is parked; side B data is preserved on save.
 * select/capture return 0 ok, -1 scene out of range. */
uint8_t flip_app_scene_active(void); /* 0..3 = A..D */
bool flip_app_scene_enabled(uint8_t scene);
const flip_fx_params_t *flip_app_scene_params(uint8_t scene);
int flip_app_scene_select(uint8_t scene);
int flip_app_scene_capture(uint8_t scene); /* snapshot live -> scene */
/* User cab IR length in taps (0 = none). The authored taps
 * persist in spare bank slot 124 via editor IR_CHUNK/IR_COMMIT
 * and reload at boot; see flip_app_editor_handle. */
uint16_t flip_app_ir_len(void);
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
    UI_MODEL, UI_RENAME, UI_GLOBAL_EQ, UI_SETLIST,
    UI_CONNECT, UI_SYSTEM, UI_MODE_COUNT
} ui_mode_t;
typedef enum { FLIP_SCREEN_PLAY = 0, FLIP_SCREEN_CHAIN } flip_screen_t;
typedef enum { FLIP_MODE_SELECT = 0, FLIP_MODE_EDIT } flip_edit_mode_t;
ui_mode_t flip_app_ui_mode(void);
flip_screen_t flip_app_screen(void);
flip_edit_mode_t flip_app_edit_mode(void);
/* UI state for the tool screens plus settings; morph_pct is
 * parked shell state, rendered as such, never as live DSP. */
typedef struct {
    bool tuner_mute;
    uint16_t metro_bpm;    /* 40..240 */
    uint8_t metro_sig;     /* beats per bar, 4 */
    uint8_t looper_state;  /* flip_looper_state_t mirror */
    uint8_t looper_speed;  /* percent 50..150 varispeed */
    bool looper_reverse;
    uint8_t scene;         /* 0..3 = A..D active snapshot */
    uint8_t morph_pct;     /* 0..100 (parked, interpolates nil) */
    uint8_t settings_sel;
    bool settings_edit;
    uint8_t chain_sel;    /* CHAIN row 0..7 blocks (chain order), 8 = MASTER */
    bool chain_move;      /* CHAIN reorder mode (long PUSH) */
    uint8_t presets_sel;  /* PRESETS cursor slot 0..79 */
    uint8_t model_sel;    /* MODEL cursor (DRIVE models; else 0) */
    uint8_t brightness;    /* 0..100 stub, no backlight driver yet */
    uint8_t dialog;        /* 0 none, 1 unsaved, 2 save menu */
    uint8_t dialog_sel;    /* dialog cursor */
    uint8_t rename_cursor; /* 0..14 char position */
    uint8_t eq_sel;       /* GLOBAL EQ band cursor 0..4 */
    uint8_t setlist_sel;  /* SETLIST cursor entry 0..count-1 */
    uint8_t connect_sel;  /* CONNECT row cursor */
    bool connect_edit;    /* CONNECT: encoder edits the row */
    uint8_t system_sel;   /* SYSTEM row cursor (scroll only) */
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

/* Global 5-band EQ (output correction, not preset state):
 * persisted in reserved bank slot 126 with its own magic/CRC
 * record, so the preset schema is untouched and preset loads
 * never change it. UI edits debounce-save 2 s after the last
 * edit; editor SET and flip_app_global_eq_save() write at once.
 * Editor payload GET/SET_GLOBAL_EQ: [enabled, gain_x2 x5]
 * (int8 half-dB, clamped to +/-24). No preset PIDs: PIDs are
 * per-preset parameters and appending them would shift the
 * schema-v3 compact record layout. */
const flip_global_eq_t *flip_app_global_eq(void);
void flip_app_set_global_eq(const flip_global_eq_t *eq, bool save_now);
int flip_app_global_eq_save(void); /* 0 ok, <0 bank unavailable */

/* Setlist: ordered preset list for live use (max 32 entries,
 * slots 0..79). Persisted in reserved bank slot 127 (own
 * magic/CRC record; preset schema untouched). Active/pos are
 * runtime: boot is inactive with the stored position, PUSH on
 * SETLIST or L/R/PARA on HOME/STAGE while active steps through
 * the list (wrapping); a manual preset load (numeric nav,
 * PRESETS, MIDI PC, editor SELECT) clears active. Unsaved-edit
 * dialog guards setlist steps too: position commits only on
 * the actual load, Cancel keeps it. Editor GET/SET_SETLIST
 * (0x52/0x53, SET saves at once) and SETLIST_STEP (0x54,
 * explicit load discarding unsaved edits, like SELECT_PRESET). */
#define FLIP_SETLIST_MAX 32
typedef struct {
    uint8_t count;                 /* 1..32 */
    uint8_t pos;                   /* current entry index */
    bool active;                   /* runtime only */
    uint8_t entries[FLIP_SETLIST_MAX];
} flip_setlist_t;
const flip_setlist_t *flip_app_setlist(void);
int flip_app_setlist_set(const uint8_t *entries, uint8_t count,
                         bool save_now); /* 0 ok, -1 invalid */
int flip_app_setlist_save(void);
void flip_app_setlist_step(int dir); /* activate + load next/prev */

/* Editor protocol handler (transport-agnostic: USB-MIDI SysEx
 * carries flip_proto frames 7-bit packed via flip_usb_midi.c;
 * BLE-MIDI / UART could carry the same frames). Handles PING,
 * GET/SET_PARAM (stable PIDs), GET_PRESET summary,
 * SET_PRESET (chunked whole-record write to a user slot,
 * documented at editor_set_preset in flip_app.c),
 * SELECT_PRESET (explicit editor action: discards unsaved edits),
 * GET/SET_GLOBAL_EQ, GET/SET_SETLIST, SETLIST_STEP,
 * GET/SET_FOOTSWITCH, BACKUP/RESTORE (chunked record protocol,
 * documented at editor_backup in flip_app.c), IR_CHUNK/IR_COMMIT
 * (user cab IR: chunked upload, commit persists the authored
 * taps to spare bank slot 124 with CRC, journal-atomic vs power
 * loss, reloaded at boot; commit total 0 clears; response
 * [len u16, persisted u8], persisted=0 only when the bank is
 * closed and the IR loaded RAM-only). Writes the response
 * payload, returns its length and sets *resp_cmd
 * (FLIP_CMD_RESPONSE/ERROR); -1 on NULL/undersized output. */
int flip_app_editor_handle(const flip_proto_msg_t *msg,
                           uint8_t *resp_cmd,
                           uint8_t *out, uint32_t out_cap);
/* MIDI mapping (events arrive from the USB-MIDI transport in
 * flip_usb_midi.c and the BLE-MIDI decoder in flip_ble_midi.c;
 * both feed the same handlers). CCs follow flip_param metadata
 * (master 7, delay mix 21, reverb mix 22, mod mix 23) EXCEPT
 * CC20-23, which are the Chocolate Plus footswitches A-D and
 * win over the parameter CCs they shadow (21/22/23; those
 * parameters stay editable via UI/editor), and the expression
 * CC (default CC11, the standard expression-controller number).
 * Unmapped CCs are ignored. PC selects preset program % 80,
 * discarding unsaved edits (live switch). Expression permille
 * drives the assigned PID (default MASTER) through its curve.
 *
 * Footswitch assignment (action per switch + expression CC/PID)
 * persists in reserved bank slot 125 (own magic/CRC record;
 * preset schema untouched), is editable on the CONNECT screen
 * and via editor GET/SET_FOOTSWITCH (0x55/0x56, SET saves at
 * once). A press is value >= 64, release < 64. With no hold
 * action the tap fires on press (legacy); with a hold action
 * the tap fires on a short release and the hold action fires
 * after FLIP_FS_HOLD_MS (polled in the main loop).
 * SCENE_A..D apply that scene snapshot at once (tails
 * preserved; morph is parked). TUNER enters
 * the tuner screen (press again: HOME); BYPASS toggles every
 * block off/on (runtime mask, preset untouched); MUTE toggles
 * a runtime output mute. Preset/setlist steps go through the
 * unsaved-edit dialog like panel navigation. */
/* Action IDs are persisted in bank slot 125: append-only,
 * never renumber (SCENE_C/D appended after SETLIST_NEXT). */
enum {
    FLIP_FS_NONE = 0, FLIP_FS_PRESET_PREV, FLIP_FS_PRESET_NEXT,
    FLIP_FS_SCENE_A, FLIP_FS_SCENE_B, FLIP_FS_TUNER,
    FLIP_FS_LOOPER, FLIP_FS_BYPASS, FLIP_FS_MUTE,
    FLIP_FS_SETLIST_PREV, FLIP_FS_SETLIST_NEXT,
    FLIP_FS_SCENE_C, FLIP_FS_SCENE_D,
    FLIP_FS_TAP_TEMPO, /* appended block L: tap delay+metro */
    FLIP_FS_ACTION_COUNT
};
#define FLIP_FOOTSWITCH_COUNT 4
#define FLIP_FOOTSWITCH_CC_BASE 20 /* A=20 B=21 C=22 D=23 */
#define FLIP_EXPRESSION_CC_DEFAULT 11
/* Expression calibration (block L): the incoming CC value is
 * mapped through [expr_min, expr_max] (heel/toe as captured on
 * CONNECT EXP CAL) and a curve before it drives expr_pid, so a
 * pedal that never reaches 0/127 still sweeps the full range.
 * Defaults 0/127/LINEAR reproduce the uncalibrated mapping. */
enum {
    FLIP_EXPR_CURVE_LINEAR = 0, FLIP_EXPR_CURVE_SOFT,
    FLIP_EXPR_CURVE_EXP, FLIP_EXPR_CURVE_COUNT
};
typedef struct {
    uint8_t action[FLIP_FOOTSWITCH_COUNT]; /* FLIP_FS_* tap */
    uint8_t expr_cc;                       /* 0..127 */
    uint16_t expr_pid;                     /* expression target */
    /* Block L appends (record v2; v1 records load with these
     * defaulted). hold_action[i] != NONE defers the tap action
     * to release and fires the hold action after
     * FLIP_FS_HOLD_MS held; NONE keeps legacy press-fire. */
    uint8_t hold_action[FLIP_FOOTSWITCH_COUNT];
    uint8_t expr_min, expr_max;            /* heel/toe CC 0..127 */
    uint8_t expr_curve;                    /* FLIP_EXPR_CURVE_* */
} flip_footswitch_t;
#define FLIP_FS_HOLD_MS 600u
const flip_footswitch_t *flip_app_footswitch(void);
int flip_app_footswitch_set(const flip_footswitch_t *cfg,
                            bool save_now); /* 0 ok, -1 invalid */
int flip_app_footswitch_save(void);
const char *flip_app_footswitch_action_name(uint8_t action);
bool flip_app_master_muted(void);   /* runtime MUTE action state */
bool flip_app_bypassed(void);       /* runtime BYPASS action state */
void flip_app_midi_cc(uint8_t cc, uint8_t value);
void flip_app_midi_note(bool on, uint8_t note, uint8_t velocity);
void flip_app_midi_pitch_bend(int16_t bend);
uint8_t flip_app_keys_active(void);
void flip_app_midi_pc(uint8_t program);
/* MIDI real-time (0xF8 clock 24 PPQN, 0xFA start, 0xFB
 * continue, 0xFC stop) from USB/BLE decoders. Clock syncs the
 * metronome BPM and the delay time (quarter note, clamped to
 * the 30..900 ms delay range) once a full beat is measured;
 * stop or >2 s without clock unlocks (tempo kept). Tap tempo
 * (panel/footswitch) unlocks clock sync. */
void flip_app_midi_realtime(uint8_t byte, uint32_t now_ms);
bool flip_app_midi_clock_locked(void);
uint16_t flip_app_midi_clock_bpm(void); /* 0 = never locked */
/* Footswitch hold poll (main loop calls it; tests may too). */
void flip_app_footswitch_poll(uint32_t now_ms);
/* Expression calibration state for CONNECT/tests: last raw CC
 * value seen (-1 none), calibrated permille, capture stage
 * (0 idle, 1 heel, 2 toe). */
int flip_app_expression_raw(void);
uint16_t flip_app_expression_permille(void);
uint8_t flip_app_expr_cal_stage(void);
void flip_app_expression(uint16_t permille);
int flip_app_set_expression_assign(uint16_t pid); /* 0 ok, -1 bad */
uint16_t flip_app_expression_assign(void);

#ifdef __cplusplus
}
#endif

#endif /* FLIP_APP_H */
