#ifndef FLIP_APP_H
#define FLIP_APP_H

/*
 * flip_app.h — Application: presets, parameter editing, UI, audio
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * UI: twenty-one screens (ui_mode_t below; docs/ui-foundation.md).
 * Faithful-mockup plan: stage 0 foundation (2bpp Archivo/Plex
 * fonts, exact tokens, status bar/topbar/hint pill), stage 1
 * HOME, stage A lists (CHAIN blocks, PRESETS, MODEL,
 * SETTINGS), stage B PARAM and stage C TUNER/METRO/LOOPER/
 * SCENE/STAGE landed 2026-12-23; every screen renders in the
 * foundation system (legacy 5x7 font removed).
 * HOME (boot) is the play screen, CHAIN the block list,
 * PRESETS the 80-slot list, MODEL the per-block model list,
 * PARAM the large-value editor; TUNER (autocorrelation pitch)
 * METRO (click audio + drum/backing machine: 8 patterns,
 * kick/snare/hat synth on the metronome grid; docs/drums.md)
 * and LOOPER (HI 3 s / LONG 6 s / XL
 * 12 s mu-law loop, quantize, undo/redo; docs/looper.md)
 * are real DSP (flip_tools.h); SCENE applies the real A-D parameter
 * snapshots and the live A<->B morph (docs/morph.md),
 * PITCH is the monophonic harmonizer (octave/fifth/diatonic
 * third, key/scale, mix; docs/pitch.md), KEYS is the FM synth
 * module (14 timbres, split/layer, tempo-synced arpeggiator,
 * dedicated piano/synth mode, MIDI-keyboard auto-entry;
 * docs/keys.md), AUTO is assignable LFO/envelope automation
 * (docs/automation.md), SETTINGS edits real
 * output/dither plus stub
 * brightness, STAGE is a high-contrast HOME. Original FLIPSIDE
 * design; stock panel behavior was study-only input to the
 * semantics (docs/parity-map.md), no stock UI/code/assets copied.
 *
 * Controls (emulator keys in parentheses):
 *   HOME (h)              cycle top modes HOME -> CHAIN -> TUNER
 *                         -> METRO -> LOOPER -> SCENE -> MORPH
 *                         -> PITCH -> KEYS -> AUTO -> SETTINGS
 *                         -> STAGE -> PRESETS -> GLOBAL EQ
 *                         -> SETLIST -> CONNECT -> SYSTEM
 *                         -> NAM -> HOME; in PARAM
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
 *                         METRO: tap tempo on the BPM row,
 *                         drum start/stop on drum rows; PITCH:
 *                         harmonizer on/off; KEYS: arp on/off;
 *                         AUTO: LFO on/off;
 *                         LOOPER:
 *                         transport rec/play/overdub
 *                         (quantize-armed when Q on);
 *                         GLOBAL EQ: on/off toggle;
 *                         SETLIST: play entry (long: remove);
 *                         SCENE: apply next scene;
 *                         SETTINGS: toggle edit.
 *   LEFT / RIGHT          HOME/STAGE: previous / next preset;
 *                         CHAIN/PARAM: move parameter selection;
 *                         PRESETS: page -/+ 6 slots; MODEL:
 *                         toggle block on/off; METRO: select
 *                         BPM/DRUMS/LEVEL/SWING/FILL row; PITCH:
 *                         select ON/MODE/MIX/KEY/SCALE row;
 *                         LOOPER: select MODE/QUANT/
 *                         SPEED/REV chip; SCENE: apply
 *                         prev/next scene;
 *                         GLOBAL EQ: select band;
 *                         SETLIST: move entry up/down;
 *                         SETTINGS: scroll.
 *   PARA (p, or VOL-+VOL+ chord on the pedal: the chip has
 *   no PARA pin, so VOL- and VOL+ together is the physical
 *   PARA; hints say "vol-/+")
 *                         HOME/STAGE: next preset;
 *                         CHAIN: open MODEL for the selected
 *                         block; MODEL: next block; PARAM on
 *                         DRIVE: cycle drive model;
 *                         GLOBAL EQ: reset flat;
 *                         SETLIST: append current preset; LOOPER:
 *                         undo/redo last overdub layer;
 *                         SCENE: snapshot live
 *                         sound into next scene (long PARA:
 *                         auto-morph toggle); ignored elsewhere.
 *   encoder (up/down)     HOME/STAGE/CHAIN: move block row
 *                         (mockup enc=block); PARAM: edit
 *                         the selected parameter;
 *                         block row (wraps); PRESETS: scroll
 *                         slots; MODEL: pick model; METRO: edit
 *                         selected row (BPM/pattern/level/
 *                         swing/fill); PITCH: edit selected row;
 *                         GLOBAL EQ: edit band gain;
 *                         SETLIST: scroll entries; LOOPER:
 *                         edit selected chip; SCENE: morph;
 *                         SETTINGS: scroll, or edit when editing.
 *   VOL- / VOL+ (- / +)   preset master -/+ 5, every screen
 *                         (both together: PARA chord above,
 *                         master step suppressed)
 *   LEFT+RIGHT chord      CHAIN/PARAM: save current preset
 *                         to the flash bank (latched once,
 *                         selection/nav suppressed while held).
 *                         LOOPER: stop/cancel-arm; again while
 *                         stopped: clear loop. Elsewhere the
 *                         chord is just its two nav edges.
 *
 * Long PUSH on SCENE captures the live side A into morph
 * side B; long PARA on SCENE toggles tempo-synced auto-morph.
 * Long HOME (>=600 ms) opens the save menu (Save/Rename/
 * Cancel); short HOME cycles on release. Preset change with
 * unsaved edits opens the unsaved dialog (Save and switch /
 * Discard / Cancel) instead of silently discarding. DRIVE,
 * DLY (DIGITAL/ANALOG/TAPE/PING-PONG) and REV (HALL/ROOM/
 * PLATE/SPRING) and MOD (CHORUS/PHASER/TREMOLO/FLANGER)
 * have real DSP models.
 *
 * Same-frame order is defined: VOL chord/PARA translation,
 * save-chord latch, HOME, PUSH, LEFT/RIGHT/PARA, VOL-/+, then
 * the encoder in the resulting screen/mode. Deferred buttons
 * (HOME always; PUSH on HOME/STAGE/CHAIN/SETLIST/SCENE and
 * PARA on SCENE when the encoder is still) fire on release,
 * so an encoder turn in the press frame acts on the old
 * screen and the long-press is unreachable for that press.
 * Raw rising edges only;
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
 * journal holds 128 slots: presets 0..79, NAM capture
 * library 80..91 + 96..119 (meta 120), looper
 * config/metadata 92, drum 93, KEYS 94, boot 95, spare
 * 121/122,
 * user
 * IR 123, BLE bonds 124, reserved globals 125..127.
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
#include "flip_morph.h"
#include "flip_nam.h"
#include "flip_keys.h"
#include "flip_pedalboard.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_PRESET_NAME_LEN 16
#define FLIP_FACTORY_PRESET_COUNT 80
#define FLIP_USER_PRESET_COUNT 80
/* Factory preset set version: bump when the curated stock
 * voicings change materially, so the install record and the
 * editor can tell which stock set a device was seeded with. */
#define FLIP_FACTORY_PRESET_SET_VERSION 3
/* Stock categories in slot order (docs/factory-presets.md):
 * P01-04 live essentials, P05-12 worship, then curated blocks. */
enum {
    FLIP_FACTORY_CAT_LIVE = 0,
    FLIP_FACTORY_CAT_WORSHIP,
    FLIP_FACTORY_CAT_BLUES,
    FLIP_FACTORY_CAT_ROCK,
    FLIP_FACTORY_CAT_METAL,
    FLIP_FACTORY_CAT_AMBIENT,
    FLIP_FACTORY_CAT_BASS_JAZZ_FUNK,
    FLIP_FACTORY_CAT_EXPERIMENTAL,
    FLIP_FACTORY_CAT_SHOW,
    FLIP_FACTORY_CAT_COUNT
};
/* Install choice (first boot / editor): the user decides
 * whether the 80 slots get the FLIPSIDE stock set written, or
 * stay untouched for their own backup/import restore. */
enum {
    FLIP_INSTALL_UNDECIDED = 0,
    FLIP_INSTALL_STOCK = 1,  /* write curated factory set */
    FLIP_INSTALL_BACKUP = 2  /* keep slots, restore own backup */
};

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
/* Factory stock metadata for a slot (category enum above +
 * display name, e.g. "CLEAN / AMBIENT"); NULL name out of
 * range. Category of an out-of-range slot is LIVE. */
uint8_t flip_app_factory_category(uint8_t slot);
const char *flip_app_factory_category_name(uint8_t slot);
/* Install choice state. Pending = no choice recorded yet
 * (first boot shows the choice dialog; any nav button
 * dismisses it for the session without consuming the press,
 * encoder+PUSH or the editor decides). Choosing STOCK writes
 * all 80 curated factory presets (scenes/morph included) to
 * the bank, overwriting stored presets -- install-time only,
 * the editor confirms before sending it. Choosing BACKUP
 * writes nothing but the choice record, so a backup restore /
 * stock import lands on untouched slots. Both persist in
 * reserved bank slot 121; a device with stored presets but no
 * record (upgrade) is pending too, never auto-overwritten.
 * choose returns 0 ok, -1 invalid choice, <0 bank failure
 * (choice not recorded on failure). */
uint8_t flip_app_install_choice(void); /* FLIP_INSTALL_* */
bool flip_app_install_pending(void);
uint8_t flip_app_stored_preset_count(void);
int flip_app_install_choose(uint8_t choice);
/* Scenes A-D: parameter snapshots inside the preset record.
 * Scene A is the preset base (schema fx); loading a preset
 * starts on A. Selecting a scene writes the live parameters
 * back into the active snapshot, then applies the target set
 * (delay/reverb tails keep running); a never-used scene clones
 * the live sound on first select and marks the preset dirty,
 * while switching between enabled scenes dirties nothing by
 * itself. Edits belong to the active scene and persist with
 * the preset on save; the active scene itself is runtime only.
 * Selecting a scene (or loading a preset) resets morph to
 * side A. select/capture return 0 ok, -1 scene out of range. */
uint8_t flip_app_scene_active(void); /* 0..3 = A..D */
bool flip_app_scene_enabled(uint8_t scene);
const flip_fx_params_t *flip_app_scene_params(uint8_t scene);
int flip_app_scene_select(uint8_t scene);
int flip_app_scene_capture(uint8_t scene); /* snapshot live -> scene */
/* A<->B morph (docs/morph.md): side A is the active scene's
 * live set (current_preset.fx), side B is the preset record's
 * fx_b. The DSP hears a separate interpolated live set, so
 * morphing never writes stored A or B. Editing while morphed
 * edits side A (the active scene); capture B copies side A
 * into B (dial A, capture, dial the new A, morph between
 * them). Position/mode are runtime only: preset/scene load
 * resets to A; ramp time, auto bars and the dedicated morph
 * CC persist in the footswitch record (slot 125, v3). */
uint32_t flip_app_morph_permille(void);        /* heard 0..1000 */
uint32_t flip_app_morph_target_permille(void); /* commanded */
uint8_t flip_app_morph_mode(void);             /* FLIP_MORPH_* */
void flip_app_morph_set_permille(uint32_t permille);
void flip_app_morph_toggle_ramp(void);
void flip_app_morph_hold(bool held);
void flip_app_morph_set_auto(bool enabled);
void flip_app_morph_capture_b(void); /* side A -> side B, dirty */
const flip_fx_params_t *flip_app_morph_side_b(void);
const flip_fx_params_t *flip_app_morph_live_params(void);
/* Per-block morph + scene targets (block 3, docs/morph.md):
 * the resident preset's config. Setters validate (block 0..8,
 * amount 0..200, scene 0..3, pct 0..100; -1 on bad input, no
 * state change), mark the preset dirty on change, and block
 * edits are heard at once. Selecting a scene with an enabled
 * target ramps morph to it (re-selecting the active scene
 * re-ramps); preset load does the same for scene A. */
const flip_morph_config_t *flip_app_morph_config(void);
int flip_app_morph_set_block(uint8_t block, bool enabled,
                             uint8_t amount);
int flip_app_morph_set_scene_target(uint8_t scene, uint8_t pct,
                                    bool enabled);
void flip_app_morph_config_reset(void); /* default config */
/* User cab IR length in taps (0 = none). The authored taps
 * persist in spare bank slot 123 via editor IR_CHUNK/IR_COMMIT
 * and reload at boot; see flip_app_editor_handle. */
uint16_t flip_app_ir_len(void);
/* NAM A2-Lite capture library (flip_nam.h, docs/nam-a2lite.md):
 * up to FLIP_NAM_LIB_COUNT captures stored in the journal
 * (6 records each: slots 80..91 + 96..119, active-capture
 * meta in slot 120, 121..122 spare), ONE active in RAM.
 * 15 stored captures do not fit this journal (90 slots
 * single-copy vs 39 available) and 15 resident captures do
 * not fit POOL; the proof is in docs/nam-a2lite.md. The old
 * single-model A/B sets (80..91) migrate in place as
 * captures 0/1, newest generation active, a cleared model
 * stays cleared. Enabling NAM (dedicated or in-chain lite)
 * overlays its history on the looper arena. Editor status
 * payload (GET_NAM / SET_NAM / NAM_COMMIT reply, 44 B):
 * [dedicated, loaded, synthetic, persisted, input_pct u16,
 * output_pct u16, sample_rate u32, name 24, samples u32,
 * inchain, lib_count, lib_active (0xFF none), lib_mask].
 * SET_NAM subops: 0 off, 1 dedicated on, 2 synthetic+
 * dedicated, 3 clear active capture, 4 input pct, 5 output
 * pct, 6 in-chain on, 7 synthetic+in-chain, 8 select
 * capture (value = index, sounding mode restored),
 * 9 clear capture (value = index), 10 next capture.
 * NAM_COMMIT payload [total u16, crc32 u32] targets the
 * active capture (or 0); appending [index u8] targets that
 * library slot. GET_NAM_LIB [index] replies [index, present,
 * is_active, synthetic, input_pct u16, output_pct u16,
 * sample_rate u32, name 24] (36 B). Backup v3 carries the
 * meta + all capture parts (kinds 87..123); v1/v2 backups
 * do not (docs/connect-backup.md). */
#define FLIP_NAM_LIB_COUNT 6u
typedef struct {
    bool present;       /* header claims a capture (CRC on select) */
    bool synthetic;
    uint32_t sample_rate;
    uint16_t input_gain_pct;
    uint16_t output_gain_pct;
    char name[FLIP_NAM_NAME_LEN + 1];
} flip_nam_lib_entry_t;
const flip_nam_status_t *flip_app_nam_status(void);
int flip_app_nam_set_dedicated(bool on); /* 0 ok, -1 no model */
void flip_app_nam_lib_refresh(void); /* rescan journal headers */
uint8_t flip_app_nam_lib_active(void); /* index or 0xFF */
const flip_nam_lib_entry_t *flip_app_nam_lib_entry(uint8_t idx);
int flip_app_nam_lib_select(uint8_t idx); /* 0 ok, -1 absent/bad */
int flip_app_nam_lib_next(void);
int flip_app_nam_lib_clear(uint8_t idx);
/* Looper (flip_tools.h, docs/looper.md): HI/LONG/XL modes,
 * quantize to the metronome grid, ping-pong undo/redo.
 * Config + last-loop metadata persist in bank slot 92
 * (debounced; editor SET saves at once; backup v3 kind
 * 84); loop audio itself is editor-file only (GET/SET_LOOP
 * + LOOP_CHUNK, layouts at looper_status_payload in
 * flip_app.c) because the flash journal cannot hold it.
 * flip_app_looper_save writes slot 92 now (0 ok, <0 bank
 * unavailable). */
int flip_app_looper_save(void);
/* Drum/backing machine (flip_tools.h, docs/drums.md): config
 * (pattern/level/swing/fill) persists in bank slot 93
 * (debounced; editor SET saves at once; backup v3 kind
 * 85); playing state is runtime only (boot is always
 * stopped). flip_app_drum_save writes slot 93 now (0 ok,
 * <0 bank unavailable). */
int flip_app_drum_save(void);
/* Pitch/harmonizer (flip_pitch.h, docs/pitch.md): preset state
 * (PIDs 26..30, "PH" record extension), edited on the PITCH
 * screen, via editor GET/SET_PARAM, CC25 (mix) / CC26 (on/off),
 * expression assignment, morph (follows the MOD block) and the
 * PITCH / PITCH MODE footswitch actions. Diatonic thirds run
 * the tuner capture off-screen and feed the detected note to
 * the DSP from the main loop. Toggle/next mark the preset
 * dirty; next also switches the block on. */
void flip_app_pitch_toggle(void);
void flip_app_pitch_next_mode(void);
/* KEYS synth module (flip_keys.h, docs/keys.md): global config
 * (timbres A/B, SINGLE/SPLIT/LAYER, split note, balance,
 * level, arpeggiator) persists in bank slot 94 (debounced;
 * editor SET saves at once; backup v3 kind 86, like
 * drums/looper config). Edited on the KEYS screen, via editor
 * GET/SET_KEYS (0x5E/0x5F), CC27 (arp on/off) / CC28 (next
 * timbre A) and the KEYS ARP / KEYS TIMBRE footswitch actions.
 * Arp tempo follows MIDI clock when locked, else metronome
 * BPM (fed every audio block). flip_app_keys_save writes
 * slot 94 now (0 ok, <0 bank unavailable);
 * flip_app_keys_set_config applies + debounce-saves. */
int flip_app_keys_save(void);
void flip_app_keys_set_config(const flip_keys_config_t *cfg);
void flip_app_keys_arp_toggle(void);
void flip_app_keys_next_timbre(void);
/* Dedicated KEYS mode (docs/keys.md): the piano/synth takes
 * the whole audio path -- guitar FX chain, NAM, morph,
 * automation, looper, drums, tuner/metronome and USB playback
 * do not run, so 16 synth voices never compete with the
 * guitar DSP. Master mute, pot trim and USB capture still
 * apply. Entry: manual (KEYS screen DEDICATED row, CC30,
 * KEYS MODE footswitch, editor SET_KEYS 14) or automatic
 * when a MIDI keyboard is detected -- a note-on arriving
 * over BLE/USB, or a USB-host MIDI device enumerating --
 * while auto_enter is on (KEYS screen AUTO row, editor
 * SET_KEYS 15, persisted slot 94 v2). A bare BLE link does
 * NOT trigger it (Chocolate/phone are not keyboards).
 * Manual exit while the controller stays connected
 * suppresses auto re-entry until it disconnects (or a
 * manual re-entry); disconnect of the auto source exits
 * back to the screen the mode was entered from. */
enum {
    FLIP_KEYS_SRC_NONE = 0, FLIP_KEYS_SRC_MANUAL,
    FLIP_KEYS_SRC_BLE, FLIP_KEYS_SRC_USB
};
typedef struct {
    bool dedicated;
    bool auto_enter;
    uint8_t source;        /* FLIP_KEYS_SRC_* of entry */
    uint8_t controllers;   /* bitmask: bit0 BLE, bit1 USB */
    bool auto_suppressed;  /* manual exit, awaiting disconnect */
} flip_keys_mode_status_t;
bool flip_app_keys_dedicated(void);
void flip_app_keys_set_dedicated(bool on); /* manual enter/exit */
void flip_app_keys_controller_event(uint8_t source, bool connected);
void flip_app_keys_mode_status(flip_keys_mode_status_t *out);
/* Source-aware note entry (transports); flip_app_midi_note
 * below stays the source-less form (no auto-entry). */
void flip_app_midi_note_from(uint8_t source, bool on,
                             uint8_t note, uint8_t velocity);
/* Automation (flip_auto.h, docs/automation.md): per-preset
 * assignable LFO + input-envelope modulation (PIDs 31..42,
 * "AU" record extension), edited on the AUTO screen, via
 * editor GET/SET_PARAM and the AUTO LFO / AUTO ENV footswitch
 * actions. Applied at audio-block rate over the morph-live
 * set (stored A/B/scenes never overwritten); LFO sync follows
 * MIDI clock when locked, else metronome BPM. Toggles mark
 * the preset dirty. flip_app_auto_state exposes the live
 * LFO/envelope outputs for the AUTO screen/tests. */
void flip_app_auto_lfo_toggle(void);
void flip_app_auto_env_toggle(void);
const flip_auto_state_t *flip_app_auto_state(void);
/* Pedalboard mode (flip_pedalboard.h, docs/pedalboard.md):
 * 16 stompboxes over the existing blocks, no new DSP/POOL.
 * Layout is global player state persisted in bank slot 122
 * (debounced like global EQ/setlist; editor SET saves at
 * once); stomping edits the active scene (side A) and marks
 * the preset dirty, exactly like MODEL L/R toggle. Screen:
 * long PARA in CHAIN/PEDALBOARD toggles the two chain views,
 * HOME returns to CHAIN; encoder selects, PUSH stomps, long
 * PUSH assigns the selected pedal to the next footswitch in
 * rotation, L/R swaps it with its neighbour (footswitch
 * assignments follow the pedal), PARA cycles its model.
 * Footswitch actions STOMP A-D stomp the assigned pedal from
 * any screen; BOARD toggles the screen. Editor GET/SET_
 * PEDALBOARD (0x6B/0x6C) payload: GET -> [slot_target[16],
 * fs_slot[4], on_mask u16 LE, audible_mask u16 LE,
 * model_id[16]] (40 B, masks from heard morph-live params);
 * SET [subop, a, b]: 0 layout (a/b unused, then 20 B config
 * follows at payload+3), 1 stomp slot a, 2 assign switch a
 * to slot b, 3 swap slots a/b, 4 cycle model of slot a,
 * 5 show board (a=1) / back to CHAIN (a=0). Reply = GET. */
const flip_pedalboard_t *flip_app_pedalboard(void);
int flip_app_pedalboard_set(const flip_pedalboard_t *cfg,
                            bool save_now); /* 0 ok, -1 invalid */
int flip_app_pedalboard_save(void);
int flip_app_pedalboard_stomp(uint8_t slot); /* 0 ok, -1 range */
int flip_app_pedalboard_stomp_fs(uint8_t sw); /* switch 0..3 */
int flip_app_pedalboard_assign_fs(uint8_t sw, uint8_t slot);
int flip_app_pedalboard_swap(uint8_t a, uint8_t b);
int flip_app_pedalboard_cycle_model(uint8_t slot);
void flip_app_pedalboard_show(bool show);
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
    UI_CONNECT, UI_SYSTEM, UI_NAM, UI_MORPH, UI_PITCH, UI_KEYS,
    UI_AUTO, UI_PEDALBOARD, UI_MODE_COUNT
} ui_mode_t;
typedef enum { FLIP_SCREEN_PLAY = 0, FLIP_SCREEN_CHAIN } flip_screen_t;
typedef enum { FLIP_MODE_SELECT = 0, FLIP_MODE_EDIT } flip_edit_mode_t;
ui_mode_t flip_app_ui_mode(void);
flip_screen_t flip_app_screen(void);
flip_edit_mode_t flip_app_edit_mode(void);
/* UI state for the tool screens plus settings; morph_pct
 * mirrors the commanded morph percent (the SCENE bar/label
 * render the heard permille from flip_app_morph_permille). */
typedef struct {
    bool tuner_mute;
    uint16_t metro_bpm;    /* 40..240 */
    uint8_t metro_sig;     /* beats per bar, 4 */
    uint8_t looper_state;  /* flip_looper_state_t mirror */
    uint8_t looper_speed;  /* percent 50..150 varispeed */
    bool looper_reverse;
    uint8_t looper_mode;   /* flip_looper_mode_t mirror */
    uint8_t looper_quant;  /* flip_looper_quant_t mirror */
    uint8_t looper_sel;    /* edited chip 0..3 MODE/Q/SPD/REV */
    uint8_t drum_sel;      /* METRO row 0 BPM 1 DRUMS 2 LEVEL
                            * 3 SWING 4 FILL */
    bool drum_playing;     /* mirror (armed counts as playing) */
    uint8_t drum_pattern;  /* mirror 0..7 */
    uint8_t scene;         /* 0..3 = A..D active snapshot */
    uint8_t morph_pct;     /* 0..100 commanded morph % */
    uint8_t morph_sel;     /* MORPH row: 0..8 block, 9..12 scene target */
    uint8_t pitch_sel;     /* PITCH row 0 ON 1 MODE 2 MIX 3 KEY 4 SCALE */
    uint8_t keys_sel;      /* KEYS row 0..10 (see render_keys) */
    uint8_t auto_sel;      /* AUTO row 0..11 (see render_auto) */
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
    uint8_t pedal_sel;    /* PEDALBOARD cursor slot 0..15 */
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
 * GET/SET_FOOTSWITCH, BACKUP/RESTORE (chunked record protocol:
 * v3 124 records by default -- presets, globals, IR, looper/
 * drums/KEYS config, NAM meta + capture parts -- explicit
 * version byte 2 = the 84-record set, 1 = legacy 43; restore
 * begin/append sub-ops 6/7 v3, 4/5 v2, 0 v1; documented at
 * editor_backup in flip_app.c), IR_CHUNK/IR_COMMIT
 * (user cab IR: chunked upload, commit persists the authored
 * taps to spare bank slot 123 with CRC, journal-atomic vs power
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
 * parameters stay editable via UI/editor), the expression
 * CC (default CC11, the standard expression-controller number)
 * and the dedicated morph CC (default CC24, free: no parameter
 * or switch uses it; if the expression CC is moved onto it,
 * expression wins). Unmapped CCs are ignored. PC selects preset program % 80,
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
 * preserved, morph resets to A). MORPH_RAMP ramps to the
 * opposite morph side, MORPH_HOLD ramps while held (tap slot
 * only: it needs press+release), MORPH_AUTO toggles
 * tempo-synced auto-morph, MORPH_CAPTURE_B copies side A
 * into side B. TUNER enters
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
    FLIP_FS_MORPH_RAMP, /* appended morph: ramp to other side */
    FLIP_FS_MORPH_HOLD, /* ramp while held (tap slot only) */
    FLIP_FS_MORPH_AUTO, /* toggle tempo-synced auto-morph */
    FLIP_FS_MORPH_CAPTURE_B, /* side A -> side B */
    FLIP_FS_LOOP_UNDO,   /* appended looper: undo last layer */
    FLIP_FS_LOOP_REDO,   /* redo undone layer */
    FLIP_FS_LOOP_STOP,   /* stop/cancel-arm, again: clear */
    FLIP_FS_DRUM,        /* appended drums: start/stop backing */
    FLIP_FS_DRUM_NEXT,   /* next drum pattern */
    FLIP_FS_PITCH,       /* appended pitch: harmonizer on/off */
    FLIP_FS_PITCH_NEXT,  /* next interval mode (switches on) */
    FLIP_FS_KEYS_ARP,    /* appended keys: arpeggiator on/off */
    FLIP_FS_KEYS_NEXT,   /* next KEYS timbre A */
    FLIP_FS_AUTO_LFO,    /* appended automation: LFO on/off */
    FLIP_FS_AUTO_ENV,    /* envelope on/off */
    FLIP_FS_FREEZE,      /* appended: freeze pad while held
                            (tap slot, no hold action); as a
                            fired action it toggles */
    FLIP_FS_MOMENT_MOD,  /* MOD block inverted while held */
    FLIP_FS_MOMENT_DRIVE,/* DRIVE block inverted while held */
    FLIP_FS_RELIEVE,     /* toggle CPU relieve (drive 1x) */
    FLIP_FS_WHAMMY,      /* appended: whammy bend while held
                            (tap slot, no hold/double); as a
                            fired action it toggles bend */
    FLIP_FS_KEYS_MODE,   /* appended: dedicated KEYS mode toggle */
    FLIP_FS_STOMP_A,     /* appended pedalboard: stomp the pedal
                            assigned to switch A (flip_pedalboard.h) */
    FLIP_FS_STOMP_B, FLIP_FS_STOMP_C, FLIP_FS_STOMP_D,
    FLIP_FS_PEDALBOARD,  /* toggle PEDALBOARD screen <-> CHAIN */
    FLIP_FS_ACTION_COUNT
};
#define FLIP_FOOTSWITCH_COUNT 4
#define FLIP_FOOTSWITCH_CC_BASE 20 /* A=20 B=21 C=22 D=23 */
#define FLIP_EXPRESSION_CC_DEFAULT 11
/* Expression target sentinel: the pedal drives morph position
 * instead of a parameter. Deliberately NOT a flip_param PID:
 * appending a PID would shift the schema-v3 compact preset
 * layout and corrupt stored records. Persisted as-is in the
 * footswitch record's expr_pid field. */
#define FLIP_EXPR_TARGET_MORPH 0xFFFFu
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
    /* Morph appends (record v3; v1/v2 load defaulted):
     * dedicated morph CC, full-ramp time, auto cycle bars. */
    uint8_t morph_cc;                      /* 0..127, def 24 */
    uint16_t morph_ramp_ms;                /* 100..10000 */
    uint8_t morph_auto_bars;               /* 1..8 */
    /* Record v4 appends (v1..v3 load defaulted): double-tap
     * action per switch (NONE = tap fires immediately as
     * before; set = tap defers FLIP_FS_DOUBLE_MS so a second
     * press can fire the double action instead), the CC each
     * switch answers to (MIDI-learnable, default 20..23), and
     * up to 8 learned CC -> parameter bindings (learn_cc 0xFF
     * = empty slot). Learned bindings win over the fixed
     * parameter CC map, lose to switches/expression/morph. */
    uint8_t double_action[FLIP_FOOTSWITCH_COUNT];
    uint8_t switch_cc[FLIP_FOOTSWITCH_COUNT];
    uint8_t learn_cc[8];
    uint16_t learn_pid[8];
} flip_footswitch_t;
#define FLIP_FS_HOLD_MS 600u
#define FLIP_FS_DOUBLE_MS 350u
#define FLIP_MIDI_LEARN_SLOTS 8
/* MIDI learn (learn-by-pressing): arm a target, the next
 * suitable CC captures it and persists at once. Targets:
 * a footswitch slot (next press CC becomes its switch_cc --
 * how a Chocolate Plus with non-default CCs is paired), a
 * parameter PID (next CC binds in the learn map), or the
 * expression pedal CC. Arming replaces any previous arm;
 * reserved CCs (64 sustain, 120/123 all-off) never capture
 * for parameter/expression targets. */
enum {
    FLIP_LEARN_NONE = 0, FLIP_LEARN_SWITCH, FLIP_LEARN_PARAM,
    FLIP_LEARN_EXPRESSION
};
int flip_app_midi_learn_arm(uint8_t kind, uint16_t target);
void flip_app_midi_learn_cancel(void);
uint8_t flip_app_midi_learn_kind(void);   /* FLIP_LEARN_* */
uint16_t flip_app_midi_learn_target(void);
int flip_app_midi_learn_clear(void);      /* drop all bindings */
const flip_footswitch_t *flip_app_footswitch(void);
int flip_app_footswitch_set(const flip_footswitch_t *cfg,
                            bool save_now); /* 0 ok, -1 invalid */
int flip_app_footswitch_save(void);
const char *flip_app_footswitch_action_name(uint8_t action);
bool flip_app_master_muted(void);   /* runtime MUTE action state */
bool flip_app_bypassed(void);       /* runtime BYPASS action state */
/* Freeze pad + momentary blocks + relieve (runtime only,
 * never persisted in presets): freeze sustains a captured
 * loop under the live signal while held; momentary inverts
 * a block's enable while held and restores the preset state
 * on release; relieve drops drive oversampling to 1x. */
void flip_app_freeze_set(bool held);
bool flip_app_freeze_active(void);
void flip_app_momentary_set(uint8_t fx_bit, bool held);
uint8_t flip_app_momentary_bits(void);
void flip_app_set_relieve(bool relieve);
bool flip_app_relieve(void);
/* Safe mode: true when this boot followed 3 consecutive
 * faulted boots (optional module loads skipped, factory
 * preset). flip_app_safemode_clear acknowledges it and
 * resets the persisted streak. */
bool flip_app_safe_mode(void);
uint8_t flip_app_boot_fail_streak(void);
void flip_app_safemode_clear(void);
/* CPU load meter: audio-block cost as permille of the block
 * period (EMA + decaying peak), measured in
 * flip_app_process_block via flip_hal_us. The note function
 * is the internal accounting step, exposed for tests/HALs
 * that time the block themselves. */
uint32_t flip_app_cpu_load_permille(void);
uint32_t flip_app_cpu_peak_permille(void);
void flip_app_cpu_note_block(uint32_t elapsed_us, uint32_t nframes);
/* USB capture source: FLIP_USB_CAPTURE_* (flip_usb.h). */
void flip_app_set_usb_capture_mode(uint8_t mode);
uint8_t flip_app_usb_capture_mode(void);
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
