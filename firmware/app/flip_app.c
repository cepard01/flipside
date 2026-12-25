/*
 * flip_app.c — Application: presets, parameter editing, UI, audio
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_app.h"
#include "flip_ble_midi.h"
#include "flip_ble_app.h"
#include "flip_usb.h"
#include "flip_battery.h"
#include "flip_power.h"
#include "flip_safemode.h"
#include "flip_usb_host.h"
#include "flip_param.h"
#include "flip_tools.h"
#include "flip_keys.h"
#include "flip_telemetry.h"
#include "flip_nam.h"
#include "flip_version.h"
#include <string.h>
#include <stdio.h>

uint8_t flip_preset_slot = 0;
uint32_t flip_master_volume = 800;
/* Big zeroed buffers live in the chip POOL region (docs/memory-map.md);
 * on host the section attribute is a no-op. */
#ifdef FLIP_CHIP_JIELI
#define FLIP_POOL __attribute__((section(".pool"), aligned(32)))
#else
#define FLIP_POOL
#endif
FLIP_POOL flip_fx_chain_t flip_fx;

/* Only the current preset is resident; navigation reloads the
 * target slot from the bank (or factory fallback), so exposing
 * 80 slots costs no per-slot RAM. */
static flip_preset_t current_preset;
static uint8_t selected_param = FLIP_PARAM_DRIVE;
static uint32_t prev_buttons = 0;
/* UI state: boot HOME. Reset by flip_app_init. */
static ui_mode_t ui_mode = UI_HOME;
static flip_ui_stub_t ui_stub;
static uint32_t metro_last_tap_ms = 0;
static uint16_t expr_assign_pid = FLIP_PID_MASTER;
static uint16_t expr_permille = 0;
static bool expr_seen = false;
static int expr_raw = -1;        /* last raw expression CC value */
static uint8_t expr_cal_stage = 0; /* 0 idle, 1 heel, 2 toe */
static uint8_t expr_cal_heel = 0;
/* Footswitch hold tracking (block L): per-switch press time,
 * only for switches with a hold action assigned. */
static struct { bool down, hold_fired; uint32_t since_ms;
                uint32_t pending_until_ms; bool double_consumed; }
    fs_down[FLIP_FOOTSWITCH_COUNT];
static uint8_t learn_kind = FLIP_LEARN_NONE;
static uint16_t learn_target = 0;
static bool whammy_held = false;
/* MIDI clock sync: 24 PPQN, BPM measured over a full beat. */
static struct {
    bool locked, running;
    uint8_t count;          /* clocks since beat start */
    uint32_t beat_start_ms, last_ms;
    uint16_t bpm;
} midi_clock;
static int16_t ir_stage[FLIP_IR_MAX_TAPS];
static uint16_t ir_stage_len = 0; /* highest staged tap + 1 */
/* Scene snapshots of the resident preset (schema scenes A-D).
 * ui_stub.scene is the ACTIVE scene; current_preset.fx is its live
 * copy, written back on scene switch and on save, and is morph
 * side A. preset_fx_b is morph side B (schema fx_b). morph_live
 * is the interpolated set the DSP actually hears: morphing
 * writes only it, never stored A or B (docs/morph.md). */
static flip_fx_params_t scene_params[FLIP_SCENE_COUNT];
static uint8_t scene_enabled[FLIP_SCENE_COUNT];
static flip_fx_params_t preset_fx_b;
static flip_morph_t morph;
static flip_fx_params_t morph_live;
/* Per-preset morph config (block 3): per-block mask/amount +
 * scene A-D morph targets. Loaded/saved with the preset record;
 * factory presets ship the default (all blocks 100%, no scene
 * targets, legacy reset-to-A). */
static flip_morph_config_t morph_cfg;
/* Automation runtime (flip_auto.h): LFO/envelope state plus
 * whether the DSP currently hears a modulated set (so turning
 * automation off restores the morph-live base exactly once). */
static flip_auto_state_t auto_state;
static bool auto_applied = false;
static bool para_deferred = false, para_long_fired = false;
static uint32_t para_down_ms = 0;
static void chain_sync_from_param(void); /* stage A lists */
static int32_t clamp_delta(int32_t d);
/* Volume-pot runtime trim + VOL overlay. pot_gain is the accepted
 * trim in permille (1000 = unity until the first main-iteration
 * sample adopts the baseline); pot_last is the most recent raw
 * sample. The deadband compares against pot_gain, not pot_last,
 * so slow drift accumulates and still triggers. */
#define FLIP_POT_DEADBAND_PERMILLE 12u
#define FLIP_OVERLAY_MS 1200u
static bool pot_seen = false;
static uint32_t pot_gain = 1000;
/* Battery sampling throttle (main_iter feeds the gauge at
 * 4 Hz from flip_hal_read_adc(3), the ch9 slot). */
static bool battery_seen = false;
static uint32_t battery_last_ms = 0;
static bool power_seen = false;
static uint32_t power_last_ms = 0;
static uint32_t last_render_ms = 0;
static uint32_t pot_last = 1000;
static bool overlay_visible = false;
static uint32_t overlay_pct = 0;
static uint32_t overlay_deadline_ms = 0;
static uint32_t hint_deadline_ms = 0; /* dynamic hint bar (mockup L1) */
/* Preset bank state. Static (never stack): bank index ~1 KiB,
 * serialized preset 768 B, schema data ~0.7 KiB. */
static flip_bank_t bank;
static bool bank_open = false;
/* Reserved bank slots for global (non-preset) records. The app
 * exposes presets 0..79 of the 128-slot journal; NAM capture
 * library = 6 captures x 6 records at 80..91 + 96..119, meta
 * (active capture) at 120, 121 = install choice, 122 =
 * pedalboard layout, 92 = looper
 * config/metadata, 93 = drums, 94 = KEYS config, 95 =
 * boot/safe-mode record, 123 = user cab IR, 124 = BLE bonds
 * (flip_ble_bond.h, not in backup), 125 = footswitch,
 * 126 = global EQ, 127 = setlist. */
#define FLIP_BANK_SLOT_INSTALL 121u
#define FLIP_BANK_SLOT_PEDALBOARD 122u
#define FLIP_BANK_SLOT_NAM_META 120u
#define FLIP_BANK_SLOT_LOOPER 92u
#define FLIP_BANK_SLOT_DRUM 93u
#define FLIP_BANK_SLOT_KEYS 94u
#define FLIP_BANK_SLOT_BOOT 95u
#define FLIP_BANK_SLOT_IR 123u
#define FLIP_BANK_SLOT_FOOTSWITCH 125u
#define FLIP_BANK_SLOT_GLOBAL_EQ 126u
#define FLIP_BANK_SLOT_SETLIST 127u
static flip_footswitch_t footswitch_cfg;
/* Pedalboard layout (flip_pedalboard.h): 20 B global config,
 * bank slot 122, debounced save like global EQ/setlist. */
static flip_pedalboard_t pedalboard_cfg;
static bool pedal_save_pending = false;
static uint32_t pedal_save_deadline_ms = 0;
static uint8_t pedal_fs_next = 0; /* long-PUSH assign rotation */
static bool fs_save_pending = false;
static uint32_t fs_save_deadline_ms = 0;
static bool master_mute = false; /* runtime footswitch MUTE */
static bool bypass_on = false;   /* runtime footswitch BYPASS */
/* Dedicated KEYS mode runtime state (flip_app.h): never
 * persisted -- boot always lands on the guitar chain. */
static bool keys_dedicated = false;
static uint8_t keys_entry_source = FLIP_KEYS_SRC_NONE;
static uint8_t keys_controllers = 0; /* bit0 BLE, bit1 USB */
static bool keys_auto_suppressed = false;
static ui_mode_t keys_return_ui = UI_HOME;
static uint8_t momentary_bits = 0; /* FLIP_FX_* inverted while held */
static flip_safemode_t safemode;
static uint32_t cpu_load_permille = 0; /* EMA */
static uint32_t cpu_peak_permille = 0; /* decaying peak */
/* Editor backup/restore session (protocol in flip_app.h):
 * v3 records 0..79 presets, 80 global EQ, 81 setlist, 82
 * footswitch, 83 user IR, 84 looper config (bank 92), 85
 * drums (93), 86 KEYS (94), 87 NAM meta (120), 88..123 NAM
 * capture parts (captures 0..5 x chunks 0..5, bank bases
 * 80/86/96/102/108/114); one 768 B record staged at a time.
 * v2 is the first 84 kinds, v1 the legacy 43-kind numbering. */
#define FLIP_BACKUP_KIND_GLOBAL_EQ FLIP_USER_PRESET_COUNT
#define FLIP_BACKUP_KIND_SETLIST (FLIP_USER_PRESET_COUNT + 1)
#define FLIP_BACKUP_KIND_FOOTSWITCH (FLIP_USER_PRESET_COUNT + 2)
#define FLIP_BACKUP_KIND_IR (FLIP_USER_PRESET_COUNT + 3)
#define FLIP_BACKUP_KIND_LOOPER (FLIP_USER_PRESET_COUNT + 4)
#define FLIP_BACKUP_KIND_DRUM (FLIP_USER_PRESET_COUNT + 5)
#define FLIP_BACKUP_KIND_KEYS (FLIP_USER_PRESET_COUNT + 6)
#define FLIP_BACKUP_KIND_NAM_META (FLIP_USER_PRESET_COUNT + 7)
#define FLIP_BACKUP_KIND_NAM_PART0 (FLIP_USER_PRESET_COUNT + 8)
/* 80 presets + 4 globals/IR + 3 config + NAM meta + 36 parts */
#define FLIP_BACKUP_RECORDS (FLIP_USER_PRESET_COUNT + 44)
#define FLIP_BACKUP_RECORDS_V2 (FLIP_USER_PRESET_COUNT + 4)
#define FLIP_BACKUP_MASK_BYTES ((FLIP_BACKUP_RECORDS + 7) / 8)
#define FLIP_BACKUP_CHUNK 128
#define FLIP_BACKUP_CHUNKS 6 /* 768 / 128 */
static struct {
    bool active;
    uint8_t count;
    uint8_t kind[FLIP_BACKUP_RECORDS];
    uint8_t present[FLIP_BACKUP_RECORDS];
    uint32_t crc[FLIP_BACKUP_RECORDS];
    bool committed[FLIP_BACKUP_RECORDS];
    uint8_t version;    /* restore wire version: 1/2 legacy, 3 current */
    uint8_t stage_kind; /* canonical kind, 0xFF = nothing staged */
    uint8_t stage_mask; /* chunk bits received */
} restore_session;
static uint8_t restore_stage[FLIP_PRESET_SERIAL_SIZE];
/* Editor SET_PRESET session: stages one serialized preset in
 * restore_stage (mutually exclusive with a restore session, so
 * the 768 B staging buffer is shared, never clobbered). */
static struct {
    bool active;
    uint8_t slot;
    uint8_t mask; /* 128 B chunk bits received */
    uint32_t crc; /* declared CRC32 of the 768 B record */
} set_preset_session;
static bool geq_save_pending = false;
static uint32_t geq_save_deadline_ms = 0;
static flip_setlist_t setlist;
static bool setlist_save_pending = false;
static uint32_t setlist_save_deadline_ms = 0;
/* Pending navigation commit, applied only on the actual load
 * (unsaved-dialog Cancel discards it): setlist position to
 * activate, or clear-active for a manual preset change. */
static int16_t pending_setlist_pos = -1;
static bool pending_clear_active = false;
static ui_mode_t dialog_return = UI_HOME;
static bool preset_dirty = false;
static bool save_chord_latched = false;
static bool vol_para_latched = false; /* VOL-+VOL+ = panel PARA */
/* Dialog overlay (unsaved protection / save menu), rename edit
 * buffer and long-press tracking. Long-press = held >= 600 ms
 * across handle_input calls (main loop polls); the short action
 * fires on release when no long action consumed the press, for
 * PUSH on HOME (rename) and HOME anywhere (save menu). Other
 * screens keep immediate PUSH/HOME semantics. */
#define FLIP_LONG_MS 600u
static uint8_t dialog_kind = 0; /* 0 none 1 unsaved 2 save 3 reset
                                   4 install choice (first boot) */
static uint8_t install_choice = FLIP_INSTALL_UNDECIDED;
static bool install_dialog_dismissed = false; /* session only */
static void install_load(void); /* defined with record helpers */
static void dialog_close(void);
static uint8_t dialog_sel = 0;
static uint8_t dialog_pending_slot = 0;
static char rename_buf[FLIP_PRESET_NAME_LEN];
static ui_mode_t rename_return = UI_HOME;
static char rename_orig[FLIP_PRESET_NAME_LEN];
static uint8_t rename_cursor = 0;
static uint32_t push_down_ms = 0, home_down_ms = 0;
static bool push_long_fired = false, home_long_fired = false;
static bool push_deferred = false, home_deferred = false;
static uint8_t serial_buf[FLIP_PRESET_SERIAL_SIZE];
static flip_preset_data_t preset_data;
_Static_assert(FLIP_BANK_REGION_BASE +
               2u * FLIP_BANK_HALF_SECTORS * FLIP_STORE_SECTOR == 0xA5000u,
               "bank region must end at the app-area boundary");
_Static_assert(FLIP_USER_PRESET_COUNT == 80 &&
               FLIP_BANK_SLOT_FOOTSWITCH >= FLIP_USER_PRESET_COUNT &&
               FLIP_BANK_SLOT_SETLIST < FLIP_BANK_SLOTS,
               "80 presets must not collide with reserved bank slots");
_Static_assert((FLIP_BANK_HALF_SECTORS - 1u) * FLIP_STORE_SECTOR /
                   FLIP_BANK_RECORD_SIZE >= FLIP_BACKUP_RECORDS + 32u,
               "bank half must hold live set plus journal headroom");

/* ------------------------------------------------------------------ */
/* Factory presets                                                    */
/* ------------------------------------------------------------------ */

static flip_fx_params_t base_params(void)
{
    flip_fx_params_t p;
    memset(&p, 0, sizeof(p));
    p.enabled = FLIP_FX_ALL & (uint8_t)~FLIP_FX_MOD;
    p.mod_rate = 35; p.mod_depth = 50; p.mod_mix = 40;
    p.input_gain = 50;
    p.bass = p.mid = p.treble = 50;
    p.eq_low = p.eq_mid = p.eq_high = 50;
    p.delay_ms = 380;
    p.delay_fb = 35;
    p.pitch.mode = FLIP_PITCH_OCT_UP; /* harmonizer off by default */
    p.pitch.mix = 50;
    p.pitch.retune = -2; /* whole-step-down default */
    flip_auto_params_default(&p.auto_cfg); /* automation off */
    /* Split path B defaults (PID defaults): off, extras off,
     * eq_mid flat -- a memset 0 would read as EQ -15 dB. */
    p.split.mix = 50; p.split.drive_model = FLIP_DRIVE_OD;
    p.split.drive = 40; p.split.amp_model = FLIP_AMP_LEAD;
    p.split.cab_model = FLIP_CAB_4X12;
    p.split.gate = 20; p.split.comp = 20;
    p.split.drive2_model = FLIP_DRIVE_OD; p.split.drive2 = 40;
    p.split.eq_mid = 50;
    p.split.mod_rate = 35; p.split.mod_depth = 50;
    p.master = 80;
    p.dither = true;
    for (uint8_t i = 0; i < 8; i++) p.order[i] = i;
    return p;
}

/* Factory presets P05..P80: original names/voicings, generated
 * varied (not copied stock presets). Each entry pins the amp,
 * cab, drive pedal/model amount, modulation (or -1 = off),
 * delay/reverb models and a "space" amount (0 dry, 1 normal,
 * 2 wet); EQ, gate/comp and mix levels derive deterministically
 * from the slot in make_factory_preset, so the table stays
 * compact in flash and every preset still differs. Together
 * with P01..P04 all 20 amp models and all 20 built-in cab
 * models appear; factory presets never select the user IR. */
typedef struct {
    const char *name;
    uint8_t amp, cab, drive_model, drive;
    int8_t mod; /* FLIP_MOD_* or -1 */
    uint8_t delay_model, reverb_model, space;
} factory_entry_t;
static const factory_entry_t factory_table[FLIP_FACTORY_PRESET_COUNT - 4] = {
    /* P05..P12 worship / clean (church + show) */
    { "DOTTED GRACE",   FLIP_AMP_CHIME,    FLIP_CAB_AIR_2X12,      FLIP_DRIVE_BOOST, 20, FLIP_MOD_CHORUS,  FLIP_DELAY_DOTTED,   FLIP_REVERB_HALL,   2 },
    { "WARM HYMN",      FLIP_AMP_WARM,     FLIP_CAB_OPEN_1X12,     FLIP_DRIVE_BOOST, 25, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   1 },
    { "QUIET PRAYER",      FLIP_AMP_JAZZ,     FLIP_CAB_DARK_2X12,     FLIP_DRIVE_BOOST, 18, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_ROOM,   1 },
    { "SURF BREAK",     FLIP_AMP_SURF,     FLIP_CAB_OPEN_2X12,     FLIP_DRIVE_BOOST, 30, FLIP_MOD_TREMOLO, FLIP_DELAY_ANALOG,   FLIP_REVERB_SPRING, 1 },
    { "ACOUSTIC LIVE",   FLIP_AMP_ACOUSTIC, FLIP_CAB_AIR_2X12,      FLIP_DRIVE_BOOST, 15, FLIP_MOD_CHORUS,  FLIP_DELAY_DIGITAL,  FLIP_REVERB_PLATE,  2 },
    { "PORCH LIGHT",    FLIP_AMP_TWEED,    FLIP_CAB_1X10,          FLIP_DRIVE_OD,    35, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_SPRING, 1 },
    { "SHOW CLEAN",    FLIP_AMP_CLEAN,    FLIP_CAB_CLOSED_2X12,   FLIP_DRIVE_BOOST, 35, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_HALL,   0 },
    { "AMBIENT PAD",    FLIP_AMP_CHIME,    FLIP_CAB_BRIGHT_1X12,   FLIP_DRIVE_BOOST, 22, FLIP_MOD_CHORUS,   FLIP_DELAY_DOTTED,   FLIP_REVERB_SHIMMER,2 },
    /* P13..P20 edge / blues */
    { "EDGE OF TOWN",   FLIP_AMP_EDGE,     FLIP_CAB_2X10,          FLIP_DRIVE_OD,    45, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   1 },
    { "BLUES PORCH",    FLIP_AMP_BLUES,    FLIP_CAB_1X10,          FLIP_DRIVE_OD,    50, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_SPRING, 1 },
    { "SWAMP GRIT",     FLIP_AMP_GRIT,     FLIP_CAB_SMALL_1X8,     FLIP_DRIVE_OD,    55, FLIP_MOD_TREMOLO, FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   1 },
    { "TWEED SMOKE",    FLIP_AMP_TWEED,    FLIP_CAB_VINTAGE_4X12,  FLIP_DRIVE_OD,    48, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_HALL,   1 },
    { "CRUNCH TIME",    FLIP_AMP_CRUNCH,   FLIP_CAB_CLOSED_2X12,   FLIP_DRIVE_OD,    55, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_SPRING, 1 },
    { "BRIT BITE",      FLIP_AMP_BRIT,     FLIP_CAB_2X12,          FLIP_DRIVE_OD,    60, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_PLATE,  1 },
    { "STACK ATTACK",   FLIP_AMP_STACK,    FLIP_CAB_4X12,          FLIP_DRIVE_OD,    62, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_HALL,   1 },
    { "GARAGE DOOR",    FLIP_AMP_GRIT,     FLIP_CAB_1X12,          FLIP_DRIVE_DIST,  50, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   0 },
    /* P21..P30 rock / lead */
    { "ARENA ROCK",     FLIP_AMP_STACK,    FLIP_CAB_MODERN_4X12,   FLIP_DRIVE_OD,    68, FLIP_MOD_CHORUS,  FLIP_DELAY_DUAL,  FLIP_REVERB_HALL,   2 },
    { "LEAD SINGER",    FLIP_AMP_LEAD,     FLIP_CAB_MID_2X12,      FLIP_DRIVE_OD,    75, -1,               FLIP_DELAY_DUCKING, FLIP_REVERB_PLATE,  2 },
    { "SOLO FLIGHT",    FLIP_AMP_SOLO,     FLIP_CAB_CLOSED_2X12,   FLIP_DRIVE_OD,    78, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_HALL,   2 },
    { "BRIT LEAD",      FLIP_AMP_BRIT,     FLIP_CAB_VINTAGE_4X12,  FLIP_DRIVE_OD,    72, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_PLATE,  1 },
    { "CRUNCH LEAD",    FLIP_AMP_CRUNCH,   FLIP_CAB_4X12,          FLIP_DRIVE_DIST,  60, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_ROOM,   1 },
    { "POWER CHORD",    FLIP_AMP_STACK,    FLIP_CAB_SCOOP_4X12,    FLIP_DRIVE_DIST,  65, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_ROOM,   0 },
    { "HIGHWAY DRIVE",  FLIP_AMP_STACK,    FLIP_CAB_2X10,          FLIP_DRIVE_OD,    58, FLIP_MOD_PHASER,  FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   1 },
    { "STADIUM",        FLIP_AMP_LEAD,     FLIP_CAB_4X12,          FLIP_DRIVE_OD,    80, FLIP_MOD_CHORUS,  FLIP_DELAY_PINGPONG, FLIP_REVERB_HALL,   2 },
    { "FLYING SOLO",    FLIP_AMP_SOLO,     FLIP_CAB_BRIGHT_1X12,   FLIP_DRIVE_OD,    82, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_PLATE,  2 },
    { "ROCK BOTTOM",    FLIP_AMP_GRIT,     FLIP_CAB_4X10,          FLIP_DRIVE_OD,    65, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   0 },
    /* P31..P40 metal */
    { "THRASH CAN",     FLIP_AMP_THRASH,   FLIP_CAB_MODERN_4X12,   FLIP_DRIVE_DIST,  75, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_ROOM,   0 },
    { "TIGHT ROPE",     FLIP_AMP_TIGHT,    FLIP_CAB_CLOSED_2X12,   FLIP_DRIVE_DIST,  70, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_ROOM,   0 },
    { "RECTO RIOT",     FLIP_AMP_RECTO,    FLIP_CAB_SCOOP_4X12,    FLIP_DRIVE_DIST,  78, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_HALL,   1 },
    { "DOOM BELLS",     FLIP_AMP_DOOM,     FLIP_CAB_2X15,          FLIP_DRIVE_FUZZ,  65, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_HALL,   2 },
    { "SLUDGE POND",    FLIP_AMP_SLUDGE,   FLIP_CAB_1X15,          FLIP_DRIVE_FUZZ,  70, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   1 },
    { "CORE BREAKER",   FLIP_AMP_TIGHT,    FLIP_CAB_MODERN_4X12,   FLIP_DRIVE_DIST,  82, -1,               FLIP_DELAY_PINGPONG, FLIP_REVERB_PLATE,  1 },
    { "SCOOPED",        FLIP_AMP_THRASH,   FLIP_CAB_SCOOP_4X12,    FLIP_DRIVE_DIST,  72, -1,               FLIP_DELAY_PINGPONG, FLIP_REVERB_PLATE,  0 },
    { "SUB DROP",       FLIP_AMP_DOOM,     FLIP_CAB_SUB_2X12,      FLIP_DRIVE_DIST,  68, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_HALL,   2 },
    { "RIFF MACHINE",   FLIP_AMP_RECTO,    FLIP_CAB_MID_2X12,      FLIP_DRIVE_DIST,  74, -1,               FLIP_DELAY_PINGPONG, FLIP_REVERB_PLATE,  1 },
    { "WALL OF FUZZ",   FLIP_AMP_SLUDGE,   FLIP_CAB_4X10,          FLIP_DRIVE_FUZZ,  80, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_HALL,   1 },
    /* P41..P50 ambient / modulation */
    { "CLOUD CHORUS",   FLIP_AMP_CHIME,    FLIP_CAB_OPEN_2X12,     FLIP_DRIVE_BOOST, 25, FLIP_MOD_CHORUS,  FLIP_DELAY_TAPE,     FLIP_REVERB_CLOUD,  2 },
    { "PHASE MOON",     FLIP_AMP_WARM,     FLIP_CAB_2X12,          FLIP_DRIVE_BOOST, 30, FLIP_MOD_PHASER,  FLIP_DELAY_TAPE,     FLIP_REVERB_PLATE,  2 },
    { "TREMOLO BAY",    FLIP_AMP_SURF,     FLIP_CAB_2X10,          FLIP_DRIVE_BOOST, 36, FLIP_MOD_TREMOLO, FLIP_DELAY_ANALOG,   FLIP_REVERB_PLATE,  1 },
    { "FLANGE RIVER",   FLIP_AMP_CLEAN,    FLIP_CAB_BRIGHT_1X12,   FLIP_DRIVE_BOOST, 32, FLIP_MOD_FLANGER, FLIP_DELAY_DIGITAL,  FLIP_REVERB_PLATE,  1 },
    { "ECHO CANYON",    FLIP_AMP_EDGE,     FLIP_CAB_2X10,          FLIP_DRIVE_OD,    42, -1,               FLIP_DELAY_DOTTED, FLIP_REVERB_HALL,   2 },
    { "TAPE GHOST",     FLIP_AMP_BLUES,    FLIP_CAB_1X10,          FLIP_DRIVE_OD,    45, -1,               FLIP_DELAY_REVERSE,     FLIP_REVERB_HALL,   2 },
    { "GLASS ECHO",     FLIP_AMP_CHIME,    FLIP_CAB_AIR_2X12,      FLIP_DRIVE_BOOST, 30, FLIP_MOD_FLANGER, FLIP_DELAY_MODULATED,     FLIP_REVERB_SPRING, 2 },
    { "SLOW SWELL",     FLIP_AMP_WARM,     FLIP_CAB_OPEN_2X12,     FLIP_DRIVE_BOOST, 20, FLIP_MOD_CHORUS,  FLIP_DELAY_ANALOG,   FLIP_REVERB_SWELL,   2 },
    { "SPRING TANK",    FLIP_AMP_SURF,     FLIP_CAB_2X12,          FLIP_DRIVE_BOOST, 34, FLIP_MOD_TREMOLO, FLIP_DELAY_PINGPONG, FLIP_REVERB_SPRING, 2 },
    { "DREAM POP",      FLIP_AMP_CHIME,    FLIP_CAB_DARK_2X12,     FLIP_DRIVE_BOOST, 26, FLIP_MOD_CHORUS,  FLIP_DELAY_TAPE,     FLIP_REVERB_SHIMMER,   2 },
    /* P51..P60 bass / acoustic / jazz / funk */
    { "DEEP POCKET",    FLIP_AMP_ACOUSTIC, FLIP_CAB_SUB_2X12,      FLIP_DRIVE_BOOST, 40, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_ROOM,   0 },
    { "BASS CAB",       FLIP_AMP_WARM,     FLIP_CAB_1X15,          FLIP_DRIVE_BOOST, 45, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_ROOM,   0 },
    { "SUB BASS",       FLIP_AMP_JAZZ,     FLIP_CAB_2X15,          FLIP_DRIVE_BOOST, 42, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   0 },
    { "FUNK CHOP",      FLIP_AMP_CLEAN,    FLIP_CAB_2X10,          FLIP_DRIVE_BOOST, 38, FLIP_MOD_AUTO_WAH, FLIP_DELAY_DIGITAL,  FLIP_REVERB_ROOM,   0 },
    { "JAZZ BOX",       FLIP_AMP_JAZZ,     FLIP_CAB_1X12,          FLIP_DRIVE_BOOST, 24, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_PLATE,  1 },
    { "ACOUSTIC WARM",  FLIP_AMP_ACOUSTIC, FLIP_CAB_OPEN_1X12,     FLIP_DRIVE_BOOST, 18, FLIP_MOD_CHORUS,  FLIP_DELAY_DIGITAL,  FLIP_REVERB_PLATE,  1 },
    { "NYLON TOUCH",    FLIP_AMP_ACOUSTIC, FLIP_CAB_DARK_2X12,     FLIP_DRIVE_BOOST, 16, FLIP_MOD_VIBRATO, FLIP_DELAY_PINGPONG, FLIP_REVERB_HALL,   1 },
    { "PICKIN PORCH",   FLIP_AMP_TWEED,    FLIP_CAB_2X10,          FLIP_DRIVE_OD,    48, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_SPRING, 1 },
    { "CHICKEN PICK",   FLIP_AMP_CHIME,    FLIP_CAB_BRIGHT_1X12,   FLIP_DRIVE_BOOST, 36, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_SPRING, 1 },
    { "LOW RIDER",      FLIP_AMP_BLUES,    FLIP_CAB_4X10,          FLIP_DRIVE_OD,    52, FLIP_MOD_TREMOLO, FLIP_DELAY_TAPE,     FLIP_REVERB_ROOM,   1 },
    /* P61..P70 experimental / heavy */
    { "FUZZ BOX",       FLIP_AMP_GRIT,     FLIP_CAB_SMALL_1X8,     FLIP_DRIVE_FUZZ,  75, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   0 },
    { "BROKEN RADIO",   FLIP_AMP_GRIT,     FLIP_CAB_SMALL_1X8,     FLIP_DRIVE_DIST,  60, FLIP_MOD_FLANGER, FLIP_DELAY_TAPE,     FLIP_REVERB_ROOM,   1 },
    { "LO FI LOOP",     FLIP_AMP_WARM,     FLIP_CAB_SMALL_1X8,     FLIP_DRIVE_BOOST, 45, FLIP_MOD_TREMOLO, FLIP_DELAY_TAPE,     FLIP_REVERB_ROOM,   2 },
    { "DOOM ROOM",      FLIP_AMP_DOOM,     FLIP_CAB_DARK_2X12,     FLIP_DRIVE_FUZZ,  60, FLIP_MOD_TREMOLO, FLIP_DELAY_ANALOG,   FLIP_REVERB_SPRING, 1 },
    { "SLUDGE HAMMER",  FLIP_AMP_SLUDGE,   FLIP_CAB_SUB_2X12,      FLIP_DRIVE_FUZZ,  78, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_HALL,   2 },
    { "THRASH LEAD",    FLIP_AMP_THRASH,   FLIP_CAB_MODERN_4X12,   FLIP_DRIVE_DIST,  84, -1,               FLIP_DELAY_PINGPONG, FLIP_REVERB_PLATE,  2 },
    { "TIGHT SOLO",     FLIP_AMP_TIGHT,    FLIP_CAB_MID_2X12,      FLIP_DRIVE_OD,    80, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_PLATE,  2 },
    { "RECTO LEAD",     FLIP_AMP_RECTO,    FLIP_CAB_CLOSED_2X12,   FLIP_DRIVE_DIST,  80, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_HALL,   2 },
    { "SOLO BURN",      FLIP_AMP_SOLO,     FLIP_CAB_4X12,          FLIP_DRIVE_OD,    85, -1,               FLIP_DELAY_PINGPONG, FLIP_REVERB_HALL,   2 },
    { "STACK BURN",     FLIP_AMP_STACK,    FLIP_CAB_VINTAGE_4X12,  FLIP_DRIVE_OD,    76, FLIP_MOD_PHASER,  FLIP_DELAY_ANALOG,   FLIP_REVERB_PLATE,  1 },
    /* P71..P80 show finale */
    { "FIRST LIGHT",    FLIP_AMP_CLEAN,    FLIP_CAB_OPEN_2X12,     FLIP_DRIVE_BOOST, 22, FLIP_MOD_CHORUS,  FLIP_DELAY_DIGITAL,  FLIP_REVERB_HALL,   2 },
    { "LAST TRAIN",     FLIP_AMP_EDGE,     FLIP_CAB_2X12,          FLIP_DRIVE_OD,    52, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_ROOM,   1 },
    { "BLUE HOUR",      FLIP_AMP_BLUES,    FLIP_CAB_DARK_2X12,     FLIP_DRIVE_OD,    48, -1,               FLIP_DELAY_ANALOG,   FLIP_REVERB_PLATE,  1 },
    { "GOLDEN HOUR",    FLIP_AMP_CHIME,    FLIP_CAB_OPEN_1X12,     FLIP_DRIVE_BOOST, 34, FLIP_MOD_ROTARY, FLIP_DELAY_ANALOG,   FLIP_REVERB_PLATE,  1 },
    { "MIDNIGHT RIFF",  FLIP_AMP_STACK,    FLIP_CAB_CLOSED_2X12,   FLIP_DRIVE_OD,    66, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_ROOM,   0 },
    { "HEAVY WEATHER",  FLIP_AMP_DOOM,     FLIP_CAB_1X15,          FLIP_DRIVE_FUZZ,  68, -1,               FLIP_DELAY_TAPE,     FLIP_REVERB_HALL,   2 },
    { "CLEAR SKY",      FLIP_AMP_ACOUSTIC, FLIP_CAB_BRIGHT_1X12,   FLIP_DRIVE_BOOST, 24, FLIP_MOD_CHORUS,  FLIP_DELAY_ANALOG,   FLIP_REVERB_ROOM,   1 },
    { "ROUGH EDGE",     FLIP_AMP_GRIT,     FLIP_CAB_1X12,          FLIP_DRIVE_OD,    60, -1,               FLIP_DELAY_DIGITAL,  FLIP_REVERB_PLATE,  1 },
    { "FINAL SOLO",     FLIP_AMP_SOLO,     FLIP_CAB_MODERN_4X12,   FLIP_DRIVE_OD,    83, FLIP_MOD_CHORUS,  FLIP_DELAY_PINGPONG, FLIP_REVERB_HALL,   2 },
    { "FLIPSIDE LIVE",  FLIP_AMP_LEAD,     FLIP_CAB_MODERN_4X12,   FLIP_DRIVE_DIST,  70, FLIP_MOD_PHASER,  FLIP_DELAY_DIGITAL,  FLIP_REVERB_PLATE,  1 },
};

static const char *factory_preset_name(uint8_t slot)
{
    static const char *legacy[4] = { "SUNDAY CLEAN", "PRAISE DRIVE",
                                     "CELEBRATION", "GLORY LEAD" };
    if (slot < 4) return legacy[slot];
    if (slot < FLIP_FACTORY_PRESET_COUNT)
        return factory_table[slot - 4].name;
    return legacy[0];
}

uint8_t flip_app_factory_category(uint8_t slot)
{
    if (slot < 4) return FLIP_FACTORY_CAT_LIVE;
    if (slot < 12) return FLIP_FACTORY_CAT_WORSHIP;
    if (slot < 20) return FLIP_FACTORY_CAT_BLUES;
    if (slot < 30) return FLIP_FACTORY_CAT_ROCK;
    if (slot < 40) return FLIP_FACTORY_CAT_METAL;
    if (slot < 50) return FLIP_FACTORY_CAT_AMBIENT;
    if (slot < 60) return FLIP_FACTORY_CAT_BASS_JAZZ_FUNK;
    if (slot < 70) return FLIP_FACTORY_CAT_EXPERIMENTAL;
    return FLIP_FACTORY_CAT_SHOW;
}
const char *flip_app_factory_category_name(uint8_t slot)
{
    static const char *names[FLIP_FACTORY_CAT_COUNT] = {
        "LIVE", "WORSHIP", "BLUES", "ROCK", "METAL",
        "AMBIENT", "BASS/JAZZ/FUNK", "EXPERIMENTAL", "SHOW"
    };
    if (slot >= FLIP_FACTORY_PRESET_COUNT) return NULL;
    return names[flip_app_factory_category(slot)];
}
/* Curated voicing profile per category (preset set v2): EQ,
 * gate/comp, delay time/feedback and mod character are chosen
 * for the musical job, not derived pseudo-randomly from the
 * slot. Small position-in-block offsets keep neighbours from
 * sharing a setup without leaving the category's intent. */
typedef struct {
    uint8_t gate, comp, bass, mid, treble;
    uint8_t eq_low, eq_mid, eq_high;
    uint16_t delay_ms;
    uint8_t delay_fb, reverb_decay;
    uint8_t mod_rate, mod_depth, mod_mix;
    int8_t wet_trim; /* added to space-derived wet mixes */
} factory_profile_t;
static const factory_profile_t factory_profiles[FLIP_FACTORY_CAT_COUNT] = {
    /* LIVE (P01..P04 are hand-voiced below) */
    { 25, 25, 55, 55, 55, 50, 50, 50, 380, 35, 50, 35, 50, 40, 0 },
    /* WORSHIP: dotted-eighth delay (375 ms = .8th @120 BPM),
     firm comp, open top, wet but intelligible in a room */
    { 14, 52, 52, 46, 58, 50, 48, 54, 375, 38, 62, 24, 40, 32, 2 },
    /* BLUES: mid-forward, spring-friendly, loose gate */
    { 22, 28, 54, 56, 52, 52, 54, 50, 340, 28, 46, 30, 45, 36, 0 },
    /* ROCK: pushed mids, tight-ish gate, slap-to-solo delay */
    { 30, 20, 54, 58, 56, 52, 55, 53, 360, 32, 48, 34, 48, 38, 0 },
    /* METAL: hard gate, scooped mids, dry and tight */
    { 48, 12, 58, 42, 58, 54, 44, 56, 320, 26, 40, 38, 50, 36, -4 },
    /* AMBIENT: soft gate, long feedback, wet by design */
    { 12, 42, 50, 46, 56, 48, 47, 54, 520, 48, 72, 24, 55, 48, 4 },
    /* BASS/JAZZ/FUNK: round low end, strong comp, short space */
    { 18, 52, 58, 50, 48, 55, 50, 46, 300, 22, 42, 42, 55, 44, -4 },
    /* EXPERIMENTAL: grit and movement over polish */
    { 34, 18, 56, 48, 54, 53, 48, 52, 460, 42, 60, 46, 62, 50, 4 },
    /* SHOW: best-of balance, stage-ready */
    { 26, 24, 54, 54, 56, 52, 52, 53, 400, 36, 54, 32, 50, 40, 2 },
};

static void make_factory_preset(uint8_t slot)
{
    flip_fx_params_t p = base_params(); /* default voicing */
    const char *name = factory_preset_name(slot);
    if (slot >= 4 && slot < FLIP_FACTORY_PRESET_COUNT) {
        /* P05..P80 from the table + category profile; small
         * position offsets vary neighbours musically. */
        const factory_entry_t *e = &factory_table[slot - 4];
        const factory_profile_t *pr =
            &factory_profiles[flip_app_factory_category(slot)];
        int pos = slot % 10; /* position inside the block */
        p.amp_model = e->amp;
        p.cab_model = e->cab;
        p.drive_model = e->drive_model;
        p.drive = e->drive;
        p.gate = (uint8_t)(pr->gate +
                           (e->drive >= 70 ? 10 :
                            e->drive >= 55 ? 5 :
                            e->drive <= 25 ? -4 : 0) + pos % 3);
        p.comp = (uint8_t)(pr->comp +
                           (e->drive_model == FLIP_DRIVE_BOOST ? 6 :
                            e->drive >= 70 ? -6 : 0));
        p.bass = (uint8_t)(pr->bass + (pos * 3) % 9 - 4);
        p.mid = (uint8_t)(pr->mid + (pos * 5 + 2) % 9 - 4);
        p.treble = (uint8_t)(pr->treble + (pos * 7 + 4) % 9 - 4);
        p.eq_low = pr->eq_low;
        p.eq_mid = pr->eq_mid;
        p.eq_high = pr->eq_high;
        p.delay_model = e->delay_model;
        p.delay_ms = (uint16_t)(pr->delay_ms + (pos - 4) * 15);
        p.delay_fb = (uint8_t)(pr->delay_fb + pos % 4);
        {
            int dm = (e->space == 0 ? 8 : e->space == 1 ? 18 : 32) +
                     pr->wet_trim + (pos % 5) * 3;
            int rm = (e->space == 0 ? 10 : e->space == 1 ? 24 : 40) +
                     pr->wet_trim + ((pos + 2) % 5) * 3;
            p.delay_mix = (uint8_t)(dm < 0 ? 0 : dm > 90 ? 90 : dm);
            p.reverb_mix = (uint8_t)(rm < 0 ? 0 : rm > 90 ? 90 : rm);
        }
        p.reverb_model = e->reverb_model;
        p.reverb_decay = (uint8_t)(pr->reverb_decay + pos % 6);
        if (e->mod >= 0) {
            p.enabled |= FLIP_FX_MOD;
            p.mod_model = (uint8_t)e->mod;
            p.mod_rate = (uint8_t)(pr->mod_rate + (pos % 5) * 3);
            p.mod_depth = (uint8_t)(pr->mod_depth + pos % 5);
            p.mod_mix = (uint8_t)(pr->mod_mix + pos % 4);
            /* Vibrato/flanger at chorus mix levels eat RMS
             * (audit: MIDNIGHT CLEAN / FLANGE RIVER quietest);
             * keep them as colour, not the whole signal. */
            if (e->mod == FLIP_MOD_VIBRATO) {
                p.mod_mix = (uint8_t)(p.mod_mix > 16 ? p.mod_mix - 16 : 8);
                p.mod_depth = (uint8_t)(p.mod_depth > 12
                                            ? p.mod_depth - 12 : 20);
            } else if (e->mod == FLIP_MOD_FLANGER) {
                p.mod_mix = (uint8_t)(p.mod_mix > 12 ? p.mod_mix - 12 : 8);
            }
        }
        /* Loudness compensation (block F audit): amp families
         * differ ~5x in rendered RMS at equal master (clean
         * CHIME/ACOUSTIC quiet, DOOM/SLUDGE hot and clipping),
         * so factory master/input trim per amp family, plus
         * drive-amount and wet-space terms. Measured with
         * tests/flip_preset_ui_audit_test.c hot-chord render:
         * no hard clipping, RMS spread < ~2.5x. User presets
         * are untouched; this is factory voicing only. */
        {
            static const int8_t amp_master_trim[FLIP_AMP_MODEL_COUNT] = {
                /* CLEAN CRUNCH LEAD BRIT TWEED RECTO */
                11, -8, -8, -12, -9, -8,
                /* CHIME WARM JAZZ SURF EDGE BLUES */
                16, 5, 4, 9, -9, -11,
                /* STACK GRIT SLUDGE THRASH TIGHT DOOM */
                -12, -6, -10, -5, -4, -14,
                /* SOLO ACOUSTIC */
                -8, 11
            };
            static const int8_t amp_input_trim[FLIP_AMP_MODEL_COUNT] = {
                8, 0, 0, 0, 0, 0,
                14, 4, 6, 4, 0, 0,
                0, 0, 0, 0, 0, 0,
                0, 10
            };
            /* Bass cabs (SUB/2X15/1X15) render far hotter on
             * low strings than guitar cabs at equal master. */
            static const int8_t cab_master_trim[FLIP_CAB_MODEL_COUNT] = {
                /* 2X12 1X12 4X12 IR 1X10 2X10 4X10 1X15 2X15 */
                0, 0, -2, 0, 2, 0, -6, -12, -14,
                /* OPEN1 OPEN2 CLOSED VINT MODERN BRIGHT DARK SCOOP */
                0, 0, -2, 0, -2, 0, -2, -4,
                /* MID SMALL SUB AIR */
                -2, 4, -16, 0
            };
            int master = 80 + amp_master_trim[e->amp] +
                         cab_master_trim[e->cab];
            if (e->drive >= 75) master -= 4;
            else if (e->drive >= 60) master -= 2;
            else if (e->drive <= 25 &&
                     e->drive_model == FLIP_DRIVE_BOOST) master += 2;
            if (e->drive_model == FLIP_DRIVE_BOOST && e->drive >= 35)
                master -= 4; /* hot clean boost peaks first */
            if (e->space == 2) master -= 3;
            else if (e->space == 0) master += 2;
            if (master < 52) master = 52;
            if (master > 98) master = 98;
            /* Bass-cab presets: no input makeup (low strings
             * peak first) and extra master headroom. */
            if (e->cab == FLIP_CAB_SUB_2X12 ||
                e->cab == FLIP_CAB_1X15 || e->cab == FLIP_CAB_2X15) {
                master -= 6;
                p.input_gain = 44;
            } else {
                p.input_gain = (uint8_t)(50 + amp_input_trim[e->amp]);
            }
            if (master < 52) master = 52;
            p.master = (uint8_t)master;
        }
        current_preset.fx = p;
        snprintf(current_preset.name, FLIP_PRESET_NAME_LEN, "%s", name);
        return;
    }
    switch (slot) {
    case 0:

    p = base_params();
    p.drive_model = FLIP_DRIVE_BOOST; p.amp_model = FLIP_AMP_CLEAN;
    p.drive = 25;
    p.enabled |= FLIP_FX_MOD; p.mod_model = FLIP_MOD_CHORUS;
    p.mod_rate = 30; p.mod_depth = 45; p.mod_mix = 35;
    p.gate = 15; p.comp = 45;
    p.bass = 55; p.mid = 45; p.treble = 60;
    p.delay_mix = 18; p.reverb_mix = 35; p.reverb_decay = 55;
    p.master = 91; p.input_gain = 58; /* CLEAN trim, see table */
    name = "SUNDAY CLEAN";

        break;
    case 1:
    p = base_params();
    p.drive_model = FLIP_DRIVE_OD; p.amp_model = FLIP_AMP_CRUNCH;
    p.drive = 55;
    p.gate = 25; p.comp = 20;
    p.bass = 58; p.mid = 62; p.treble = 55;
    p.delay_mix = 12; p.reverb_mix = 22; p.reverb_decay = 45;
    p.master = 74; /* CRUNCH trim */
    name = "PRAISE DRIVE";

        break;
    case 2:
    p = base_params();
    p.drive_model = FLIP_DRIVE_DIST; p.amp_model = FLIP_AMP_RECTO;
    p.drive = 70;
    p.gate = 55; p.comp = 10;
    p.bass = 62; p.mid = 38; p.treble = 60;
    p.eq_low = 55; p.eq_mid = 45; p.eq_high = 55;
    p.delay_mix = 8; p.reverb_mix = 15; p.reverb_decay = 40;
    p.master = 70; /* RECTO trim */
    name = "CELEBRATION";

        break;
    case 3:
    p = base_params();
    p.drive_model = FLIP_DRIVE_OD; p.amp_model = FLIP_AMP_LEAD;
    p.drive = 80;
    p.gate = 35; p.comp = 35;
    p.bass = 50; p.mid = 70; p.treble = 58;
    p.delay_model = FLIP_DELAY_DOTTED;
    p.delay_ms = 375; p.delay_fb = 42; p.delay_mix = 30;
    p.reverb_mix = 40; p.reverb_decay = 65;
    p.master = 66; /* GLORY LEAD trim: dotted delay peaks */
    name = "GLORY LEAD";
        break;
    default:
        break;
    }
    current_preset.fx = p;
    snprintf(current_preset.name, FLIP_PRESET_NAME_LEN, "%s", name);
}

uint8_t flip_app_preset_count(void) { return FLIP_USER_PRESET_COUNT; }

const flip_preset_t *flip_app_current_preset(void)
{
    return &current_preset;
}

/* Scene snapshots (A-D): full parameter sets inside the preset
 * record. Scene A is the preset base (schema fx): loading
 * normalizes A to fx and enables it, so records saved before
 * scenes were app state (all scenes disabled, fx duplicated)
 * gain a real A and empty B-D. Applying a scene only swaps the
 * parameter set (flip_fx_set_params keeps delay/reverb tails
 * running); morph resets to side A. The active scene is
 * runtime state:
 * every preset load starts on A. */
static void scenes_from_preset_data(void)
{
    for (int i = 0; i < FLIP_SCENE_COUNT; i++) {
        scene_params[i] = preset_data.scenes[i];
        scene_enabled[i] = preset_data.scene_enabled[i] ? 1 : 0;
    }
    scene_params[0] = current_preset.fx;
    scene_enabled[0] = 1;
    preset_fx_b = preset_data.fx_b;
    morph_cfg = preset_data.morph;
    if (flip_morph_config_is_unset(&morph_cfg))
        flip_morph_config_default(&morph_cfg);
    flip_morph_config_sanitize(&morph_cfg);
    ui_stub.scene = 0;
}
/* Factory side B: a distinct second timbre per preset, derived
 * deterministically from side A (clean presets get a driven,
 * wetter B; hot presets get a cleaner, wetter B; mid presets
 * push drive + space). Models stay side A's, so factory morph
 * is a continuous sweep with no midpoint model jump; users can
 * capture any A (models included) into B. Master compensates
 * the drive change so the sweep does not lurch in level. */
static flip_fx_params_t factory_side_b(uint8_t slot,
                                       const flip_fx_params_t *a)
{
    flip_fx_params_t b = *a;
    if (a->drive < 45) {
        b.drive = (uint8_t)(a->drive + 32 > 100 ? 100 : a->drive + 32);
        b.comp = (uint8_t)(a->comp > 15 ? a->comp - 15 : 0);
        b.master = (uint8_t)(a->master > 46 ? a->master - 6 : 40);
    } else if (a->drive > 65) {
        b.drive = (uint8_t)(a->drive - 34);
        b.comp = (uint8_t)(a->comp + 18 > 100 ? 100 : a->comp + 18);
        b.gate = (uint8_t)(a->gate > 15 ? a->gate - 15 : 0);
        b.master = (uint8_t)(a->master + 5 > 98 ? 98 : a->master + 5);
    } else {
        b.drive = (uint8_t)(a->drive + 22 > 100 ? 100 : a->drive + 22);
        b.master = (uint8_t)(a->master > 44 ? a->master - 4 : 40);
    }
    b.delay_mix = (uint8_t)(a->delay_mix + 14 > 100 ? 100
                                                    : a->delay_mix + 14);
    b.reverb_mix = (uint8_t)(a->reverb_mix + 14 > 100 ? 100
                                                      : a->reverb_mix + 14);
    b.delay_ms = (uint16_t)(a->delay_ms * 3u / 2u > 900u ? 900u
                                                         : a->delay_ms * 3u / 2u);
    if (a->enabled & FLIP_FX_MOD) {
        b.mod_mix = (uint8_t)(a->mod_mix + 20 > 100 ? 100
                                                    : a->mod_mix + 20);
        b.mod_depth = (uint8_t)(a->mod_depth + 15 > 100 ? 100
                                                        : a->mod_depth + 15);
    } else {
        b.enabled |= FLIP_FX_MOD;
        b.mod_model = FLIP_MOD_CHORUS;
        b.mod_rate = 30; b.mod_depth = 45; b.mod_mix = 38;
    }
    /* Slot-parity tone tilt so neighbouring presets' B sides
     * lean different ways. */
    if (slot & 1u) {
        b.treble = (uint8_t)(a->treble + 8 > 100 ? 100 : a->treble + 8);
        b.mid = (uint8_t)(a->mid > 8 ? a->mid - 8 : 0);
    } else {
        b.bass = (uint8_t)(a->bass + 8 > 100 ? 100 : a->bass + 8);
        b.treble = (uint8_t)(a->treble > 8 ? a->treble - 8 : 0);
    }
    return b;
}
/* Factory scenes (preset set v2): every stock preset ships
 * four stage-ready snapshots -- A = the preset, B = rhythm
 * (less drive/space, tighter), C = lead (more drive, delay
 * up, master compensated), D = contrast (cleaner + wetter,
 * chorus on). Models stay A's so scene changes never jump
 * amp/cab character; users overwrite any scene by capturing. */
static void scenes_factory(uint8_t slot)
{
    const flip_fx_params_t *a = &current_preset.fx;
    for (int i = 0; i < FLIP_SCENE_COUNT; i++) {
        scene_params[i] = *a;
        scene_enabled[i] = 1;
    }
    flip_fx_params_t *b = &scene_params[1];
    b->drive = (uint8_t)(a->drive > 18 ? a->drive - 18 : 0);
    b->delay_mix = (uint8_t)(a->delay_mix > 8 ? a->delay_mix - 8 : 0);
    b->reverb_mix = (uint8_t)(a->reverb_mix > 8 ? a->reverb_mix - 8 : 0);
    b->gate = (uint8_t)(a->gate + 6 > 100 ? 100 : a->gate + 6);
    b->master = (uint8_t)(a->master + 3 > 98 ? 98 : a->master + 3);
    flip_fx_params_t *c = &scene_params[2];
    c->drive = (uint8_t)(a->drive + 16 > 100 ? 100 : a->drive + 16);
    c->mid = (uint8_t)(a->mid + 8 > 100 ? 100 : a->mid + 8);
    c->delay_mix = (uint8_t)(a->delay_mix + 14 > 100 ? 100
                                                     : a->delay_mix + 14);
    c->delay_ms = (uint16_t)(a->delay_ms + 80 > 900 ? 900
                                                    : a->delay_ms + 80);
    c->reverb_mix = (uint8_t)(a->reverb_mix + 8 > 100 ? 100
                                                      : a->reverb_mix + 8);
    c->master = (uint8_t)(a->master > 44 ? a->master - 4 : 40);
    flip_fx_params_t *d = &scene_params[3];
    d->drive = (uint8_t)(a->drive > 30 ? a->drive - 30 : 5);
    d->comp = (uint8_t)(a->comp + 16 > 100 ? 100 : a->comp + 16);
    d->delay_mix = (uint8_t)(a->delay_mix + 18 > 100 ? 100
                                                     : a->delay_mix + 18);
    d->reverb_mix = (uint8_t)(a->reverb_mix + 18 > 100 ? 100
                                                       : a->reverb_mix + 18);
    d->master = (uint8_t)(a->master + 4 > 98 ? 98 : a->master + 4);
    if (!(a->enabled & FLIP_FX_MOD)) {
        d->enabled |= FLIP_FX_MOD;
        d->mod_model = FLIP_MOD_CHORUS;
        d->mod_rate = 28; d->mod_depth = 45; d->mod_mix = 38;
    }
    preset_fx_b = factory_side_b(slot, &current_preset.fx);
    flip_morph_config_default(&morph_cfg);
    ui_stub.scene = 0;
}
/* Write the live parameters back into the active snapshot. */
static void scene_sync_active(void)
{
    scene_params[ui_stub.scene & 3u] = current_preset.fx;
    scene_enabled[ui_stub.scene & 3u] = 1;
}
uint8_t flip_app_scene_active(void) { return ui_stub.scene & 3u; }
bool flip_app_scene_enabled(uint8_t scene)
{
    return scene < FLIP_SCENE_COUNT && scene_enabled[scene] != 0;
}
const flip_fx_params_t *flip_app_scene_params(uint8_t scene)
{
    if (scene >= FLIP_SCENE_COUNT) return NULL;
    /* The active snapshot's live copy is current_preset.fx. */
    return scene == flip_app_scene_active() ? &current_preset.fx
                                            : &scene_params[scene];
}
/* ---- Morph A<->B (docs/morph.md) ---- */
/* Re-interpolate A/B at the heard position into morph_live and
 * apply it to the DSP. Every parameter-edit path funnels here
 * instead of applying current_preset.fx directly, so edits
 * (which always edit side A) are heard through the morph and
 * stored A/B are never overwritten by the interpolated set.
 * preset_switch=true uses spillover/crossfade (preset/scene
 * load); plain applies keep tails and rely on the morph
 * smoothing + DSP per-sample mix smoothing against zipper. */
static void morph_apply_live(bool preset_switch)
{
    flip_morph_interpolate_cfg(&current_preset.fx, &preset_fx_b,
                               flip_morph_permille(&morph),
                               &morph_cfg, &morph_live);
    morph.applied_q16 = morph.smooth_q16;
    morph.apply_wait = 0; /* rate-limit spacing from this apply */
    if (preset_switch)
        flip_fx_preset_switch(&flip_fx, &morph_live);
    else
        flip_fx_set_params(&flip_fx, &morph_live);
    flip_master_volume = (uint32_t)morph_live.master * 10u;
}
/* Automation apply (docs/automation.md): advance LFO +
 * envelope by this block, offset the assigned targets on a
 * copy of morph_live, and push it into the DSP only when a
 * target value changed (parameter-unit quantization). Stored
 * A/B/scenes are never touched; morph edits re-apply the
 * base and the next block re-offsets it. */
static void automation_apply(const int16_t *in_l,
                             const int16_t *in_r,
                             uint32_t nframes)
{
    flip_auto_params_t cfg = morph_live.auto_cfg;
    flip_auto_sanitize(&cfg);
    if (!flip_auto_active(&cfg)) {
        if (auto_applied) {
            flip_fx_set_params(&flip_fx, &morph_live);
            auto_applied = false;
        }
        flip_auto_advance(&auto_state, &cfg, 0, nframes,
                          ui_stub.metro_bpm);
        return;
    }
    int32_t peak = 0;
    if (cfg.env_on && in_l && in_r) {
        for (uint32_t i = 0; i < nframes; i++) {
            int32_t a = in_l[i] < 0 ? -in_l[i] : in_l[i];
            int32_t b = in_r[i] < 0 ? -in_r[i] : in_r[i];
            if (a > peak) peak = a;
            if (b > peak) peak = b;
        }
    }
    flip_auto_advance(&auto_state, &cfg, peak, nframes,
                      midi_clock.locked ? midi_clock.bpm
                                        : ui_stub.metro_bpm);
    flip_fx_params_t mod = morph_live;
    const struct { uint8_t on; uint8_t target; int32_t off; }
    src[2] = {
        { cfg.lfo_on, cfg.lfo_target, 0 },
        { cfg.env_on, cfg.env_target, 0 }
    };
    bool changed = !auto_applied;
    for (int s = 0; s < 2; s++) {
        if (!src[s].on) continue;
        const flip_param_meta_t *m =
            flip_param_meta(src[s].target);
        if (!m) continue;
        int32_t base = 0, heard = 0;
        if (flip_param_get(&morph_live, src[s].target,
                           &base) != 0)
            continue;
        int32_t span = m->max - m->min;
        int32_t off = s == 0
            ? flip_auto_lfo_offset(&auto_state, &cfg, span)
            : flip_auto_env_offset(&auto_state, &cfg, span);
        /* Both sources on one target sum: read the running
         * modulated value as the second source's base. */
        int32_t cur = base;
        (void)flip_param_get(&mod, src[s].target, &cur);
        (void)flip_param_set(&mod, src[s].target,
                             (s == 0 ? base : cur) + off);
        int32_t want = 0;
        (void)flip_param_get(&mod, src[s].target, &want);
        (void)flip_param_get(&flip_fx.params, src[s].target,
                             &heard);
        if (want != heard) changed = true;
    }
    if (changed) {
        flip_fx_set_params(&flip_fx, &mod);
        auto_applied = true;
    }
}
static void morph_reset_runtime(void)
{
    flip_morph_reset(&morph);
    ui_stub.morph_pct = 0;
}
uint32_t flip_app_morph_permille(void)
{ return flip_morph_permille(&morph); }
uint32_t flip_app_morph_target_permille(void)
{ return flip_morph_target_permille(&morph); }
uint8_t flip_app_morph_mode(void) { return morph.mode; }
void flip_app_morph_set_permille(uint32_t permille)
{
    flip_morph_set_permille(&morph, permille);
    ui_stub.morph_pct = (uint8_t)(flip_morph_target_permille(&morph) / 10u);
}
void flip_app_morph_toggle_ramp(void) { flip_morph_toggle_ramp(&morph); }
void flip_app_morph_hold(bool held) { flip_morph_hold(&morph, held); }
void flip_app_morph_set_auto(bool enabled)
{ flip_morph_set_auto(&morph, enabled); }
void flip_app_morph_capture_b(void)
{
    /* Capture side A as dialled (not the interpolated sound):
     * dial A, capture, dial the new A, morph between them.
     * Position does not move; if morph is at B the captured
     * sound is what B becomes. */
    if (memcmp(&preset_fx_b, &current_preset.fx,
               sizeof(preset_fx_b)) != 0)
        preset_dirty = true;
    preset_fx_b = current_preset.fx;
    morph_apply_live(false);
    flip_log("flip_app: morph capture B\n");
}
const flip_fx_params_t *flip_app_morph_side_b(void)
{ return &preset_fx_b; }
const flip_fx_params_t *flip_app_morph_live_params(void)
{ return &morph_live; }
const flip_morph_config_t *flip_app_morph_config(void)
{ return &morph_cfg; }
/* Scene morph target (block 3): an enabled target ramps morph
 * from wherever it is commanded now to the scene's percent
 * over the ramp time; no target keeps the legacy reset to A,
 * so a scene without a target still sounds like itself. */
static void morph_scene_arrive(uint8_t scene)
{
    if (morph_cfg.scene_target_enabled & (uint8_t)(1u << scene)) {
        flip_morph_ramp_to(&morph,
            (uint32_t)morph_cfg.scene_target_pct[scene] * 10u);
        ui_stub.morph_pct =
            (uint8_t)(flip_morph_target_permille(&morph) / 10u);
    } else {
        morph_reset_runtime();
    }
}
int flip_app_morph_set_block(uint8_t block, bool enabled,
                             uint8_t amount)
{
    if (block >= FLIP_MORPH_BLOCK_COUNT ||
        amount > FLIP_MORPH_AMOUNT_MAX)
        return -1;
    uint16_t mask = (uint16_t)(enabled
        ? (morph_cfg.block_mask | (1u << block))
        : (morph_cfg.block_mask & ~(1u << block)));
    if (mask != morph_cfg.block_mask ||
        amount != morph_cfg.amount[block])
        preset_dirty = true;
    morph_cfg.block_mask = mask;
    morph_cfg.amount[block] = amount;
    morph_apply_live(false); /* heard at once at this position */
    return 0;
}
int flip_app_morph_set_scene_target(uint8_t scene, uint8_t pct,
                                    bool enabled)
{
    if (scene >= FLIP_SCENE_COUNT || pct > 100) return -1;
    uint8_t en = (uint8_t)(enabled
        ? (morph_cfg.scene_target_enabled | (1u << scene))
        : (morph_cfg.scene_target_enabled & ~(1u << scene)));
    if (en != morph_cfg.scene_target_enabled ||
        pct != morph_cfg.scene_target_pct[scene])
        preset_dirty = true;
    morph_cfg.scene_target_enabled = en;
    morph_cfg.scene_target_pct[scene] = pct;
    return 0;
}
void flip_app_morph_config_reset(void)
{
    flip_morph_config_t def;
    flip_morph_config_default(&def);
    if (memcmp(&def, &morph_cfg, sizeof(def)) != 0)
        preset_dirty = true;
    morph_cfg = def;
    morph_apply_live(false);
}

/* Pedalboard stomp/model (flip_pedalboard.h): edits side A
 * like every panel edit, heard through morph, dirty. */
int flip_app_pedalboard_stomp(uint8_t slot)
{
    if (slot >= FLIP_PEDAL_SLOTS) return -1;
    if (flip_pedalboard_toggle(&current_preset.fx,
                               pedalboard_cfg.slot_target[slot])) {
        preset_dirty = true;
        morph_apply_live(false);
    }
    return 0;
}
int flip_app_pedalboard_stomp_fs(uint8_t sw)
{
    if (sw >= FLIP_PEDAL_FS_COUNT) return -1;
    return flip_app_pedalboard_stomp(pedalboard_cfg.fs_slot[sw]);
}
int flip_app_pedalboard_cycle_model(uint8_t slot)
{
    if (slot >= FLIP_PEDAL_SLOTS) return -1;
    if (flip_pedalboard_cycle_model(
            &current_preset.fx, pedalboard_cfg.slot_target[slot])) {
        preset_dirty = true;
        morph_apply_live(false);
    }
    return 0;
}

int flip_app_scene_select(uint8_t scene)
{
    if (scene >= FLIP_SCENE_COUNT) return -1;
    if (scene == flip_app_scene_active()) {
        /* Re-selecting the active scene re-ramps to its morph
         * target (footswitch recall); without a target it is
         * the old no-op. */
        if (morph_cfg.scene_target_enabled & (uint8_t)(1u << scene))
            morph_scene_arrive(scene);
        return 0;
    }
    scene_sync_active();
    if (!scene_enabled[scene]) {
        /* First visit: clone the live sound so the new scene
         * starts from here and diverges as it is edited. This
         * is new preset state, so it marks the preset dirty;
         * switching between enabled scenes changes no stored
         * state and never dirties by itself. */
        scene_params[scene] = current_preset.fx;
        scene_enabled[scene] = 1;
        preset_dirty = true;
    }
    ui_stub.scene = scene;
    current_preset.fx = scene_params[scene];
    morph_scene_arrive(scene); /* target ramp, else pure A */
    morph_apply_live(true);
    flip_log("flip_app: scene %c\n", 'A' + scene);
    return 0;
}
int flip_app_scene_capture(uint8_t scene)
{
    if (scene >= FLIP_SCENE_COUNT) return -1;
    if (scene == flip_app_scene_active()) {
        scene_sync_active();
        return 0;
    }
    if (!scene_enabled[scene] ||
        memcmp(&scene_params[scene], &current_preset.fx,
               sizeof(current_preset.fx)) != 0)
        preset_dirty = true;
    scene_params[scene] = current_preset.fx;
    scene_enabled[scene] = 1;
    return 0;
}

/* Load one slot from the bank; empty/corrupt/unavailable bank
 * falls back to the factory preset. Returns true if stored. */
static bool load_slot(uint8_t slot)
{
    if (bank_open &&
        flip_bank_read(&bank, slot, serial_buf,
                       sizeof(serial_buf)) == FLIP_PRESET_SERIAL_SIZE &&
        flip_preset_deserialize(&preset_data, serial_buf,
                                sizeof(serial_buf)) == 0) {
        memcpy(current_preset.name, preset_data.name,
               FLIP_PRESET_NAME_LEN);
        current_preset.name[FLIP_PRESET_NAME_LEN - 1] = '\0';
        current_preset.fx = preset_data.fx;
        scenes_from_preset_data();
        return true;
    }
    make_factory_preset(slot);
    scenes_factory(slot);
    return false;
}

static void load_preset_internal(uint8_t slot)
{
    flip_preset_slot = (uint8_t)(slot % FLIP_USER_PRESET_COUNT);
    bool stored = load_slot(flip_preset_slot);
    preset_dirty = false; /* unsaved edits are discarded on load */
    morph_reset_runtime(); /* start at A... */
    morph_scene_arrive(0); /* ...then scene A's target, if any */
    /* Spillover + crossfade: old tails survive a preset that
     * disables delay/reverb; no click on master/model jumps. */
    morph_apply_live(true);
    flip_tlm_counter_add(FLIP_TLM_CTR_PRESET_LOADS, 1);
    flip_tlm_log(FLIP_TLM_INFO, FLIP_TLM_EV_PRESET_LOAD,
                 flip_preset_slot);
    flip_log("flip_app: preset %u %s (%s)\n", flip_preset_slot + 1,
             current_preset.name,
             stored ? "bank" : "factory");
}

int flip_app_save_preset(void)
{
    if (!bank_open) return -1;
    /* Store the whole resident preset: fx is scene A (the base),
     * scenes A-D as snapshots (active one synced from the live
     * parameters first), morph side B as captured/factory. */
    scene_sync_active();
    memset(&preset_data, 0, sizeof(preset_data));
    memcpy(preset_data.name, current_preset.name,
           FLIP_PRESET_NAME_LEN);
    preset_data.fx = scene_params[0];
    preset_data.fx_b = preset_fx_b;
    preset_data.morph = morph_cfg;
    for (int i = 0; i < FLIP_SCENE_COUNT; i++) {
        preset_data.scenes[i] = scene_params[i];
        preset_data.scene_enabled[i] = scene_enabled[i];
    }
    if (flip_preset_serialize(&preset_data, serial_buf,
                              sizeof(serial_buf)) !=
        FLIP_PRESET_SERIAL_SIZE)
        return -1;
    if (flip_bank_write(&bank, flip_preset_slot, serial_buf,
                        sizeof(serial_buf)) != 0)
        return -1; /* dirty stays set; old record still readable */
    preset_dirty = false;
    flip_log("flip_app: preset %u saved\n", flip_preset_slot + 1);
    return 0;
}

/* Public load = manual/explicit (editor SELECT, MIDI PC, boot):
 * leaves setlist mode. Setlist navigation uses the internal
 * load and commits pos/active itself. */
void flip_app_load_preset(uint8_t slot)
{
    setlist.active = false;
    pending_setlist_pos = -1;
    pending_clear_active = false;
    load_preset_internal(slot);
}

bool flip_app_preset_dirty(void) { return preset_dirty; }

flip_bank_t *flip_app_bank(void) { return bank_open ? &bank : NULL; }


/* ---- Reserved-record serialize/parse (slots 125/126/127) ----
 * Shared by load/save and by editor backup/restore, so a backup
 * record is byte-identical to the bank record. Each record is
 * magic | ver=1 | fields | crc32 LE | zeros in the 768 B journal
 * payload; parse validates magic, version, field ranges and CRC. */
static void rec_put32(uint8_t *o, uint32_t v)
{ for (int i = 0; i < 4; i++) o[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t rec_get32(const uint8_t *o)
{
    return (uint32_t)o[0] | ((uint32_t)o[1] << 8) |
           ((uint32_t)o[2] << 16) | ((uint32_t)o[3] << 24);
}
/* Boot/safe-mode record (slot 95): "FLBT" | ver=1 | streak |
 * crc32(first 8). Written only when the streak changes. */
static uint8_t boot_streak_load(void)
{
    if (!bank_open ||
        flip_bank_read(&bank, FLIP_BANK_SLOT_BOOT, serial_buf,
                       sizeof(serial_buf)) !=
            FLIP_PRESET_SERIAL_SIZE ||
        memcmp(serial_buf, "FLBT", 4) != 0 || serial_buf[4] != 1 ||
        flip_crc32(serial_buf, 8) != rec_get32(serial_buf + 8))
        return 0;
    return serial_buf[5] > FLIP_SAFEMODE_FAIL_LIMIT
               ? FLIP_SAFEMODE_FAIL_LIMIT : serial_buf[5];
}
static void boot_streak_save(uint8_t streak)
{
    if (!bank_open) return;
    memset(serial_buf, 0, sizeof(serial_buf));
    memcpy(serial_buf, "FLBT", 4);
    serial_buf[4] = 1;
    serial_buf[5] = streak;
    rec_put32(serial_buf + 8, flip_crc32(serial_buf, 8));
    (void)flip_bank_write(&bank, FLIP_BANK_SLOT_BOOT, serial_buf,
                          sizeof(serial_buf));
}
/* Install-choice record (slot 121): "FLIN" | ver=1 | choice |
 * factory preset set version | crc32(first 8). Absent/corrupt
 * = undecided (first boot / upgrade): pending, never guessed. */
static void install_load(void)
{
    install_choice = FLIP_INSTALL_UNDECIDED;
    install_dialog_dismissed = false;
    if (!bank_open ||
        flip_bank_read(&bank, FLIP_BANK_SLOT_INSTALL, serial_buf,
                       sizeof(serial_buf)) !=
            FLIP_PRESET_SERIAL_SIZE ||
        memcmp(serial_buf, "FLIN", 4) != 0 || serial_buf[4] != 1 ||
        flip_crc32(serial_buf, 8) != rec_get32(serial_buf + 8))
        return;
    if (serial_buf[5] == FLIP_INSTALL_STOCK ||
        serial_buf[5] == FLIP_INSTALL_BACKUP)
        install_choice = serial_buf[5];
}
static int install_save(uint8_t choice)
{
    if (!bank_open) return -1;
    memset(serial_buf, 0, sizeof(serial_buf));
    memcpy(serial_buf, "FLIN", 4);
    serial_buf[4] = 1;
    serial_buf[5] = choice;
    serial_buf[6] = FLIP_FACTORY_PRESET_SET_VERSION;
    rec_put32(serial_buf + 8, flip_crc32(serial_buf, 8));
    return flip_bank_write(&bank, FLIP_BANK_SLOT_INSTALL,
                           serial_buf, sizeof(serial_buf));
}
uint8_t flip_app_install_choice(void) { return install_choice; }
bool flip_app_install_pending(void)
{
    return install_choice == FLIP_INSTALL_UNDECIDED;
}
uint8_t flip_app_stored_preset_count(void)
{
    uint8_t n = 0;
    if (!bank_open) return 0;
    for (uint8_t s = 0; s < FLIP_USER_PRESET_COUNT; s++)
        if (flip_bank_read(&bank, s, serial_buf,
                           sizeof(serial_buf)) ==
                FLIP_PRESET_SERIAL_SIZE &&
            flip_preset_deserialize(&preset_data, serial_buf,
                                    sizeof(serial_buf)) == 0)
            n++;
    return n;
}
int flip_app_install_choose(uint8_t choice)
{
    if (choice != FLIP_INSTALL_STOCK &&
        choice != FLIP_INSTALL_BACKUP)
        return -1;
    if (!bank_open) return -1;
    if (dialog_kind == 4) dialog_close();
    if (choice == FLIP_INSTALL_STOCK) {
        /* Seed all 80 slots with the curated stock set
         * (scenes A-D + morph side B included). Explicit
         * install decision: stored presets are overwritten.
         * A mid-seed bank failure stops and does not record
         * the choice, so the next boot asks again instead of
         * pretending the set landed whole. */
        uint8_t keep_slot = flip_preset_slot;
        for (uint8_t s = 0; s < FLIP_FACTORY_PRESET_COUNT; s++) {
            make_factory_preset(s);
            scenes_factory(s);
            memset(&preset_data, 0, sizeof(preset_data));
            memcpy(preset_data.name, current_preset.name,
                   FLIP_PRESET_NAME_LEN);
            preset_data.fx = scene_params[0];
            preset_data.fx_b = preset_fx_b;
            flip_morph_config_default(&preset_data.morph);
            for (int i = 0; i < FLIP_SCENE_COUNT; i++) {
                preset_data.scenes[i] = scene_params[i];
                preset_data.scene_enabled[i] = scene_enabled[i];
            }
            if (flip_preset_serialize(&preset_data, serial_buf,
                                      sizeof(serial_buf)) !=
                    FLIP_PRESET_SERIAL_SIZE ||
                flip_bank_write(&bank, s, serial_buf,
                                sizeof(serial_buf)) != 0) {
                load_preset_internal(keep_slot);
                return -1;
            }
        }
        if (install_save(choice) != 0) {
            load_preset_internal(keep_slot);
            return -1;
        }
        install_choice = choice;
        load_preset_internal(keep_slot);
        preset_dirty = false;
        flip_log("flip_app: install choice STOCK (set v%u)\n",
                 FLIP_FACTORY_PRESET_SET_VERSION);
        return 0;
    }
    /* BACKUP: record only; slots stay exactly as they are for
     * the editor restore / stock import that follows. */
    if (install_save(choice) != 0) return -1;
    install_choice = choice;
    flip_log("flip_app: install choice BACKUP (slots kept)\n");
    return 0;
}
static void global_eq_serialize(const flip_global_eq_t *eq,
                                uint8_t *buf)
{
    memset(buf, 0, FLIP_PRESET_SERIAL_SIZE);
    memcpy(buf, "FLGE", 4);
    buf[4] = 1;
    buf[5] = eq->enabled ? 1 : 0;
    for (int b = 0; b < FLIP_GEQ_BANDS; b++)
        buf[6 + b] = (uint8_t)eq->gain_x2[b];
    rec_put32(buf + 12, flip_crc32(buf, 12));
}
static bool global_eq_parse(const uint8_t *buf, flip_global_eq_t *eq)
{
    if (memcmp(buf, "FLGE", 4) != 0 || buf[4] != 1) return false;
    for (int b = 0; b < FLIP_GEQ_BANDS; b++) {
        int g = (int8_t)buf[6 + b];
        if (g < -FLIP_GEQ_GAIN_X2_MAX || g > FLIP_GEQ_GAIN_X2_MAX)
            return false;
    }
    if (flip_crc32(buf, 12) != rec_get32(buf + 12)) return false;
    eq->enabled = buf[5] != 0;
    for (int b = 0; b < FLIP_GEQ_BANDS; b++)
        eq->gain_x2[b] = (int8_t)buf[6 + b];
    return true;
}
static void setlist_serialize(uint8_t *buf)
{
    memset(buf, 0, FLIP_PRESET_SERIAL_SIZE);
    memcpy(buf, "FLSL", 4);
    buf[4] = 1;
    buf[5] = setlist.count;
    buf[6] = setlist.pos;
    memcpy(buf + 8, setlist.entries, setlist.count);
    rec_put32(buf + 40, flip_crc32(buf, 40));
}
static bool setlist_parse(const uint8_t *buf, uint8_t *count,
                          uint8_t *pos, uint8_t *entries)
{
    if (memcmp(buf, "FLSL", 4) != 0 || buf[4] != 1) return false;
    uint8_t c = buf[5], p = buf[6];
    if (c < 1 || c > FLIP_SETLIST_MAX || p >= c) return false;
    if (flip_crc32(buf, 40) != rec_get32(buf + 40)) return false;
    for (int i = 0; i < c; i++)
        if (buf[8 + i] >= FLIP_USER_PRESET_COUNT) return false;
    *count = c;
    *pos = p;
    memcpy(entries, buf + 8, c);
    return true;
}
/* Pedalboard record in bank slot 122 (the last spare):
 * "FLPB" | ver=1 | slot_target[16] | fs_slot[4] |
 * crc32(first 25) LE | zeros. Absent/corrupt/invalid ->
 * default board. Not in backup v3 (124 kinds frozen): the
 * layout is re-creatable in seconds on device/editor and
 * adding a kind would renumber nothing but break the v3
 * record count every shipped editor validates. */
static void pedalboard_serialize(uint8_t *buf)
{
    memset(buf, 0, FLIP_PRESET_SERIAL_SIZE);
    memcpy(buf, "FLPB", 4);
    buf[4] = 1;
    memcpy(buf + 5, pedalboard_cfg.slot_target, FLIP_PEDAL_SLOTS);
    memcpy(buf + 21, pedalboard_cfg.fs_slot, FLIP_PEDAL_FS_COUNT);
    rec_put32(buf + 25, flip_crc32(buf, 25));
}
static bool pedalboard_parse(const uint8_t *buf,
                             flip_pedalboard_t *cfg)
{
    if (memcmp(buf, "FLPB", 4) != 0 || buf[4] != 1) return false;
    if (flip_crc32(buf, 25) != rec_get32(buf + 25)) return false;
    memcpy(cfg->slot_target, buf + 5, FLIP_PEDAL_SLOTS);
    memcpy(cfg->fs_slot, buf + 21, FLIP_PEDAL_FS_COUNT);
    return flip_pedalboard_valid(cfg);
}
static void pedalboard_load(void)
{
    flip_pedalboard_default(&pedalboard_cfg);
    flip_pedalboard_t cfg;
    if (bank_open &&
        flip_bank_read(&bank, FLIP_BANK_SLOT_PEDALBOARD, serial_buf,
                       sizeof(serial_buf)) ==
            FLIP_PRESET_SERIAL_SIZE &&
        pedalboard_parse(serial_buf, &cfg))
        pedalboard_cfg = cfg;
    pedal_save_pending = false;
    pedal_fs_next = 0;
}
int flip_app_pedalboard_save(void)
{
    if (!bank_open) return -1;
    pedalboard_serialize(serial_buf);
    if (flip_bank_write(&bank, FLIP_BANK_SLOT_PEDALBOARD,
                        serial_buf, sizeof(serial_buf)) != 0)
        return -1;
    pedal_save_pending = false;
    return 0;
}
static void pedalboard_schedule_save(void)
{
    pedal_save_pending = true;
    pedal_save_deadline_ms = flip_hal_ms() + 2000u;
}
const flip_pedalboard_t *flip_app_pedalboard(void)
{ return &pedalboard_cfg; }
int flip_app_pedalboard_set(const flip_pedalboard_t *cfg,
                            bool save_now)
{
    if (!flip_pedalboard_valid(cfg)) return -1;
    if (memcmp(cfg, &pedalboard_cfg, sizeof(*cfg)) == 0)
        return 0;
    pedalboard_cfg = *cfg;
    if (save_now) (void)flip_app_pedalboard_save();
    else pedalboard_schedule_save();
    return 0;
}
int flip_app_pedalboard_assign_fs(uint8_t sw, uint8_t slot)
{
    if (sw >= FLIP_PEDAL_FS_COUNT || slot >= FLIP_PEDAL_SLOTS)
        return -1;
    if (pedalboard_cfg.fs_slot[sw] == slot) return 0;
    pedalboard_cfg.fs_slot[sw] = slot;
    pedalboard_schedule_save();
    return 0;
}
int flip_app_pedalboard_swap(uint8_t a, uint8_t b)
{
    flip_pedalboard_t cfg = pedalboard_cfg;
    if (!flip_pedalboard_swap(&cfg, a, b)) return -1;
    return flip_app_pedalboard_set(&cfg, false);
}
void flip_app_pedalboard_show(bool show)
{
    ui_mode = show ? UI_PEDALBOARD : UI_CHAIN;
    if (!show) ui_stub.chain_move = false;
}
/* Footswitch record in reserved bank slot 125: "FLFS" | ver |
 * action[4] | expr_cc | expr_pid u16 LE | hold_action[4] |
 * expr_min | expr_max | expr_curve | morph_cc |
 * morph_ramp_ms u16 LE | morph_auto_bars | crc32(first 24) LE
 * | zeros. Ver 1 (pre-block-L: crc32(first 16) at 16, no hold/
 * calibration bytes) and ver 2 (no morph bytes; they were
 * reserved zeros inside the same CRC span) still load,
 * defaulting the new fields; ver 3 written now. Absent/
 * corrupt/invalid -> defaults (A preset-, B preset+, C tuner,
 * D looper, CC11 -> MASTER, no hold actions, calibration
 * 0/127 linear, morph CC24, ramp 1500 ms, auto 1 bar). */
static void footswitch_default(flip_footswitch_t *cfg)
{
    cfg->action[0] = FLIP_FS_PRESET_PREV;
    cfg->action[1] = FLIP_FS_PRESET_NEXT;
    cfg->action[2] = FLIP_FS_TUNER;
    cfg->action[3] = FLIP_FS_LOOPER;
    cfg->expr_cc = FLIP_EXPRESSION_CC_DEFAULT;
    cfg->expr_pid = FLIP_PID_MASTER;
    memset(cfg->hold_action, 0, sizeof(cfg->hold_action));
    cfg->expr_min = 0;
    cfg->expr_max = 127;
    cfg->expr_curve = FLIP_EXPR_CURVE_LINEAR;
    cfg->morph_cc = FLIP_MORPH_CC_DEFAULT;
    cfg->morph_ramp_ms = (uint16_t)FLIP_MORPH_RAMP_MS_DEFAULT;
    cfg->morph_auto_bars = (uint8_t)FLIP_MORPH_AUTO_BARS_DEFAULT;
    memset(cfg->double_action, 0, sizeof(cfg->double_action));
    for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++)
        cfg->switch_cc[i] = (uint8_t)(FLIP_FOOTSWITCH_CC_BASE + i);
    memset(cfg->learn_cc, 0xFF, sizeof(cfg->learn_cc));
    for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++)
        cfg->learn_pid[i] = 0xFFFFu;
}
static bool footswitch_valid(const flip_footswitch_t *cfg)
{
    if (!cfg || cfg->expr_cc > 127) return false;
    /* CC20-23 are the switches themselves; expression there
     * would be unreachable, so reject instead of shadowing. */
    for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++)
        if (cfg->expr_cc == cfg->switch_cc[i]) return false;
    if (!flip_param_meta(cfg->expr_pid) &&
        cfg->expr_pid != FLIP_EXPR_TARGET_MORPH) return false;
    /* Morph CC on a switch number would be unreachable. */
    if (cfg->morph_cc > 127) return false;
    for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++)
        if (cfg->morph_cc == cfg->switch_cc[i]) return false;
    if (cfg->morph_ramp_ms < FLIP_MORPH_RAMP_MS_MIN ||
        cfg->morph_ramp_ms > FLIP_MORPH_RAMP_MS_MAX ||
        cfg->morph_auto_bars < 1 ||
        cfg->morph_auto_bars > FLIP_MORPH_AUTO_BARS_MAX)
        return false;
    for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++) {
        if (cfg->action[i] >= FLIP_FS_ACTION_COUNT ||
            cfg->hold_action[i] >= FLIP_FS_ACTION_COUNT ||
            cfg->double_action[i] >= FLIP_FS_ACTION_COUNT ||
            cfg->switch_cc[i] > 127)
            return false;
        for (int j = i + 1; j < FLIP_FOOTSWITCH_COUNT; j++)
            if (cfg->switch_cc[i] == cfg->switch_cc[j])
                return false;
    }
    for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++) {
        if (cfg->learn_cc[i] == 0xFF) continue;
        if (cfg->learn_cc[i] > 127 ||
            !flip_param_meta(cfg->learn_pid[i]))
            return false;
    }
    /* Calibration span must be usable: at least 8 CC steps. */
    if (cfg->expr_max > 127 || cfg->expr_min > 127 ||
        cfg->expr_max < cfg->expr_min + 8)
        return false;
    if (cfg->expr_curve >= FLIP_EXPR_CURVE_COUNT) return false;
    return true;
}
static void footswitch_serialize(const flip_footswitch_t *cfg,
                                 uint8_t *buf)
{
    memset(buf, 0, FLIP_PRESET_SERIAL_SIZE);
    memcpy(buf, "FLFS", 4);
    buf[4] = 4;
    memcpy(buf + 5, cfg->action, FLIP_FOOTSWITCH_COUNT);
    buf[9] = cfg->expr_cc;
    buf[10] = (uint8_t)cfg->expr_pid;
    buf[11] = (uint8_t)(cfg->expr_pid >> 8);
    memcpy(buf + 12, cfg->hold_action, FLIP_FOOTSWITCH_COUNT);
    buf[16] = cfg->expr_min;
    buf[17] = cfg->expr_max;
    buf[18] = cfg->expr_curve;
    buf[19] = cfg->morph_cc;
    buf[20] = (uint8_t)cfg->morph_ramp_ms;
    buf[21] = (uint8_t)(cfg->morph_ramp_ms >> 8);
    buf[22] = cfg->morph_auto_bars;
    rec_put32(buf + 24, flip_crc32(buf, 24));
    /* v4 appends after the v3 CRC (old firmware reading v4
     * rejects by version and falls back to defaults; v4
     * firmware reads v1..v3 with these defaulted). */
    memcpy(buf + 28, cfg->double_action, FLIP_FOOTSWITCH_COUNT);
    memcpy(buf + 32, cfg->switch_cc, FLIP_FOOTSWITCH_COUNT);
    memcpy(buf + 36, cfg->learn_cc, FLIP_MIDI_LEARN_SLOTS);
    for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++) {
        buf[44 + 2 * i] = (uint8_t)cfg->learn_pid[i];
        buf[45 + 2 * i] = (uint8_t)(cfg->learn_pid[i] >> 8);
    }
    rec_put32(buf + 60, flip_crc32(buf, 60));
}
static bool footswitch_parse(const uint8_t *buf,
                             flip_footswitch_t *cfg)
{
    if (memcmp(buf, "FLFS", 4) != 0) return false;
    footswitch_default(cfg); /* v1 defaults for new fields */
    if (buf[4] == 1) {
        if (flip_crc32(buf, 16) != rec_get32(buf + 16)) return false;
    } else if (buf[4] == 2 || buf[4] == 3 || buf[4] == 4) {
        if (flip_crc32(buf, 24) != rec_get32(buf + 24)) return false;
        memcpy(cfg->hold_action, buf + 12, FLIP_FOOTSWITCH_COUNT);
        cfg->expr_min = buf[16];
        cfg->expr_max = buf[17];
        cfg->expr_curve = buf[18];
        if (buf[4] >= 3) {
            cfg->morph_cc = buf[19];
            cfg->morph_ramp_ms = (uint16_t)(buf[20] | (buf[21] << 8));
            cfg->morph_auto_bars = buf[22];
        }
        if (buf[4] == 4) {
            if (flip_crc32(buf, 60) != rec_get32(buf + 60))
                return false;
            memcpy(cfg->double_action, buf + 28,
                   FLIP_FOOTSWITCH_COUNT);
            memcpy(cfg->switch_cc, buf + 32,
                   FLIP_FOOTSWITCH_COUNT);
            memcpy(cfg->learn_cc, buf + 36,
                   FLIP_MIDI_LEARN_SLOTS);
            for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++)
                cfg->learn_pid[i] = (uint16_t)(
                    buf[44 + 2 * i] | (buf[45 + 2 * i] << 8));
        }
    } else return false;
    memcpy(cfg->action, buf + 5, FLIP_FOOTSWITCH_COUNT);
    cfg->expr_cc = buf[9];
    cfg->expr_pid = (uint16_t)(buf[10] | (buf[11] << 8));
    return footswitch_valid(cfg);
}
static void footswitch_load(void)
{
    footswitch_default(&footswitch_cfg);
    flip_footswitch_t cfg;
    if (bank_open &&
        flip_bank_read(&bank, FLIP_BANK_SLOT_FOOTSWITCH, serial_buf,
                       sizeof(serial_buf)) == FLIP_PRESET_SERIAL_SIZE &&
        footswitch_parse(serial_buf, &cfg))
        footswitch_cfg = cfg;
    expr_assign_pid = footswitch_cfg.expr_pid;
    flip_morph_set_ramp_ms(&morph, footswitch_cfg.morph_ramp_ms);
    flip_morph_set_auto_bars(&morph, footswitch_cfg.morph_auto_bars);
    fs_save_pending = false;
}
int flip_app_footswitch_save(void)
{
    if (!bank_open) return -1;
    footswitch_serialize(&footswitch_cfg, serial_buf);
    if (flip_bank_write(&bank, FLIP_BANK_SLOT_FOOTSWITCH, serial_buf,
                        sizeof(serial_buf)) != 0)
        return -1;
    fs_save_pending = false;
    return 0;
}
const flip_footswitch_t *flip_app_footswitch(void)
{ return &footswitch_cfg; }
int flip_app_footswitch_set(const flip_footswitch_t *cfg,
                            bool save_now)
{
    if (!footswitch_valid(cfg)) return -1;
    footswitch_cfg = *cfg;
    expr_assign_pid = cfg->expr_pid;
    flip_morph_set_ramp_ms(&morph, cfg->morph_ramp_ms);
    flip_morph_set_auto_bars(&morph, cfg->morph_auto_bars);
    if (save_now) (void)flip_app_footswitch_save();
    else {
        fs_save_pending = true;
        fs_save_deadline_ms = flip_hal_ms() + 2000u;
    }
    return 0;
}
const char *flip_app_footswitch_action_name(uint8_t action)
{
    static const char *names[FLIP_FS_ACTION_COUNT] = {
        "NONE", "PRESET -", "PRESET +", "SCENE A", "SCENE B",
        "TUNER", "LOOPER", "BYPASS", "MUTE", "SETLIST -",
        "SETLIST +", "SCENE C", "SCENE D", "TAP TEMPO",
        "MORPH RAMP", "MORPH HOLD", "MORPH AUTO", "MORPH CAP B",
        "LOOP UNDO", "LOOP REDO", "LOOP STOP", "DRUMS",
        "DRUM PAT", "PITCH", "PITCH MODE", "KEYS ARP",
        "KEYS TIMBRE", "AUTO LFO", "AUTO ENV", "FREEZE",
        "MOMENT MOD", "MOMENT DRV", "RELIEVE", "WHAMMY",
        "KEYS MODE", "STOMP A", "STOMP B", "STOMP C",
        "STOMP D", "BOARD"
    };
    return action < FLIP_FS_ACTION_COUNT ? names[action] : "?";
}
bool flip_app_master_muted(void) { return master_mute; }
bool flip_app_bypassed(void) { return bypass_on; }
void flip_app_freeze_set(bool held)
{ flip_fx_freeze_set(&flip_fx, held); }
bool flip_app_freeze_active(void)
{ return flip_fx_freeze_active(&flip_fx); }
void flip_app_momentary_set(uint8_t fx_bit, bool held)
{
    if (held) momentary_bits |= fx_bit;
    else {
        momentary_bits &= (uint8_t)~fx_bit;
        if (!momentary_bits)
            morph_apply_live(false); /* restore preset state */
    }
}
uint8_t flip_app_momentary_bits(void) { return momentary_bits; }
void flip_app_set_relieve(bool relieve)
{ flip_fx_set_relieve(&flip_fx, relieve); }
bool flip_app_relieve(void) { return flip_fx_relieve(&flip_fx); }
bool flip_app_safe_mode(void) { return safemode.safe; }
uint8_t flip_app_boot_fail_streak(void)
{ return safemode.fail_streak; }
void flip_app_safemode_clear(void)
{
    flip_safemode_clear(&safemode);
    boot_streak_save(0);
}
uint32_t flip_app_cpu_load_permille(void)
{ return cpu_load_permille; }
uint32_t flip_app_cpu_peak_permille(void)
{ return cpu_peak_permille; }
void flip_app_cpu_note_block(uint32_t elapsed_us, uint32_t nframes)
{
    if (!nframes) return;
    /* Block period at FLIP_SAMPLE_RATE (44118 Hz). */
    uint32_t period_us = (nframes * 1000000u) / 44118u;
    if (!period_us) return;
    uint32_t load = (elapsed_us * 1000u) / period_us;
    if (load > 2000u) load = 2000u; /* overrun reads >100% */
    cpu_load_permille = cpu_load_permille
        ? (cpu_load_permille * 7u + load) / 8u : load;
    if (load > cpu_peak_permille) cpu_peak_permille = load;
    else if (cpu_peak_permille > cpu_load_permille)
        cpu_peak_permille--; /* slow decay toward the EMA */
}
void flip_app_set_usb_capture_mode(uint8_t mode)
{ flip_usb_audio_set_capture_mode(mode); }
uint8_t flip_app_usb_capture_mode(void)
{ return flip_usb_audio_capture_mode(); }

/* User cab IR record in spare bank slot 123: the chunked editor
 * upload (IR_CHUNK) stages taps in RAM; IR_COMMIT validates,
 * then appends ONE journal record, so power loss during the
 * commit leaves the old or the new IR, never a torn mix (the
 * journal commit byte + record CRC32 are the atomicity, exactly
 * like a preset save). Layout in the 768 B payload:
 * "FLIR" | ver=1 | rsvd | len u16 LE (0 = cleared, 1..256) |
 * rsvd[8] | taps int16 LE x256 (zero past len) |
 * crc32(first 528) LE | zeros. Legacy 128-tap records
 * (crc32(first 272) at 272) still parse. The staged taps are
 * stored; flip_fx_load_ir re-applies its gain staging on every
 * load, so a reboot reproduces the committed sound exactly.
 * Absent/corrupt/newer record -> no IR (cab falls back). */
#define FLIP_IR_RECORD_CRC_OFF (16u + 2u * FLIP_IR_MAX_TAPS)
static void ir_serialize(const int16_t *taps, uint16_t len,
                         uint8_t *buf)
{
    memset(buf, 0, FLIP_PRESET_SERIAL_SIZE);
    memcpy(buf, "FLIR", 4);
    buf[4] = 1;
    buf[6] = (uint8_t)len;
    buf[7] = (uint8_t)(len >> 8);
    for (uint16_t i = 0; i < len; i++) {
        buf[16 + 2u * i] = (uint8_t)(uint16_t)taps[i];
        buf[17 + 2u * i] = (uint8_t)((uint16_t)taps[i] >> 8);
    }
    rec_put32(buf + FLIP_IR_RECORD_CRC_OFF,
              flip_crc32(buf, FLIP_IR_RECORD_CRC_OFF));
}
static bool ir_parse(const uint8_t *buf, int16_t *taps,
                     uint16_t *len_out)
{
    if (memcmp(buf, "FLIR", 4) != 0 || buf[4] != 1) return false;
    uint16_t len = (uint16_t)(buf[6] | (buf[7] << 8));
    if (len > FLIP_IR_MAX_TAPS) return false;
    if (flip_crc32(buf, FLIP_IR_RECORD_CRC_OFF) !=
            rec_get32(buf + FLIP_IR_RECORD_CRC_OFF) &&
        !(len <= 128 &&
          flip_crc32(buf, 272) == rec_get32(buf + 272)))
        return false; /* new 256-tap CRC, or legacy 128-tap */
    if (len > 0) { /* a silent IR is corrupt, never loadable */
        bool audible = false;
        for (uint16_t i = 0; i < len; i++)
            if (buf[16 + 2u * i] || buf[17 + 2u * i]) audible = true;
        if (!audible) return false;
    }
    if (taps)
        for (uint16_t i = 0; i < len; i++)
            taps[i] = (int16_t)(buf[16 + 2u * i] |
                                (buf[17 + 2u * i] << 8));
    if (len_out) *len_out = len;
    return true;
}
/* Load the persisted IR into the chain (boot / restore commit).
 * A cleared (len 0) or absent/corrupt record leaves no IR. */
static void ir_load(void)
{
    uint16_t len = 0;
    if (bank_open &&
        flip_bank_read(&bank, FLIP_BANK_SLOT_IR, serial_buf,
                       sizeof(serial_buf)) == FLIP_PRESET_SERIAL_SIZE &&
        ir_parse(serial_buf, ir_stage, &len) && len > 0)
        (void)flip_fx_load_ir(&flip_fx, ir_stage, len);
    else
        flip_fx_clear_ir(&flip_fx);
    ir_stage_len = 0;
}
/* Persist taps (len 0 = cleared tombstone). 0 ok, -1 bank
 * closed/write failed (old record still readable). */
static int ir_save(const int16_t *taps, uint16_t len)
{
    if (!bank_open) return -1;
    ir_serialize(taps, len, serial_buf);
    return flip_bank_write(&bank, FLIP_BANK_SLOT_IR, serial_buf,
                           sizeof(serial_buf)) == 0 ? 0 : -1;
}
uint16_t flip_app_ir_len(void) { return flip_fx_ir_len(&flip_fx); }
/* NAM capture library: up to FLIP_NAM_LIB_COUNT (6) A2-Lite
 * captures stored in the journal, ONE active in RAM (weights
 * 3,742 B in POOL + 37.2 KiB history overlaying the looper
 * arena; 15 resident captures would need ~57 KiB of weights
 * alone against ~16-19 KiB POOL headroom, and 15 stored
 * captures would need 90 journal slots single-copy / 180 A/B
 * against the 39 slots not owned by presets/globals -- see
 * docs/nam-a2lite.md for the full storage/RAM/CPU proof).
 * Each capture is the 3,878 B FNM1 binary in six 768 B records
 * (bases 80, 86, 96, 102, 108, 114; meta/active in slot 120;
 * 121..122 stay spare). Record: "FLNM" | ver=1 | chunk u8 |
 * chunks u8 | capture idx u8 | total u16 LE | generation u32
 * LE | binary_crc32 u32 LE | data_len u16 LE | rsvd[10] |
 * data[736]. A save writes chunks 1..5 first and chunk 0 (the
 * header that makes the set visible) last with generation+1.
 * Trade-off vs the old single-model A/B sets (slots 80..91,
 * which become captures 0 and 1 unchanged): replacing a
 * capture is in-place, so power loss mid-replace loses THAT
 * capture (detected by generation/CRC mismatch on load, never
 * silently played); the other captures and the RAM-resident
 * model are untouched. Backup v3 carries meta + every part
 * record (kinds 87..123); v1/v2 backups do not. */
#define FLIP_NAM_CHUNKS 6u
#define FLIP_NAM_CHUNK_DATA 736u
static const uint8_t nam_lib_base[FLIP_NAM_LIB_COUNT] = {
    80u, 86u, 96u, 102u, 108u, 114u
};
static flip_nam_lib_entry_t nam_lib[FLIP_NAM_LIB_COUNT];
static uint32_t nam_lib_gen[FLIP_NAM_LIB_COUNT];
static uint8_t nam_lib_active = 0xFFu; /* 0xFF = none */
static bool nam_lib_meta_present = false;
static bool nam_legacy_cleared = false;
static bool nam_header_parse(const uint8_t *buf, uint8_t chunk,
                             uint16_t *total, uint32_t *gen,
                             uint32_t *crc)
{
    if (memcmp(buf, "FLNM", 4) != 0 || buf[4] != 1 ||
        buf[5] != chunk || buf[6] != FLIP_NAM_CHUNKS)
        return false;
    *total = (uint16_t)(buf[8] | (buf[9] << 8));
    *gen = rec_get32(buf + 10);
    *crc = rec_get32(buf + 14);
    return *total == 0 || *total == FLIP_NAM_BINARY_SIZE;
}
/* Full part-record validation for backup/restore: the header
 * must name exactly this capture/chunk, total is the FNM1
 * size (or 0 for a chunk-0 tombstone), data_len matches the
 * chunk's slice, and chunk 0 carries an FNM1 header. The
 * whole-binary CRC can only be checked once all six parts
 * are in the bank; that happens on the post-commit reload,
 * which keeps the previous RAM model on mismatch. */
static bool nam_part_parse(const uint8_t *buf, uint8_t capture,
                           uint8_t chunk)
{
    uint16_t total; uint32_t gen, crc;
    if (capture >= FLIP_NAM_LIB_COUNT || chunk >= FLIP_NAM_CHUNKS ||
        !nam_header_parse(buf, chunk, &total, &gen, &crc) ||
        buf[7] != capture || gen == 0)
        return false;
    uint16_t data_len = (uint16_t)(buf[18] | (buf[19] << 8));
    if (total == 0) /* tombstone: chunk 0 only, no payload */
        return chunk == 0 && data_len == 0 && crc == 0;
    uint32_t off = (uint32_t)chunk * FLIP_NAM_CHUNK_DATA;
    uint32_t take = FLIP_NAM_BINARY_SIZE - off > FLIP_NAM_CHUNK_DATA
                        ? FLIP_NAM_CHUNK_DATA
                        : FLIP_NAM_BINARY_SIZE - off;
    if (data_len != take) return false;
    if (chunk == 0 &&
        (memcmp(buf + 32, "FNM1", 4) != 0 || buf[32 + 4] != 1u))
        return false;
    return true;
}
/* Meta record (slot 120): "FLNL" | ver=1 | active u8
 * (< FLIP_NAM_LIB_COUNT or 0xFF none) | rsvd[2] |
 * crc32(first 8) LE | zeros. */
static bool nam_meta_parse(const uint8_t *buf, uint8_t *active)
{
    if (memcmp(buf, "FLNL", 4) != 0 || buf[4] != 1 ||
        (buf[5] >= FLIP_NAM_LIB_COUNT && buf[5] != 0xFFu) ||
        rec_get32(buf + 8) != flip_nam_crc32(buf, 8u))
        return false;
    if (active) *active = buf[5];
    return true;
}
static void nam_lib_fill_entry(flip_nam_lib_entry_t *e,
                               const uint8_t *fnm)
{
    /* fnm = FNM1 header (first chunk's data). */
    e->present = true;
    e->synthetic = (fnm[5] & 1u) != 0;
    e->sample_rate = rec_get32(fnm + 6);
    e->input_gain_pct = (uint16_t)(fnm[12] | (fnm[13] << 8));
    e->output_gain_pct = (uint16_t)(fnm[14] | (fnm[15] << 8));
    memset(e->name, 0, sizeof(e->name));
    for (int i = 0; i < FLIP_NAM_NAME_LEN && fnm[16 + i]; i++) {
        uint8_t c = fnm[16 + i];
        e->name[i] = (c >= 32u && c < 127u) ? (char)c : '?';
    }
    if (!e->name[0]) memcpy(e->name, "NAM MODEL", 10);
}
/* Rescan chunk-0 headers + meta. Presence here means "header
 * claims a capture"; full CRC validation happens on select,
 * so a torn replace lists as present but fails to load and is
 * then marked absent. Legacy rule (no meta record yet, i.e.
 * bank written by the single-model A/B build): captures 0/1
 * are the old A/B sets, the newest generation is active, and
 * a newest tombstone means the user cleared the model -- the
 * older set must NOT resurrect as capture 1. */
static void nam_lib_scan(void)
{
    memset(nam_lib, 0, sizeof(nam_lib));
    memset(nam_lib_gen, 0, sizeof(nam_lib_gen));
    nam_lib_active = 0xFFu;
    nam_lib_meta_present = false;
    nam_legacy_cleared = false;
    if (!bank_open) return;
    bool header_ok[FLIP_NAM_LIB_COUNT] = { false };
    bool tombstone[FLIP_NAM_LIB_COUNT] = { false };
    for (uint8_t idx = 0; idx < FLIP_NAM_LIB_COUNT; idx++) {
        uint16_t total; uint32_t gen, crc;
        if (flip_bank_read(&bank, nam_lib_base[idx], serial_buf,
                           sizeof(serial_buf)) !=
                FLIP_PRESET_SERIAL_SIZE ||
            !nam_header_parse(serial_buf, 0, &total, &gen, &crc))
            continue;
        header_ok[idx] = true;
        nam_lib_gen[idx] = gen;
        if (total == 0) { tombstone[idx] = true; continue; }
        if (memcmp(serial_buf + 32, "FNM1", 4) != 0 ||
            serial_buf[32 + 4] != 1u)
            continue; /* header without a model: not present */
        nam_lib_fill_entry(&nam_lib[idx], serial_buf + 32);
    }
    uint8_t act = 0xFFu;
    if (flip_bank_read(&bank, FLIP_BANK_SLOT_NAM_META, serial_buf,
                       sizeof(serial_buf)) ==
            FLIP_PRESET_SERIAL_SIZE &&
        nam_meta_parse(serial_buf, &act)) {
        nam_lib_meta_present = true;
        if (act < FLIP_NAM_LIB_COUNT && nam_lib[act].present)
            nam_lib_active = act;
        return;
    }
    /* Legacy A/B interpretation for captures 0/1. */
    int newest = -1;
    for (int idx = 0; idx < 2; idx++)
        if (header_ok[idx] &&
            (newest < 0 ||
             nam_lib_gen[idx] > nam_lib_gen[newest]))
            newest = idx;
    if (newest >= 0 && tombstone[newest]) {
        nam_legacy_cleared = true;
        nam_lib[0].present = nam_lib[1].present = false;
        return;
    }
    if (newest >= 0 && nam_lib[newest].present) {
        nam_lib_active = (uint8_t)newest;
        return;
    }
    for (uint8_t idx = 0; idx < FLIP_NAM_LIB_COUNT; idx++)
        if (nam_lib[idx].present) { nam_lib_active = idx; break; }
}
static int nam_lib_meta_write(uint8_t active)
{
    if (!bank_open) return -1;
    memset(serial_buf, 0, sizeof(serial_buf));
    memcpy(serial_buf, "FLNL", 4);
    serial_buf[4] = 1;
    serial_buf[5] = active;
    rec_put32(serial_buf + 8, flip_nam_crc32(serial_buf, 8u));
    if (flip_bank_write(&bank, FLIP_BANK_SLOT_NAM_META, serial_buf,
                        sizeof(serial_buf)) != 0)
        return -1;
    nam_lib_meta_present = true;
    nam_lib_active = active;
    return 0;
}
static int nam_lib_tombstone(uint8_t idx)
{
    memset(serial_buf, 0, sizeof(serial_buf));
    memcpy(serial_buf, "FLNM", 4);
    serial_buf[4] = 1;
    serial_buf[6] = FLIP_NAM_CHUNKS;
    serial_buf[7] = idx;
    rec_put32(serial_buf + 10, nam_lib_gen[idx] + 1u);
    if (flip_bank_write(&bank, nam_lib_base[idx], serial_buf,
                        sizeof(serial_buf)) != 0)
        return -1;
    nam_lib_gen[idx]++;
    nam_lib[idx].present = false;
    return 0;
}
/* First library write on a legacy bank: pin the legacy
 * interpretation into the meta record (and, if the model was
 * cleared, tombstone both old sets) BEFORE any new capture
 * can make the older A/B set visible again. 0 ok / already
 * migrated, -1 flash error (caller must not proceed). */
static int nam_lib_migrate(void)
{
    if (!bank_open || nam_lib_meta_present) return 0;
    if (nam_legacy_cleared) {
        if (nam_lib_tombstone(0) != 0 ||
            nam_lib_tombstone(1) != 0)
            return -1;
        nam_legacy_cleared = false;
    }
    return nam_lib_meta_write(nam_lib_active);
}
static int nam_save_binary_at(uint8_t idx, const uint8_t *bin,
                              uint32_t len)
{
    if (!bank_open || idx >= FLIP_NAM_LIB_COUNT ||
        len != FLIP_NAM_BINARY_SIZE)
        return -1;
    nam_lib_scan();
    if (nam_lib_migrate() != 0) return -1;
    uint32_t gen = nam_lib_gen[idx] + 1u;
    uint32_t crc = flip_nam_crc32(bin, len);
    for (uint32_t n = 0; n < FLIP_NAM_CHUNKS; n++) {
        uint32_t chunk = (n + 1u) % FLIP_NAM_CHUNKS; /* 0 last */
        uint32_t off = chunk * FLIP_NAM_CHUNK_DATA;
        uint32_t take = len - off > FLIP_NAM_CHUNK_DATA
                            ? FLIP_NAM_CHUNK_DATA : len - off;
        memset(serial_buf, 0, sizeof(serial_buf));
        memcpy(serial_buf, "FLNM", 4);
        serial_buf[4] = 1;
        serial_buf[5] = (uint8_t)chunk;
        serial_buf[6] = FLIP_NAM_CHUNKS;
        serial_buf[7] = idx;
        serial_buf[8] = (uint8_t)len;
        serial_buf[9] = (uint8_t)(len >> 8);
        rec_put32(serial_buf + 10, gen);
        rec_put32(serial_buf + 14, crc);
        serial_buf[18] = (uint8_t)take;
        serial_buf[19] = (uint8_t)(take >> 8);
        memcpy(serial_buf + 32, bin + off, take);
        if (flip_bank_write(&bank,
                            (uint8_t)(nam_lib_base[idx] + chunk),
                            serial_buf, sizeof(serial_buf)) != 0)
            return -1; /* this capture torn; others intact */
    }
    nam_lib_gen[idx] = gen;
    nam_lib_fill_entry(&nam_lib[idx], bin);
    return 0;
}
/* Load capture idx from flash into RAM (full generation/CRC/
 * FNM1 validation). Assumes nam_lib_scan() just ran. Staging
 * switches dedicated/in-chain off and claims the arena; on
 * failure the previous RAM weights are still resident and
 * the caller may re-enable the previous mode (history is
 * re-zeroed by the re-enable: a short warmup blip, not a
 * torn model). Dedicated/in-chain stay OFF on success. */
static int nam_lib_load_capture(uint8_t idx)
{
    uint16_t total; uint32_t gen, crc;
    if (flip_bank_read(&bank, nam_lib_base[idx], serial_buf,
                       sizeof(serial_buf)) !=
            FLIP_PRESET_SERIAL_SIZE ||
        !nam_header_parse(serial_buf, 0, &total, &gen, &crc) ||
        total != FLIP_NAM_BINARY_SIZE)
        return -1;
    flip_nam_stage_begin();
    bool ok = true;
    for (uint32_t chunk = 0; chunk < FLIP_NAM_CHUNKS && ok;
         chunk++) {
        uint16_t t2; uint32_t g2, c2;
        if (flip_bank_read(&bank,
                           (uint8_t)(nam_lib_base[idx] + chunk),
                           serial_buf, sizeof(serial_buf)) !=
                FLIP_PRESET_SERIAL_SIZE ||
            !nam_header_parse(serial_buf, (uint8_t)chunk,
                              &t2, &g2, &c2) ||
            t2 != total || g2 != gen || c2 != crc) {
            ok = false;
            break;
        }
        uint32_t off = chunk * FLIP_NAM_CHUNK_DATA;
        uint32_t take = total - off > FLIP_NAM_CHUNK_DATA
                            ? FLIP_NAM_CHUNK_DATA
                            : total - off;
        if (flip_nam_stage_write(off, serial_buf + 32,
                                 take) != 0)
            ok = false;
    }
    uint32_t staged = 0;
    const uint8_t *bin = flip_nam_stage_data(&staged);
    if (ok && staged == total && bin &&
        flip_nam_crc32(bin, total) == crc &&
        flip_nam_load_binary(bin, total) == 0) {
        flip_nam_set_persisted(true);
        flip_nam_stage_end();
        return 0;
    }
    flip_nam_stage_end();
    nam_lib[idx].present = false; /* torn/corrupt: stop listing */
    return -1;
}
static uint8_t nam_lib_present_count(void)
{
    uint8_t n = 0;
    for (uint8_t idx = 0; idx < FLIP_NAM_LIB_COUNT; idx++)
        if (nam_lib[idx].present) n++;
    return n;
}
void flip_app_nam_lib_refresh(void) { nam_lib_scan(); }
uint8_t flip_app_nam_lib_active(void) { return nam_lib_active; }
const flip_nam_lib_entry_t *flip_app_nam_lib_entry(uint8_t idx)
{
    return idx < FLIP_NAM_LIB_COUNT ? &nam_lib[idx] : NULL;
}
/* Switch the active capture. The sounding mode (dedicated or
 * in-chain lite) is restored after the load with a zeroed
 * history (receptive-field warmup ~6,347 samples); with NAM
 * off the capture just becomes resident/ready. Switching is
 * a main-loop operation (flash reads + CRC + transpose), so
 * it is a preset-change gap, not a seamless morph. */
int flip_app_nam_lib_select(uint8_t idx)
{
    if (!bank_open || idx >= FLIP_NAM_LIB_COUNT) return -1;
    nam_lib_scan();
    if (!nam_lib[idx].present) return -1;
    if (nam_lib_migrate() != 0) return -1;
    bool was_dedicated = flip_nam_dedicated();
    bool was_inchain = flip_nam_inchain();
    if (nam_lib_load_capture(idx) != 0) {
        if (was_dedicated) (void)flip_nam_set_dedicated(true);
        else if (was_inchain) (void)flip_nam_set_inchain(true);
        return -1;
    }
    (void)nam_lib_meta_write(idx); /* best effort: RAM switched */
    if (was_dedicated) (void)flip_nam_set_dedicated(true);
    else if (was_inchain) (void)flip_nam_set_inchain(true);
    return 0;
}
int flip_app_nam_lib_next(void)
{
    nam_lib_scan();
    for (uint8_t step = 1; step <= FLIP_NAM_LIB_COUNT; step++) {
        uint8_t idx = (uint8_t)((nam_lib_active == 0xFFu
                                     ? step - 1u
                                     : nam_lib_active + step) %
                                FLIP_NAM_LIB_COUNT);
        if (nam_lib[idx].present)
            return flip_app_nam_lib_select(idx);
    }
    return -1;
}
int flip_app_nam_lib_clear(uint8_t idx)
{
    if (!bank_open || idx >= FLIP_NAM_LIB_COUNT) return -1;
    nam_lib_scan();
    if (nam_lib_migrate() != 0) return -1;
    bool was_active = nam_lib_active == idx;
    if (nam_lib_tombstone(idx) != 0) return -1;
    if (was_active) {
        flip_nam_clear();
        (void)nam_lib_meta_write(0xFFu);
    }
    return 0;
}
/* Boot load: active capture first, then any present capture
 * (a torn active falls back instead of booting modelless);
 * dedicated stays OFF. No flash writes at boot: a legacy
 * bank is interpreted in RAM only, and migration (meta
 * record, legacy tombstones) happens before the first
 * library write (save/select/clear). */
static void nam_load(void)
{
    if (!bank_open) return;
    nam_lib_scan();
    uint8_t order[FLIP_NAM_LIB_COUNT + 1];
    uint8_t n = 0;
    if (nam_lib_active < FLIP_NAM_LIB_COUNT)
        order[n++] = nam_lib_active;
    for (uint8_t idx = 0; idx < FLIP_NAM_LIB_COUNT; idx++)
        if (idx != nam_lib_active && nam_lib[idx].present)
            order[n++] = idx;
    for (uint8_t i = 0; i < n; i++) {
        if (!nam_lib[order[i]].present) continue;
        if (nam_lib_load_capture(order[i]) == 0) {
            if (order[i] != nam_lib_active &&
                nam_lib_meta_present)
                (void)nam_lib_meta_write(order[i]);
            else
                nam_lib_active = order[i];
            return;
        }
    }
}
const flip_nam_status_t *flip_app_nam_status(void)
{
    return flip_nam_status();
}
int flip_app_nam_set_dedicated(bool on)
{
    return flip_nam_set_dedicated(on);
}


/* Global EQ record in reserved bank slot 126: own magic/version/
 * CRC inside the fixed 768 B journal payload, so the preset
 * schema (v3 compact layout) is untouched -- no migration.
 * Layout: "FLGE" | ver=1 | enabled | gain_x2[5] int8 | rsvd |
 * crc32(first 12) LE | zeros. Absent/corrupt/newer -> flat ON. */
static void global_eq_load(void)
{
    flip_global_eq_t eq = { .enabled = true };
    flip_global_eq_t parsed;
    if (bank_open &&
        flip_bank_read(&bank, FLIP_BANK_SLOT_GLOBAL_EQ, serial_buf,
                       sizeof(serial_buf)) == FLIP_PRESET_SERIAL_SIZE &&
        global_eq_parse(serial_buf, &parsed))
        eq = parsed;
    flip_fx_set_global_eq(&flip_fx, &eq);
    geq_save_pending = false;
}
int flip_app_global_eq_save(void)
{
    if (!bank_open) return -1;
    global_eq_serialize(flip_fx_global_eq(&flip_fx), serial_buf);
    if (flip_bank_write(&bank, FLIP_BANK_SLOT_GLOBAL_EQ, serial_buf,
                        sizeof(serial_buf)) != 0)
        return -1;
    geq_save_pending = false;
    return 0;
}
const flip_global_eq_t *flip_app_global_eq(void)
{
    return flip_fx_global_eq(&flip_fx);
}
void flip_app_set_global_eq(const flip_global_eq_t *eq, bool save_now)
{
    if (!eq) return;
    flip_fx_set_global_eq(&flip_fx, eq);
    if (save_now) (void)flip_app_global_eq_save();
    else {
        /* UI edits: one journal append 2 s after the last edit,
         * not one per encoder detent (flash wear + GC churn). */
        geq_save_pending = true;
        geq_save_deadline_ms = flip_hal_ms() + 2000u;
    }
}
static void global_eq_edit(int32_t delta)
{
    flip_global_eq_t eq = *flip_app_global_eq();
    int g = eq.gain_x2[ui_stub.eq_sel % FLIP_GEQ_BANDS] +
            (int)clamp_delta(delta);
    if (g > FLIP_GEQ_GAIN_X2_MAX) g = FLIP_GEQ_GAIN_X2_MAX;
    if (g < -FLIP_GEQ_GAIN_X2_MAX) g = -FLIP_GEQ_GAIN_X2_MAX;
    eq.gain_x2[ui_stub.eq_sel % FLIP_GEQ_BANDS] = (int8_t)g;
    flip_app_set_global_eq(&eq, false);
}

/* Setlist record in reserved bank slot 127: "FLSL" | ver=1 |
 * count | pos | rsvd | entries[32] | crc32(first 40) LE | zeros
 * in the 768 B journal payload. Absent/corrupt/invalid ->
 * default live arc (see setlist_default). Active is runtime only (boot inactive). */
static void setlist_default(void)
{
    memset(&setlist, 0, sizeof(setlist));
    /* Example live setlist (church/show arc): clean opening,
     * dotted worship, praise drive, ambient pad, celebration,
     * glory lead, arena rock, finale. User-editable. */
    static const uint8_t live_arc[8] = { 0, 4, 1, 11, 2, 3, 20, 79 };
    setlist.count = 8;
    memcpy(setlist.entries, live_arc, sizeof(live_arc));
}
static void setlist_load(void)
{
    setlist_default();
    uint8_t count, pos, entries[FLIP_SETLIST_MAX];
    if (bank_open &&
        flip_bank_read(&bank, FLIP_BANK_SLOT_SETLIST, serial_buf,
                       sizeof(serial_buf)) == FLIP_PRESET_SERIAL_SIZE &&
        setlist_parse(serial_buf, &count, &pos, entries)) {
        setlist.count = count;
        setlist.pos = pos;
        memcpy(setlist.entries, entries, count);
    }
    setlist.active = false;
    setlist_save_pending = false;
    pending_setlist_pos = -1;
    pending_clear_active = false;
}
int flip_app_setlist_save(void)
{
    if (!bank_open) return -1;
    setlist_serialize(serial_buf);
    if (flip_bank_write(&bank, FLIP_BANK_SLOT_SETLIST, serial_buf,
                        sizeof(serial_buf)) != 0)
        return -1;
    setlist_save_pending = false;
    return 0;
}
const flip_setlist_t *flip_app_setlist(void) { return &setlist; }
static void setlist_schedule_save(void)
{
    setlist_save_pending = true;
    setlist_save_deadline_ms = flip_hal_ms() + 2000u;
}
int flip_app_setlist_set(const uint8_t *entries, uint8_t count,
                         bool save_now)
{
    if (!entries || count < 1 || count > FLIP_SETLIST_MAX) return -1;
    for (int i = 0; i < count; i++)
        if (entries[i] >= FLIP_USER_PRESET_COUNT) return -1;
    memcpy(setlist.entries, entries, count);
    setlist.count = count;
    if (setlist.pos >= count) setlist.pos = (uint8_t)(count - 1);
    if (save_now) (void)flip_app_setlist_save();
    else setlist_schedule_save();
    return 0;
}
void flip_app_setlist_step(int dir)
{
    int pos = (int)setlist.pos + (dir < 0 ? -1 : 1);
    pos %= setlist.count;
    if (pos < 0) pos += setlist.count;
    setlist.pos = (uint8_t)pos;
    setlist.active = true;
    load_preset_internal(setlist.entries[pos]);
}

/* Looper config + last-loop metadata record in spare bank
 * slot 92: "FLLP" | ver=1 | mode | quant | speed | reverse |
 * sig | bpm u16 LE | stored_samples u32 LE | bars_x100 u16 LE
 * | audio_crc32 u32 LE | crc32(first 24) LE | zeros.
 * Config (mode/quant/speed/reverse/tempo) restores at boot;
 * the metadata describes the last loop (length/bars/CRC) so
 * the editor can match an exported .flloop file against the
 * pedal. The audio itself is NOT in flash: a full loop is up
 * to 132,354 B and the journal's spare slots (93..122, 736 B
 * usable each) hold ~21 KiB total, while one save would also
 * append 180 records and force GC copies of the whole live
 * set -- wear and space both say no (docs/looper.md). Audio
 * persists through the editor file (LOOP_CHUNK) instead.
 * Saves debounce 2 s and coalesce, like global EQ/setlist;
 * editor SET saves at once. */
static bool looper_save_pending = false;
static uint32_t looper_save_deadline_ms = 0;
static uint32_t looper_saved_sig = 0; /* metadata change poll */
static void looper_schedule_save(void)
{
    looper_save_pending = true;
    looper_save_deadline_ms = flip_hal_ms() + 2000u;
}
static uint32_t looper_metadata_sig(void)
{
    flip_looper_status_t st;
    flip_looper_status(&st);
    /* Tempo deliberately excluded: MIDI-clock BPM jitter must
     * not schedule flash writes; tempo edits save explicitly. */
    return st.stored_samples * 2654435761u ^
           ((uint32_t)st.mode << 24) ^ ((uint32_t)st.quant << 16) ^
           ((uint32_t)st.speed_pct << 8) ^ (st.reverse ? 1u : 0u) ^
           (st.undo_available ? 0x100u : 0u) ^
           (st.redo_available ? 0x200u : 0u);
}
/* Serialize the live looper config/metadata (also the
 * backup-v3 record when slot 92 was never saved). */
static void looper_serialize(uint8_t *buf)
{
    flip_looper_status_t st;
    flip_looper_status(&st);
    memset(buf, 0, FLIP_PRESET_SERIAL_SIZE);
    memcpy(buf, "FLLP", 4);
    buf[4] = 1;
    buf[5] = (uint8_t)st.mode;
    buf[6] = (uint8_t)st.quant;
    buf[7] = st.speed_pct;
    buf[8] = st.reverse ? 1 : 0;
    buf[9] = ui_stub.metro_sig;
    buf[10] = (uint8_t)ui_stub.metro_bpm;
    buf[11] = (uint8_t)(ui_stub.metro_bpm >> 8);
    rec_put32(buf + 12, st.stored_samples);
    buf[16] = (uint8_t)st.bars_x100;
    buf[17] = (uint8_t)(st.bars_x100 >> 8);
    rec_put32(buf + 20, flip_looper_audio_crc32());
    rec_put32(buf + 24, flip_crc32(buf, 24));
}
static bool looper_parse(const uint8_t *buf)
{
    uint16_t bpm = (uint16_t)(buf[10] | (buf[11] << 8));
    return memcmp(buf, "FLLP", 4) == 0 && buf[4] == 1 &&
           flip_crc32(buf, 24) == rec_get32(buf + 24) &&
           buf[5] < FLIP_LOOP_MODE_COUNT &&
           buf[6] < FLIP_LOOP_QUANT_COUNT &&
           buf[7] >= 50 && buf[7] <= 150 && buf[8] <= 1 &&
           buf[9] >= 1 && buf[9] <= 12 &&
           bpm >= 40 && bpm <= 240 &&
           rec_get32(buf + 12) <= FLIP_LOOP_MAX_SAMPLES;
}
int flip_app_looper_save(void)
{
    if (!bank_open) return -1;
    looper_serialize(serial_buf);
    if (flip_bank_write(&bank, FLIP_BANK_SLOT_LOOPER, serial_buf,
                        sizeof(serial_buf)) != 0)
        return -1;
    looper_save_pending = false;
    looper_saved_sig = looper_metadata_sig();
    return 0;
}
static void looper_load(void)
{
    looper_save_pending = false;
    if (bank_open &&
        flip_bank_read(&bank, FLIP_BANK_SLOT_LOOPER, serial_buf,
                       sizeof(serial_buf)) ==
            FLIP_PRESET_SERIAL_SIZE &&
        looper_parse(serial_buf)) {
        uint16_t bpm = (uint16_t)(serial_buf[10] |
                                  (serial_buf[11] << 8));
        (void)flip_looper_set_mode(
            (flip_looper_mode_t)serial_buf[5]);
        flip_looper_set_quant(
            (flip_looper_quant_t)serial_buf[6]);
        flip_looper_set_speed(serial_buf[7]);
        flip_looper_set_reverse(serial_buf[8] != 0);
        flip_looper_set_tempo(bpm, serial_buf[9]);
        ui_stub.metro_bpm = bpm;
        ui_stub.metro_sig = serial_buf[9];
    }
    ui_stub.looper_speed = flip_looper_speed();
    ui_stub.looper_reverse = flip_looper_reverse();
    ui_stub.looper_mode = (uint8_t)flip_looper_mode();
    ui_stub.looper_quant = (uint8_t)flip_looper_quant();
    looper_saved_sig = looper_metadata_sig();
}
/* Transport wrappers: every app path (panel, footswitch,
 * editor) goes through these so metadata saves stay scheduled
 * and the UI mirrors stay in sync. */
static void looper_sync_ui(void)
{
    ui_stub.looper_state = (uint8_t)flip_looper_state();
    ui_stub.looper_speed = flip_looper_speed();
    ui_stub.looper_reverse = flip_looper_reverse();
    ui_stub.looper_mode = (uint8_t)flip_looper_mode();
    ui_stub.looper_quant = (uint8_t)flip_looper_quant();
}
static void looper_transport_ui(void)
{
    flip_looper_transport();
    looper_sync_ui();
    looper_schedule_save();
}
static void looper_stop_clear_ui(void)
{
    flip_looper_stop_clear();
    looper_sync_ui();
    looper_schedule_save();
}
static int looper_undo_ui(void)
{
    int r = flip_looper_undo();
    if (r == 0) looper_schedule_save();
    looper_sync_ui();
    return r;
}
static int looper_redo_ui(void)
{
    int r = flip_looper_redo();
    if (r == 0) looper_schedule_save();
    looper_sync_ui();
    return r;
}

/* Drum config record in spare bank slot 93: "FLDR" | ver=1 |
 * pattern | level | swing | fill | crc32(first 12) LE | zeros.
 * Pattern/level/swing/fill restore at boot; playing state is
 * runtime only (boot stopped -- a backing track must never
 * start by itself). Saves debounce 2 s like the looper;
 * editor SET saves at once. Backup v3 kind 85
 * (docs/drums.md). */
static bool drum_save_pending = false;
static uint32_t drum_save_deadline_ms = 0;
static void drum_schedule_save(void)
{
    drum_save_pending = true;
    drum_save_deadline_ms = flip_hal_ms() + 2000u;
}
static void drum_sync_ui(void)
{
    ui_stub.drum_playing = flip_drum_playing() || flip_drum_armed();
    ui_stub.drum_pattern = flip_drum_pattern();
}
/* Serialize the live drum config (also the backup-v3
 * record when slot 93 was never saved). */
static void drum_serialize(uint8_t *buf)
{
    memset(buf, 0, FLIP_PRESET_SERIAL_SIZE);
    memcpy(buf, "FLDR", 4);
    buf[4] = 1;
    buf[5] = flip_drum_pattern();
    buf[6] = flip_drum_level();
    buf[7] = flip_drum_swing();
    buf[8] = flip_drum_fill() ? 1 : 0;
    rec_put32(buf + 12, flip_crc32(buf, 12));
}
static bool drum_parse(const uint8_t *buf)
{
    return memcmp(buf, "FLDR", 4) == 0 && buf[4] == 1 &&
           flip_crc32(buf, 12) == rec_get32(buf + 12) &&
           buf[5] < FLIP_DRUM_PATTERN_COUNT &&
           buf[6] <= 100 && buf[7] <= 50 && buf[8] <= 1;
}
int flip_app_drum_save(void)
{
    if (!bank_open) return -1;
    drum_serialize(serial_buf);
    if (flip_bank_write(&bank, FLIP_BANK_SLOT_DRUM, serial_buf,
                        sizeof(serial_buf)) != 0)
        return -1;
    drum_save_pending = false;
    return 0;
}
static void drum_load(void)
{
    drum_save_pending = false;
    if (bank_open &&
        flip_bank_read(&bank, FLIP_BANK_SLOT_DRUM, serial_buf,
                       sizeof(serial_buf)) ==
            FLIP_PRESET_SERIAL_SIZE &&
        drum_parse(serial_buf)) {
        (void)flip_drum_set_pattern(serial_buf[5]);
        flip_drum_set_level(serial_buf[6]);
        flip_drum_set_swing(serial_buf[7]);
        flip_drum_set_fill(serial_buf[8] != 0);
    }
    drum_sync_ui();
}
/* Transport/config wrappers: panel, footswitch and editor all
 * go through these so the UI mirror and the debounced save
 * stay in sync. */
static void drum_toggle_ui(void)
{
    flip_drum_toggle();
    drum_sync_ui();
}
static void drum_pattern_ui(uint8_t pattern)
{
    if (flip_drum_set_pattern(pattern) == 0)
        drum_schedule_save();
    drum_sync_ui();
}

/* KEYS config record in spare bank slot 94: "FLKY" | ver=2 |
 * timbre_a | timbre_b | mode | split | balance | level |
 * arp_on | arp_mode | arp_div | arp_gate | arp_oct |
 * auto_enter | crc32(first 17) LE | zeros. v1 records (no
 * auto_enter, crc32(first 16) at 16) still load with
 * auto_enter defaulted on. Global (not preset) state like
 * drums; arp_on restores as saved (it only sounds while notes
 * are held, so boot stays silent). Saves debounce 2 s;
 * editor SET saves at once. Backup v3 kind 86
 * (docs/keys.md). */
static bool keys_save_pending = false;
static uint32_t keys_save_deadline_ms = 0;
static void keys_schedule_save(void)
{
    keys_save_pending = true;
    keys_save_deadline_ms = flip_hal_ms() + 2000u;
}
/* Serialize the live KEYS config (also the backup-v3
 * record when slot 94 was never saved). */
static void keys_serialize(uint8_t *buf)
{
    const flip_keys_config_t *c = flip_keys_config();
    memset(buf, 0, FLIP_PRESET_SERIAL_SIZE);
    memcpy(buf, "FLKY", 4);
    buf[4] = 2;
    buf[5] = c->timbre_a;
    buf[6] = c->timbre_b;
    buf[7] = c->mode;
    buf[8] = c->split_note;
    buf[9] = c->balance;
    buf[10] = c->level;
    buf[11] = c->arp_on;
    buf[12] = c->arp_mode;
    buf[13] = c->arp_div;
    buf[14] = c->arp_gate;
    buf[15] = c->arp_oct;
    buf[16] = c->auto_enter;
    rec_put32(buf + 17, flip_crc32(buf, 17));
}
/* Range checks mirror config_sanitize in flip_keys.c, so a
 * restore cannot smuggle values the loader would clamp. */
static bool keys_parse(const uint8_t *buf)
{
    if (memcmp(buf, "FLKY", 4) != 0) return false;
    if (buf[4] == 2) {
        if (flip_crc32(buf, 17) != rec_get32(buf + 17))
            return false;
        if (buf[16] > 1) return false; /* auto_enter */
    } else if (buf[4] == 1) {
        if (flip_crc32(buf, 16) != rec_get32(buf + 16))
            return false;
    } else return false;
    return buf[5] < FLIP_KEYS_TIMBRE_COUNT &&
           buf[6] < FLIP_KEYS_TIMBRE_COUNT &&
           buf[7] < FLIP_KEYS_MODE_COUNT && buf[8] <= 127 &&
           buf[9] <= 100 && buf[10] <= 100 && buf[11] <= 1 &&
           buf[12] < FLIP_KEYS_ARP_MODE_COUNT &&
           buf[13] < FLIP_KEYS_DIV_COUNT &&
           buf[14] >= 5 && buf[14] <= 100 &&
           buf[15] >= 1 && buf[15] <= 3;
}
int flip_app_keys_save(void)
{
    if (!bank_open) return -1;
    keys_serialize(serial_buf);
    if (flip_bank_write(&bank, FLIP_BANK_SLOT_KEYS, serial_buf,
                        sizeof(serial_buf)) != 0)
        return -1;
    keys_save_pending = false;
    return 0;
}
static void keys_load(void)
{
    keys_save_pending = false;
    if (bank_open &&
        flip_bank_read(&bank, FLIP_BANK_SLOT_KEYS, serial_buf,
                       sizeof(serial_buf)) ==
            FLIP_PRESET_SERIAL_SIZE &&
        keys_parse(serial_buf)) {
        flip_keys_config_t c;
        c.timbre_a = serial_buf[5];
        c.timbre_b = serial_buf[6];
        c.mode = serial_buf[7];
        c.split_note = serial_buf[8];
        c.balance = serial_buf[9];
        c.level = serial_buf[10];
        c.arp_on = serial_buf[11];
        c.arp_mode = serial_buf[12];
        c.arp_div = serial_buf[13];
        c.arp_gate = serial_buf[14];
        c.arp_oct = serial_buf[15];
        c.auto_enter = serial_buf[4] == 2 ? serial_buf[16] : 1;
        flip_keys_set_config(&c); /* sanitizes every field */
    }
}
void flip_app_keys_set_config(const flip_keys_config_t *cfg)
{
    flip_keys_set_config(cfg);
    keys_schedule_save();
}
void flip_app_keys_arp_toggle(void)
{
    flip_keys_config_t c = *flip_keys_config();
    c.arp_on = c.arp_on ? 0 : 1;
    flip_app_keys_set_config(&c);
}
void flip_app_keys_next_timbre(void)
{
    flip_keys_config_t c = *flip_keys_config();
    c.timbre_a = (uint8_t)((c.timbre_a + 1u) %
                           FLIP_KEYS_TIMBRE_COUNT);
    flip_app_keys_set_config(&c);
}

/* Dedicated KEYS mode entry/exit (flip_app.h). Entering
 * stops the competing engines (NAM dedicated/in-chain,
 * drums) and jumps to the KEYS screen; the audio path
 * itself skips chain/looper/tools/drums/USB playback
 * while keys_dedicated is set. Exiting silences held
 * voices so no note sticks across the mode change. */
static void keys_dedicated_enter(uint8_t source)
{
    if (keys_dedicated) return;
    keys_dedicated = true;
    keys_entry_source = source;
    keys_auto_suppressed = false;
    (void)flip_nam_set_dedicated(false);
    (void)flip_nam_set_inchain(false);
    flip_drum_set_playing(false);
    flip_keys_set_dedicated(true);
    keys_return_ui = ui_mode; /* KEYS itself: exit stays */
    ui_mode = UI_KEYS;
    hint_deadline_ms = flip_hal_ms() + 2600u;
    flip_log("flip_app: KEYS dedicated mode on (source %u)\n",
             (unsigned)source);
}
static void keys_dedicated_exit(bool manual)
{
    if (!keys_dedicated) return;
    keys_dedicated = false;
    keys_entry_source = FLIP_KEYS_SRC_NONE;
    flip_keys_set_dedicated(false);
    flip_keys_all_off();
    /* Manual exit with the keyboard still attached must not
     * bounce straight back in on the next note. */
    if (manual && keys_controllers != 0)
        keys_auto_suppressed = true;
    if (ui_mode == UI_KEYS) ui_mode = keys_return_ui;
    hint_deadline_ms = flip_hal_ms() + 2600u;
    flip_log("flip_app: KEYS dedicated mode off\n");
}
bool flip_app_keys_dedicated(void) { return keys_dedicated; }
void flip_app_keys_set_dedicated(bool on)
{
    if (on) keys_dedicated_enter(FLIP_KEYS_SRC_MANUAL);
    else keys_dedicated_exit(true);
}
void flip_app_keys_controller_event(uint8_t source, bool connected)
{
    uint8_t bit = source == FLIP_KEYS_SRC_BLE ? 1u :
                  source == FLIP_KEYS_SRC_USB ? 2u : 0u;
    if (!bit) return;
    if (connected) {
        keys_controllers |= bit;
        if (flip_keys_config()->auto_enter &&
            !keys_auto_suppressed)
            keys_dedicated_enter(source);
    } else {
        keys_controllers &= (uint8_t)~bit;
        if (keys_controllers == 0) keys_auto_suppressed = false;
        if (keys_dedicated && keys_entry_source == source &&
            keys_controllers == 0)
            keys_dedicated_exit(false);
    }
}
void flip_app_keys_mode_status(flip_keys_mode_status_t *out)
{
    if (!out) return;
    out->dedicated = keys_dedicated;
    out->auto_enter = flip_keys_config()->auto_enter != 0;
    out->source = keys_entry_source;
    out->controllers = keys_controllers;
    out->auto_suppressed = keys_auto_suppressed;
}
void flip_app_midi_note_from(uint8_t source, bool on,
                             uint8_t note, uint8_t velocity)
{
    /* A note-on over BLE/USB is a keyboard announcing
     * itself: that (not a bare link) auto-enters. */
    if (on && velocity &&
        (source == FLIP_KEYS_SRC_BLE ||
         source == FLIP_KEYS_SRC_USB))
        flip_app_keys_controller_event(source, true);
    if (on && velocity) flip_keys_note_on(note, velocity);
    else flip_keys_note_off(note);
}

void flip_app_init(void)
{
    make_factory_preset(0);
    /* Blank region formats; corrupt region (both headers invalid,
     * non-blank) stays closed: factory presets, saves fail, and
     * nothing is erased without an explicit factory reset. */
    bank_open = flip_bank_init_hal(&bank, FLIP_BANK_REGION_BASE,
                                   FLIP_BANK_HALF_SECTORS) == 0;
    if (!bank_open)
        flip_log("flip_app: preset bank unavailable, factory only\n");
    install_load(); /* first boot / upgrade: choice pending */
    /* Safe mode: 3 consecutive faulted boots (crash record
     * present at boot) skip the optional module loads below
     * and land on a factory preset. Streak persists in slot
     * 95, written only on change. */
    {
        flip_crash_info_t crash;
        uint8_t persisted = boot_streak_load();
        bool faulted = flip_hal_last_crash(&crash);
        (void)flip_safemode_boot(&safemode, persisted, faulted);
        if (safemode.fail_streak != persisted)
            boot_streak_save(safemode.fail_streak);
        if (safemode.safe)
            flip_log("flip_app: SAFE MODE after %u faulted boots\n",
                     (unsigned)safemode.fail_streak);
    }
    momentary_bits = 0;
    cpu_load_permille = cpu_peak_permille = 0;
    flip_morph_init(&morph);
    flip_auto_init(&auto_state);
    auto_applied = false;
    morph_live = current_preset.fx;
    flip_fx_init(&flip_fx, &current_preset.fx);
    if (!safemode.safe) ir_load(); /* user IR (slot 123) */
    global_eq_load();
    setlist_load();
    pedalboard_load(); /* slot 122; default board if absent */
    flip_tools_init();
    flip_keys_init();
    flip_nam_init();
    if (!safemode.safe) nam_load(); /* NAM model, OFF at boot */
    flip_preset_slot = 0;
    selected_param = FLIP_PARAM_DRIVE;
    prev_buttons = 0;
    save_chord_latched = false;
    vol_para_latched = false;
    dialog_kind = 0; dialog_sel = 0;
    push_deferred = home_deferred = para_deferred = false;
    push_long_fired = home_long_fired = false;
    ui_mode = UI_HOME;
    memset(&ui_stub, 0, sizeof(ui_stub));
    chain_sync_from_param();
    ui_stub.metro_bpm = 120;
    ui_stub.metro_sig = 4;
    ui_stub.looper_speed = 100;
    ui_stub.looper_sel = 2; /* SPEED */
    if (!safemode.safe) looper_load(); /* slot 92 */
    ui_stub.drum_sel = 0; /* BPM row */
    if (!safemode.safe) drum_load(); /* slot 93; stopped */
    ui_stub.keys_sel = 0;
    if (!safemode.safe) keys_load(); /* slot 94 */
    ui_stub.brightness = 80;
    metro_last_tap_ms = 0;
    expr_assign_pid = FLIP_PID_MASTER;
    expr_seen = false; expr_permille = 0; ir_stage_len = 0;
    expr_raw = -1; expr_cal_stage = 0;
    memset(fs_down, 0, sizeof(fs_down));
    memset(&midi_clock, 0, sizeof(midi_clock));
    pot_seen = false;
    pot_gain = 1000;
    /* Battery gauge back to the honest default (stock-scale
     * estimate, percent unknown) and USB audio rings cleared;
     * a verified calibration is a hardware bring-up decision,
     * never something init invents. */
    flip_battery_reset();
    flip_power_reset();
    flip_usb_host_reset();
    flip_usb_audio_reset();
    battery_seen = false;
    power_seen = false;
    pot_last = 1000;
    overlay_visible = false;
    overlay_pct = 0;
    overlay_deadline_ms = 0;
    hint_deadline_ms = flip_hal_ms() + 2600u;
    footswitch_load(); /* sets expr_assign_pid from slot 125 */
    /* BLE peripheral in the app/chip path: endpoint + GATT
     * BLE-MIDI + bond journal (slot 124). No entropy source
     * is wired on chip yet, so RNG is NULL and pairing
     * refuses honestly; the AC791N HAL refuses every TX, so
     * CONNECT shows RF UNVERIF until a baseband driver is
     * proven (flip_ble_app.h). */
    flip_ble_app_init(bank_open ? &bank : NULL, NULL, NULL);
    master_mute = false;
    bypass_on = false;
    keys_dedicated = false;
    keys_entry_source = FLIP_KEYS_SRC_NONE;
    keys_controllers = 0;
    keys_auto_suppressed = false;
    keys_return_ui = UI_HOME;
    restore_session.active = false;
    set_preset_session.active = false;
    /* Telemetry (block J): fresh log/counters per boot, HAL
     * clock, and the .noinit crash record imported as the
     * fault record when the previous boot faulted. */
    flip_tlm_init();
    flip_tlm_set_clock(flip_hal_ms);
    flip_tlm_counter_add(FLIP_TLM_CTR_BOOTS, 1);
    flip_tlm_log(FLIP_TLM_INFO, FLIP_TLM_EV_BOOT, bank_open ? 1 : 0);
    if (!bank_open)
        flip_tlm_log(FLIP_TLM_WARN, FLIP_TLM_EV_BANK_UNAVAILABLE, 0);
    {
        flip_crash_info_t crash;
        if (flip_hal_last_crash(&crash)) {
            flip_tlm_fault_t fault;
            memset(&fault, 0, sizeof(fault));
            fault.count = crash.count;
            fault.vec = crash.vec;
            fault.rets = crash.rets;
            fault.psr = crash.psr;
            fault.icfg = crash.icfg;
            fault.usp = crash.usp;
            fault.ssp = crash.ssp;
            fault.sp = crash.sp;
            memcpy(fault.regs, crash.regs, sizeof(fault.regs));
            fault.uptime_ms = flip_hal_ms();
            flip_tlm_fault_capture(&fault);
            flip_tlm_log(FLIP_TLM_FAULT, FLIP_TLM_EV_FAULT_IMPORTED,
                         (int32_t)crash.count);
        }
    }
    if (safemode.safe) {
        make_factory_preset(0);
        scenes_factory(0);
        flip_preset_slot = 0;
        preset_dirty = false;
        morph_reset_runtime();
        morph_apply_live(true);
    } else {
        flip_app_load_preset(0);
    }
    /* First-install choice dialog: stock set vs own backup.
     * Non-trapping (see handle_input): nav dismisses for the
     * session, pending persists until decided. Safe mode and
     * a closed bank never ask -- nothing could be written. */
    if (bank_open && !safemode.safe && flip_app_install_pending() &&
        !install_dialog_dismissed) {
        dialog_kind = 4;
        dialog_sel = 0; /* FLIPSIDE STOCK */
        ui_stub.dialog = 4;
        ui_stub.dialog_sel = 0;
    }
    flip_safemode_wdt_arm(&safemode, flip_hal_ms());
    flip_log("flip_app: initialized, %u presets, bank %s\n",
             FLIP_USER_PRESET_COUNT, bank_open ? "open" : "closed");
}

/* ------------------------------------------------------------------ */
/* Audio                                                              */
/* ------------------------------------------------------------------ */

void flip_app_process_block(const int16_t *in_l, const int16_t *in_r,
                            int16_t *out_l, int16_t *out_r,
                            uint32_t nframes)
{
    uint32_t cpu_t0 = flip_hal_us();
    flip_tlm_counter_add(FLIP_TLM_CTR_AUDIO_BLOCKS, 1);
    flip_tlm_counter_add(FLIP_TLM_CTR_AUDIO_FRAMES, nframes);
    if (keys_dedicated) {
        /* Dedicated KEYS: synth only. Guitar chain, NAM,
         * morph/automation, looper, tuner/metronome, drums
         * and USB playback do not run at all (no overload,
         * no tails bleeding under the piano). Master mute,
         * pot trim and USB capture below still apply. */
        if (out_l && out_r)
            for (uint32_t i = 0; i < nframes; i++)
                out_l[i] = out_r[i] = 0;
        flip_keys_set_tempo(midi_clock.locked ? midi_clock.bpm
                                              : ui_stub.metro_bpm);
        flip_keys_audio(out_l, out_r, nframes);
        goto audio_tail;
    }
    if (flip_nam_dedicated()) {
        /* NAM dedicated mode replaces the whole chain: no morph
         * advance, no FX blocks, no looper (its arena is the
         * NAM history). Tuner/metro, KEYS, USB, mute/bypass and
         * the pot trim below still apply. */
        flip_nam_process(in_l, in_r, out_l, out_r, nframes);
    } else {
        /* Morph advance (ramp/hold/auto + smoothing) before the
         * chain runs, so this block already hears the new
         * position. Auto tempo: MIDI clock when locked, else
         * metronome BPM. */
        if (flip_morph_advance(&morph, nframes,
                               midi_clock.locked ? midi_clock.bpm
                                                 : ui_stub.metro_bpm))
            morph_apply_live(false);
        automation_apply(in_l, in_r, nframes);
        if (momentary_bits) {
            /* Momentary blocks: invert the held bits against
             * the live preset state for this block only; the
             * stored preset/morph state is never touched and
             * release re-applies it (flip_app_momentary_set). */
            flip_fx_params_t mp = flip_fx.params;
            mp.enabled = (uint8_t)(morph_live.enabled ^
                                   momentary_bits);
            if (mp.enabled != flip_fx.params.enabled)
                flip_fx_set_params(&flip_fx, &mp);
        }
        if (flip_nam_inchain()) {
            /* NAM in-chain lite: NAM first (mono capture),
             * then the chain with DRIVE/AMP/split skipped;
             * MOD/CAB/DELAY/REVERB tails still run. Temp is
             * block-sized (<=64 frames from the HAL; larger
             * host blocks chunk through it). */
            flip_fx_set_nam_insert(&flip_fx, true);
            uint32_t done = 0;
            while (done < nframes) {
                int16_t tmp_l[64], tmp_r[64];
                uint32_t n = nframes - done;
                if (n > 64) n = 64;
                flip_nam_process(in_l ? in_l + done : NULL,
                                 in_r ? in_r + done : NULL,
                                 tmp_l, tmp_r, n);
                flip_fx_process(&flip_fx, tmp_l, tmp_r,
                                out_l + done, out_r + done, n);
                done += n;
            }
            flip_fx_set_nam_insert(&flip_fx, false);
        } else {
            flip_fx_process(&flip_fx, in_l, in_r, out_l, out_r,
                            nframes);
        }
    }
    ui_stub.morph_pct = (uint8_t)(flip_morph_permille(&morph) / 10u);
    /* Looper records the post-chain output and mixes playback
     * over it; keeps running on other screens once started.
     * Disabled in NAM dedicated mode (arena overlay). It runs
     * BEFORE the tuner/metronome tools so the quantize click
     * is never recorded into the loop, and so flip_tools_audio
     * can follow the quantize grid phase the looper advanced.
     * Tempo sync: MIDI clock when locked, else metronome BPM
     * (the setter is a no-op when nothing changed). */
    flip_looper_set_tempo(midi_clock.locked ? midi_clock.bpm
                                            : ui_stub.metro_bpm,
                          ui_stub.metro_sig);
    if (!flip_nam_dedicated() && !flip_nam_inchain())
        flip_looper_audio(out_l, out_r, nframes);
    /* Tuner capture / metronome click behind their screens. The
     * click mixes over the chain output; tuner mute silences it
     * (capture still hears the dry input). */
    /* Tuner capture also runs off-screen while a diatonic
     * third needs the detected note (flip_pitch.h); the
     * analysis itself stays in the main loop. */
    flip_tools_audio(in_l, in_r, out_l, out_r, nframes,
                     ui_mode == UI_TUNER ||
                         flip_pitch_needs_note(&flip_fx.params.pitch),
                     ui_mode == UI_METRO,
                     ui_stub.metro_bpm, ui_stub.metro_sig);
    if (ui_mode == UI_TUNER && ui_stub.tuner_mute && out_l && out_r) {
        for (uint32_t i = 0; i < nframes; i++) out_l[i] = out_r[i] = 0;
    }
    /* Footswitch BYPASS: dry input straight to output (the chain
     * still runs, so tails survive unbypass; preset untouched).
     * MUTE wins over bypass. Both are runtime-only state. */
    if (bypass_on && in_l && in_r && out_l && out_r) {
        for (uint32_t i = 0; i < nframes; i++) {
            out_l[i] = in_l[i];
            out_r[i] = in_r[i];
        }
    }
    /* Drum/backing machine mixes after the looper and the
     * click (grid order: flip_tools.h) and after guitar bypass,
     * so bypassing the chain never silences the backing; the
     * looper never records it (it runs earlier in the block).
     * Master mute and pot trim below still govern it. It also
     * runs in NAM dedicated mode (no arena needed; the grid
     * keeps running for the drums while NAM owns the looper
     * buffer). No-op when stopped and tails have decayed. */
    flip_drum_audio(out_l, out_r, nframes);
    /* KEYS synth (BLE/USB MIDI notes) mixes after guitar bypass
     * so bypassing the chain never silences the keyboard; master
     * mute and pot trim still apply. Arp tempo: MIDI clock when
     * locked, else metronome BPM (setter no-ops when unchanged). */
    flip_keys_set_tempo(midi_clock.locked ? midi_clock.bpm
                                          : ui_stub.metro_bpm);
    flip_keys_audio(out_l, out_r, nframes);
    /* USB playback (UAC1 EP3 backing track) mixes here, before
     * master mute and the pot trim, so both govern it like the
     * guitar. No-op unless the host selected the playback alt
     * setting; silence frames on underrun are counted in the
     * USB audio stats, never invented samples. */
    flip_usb_audio_playback_mix(out_l, out_r, nframes);
audio_tail:
    /* Power SLEEP mutes like master mute (flip_power.h: a
     * firmware state, no chip sleep register claimed). The
     * chain still ran above, so wake has no cold-start pop
     * from uninitialised DSP state. */
    if ((master_mute ||
         flip_power_status()->state == FLIP_POWER_SLEEP) &&
        out_l && out_r) {
        for (uint32_t i = 0; i < nframes; i++) out_l[i] = out_r[i] = 0;
    }
    /* Runtime pot trim, separate from preset MASTER: integer
     * pot/1000 scaling, saturation-safe (gain <= 1000 can only
     * shrink, |sample| <= 32768, product fits int32). Unity gain
     * (emulator baseline / before first sample) is a no-op, so
     * existing audio hashes are unchanged when the pot is
     * untouched. NULL outputs were already guarded by the DSP. */
    if (pot_gain != 1000u && out_l && out_r) {
        for (uint32_t i = 0; i < nframes; i++) {
            out_l[i] = (int16_t)(((int32_t)out_l[i] *
                                  (int32_t)pot_gain) / 1000);
            out_r[i] = (int16_t)(((int32_t)out_r[i] *
                                  (int32_t)pot_gain) / 1000);
        }
    }
    /* USB capture (UAC1 EP2) taps the final processed output,
     * exactly what the phones/amp hear, pot trim included.
     * No-op unless the host selected the capture alt setting. */
    flip_usb_audio_capture_push2(out_l, out_r, in_l, in_r,
                                 nframes);
    flip_app_cpu_note_block(flip_hal_us() - cpu_t0, nframes);
}

/* ------------------------------------------------------------------ */
/* Parameter editing                                                  */
/* ------------------------------------------------------------------ */

static const char *param_names[FLIP_PARAM_COUNT] = {
    "DRIVE", "BASS", "MID", "TREBLE", "GATE",
    "COMP", "DELAY MS", "DELAY MIX", "REVERB", "MASTER",
    "MOD RATE", "MOD DEPTH", "MOD MIX"
};

const char *flip_app_param_name(uint8_t param)
{
    return param < FLIP_PARAM_COUNT ? param_names[param] : "?";
}

uint8_t flip_app_selected_param(void) { return selected_param; }
ui_mode_t flip_app_ui_mode(void) { return ui_mode; }
flip_screen_t flip_app_screen(void)
{
    return (ui_mode == UI_HOME || ui_mode == UI_STAGE)
               ? FLIP_SCREEN_PLAY : FLIP_SCREEN_CHAIN;
}
flip_edit_mode_t flip_app_edit_mode(void)
{
    return (ui_mode == UI_PARAM ||
            (ui_mode == UI_SETTINGS && ui_stub.settings_edit) ||
            (ui_mode == UI_CONNECT && ui_stub.connect_edit))
               ? FLIP_MODE_EDIT : FLIP_MODE_SELECT;
}
const flip_ui_stub_t *flip_app_ui_stub(void) { return &ui_stub; }
const flip_tuner_result_t *flip_app_tuner(void)
{
    return flip_tools_poll();
}
uint32_t flip_app_pot_permille(void) { return pot_gain; }
bool flip_app_overlay_visible(void) { return overlay_visible; }

/* Show the VOL overlay at pct (0..100) for FLIP_OVERLAY_MS from
 * now. Expiry is checked in flip_app_main_iter only; rendering
 * never owns it. */
static void overlay_show(uint32_t pct)
{
    overlay_pct = pct > 100u ? 100u : pct;
    overlay_deadline_ms = flip_hal_ms() + FLIP_OVERLAY_MS;
    overlay_visible = true;
}

static uint8_t *param_ptr(flip_fx_params_t *p, uint8_t param)
{
    switch (param) {
    case FLIP_PARAM_DRIVE:      return &p->drive;
    case FLIP_PARAM_BASS:       return &p->bass;
    case FLIP_PARAM_MID:        return &p->mid;
    case FLIP_PARAM_TREBLE:     return &p->treble;
    case FLIP_PARAM_GATE:       return &p->gate;
    case FLIP_PARAM_COMP:       return &p->comp;
    case FLIP_PARAM_DELAY_MIX:  return &p->delay_mix;
    case FLIP_PARAM_REVERB_MIX: return &p->reverb_mix;
    case FLIP_PARAM_MASTER:     return &p->master;
    case FLIP_PARAM_MOD_RATE:   return &p->mod_rate;
    case FLIP_PARAM_MOD_DEPTH:  return &p->mod_depth;
    case FLIP_PARAM_MOD_MIX:    return &p->mod_mix;
    default:                    return NULL; /* DELAY_MS is uint16 */
    }
}

int flip_app_param_value(uint8_t param)
{
    flip_fx_params_t *p = &current_preset.fx;
    if (param == FLIP_PARAM_DELAY_MS) return p->delay_ms;
    uint8_t *v = param_ptr(p, param);
    return v ? *v : 0;
}

void flip_app_edit_param(int32_t delta)
{
    /* Clamp delta first: extreme encoder values must not overflow int. */
    if (delta > 1000) delta = 1000;
    if (delta < -1000) delta = -1000;
    flip_fx_params_t *p = &current_preset.fx;
    if (selected_param == FLIP_PARAM_DELAY_MS) {
        int v = (int)p->delay_ms + (int)delta * 10;
        if (v < 30) v = 30;
        if (v > 900) v = 900;
        p->delay_ms = (uint16_t)v;
    } else {
        uint8_t *v = param_ptr(p, selected_param);
        if (!v) return;
        int nv = (int)*v + (int)delta;
        if (nv < 0) nv = 0;
        if (nv > 100) nv = 100;
        *v = (uint8_t)nv;
    }
    preset_dirty = true;
    morph_apply_live(false); /* edits side A, heard via morph */
}

/* One tempo source of truth: tap (panel METRO PUSH, footswitch
 * TAP TEMPO) and MIDI clock both set delay_ms (quarter note)
 * and the metronome BPM together. Tap unlocks clock sync;
 * clock re-locks on its next full beat. */
static void tempo_apply(uint32_t beat_ms)
{
    if (beat_ms < 30u) beat_ms = 30u;
    if (beat_ms > 900u) beat_ms = 900u;
    current_preset.fx.delay_ms = (uint16_t)beat_ms;
    morph_apply_live(false);
    uint32_t bpm = 60000u / beat_ms;
    if (bpm < 40u) bpm = 40u;
    if (bpm > 240u) bpm = 240u;
    ui_stub.metro_bpm = (uint16_t)bpm;
    preset_dirty = true;
}
void flip_app_tap_tempo(uint32_t now_ms)
{
    uint16_t before = flip_fx.params.delay_ms;
    uint16_t ms = flip_fx_tap_tempo(&flip_fx, now_ms);
    if (ms != before || flip_fx.last_tap_ms == now_ms) {
        /* flip_fx_tap_tempo already retimed the delay line;
         * mirror into preset + metronome. First tap (no
         * interval yet) leaves ms == before: still mirror so
         * metro and delay never disagree after a tap. */
        midi_clock.locked = false;
        tempo_apply(ms);
    }
}
bool flip_app_midi_clock_locked(void) { return midi_clock.locked; }
uint16_t flip_app_midi_clock_bpm(void) { return midi_clock.bpm; }
void flip_app_midi_realtime(uint8_t byte, uint32_t now_ms)
{
    switch (byte) {
    case 0xFA: /* start: next clock is position 0 */
    case 0xFB: /* continue */
        midi_clock.running = true;
        midi_clock.count = 0;
        midi_clock.beat_start_ms = 0; /* anchored by 1st clock */
        midi_clock.last_ms = now_ms;
        break;
    case 0xFC: /* stop */
        midi_clock.running = false;
        midi_clock.locked = false;
        midi_clock.count = 0;
        break;
    case 0xF8: { /* clock, 24 per quarter note */
        if (!midi_clock.running) {
            /* Clock without start (many hosts): adopt it. */
            midi_clock.running = true;
            midi_clock.count = 0;
            midi_clock.beat_start_ms = now_ms;
        }
        if (now_ms - midi_clock.last_ms > 2000u &&
            midi_clock.count > 0) {
            /* Gap: resync from this clock, keep old tempo
             * until a full clean beat is measured. */
            midi_clock.count = 0;
            midi_clock.beat_start_ms = 0;
            midi_clock.locked = false;
        }
        if (midi_clock.count == 0 && midi_clock.beat_start_ms == 0)
            midi_clock.beat_start_ms = now_ms;
        midi_clock.last_ms = now_ms;
        /* Clock positions 0..23 fill a beat; the clock at
         * position 24 starts the next beat and closes the
         * measurement (start message itself is not a clock). */
        if (midi_clock.count >= 24) {
            uint32_t beat = now_ms - midi_clock.beat_start_ms;
            midi_clock.count = 0;
            midi_clock.beat_start_ms = now_ms;
            if (beat >= 250u && beat <= 1500u) {
                midi_clock.bpm = (uint16_t)(60000u / beat);
                midi_clock.locked = true;
                tempo_apply(beat);
            }
        }
        midi_clock.count++;
        break;
    }
    default: break; /* 0xFE active sensing etc: ignored */
    }
}

/* ------------------------------------------------------------------ */
/* Editor protocol + MIDI/expression mapping                          */
/* ------------------------------------------------------------------ */

static void apply_param_pid(uint16_t pid, int32_t value)
{
    if (flip_param_set(&current_preset.fx, pid, value) != 0) return;
    preset_dirty = true;
    morph_apply_live(false);
}
void flip_app_pitch_toggle(void)
{
    apply_param_pid(FLIP_PID_PITCH_ON,
                    current_preset.fx.pitch.on ? 0 : 1);
}
void flip_app_pitch_next_mode(void)
{
    apply_param_pid(FLIP_PID_PITCH_MODE,
                    (current_preset.fx.pitch.mode + 1u) %
                        FLIP_PITCH_MODE_COUNT);
    if (!current_preset.fx.pitch.on)
        apply_param_pid(FLIP_PID_PITCH_ON, 1);
}
/* Whammy: ensure WHAMMY mode on, bend 0..100. Held footswitch
 * bends to +12 st, release returns; the pitch glide smooths
 * the sweep. Expression assigned to PITCH BEND (PID 43) or
 * CC29 drives the same parameter continuously. */
static void whammy_set(bool held)
{
    whammy_held = held;
    if (current_preset.fx.pitch.mode != FLIP_PITCH_WHAMMY)
        apply_param_pid(FLIP_PID_PITCH_MODE, FLIP_PITCH_WHAMMY);
    if (!current_preset.fx.pitch.on)
        apply_param_pid(FLIP_PID_PITCH_ON, 1);
    if (current_preset.fx.pitch.mix < 100)
        apply_param_pid(FLIP_PID_PITCH_MIX, 100);
    apply_param_pid(FLIP_PID_PITCH_BEND, held ? 100 : 0);
}
/* ---- MIDI learn (learn-by-pressing, flip_app.h) ---- */
int flip_app_midi_learn_arm(uint8_t kind, uint16_t target)
{
    if (kind == FLIP_LEARN_SWITCH &&
        target >= FLIP_FOOTSWITCH_COUNT) return -1;
    if (kind == FLIP_LEARN_PARAM && !flip_param_meta(target))
        return -1;
    if (kind != FLIP_LEARN_SWITCH && kind != FLIP_LEARN_PARAM &&
        kind != FLIP_LEARN_EXPRESSION) return -1;
    learn_kind = kind;
    learn_target = target;
    return 0;
}
void flip_app_midi_learn_cancel(void) { learn_kind = FLIP_LEARN_NONE; }
uint8_t flip_app_midi_learn_kind(void) { return learn_kind; }
uint16_t flip_app_midi_learn_target(void) { return learn_target; }
int flip_app_midi_learn_clear(void)
{
    flip_footswitch_t cfg = footswitch_cfg;
    memset(cfg.learn_cc, 0xFF, sizeof(cfg.learn_cc));
    for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++)
        cfg.learn_pid[i] = 0xFFFFu;
    return flip_app_footswitch_set(&cfg, true);
}
/* Capture one CC for the armed learn target. Returns true when
 * consumed (captured or deliberately ignored while armed). */
static bool midi_learn_capture(uint8_t cc, uint8_t value)
{
    if (learn_kind == FLIP_LEARN_NONE) return false;
    flip_footswitch_t cfg = footswitch_cfg;
    if (learn_kind == FLIP_LEARN_SWITCH) {
        if (value < 64) return true; /* wait for the press */
        cfg.switch_cc[learn_target] = cc;
        /* Stealing another switch's CC swaps instead of
         * failing validation: pairing stays one-press. */
        for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++)
            if (i != (int)learn_target && cfg.switch_cc[i] == cc)
                cfg.switch_cc[i] =
                    footswitch_cfg.switch_cc[learn_target];
        if (cfg.expr_cc == cc) cfg.expr_cc =
            FLIP_EXPRESSION_CC_DEFAULT;
        if (cfg.morph_cc == cc) cfg.morph_cc = 24;
    } else {
        if (cc == 64 || cc == 120 || cc == 123) return true;
        for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++)
            if (cc == cfg.switch_cc[i]) return true;
        if (learn_kind == FLIP_LEARN_EXPRESSION) {
            if (cc == cfg.morph_cc) return true;
            cfg.expr_cc = cc;
        } else {
            int slot = -1;
            for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++)
                if (cfg.learn_cc[i] == cc ||
                    cfg.learn_pid[i] == learn_target) { slot = i; break; }
            if (slot < 0)
                for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++)
                    if (cfg.learn_cc[i] == 0xFF) { slot = i; break; }
            if (slot < 0) slot = 0; /* full: oldest slot reused */
            cfg.learn_cc[slot] = cc;
            cfg.learn_pid[slot] = learn_target;
        }
    }
    learn_kind = FLIP_LEARN_NONE;
    (void)flip_app_footswitch_set(&cfg, true);
    return true;
}
void flip_app_auto_lfo_toggle(void)
{
    apply_param_pid(FLIP_PID_AUTO_LFO_ON,
                    current_preset.fx.auto_cfg.lfo_on ? 0 : 1);
}
void flip_app_auto_env_toggle(void)
{
    apply_param_pid(FLIP_PID_AUTO_ENV_ON,
                    current_preset.fx.auto_cfg.env_on ? 0 : 1);
}
const flip_auto_state_t *flip_app_auto_state(void)
{ return &auto_state; }
static void request_preset(uint8_t slot);
static void request_setlist_entry(uint8_t pos);
/* Chocolate Plus action dispatch (press only; CC20-23). Preset
 * and setlist steps keep the unsaved-edit dialog guard; scene
 * A-D apply the snapshot at once (tails preserved, morph
 * resets to A). MORPH_HOLD as a fired action (hold slot, or
 * tap slot with a hold action also assigned) cannot see the
 * release, so it degrades to a ramp toggle; true hold-to-ramp
 * needs MORPH_HOLD in the tap slot with no hold action, which
 * flip_app_midi_cc intercepts for press+release. */
static void footswitch_action(uint8_t action)
{
    switch (action) {
    case FLIP_FS_PRESET_PREV:
        if (dialog_kind == 4) {
            dialog_close(); install_dialog_dismissed = true;
        }
        if (!dialog_kind)
            request_preset((uint8_t)(flip_preset_slot +
                                     FLIP_USER_PRESET_COUNT - 1));
        break;
    case FLIP_FS_PRESET_NEXT:
        if (dialog_kind == 4) {
            dialog_close(); install_dialog_dismissed = true;
        }
        if (!dialog_kind)
            request_preset((uint8_t)(flip_preset_slot + 1));
        break;
    case FLIP_FS_SCENE_A: (void)flip_app_scene_select(0); break;
    case FLIP_FS_SCENE_B: (void)flip_app_scene_select(1); break;
    case FLIP_FS_SCENE_C: (void)flip_app_scene_select(2); break;
    case FLIP_FS_SCENE_D: (void)flip_app_scene_select(3); break;
    case FLIP_FS_TUNER:
        ui_mode = ui_mode == UI_TUNER ? UI_HOME : UI_TUNER;
        break;
    case FLIP_FS_LOOPER: looper_transport_ui(); break;
    case FLIP_FS_LOOP_UNDO: (void)looper_undo_ui(); break;
    case FLIP_FS_LOOP_REDO: (void)looper_redo_ui(); break;
    case FLIP_FS_LOOP_STOP: looper_stop_clear_ui(); break;
    case FLIP_FS_DRUM: drum_toggle_ui(); break;
    case FLIP_FS_DRUM_NEXT:
        drum_pattern_ui((uint8_t)((flip_drum_pattern() + 1u) %
                                  FLIP_DRUM_PATTERN_COUNT));
        break;
    case FLIP_FS_PITCH: flip_app_pitch_toggle(); break;
    case FLIP_FS_PITCH_NEXT: flip_app_pitch_next_mode(); break;
    case FLIP_FS_KEYS_ARP: flip_app_keys_arp_toggle(); break;
    case FLIP_FS_KEYS_NEXT: flip_app_keys_next_timbre(); break;
    case FLIP_FS_KEYS_MODE:
        flip_app_keys_set_dedicated(!keys_dedicated);
        break;
    case FLIP_FS_STOMP_A: case FLIP_FS_STOMP_B:
    case FLIP_FS_STOMP_C: case FLIP_FS_STOMP_D:
        (void)flip_app_pedalboard_stomp_fs(
            (uint8_t)(action - FLIP_FS_STOMP_A));
        break;
    case FLIP_FS_PEDALBOARD:
        flip_app_pedalboard_show(ui_mode != UI_PEDALBOARD);
        break;
    case FLIP_FS_AUTO_LFO: flip_app_auto_lfo_toggle(); break;
    case FLIP_FS_AUTO_ENV: flip_app_auto_env_toggle(); break;
    /* Fired (hold slot / deferred tap): no release edge, so
     * freeze/momentary degrade to toggles; true hold needs
     * the tap slot with no hold action (midi_cc intercept). */
    case FLIP_FS_FREEZE:
        flip_app_freeze_set(!flip_fx.freeze_held);
        break;
    case FLIP_FS_MOMENT_MOD:
        flip_app_momentary_set(FLIP_FX_MOD,
            !(momentary_bits & FLIP_FX_MOD));
        break;
    case FLIP_FS_MOMENT_DRIVE:
        flip_app_momentary_set(FLIP_FX_DRIVE,
            !(momentary_bits & FLIP_FX_DRIVE));
        break;
    case FLIP_FS_RELIEVE:
        flip_app_set_relieve(!flip_app_relieve());
        break;
    case FLIP_FS_WHAMMY: whammy_set(!whammy_held); break;
    case FLIP_FS_BYPASS: bypass_on = !bypass_on; break;
    case FLIP_FS_MUTE: master_mute = !master_mute; break;
    case FLIP_FS_SETLIST_PREV:
        if (dialog_kind == 4) {
            dialog_close(); install_dialog_dismissed = true;
        }
        if (!dialog_kind)
            request_setlist_entry((uint8_t)(
                (setlist.pos + setlist.count - 1) % setlist.count));
        break;
    case FLIP_FS_SETLIST_NEXT:
        if (dialog_kind == 4) {
            dialog_close(); install_dialog_dismissed = true;
        }
        if (!dialog_kind)
            request_setlist_entry((uint8_t)(
                (setlist.pos + 1) % setlist.count));
        break;
    case FLIP_FS_TAP_TEMPO:
        flip_app_tap_tempo(flip_hal_ms());
        break;
    case FLIP_FS_MORPH_RAMP:
    case FLIP_FS_MORPH_HOLD:
        flip_app_morph_toggle_ramp();
        break;
    case FLIP_FS_MORPH_AUTO:
        flip_app_morph_set_auto(morph.mode != FLIP_MORPH_AUTO);
        break;
    case FLIP_FS_MORPH_CAPTURE_B:
        flip_app_morph_capture_b();
        break;
    default: break; /* NONE / unknown: ignored */
    }
}
void flip_app_midi_note(bool on, uint8_t note, uint8_t velocity)
{
    if (on && velocity) flip_keys_note_on(note, velocity);
    else flip_keys_note_off(note);
}
void flip_app_midi_pitch_bend(int16_t bend)
{ flip_keys_pitch_bend(bend); }
uint8_t flip_app_keys_active(void) { return flip_keys_active(); }
void flip_app_footswitch_poll(uint32_t now_ms)
{
    for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++) {
        /* Double-tap window expired: the deferred tap fires. */
        if (fs_down[i].pending_until_ms &&
            now_ms >= fs_down[i].pending_until_ms) {
            fs_down[i].pending_until_ms = 0;
            footswitch_action(footswitch_cfg.action[i]);
        }
        if (fs_down[i].down && !fs_down[i].hold_fired &&
            footswitch_cfg.hold_action[i] != FLIP_FS_NONE &&
            now_ms - fs_down[i].since_ms >= FLIP_FS_HOLD_MS) {
            fs_down[i].hold_fired = true;
            footswitch_action(footswitch_cfg.hold_action[i]);
        }
    }
    /* MIDI clock timeout: >2 s silent unlocks (tempo kept). */
    if (midi_clock.locked &&
        now_ms - midi_clock.last_ms > 2000u)
        midi_clock.locked = false;
}
/* Calibrated expression mapping: raw CC -> [min,max] span ->
 * curve -> permille. SOFT lifts the low end (sqrt), EXP
 * softens it (square); both fix endpoints 0/1000. */
static uint16_t expr_calibrate(uint8_t raw)
{
    int lo = footswitch_cfg.expr_min, hi = footswitch_cfg.expr_max;
    int v = raw;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    uint32_t p = (uint32_t)(v - lo) * 1000u / (uint32_t)(hi - lo);
    if (footswitch_cfg.expr_curve == FLIP_EXPR_CURVE_EXP)
        p = p * p / 1000u;
    else if (footswitch_cfg.expr_curve == FLIP_EXPR_CURVE_SOFT) {
        uint32_t r = 0; /* integer sqrt of p*1000 */
        uint32_t n = p * 1000u, bit = 1u << 20;
        while (bit > n) bit >>= 2;
        while (bit) {
            if (n >= r + bit) { n -= r + bit; r = (r >> 1) + bit; }
            else r >>= 1;
            bit >>= 2;
        }
        p = r;
    }
    return (uint16_t)p;
}
int flip_app_expression_raw(void) { return expr_raw; }
uint16_t flip_app_expression_permille(void) { return expr_permille; }
uint8_t flip_app_expr_cal_stage(void) { return expr_cal_stage; }
void flip_app_midi_cc(uint8_t cc, uint8_t value)
{
    if (cc > 127 || value > 127) return;
    if (midi_learn_capture(cc, value)) return;
    if (cc == 64) { flip_keys_sustain(value >= 64); return; }
    if (cc == 120 || cc == 123) { flip_keys_all_off(); return; }
    int sw = -1;
    for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++)
        if (cc == footswitch_cfg.switch_cc[i]) sw = i;
    if (sw >= 0) {
        int i = sw;
        uint32_t now = flip_hal_ms();
        bool momentary = footswitch_cfg.hold_action[i] == FLIP_FS_NONE &&
            footswitch_cfg.double_action[i] == FLIP_FS_NONE &&
            (footswitch_cfg.action[i] == FLIP_FS_FREEZE ||
             footswitch_cfg.action[i] == FLIP_FS_MOMENT_MOD ||
             footswitch_cfg.action[i] == FLIP_FS_MOMENT_DRIVE ||
             footswitch_cfg.action[i] == FLIP_FS_WHAMMY ||
             footswitch_cfg.action[i] == FLIP_FS_MORPH_HOLD);
        if (momentary) {
            bool held = value >= 64;
            if (footswitch_cfg.action[i] == FLIP_FS_FREEZE)
                flip_app_freeze_set(held);
            else if (footswitch_cfg.action[i] == FLIP_FS_WHAMMY)
                whammy_set(held);
            else if (footswitch_cfg.action[i] == FLIP_FS_MORPH_HOLD)
                flip_app_morph_hold(held);
            else
                flip_app_momentary_set(
                    footswitch_cfg.action[i] == FLIP_FS_MOMENT_MOD
                        ? FLIP_FX_MOD : FLIP_FX_DRIVE, held);
            return;
        }
        if (value >= 64) {
            /* Second press inside the double window: double
             * action instead of the deferred tap. */
            if (fs_down[i].pending_until_ms &&
                now < fs_down[i].pending_until_ms &&
                footswitch_cfg.double_action[i] != FLIP_FS_NONE) {
                fs_down[i].pending_until_ms = 0;
                fs_down[i].double_consumed = true;
                fs_down[i].down = true;
                fs_down[i].since_ms = now;
                footswitch_action(footswitch_cfg.double_action[i]);
            } else if (footswitch_cfg.hold_action[i] != FLIP_FS_NONE ||
                       footswitch_cfg.double_action[i] != FLIP_FS_NONE) {
                if (!fs_down[i].down) {
                    fs_down[i].down = true;
                    fs_down[i].hold_fired = false;
                    fs_down[i].double_consumed = false;
                    fs_down[i].since_ms = now;
                }
            } else {
                footswitch_action(footswitch_cfg.action[i]);
            }
        } else if (fs_down[i].down) {
            bool held = now - fs_down[i].since_ms >= FLIP_FS_HOLD_MS;
            fs_down[i].down = false;
            if (fs_down[i].double_consumed) {
                fs_down[i].double_consumed = false;
            } else if (!fs_down[i].hold_fired) {
                if (held &&
                    footswitch_cfg.hold_action[i] != FLIP_FS_NONE)
                    footswitch_action(footswitch_cfg.hold_action[i]);
                else if (footswitch_cfg.double_action[i] !=
                         FLIP_FS_NONE)
                    /* Defer the tap: a second press within
                     * the window turns it into the double
                     * action (poll flushes on expiry). */
                    fs_down[i].pending_until_ms =
                        now + FLIP_FS_DOUBLE_MS;
                else
                    footswitch_action(footswitch_cfg.action[i]);
            }
            fs_down[i].hold_fired = false;
        }
        return;
    }
    if (cc == footswitch_cfg.expr_cc) {
        expr_raw = value;
        flip_app_expression(expr_calibrate(value));
        return;
    }
    if (cc == footswitch_cfg.morph_cc) {
        flip_app_morph_set_permille((uint32_t)value * 1000u / 127u);
        return;
    }
    if (cc == 27) {
        flip_keys_config_t c = *flip_keys_config();
        c.arp_on = value >= 64 ? 1 : 0;
        flip_app_keys_set_config(&c);
        return;
    }
    if (cc == 28) {
        if (value >= 64) flip_app_keys_next_timbre();
        return;
    }
    if (cc == 30) { /* dedicated KEYS mode on/off */
        flip_app_keys_set_dedicated(value >= 64);
        return;
    }
    /* Learned bindings win over the fixed parameter CC map. */
    for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++) {
        if (footswitch_cfg.learn_cc[i] == cc) {
            const flip_param_meta_t *m =
                flip_param_meta(footswitch_cfg.learn_pid[i]);
            if (m) apply_param_pid(footswitch_cfg.learn_pid[i],
                                   flip_param_from_cc(m, value));
            return;
        }
    }
    for (uint16_t id = 0; id < FLIP_PID_COUNT; id++) {
        const flip_param_meta_t *m = flip_param_meta(id);
        if (m && m->midi_cc == cc) {
            apply_param_pid(id, flip_param_from_cc(m, value));
            return;
        }
    }
}
void flip_app_midi_pc(uint8_t program)
{
    if (program > 127) return;
    flip_app_load_preset((uint8_t)(program % FLIP_USER_PRESET_COUNT));
}
int flip_app_set_expression_assign(uint16_t pid)
{
    if (!flip_param_meta(pid) && pid != FLIP_EXPR_TARGET_MORPH)
        return -1;
    expr_assign_pid = pid;
    footswitch_cfg.expr_pid = pid; /* persisted on next FS save */
    return 0;
}
uint16_t flip_app_expression_assign(void) { return expr_assign_pid; }
void flip_app_expression(uint16_t permille)
{
    if (permille > 1000) permille = 1000;
    expr_permille = permille;
    expr_seen = true;
    if (expr_assign_pid == FLIP_EXPR_TARGET_MORPH) {
        /* Pedal sweeps morph; position is runtime state, so
         * this never dirties the preset. */
        flip_app_morph_set_permille(permille);
        return;
    }
    const flip_param_meta_t *m = flip_param_meta(expr_assign_pid);
    if (m) apply_param_pid(expr_assign_pid,
                           flip_param_from_cc(
                               m, (uint8_t)(permille * 127u / 1000u)));
}
static void put_u16le(uint8_t *o, uint16_t v)
{ o[0] = (uint8_t)v; o[1] = (uint8_t)(v >> 8); }
static void put_i32le(uint8_t *o, int32_t v)
{ for (int i = 0; i < 4; i++) o[i] = (uint8_t)((uint32_t)v >> (8 * i)); }
static uint16_t get_u16le(const uint8_t *o)
{ return (uint16_t)(o[0] | (o[1] << 8)); }
static int32_t get_i32le(const uint8_t *o)
{
    return (int32_t)((uint32_t)o[0] | ((uint32_t)o[1] << 8) |
                     ((uint32_t)o[2] << 16) | ((uint32_t)o[3] << 24));
}

/* ---- Editor backup/restore (FLIP_CMD_BACKUP/RESTORE) ----
 * Canonical v3 records (124): kind 0..79 = preset slots,
 * 80 = global EQ (bank 126), 81 = setlist (127), 82 =
 * footswitch (125), 83 = user IR (spare 123; absent until
 * first IR commit, restoring a cleared len-0 record clears
 * the IR), 84 = looper config/metadata (92), 85 = drums
 * (93), 86 = KEYS (94), 87 = NAM meta (120), 88..123 = NAM
 * capture parts in order captures 0..5 x chunks 0..5 (bank
 * bases 80, 86, 96, 102, 108, 114).
 * Every record is the raw 768 B bank payload, moved in 128 B
 * chunks. BACKUP payload[0] sub-op: 0 manifest -> [0, ver,
 * records, chunk, chunks, present-mask]; 1 info [1, kind]
 * -> [1, kind, present, crc32 LE, len u16 LE]; 2 chunk
 * [2, kind, idx] -> [2, kind, idx, present, data...]. The
 * request version byte (manifest payload[1], info
 * payload[2], chunk payload[3]) selects the numbering:
 * absent or 3 = v3 (124 records, mask 16 B), 2 = v2 (the
 * first 84 kinds, mask 11 B), 1 = v1 (mask 6 B); any other
 * version byte is an ERROR. Kinds 0..83 mean the same in
 * v2 and v3, so old editors keep working by asking for 2.
 * present: 0 absent, 1 valid, 2 stored but corrupt (raw
 * bytes still readable). Global/config records (80..82,
 * 84..86) absent from the bank back up as their current
 * serialized state, so they are always present=1; presets,
 * IR, NAM meta and NAM parts absent from the bank are
 * honestly present=0 (a stored NAM chunk-0 tombstone is a
 * real record and backs up present=1).
 * Legacy v1 (40-preset build) stays readable/restorable:
 * kinds 0..39 presets, 40/41/42 globals, 43 records.
 * RESTORE sub-op 0 is the v1 begin [0, n, (kind|present<<6,
 * crc32 LE) x n] (its 6-bit kind cannot name 84 records);
 * sub-op 4/5 are the v2 begin/append and 6/7 the v3
 * begin/append, both [op, n, (kind, present, crc32 LE) x n]
 * (<=42 entries per frame; a full manifest exceeds the
 * 256 B proto payload, so append batches to the active
 * session of the same version). Chunk [1, kind, idx, data]
 * and commit [2, kind] then use the session's numbering,
 * so an old backup restores into the same bank slots it
 * came from. Commit validates staged CRC32 against the
 * manifest AND the record format (magic/version/internal
 * CRC/field ranges; NAM parts must name their own
 * capture/chunk with a sane total/data_len) before any
 * write, then appends to the journal (atomic per record:
 * power loss leaves old or new, never torn) and reloads
 * affected state; 3 end -> [3, committed count].
 * Corrupt/CRC-mismatched records are rejected with ERROR
 * and nothing is written for them; earlier commits stay
 * (per-record atomicity).
 * NAM reload on commit: the library is rescanned; a commit
 * that does not touch the active capture leaves the
 * sounding model alone. A commit touching the active
 * capture (its parts, or meta naming a new active) reloads
 * that capture like select does -- dedicated/in-chain
 * switch off for staging and the sounding mode is restored
 * after. While a capture set is still incomplete/torn the
 * load fails and the previous RAM model keeps sounding in
 * the restored mode (never a torn model); the final part
 * (or a later meta) completes the set and the new capture
 * takes over. A definitive clear (chunk-0 tombstone for
 * the active capture, or meta active=0xFF) switches NAM
 * off and drops the resident model.
 * Restoring an absent record (present=0) is a reported
 * skip (status 1) for every kind: the journal has no
 * tombstone for presets/config, and an absent NAM part or
 * meta must not erase a stored capture or the active
 * selection -- clearing NAM goes through the stored
 * tombstone/meta records above, never through absence. */
/* Record count / mask size per wire version. */
static uint8_t backup_records_for(uint8_t version)
{
    return version == 1 ? 43 :
           version == 2 ? FLIP_BACKUP_RECORDS_V2 :
                          FLIP_BACKUP_RECORDS;
}
/* Request version byte at payload[at]: absent = v3 (the
 * current numbering), explicit 1/2/3 as named, else -1. */
static int backup_version(const flip_proto_msg_t *msg, uint8_t at)
{
    if (msg->len <= at) return 3;
    uint8_t v = msg->payload[at];
    return v >= 1 && v <= 3 ? v : -1;
}
/* Map a wire kind to canonical; -1 when out of range. */
static int backup_kind_canonical(uint8_t kind, uint8_t version)
{
    if (version == 1) {
        if (kind < 40) return kind;
        if (kind <= 42)
            return FLIP_USER_PRESET_COUNT + (kind - 40);
        return -1;
    }
    return kind < backup_records_for(version) ? kind : -1;
}
static uint8_t backup_slot(uint8_t kind)
{
    if (kind < FLIP_USER_PRESET_COUNT) return kind;
    switch (kind) {
    case FLIP_BACKUP_KIND_GLOBAL_EQ:
        return (uint8_t)FLIP_BANK_SLOT_GLOBAL_EQ;
    case FLIP_BACKUP_KIND_SETLIST:
        return (uint8_t)FLIP_BANK_SLOT_SETLIST;
    case FLIP_BACKUP_KIND_FOOTSWITCH:
        return (uint8_t)FLIP_BANK_SLOT_FOOTSWITCH;
    case FLIP_BACKUP_KIND_IR:
        return (uint8_t)FLIP_BANK_SLOT_IR;
    case FLIP_BACKUP_KIND_LOOPER:
        return (uint8_t)FLIP_BANK_SLOT_LOOPER;
    case FLIP_BACKUP_KIND_DRUM:
        return (uint8_t)FLIP_BANK_SLOT_DRUM;
    case FLIP_BACKUP_KIND_KEYS:
        return (uint8_t)FLIP_BANK_SLOT_KEYS;
    case FLIP_BACKUP_KIND_NAM_META:
        return (uint8_t)FLIP_BANK_SLOT_NAM_META;
    default: { /* NAM part: captures 0..5 x chunks 0..5 */
        uint8_t part = (uint8_t)(kind - FLIP_BACKUP_KIND_NAM_PART0);
        return (uint8_t)(nam_lib_base[part / FLIP_NAM_CHUNKS] +
                         part % FLIP_NAM_CHUNKS);
    }
    }
}
static bool record_validate(uint8_t kind, const uint8_t *buf)
{
    if (kind < FLIP_USER_PRESET_COUNT)
        return flip_preset_deserialize(&preset_data, buf,
                                       FLIP_PRESET_SERIAL_SIZE) == 0;
    if (kind == FLIP_BACKUP_KIND_GLOBAL_EQ) {
        flip_global_eq_t eq;
        return global_eq_parse(buf, &eq);
    }
    if (kind == FLIP_BACKUP_KIND_SETLIST) {
        uint8_t count, pos, entries[FLIP_SETLIST_MAX];
        return setlist_parse(buf, &count, &pos, entries);
    }
    if (kind == FLIP_BACKUP_KIND_IR)
        return ir_parse(buf, NULL, NULL);
    if (kind == FLIP_BACKUP_KIND_LOOPER)
        return looper_parse(buf);
    if (kind == FLIP_BACKUP_KIND_DRUM)
        return drum_parse(buf);
    if (kind == FLIP_BACKUP_KIND_KEYS)
        return keys_parse(buf);
    if (kind == FLIP_BACKUP_KIND_NAM_META)
        return nam_meta_parse(buf, NULL);
    if (kind >= FLIP_BACKUP_KIND_NAM_PART0) {
        uint8_t part = (uint8_t)(kind - FLIP_BACKUP_KIND_NAM_PART0);
        return nam_part_parse(buf,
                              (uint8_t)(part / FLIP_NAM_CHUNKS),
                              (uint8_t)(part % FLIP_NAM_CHUNKS));
    }
    flip_footswitch_t cfg;
    return footswitch_parse(buf, &cfg);
}
/* Fill buf with canonical record kind; returns present 0/1/2. */
static uint8_t backup_record(uint8_t kind, uint8_t *buf)
{
    if (bank_open &&
        flip_bank_read(&bank, backup_slot(kind), buf,
                       FLIP_PRESET_SERIAL_SIZE) ==
            FLIP_PRESET_SERIAL_SIZE)
        return record_validate(kind, buf) ? 1 : 2;
    if (kind < FLIP_USER_PRESET_COUNT ||
        kind == FLIP_BACKUP_KIND_IR ||
        kind >= FLIP_BACKUP_KIND_NAM_META)
        return 0; /* never saved/committed: honestly absent
                     (NAM meta/parts included -- absence must
                     never read as a clear on restore) */
    /* Global/config kinds serialize their live state. */
    if (kind == FLIP_BACKUP_KIND_GLOBAL_EQ)
        global_eq_serialize(flip_fx_global_eq(&flip_fx), buf);
    else if (kind == FLIP_BACKUP_KIND_SETLIST)
        setlist_serialize(buf);
    else if (kind == FLIP_BACKUP_KIND_LOOPER)
        looper_serialize(buf);
    else if (kind == FLIP_BACKUP_KIND_DRUM)
        drum_serialize(buf);
    else if (kind == FLIP_BACKUP_KIND_KEYS)
        keys_serialize(buf);
    else
        footswitch_serialize(&footswitch_cfg, buf);
    return 1;
}
static int editor_backup(const flip_proto_msg_t *msg,
                         uint8_t *out, uint32_t out_cap)
{
    if (msg->len < 1) return -1;
    switch (msg->payload[0]) {
    case 0: { /* manifest (v3 default, v1/v2 on request) */
        int version = backup_version(msg, 1);
        if (version < 0) return -1;
        uint8_t records = backup_records_for((uint8_t)version);
        uint8_t mask = (uint8_t)((records + 7) / 8);
        if (out_cap < 5u + mask) return -1;
        out[0] = 0; out[1] = (uint8_t)version;
        out[2] = records;
        out[3] = FLIP_BACKUP_CHUNK;
        out[4] = FLIP_BACKUP_CHUNKS;
        memset(out + 5, 0, mask);
        for (uint8_t wire = 0; wire < records; wire++) {
            int kind = backup_kind_canonical(wire,
                                             (uint8_t)version);
            if (kind >= 0 &&
                backup_record((uint8_t)kind, serial_buf) != 0)
                out[5 + wire / 8] |= (uint8_t)(1u << (wire % 8));
        }
        return 5 + mask;
    }
    case 1: { /* info; optional trailing version byte */
        if (msg->len < 2 || out_cap < 9) return -1;
        int version = backup_version(msg, 2);
        if (version < 0) return -1;
        int kind = backup_kind_canonical(msg->payload[1],
                                         (uint8_t)version);
        if (kind < 0) return -1;
        uint8_t present = backup_record((uint8_t)kind, serial_buf);
        out[0] = 1; out[1] = msg->payload[1]; out[2] = present;
        rec_put32(out + 3, present ? flip_crc32(serial_buf,
                                   FLIP_PRESET_SERIAL_SIZE) : 0);
        put_u16le(out + 7, present ? FLIP_PRESET_SERIAL_SIZE : 0);
        return 9;
    }
    case 2: { /* chunk; optional trailing version byte */
        if (msg->len < 3 || msg->payload[2] >= FLIP_BACKUP_CHUNKS)
            return -1;
        int version = backup_version(msg, 3);
        if (version < 0) return -1;
        int kind = backup_kind_canonical(msg->payload[1],
                                         (uint8_t)version);
        if (kind < 0) return -1;
        uint8_t idx = msg->payload[2];
        uint8_t present = backup_record((uint8_t)kind, serial_buf);
        if (out_cap < 4u + (present ? FLIP_BACKUP_CHUNK : 0u))
            return -1;
        out[0] = 2; out[1] = msg->payload[1]; out[2] = idx;
        out[3] = present;
        if (!present) return 4;
        memcpy(out + 4, serial_buf + idx * FLIP_BACKUP_CHUNK,
               FLIP_BACKUP_CHUNK);
        return 4 + FLIP_BACKUP_CHUNK;
    }
    default: return -1;
    }
}
static int restore_find(uint8_t kind)
{
    for (int i = 0; i < restore_session.count; i++)
        if (restore_session.kind[i] == kind) return i;
    return -1;
}
/* Post-commit NAM reload (see the protocol comment above):
 * rescan, and only disturb the sounding model when the
 * committed meta/part touches the previous or the newly
 * desired active capture. prev_active/was_* are captured
 * before the journal write; tombstone says the committed
 * record itself was a chunk-0 clear. */
static void nam_restore_reload(uint8_t kind, uint8_t prev_active,
                               bool was_dedicated, bool was_inchain,
                               bool tombstone)
{
    nam_lib_scan();
    /* Desired active: the meta record's raw byte when one is
     * stored (scan hides it while that capture is absent,
     * e.g. meta restored before its parts), else the legacy
     * scan result. */
    uint8_t desired = nam_lib_active;
    if (bank_open &&
        flip_bank_read(&bank, FLIP_BANK_SLOT_NAM_META, serial_buf,
                       sizeof(serial_buf)) ==
            FLIP_PRESET_SERIAL_SIZE) {
        uint8_t raw;
        if (nam_meta_parse(serial_buf, &raw)) desired = raw;
    }
    bool is_meta = kind == FLIP_BACKUP_KIND_NAM_META;
    uint8_t capture = is_meta ? 0xFFu
        : (uint8_t)((kind - FLIP_BACKUP_KIND_NAM_PART0) /
                    FLIP_NAM_CHUNKS);
    bool touches = is_meta ? desired != prev_active
                           : capture == prev_active ||
                                 capture == desired;
    if (!touches) return; /* sounding model untouched */
    if (desired < FLIP_NAM_LIB_COUNT &&
        nam_lib[desired].present && !tombstone) {
        /* Reload like select: staging switches the sounding
         * mode off, then it is restored either way -- on a
         * torn/incomplete set the previous RAM model (still
         * resident) sounds again, never the torn capture. */
        (void)nam_lib_load_capture(desired);
        if (was_dedicated) (void)flip_nam_set_dedicated(true);
        else if (was_inchain) (void)flip_nam_set_inchain(true);
        return;
    }
    if (tombstone || (is_meta && desired == 0xFFu))
        flip_nam_clear(); /* definitive clear: off, no model */
    /* Else intermediate (meta naming a capture whose parts
     * have not landed yet): keep the previous model/mode;
     * the completing part commit reloads the new capture. */
}
static int editor_restore(const flip_proto_msg_t *msg,
                          uint8_t *out, uint32_t out_cap)
{
    if (msg->len < 1 || out_cap < 4) return -1;
    switch (msg->payload[0]) {
    case 0: case 4: case 5: case 6: case 7: {
        /* begin v1 (0) / v2 (4) / v3 (6), append v2 (5) / v3 (7) */
        bool append = msg->payload[0] == 5 || msg->payload[0] == 7;
        uint8_t version = msg->payload[0] == 0 ? 1 :
                          msg->payload[0] <= 5 ? 2 : 3;
        if (msg->len < 2) return -1;
        if (append && (!restore_session.active ||
                       restore_session.version != version))
            return -1;
        if (!append && set_preset_session.active)
            return -1; /* shared staging buffer (see SET_PRESET) */
        uint8_t n = msg->payload[1];
        uint32_t entry = version == 1 ? 5u : 6u;
        uint8_t base = append ? restore_session.count : 0;
        if (n < 1 || base + n > backup_records_for(version) ||
            msg->len < 2u + entry * n)
            return -1;
        if (!append)
            memset(&restore_session, 0, sizeof(restore_session));
        else
            restore_session.count = base;
        for (uint8_t i = 0; i < n; i++) {
            const uint8_t *e = msg->payload + 2 + entry * i;
            uint8_t wire, present;
            uint32_t crc;
            if (version == 1) {
                wire = (uint8_t)(e[0] & 0x3Fu);
                present = (uint8_t)(e[0] >> 6);
                crc = rec_get32(e + 1);
            } else {
                wire = e[0]; present = e[1];
                crc = rec_get32(e + 2);
            }
            int kind = backup_kind_canonical(wire, version);
            if (kind < 0 || present > 2 ||
                restore_find((uint8_t)kind) >= 0) {
                restore_session.active = false;
                return -1;
            }
            restore_session.kind[base + i] = (uint8_t)kind;
            restore_session.present[base + i] = present;
            restore_session.crc[base + i] = crc;
            restore_session.count = (uint8_t)(base + i + 1);
        }
        restore_session.active = true;
        restore_session.version = version;
        if (!append) restore_session.stage_kind = 0xFF;
        out[0] = msg->payload[0];
        out[1] = append ? restore_session.count : n;
        return 2;
    }
    case 1: { /* chunk into the staging record */
        if (!restore_session.active || msg->len < 3)
            return -1;
        int kind = backup_kind_canonical(msg->payload[1],
                                         restore_session.version);
        uint8_t idx = msg->payload[2];
        if (kind < 0) return -1;
        int at = restore_find((uint8_t)kind);
        if (at < 0 || restore_session.present[at] == 0 ||
            idx >= FLIP_BACKUP_CHUNKS ||
            msg->len < 3u + FLIP_BACKUP_CHUNK)
            return -1;
        if (restore_session.stage_kind != (uint8_t)kind) {
            restore_session.stage_kind = (uint8_t)kind;
            restore_session.stage_mask = 0;
        }
        memcpy(restore_stage + idx * FLIP_BACKUP_CHUNK,
               msg->payload + 3, FLIP_BACKUP_CHUNK);
        restore_session.stage_mask |= (uint8_t)(1u << idx);
        out[0] = 1; out[1] = msg->payload[1]; out[2] = idx;
        out[3] = restore_session.stage_mask;
        return 4;
    }
    case 2: { /* commit: validate everything, then write */
        if (!restore_session.active || msg->len < 2) return -1;
        int kind = backup_kind_canonical(msg->payload[1],
                                         restore_session.version);
        if (kind < 0) return -1;
        int at = restore_find((uint8_t)kind);
        if (at < 0) return -1;
        out[0] = 2; out[1] = msg->payload[1];
        if (restore_session.present[at] == 0) {
            out[2] = 1; /* skipped: no tombstone (see above) */
            return 3;
        }
        if (restore_session.stage_kind != (uint8_t)kind ||
            restore_session.stage_mask !=
                (uint8_t)((1u << FLIP_BACKUP_CHUNKS) - 1u) ||
            flip_crc32(restore_stage, FLIP_PRESET_SERIAL_SIZE) !=
                restore_session.crc[at] ||
            !record_validate((uint8_t)kind, restore_stage) ||
            !bank_open)
            return -1; /* rejected before any write */
        /* NAM reload needs the pre-write active/mode. */
        bool is_nam = kind >= FLIP_BACKUP_KIND_NAM_META;
        uint8_t prev_active = 0xFFu;
        bool was_dedicated = false, was_inchain = false;
        bool tombstone = false;
        if (is_nam) {
            nam_lib_scan();
            prev_active = nam_lib_active;
            was_dedicated = flip_nam_dedicated();
            was_inchain = flip_nam_inchain();
            tombstone = kind >= FLIP_BACKUP_KIND_NAM_PART0 &&
                (kind - FLIP_BACKUP_KIND_NAM_PART0) %
                        FLIP_NAM_CHUNKS == 0 &&
                restore_stage[8] == 0 && restore_stage[9] == 0;
        }
        if (flip_bank_write(&bank, backup_slot((uint8_t)kind),
                            restore_stage,
                            FLIP_PRESET_SERIAL_SIZE) != 0)
            return -1;
        restore_session.committed[at] = true;
        restore_session.stage_kind = 0xFF;
        restore_session.stage_mask = 0;
        if (kind < FLIP_USER_PRESET_COUNT) {
            if (kind == flip_preset_slot)
                load_preset_internal((uint8_t)kind);
        } else if (kind == FLIP_BACKUP_KIND_GLOBAL_EQ)
            global_eq_load();
        else if (kind == FLIP_BACKUP_KIND_SETLIST)
            setlist_load();
        else if (kind == FLIP_BACKUP_KIND_FOOTSWITCH)
            footswitch_load();
        else if (kind == FLIP_BACKUP_KIND_IR)
            /* Reload (or clear) the live IR from the record
             * just committed; a staged IR upload is dropped. */
            ir_load();
        else if (kind == FLIP_BACKUP_KIND_LOOPER)
            looper_load();
        else if (kind == FLIP_BACKUP_KIND_DRUM)
            drum_load();
        else if (kind == FLIP_BACKUP_KIND_KEYS)
            keys_load();
        else /* NAM meta/part */
            nam_restore_reload((uint8_t)kind, prev_active,
                               was_dedicated, was_inchain,
                               tombstone);
        out[2] = 0;
        return 3;
    }
    case 3: { /* end/abort */
        uint8_t done = 0;
        bool nam_touched = false;
        for (int i = 0; i < restore_session.count; i++)
            if (restore_session.committed[i]) {
                done++;
                if (restore_session.kind[i] >=
                    FLIP_BACKUP_KIND_NAM_META)
                    nam_touched = true;
            }
        /* Listing/active back to bank truth (a torn set
         * lists by its header; loading it still fails safe). */
        if (nam_touched && restore_session.active)
            nam_lib_scan();
        restore_session.active = false;
        out[0] = 3; out[1] = done;
        return 2;
    }
    default: return -1;
    }
}
/* ---- Editor SET_PRESET (FLIP_CMD_SET_PRESET) ----
 * Writes one whole preset record (the 768 B schema serialization,
 * scenes and side B included) to a user slot 0..79, chunked like
 * restore because the proto payload caps at 256 B:
 *   begin  [0, slot, crc32 LE of the 768 B record] -> [0, slot]
 *   chunk  [1, slot, idx 0..5, 128 B]              -> [1, slot, idx, mask]
 *   commit [2, slot]                               -> [2, slot, 0]
 *   abort  [3]                                     -> [3]
 * Commit validates the full chunk mask, the declared CRC32 and
 * the preset schema before any write, then appends to the bank
 * journal (atomic vs power loss: old or new preset, never torn).
 * Writing the resident slot reloads it at once, discarding
 * unsaved edits (explicit editor action, like SELECT_PRESET);
 * writing another slot leaves the live preset untouched. Spare
 * and reserved slots are not writable here. Staging shares
 * restore_stage with RESTORE; the two sessions exclude each
 * other instead of clobbering. */
static int editor_set_preset(const flip_proto_msg_t *msg,
                             uint8_t *out, uint32_t out_cap)
{
    if (msg->len < 1 || out_cap < 4) return -1;
    switch (msg->payload[0]) {
    case 0: { /* begin */
        if (msg->len < 6 || msg->payload[1] >= FLIP_USER_PRESET_COUNT ||
            restore_session.active)
            return -1;
        set_preset_session.active = true;
        set_preset_session.slot = msg->payload[1];
        set_preset_session.mask = 0;
        set_preset_session.crc = rec_get32(msg->payload + 2);
        out[0] = 0; out[1] = set_preset_session.slot;
        return 2;
    }
    case 1: { /* chunk */
        if (!set_preset_session.active || msg->len < 3 ||
            msg->payload[1] != set_preset_session.slot ||
            msg->payload[2] >= FLIP_BACKUP_CHUNKS ||
            msg->len < 3u + FLIP_BACKUP_CHUNK)
            return -1;
        uint8_t idx = msg->payload[2];
        memcpy(restore_stage + idx * FLIP_BACKUP_CHUNK,
               msg->payload + 3, FLIP_BACKUP_CHUNK);
        set_preset_session.mask |= (uint8_t)(1u << idx);
        out[0] = 1; out[1] = set_preset_session.slot;
        out[2] = idx; out[3] = set_preset_session.mask;
        return 4;
    }
    case 2: { /* commit: validate everything, then write */
        if (!set_preset_session.active || msg->len < 2 ||
            msg->payload[1] != set_preset_session.slot ||
            set_preset_session.mask !=
                (uint8_t)((1u << FLIP_BACKUP_CHUNKS) - 1u) ||
            flip_crc32(restore_stage, FLIP_PRESET_SERIAL_SIZE) !=
                set_preset_session.crc ||
            flip_preset_deserialize(&preset_data, restore_stage,
                                    FLIP_PRESET_SERIAL_SIZE) != 0 ||
            !bank_open)
            return -1; /* rejected before any write */
        uint8_t slot = set_preset_session.slot;
        if (flip_bank_write(&bank, slot, restore_stage,
                            FLIP_PRESET_SERIAL_SIZE) != 0)
            return -1; /* power-cut/fault: old record readable */
        set_preset_session.active = false;
        if (slot == flip_preset_slot)
            load_preset_internal(slot);
        out[0] = 2; out[1] = slot; out[2] = 0;
        return 3;
    }
    case 3: /* abort */
        set_preset_session.active = false;
        out[0] = 3;
        return 1;
    default: return -1;
    }
}
/* NAM status payload (44 B, flip_app.h). */
static int nam_status_payload(uint8_t *out, uint32_t out_cap)
{
    if (out_cap < 44u) return -1;
    const flip_nam_status_t *st = flip_nam_status();
    out[0] = st->dedicated ? 1 : 0;
    out[1] = st->loaded ? 1 : 0;
    out[2] = st->synthetic ? 1 : 0;
    out[3] = st->persisted ? 1 : 0;
    put_u16le(out + 4, st->input_gain_pct);
    put_u16le(out + 6, st->output_gain_pct);
    put_i32le(out + 8, (int32_t)st->sample_rate);
    memset(out + 12, 0, FLIP_NAM_NAME_LEN);
    memcpy(out + 12, st->name, strlen(st->name));
    put_i32le(out + 36, (int32_t)st->samples);
    out[40] = st->inchain ? 1 : 0; /* appended; old editors ignore */
    out[41] = FLIP_NAM_LIB_COUNT;
    out[42] = nam_lib_active;
    out[43] = 0;
    for (uint8_t idx = 0; idx < FLIP_NAM_LIB_COUNT; idx++)
        if (nam_lib[idx].present) out[43] |= (uint8_t)(1u << idx);
    return 44;
}

/* Looper editor status payload (GET_LOOP / SET_LOOP reply,
 * 32 B): [state, mode, quant, pending, speed, reverse, undo,
 * redo, bpm u16, sig, rsvd, stored_samples u32, length_ms
 * u32, max_ms u32, bars_x100 u16, pos_pct, rsvd,
 * audio_crc32 u32]. SET_LOOP payload [subop, value u32 LE]:
 * 0 transport, 1 stop/clear, 2 undo, 3 redo, 4 clear,
 * 5 mode, 6 quant, 7 speed, 8 reverse, 9 bpm, 10 sig,
 * 11 import begin (value=mode), 12 import commit
 * (payload [12, stored_samples u32, crc32 u32]).
 * LOOP_CHUNK payload: download [0, offset u32, count u8] ->
 * [offset u32, count u8, stored mu-law bytes...]; upload
 * [1, offset u32, count u8, bytes...] -> [offset u32, count].
 * Config SETs save metadata at once; transport/undo/redo
 * debounce like the panel. See docs/looper.md. */
static int looper_status_payload(uint8_t *out, uint32_t out_cap)
{
    if (out_cap < 32) return -1;
    flip_looper_status_t st;
    flip_looper_status(&st);
    memset(out, 0, 32);
    out[0] = (uint8_t)st.state;
    out[1] = (uint8_t)st.mode;
    out[2] = (uint8_t)st.quant;
    out[3] = (uint8_t)st.pending;
    out[4] = st.speed_pct;
    out[5] = st.reverse ? 1 : 0;
    out[6] = st.undo_available ? 1 : 0;
    out[7] = st.redo_available ? 1 : 0;
    put_u16le(out + 8, st.bpm);
    out[10] = st.sig;
    put_i32le(out + 12, (int32_t)st.stored_samples);
    put_i32le(out + 16, (int32_t)st.length_ms);
    put_i32le(out + 20, (int32_t)st.max_ms);
    put_u16le(out + 24, (uint16_t)st.bars_x100);
    out[26] = (uint8_t)st.pos_pct;
    put_i32le(out + 28, (int32_t)flip_looper_audio_crc32());
    return 32;
}

/* GET_MORPH / SET_MORPH reply (28 B, flip_proto.h): the
 * original 11 B position/settings, then the block-3 appends
 * (block mask/amounts, scene targets, active scene). */
static int morph_status_payload(uint8_t *out, uint32_t out_cap)
{
    if (out_cap < 28) return -1;
    put_u16le(out, (uint16_t)flip_app_morph_permille());
    put_u16le(out + 2, (uint16_t)flip_app_morph_target_permille());
    out[4] = flip_app_morph_mode();
    out[5] = footswitch_cfg.morph_cc;
    put_u16le(out + 6, footswitch_cfg.morph_ramp_ms);
    out[8] = footswitch_cfg.morph_auto_bars;
    put_u16le(out + 9, midi_clock.locked ? midi_clock.bpm
                                         : ui_stub.metro_bpm);
    put_u16le(out + 11, morph_cfg.block_mask);
    memcpy(out + 13, morph_cfg.amount, FLIP_MORPH_BLOCK_COUNT);
    memcpy(out + 22, morph_cfg.scene_target_pct, FLIP_SCENE_COUNT);
    out[26] = morph_cfg.scene_target_enabled;
    out[27] = flip_app_scene_active();
    return 28;
}

/* Drum editor status payload (GET_DRUM / SET_DRUM reply, 16 B):
 * [playing, armed, pattern, level, swing, fill, step, sig,
 * bpm u16, bar u32, pattern_count, rsvd]. SET_DRUM payload
 * [subop, value u16]: 0 toggle, 1 playing on/off, 2 pattern,
 * 3 level, 4 swing, 5 fill, 6 bpm, 7 sig. Config SETs save
 * slot 93 at once (bpm/sig also mirror the metronome and save
 * the looper tempo record, like SET_LOOP 9/10). See
 * docs/drums.md. */
static int drum_status_payload(uint8_t *out, uint32_t out_cap)
{
    if (out_cap < 16) return -1;
    flip_drum_status_t st;
    flip_drum_status(&st);
    memset(out, 0, 16);
    out[0] = st.playing ? 1 : 0;
    out[1] = st.armed ? 1 : 0;
    out[2] = st.pattern;
    out[3] = st.level;
    out[4] = st.swing;
    out[5] = st.fill ? 1 : 0;
    out[6] = st.step;
    out[7] = st.sig;
    put_u16le(out + 8, st.bpm);
    put_i32le(out + 10, (int32_t)st.bar);
    out[14] = FLIP_DRUM_PATTERN_COUNT;
    return 16;
}

/* KEYS editor status payload (GET_KEYS / SET_KEYS reply, 22 B;
 * first 18 B are the legacy layout):
 * [timbre_a, timbre_b, mode, split, balance, level, arp_on,
 * arp_mode, arp_div, arp_gate, arp_oct, active, held,
 * arp_step, bpm u16, arp_note (255 = none), arp_steps,
 * dedicated, auto_enter, entry_source, controllers mask].
 * SET_KEYS payload [subop, value u16]: 0 timbre_a, 1 timbre_b,
 * 2 mode, 3 split, 4 balance, 5 level, 6 arp_on, 7 arp_mode,
 * 8 arp_div, 9 arp_gate, 10 arp_oct, 11 bpm (mirrors the
 * metronome + looper tempo record), 12 arp toggle,
 * 13 next timbre A, 14 dedicated on/off (runtime),
 * 15 auto_enter on/off. Config SETs save slot 94 at once.
 * See docs/keys.md. */
static int keys_status_payload(uint8_t *out, uint32_t out_cap)
{
    if (out_cap < 22) return -1;
    const flip_keys_config_t *c = flip_keys_config();
    flip_keys_status_t st;
    flip_keys_status(&st);
    memset(out, 0, 22);
    out[0] = c->timbre_a;
    out[1] = c->timbre_b;
    out[2] = c->mode;
    out[3] = c->split_note;
    out[4] = c->balance;
    out[5] = c->level;
    out[6] = c->arp_on;
    out[7] = c->arp_mode;
    out[8] = c->arp_div;
    out[9] = c->arp_gate;
    out[10] = c->arp_oct;
    out[11] = st.active;
    out[12] = st.held;
    out[13] = st.arp_step;
    put_u16le(out + 14, st.bpm);
    out[16] = st.arp_note < 0 ? 255 : (uint8_t)st.arp_note;
    out[17] = st.arp_steps;
    {
        flip_keys_mode_status_t ms;
        flip_app_keys_mode_status(&ms);
        out[18] = ms.dedicated ? 1 : 0;
        out[19] = ms.auto_enter ? 1 : 0;
        out[20] = ms.source;
        out[21] = ms.controllers;
    }
    return 22;
}

/* Footswitch editor payload (51 B current, flip_proto.h):
 * legacy 19 B prefix + double_action[4] + switch_cc[4] +
 * learn 8 x (cc, pid u16 LE). */
/* GET_PEDALBOARD payload (40 B, flip_app.h): layout + heard
 * LED masks (morph-live) + per-slot model IDs. */
static int pedalboard_payload(uint8_t *out, uint32_t out_cap)
{
    if (out_cap < 40) return -1;
    memcpy(out, pedalboard_cfg.slot_target, FLIP_PEDAL_SLOTS);
    memcpy(out + 16, pedalboard_cfg.fs_slot, FLIP_PEDAL_FS_COUNT);
    put_u16le(out + 20,
              flip_pedalboard_on_mask(&pedalboard_cfg, &morph_live));
    put_u16le(out + 22, flip_pedalboard_audible_mask(
                            &pedalboard_cfg, &morph_live));
    for (int i = 0; i < FLIP_PEDAL_SLOTS; i++)
        out[24 + i] = flip_pedalboard_model_id(
            &current_preset.fx, pedalboard_cfg.slot_target[i]);
    return 40;
}
static int footswitch_payload(uint8_t *out)
{
    memcpy(out, footswitch_cfg.action, FLIP_FOOTSWITCH_COUNT);
    out[4] = footswitch_cfg.expr_cc;
    put_u16le(out + 5, footswitch_cfg.expr_pid);
    memcpy(out + 7, footswitch_cfg.hold_action,
           FLIP_FOOTSWITCH_COUNT);
    out[11] = footswitch_cfg.expr_min;
    out[12] = footswitch_cfg.expr_max;
    out[13] = footswitch_cfg.expr_curve;
    out[14] = 0;
    out[15] = footswitch_cfg.morph_cc;
    put_u16le(out + 16, footswitch_cfg.morph_ramp_ms);
    out[18] = footswitch_cfg.morph_auto_bars;
    memcpy(out + 19, footswitch_cfg.double_action,
           FLIP_FOOTSWITCH_COUNT);
    memcpy(out + 23, footswitch_cfg.switch_cc,
           FLIP_FOOTSWITCH_COUNT);
    for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++) {
        out[27 + 3 * i] = footswitch_cfg.learn_cc[i];
        put_u16le(out + 28 + 3 * i, footswitch_cfg.learn_pid[i]);
    }
    return 51;
}
int flip_app_editor_handle(const flip_proto_msg_t *msg,
                           uint8_t *resp_cmd,
                           uint8_t *out, uint32_t out_cap)
{
    if (!msg || !resp_cmd || !out || out_cap < 8) return -1;
    flip_tlm_counter_add(FLIP_TLM_CTR_EDITOR_CMDS, 1);
    if (msg->cmd >= FLIP_CMD_TLM_INFO &&
        msg->cmd <= FLIP_CMD_TLM_REGION_LIST) {
        int n = flip_tlm_handle(msg, resp_cmd, out, out_cap);
        if (n > 0 && *resp_cmd == FLIP_CMD_ERROR)
            flip_tlm_counter_add(FLIP_TLM_CTR_EDITOR_ERRORS, 1);
        return n;
    }
    *resp_cmd = FLIP_CMD_RESPONSE;
    switch (msg->cmd) {
    case FLIP_CMD_PING:
        out[0] = FLIP_PROTO_VERSION;
        out[1] = flip_preset_slot;
        put_u16le(out + 2, FLIP_PID_COUNT);
        /* irLen u16 (256 taps no longer fits a byte); older
         * editors read the low byte and see len mod 256. */
        put_u16le(out + 4, flip_fx_ir_len(&flip_fx));
        return 6;
    case FLIP_CMD_GET_PARAM: {
        if (msg->len < 2) break;
        uint16_t pid = get_u16le(msg->payload);
        int32_t v;
        if (flip_param_get(&current_preset.fx, pid, &v) != 0) break;
        put_u16le(out, pid); put_i32le(out + 2, v);
        return 6;
    }
    case FLIP_CMD_SET_PARAM: {
        if (msg->len < 6) break;
        uint16_t pid = get_u16le(msg->payload);
        if (!flip_param_meta(pid)) break;
        apply_param_pid(pid, get_i32le(msg->payload + 2));
        int32_t v = 0;
        (void)flip_param_get(&current_preset.fx, pid, &v);
        put_u16le(out, pid); put_i32le(out + 2, v);
        return 6;
    }
    case FLIP_CMD_GET_PRESET:
        /* [slot, name 16, enabled, cab_model, dirty,
         *  active scene, scene-enabled mask, morph permille
         *  u16 LE, morph mode] (appended bytes; older editors
         *  read the first 20/22). */
        if (out_cap < 25) return -1;
        out[0] = flip_preset_slot;
        memcpy(out + 1, current_preset.name, FLIP_PRESET_NAME_LEN);
        out[17] = current_preset.fx.enabled;
        out[18] = current_preset.fx.cab_model;
        out[19] = preset_dirty ? 1 : 0;
        out[20] = flip_app_scene_active();
        out[21] = 0;
        for (int i = 0; i < FLIP_SCENE_COUNT; i++)
            if (scene_enabled[i]) out[21] |= (uint8_t)(1u << i);
        put_u16le(out + 22, (uint16_t)flip_app_morph_permille());
        out[24] = flip_app_morph_mode();
        return 25;
    case FLIP_CMD_SELECT_PRESET:
        if (msg->len < 1) break;
        flip_app_load_preset(msg->payload[0]);
        out[0] = flip_preset_slot;
        return 1;
    case FLIP_CMD_SET_PRESET: {
        int r = editor_set_preset(msg, out, out_cap);
        if (r < 0) break;
        return r;
    }
    case FLIP_CMD_GET_GLOBAL_EQ: {
        const flip_global_eq_t *eq = flip_app_global_eq();
        out[0] = eq->enabled ? 1 : 0;
        for (int b = 0; b < FLIP_GEQ_BANDS; b++)
            out[1 + b] = (uint8_t)eq->gain_x2[b];
        return 1 + FLIP_GEQ_BANDS;
    }
    case FLIP_CMD_SET_GLOBAL_EQ: {
        if (msg->len < 1 + FLIP_GEQ_BANDS) break;
        flip_global_eq_t eq;
        eq.enabled = msg->payload[0] != 0;
        for (int b = 0; b < FLIP_GEQ_BANDS; b++)
            eq.gain_x2[b] = (int8_t)msg->payload[1 + b];
        flip_app_set_global_eq(&eq, true); /* explicit: save now */
        const flip_global_eq_t *now = flip_app_global_eq();
        out[0] = now->enabled ? 1 : 0;
        for (int b = 0; b < FLIP_GEQ_BANDS; b++)
            out[1 + b] = (uint8_t)now->gain_x2[b];
        return 1 + FLIP_GEQ_BANDS;
    }
    case FLIP_CMD_GET_SETLIST: {
        out[0] = setlist.count;
        out[1] = setlist.pos;
        out[2] = setlist.active ? 1 : 0;
        memcpy(out + 3, setlist.entries, setlist.count);
        return 3 + setlist.count;
    }
    case FLIP_CMD_SET_SETLIST: {
        if (msg->len < 2 ||
            flip_app_setlist_set(msg->payload + 1, msg->payload[0],
                                 true) != 0)
            break;
        out[0] = setlist.count;
        out[1] = setlist.pos;
        out[2] = setlist.active ? 1 : 0;
        memcpy(out + 3, setlist.entries, setlist.count);
        return 3 + setlist.count;
    }
    case FLIP_CMD_SETLIST_STEP: {
        if (msg->len < 1) break;
        flip_app_setlist_step((int8_t)msg->payload[0] < 0 ? -1 : 1);
        out[0] = setlist.pos;
        out[1] = flip_preset_slot;
        return 2;
    }
    case FLIP_CMD_GET_FOOTSWITCH:
        return footswitch_payload(out);
    case FLIP_CMD_SET_FOOTSWITCH: {
        if (msg->len < 7) break;
        flip_footswitch_t cfg = footswitch_cfg; /* legacy forms
            keep the fields they do not carry */
        memcpy(cfg.action, msg->payload, FLIP_FOOTSWITCH_COUNT);
        cfg.expr_cc = msg->payload[4];
        cfg.expr_pid = get_u16le(msg->payload + 5);
        if (msg->len >= 15) {
            memcpy(cfg.hold_action, msg->payload + 7,
                   FLIP_FOOTSWITCH_COUNT);
            cfg.expr_min = msg->payload[11];
            cfg.expr_max = msg->payload[12];
            cfg.expr_curve = msg->payload[13];
        }
        if (msg->len >= 19) {
            cfg.morph_cc = msg->payload[15];
            cfg.morph_ramp_ms = get_u16le(msg->payload + 16);
            cfg.morph_auto_bars = msg->payload[18];
        }
        if (msg->len >= 27) {
            memcpy(cfg.double_action, msg->payload + 19,
                   FLIP_FOOTSWITCH_COUNT);
            memcpy(cfg.switch_cc, msg->payload + 23,
                   FLIP_FOOTSWITCH_COUNT);
        }
        if (msg->len >= 51) {
            for (int i = 0; i < FLIP_MIDI_LEARN_SLOTS; i++) {
                cfg.learn_cc[i] = msg->payload[27 + 3 * i];
                cfg.learn_pid[i] =
                    get_u16le(msg->payload + 28 + 3 * i);
            }
        }
        if (flip_app_footswitch_set(&cfg, true) != 0) break;
        return footswitch_payload(out);
    }
    case FLIP_CMD_GET_DEVICE_STATUS: {
        const flip_battery_status_t *b = flip_battery_status();
        put_u16le(out, (uint16_t)(int16_t)b->percent);
        put_u16le(out + 2, (uint16_t)(int16_t)b->est_percent);
        out[4] = (uint8_t)b->zone;
        out[5] = (uint8_t)b->confidence;
        out[6] = (uint8_t)b->state;
        out[7] = safemode.safe ? 1 : 0;
        out[8] = flip_preset_slot;
        out[9] = safemode.fail_streak;
        out[10] = flip_app_usb_capture_mode();
        out[11] = 0;
        put_u16le(out + 12, (uint16_t)cpu_load_permille);
        put_u16le(out + 14, (uint16_t)cpu_peak_permille);
        put_u16le(out + 16, b->raw_filtered);
        put_u16le(out + 18, (uint16_t)(int16_t)b->fill_permille);
        return 20;
    }
    case FLIP_CMD_GET_INSTALL:
        out[0] = install_choice;
        out[1] = flip_app_install_pending() ? 1 : 0;
        out[2] = FLIP_FACTORY_PRESET_SET_VERSION;
        out[3] = flip_app_stored_preset_count();
        return 4;
    case FLIP_CMD_SET_INSTALL: {
        if (msg->len < 1 ||
            flip_app_install_choose(msg->payload[0]) != 0)
            break;
        if (dialog_kind == 4) dialog_close();
        out[0] = install_choice;
        out[1] = flip_app_install_pending() ? 1 : 0;
        out[2] = FLIP_FACTORY_PRESET_SET_VERSION;
        out[3] = flip_app_stored_preset_count();
        return 4;
    }
    case FLIP_CMD_GET_PEDALBOARD:
        return pedalboard_payload(out, out_cap);
    case FLIP_CMD_SET_PEDALBOARD: {
        if (msg->len < 3) break;
        uint8_t subop = msg->payload[0], a = msg->payload[1],
                b = msg->payload[2];
        bool ok = true;
        switch (subop) {
        case 0: { /* whole layout, saves at once */
            if (msg->len < 23) { ok = false; break; }
            flip_pedalboard_t cfg;
            memcpy(cfg.slot_target, msg->payload + 3,
                   FLIP_PEDAL_SLOTS);
            memcpy(cfg.fs_slot, msg->payload + 19,
                   FLIP_PEDAL_FS_COUNT);
            ok = flip_app_pedalboard_set(&cfg, true) == 0;
            break;
        }
        case 1: ok = flip_app_pedalboard_stomp(a) == 0; break;
        case 2:
            ok = flip_app_pedalboard_assign_fs(a, b) == 0;
            if (ok) (void)flip_app_pedalboard_save();
            break;
        case 3:
            ok = flip_app_pedalboard_swap(a, b) == 0;
            if (ok) (void)flip_app_pedalboard_save();
            break;
        case 4: ok = flip_app_pedalboard_cycle_model(a) == 0; break;
        case 5: flip_app_pedalboard_show(a != 0); break;
        default: ok = false; break;
        }
        if (!ok) break;
        return pedalboard_payload(out, out_cap);
    }
    case FLIP_CMD_GET_MORPH:
        return morph_status_payload(out, out_cap);
    case FLIP_CMD_SET_MORPH: {
        if (msg->len < 1) break;
        uint16_t v = msg->len >= 3 ? get_u16le(msg->payload + 1) : 0;
        bool ok = true;
        switch (msg->payload[0]) {
        case 0: flip_app_morph_set_permille(v); break;
        case 1: flip_app_morph_capture_b(); break;
        case 2: flip_app_morph_toggle_ramp(); break;
        case 3: flip_app_morph_set_auto(v != 0); break;
        case 4: flip_app_morph_hold(v != 0); break;
        case 5: { /* block amount: block | amount<<8 */
            uint8_t block = (uint8_t)(v & 0xFFu);
            ok = block < FLIP_MORPH_BLOCK_COUNT &&
                 flip_app_morph_set_block(block,
                     (morph_cfg.block_mask & (1u << block)) != 0,
                     (uint8_t)(v >> 8)) == 0;
            break;
        }
        case 6: { /* block enabled: block | enabled<<8 */
            uint8_t block = (uint8_t)(v & 0xFFu);
            ok = block < FLIP_MORPH_BLOCK_COUNT &&
                 flip_app_morph_set_block(block, (v >> 8) != 0,
                     morph_cfg.amount[block]) == 0;
            break;
        }
        case 7: /* scene target: scene | pct<<4 | enabled<<11 */
            ok = flip_app_morph_set_scene_target(
                     (uint8_t)(v & 0x0Fu),
                     (uint8_t)((v >> 4) & 0x7Fu),
                     (v & (1u << 11)) != 0) == 0;
            break;
        case 8: flip_app_morph_config_reset(); break;
        default: ok = false; break;
        }
        if (!ok) break; /* error reply, no state change */
        return morph_status_payload(out, out_cap);
    }
    case FLIP_CMD_BACKUP: {
        int r = editor_backup(msg, out, out_cap);
        if (r < 0) break;
        return r;
    }
    case FLIP_CMD_RESTORE: {
        int r = editor_restore(msg, out, out_cap);
        if (r < 0) break;
        return r;
    }
    case FLIP_CMD_IR_CHUNK: {
        /* payload: offset u16, count u8, count x int16 LE */
        if (msg->len < 3) break;
        uint16_t off = get_u16le(msg->payload);
        uint8_t count = msg->payload[2];
        if (count == 0 || off + count > FLIP_IR_MAX_TAPS ||
            msg->len < 3u + 2u * count) break;
        for (uint8_t i = 0; i < count; i++)
            ir_stage[off + i] =
                (int16_t)get_u16le(msg->payload + 3 + 2u * i);
        if (off + count > ir_stage_len)
            ir_stage_len = (uint16_t)(off + count);
        put_u16le(out, ir_stage_len);
        return 2;
    }
    case FLIP_CMD_IR_COMMIT: {
        /* payload: total taps u16. total > 0 commits the staged
         * chunks; total == 0 clears the IR. The record is
         * appended to spare bank slot 123 BEFORE the live chain
         * changes, so a failed/power-cut write keeps the old IR
         * sounding and the staged taps for a retry; with the
         * bank closed the IR still loads RAM-only and the
         * response says so. Response: [len u16, persisted u8]. */
        if (msg->len < 2) break;
        uint16_t total = get_u16le(msg->payload);
        if (total > ir_stage_len) break;
        if (total > 0) {
            /* Validate without touching the live IR: silent
             * staged taps are rejected, old IR kept. */
            bool audible = false;
            for (uint16_t i = 0; i < total; i++)
                if (ir_stage[i] != 0) audible = true;
            if (!audible) break;
        }
        bool persisted = ir_save(ir_stage, total) == 0;
        if (bank_open && !persisted) break; /* write failed */
        if (total > 0) {
            if (flip_fx_load_ir(&flip_fx, ir_stage, total) != 0)
                break; /* unreachable after the audible check */
        } else {
            flip_fx_clear_ir(&flip_fx);
        }
        ir_stage_len = 0;
        put_u16le(out, flip_fx_ir_len(&flip_fx));
        out[2] = persisted ? 1 : 0;
        return 3;
    }
    case FLIP_CMD_NAM_CHUNK: {
        /* payload: offset u16, count u8, count bytes of FNM1.
         * Offset 0 (re)starts staging: dedicated mode switches
         * off and the looper arena is claimed, so an upload
         * interrupts NAM/looper but never races the ISR. */
        if (msg->len < 3) break;
        uint16_t off = get_u16le(msg->payload);
        uint8_t count = msg->payload[2];
        if (count == 0 || msg->len < 3u + count) break;
        if (off == 0) flip_nam_stage_begin();
        if (flip_nam_stage_write(off, msg->payload + 3,
                                 count) != 0)
            break;
        uint32_t staged = 0;
        (void)flip_nam_stage_data(&staged);
        put_u16le(out, (uint16_t)staged);
        return 2;
    }
    case FLIP_CMD_NAM_COMMIT: {
        /* payload: total u16, crc32 u32 of the whole binary,
         * optional capture index u8 (default: active, else 0).
         * Validate, persist to that library slot BEFORE loading
         * RAM, so a failed write keeps the old model resident
         * (the targeted capture itself may be torn by a failed
         * in-place replace; other captures are intact); with
         * the bank closed the model loads RAM-only and the
         * status says persisted=0. Dedicated stays off. */
        if (msg->len < 6) break;
        uint16_t total = get_u16le(msg->payload);
        uint32_t want_crc = (uint32_t)get_i32le(msg->payload + 2);
        uint8_t target = msg->len >= 7 ? msg->payload[6]
                         : nam_lib_active < FLIP_NAM_LIB_COUNT
                               ? nam_lib_active : 0;
        if (target >= FLIP_NAM_LIB_COUNT) break;
        uint32_t staged = 0;
        const uint8_t *bin = flip_nam_stage_data(&staged);
        bool ok = bin && total == FLIP_NAM_BINARY_SIZE &&
                  staged >= total &&
                  flip_nam_crc32(bin, total) == want_crc &&
                  flip_nam_validate_binary(bin, total) == 0;
        if (!ok) { flip_nam_stage_end(); break; }
        bool persisted = nam_save_binary_at(target, bin, total) == 0;
        if (bank_open && !persisted) {
            flip_nam_stage_end();
            break;
        }
        if (flip_nam_load_binary(bin, total) != 0) {
            flip_nam_stage_end();
            break; /* unreachable after validate */
        }
        flip_nam_set_persisted(persisted);
        if (persisted) (void)nam_lib_meta_write(target);
        flip_nam_stage_end();
        return nam_status_payload(out, out_cap);
    }
    case FLIP_CMD_GET_NAM:
        return nam_status_payload(out, out_cap);
    case FLIP_CMD_SET_NAM: {
        /* payload: subop, value u16 (flip_app.h). */
        if (msg->len < 1) break;
        uint16_t v = msg->len >= 3 ? get_u16le(msg->payload + 1)
                                   : 0;
        const flip_nam_status_t *st = flip_nam_status();
        switch (msg->payload[0]) {
        case 0:
            (void)flip_nam_set_dedicated(false);
            (void)flip_nam_set_inchain(false);
            break;
        case 1:
            if (flip_nam_set_dedicated(true) != 0) goto nam_err;
            break;
        case 2:
            if (flip_nam_load_synthetic() != 0 ||
                flip_nam_set_dedicated(true) != 0)
                goto nam_err;
            break;
        case 3: { /* clear the active capture (legacy subop) */
            if (bank_open &&
                nam_lib_active < FLIP_NAM_LIB_COUNT) {
                if (flip_app_nam_lib_clear(nam_lib_active) != 0)
                    goto nam_err;
            } else {
                flip_nam_clear(); /* RAM-only / synthetic model */
            }
            break;
        }
        case 4:
            flip_nam_set_gains(v, st->output_gain_pct);
            break;
        case 5:
            flip_nam_set_gains(st->input_gain_pct, v);
            break;
        case 6: /* in-chain lite on */
            if (flip_nam_set_inchain(true) != 0) goto nam_err;
            break;
        case 7: /* synthetic + in-chain lite */
            if (flip_nam_load_synthetic() != 0 ||
                flip_nam_set_inchain(true) != 0)
                goto nam_err;
            break;
        case 8: /* select capture v (mode restored) */
            if (v >= FLIP_NAM_LIB_COUNT ||
                flip_app_nam_lib_select((uint8_t)v) != 0)
                goto nam_err;
            break;
        case 9: /* clear capture v */
            if (v >= FLIP_NAM_LIB_COUNT ||
                flip_app_nam_lib_clear((uint8_t)v) != 0)
                goto nam_err;
            break;
        case 10: /* next present capture */
            if (flip_app_nam_lib_next() != 0) goto nam_err;
            break;
        default: goto nam_err;
        }
        return nam_status_payload(out, out_cap);
    nam_err:
        break;
    }
    case FLIP_CMD_GET_NAM_LIB: {
        /* payload [index]; reply 36 B (flip_app.h). */
        if (msg->len < 1 || msg->payload[0] >= FLIP_NAM_LIB_COUNT ||
            out_cap < 36u)
            break;
        nam_lib_scan();
        uint8_t idx = msg->payload[0];
        const flip_nam_lib_entry_t *e = &nam_lib[idx];
        memset(out, 0, 36);
        out[0] = idx;
        out[1] = e->present ? 1 : 0;
        out[2] = nam_lib_active == idx ? 1 : 0;
        out[3] = e->synthetic ? 1 : 0;
        put_u16le(out + 4, e->input_gain_pct);
        put_u16le(out + 6, e->output_gain_pct);
        put_i32le(out + 8, (int32_t)e->sample_rate);
        if (e->present)
            memcpy(out + 12, e->name, strlen(e->name));
        return 36;
    }
    case FLIP_CMD_GET_LOOP:
        return looper_status_payload(out, out_cap);
    case FLIP_CMD_SET_LOOP: {
        if (msg->len < 1) break;
        uint32_t v = msg->len >= 5
            ? (uint32_t)get_i32le(msg->payload + 1) : 0;
        bool ok = true;
        switch (msg->payload[0]) {
        case 0: looper_transport_ui(); break;
        case 1: looper_stop_clear_ui(); break;
        case 2: ok = looper_undo_ui() == 0; break;
        case 3: ok = looper_redo_ui() == 0; break;
        case 4:
            flip_looper_clear();
            looper_sync_ui();
            looper_schedule_save();
            break;
        case 5:
            ok = flip_looper_set_mode(
                     (flip_looper_mode_t)v) == 0;
            if (ok) (void)flip_app_looper_save();
            looper_sync_ui();
            break;
        case 6:
            if (v >= FLIP_LOOP_QUANT_COUNT) { ok = false; break; }
            flip_looper_set_quant((flip_looper_quant_t)v);
            (void)flip_app_looper_save();
            looper_sync_ui();
            break;
        case 7:
            flip_looper_set_speed((uint8_t)v);
            (void)flip_app_looper_save();
            looper_sync_ui();
            break;
        case 8:
            flip_looper_set_reverse(v != 0);
            (void)flip_app_looper_save();
            looper_sync_ui();
            break;
        case 9:
            if (v < 40 || v > 240) { ok = false; break; }
            ui_stub.metro_bpm = (uint16_t)v;
            flip_looper_set_tempo((uint16_t)v, ui_stub.metro_sig);
            (void)flip_app_looper_save();
            break;
        case 10:
            if (v < 1 || v > 12) { ok = false; break; }
            ui_stub.metro_sig = (uint8_t)v;
            flip_looper_set_tempo(ui_stub.metro_bpm, (uint8_t)v);
            (void)flip_app_looper_save();
            break;
        case 11:
            ok = flip_looper_import_begin(
                     (flip_looper_mode_t)v) == 0;
            looper_sync_ui();
            break;
        case 12: {
            if (msg->len < 9) { ok = false; break; }
            uint32_t crc =
                (uint32_t)get_i32le(msg->payload + 5);
            ok = flip_looper_import_commit(v, crc) == 0;
            if (ok) (void)flip_app_looper_save();
            looper_sync_ui();
            break;
        }
        default: ok = false; break;
        }
        if (!ok) break;
        return looper_status_payload(out, out_cap);
    }
    case FLIP_CMD_LOOP_CHUNK: {
        if (msg->len < 6) break;
        uint32_t off = (uint32_t)get_i32le(msg->payload + 1);
        uint8_t count = msg->payload[5];
        if (msg->payload[0] == 0) { /* download */
            if (count == 0 || out_cap < 5u + count) break;
            int n = flip_looper_export_chunk(off, out + 5, count);
            if (n < 0) break;
            put_i32le(out, (int32_t)off);
            out[4] = (uint8_t)n;
            return 5 + n;
        } else if (msg->payload[0] == 1) { /* upload */
            if (count == 0 || msg->len < 6u + count) break;
            if (flip_looper_import_chunk(off, msg->payload + 6,
                                         count) != 0)
                break;
            put_i32le(out, (int32_t)off);
            out[4] = count;
            return 5;
        }
        break;
    }
    case FLIP_CMD_GET_DRUM:
        return drum_status_payload(out, out_cap);
    case FLIP_CMD_SET_DRUM: {
        if (msg->len < 1) break;
        uint16_t v = msg->len >= 3 ? get_u16le(msg->payload + 1)
                                   : 0;
        bool ok = true;
        switch (msg->payload[0]) {
        case 0: drum_toggle_ui(); break;
        case 1:
            flip_drum_set_playing(v != 0);
            drum_sync_ui();
            break;
        case 2:
            ok = v < FLIP_DRUM_PATTERN_COUNT &&
                 flip_drum_set_pattern((uint8_t)v) == 0;
            if (ok) (void)flip_app_drum_save();
            drum_sync_ui();
            break;
        case 3:
            if (v > 100) { ok = false; break; }
            flip_drum_set_level((uint8_t)v);
            (void)flip_app_drum_save();
            break;
        case 4:
            if (v > 50) { ok = false; break; }
            flip_drum_set_swing((uint8_t)v);
            (void)flip_app_drum_save();
            break;
        case 5:
            flip_drum_set_fill(v != 0);
            (void)flip_app_drum_save();
            break;
        case 6:
            if (v < 40 || v > 240) { ok = false; break; }
            ui_stub.metro_bpm = v;
            flip_looper_set_tempo(v, ui_stub.metro_sig);
            (void)flip_app_looper_save();
            break;
        case 7:
            if (v < 1 || v > 12) { ok = false; break; }
            ui_stub.metro_sig = (uint8_t)v;
            flip_looper_set_tempo(ui_stub.metro_bpm, (uint8_t)v);
            (void)flip_app_looper_save();
            break;
        default: ok = false; break;
        }
        if (!ok) break;
        return drum_status_payload(out, out_cap);
    }
    case FLIP_CMD_GET_KEYS:
        return keys_status_payload(out, out_cap);
    case FLIP_CMD_SET_KEYS: {
        if (msg->len < 1) break;
        uint16_t v = msg->len >= 3 ? get_u16le(msg->payload + 1)
                                   : 0;
        flip_keys_config_t c = *flip_keys_config();
        bool ok = true;
        switch (msg->payload[0]) {
        case 0:
            if (v >= FLIP_KEYS_TIMBRE_COUNT) { ok = false; break; }
            c.timbre_a = (uint8_t)v;
            break;
        case 1:
            if (v >= FLIP_KEYS_TIMBRE_COUNT) { ok = false; break; }
            c.timbre_b = (uint8_t)v;
            break;
        case 2:
            if (v >= FLIP_KEYS_MODE_COUNT) { ok = false; break; }
            c.mode = (uint8_t)v;
            break;
        case 3:
            if (v > 127) { ok = false; break; }
            c.split_note = (uint8_t)v;
            break;
        case 4:
            if (v > 100) { ok = false; break; }
            c.balance = (uint8_t)v;
            break;
        case 5:
            if (v > 100) { ok = false; break; }
            c.level = (uint8_t)v;
            break;
        case 6: c.arp_on = v != 0; break;
        case 7:
            if (v >= FLIP_KEYS_ARP_MODE_COUNT) { ok = false; break; }
            c.arp_mode = (uint8_t)v;
            break;
        case 8:
            if (v >= FLIP_KEYS_DIV_COUNT) { ok = false; break; }
            c.arp_div = (uint8_t)v;
            break;
        case 9:
            if (v < 5 || v > 100) { ok = false; break; }
            c.arp_gate = (uint8_t)v;
            break;
        case 10:
            if (v < 1 || v > 3) { ok = false; break; }
            c.arp_oct = (uint8_t)v;
            break;
        case 11:
            if (v < 40 || v > 240) { ok = false; break; }
            ui_stub.metro_bpm = v;
            flip_looper_set_tempo(v, ui_stub.metro_sig);
            flip_keys_set_tempo(v);
            (void)flip_app_looper_save();
            return keys_status_payload(out, out_cap);
        case 12: c.arp_on = c.arp_on ? 0 : 1; break;
        case 13:
            c.timbre_a = (uint8_t)((c.timbre_a + 1u) %
                                   FLIP_KEYS_TIMBRE_COUNT);
            break;
        case 14: /* dedicated mode: runtime, no slot-94 save */
            flip_app_keys_set_dedicated(v != 0);
            return keys_status_payload(out, out_cap);
        case 15: c.auto_enter = v != 0; break;
        default: ok = false; break;
        }
        if (!ok) break;
        flip_keys_set_config(&c);
        (void)flip_app_keys_save();
        return keys_status_payload(out, out_cap);
    }
    default:
        break;
    }
    *resp_cmd = FLIP_CMD_ERROR;
    flip_tlm_counter_add(FLIP_TLM_CTR_EDITOR_ERRORS, 1);
    flip_tlm_log(FLIP_TLM_WARN, FLIP_TLM_EV_EDITOR_ERROR, msg->cmd);
    out[0] = msg->cmd;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Input                                                              */
/* ------------------------------------------------------------------ */

/* Move parameter selection by steps, wrapping. Extreme encoder
 * deltas are clamped first (same +-1000 bound as parameter edit),
 * so the modulo can never overflow. */
static void move_selection(int32_t steps)
{
    if (steps > 1000) steps = 1000;
    if (steps < -1000) steps = -1000;
    int sel = (int)selected_param + (int)steps;
    sel %= FLIP_PARAM_COUNT;
    if (sel < 0) sel += FLIP_PARAM_COUNT;
    selected_param = (uint8_t)sel;
}

static int32_t clamp_delta(int32_t d)
{
    return d > 1000 ? 1000 : (d < -1000 ? -1000 : d);
}
static uint8_t clamp_u8(int v, int lo, int hi)
{
    return (uint8_t)(v < lo ? lo : (v > hi ? hi : v));
}

/* Settings rows: 0 OUTPUT, 1 DITHER, 2 BRIGHTNESS (stub),
 * 3 MASTER, 4 INPUT, 5-7 EQ bands, 8 DLY FB, 9 REV DECAY
 * (all real preset state), 10-12 honest status (BT/USB OFF,
 * battery stock-scale EST/--%; not editable). */
#define FLIP_SETTINGS_COUNT 13
#define FLIP_SETTINGS_EDITABLE 10
static void settings_edit(int32_t delta)
{
    delta = clamp_delta(delta);
    switch (ui_stub.settings_sel) {
    case 0: {
        int v = (int)current_preset.fx.output_profile +
                (delta > 0 ? 1 : -1);
        current_preset.fx.output_profile = clamp_u8(v, 0, 2);
        break;
    }
    case 1:
        current_preset.fx.dither = delta > 0;
        break;
    case 2:
        ui_stub.brightness = clamp_u8(
            (int)ui_stub.brightness + (int)delta, 0, 100);
        return; /* stub: not preset state, never dirty */
    case 4: case 5: case 6: case 7: case 8: case 9: {
        flip_fx_params_t *fx = &current_preset.fx;
        uint8_t *field = ui_stub.settings_sel == 4 ? &fx->input_gain :
            ui_stub.settings_sel == 5 ? &fx->eq_low :
            ui_stub.settings_sel == 6 ? &fx->eq_mid :
            ui_stub.settings_sel == 7 ? &fx->eq_high :
            ui_stub.settings_sel == 8 ? &fx->delay_fb :
                                        &fx->reverb_decay;
        int hi = ui_stub.settings_sel == 8 ? 95 : 100;
        *field = clamp_u8((int)*field + (int)delta, 0, hi);
        break;
    }
    default: {
        uint8_t saved = selected_param;
        selected_param = FLIP_PARAM_MASTER;
        flip_app_edit_param(delta);
        selected_param = saved;
        return;
    }
    }
    preset_dirty = true;
    morph_apply_live(false);
}

static const char *drive_model_name(uint8_t m)
{
    static const char *names[FLIP_DRIVE_MODEL_COUNT] = {
        "BOOST", "OD", "DIST", "FUZZ", "TAPE BST", "TREBLE", "PREAMP"
    };
    return names[m < FLIP_DRIVE_MODEL_COUNT ? m : 0];
}

static const char *amp_model_name(uint8_t m)
{
    static const char *names[FLIP_AMP_MODEL_COUNT] = {
        "CLEAN", "CRUNCH", "LEAD", "BRIT", "TWEED", "RECTO",
        "CHIME", "WARM", "JAZZ", "SURF", "EDGE", "BLUES",
        "STACK", "GRIT", "SLUDGE", "THRASH", "TIGHT", "DOOM",
        "SOLO", "ACOUSTIC"
    };
    return names[m < FLIP_AMP_MODEL_COUNT ? m : 0];
}
static const char *cab_model_name(uint8_t m)
{
    static const char *names[FLIP_CAB_MODEL_COUNT] = {
        "2X12", "1X12", "4X12", "IR CUSTOM",
        "1X10", "2X10", "4X10", "1X15", "2X15",
        "OPEN 1X12", "OPEN 2X12", "CLOSED 2X12",
        "VINTAGE 4X12", "MODERN 4X12", "BRIGHT 1X12",
        "DARK 2X12", "SCOOP 4X12", "MID 2X12",
        "SMALL 1X8", "SUB 2X12", "AIR 2X12"
    };
    return names[m < FLIP_CAB_MODEL_COUNT ? m : 0];
}
static const char *mod_model_name(uint8_t m)
{
    static const char *names[FLIP_MOD_MODEL_COUNT] = {
        "CHORUS", "PHASER", "TREMOLO", "FLANGER",
        "VIBRATO", "ROTARY", "AUTO-WAH", "DOUBLER", "OBI WAH",
        "RING MOD", "BITCRUSHER", "SLICER", "LO-FI RADIO"
    };
    return names[m < FLIP_MOD_MODEL_COUNT ? m : 0];
}
/* Model switching per block (mockup): DRIVE/AMP/MOD/DLY/REV
 * have DSP models; GATE/COMP list their single model.
 * PARA cycles while DRIVE is selected. */
static void cycle_drive_model(void)
{
    current_preset.fx.drive_model = (uint8_t)(
        (current_preset.fx.drive_model + 1u) % FLIP_DRIVE_MODEL_COUNT);
    preset_dirty = true;
    morph_apply_live(false);
}

/* ---- Block table (stage A lists) ----
 * Module index 0..7 = GATE COMP DRIVE AMP MOD CAB DLY REV
 * (mockup chain; EQ lives inside AMP). CHAIN rows
 * follow the preset order for the first six, DLY/REV are the
 * fixed tails bus, row 8 is MASTER (not a block, no bypass). */
static const struct {
    uint8_t bit;
    const char *label;
    const char *model;   /* honest descriptor; DRIVE is dynamic */
    int8_t primary;      /* primary editable param, -1 = none */
} block_info[8] = {
    { FLIP_FX_GATE,   "GATE",  "THRESH",  FLIP_PARAM_GATE },
    { FLIP_FX_COMP,   "COMP",  "LEVEL",   FLIP_PARAM_COMP },
    { FLIP_FX_DRIVE,  "DRIVE", NULL,      FLIP_PARAM_DRIVE },
    { FLIP_FX_AMP,    "AMP",   NULL,      FLIP_PARAM_BASS },
    { FLIP_FX_MOD,    "MOD",   NULL,      FLIP_PARAM_MOD_MIX },
    { FLIP_FX_CAB,    "CAB",   NULL,      -1 },
    { FLIP_FX_DELAY,  "DLY",   "DIGITAL", FLIP_PARAM_DELAY_MS },
    { FLIP_FX_REVERB, "REV",   "STEREO",  FLIP_PARAM_REVERB_MIX },
};
#define CHAIN_ROWS 9 /* 8 blocks + MASTER */
static uint8_t model_block = 2; /* module 0..7, 8 = MASTER */
static ui_mode_t model_return = UI_CHAIN;

static void chain_order(uint8_t out[8])
{
    const flip_preset_t *preset = flip_app_current_preset();
    uint32_t cn = 0;
    for (uint32_t i = 0; i < 8 && cn < 6; i++) {
        uint8_t m = preset->fx.order[i];
        bool dup = false;
        for (uint32_t k = 0; k < cn; k++) dup |= out[k] == m;
        if (m < 6 && !dup) out[cn++] = m;
    }
    for (uint8_t m = 0; m < 6 && cn < 6; m++) {
        bool dup = false;
        for (uint32_t k = 0; k < cn; k++) dup |= out[k] == m;
        if (!dup) out[cn++] = m;
    }
    out[6] = 6; out[7] = 7;
}
/* Module owning a param (8 = MASTER). */
static uint8_t param_module(uint8_t param)
{
    static const uint8_t map[FLIP_PARAM_COUNT] = {
        2, 3, 3, 3, 0, 1, 6, 6, 7, 8, 4, 4, 4
    };
    return param < FLIP_PARAM_COUNT ? map[param] : 8;
}
static uint8_t chain_row_module(uint8_t row)
{
    if (row >= 8) return 8;
    uint8_t order[8];
    chain_order(order);
    return order[row];
}
static void chain_sync_from_param(void)
{
    uint8_t mod = param_module(selected_param);
    if (mod >= 8) { ui_stub.chain_sel = 8; return; }
    uint8_t order[8];
    chain_order(order);
    for (uint8_t i = 0; i < 8; i++)
        if (order[i] == mod) ui_stub.chain_sel = i;
}
/* Encoder in CHAIN moves the block row (mockup semantics);
 * selected_param follows the block primary when it has one.
 * CAB has no editable param yet: selection stays, PUSH
 * opens their MODEL screen instead of PARAM. */
static void chain_move(int32_t steps)
{
    steps = clamp_delta(steps);
    int sel = (int)ui_stub.chain_sel + (int)steps;
    sel %= CHAIN_ROWS;
    if (sel < 0) sel += CHAIN_ROWS;
    ui_stub.chain_sel = (uint8_t)sel;
    uint8_t mod = chain_row_module(ui_stub.chain_sel);
    if (mod >= 8) selected_param = FLIP_PARAM_MASTER;
    else if (block_info[mod].primary >= 0 &&
             param_module(selected_param) != mod)
        selected_param = (uint8_t)block_info[mod].primary;
}
/* Reorder (mockup hold-to-move): swap the selected pre-tails
 * block with its neighbour in preset order. DLY/REV are the
 * fixed tails bus and MASTER is not a block: rows >= 6 cannot
 * move (honest limit, tails never cut). Canonicalizes order[]
 * to the six pre-tails blocks + 6,7. */
static void chain_reorder(int32_t steps)
{
    steps = clamp_delta(steps);
    while (steps != 0) {
        int dir = steps > 0 ? 1 : -1;
        steps -= dir;
        int row = ui_stub.chain_sel;
        int next = row + dir;
        if (row >= 6 || next < 0 || next >= 6) return;
        uint8_t order[8];
        chain_order(order);
        uint8_t tmp = order[row];
        order[row] = order[next];
        order[next] = tmp;
        for (int i = 0; i < 6; i++)
            current_preset.fx.order[i] = order[i];
        current_preset.fx.order[6] = 6;
        current_preset.fx.order[7] = 7;
        ui_stub.chain_sel = (uint8_t)next;
        preset_dirty = true;
        morph_apply_live(false);
    }
}
static const char *delay_model_name(uint8_t m)
{
    static const char *names[FLIP_DELAY_MODEL_COUNT] = {
        "DIGITAL", "ANALOG", "TAPE", "PING-PONG",
        "DUCKING", "DOTTED", "DUAL", "REVERSE", "MODULATED"
    };
    return names[m < FLIP_DELAY_MODEL_COUNT ? m : 0];
}
static const char *reverb_model_name(uint8_t m)
{
    static const char *names[FLIP_REVERB_MODEL_COUNT] = {
        "HALL", "ROOM", "PLATE", "SPRING",
        "SWELL", "SHIMMER", "CLOUD", "DRIP"
    };
    return names[m < FLIP_REVERB_MODEL_COUNT ? m : 0];
}
static uint8_t model_count(uint8_t mod)
{
    if (mod == 2) return FLIP_DRIVE_MODEL_COUNT;
    if (mod == 3) return FLIP_AMP_MODEL_COUNT;
    if (mod == 4) return FLIP_MOD_MODEL_COUNT;
    if (mod == 5) return FLIP_CAB_MODEL_COUNT;
    if (mod == 6) return FLIP_DELAY_MODEL_COUNT;
    if (mod == 7) return FLIP_REVERB_MODEL_COUNT;
    return 1;
}
static uint8_t model_current(uint8_t mod)
{
    if (mod == 2) return current_preset.fx.drive_model;
    if (mod == 3) return current_preset.fx.amp_model;
    if (mod == 4) return current_preset.fx.mod_model;
    if (mod == 5) return current_preset.fx.cab_model;
    if (mod == 6) return current_preset.fx.delay_model;
    if (mod == 7) return current_preset.fx.reverb_model;
    return 0;
}
static const char *model_name(uint8_t mod, uint8_t i)
{
    if (mod == 2) return drive_model_name(i);
    if (mod == 3) return amp_model_name(i);
    if (mod == 4) return mod_model_name(i);
    if (mod == 5) return cab_model_name(i);
    if (mod == 6) return delay_model_name(i);
    if (mod == 7) return reverb_model_name(i);
    if (mod >= 8) return "LEVEL";
    return block_info[mod].model;
}
static void open_model(uint8_t mod)
{
    if (ui_mode == UI_HOME || ui_mode == UI_STAGE)
        model_return = ui_mode;
    else if (ui_mode != UI_MODEL)
        model_return = UI_CHAIN;
    model_block = mod;
    ui_stub.model_sel = (uint8_t)(model_current(mod) %
                                  model_count(mod));
    ui_mode = UI_MODEL;
}
static void apply_model(uint8_t mod, uint8_t sel)
{
    uint8_t *field = mod == 2 ? &current_preset.fx.drive_model :
                     mod == 3 ? &current_preset.fx.amp_model :
                     mod == 4 ? &current_preset.fx.mod_model :
                     mod == 5 ? &current_preset.fx.cab_model :
                     mod == 6 ? &current_preset.fx.delay_model :
                     mod == 7 ? &current_preset.fx.reverb_model : NULL;
    if (field && *field != sel) {
        *field = sel;
        preset_dirty = true;
        morph_apply_live(false);
    }
}
/* Unsaved protection: preset change while dirty opens the
 * dialog instead of silently discarding edits. The pending
 * navigation commit (setlist pos / clear-active) applies only
 * on the actual load; Cancel discards it. */
static void pending_clear(void)
{
    pending_setlist_pos = -1;
    pending_clear_active = false;
}
static void pending_apply(void)
{
    if (pending_setlist_pos >= 0) {
        setlist.pos = (uint8_t)pending_setlist_pos;
        setlist.active = true;
    } else if (pending_clear_active) {
        setlist.active = false;
    }
    pending_clear();
}
static void request_load(uint8_t slot)
{
    if (preset_dirty) { /* same slot too: never silently discard */
        dialog_kind = 1;
        dialog_sel = 0; /* Save */
        dialog_pending_slot = slot;
        ui_stub.dialog = 1;
        ui_stub.dialog_sel = 0;
        return;
    }
    load_preset_internal(slot);
    pending_apply();
    ui_mode = dialog_return;
}
static void request_preset(uint8_t slot)
{
    slot = (uint8_t)(slot % FLIP_USER_PRESET_COUNT);
    pending_setlist_pos = -1;
    pending_clear_active = true; /* manual nav leaves setlist */
    dialog_return = ui_mode == UI_PRESETS ? UI_HOME : ui_mode;
    request_load(slot);
}
static void request_setlist_entry(uint8_t pos)
{
    pos = (uint8_t)(pos % setlist.count);
    pending_setlist_pos = pos;
    pending_clear_active = false;
    dialog_return = ui_mode == UI_SETLIST ? UI_STAGE : ui_mode;
    request_load(setlist.entries[pos]);
}
static void dialog_close(void)
{
    dialog_kind = 0;
    ui_stub.dialog = 0;
}
static void dialog_confirm(void)
{
    uint8_t kind = dialog_kind, sel = dialog_sel;
    dialog_close();
    if (kind == 1) { /* unsaved: Save / Discard / Cancel */
        if (sel == 2) { pending_clear(); return; }
        if (sel == 0) (void)flip_app_save_preset();
        load_preset_internal(dialog_pending_slot);
        pending_apply();
        ui_mode = dialog_return;
    } else if (kind == 3) { /* CONNECT defaults: Reset / Cancel */
        if (sel == 0) {
            flip_footswitch_t cfg;
            footswitch_default(&cfg);
            (void)flip_app_footswitch_set(&cfg, false);
        }
    } else if (kind == 4) { /* install: Stock / Backup / Later */
        if (sel == 2) { install_dialog_dismissed = true; return; }
        (void)flip_app_install_choose(sel == 0 ? FLIP_INSTALL_STOCK
                                               : FLIP_INSTALL_BACKUP);
        ui_mode = UI_HOME;
    } else if (kind == 2) { /* save menu: Save / Rename / Cancel */
        if (sel == 0) (void)flip_app_save_preset();
        else if (sel == 1) {
            memcpy(rename_buf, current_preset.name,
                   FLIP_PRESET_NAME_LEN);
            memcpy(rename_orig, current_preset.name,
                   FLIP_PRESET_NAME_LEN);
            rename_cursor = 0;
            ui_stub.rename_cursor = 0;
            rename_return = ui_mode;
            ui_mode = UI_RENAME;
        }
    }
}
static void toggle_block(uint8_t mod)
{
    if (mod >= 8) return;
    current_preset.fx.enabled ^= block_info[mod].bit;
    preset_dirty = true;
    morph_apply_live(false);
}

/* CONNECT rows: 0 BLE radio (real endpoint state from
 * flip_ble_app: RF UNVERIF on chip until the baseband
 * driver is proven, CONNECTED/ENCRYPTED on loopback),
 * 1 BLE-MIDI link, 2-5 footswitch A-D actions,
 * 6 expression target, 7 USB state, 8 BLE RX stats.
 * Rows 2-6 editable; edits debounce-save to bank slot 125
 * like global EQ/setlist. SYSTEM rows are scroll-only
 * honest status. */
/* CONNECT rows: 0 BLE radio (honest UNVERIFIED), 1 BLE-MIDI
 * decoder, 2-5 footswitch A-D actions, 6 expression target,
 * 7 USB state, 8 BLE RX stats. Rows 2-6 editable; edits
 * debounce-save to bank slot 125 like global EQ/setlist.
 * SYSTEM rows are scroll-only honest status. */
#define FLIP_CONNECT_COUNT 21
#define FLIP_SYSTEM_COUNT 11
static void connect_edit(int dir)
{
    flip_footswitch_t cfg = footswitch_cfg;
    if (ui_stub.connect_sel >= 2 && ui_stub.connect_sel <= 5) {
        int at = ui_stub.connect_sel - 2;
        int a = ((int)cfg.action[at] + dir) % FLIP_FS_ACTION_COUNT;
        if (a < 0) a += FLIP_FS_ACTION_COUNT;
        cfg.action[at] = (uint8_t)a;
    } else if (ui_stub.connect_sel >= 6 &&
               ui_stub.connect_sel <= 9) {
        int at = ui_stub.connect_sel - 6;
        int a = ((int)cfg.hold_action[at] + dir) %
                FLIP_FS_ACTION_COUNT;
        if (a < 0) a += FLIP_FS_ACTION_COUNT;
        cfg.hold_action[at] = (uint8_t)a;
    } else if (ui_stub.connect_sel == 10) {
        /* Cycle PIDs then the MORPH sentinel (pedal sweeps
         * morph position), wrapping both ways. */
        int cur = cfg.expr_pid == FLIP_EXPR_TARGET_MORPH
                      ? FLIP_PID_COUNT : (int)cfg.expr_pid;
        int pid = (cur + dir) % (FLIP_PID_COUNT + 1);
        if (pid < 0) pid += FLIP_PID_COUNT + 1;
        cfg.expr_pid = pid == FLIP_PID_COUNT
                           ? (uint16_t)FLIP_EXPR_TARGET_MORPH
                           : (uint16_t)pid;
    } else if (ui_stub.connect_sel == 12) {
        int c = ((int)cfg.expr_curve + dir) % FLIP_EXPR_CURVE_COUNT;
        if (c < 0) c += FLIP_EXPR_CURVE_COUNT;
        cfg.expr_curve = (uint8_t)c;
    } else if (ui_stub.connect_sel >= 16 &&
               ui_stub.connect_sel <= 19) {
        int at = ui_stub.connect_sel - 16;
        int a = ((int)cfg.double_action[at] + dir) %
                FLIP_FS_ACTION_COUNT;
        if (a < 0) a += FLIP_FS_ACTION_COUNT;
        cfg.double_action[at] = (uint8_t)a;
    } else {
        return;
    }
    (void)flip_app_footswitch_set(&cfg, false);
}
/* EXP CAL capture (CONNECT row 11, PUSH steps): heel down ->
 * PUSH, toe down -> PUSH. Uses the last raw expression CC;
 * a span under 8 steps is rejected (old calibration kept). */
static void expr_cal_step(void)
{
    if (expr_cal_stage == 0) {
        expr_cal_stage = 1;
    } else if (expr_cal_stage == 1) {
        expr_cal_heel = expr_raw >= 0 ? (uint8_t)expr_raw
                                      : footswitch_cfg.expr_min;
        expr_cal_stage = 2;
    } else {
        uint8_t toe = expr_raw >= 0 ? (uint8_t)expr_raw
                                    : footswitch_cfg.expr_max;
        expr_cal_stage = 0;
        if (toe >= expr_cal_heel + 8) {
            flip_footswitch_t cfg = footswitch_cfg;
            cfg.expr_min = expr_cal_heel;
            cfg.expr_max = toe;
            (void)flip_app_footswitch_set(&cfg, false);
            if (expr_raw >= 0)
                flip_app_expression(expr_calibrate((uint8_t)expr_raw));
        }
    }
}

void flip_app_handle_input(uint32_t buttons, int32_t encoder_delta)
{
    uint32_t pressed = buttons & ~prev_buttons;   /* rising edges */
    prev_buttons = buttons;
    /* Power SLEEP: the first press/turn only wakes (the tick
     * in flip_app_main_iter sees the same activity); it must
     * not also change preset or edit a parameter. */
    if (flip_power_status()->state == FLIP_POWER_SLEEP &&
        (pressed || encoder_delta))
        return;
    if (pressed || encoder_delta)
        hint_deadline_ms = flip_hal_ms() + 2600u;
    uint32_t now_ms = flip_hal_ms();

    /* Install dialog is non-trapping: encoder chooses, PUSH
     * confirms, any other button dismisses it for the session
     * AND still does its normal job (first nav press is never
     * eaten). Pending persists until a real choice. */
    if (dialog_kind == 4 && !encoder_delta &&
        !(pressed & FLIP_BTN_PUSH) && pressed) {
        dialog_close();
        install_dialog_dismissed = true;
        /* fall through to normal input handling */
    } else if (dialog_kind) {
    /* Modal dialog: encoder/L/R choose, PUSH confirm, HOME cancel. */
        int move = clamp_delta(encoder_delta) +
            ((pressed & FLIP_BTN_RIGHT) ? 1 :
             (pressed & FLIP_BTN_LEFT) ? -1 : 0);
        int opt_count = dialog_kind == 3 ? 2 : 3;
        if (move) {
            int sel = ((int)dialog_sel + move) % opt_count;
            if (sel < 0) sel += opt_count;
            dialog_sel = (uint8_t)sel;
            ui_stub.dialog_sel = dialog_sel;
        }
        if (pressed & FLIP_BTN_HOME) { dialog_close(); pending_clear(); }
        else if (pressed & FLIP_BTN_PUSH) dialog_confirm();
        return;
    }
    /* Modal rename: encoder cycles char, L/R cursor, PUSH done,
     * HOME cancels and restores the original name. */
    if (ui_mode == UI_RENAME) {
        static const char charset[] =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 -";
        if (encoder_delta) {
            char c = rename_buf[rename_cursor];
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            int idx = 37; /* '-' outside charset */
            for (int i = 0; charset[i]; i++)
                if (charset[i] == c) idx = i;
            int n = (int)sizeof(charset) - 1;
            idx = (idx + clamp_delta(encoder_delta)) % n;
            if (idx < 0) idx += n;
            rename_buf[rename_cursor] = charset[idx];
        }
        if (pressed & FLIP_BTN_RIGHT)
            rename_cursor = (uint8_t)((rename_cursor + 1u) % 15u);
        if (pressed & FLIP_BTN_LEFT)
            rename_cursor = (uint8_t)((rename_cursor + 14u) % 15u);
        ui_stub.rename_cursor = rename_cursor;
        if (pressed & FLIP_BTN_HOME) {
            memcpy(current_preset.name, rename_orig,
                   FLIP_PRESET_NAME_LEN);
            ui_mode = rename_return;
        } else if (pressed & FLIP_BTN_PUSH) {
            /* Trim trailing spaces; empty/all-space keeps orig. */
            int end = 14;
            while (end > 0 && rename_buf[end] == ' ') end--;
            rename_buf[end + 1] = '\0';
            if (rename_buf[0] && rename_buf[0] != ' ') {
                memcpy(current_preset.name, rename_buf,
                       FLIP_PRESET_NAME_LEN);
                current_preset.name[FLIP_PRESET_NAME_LEN - 1] = '\0';
                preset_dirty = true;
            }
            ui_mode = rename_return;
        }
        return;
    }
    /* Panel PARA: the chip has no PARA pin (flip_hal.h), so
     * VOL- + VOL+ together is the physical PARA. Latched like
     * the save chord; the virtual button feeds the SCENE
     * long-press deferral below, and the VOL step is suppressed
     * while the chord is held. A real FLIP_BTN_PARA (emulator /
     * host panel) keeps working unchanged. */
    if ((buttons & (FLIP_BTN_MINUS | FLIP_BTN_PLUS)) ==
        (FLIP_BTN_MINUS | FLIP_BTN_PLUS)) {
        buttons |= FLIP_BTN_PARA;
        pressed &= ~(FLIP_BTN_MINUS | FLIP_BTN_PLUS);
        if (!vol_para_latched) {
            vol_para_latched = true;
            pressed |= FLIP_BTN_PARA;
        }
    } else {
        vol_para_latched = false;
    }
    /* Long-press tracking. PUSH on HOME/STAGE defers its short
     * action (open MODEL) to release; holding opens RENAME.
     * HOME defers cycling to release; holding opens save menu. */
    if ((pressed & FLIP_BTN_PUSH) && encoder_delta == 0 &&
        (ui_mode == UI_HOME || ui_mode == UI_STAGE ||
         ui_mode == UI_CHAIN || ui_mode == UI_SETLIST ||
         ui_mode == UI_SCENE || ui_mode == UI_PEDALBOARD)) {
        push_deferred = true; push_long_fired = false;
        push_down_ms = now_ms;
        pressed &= ~FLIP_BTN_PUSH;
    }
    if (pressed & FLIP_BTN_HOME) {
        home_deferred = true; home_long_fired = false;
        home_down_ms = now_ms;
        pressed &= ~FLIP_BTN_HOME;
    }
    if (push_deferred && (buttons & FLIP_BTN_PUSH) &&
        !push_long_fired && now_ms - push_down_ms >= FLIP_LONG_MS) {
        push_long_fired = true;
        if (ui_mode == UI_CHAIN) {
            /* Long PUSH in CHAIN: toggle reorder mode. */
            if (ui_stub.chain_sel < 6)
                ui_stub.chain_move = !ui_stub.chain_move;
        } else if (ui_mode == UI_SETLIST) {
            /* Long PUSH in SETLIST: remove cursor entry. */
            if (setlist.count > 1) {
                uint8_t at = ui_stub.setlist_sel % setlist.count;
                memmove(&setlist.entries[at], &setlist.entries[at + 1],
                        (size_t)(setlist.count - at - 1));
                setlist.count--;
                if (ui_stub.setlist_sel >= setlist.count)
                    ui_stub.setlist_sel = (uint8_t)(setlist.count - 1);
                if (setlist.pos > at) setlist.pos--;
                if (setlist.pos >= setlist.count)
                    setlist.pos = (uint8_t)(setlist.count - 1);
                setlist_schedule_save();
            }
        } else if (ui_mode == UI_SCENE) {
            /* Long PUSH in SCENE: capture side A into morph B. */
            flip_app_morph_capture_b();
        } else if (ui_mode == UI_PEDALBOARD) {
            /* Long PUSH: assign selected pedal to the next
             * footswitch in rotation A->B->C->D (footer shows
             * the A-D tags on their pedals). */
            (void)flip_app_pedalboard_assign_fs(
                pedal_fs_next, ui_stub.pedal_sel);
            pedal_fs_next = (uint8_t)((pedal_fs_next + 1u) &
                                      (FLIP_PEDAL_FS_COUNT - 1u));
        } else {
        memcpy(rename_buf, current_preset.name, FLIP_PRESET_NAME_LEN);
        memcpy(rename_orig, current_preset.name, FLIP_PRESET_NAME_LEN);
        rename_cursor = 0; ui_stub.rename_cursor = 0;
        rename_return = ui_mode;
        ui_mode = UI_RENAME;
        }
    }
    if (home_deferred && (buttons & FLIP_BTN_HOME) &&
        !home_long_fired && now_ms - home_down_ms >= FLIP_LONG_MS) {
        home_long_fired = true;
        dialog_kind = 2; dialog_sel = 0;
        ui_stub.dialog = 2; ui_stub.dialog_sel = 0;
    }
    if (push_deferred && !(buttons & FLIP_BTN_PUSH)) {
        push_deferred = false;
        if (!push_long_fired) pressed |= FLIP_BTN_PUSH;
    }
    if ((pressed & FLIP_BTN_PARA) && encoder_delta == 0 &&
        (ui_mode == UI_SCENE || ui_mode == UI_CHAIN ||
         ui_mode == UI_PEDALBOARD)) {
        para_deferred = true; para_long_fired = false;
        para_down_ms = now_ms;
        pressed &= ~FLIP_BTN_PARA;
    }
    if (para_deferred && (buttons & FLIP_BTN_PARA) &&
        !para_long_fired && now_ms - para_down_ms >= FLIP_LONG_MS) {
        para_long_fired = true;
        if (ui_mode == UI_SCENE)
            flip_app_morph_set_auto(morph.mode != FLIP_MORPH_AUTO);
        else /* CHAIN <-> PEDALBOARD: two views of one chain */
            flip_app_pedalboard_show(ui_mode == UI_CHAIN);
    }
    if (para_deferred && !(buttons & FLIP_BTN_PARA)) {
        para_deferred = false;
        if (!para_long_fired) pressed |= FLIP_BTN_PARA;
    }
    if (home_deferred && !(buttons & FLIP_BTN_HOME)) {
        home_deferred = false;
        if (!home_long_fired) pressed |= FLIP_BTN_HOME;
    }

    /* Save chord, CHAIN/PARAM only: LEFT+RIGHT held saves once
     * (latched until both released) and suppresses selection/nav
     * while held. Evaluated on the screen the frame started in:
     * a chord already held elsewhere sets the latch, so entering
     * CHAIN/PARAM with it held cannot save by accident. */
    bool chord = (buttons & (FLIP_BTN_LEFT | FLIP_BTN_RIGHT)) ==
                 (FLIP_BTN_LEFT | FLIP_BTN_RIGHT);
    bool chord_suppress = false;
    if (!chord) {
        save_chord_latched = false;
    } else if (ui_mode == UI_CHAIN || ui_mode == UI_PARAM ||
               ui_mode == UI_PEDALBOARD) {
        chord_suppress = true;
        if (!save_chord_latched) {
            save_chord_latched = true;
            (void)flip_app_save_preset();
        }
    } else if (ui_mode == UI_LOOPER) {
        /* LEFT+RIGHT in LOOPER: stop; again while stopped: clear. */
        chord_suppress = true;
        if (!save_chord_latched) {
            save_chord_latched = true;
            looper_stop_clear_ui();
        }
    } else {
        save_chord_latched = true; /* held elsewhere: arm nothing */
    }

    /* HOME cycles top modes (PARAM returns to CHAIN); PUSH is
     * context action. Transitions first, so buttons/encoder
     * below act in the resulting screen. */
    if (pressed & FLIP_BTN_HOME) {
        /* Top cycle: HOME CHAIN TUNER METRO LOOPER SCENE MORPH
         * PITCH KEYS AUTO SETTINGS STAGE PRESETS GLOBAL_EQ
         * SETLIST CONNECT SYSTEM NAM -> HOME.
         * PARAM/MODEL
         * are sub-screens of CHAIN and return there. New screens
         * append after PRESETS so the established CHAIN->TUNER
         * order (panel parity) is untouched. Explicit next-table
         * indexed by ui_mode_t (no index arithmetic). */
        static const ui_mode_t cycle_next[UI_MODE_COUNT] = {
            UI_CHAIN,    /* HOME */
            UI_TUNER,    /* CHAIN */
            UI_CHAIN,    /* PARAM */
            UI_METRO,    /* TUNER */
            UI_LOOPER,   /* METRO */
            UI_SCENE,    /* LOOPER */
            UI_MORPH,    /* SCENE */
            UI_STAGE,    /* SETTINGS */
            UI_PRESETS,  /* STAGE */
            UI_GLOBAL_EQ,/* PRESETS */
            UI_CHAIN,    /* MODEL */
            UI_HOME,     /* RENAME (modal, unreachable) */
            UI_SETLIST,  /* GLOBAL_EQ */
            UI_CONNECT,  /* SETLIST */
            UI_SYSTEM,   /* CONNECT */
            UI_NAM,      /* SYSTEM */
            UI_HOME,     /* NAM */
            UI_PITCH,    /* MORPH */
            UI_KEYS,     /* PITCH */
            UI_AUTO,     /* KEYS */
            UI_SETTINGS, /* AUTO */
            UI_CHAIN,    /* PEDALBOARD (sub-screen of CHAIN) */
        };
        ui_mode_t prev = ui_mode;
        ui_mode = cycle_next[ui_mode];
        if (prev == UI_TUNER && ui_mode != UI_TUNER)
            ui_stub.tuner_mute = false; /* mute is tuner-only */
        if (ui_mode == UI_CHAIN && prev == UI_HOME)
            chain_sync_from_param();
        if (ui_mode == UI_PRESETS)
            ui_stub.presets_sel = flip_preset_slot;
        if (ui_mode != UI_SETTINGS) ui_stub.settings_edit = false;
        if (ui_mode != UI_CONNECT) {
            ui_stub.connect_edit = false;
            expr_cal_stage = 0; /* leaving CONNECT cancels cal */
        }
        if (ui_mode != UI_CHAIN) ui_stub.chain_move = false;
    }
    if (pressed & FLIP_BTN_PUSH) {
        switch (ui_mode) {
        case UI_HOME: case UI_STAGE: {
            uint8_t mod = chain_row_module(ui_stub.chain_sel);
            if (mod >= 8) {
                selected_param = FLIP_PARAM_MASTER;
                ui_mode = UI_PARAM;
            } else open_model(mod);
            break;
        }
        case UI_CHAIN: {
            if (ui_stub.chain_move) { ui_stub.chain_move = false; break; }
            uint8_t mod = chain_row_module(ui_stub.chain_sel);
            if (mod < 8 && block_info[mod].primary < 0)
                open_model(mod); /* CAB: no param to edit */
            else
                ui_mode = UI_PARAM;
            break;
        }
        case UI_PARAM: ui_mode = UI_CHAIN; break;
        case UI_PEDALBOARD: /* PUSH stomps the selected pedal */
            (void)flip_app_pedalboard_stomp(ui_stub.pedal_sel);
            break;
        case UI_PRESETS:
            request_preset(ui_stub.presets_sel);
            break;
        case UI_MODEL:
            apply_model(model_block, ui_stub.model_sel);
            ui_mode = model_return;
            break;
        case UI_TUNER: ui_stub.tuner_mute = !ui_stub.tuner_mute; break;
        case UI_PITCH: flip_app_pitch_toggle(); break;
        case UI_KEYS:
            if (ui_stub.keys_sel % 13 == 11)
                flip_app_keys_set_dedicated(!keys_dedicated);
            else if (ui_stub.keys_sel % 13 == 12) {
                flip_keys_config_t kc = *flip_keys_config();
                kc.auto_enter = kc.auto_enter ? 0 : 1;
                flip_app_keys_set_config(&kc);
            } else
                flip_app_keys_arp_toggle();
            break;
        case UI_AUTO: flip_app_auto_lfo_toggle(); break;
        case UI_METRO:
            if (ui_stub.drum_sel == 0) {
                /* BPM row: tap tempo, delay + metro together. */
                flip_app_tap_tempo(flip_hal_ms());
                metro_last_tap_ms = flip_hal_ms();
            } else {
                /* Drum rows: PUSH starts/stops the backing. */
                drum_toggle_ui();
            }
            break;
        case UI_LOOPER:
            looper_transport_ui();
            break;
        case UI_SCENE: /* PUSH applies the next scene */
            (void)flip_app_scene_select(
                (uint8_t)((ui_stub.scene + 1u) & 3u));
            break;
        case UI_MORPH: /* PUSH toggles mask / target enable */
            if (ui_stub.morph_sel < FLIP_MORPH_BLOCK_COUNT) {
                uint8_t b = ui_stub.morph_sel;
                (void)flip_app_morph_set_block(b,
                    !(morph_cfg.block_mask & (1u << b)),
                    morph_cfg.amount[b]);
            } else {
                uint8_t sc = (uint8_t)(ui_stub.morph_sel -
                                       FLIP_MORPH_BLOCK_COUNT);
                (void)flip_app_morph_set_scene_target(sc,
                    morph_cfg.scene_target_pct[sc],
                    !(morph_cfg.scene_target_enabled & (1u << sc)));
            }
            break;
        case UI_SETTINGS:
            if (ui_stub.settings_sel < FLIP_SETTINGS_EDITABLE)
                ui_stub.settings_edit = !ui_stub.settings_edit;
            break;
        case UI_GLOBAL_EQ: {
            flip_global_eq_t eq = *flip_app_global_eq();
            eq.enabled = !eq.enabled;
            flip_app_set_global_eq(&eq, false);
            break;
        }
        case UI_SETLIST:
            request_setlist_entry(ui_stub.setlist_sel);
            break;
        case UI_NAM: {
            /* PUSH toggles dedicated mode; with no model loaded
             * it loads the synthetic test model and switches on,
             * so the screen is never a dead end. */
            const flip_nam_status_t *st = flip_nam_status();
            if (st->dedicated)
                (void)flip_nam_set_dedicated(false);
            else if (st->loaded)
                (void)flip_nam_set_dedicated(true);
            else if (flip_nam_load_synthetic() == 0)
                (void)flip_nam_set_dedicated(true);
            break;
        }
        case UI_CONNECT:
            if (ui_stub.connect_sel == 11) expr_cal_step();
            else if (ui_stub.connect_sel == 20) {
                /* MIDI LEARN: PUSH cycles the armed target
                 * switch A-D -> expression -> cancel; the
                 * next CC pressed captures it. */
                if (learn_kind == FLIP_LEARN_NONE)
                    (void)flip_app_midi_learn_arm(
                        FLIP_LEARN_SWITCH, 0);
                else if (learn_kind == FLIP_LEARN_SWITCH &&
                         learn_target < 3)
                    (void)flip_app_midi_learn_arm(
                        FLIP_LEARN_SWITCH,
                        (uint16_t)(learn_target + 1));
                else if (learn_kind == FLIP_LEARN_SWITCH)
                    (void)flip_app_midi_learn_arm(
                        FLIP_LEARN_EXPRESSION, 0);
                else
                    flip_app_midi_learn_cancel();
            } else if ((ui_stub.connect_sel >= 2 &&
                      ui_stub.connect_sel <= 10) ||
                     ui_stub.connect_sel == 12 ||
                     (ui_stub.connect_sel >= 16 &&
                      ui_stub.connect_sel <= 19))
                ui_stub.connect_edit = !ui_stub.connect_edit;
            break;
        default: break;
        }
    }

    /* LEFT/RIGHT/PARA in the resulting screen. */
    if (!chord_suppress) {
        int lr = (pressed & FLIP_BTN_RIGHT) ? 1 :
                 (pressed & FLIP_BTN_LEFT) ? -1 : 0;
        if ((ui_mode == UI_HOME || ui_mode == UI_STAGE) && lr) {
            if (setlist.active)
                request_setlist_entry((uint8_t)(
                    (setlist.pos + lr + setlist.count) % setlist.count));
            else
                request_preset((uint8_t)(flip_preset_slot + lr +
                                         FLIP_USER_PRESET_COUNT));
        } else if (lr) {
            switch (ui_mode) {
            case UI_CHAIN: case UI_PARAM:
                move_selection(lr);
                chain_sync_from_param();
                break;
            case UI_PRESETS: {
                int sel = (int)ui_stub.presets_sel + lr * 6;
                sel %= FLIP_USER_PRESET_COUNT;
                if (sel < 0) sel += FLIP_USER_PRESET_COUNT;
                ui_stub.presets_sel = (uint8_t)sel;
                break;
            }
            case UI_MODEL:
                toggle_block(model_block); /* mockup L/R on/off */
                break;
            case UI_PEDALBOARD: { /* L/R swaps pedal with neighbour */
                uint8_t to = (uint8_t)((ui_stub.pedal_sel + lr +
                                        FLIP_PEDAL_SLOTS) %
                                       FLIP_PEDAL_SLOTS);
                (void)flip_app_pedalboard_swap(ui_stub.pedal_sel, to);
                ui_stub.pedal_sel = to;
                break;
            }
            case UI_METRO:
                /* L/R selects the edited row (BPM / DRUMS /
                 * LEVEL / SWING / FILL, like LOOPER chips);
                 * encoder edits it. BPM row is the default, so
                 * encoder-BPM on entry is unchanged. */
                ui_stub.drum_sel = (uint8_t)(
                    (ui_stub.drum_sel + lr + 5) % 5);
                break;
            case UI_LOOPER:
                /* L/R selects the edited parameter (MODE /
                 * QUANT / SPEED / REV chips); encoder edits. */
                ui_stub.looper_sel = (uint8_t)(
                    (ui_stub.looper_sel + lr + 4) % 4);
                break;
            case UI_SCENE: /* L/R apply prev/next scene at once */
                (void)flip_app_scene_select(
                    (uint8_t)((ui_stub.scene + lr) & 3));
                break;
            case UI_MORPH: /* L/R select block / scene-target row */
                ui_stub.morph_sel = (uint8_t)(
                    (ui_stub.morph_sel + lr + 13) % 13);
                break;
            case UI_PITCH: /* L/R select ON/MODE/MIX/KEY/SCALE row */
                ui_stub.pitch_sel = (uint8_t)(
                    (ui_stub.pitch_sel + lr + 7) % 7);
                break;
            case UI_KEYS: /* L/R select KEYS row (render_keys) */
                ui_stub.keys_sel = (uint8_t)(
                    (ui_stub.keys_sel + lr + 13) % 13);
                break;
            case UI_AUTO: /* L/R select AUTO row (render_auto) */
                ui_stub.auto_sel = (uint8_t)(
                    (ui_stub.auto_sel + lr + 12) % 12);
                break;
            case UI_SETTINGS:
                ui_stub.settings_sel = (uint8_t)(
                    (ui_stub.settings_sel + lr + FLIP_SETTINGS_COUNT) %
                    FLIP_SETTINGS_COUNT);
                ui_stub.settings_edit = false;
                break;
            case UI_GLOBAL_EQ:
                ui_stub.eq_sel = (uint8_t)(
                    (ui_stub.eq_sel + lr + FLIP_GEQ_BANDS) %
                    FLIP_GEQ_BANDS);
                break;
            case UI_CONNECT:
                if (ui_stub.connect_edit) connect_edit(lr);
                else ui_stub.connect_sel = (uint8_t)(
                    (ui_stub.connect_sel + lr + FLIP_CONNECT_COUNT) %
                    FLIP_CONNECT_COUNT);
                break;
            case UI_SYSTEM:
                ui_stub.system_sel = (uint8_t)(
                    (ui_stub.system_sel + lr + FLIP_SYSTEM_COUNT) %
                    FLIP_SYSTEM_COUNT);
                break;
            case UI_NAM: { /* L/R: output trim -/+ 5% */
                const flip_nam_status_t *st = flip_nam_status();
                flip_nam_set_gains(
                    st->input_gain_pct,
                    (uint16_t)((int)st->output_gain_pct + lr * 5));
                break;
            }
            case UI_SETLIST: {
                int at = ui_stub.setlist_sel % setlist.count;
                int to = at + lr;
                if (to >= 0 && to < setlist.count) {
                    uint8_t tmp = setlist.entries[at];
                    setlist.entries[at] = setlist.entries[to];
                    setlist.entries[to] = tmp;
                    ui_stub.setlist_sel = (uint8_t)to;
                    if (setlist.pos == at) setlist.pos = (uint8_t)to;
                    else if (setlist.pos == to)
                        setlist.pos = (uint8_t)at;
                    setlist_schedule_save();
                }
                break;
            }
            default: break;
            }
        }
        if (pressed & FLIP_BTN_PARA) {
            if (ui_mode == UI_PEDALBOARD)
                (void)flip_app_pedalboard_cycle_model(
                    ui_stub.pedal_sel);
            else if (ui_mode == UI_CHAIN)
                open_model(chain_row_module(ui_stub.chain_sel));
            else if (ui_mode == UI_MODEL)
                open_model((uint8_t)((model_block + 1u) % 8u));
            else if (ui_mode == UI_PARAM &&
                     selected_param == FLIP_PARAM_DRIVE)
                cycle_drive_model();
            else if (ui_mode == UI_SETLIST) {
                if (setlist.count < FLIP_SETLIST_MAX) {
                    setlist.entries[setlist.count++] = flip_preset_slot;
                    ui_stub.setlist_sel = (uint8_t)(setlist.count - 1);
                    setlist_schedule_save();
                }
            } else if (ui_mode == UI_HOME || ui_mode == UI_STAGE) {
                if (setlist.active)
                    request_setlist_entry((uint8_t)(
                        (setlist.pos + 1) % setlist.count));
                else
                    request_preset((uint8_t)(flip_preset_slot + 1));
            }
            else if (ui_mode == UI_GLOBAL_EQ) {
                flip_global_eq_t eq = *flip_app_global_eq();
                for (int b = 0; b < FLIP_GEQ_BANDS; b++)
                    eq.gain_x2[b] = 0;
                flip_app_set_global_eq(&eq, false);
            } else if (ui_mode == UI_LOOPER) {
                /* PARA: undo the last overdub layer, or redo
                 * it when an undo is waiting (single-switch
                 * toggle; reverse lives on the REV chip). */
                if (flip_looper_undo_available())
                    (void)looper_undo_ui();
                else if (flip_looper_redo_available())
                    (void)looper_redo_ui();
            } else if (ui_mode == UI_CONNECT) {
                dialog_kind = 3; dialog_sel = 1; /* default Cancel */
                ui_stub.dialog = 3; ui_stub.dialog_sel = 1;
            } else if (ui_mode == UI_NAM) {
                /* PARA (emulator alias): synthetic test model. */
                if (flip_nam_load_synthetic() == 0)
                    (void)flip_nam_set_dedicated(true);
            } else if (ui_mode == UI_SCENE) {
                /* PARA snapshots the live sound into the next
                 * scene without switching to it. */
                (void)flip_app_scene_capture(
                    (uint8_t)((ui_stub.scene + 1u) & 3u));
            } else if (ui_mode == UI_MORPH) {
                /* PARA resets mask/amounts/targets to default. */
                flip_app_morph_config_reset();
            } else if (ui_mode == UI_METRO) {
                /* PARA (emulator alias): drum start/stop. */
                drum_toggle_ui();
            } else if (ui_mode == UI_PITCH) {
                /* PARA: next interval mode (switches on). */
                flip_app_pitch_next_mode();
            } else if (ui_mode == UI_KEYS) {
                /* PARA: next timbre A. */
                flip_app_keys_next_timbre();
            } else if (ui_mode == UI_AUTO) {
                /* PARA: envelope on/off. */
                flip_app_auto_env_toggle();
            }
        }
    }

    /* VOL-/+ step the preset master by 5 on every screen. */
    if (pressed & (FLIP_BTN_MINUS | FLIP_BTN_PLUS)) {
        uint8_t saved = selected_param;
        selected_param = FLIP_PARAM_MASTER;
        flip_app_edit_param((pressed & FLIP_BTN_PLUS) ? 5 : -5);
        selected_param = saved;
        overlay_show(flip_master_volume / 10u);
    }

    /* Encoder last, in the resulting screen. */
    if (encoder_delta != 0 && !chord_suppress) {
        switch (ui_mode) {
        case UI_HOME: case UI_STAGE:
        case UI_CHAIN:
            if (ui_stub.chain_move) chain_reorder(encoder_delta);
            else chain_move(encoder_delta);
            break;
        case UI_PRESETS: {
            int sel = (int)ui_stub.presets_sel +
                      (int)clamp_delta(encoder_delta);
            sel %= FLIP_USER_PRESET_COUNT;
            if (sel < 0) sel += FLIP_USER_PRESET_COUNT;
            ui_stub.presets_sel = (uint8_t)sel;
            break;
        }
        case UI_MODEL: {
            int n = model_count(model_block);
            int sel = (int)ui_stub.model_sel +
                      (int)clamp_delta(encoder_delta);
            sel %= n;
            if (sel < 0) sel += n;
            ui_stub.model_sel = (uint8_t)sel;
            break;
        }
        case UI_METRO: {
            int d = (int)clamp_delta(encoder_delta);
            switch (ui_stub.drum_sel % 5) {
            case 0: { /* BPM: same path as tap/clock (delay
                       * retime + dirty + persisted tempo) */
                int bpm = (int)ui_stub.metro_bpm + d;
                if (bpm < 40) bpm = 40;
                if (bpm > 240) bpm = 240;
                midi_clock.locked = false;
                tempo_apply((uint32_t)(60000 / bpm));
                looper_schedule_save();
                break;
            }
            case 1: { /* DRUMS: pattern */
                int pat = ((int)flip_drum_pattern() + d) %
                          FLIP_DRUM_PATTERN_COUNT;
                if (pat < 0) pat += FLIP_DRUM_PATTERN_COUNT;
                drum_pattern_ui((uint8_t)pat);
                break;
            }
            case 2: /* LEVEL % */
                flip_drum_set_level(clamp_u8(
                    (int)flip_drum_level() + d, 0, 100));
                drum_schedule_save();
                break;
            case 3: /* SWING % */
                flip_drum_set_swing(clamp_u8(
                    (int)flip_drum_swing() + d, 0, 50));
                drum_schedule_save();
                break;
            default: /* FILL on/off */
                flip_drum_set_fill(d > 0);
                drum_schedule_save();
                break;
            }
            break;
        }
        case UI_LOOPER: {
            int dir = encoder_delta > 0 ? 1 : -1;
            switch (ui_stub.looper_sel % 4) {
            case 0: /* MODE: HI/LONG/XL, empty loop only */
                if (flip_looper_set_mode((flip_looper_mode_t)(
                        (flip_looper_mode() + dir +
                         FLIP_LOOP_MODE_COUNT) %
                        FLIP_LOOP_MODE_COUNT)) == 0)
                    looper_schedule_save();
                break;
            case 1: /* QUANT: OFF/BEAT/BAR */
                flip_looper_set_quant((flip_looper_quant_t)(
                    (flip_looper_quant() + dir +
                     FLIP_LOOP_QUANT_COUNT) %
                    FLIP_LOOP_QUANT_COUNT));
                looper_schedule_save();
                break;
            case 2: /* SPEED varispeed % */
                flip_looper_set_speed(clamp_u8(
                    (int)flip_looper_speed() +
                        (int)clamp_delta(encoder_delta), 50, 150));
                looper_schedule_save();
                break;
            default: /* REV direction */
                flip_looper_set_reverse(dir > 0);
                looper_schedule_save();
                break;
            }
            looper_sync_ui();
            break;
        }
        case UI_SCENE: {
            int pct = (int)(flip_app_morph_target_permille() / 10u) +
                      (int)clamp_delta(encoder_delta);
            flip_app_morph_set_permille(
                (uint32_t)clamp_u8(pct, 0, 100) * 10u);
            break;
        }
        case UI_MORPH: {
            /* Encoder edits amount (block row, 0..200%) or the
             * scene target percent (target row, 0..100). */
            int d = (int)clamp_delta(encoder_delta);
            if (ui_stub.morph_sel < FLIP_MORPH_BLOCK_COUNT) {
                uint8_t b = ui_stub.morph_sel;
                (void)flip_app_morph_set_block(b,
                    (morph_cfg.block_mask & (1u << b)) != 0,
                    clamp_u8((int)morph_cfg.amount[b] + d, 0,
                             (int)FLIP_MORPH_AMOUNT_MAX));
            } else {
                uint8_t sc = (uint8_t)(ui_stub.morph_sel -
                                       FLIP_MORPH_BLOCK_COUNT);
                (void)flip_app_morph_set_scene_target(sc,
                    clamp_u8((int)morph_cfg.scene_target_pct[sc] + d,
                             0, 100),
                    (morph_cfg.scene_target_enabled &
                     (1u << sc)) != 0);
            }
            break;
        }
        case UI_PITCH: {
            int d = (int)clamp_delta(encoder_delta);
            const flip_pitch_params_t *pc = &current_preset.fx.pitch;
            switch (ui_stub.pitch_sel % 7) {
            case 0: apply_param_pid(FLIP_PID_PITCH_ON, d > 0 ? 1 : 0);
                break;
            case 1: {
                int m = ((int)pc->mode + (d > 0 ? 1 : -1) +
                         FLIP_PITCH_MODE_COUNT) % FLIP_PITCH_MODE_COUNT;
                apply_param_pid(FLIP_PID_PITCH_MODE, m);
                break;
            }
            case 2:
                apply_param_pid(FLIP_PID_PITCH_MIX,
                                clamp_u8((int)pc->mix + d, 0, 100));
                break;
            case 3: {
                int k = ((int)pc->key + (d > 0 ? 1 : -1) + 12) % 12;
                apply_param_pid(FLIP_PID_PITCH_KEY, k);
                break;
            }
            case 4: {
                int sc = ((int)pc->scale + (d > 0 ? 1 : -1) +
                          FLIP_PITCH_SCALE_COUNT) %
                         FLIP_PITCH_SCALE_COUNT;
                apply_param_pid(FLIP_PID_PITCH_SCALE, sc);
                break;
            }
            case 5: /* whammy bend (expression/CC29 also drive) */
                apply_param_pid(FLIP_PID_PITCH_BEND,
                                clamp_u8((int)pc->bend + d, 0, 100));
                break;
            default: { /* retune semitones */
                int rt = (int)pc->retune + d;
                if (rt > 12) rt = 12;
                if (rt < -12) rt = -12;
                apply_param_pid(FLIP_PID_PITCH_RETUNE, rt);
                break;
            }
            }
            break;
        }
        case UI_KEYS: {
            int d = (int)clamp_delta(encoder_delta);
            int dir = d > 0 ? 1 : -1;
            flip_keys_config_t c = *flip_keys_config();
            switch (ui_stub.keys_sel % 13) {
            case 0:
                c.timbre_a = (uint8_t)((c.timbre_a + dir +
                    FLIP_KEYS_TIMBRE_COUNT) % FLIP_KEYS_TIMBRE_COUNT);
                break;
            case 1:
                c.timbre_b = (uint8_t)((c.timbre_b + dir +
                    FLIP_KEYS_TIMBRE_COUNT) % FLIP_KEYS_TIMBRE_COUNT);
                break;
            case 2:
                c.mode = (uint8_t)((c.mode + dir +
                    FLIP_KEYS_MODE_COUNT) % FLIP_KEYS_MODE_COUNT);
                break;
            case 3:
                c.split_note = clamp_u8((int)c.split_note + d, 0, 127);
                break;
            case 4:
                c.balance = clamp_u8((int)c.balance + d, 0, 100);
                break;
            case 5:
                c.level = clamp_u8((int)c.level + d, 0, 100);
                break;
            case 6: c.arp_on = d > 0 ? 1 : 0; break;
            case 7:
                c.arp_mode = (uint8_t)((c.arp_mode + dir +
                    FLIP_KEYS_ARP_MODE_COUNT) %
                    FLIP_KEYS_ARP_MODE_COUNT);
                break;
            case 8:
                c.arp_div = (uint8_t)((c.arp_div + dir +
                    FLIP_KEYS_DIV_COUNT) % FLIP_KEYS_DIV_COUNT);
                break;
            case 9:
                c.arp_gate = clamp_u8((int)c.arp_gate + d, 5, 100);
                break;
            case 10:
                c.arp_oct = clamp_u8((int)c.arp_oct + dir, 1, 3);
                break;
            case 11: /* runtime mode, not config */
                flip_app_keys_set_dedicated(d > 0);
                break;
            default:
                c.auto_enter = d > 0 ? 1 : 0;
                break;
            }
            flip_app_keys_set_config(&c);
            break;
        }
        case UI_AUTO: {
            int d = (int)clamp_delta(encoder_delta);
            int dir = d > 0 ? 1 : -1;
            const flip_auto_params_t *ac =
                &current_preset.fx.auto_cfg;
            switch (ui_stub.auto_sel % 12) {
            case 0:
                apply_param_pid(FLIP_PID_AUTO_LFO_ON, d > 0 ? 1 : 0);
                break;
            case 1:
                apply_param_pid(FLIP_PID_AUTO_LFO_SHAPE,
                    (ac->lfo_shape + dir + FLIP_AUTO_SHAPE_COUNT) %
                    FLIP_AUTO_SHAPE_COUNT);
                break;
            case 2:
                apply_param_pid(FLIP_PID_AUTO_LFO_RATE,
                    clamp_u8((int)ac->lfo_rate + d, 0, 100));
                break;
            case 3:
                apply_param_pid(FLIP_PID_AUTO_LFO_SYNC,
                    (ac->lfo_sync + dir + FLIP_AUTO_SYNC_COUNT) %
                    FLIP_AUTO_SYNC_COUNT);
                break;
            case 4:
                apply_param_pid(FLIP_PID_AUTO_LFO_DEPTH,
                    clamp_u8((int)ac->lfo_depth + d, 0, 100));
                break;
            case 5:
                apply_param_pid(FLIP_PID_AUTO_LFO_TARGET,
                    flip_auto_target_step(ac->lfo_target, dir));
                break;
            case 6:
                apply_param_pid(FLIP_PID_AUTO_ENV_ON, d > 0 ? 1 : 0);
                break;
            case 7: {
                int v = (int)ac->env_depth - 100 + d;
                apply_param_pid(FLIP_PID_AUTO_ENV_DEPTH,
                    v < -100 ? -100 : v > 100 ? 100 : v);
                break;
            }
            case 8:
                apply_param_pid(FLIP_PID_AUTO_ENV_TARGET,
                    flip_auto_target_step(ac->env_target, dir));
                break;
            case 9:
                apply_param_pid(FLIP_PID_AUTO_ENV_ATTACK,
                    clamp_u8((int)ac->env_attack + d, 0, 100));
                break;
            case 10:
                apply_param_pid(FLIP_PID_AUTO_ENV_RELEASE,
                    clamp_u8((int)ac->env_release + d, 0, 100));
                break;
            default:
                apply_param_pid(FLIP_PID_AUTO_ENV_SENS,
                    clamp_u8((int)ac->env_sens + d, 0, 100));
                break;
            }
            break;
        }
        case UI_SETTINGS:
            if (ui_stub.settings_edit) {
                settings_edit(encoder_delta);
            } else {
                int sel = (int)ui_stub.settings_sel +
                          (int)clamp_delta(encoder_delta);
                sel %= FLIP_SETTINGS_COUNT;
                if (sel < 0) sel += FLIP_SETTINGS_COUNT;
                ui_stub.settings_sel = (uint8_t)sel;
            }
            break;
        case UI_GLOBAL_EQ: global_eq_edit(encoder_delta); break;
        case UI_SETLIST: {
            int sel = (int)ui_stub.setlist_sel +
                      (int)clamp_delta(encoder_delta);
            sel %= setlist.count;
            if (sel < 0) sel += setlist.count;
            ui_stub.setlist_sel = (uint8_t)sel;
            break;
        }
        case UI_CONNECT:
            if (ui_stub.connect_edit) {
                connect_edit(encoder_delta > 0 ? 1 : -1);
            } else {
                int sel = (int)ui_stub.connect_sel +
                          (int)clamp_delta(encoder_delta);
                sel %= FLIP_CONNECT_COUNT;
                if (sel < 0) sel += FLIP_CONNECT_COUNT;
                ui_stub.connect_sel = (uint8_t)sel;
            }
            break;
        case UI_SYSTEM: {
            int sel = (int)ui_stub.system_sel +
                      (int)clamp_delta(encoder_delta);
            sel %= FLIP_SYSTEM_COUNT;
            if (sel < 0) sel += FLIP_SYSTEM_COUNT;
            ui_stub.system_sel = (uint8_t)sel;
            break;
        }
        case UI_NAM: { /* encoder: input trim */
            const flip_nam_status_t *st = flip_nam_status();
            flip_nam_set_gains(
                (uint16_t)((int)st->input_gain_pct +
                           clamp_delta(encoder_delta)),
                st->output_gain_pct);
            break;
        }
        case UI_PEDALBOARD: { /* encoder selects the pedal */
            int sel = (int)ui_stub.pedal_sel +
                      (int)clamp_delta(encoder_delta);
            sel %= FLIP_PEDAL_SLOTS;
            if (sel < 0) sel += FLIP_PEDAL_SLOTS;
            ui_stub.pedal_sel = (uint8_t)sel;
            break;
        }
        case UI_TUNER: break; /* shell: nothing to edit */
        default: flip_app_edit_param(encoder_delta); break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* UI rendering (240x240 RGB565 framebuffer)                          */
/* ------------------------------------------------------------------ */

#define FB_W FLIP_LCD_WIDTH
#define FB_H FLIP_LCD_HEIGHT

/* aligned(4) even on host: fb_clear stores two pixels per word. */
static FLIP_POOL __attribute__((aligned(4))) flip_color_t fb[FB_W * FB_H];

static void fb_clear(flip_color_t c)
{
    /* Full-frame clear is the single biggest render cost after the
     * LCD blit (57600 px at -Os, audio ISR preempting): store a
     * duplicated-pixel word at a time, same pixels. FB_W*FB_H is
     * even, so no tail. */
    uint32_t pair = ((uint32_t)c << 16) | c;
    uint32_t *words = (uint32_t *)(void *)fb;
    for (uint32_t i = 0; i < (FB_W * FB_H) / 2u; i++) words[i] = pair;
}

/* ------------------------------------------------------------------ */
/* UI foundation (stage 0, docs/ui-foundation.md): exact mockup       */
/* tokens, 2bpp Archivo/Plex bitmap text, primitives, status bar,     */
/* topbar and hint pill. Every screen renders in this system.      */
/* 5x7 font until their faithful stage lands; HOME is stage 1.        */
/* ------------------------------------------------------------------ */

#include "flip_fonts.h"

static flip_color_t ui_blend(flip_color_t fg, flip_color_t bg,
                             uint8_t level) /* 0..3 */
{
    if (level == 0) return bg;
    if (level == 3) return fg;
    uint32_t fr = (fg >> 11) & 31u, fg_ = (fg >> 5) & 63u, fb_ = fg & 31u;
    uint32_t br = (bg >> 11) & 31u, bg_ = (bg >> 5) & 63u, bb = bg & 31u;
    uint32_t r = (fr * level + br * (3u - level) + 1u) / 3u;
    uint32_t g = (fg_ * level + bg_ * (3u - level) + 1u) / 3u;
    uint32_t b = (fb_ * level + bb * (3u - level) + 1u) / 3u;
    return (flip_color_t)((r << 11) | (g << 5) | b);
}

static void ui_px(int x, int y, flip_color_t c)
{
    if (x >= 0 && x < FB_W && y >= 0 && y < FB_H)
        fb[y * FB_W + x] = c;
}

static void ui_rect(int x, int y, int w, int h, flip_color_t c)
{
    /* Clip once, then fill row spans directly: ui_px re-checked
     * both bounds (and recomputed y*FB_W) for every pixel. */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > FB_W) w = FB_W - x;
    if (y + h > FB_H) h = FB_H - y;
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) {
        flip_color_t *row = &fb[(y + j) * FB_W + x];
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

static void ui_line(int x0, int y0, int x1, int y1, flip_color_t c)
{
    int dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int dy = y1 > y0 ? y0 - y1 : y1 - y0;
    int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        ui_px(x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* Rounded rect fill / 1px outline (mockup radii 2..4). */
static bool ui_corner_cut(int i, int j, int w, int h, int r)
{
    int cx = i < r ? r - 1 - i : (i >= w - r ? i - (w - r) : -1);
    int cy = j < r ? r - 1 - j : (j >= h - r ? j - (h - r) : -1);
    if (cx < 0 || cy < 0) return false;
    return cx * cx + cy * cy > r * r - r;
}
/* Left inset of row j of a rounded rect: the first i that is not
 * corner-cut. The cut is symmetric in i, so the row span is
 * [inset, w-inset); interior rows (r <= j < h-r) have inset 0.
 * Only the r corner columns are ever tested, never the interior:
 * the old per-pixel scan ran ui_corner_cut (two multiplies) over
 * every pixel of every panel/block, and the outline variant ran
 * it five times per pixel to find a 1px edge. Pixels are identical
 * (pinned by the scripted-input frame hashes). */
static int ui_rrect_inset(int j, int w, int h, int r)
{
    if (j >= r && j < h - r) return 0;
    int inset = 0;
    while (inset < r && ui_corner_cut(inset, j, w, h, r)) inset++;
    return inset;
}
static void ui_rrect(int x, int y, int w, int h, int r, flip_color_t c)
{
    if (w <= 2 * r || h <= 2 * r) { /* tiny: keep the exact scan */
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++)
                if (!ui_corner_cut(i, j, w, h, r)) ui_px(x + i, y + j, c);
        return;
    }
    for (int j = 0; j < h; j++) {
        int inset = ui_rrect_inset(j, w, h, r);
        ui_rect(x + inset, y + j, w - 2 * inset, 1, c);
    }
}
static void ui_rrect_outline(int x, int y, int w, int h, int r,
                             flip_color_t c)
{
    if (w <= 2 * r + 2 || h <= 2 * r + 2) { /* tiny: exact scan */
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++) {
                if (ui_corner_cut(i, j, w, h, r)) continue;
                bool edge = i == 0 || j == 0 || i == w - 1 || j == h - 1 ||
                    ui_corner_cut(i - 1, j, w, h, r) ||
                    ui_corner_cut(i + 1, j, w, h, r) ||
                    ui_corner_cut(i, j - 1, w, h, r) ||
                    ui_corner_cut(i, j + 1, w, h, r);
                if (edge) ui_px(x + i, y + j, c);
            }
        return;
    }
    /* Top/bottom rows are solid spans between the corner insets;
     * interior rows contribute only i=0 and i=w-1; corner rows
     * contribute only their r+1 columns at each end (a pixel
     * further in has no cut neighbour and is on no border). */
    for (int j = 0; j < h; j++) {
        if (j == 0 || j == h - 1) {
            int inset = ui_rrect_inset(j, w, h, r);
            ui_rect(x + inset, y + j, w - 2 * inset, 1, c);
        } else if (j > r && j < h - 1 - r) {
            ui_px(x, y + j, c);
            ui_px(x + w - 1, y + j, c);
        } else {
            for (int k = 0; k <= r; k++) {
                int cols[2] = { k, w - 1 - k };
                for (int s = 0; s < 2; s++) {
                    int i = cols[s];
                    if (ui_corner_cut(i, j, w, h, r)) continue;
                    bool edge = i == 0 || i == w - 1 ||
                        ui_corner_cut(i - 1, j, w, h, r) ||
                        ui_corner_cut(i + 1, j, w, h, r) ||
                        ui_corner_cut(i, j - 1, w, h, r) ||
                        ui_corner_cut(i, j + 1, w, h, r);
                    if (edge) ui_px(x + i, y + j, c);
                }
            }
        }
    }
}

/* Thin bar (mockup .bar: 4px, r1, track #1d262e). */
static void ui_bar(int x, int y, int w, int h, uint32_t pct,
                   flip_color_t fill)
{
    if (pct > 100u) pct = 100u;
    ui_rrect(x, y, w, h, 1, UI_COL_TRACK);
    int fw = (int)(((uint32_t)w * pct) / 100u);
    if (fw > 0) ui_rrect(x, y, fw, h, 1, fill);
}

/* Glyph index: ASCII 0x20..0x7E -> 0..94, then the mockup extras
 * in gen_fonts.py EXTRA order. Returns bytes consumed, -1 = skip. */
static int ui_glyph_index(const char *s, int *idx)
{
    static const char *extras[] = {
        "\xC2\xB7", "\xE2\x86\x92", "\xE2\x86\x90", "\xE2\x80\xBA",
        "\xE2\x80\xB9", "\xC3\x97", "\xE2\x88\x92", "\xE2\x80\x93",
        "\xE2\x80\x94", "\xC2\xB0", "\xE2\x80\xA2", "\xE2\x86\x91",
        "\xE2\x86\x93"
    };
    unsigned char c = (unsigned char)s[0];
    if (c >= 0x20 && c <= 0x7E) { *idx = c - 0x20; return 1; }
    for (int i = 0; i < 13; i++) {
        size_t n = strlen(extras[i]);
        if (strncmp(s, extras[i], n) == 0) { *idx = 95 + i; return (int)n; }
    }
    *idx = -1;
    return 1;
}

static const ui_glyph_t *ui_glyph(const ui_font_t *f, int idx, char ch)
{
    if (f->big_map) {
        for (int i = 0; f->big_map[i]; i++)
            if (f->big_map[i] == ch) return &f->glyphs[i];
        return NULL;
    }
    if (idx < 0 || idx >= f->nglyphs) return NULL;
    return &f->glyphs[idx];
}

/* track16: letter-spacing in 1/16 px (mockup em values at size). */
static int ui_text_w(const ui_font_t *f, const char *s, int track16)
{
    int w16 = 0;
    while (*s) {
        int idx; int n = ui_glyph_index(s, &idx);
        const ui_glyph_t *g = ui_glyph(f, idx, *s);
        if (g) w16 += g->adv * 16 + track16;
        s += n;
    }
    return w16 > 0 ? (w16 - track16 + 15) / 16 : 0;
}

/* Draw at (x, baseline). Blends over whatever is in the framebuffer. */
static void ui_text(int x, int baseline, const ui_font_t *f,
                    const char *s, flip_color_t color, int track16)
{
    int x16 = x * 16;
    while (*s) {
        int idx; int n = ui_glyph_index(s, &idx);
        const ui_glyph_t *g = ui_glyph(f, idx, *s);
        if (g) {
            int gx = (x16 + 8) / 16 + g->xoff;
            int gy = baseline + g->yoff;
            /* 2bpp bits MSB-first, four per byte: walk the byte
             * and shift instead of dividing/modding per pixel. */
            const uint8_t *bits = &f->bits[g->off];
            uint8_t byte = 0;
            int shift = -2; /* reload on the first pixel */
            for (int j = 0; j < g->h; j++) {
                int py = gy + j;
                flip_color_t *row = (py >= 0 && py < FB_H)
                    ? &fb[py * FB_W] : NULL;
                for (int i = 0; i < g->w; i++) {
                    if (shift < 0) { byte = *bits++; shift = 6; }
                    uint8_t lv = (uint8_t)((byte >> shift) & 3u);
                    shift -= 2;
                    if (lv && row) {
                        int px = gx + i;
                        if (px >= 0 && px < FB_W)
                            row[px] = ui_blend(color, row[px], lv);
                    }
                }
            }
            x16 += g->adv * 16 + track16;
        }
        s += n;
    }
}

/* Baseline that centers CAP height (all HOME/status/topbar text is
 * caps or digits) in [y, y+h). Em-box centering sat Plex ~1px low
 * and Archivo ~1px high against chips, shells and LEDs; cap
 * centering aligns text, icons and bars on one optical center.
 * Cap heights measured from the generated glyphs: ~0.7em. */
static int ui_cap_baseline(const ui_font_t *f, int y, int h)
{
    int cap = (f->size * 7 + 5) / 10;
    return y + (h + cap) / 2;
}

/* Status icons, 12x12, from the mockup SVG paths scaled to 240. */
static void ui_icon_bt(int x, int y, flip_color_t c, bool off)
{
    /* M7 8l10 8-5 4V4l5 4L7 16 in a 24 box -> 12px */
    ui_line(x + 3, y + 4, x + 8, y + 8, c);
    ui_line(x + 8, y + 8, x + 6, y + 10, c);
    ui_line(x + 6, y + 2, x + 6, y + 10, c);
    ui_line(x + 6, y + 2, x + 8, y + 4, c);
    ui_line(x + 8, y + 4, x + 3, y + 8, c);
    if (off) ui_line(x, y + 10, x + 11, y + 1, c);
}
static void ui_icon_usb(int x, int y, flip_color_t c, bool off)
{
    ui_line(x + 6, y + 11, x + 6, y + 4, c);
    ui_line(x + 6, y + 4, x + 3, y + 2, c);
    ui_line(x + 6, y + 6, x + 9, y + 4, c);
    ui_rrect(x + 2, y, 3, 3, 1, c);      /* circle terminal */
    ui_rect(x + 8, y + 2, 3, 3, c);      /* square terminal */
    ui_line(x + 4, y + 11, x + 8, y + 11, c);
    if (off) ui_line(x, y + 10, x + 11, y + 1, c);
}

static const char *ui_mode_label(ui_mode_t m)
{
    static const char *labels[UI_MODE_COUNT] = {
        "HOME", "CHAIN", "PARAM", "TUNER", "METRO",
        "LOOPER", "SCENE", "SETTINGS", "STAGE", "PRESETS",
        "MODEL", "RENAME", "GLOBAL EQ", "SETLIST",
        "CONNECT", "SYSTEM", "NAM", "MORPH", "PITCH", "KEYS",
        "AUTO", "PEDALBOARD"
    };
    return labels[m];
}

/* Battery value/sub for UI rows: the honesty label is baked
 * into flip_battery_format_* (verified "NN%", stock-scale
 * "~NN% EST" with its interval in the sub-line, censored or
 * unknown "--%"), so no screen can render the estimate as a
 * plain percent. See flip_battery.h for the model. */
static void battery_value(char *buf, uint32_t cap)
{
    flip_battery_format_value(flip_battery_status(), buf, cap);
}
static void battery_sub(char *buf, uint32_t cap)
{
    flip_battery_format_sub(flip_battery_status(), buf, cap);
}

/* USB row value: OFF (no host), WAIT (attached, unconfigured),
 * MIDI (configured, editor live), AUDIO (a UAC direction is
 * streaming right now). */
static const char *usb_value(void)
{
    if (flip_usb_audio_capture_streaming() ||
        flip_usb_audio_playback_streaming())
        return "AUDIO";
    return flip_hal_usb_state() == FLIP_USB_CONFIGURED ? "MIDI" :
           flip_hal_usb_state() == FLIP_USB_ATTACHED ? "WAIT" :
                                                       "OFF";
}

/* Status bar (mockup): BT/USB icons, center alerts, battery.
 * Honest states: BLE stack exists but RF is UNVERIFIED, so
 * its icon renders OFF until a real link exists; the
 * USB icon follows the real device state (teal only once a host
 * configured the endpoints, slashed otherwise); battery shows
 * "~NN% EST" on the measured stock scale, "--%" in the
 * censored red/unknown zones, never an unlabelled percent
 * (divider unknown, flip_battery.h), and the shell fills on
 * that scale: amber outline/no fill in the red zone, teal
 * fill above it. With a verified calibration (simulated in
 * tests today) value and fill follow the percent instead. */
static void render_statusbar(void)
{
    ui_icon_bt(12, 10, UI_COL_ICONOFF, true);
    bool usb_on = flip_hal_usb_state() == FLIP_USB_CONFIGURED;
    ui_icon_usb(30, 10, usb_on ? UI_COL_TEAL : UI_COL_ICONOFF,
                !usb_on);
    char alerts[32] = "";
    uint32_t in_pct = (flip_fx.peak_in * 100u) >> 21;
    uint32_t out_pct = (flip_fx.peak_out * 100u) >> 21;
    if (flip_nam_dedicated()) {
        const flip_nam_status_t *st = flip_nam_status();
        in_pct = (uint32_t)st->peak_in * 100u / 32768u;
        out_pct = (uint32_t)st->peak_out * 100u / 32768u;
        snprintf(alerts, sizeof(alerts), "NAM");
    } else if (flip_nam_inchain()) {
        /* In-chain lite sounding: same NAM alert, peaks stay
         * the FX chain's (NAM feeds it, tails still run). */
        snprintf(alerts, sizeof(alerts), "NAM");
    }
    if (flip_looper_state() == FLIP_LOOP_REC ||
        flip_looper_state() == FLIP_LOOP_OVERDUB)
        snprintf(alerts + strlen(alerts),
                 sizeof(alerts) - strlen(alerts), "%sREC",
                 alerts[0] ? "  " : "");
    if (ui_stub.tuner_mute)
        snprintf(alerts + strlen(alerts), sizeof(alerts) - strlen(alerts),
                 "%sMUTE", alerts[0] ? "  " : "");
    if (flip_power_status()->low)
        snprintf(alerts + strlen(alerts), sizeof(alerts) - strlen(alerts),
                 "%sLOW", alerts[0] ? "  " : "");
    if (flip_power_status()->charge == FLIP_POWER_CHARGING)
        snprintf(alerts + strlen(alerts), sizeof(alerts) - strlen(alerts),
                 "%sCHG", alerts[0] ? "  " : "");
    if (in_pct >= 98u || out_pct >= 98u)
        snprintf(alerts + strlen(alerts), sizeof(alerts) - strlen(alerts),
                 "%sCLIP", alerts[0] ? "  " : "");
    if (alerts[0]) {
        int w = ui_text_w(&FONT_PLEX500_9, alerts, 0); /* .1em */
        ui_text((FB_W - w) / 2, ui_cap_baseline(&FONT_PLEX500_9, 8, 16),
                &FONT_PLEX500_9, alerts, UI_COL_AMBER, 0);
    }
    /* Battery: percent + shell + nub (mockup geometry). */
    {
        const flip_battery_status_t *b = flip_battery_status();
        char pct[12]; /* "~95% EST" + NUL */
        battery_value(pct, sizeof(pct));
        flip_color_t bc = UI_COL_DIM;
        if (b->state == FLIP_BATTERY_LOW ||
            b->state == FLIP_BATTERY_CRITICAL ||
            (b->percent < 0 && b->zone == FLIP_BATTERY_ZONE_RED))
            bc = UI_COL_AMBER;
        else if (b->fill_permille > 0)
            bc = UI_COL_TEAL;
        int shell_x = 228 - 4 - 3 - 22;
        int pw = ui_text_w(&FONT_PLEX500_10, pct, 0);
        ui_text(shell_x - 4 - pw,
                ui_cap_baseline(&FONT_PLEX500_10, 8, 16),
                &FONT_PLEX500_10, pct, bc, 0);
        flip_color_t shell = (b->percent < 0 &&
                              b->zone == FLIP_BATTERY_ZONE_RED)
                                 ? UI_COL_AMBER : UI_COL_DIM;
        ui_rrect_outline(shell_x, 11, 22, 10, 2, shell);
        ui_rect(shell_x + 23, 14, 2, 4, shell);
        if (b->fill_permille > 0) {
            int fill = (20 * b->fill_permille) / 1000;
            if (fill < 2) fill = 2; /* visible sliver when low */
            ui_rect(shell_x + 1, 12, fill, 8, bc);
        }
    }
    ui_rect(12, 23, FB_W - 24, 1, UI_COL_LINE); /* hairline */
}

/* Topbar (mockup): HOME/STAGE = chip P## + preset name 16px +
 * scene tag or UNSAVED; other screens = title 14 + sub 8 + meta. */
static void render_header(void)
{
    render_statusbar();
    char buf[24];
    if (ui_mode == UI_STAGE) return; /* body carries P## + name */
    if (ui_mode == UI_HOME) {
        snprintf(buf, sizeof(buf), "P%02u", flip_preset_slot + 1);
        int cw = ui_text_w(&FONT_PLEX500_10, buf, 0) + 12;
        ui_rrect_outline(12, 31, cw, 16, 2,
                         ui_blend(UI_COL_CYAN, UI_COL_BG, 2));
        ui_text(18, ui_cap_baseline(&FONT_PLEX500_10, 31, 16),
                &FONT_PLEX500_10, buf, UI_COL_CYAN, 0);
        const flip_preset_t *preset = flip_app_current_preset();
        ui_text(12 + cw + 8, ui_cap_baseline(&FONT_ARCH500_16, 28, 22),
                &FONT_ARCH500_16, preset->name, UI_COL_INK, 3);
        if (preset_dirty) {
            int w = ui_text_w(&FONT_PLEX500_9, "UNSAVED", 0);
            ui_text(228 - w, ui_cap_baseline(&FONT_PLEX500_9, 28, 22),
                    &FONT_PLEX500_9, "UNSAVED", UI_COL_AMBER, 0);
        } else {
            if (flip_nam_dedicated())
                snprintf(buf, sizeof(buf), "NAM ON");
            else if (setlist.active)
                snprintf(buf, sizeof(buf), "SET %u/%u",
                         setlist.pos + 1u, setlist.count);
            else
                snprintf(buf, sizeof(buf), "SCENE %c",
                         'A' + (ui_stub.scene & 3u));
            int w = ui_text_w(&FONT_PLEX500_9, buf, 0);
            ui_rrect(228 - w - 9, 37, 5, 5, 1, UI_COL_TEAL); /* bottom = text baseline */
            ui_text(228 - w, ui_cap_baseline(&FONT_PLEX500_9, 28, 22),
                    &FONT_PLEX500_9, buf, UI_COL_DIM, 0);
        }
    } else {
        static const char *subs[UI_MODE_COUNT] = {
            "", "8 BLOCKS", "", "A440 REFERENCE", "TEMPO",
            "LOOP", "SCENES A-D", "GENERAL", "", "80 SLOTS",
            "", "PRESET NAME", "5-BAND", "ORDERED",
            "BLE / FOOTSWITCH", "ABOUT", "A2-LITE DEDICATED",
            "PER-BLOCK", "HARMONIZER", "FM SYNTH + ARP",
            "LFO + ENVELOPE", "16 STOMP"
        };
        const char *title = ui_mode_label(ui_mode);
        const char *sub = subs[ui_mode];
        static char param_sub[24];
        if (ui_mode == UI_PARAM) {
            uint8_t mod = param_module(selected_param);
            const char *model = model_name(mod, model_current(mod));
            snprintf(param_sub, sizeof(param_sub), "%s \xC2\xB7 %s",
                     mod < 8 ? block_info[mod].label : "MASTER", model);
            sub = param_sub;
        }
        static char looper_sub[24];
        if (ui_mode == UI_LOOPER) {
            snprintf(looper_sub, sizeof(looper_sub), "%s LOOP",
                     flip_looper_mode() == 2 ? "12S" :
                     flip_looper_mode() == 1 ? "6S" : "3S");
            sub = looper_sub;
        }
        if (ui_mode == UI_MODEL)
            sub = model_block < 8 ? block_info[model_block].label
                                  : "MASTER";
        ui_text(12, ui_cap_baseline(&FONT_ARCH600_14, 28, 22),
                &FONT_ARCH600_14, title, UI_COL_INK, 22); /* .1em */
        int tw = ui_text_w(&FONT_ARCH600_14, title, 22);
        ui_text(12 + tw + 8, ui_cap_baseline(&FONT_ARCH500_9, 28, 22),
                &FONT_ARCH500_9, sub, UI_COL_DIM, 0);
        snprintf(buf, sizeof(buf), "P%02u/%02u", flip_preset_slot + 1,
                 FLIP_USER_PRESET_COUNT);
        int w = ui_text_w(&FONT_PLEX500_9, buf, 0);
        ui_text(228 - w, ui_cap_baseline(&FONT_PLEX500_9, 28, 22),
                &FONT_PLEX500_9, buf, UI_COL_DIM, 0);
    }
}

/* Hint pill (mockup .footer): inset 12, r4, bg #171e24, border,
 * 9px, left/right groups, **keys** in semibold ink. Shown 2.6 s
 * after input, overlays the bottom, layout never shifts. */
static int hint_group_w(const char *s)
{
    int w = 0; bool bold = false;
    while (*s) {
        if (s[0] == '*' && s[1] == '*') { bold = !bold; s += 2; continue; }
        char seg[48]; int n = 0;
        while (*s && !(s[0] == '*' && s[1] == '*') && n < 47)
            seg[n++] = *s++;
        seg[n] = '\0';
        w += ui_text_w(bold ? &FONT_ARCH500_9 : &FONT_ARCH400_9, seg, 0);
    }
    return w;
}
static void hint_group(int x, int baseline, const char *s)
{
    bool bold = false;
    while (*s) {
        if (s[0] == '*' && s[1] == '*') { bold = !bold; s += 2; continue; }
        char seg[48]; int n = 0;
        while (*s && !(s[0] == '*' && s[1] == '*') && n < 47)
            seg[n++] = *s++;
        seg[n] = '\0';
        const ui_font_t *f = bold ? &FONT_ARCH500_9 : &FONT_ARCH400_9;
        ui_text(x, baseline, f, seg, bold ? UI_COL_INK : UI_COL_DIM, 0);
        x += ui_text_w(f, seg, 0);
    }
}
static void render_footer(const char *left, const char *right)
{
    if ((int32_t)(hint_deadline_ms - flip_hal_ms()) <= 0) return;
    ui_rrect(12, FB_H - 26, FB_W - 24, 20, 4, UI_COL_FOOTER);
    ui_rrect_outline(12, FB_H - 26, FB_W - 24, 20, 4, UI_COL_LINE);
    int base = ui_cap_baseline(&FONT_ARCH500_9, FB_H - 26, 20);
    hint_group(20, base, left);
    hint_group(FB_W - 20 - hint_group_w(right), base, right);
}

/* NAM in-chain explicit UI: the DSP skips DRIVE (module 2) and
 * AMP (module 3) while in-chain lite sounds (flip_fx nam_insert).
 * The capture itself must be visible in the chain, so the first
 * DRIVE/AMP position in preset order renders as an active NAM
 * block (capture name underneath); the other position stays
 * grey/faint with an amber edge -- never red (mockup token rule).
 * Preset state is untouched: edits still land and are heard
 * again when in-chain switches off. */
static bool nam_inchain_block(uint8_t mod)
{
    return flip_nam_inchain() && (mod == 2 || mod == 3);
}
/* Module whose chain position the NAM block occupies: the first
 * of DRIVE/AMP in preset order (0xFF when not in-chain). */
static uint8_t nam_shown_module(void)
{
    if (!flip_nam_inchain()) return 0xFFu;
    uint8_t order[8];
    chain_order(order);
    for (int i = 0; i < 8; i++)
        if (order[i] == 2 || order[i] == 3) return order[i];
    return 0xFFu;
}
static bool nam_shown_block(uint8_t mod)
{
    return mod == nam_shown_module();
}
static bool nam_ghost_block(uint8_t mod)
{
    return nam_inchain_block(mod) && !nam_shown_block(mod);
}
/* Capture label for the NAM block's model line. */
static const char *nam_capture_label(char *buf, size_t cap)
{
    const flip_nam_status_t *st = flip_nam_status();
    if (st->loaded && st->name[0])
        snprintf(buf, cap, "%s", st->name);
    else
        snprintf(buf, cap, "A2-LITE");
    return buf;
}
/* Encoder/PARA cursor sits on a DRIVE/AMP block in this screen. */
static bool nam_inchain_focused(void)
{
    if (!flip_nam_inchain()) return false;
    switch (ui_mode) {
    case UI_HOME: case UI_STAGE: case UI_CHAIN:
        /* The NAM block itself needs no warning; only the
         * remaining ghost DRIVE/AMP position does. */
        return nam_ghost_block(
            chain_row_module(ui_stub.chain_sel));
    case UI_PEDALBOARD: {
        /* Ghost pedal = second DRIVE/AMP slot in board order;
         * the first one renders as the NAM pedal. */
        int seen = 0;
        for (int slot = 0; slot < FLIP_PEDAL_SLOTS; slot++) {
            uint8_t t = pedalboard_cfg.slot_target[slot];
            if (t != FLIP_PEDAL_DRIVE && t != FLIP_PEDAL_AMP)
                continue;
            if (++seen == 2)
                return (int)(ui_stub.pedal_sel & 15u) == slot;
        }
        return false;
    }
    case UI_MODEL:
        return model_block == 2 || model_block == 3;
    default:
        return false;
    }
}
/* Bottom popup pill, persistent while the cursor stays on the
 * ghost DRIVE/AMP block (unlike the timed hint pill, no deadline):
 * drawn after the screen body in flip_app_render_ui, so it
 * replaces the hint pill in the same rect while focused. */
static void render_nam_inchain_popup(void)
{
    if (!nam_inchain_focused()) return;
    static const char msg[] =
        "NAM IN-CHAIN - DRIVE/AMP unavailable";
    ui_rrect(12, FB_H - 26, FB_W - 24, 20, 4, UI_COL_FOOTER);
    ui_rrect_outline(12, FB_H - 26, FB_W - 24, 20, 4, UI_COL_AMBER);
    int w = ui_text_w(&FONT_ARCH500_9, msg, 0);
    ui_text((FB_W - w) / 2,
            ui_cap_baseline(&FONT_ARCH500_9, FB_H - 26, 20),
            &FONT_ARCH500_9, msg, UI_COL_AMBER, 0);
}

/* Meters (mockup): 3px teal tracks, dB readout, CLIP label+LED. */
static int peak_db(uint32_t pct)
{
    static const struct { uint32_t pct; int db; } t[] = {
        {100, 0}, {89, -1}, {79, -2}, {71, -3}, {63, -4}, {56, -5},
        {50, -6}, {45, -7}, {40, -8}, {35, -9}, {32, -10}, {28, -11},
        {25, -12}, {22, -13}, {20, -14}, {18, -15}, {16, -16},
        {14, -17}, {13, -18}, {11, -19}, {10, -20}, {9, -21},
        {8, -22}, {7, -23}, {6, -24}, {5, -26}, {4, -28}, {3, -30},
        {2, -34}, {1, -40}
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        if (pct >= t[i].pct) return t[i].db;
    return -60;
}
static void render_meter_row(int y, const char *label, uint32_t pct)
{
    /* Row box [y, y+12): cap-centered baseline (was em-box with
     * h=0, which put the text ~4px high, into the hairline above).
     * Columns: label 12, track 40..175, dB right-aligned at 183,
     * CLIP 195, LED 223..228. Track (3px) and LED (5px) share the
     * cap center line. No letter-spacing at 9px (variant C rule). */
    char buf[16];
    int base = ui_cap_baseline(&FONT_PLEX500_9, y, 12);
    ui_text(12, base, &FONT_PLEX500_9, label, UI_COL_DIM, 0);
    ui_bar(40, y + 5, 135, 3, pct, UI_COL_TEAL);
    if (pct == 0) snprintf(buf, sizeof(buf), "-inf dB");
    else snprintf(buf, sizeof(buf), "%d dB", peak_db(pct));
    int w = ui_text_w(&FONT_PLEX500_9, buf, 0);
    ui_text(183 - w, base, &FONT_PLEX500_9, buf, UI_COL_DIM, 0);
    ui_text(195, base, &FONT_PLEX500_9, "CLIP", UI_COL_DIM, 0);
    ui_rrect(223, y + 4, 5, 5, 1,
             pct >= 98u ? UI_COL_AMBER : UI_COL_EDGE);
}
static void render_meters(int y)
{
    render_meter_row(y, "IN", (flip_fx.peak_in * 100u) >> 21);
    render_meter_row(y + 12, "OUT", (flip_fx.peak_out * 100u) >> 21);
}

/* HOME (mockup stage 1): serpentine signal chain of tall panel
 * blocks (label 10 semibold + model 9 semibold (variant C)), IN/OUT tags, arrows,
 * param-card between hairlines, meters, info-strip. Block labels
 * are the mockup chain (GATE COMP DRIVE AMP / MOD CAB DLY REV).
 * Selection = block owning the
 * selected parameter (current semantics; mockup enc=block /
 * push=model lands with the MODEL screen stage). */
static void render_home(void)
{
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[40];
    static const struct { uint8_t bit; const char *label; } fx_ind[] = {
        { FLIP_FX_GATE, "GATE" }, { FLIP_FX_COMP, "COMP" },
        { FLIP_FX_DRIVE, "DRIVE" }, { FLIP_FX_AMP, "AMP" },
        { FLIP_FX_MOD, "MOD" },     { FLIP_FX_CAB, "CAB" },
        { FLIP_FX_DELAY, "DLY" }, { FLIP_FX_REVERB, "REV" },
    };
    uint8_t chain[8]; uint32_t cn = 0;
    for (uint32_t i = 0; i < 8 && cn < 6; i++) {
        uint8_t m = preset->fx.order[i];
        bool dup = false;
        for (uint32_t k = 0; k < cn; k++) dup |= chain[k] == m;
        if (m < 6 && !dup) chain[cn++] = m;
    }
    for (uint8_t m = 0; m < 6 && cn < 6; m++) {
        bool dup = false;
        for (uint32_t k = 0; k < cn; k++) dup |= chain[k] == m;
        if (!dup) chain[cn++] = m;
    }
    chain[6] = 6; chain[7] = 7;
    const char *models[8];
    models[0] = "THR"; /* THRESH = 38px in a 41px block */ models[1] = "LEVEL";
    models[2] = drive_model_name(preset->fx.drive_model);
    models[3] = preset->fx.amp_model == 19 ? "ACOU" :
                amp_model_name(preset->fx.amp_model);
    models[4] = preset->fx.mod_model == FLIP_MOD_CHORUS ? "CHOR" :
                preset->fx.mod_model == FLIP_MOD_TREMOLO ? "TREM" :
                preset->fx.mod_model == FLIP_MOD_FLANGER ? "FLANGE" :
                preset->fx.mod_model == FLIP_MOD_VIBRATO ? "VIBRA" :
                preset->fx.mod_model == FLIP_MOD_AUTO_WAH ? "WAH" :
                preset->fx.mod_model == FLIP_MOD_RING_MOD ? "RING" :
                preset->fx.mod_model == FLIP_MOD_BITCRUSHER ? "CRUSH" :
                preset->fx.mod_model == FLIP_MOD_SLICER ? "SLICE" :
                preset->fx.mod_model == FLIP_MOD_LOFI_RADIO ? "LO-FI" :
                mod_model_name(preset->fx.mod_model);
    {   /* HOME block is 38px inner: short cab labels only. */
        static const char *cab_short[FLIP_CAB_MODEL_COUNT] = {
            "2X12", "1X12", "4X12", "IR", "1X10", "2X10", "4X10",
            "1X15", "2X15", "OP1X12", "OP2X12", "CL2X12",
            "VN4X12", "MD4X12", "BR1X12", "DK2X12", "SC4X12",
            "MID2X12", "SM1X8", "SUB2X12", "AIR2X12"
        };
        models[5] = cab_short[preset->fx.cab_model <
                              FLIP_CAB_MODEL_COUNT ?
                              preset->fx.cab_model : 0];
    }
    models[6] = preset->fx.delay_model == 3 ? "PING" :
                preset->fx.delay_model == FLIP_DELAY_DUCKING ? "DUCK" :
                preset->fx.delay_model == FLIP_DELAY_MODULATED ? "MOD" :
                preset->fx.delay_model == 0 ? "DIG" :
                preset->fx.delay_model == 1 ? "ANA" :
                preset->fx.delay_model == 7 ? "REV" :
                delay_model_name(preset->fx.delay_model);
    models[7] = preset->fx.reverb_model == 3 ? "SPRG" :
                preset->fx.reverb_model == 5 ? "SHIM" :
                reverb_model_name(preset->fx.reverb_model);
    /* Geometry from the CSS at 240: pad 12, io-tag 20, gaps 2,
     * arrows ~6, blocks 41 wide, rows 36 tall, arrow-down 6. */
    for (int row = 0; row < 2; row++) {
        int y = 56 + row * 42;
        const char *io = row == 0 ? "IN" : "OUT";
        int iw = ui_text_w(&FONT_PLEX500_9, io, 0);
        ui_text(28 - iw, ui_cap_baseline(&FONT_PLEX500_9, y, 36),
                &FONT_PLEX500_9, io, UI_COL_DIM, 0);
        for (int col = 0; col < 4; col++) {
            int i = row == 0 ? col : 7 - col; /* serpentine */
            uint8_t mod = chain[i];
            int x = 34 + col * 51;
            bool on = (preset->fx.enabled & fx_ind[mod].bit) != 0;
            bool sel = chain_row_module(ui_stub.chain_sel) == mod;
            /* NAM in-chain: first DRIVE/AMP position is the
             * active NAM block; the other is ghosted (no panel
             * fill, grey text) with an amber edge. The cyan
             * inner outline still marks the encoder cursor. */
            bool nam_shown = nam_shown_block(mod);
            bool nam_off = nam_ghost_block(mod);
            if (nam_shown) on = true;
            ui_rrect(x, y, 41, 36, 4,
                     nam_off ? UI_COL_BG : UI_COL_PANEL);
            ui_rrect_outline(x, y, 41, 36, 4,
                             nam_off ? UI_COL_AMBER :
                             sel ? UI_COL_CYAN : UI_COL_LINE);
            if (sel) ui_rrect_outline(x + 1, y + 1, 39, 34, 3,
                                      UI_COL_CYAN);
            ui_rect(x + 1, y + 5, 2, 26,
                    nam_off ? UI_COL_AMBER :
                    on ? UI_COL_TEAL : UI_COL_EDGE);
            const char *label = nam_shown ? "NAM" : fx_ind[mod].label;
            /* One weight down from variant C (Pedro: too thick);
             * gamma levels kept, so stems stay visible at 9/10px.
             * Tracking 0: measured width == drawn width, centered. */
            int lw = ui_text_w(&FONT_ARCH500_10, label, 0);
            ui_text(x + (41 - lw) / 2, y + 16, &FONT_ARCH500_10, label,
                    nam_off ? UI_COL_DIM :
                    sel ? UI_COL_CYAN : on ? UI_COL_INK : UI_COL_DIM, 0);
            char cap_buf[16];
            const char *model = nam_shown
                ? nam_capture_label(cap_buf, sizeof(cap_buf))
                : models[mod];
            int mw = ui_text_w(&FONT_ARCH500_9, model, 0);
            while (mw > 38 && cap_buf[0] && nam_shown) {
                cap_buf[strlen(cap_buf) - 1] = '\0';
                mw = ui_text_w(&FONT_ARCH500_9, cap_buf, 0);
            }
            ui_text(x + 3 + (38 - mw) / 2, y + 27, &FONT_ARCH500_9, /* clear of teal edge */
                    model,
                    nam_off ? UI_COL_FAINT :
                    sel ? UI_COL_INK : on ? UI_COL_DIM : UI_COL_DIM, 0);
            if (col < 3) {
                const char *arrow = row == 0 ? "\xE2\x80\xBA" : "\xE2\x80\xB9";
                int aw = ui_text_w(&FONT_ARCH500_10, arrow, 0);
                ui_text(x + 41 + (10 - aw) / 2,
                        ui_cap_baseline(&FONT_ARCH500_10, y, 36),
                        &FONT_ARCH500_10, arrow, UI_COL_DIM, 0);
            }
        }
    }
    /* Serpentine turn at the right end: down chevron centered on
     * the last block column (187..228), in the 6px row gap. */
    int dw = ui_text_w(&FONT_ARCH500_10, "\xE2\x86\x93", 0);
    ui_text(207 - dw / 2, 98, &FONT_ARCH500_10, "\xE2\x86\x93",
            UI_COL_DIM, 0);
    /* Param-card between hairlines. */
    static const char *param_block_name[FLIP_PARAM_COUNT] = {
        "DRIVE", "AMP", "AMP", "AMP", "GATE",
        "COMP", "DLY", "DLY", "REV", "MASTER", "MOD", "MOD", "MOD"
    };
    static const char *param_short[FLIP_PARAM_COUNT] = {
        "GAIN", "BASS", "MID", "TREBLE", "THRESH",
        "LEVEL", "TIME", "MIX", "MIX", "LEVEL",
        "RATE", "DEPTH", "MIX"
    };
    int value = flip_app_param_value(selected_param);
    int bar_max = (selected_param == FLIP_PARAM_DELAY_MS) ? 900 : 100;
    ui_rect(12, 140, FB_W - 24, 1, UI_COL_LINE);
    ui_rect(12, 165, FB_W - 24, 1, UI_COL_LINE);
    int bx = 12;
    int pbase = ui_cap_baseline(&FONT_ARCH500_9, 141, 24);
    /* A DRIVE/AMP param is not heard while NAM in-chain sounds:
     * grey the card like the block (value itself stays editable). */
    bool nam_off = nam_inchain_block(param_module(selected_param));
    ui_text(bx, pbase, &FONT_ARCH500_9,
            param_block_name[selected_param],
            nam_off ? UI_COL_DIM : UI_COL_CYAN, 0);
    bx += ui_text_w(&FONT_ARCH500_9, param_block_name[selected_param], 0);
    snprintf(buf, sizeof(buf), " \xC2\xB7 %s", param_short[selected_param]);
    ui_text(bx, pbase, &FONT_ARCH500_9, buf,
            nam_off ? UI_COL_FAINT : UI_COL_DIM, 0);
    snprintf(buf, sizeof(buf), "%d", value);
    int vw = ui_text_w(&FONT_PLEX500_14, buf, 0);
    ui_text(228 - vw, ui_cap_baseline(&FONT_PLEX500_14, 141, 24),
            &FONT_PLEX500_14, buf,
            nam_off ? UI_COL_DIM : UI_COL_INK, 0);
    /* Grid: label zone 12..84, bar 92..196, value right at 228. */
    ui_bar(92, 151, 104, 4,
           (uint32_t)((value * 100) / bar_max),
           nam_off ? UI_COL_EDGE : UI_COL_CYAN);
    render_meters(170);
    /* Info-strip: BPM / scene / EXP / VOL (EXP % once a pedal
     * event arrives; em dash before that, never faked). */
    ui_rect(12, 196, FB_W - 24, 1, UI_COL_LINE);
    /* Columns: BPM 12, SCENE 78, EXP 150, VOL right at 228.
     * One shared cap baseline; labels Archivo 500 9, values Plex
     * 10. Beat dot bottom sits on the baseline. */
    int base = ui_cap_baseline(&FONT_PLEX500_10, 200, 12);
    ui_rrect(12, base - 5, 5, 5, 1, UI_COL_EDGE);
    snprintf(buf, sizeof(buf), "%u", ui_stub.metro_bpm);
    ui_text(21, base, &FONT_PLEX500_10, buf, UI_COL_INK, 0);
    int bw = ui_text_w(&FONT_PLEX500_10, buf, 0);
    ui_text(21 + bw + 4, base, &FONT_ARCH500_9, "BPM", UI_COL_DIM, 0);
    snprintf(buf, sizeof(buf), "SCENE %c", 'A' + (ui_stub.scene & 3u));
    ui_text(78, base, &FONT_PLEX500_10, buf, UI_COL_TEAL, 0);
    ui_text(150, base, &FONT_ARCH500_9, "EXP", UI_COL_DIM, 0);
    int ew = ui_text_w(&FONT_ARCH500_9, "EXP", 0);
    if (expr_seen) {
        snprintf(buf, sizeof(buf), "%u%%", expr_permille / 10u);
        ui_text(150 + ew + 4, base, &FONT_PLEX500_10, buf,
                UI_COL_INK, 0);
    } else {
        ui_text(150 + ew + 4, base, &FONT_PLEX500_10,
                "\xE2\x80\x94", UI_COL_DIM, 0);
    }
    if (ui_stub.tuner_mute) {
        int mw2 = ui_text_w(&FONT_PLEX500_10, "MUTE", 0);
        ui_text(228 - mw2, base, &FONT_PLEX500_10, "MUTE",
                UI_COL_AMBER, 0);
    } else {
        snprintf(buf, sizeof(buf), "%d",
                 flip_app_param_value(FLIP_PARAM_MASTER));
        int mw2 = ui_text_w(&FONT_PLEX500_10, buf, 0);
        ui_text(228 - mw2, base, &FONT_PLEX500_10, buf, UI_COL_INK, 0);
        int lw2 = ui_text_w(&FONT_ARCH500_9, "VOL", 0);
        ui_text(228 - mw2 - 4 - lw2, base, &FONT_ARCH500_9, "VOL",
                UI_COL_DIM, 0);
    }
    render_footer("**L/R** preset \xC2\xB7 **enc** block",
                  "**push** model");
}

/* ---- List component (mockup .rows/.row, stage A) ----
 * Row: hairline bottom, selection = panel bg + 2px cyan bar at
 * the left edge + cyan name (never a solid fill). Content zone
 * y 54..216 (below topbar, above the hint pill overlay). */
#define LIST_TOP 54
#define LIST_BOTTOM 216
static void ui_row_bg(int y, int h, bool sel)
{
    if (sel) {
        ui_rect(12, y, FB_W - 24, h, UI_COL_PANEL);
        ui_rect(12, y, 2, h, UI_COL_CYAN);
    }
    ui_rect(12, y + h - 1, FB_W - 24, 1, UI_COL_LINE);
}
/* ON/OFF pill (mockup .state): dot + mono label, right-aligned
 * to x=228. On = teal filled dot; off = dim hollow dot. */
static void ui_state_pill(int y, int h, bool on)
{
    const char *txt = on ? "ON" : "OFF";
    int tw = ui_text_w(&FONT_PLEX500_9, txt, 0);
    int base = ui_cap_baseline(&FONT_PLEX500_9, y, h);
    int dx = 228 - tw - 9;
    if (on) ui_rrect(dx, base - 5, 5, 5, 1, UI_COL_TEAL);
    else ui_rrect_outline(dx, base - 5, 5, 5, 1, UI_COL_DIM);
    ui_text(228 - tw, base, &FONT_PLEX500_9, txt,
            on ? UI_COL_TEAL : UI_COL_DIM, 0);
}
/* NAM in-chain state pill: hollow amber dot + NAM, in the ON/OFF
 * pill's geometry. The preset enable bit is not shown here --
 * a teal ON would claim DRIVE/AMP sound while NAM replaces them. */
static void ui_state_pill_nam(int y, int h)
{
    int tw = ui_text_w(&FONT_PLEX500_9, "NAM", 0);
    int base = ui_cap_baseline(&FONT_PLEX500_9, y, h);
    ui_rrect_outline(228 - tw - 9, base - 5, 5, 5, 1, UI_COL_AMBER);
    ui_text(228 - tw, base, &FONT_PLEX500_9, "NAM", UI_COL_AMBER, 0);
}
static void ui_text_right(int right, int baseline,
                          const ui_font_t *f, const char *txt,
                          flip_color_t c)
{
    ui_text(right - ui_text_w(f, txt, 0), baseline, f, txt, c, 0);
}

/* CHAIN (mockup): block list, idx + name + model, value, ON/OFF
 * pill. DSP% omitted: per-block load is not measured on device,
 * and an invented percent would be fake. Encoder moves block,
 * L/R moves parameter, PARA opens MODEL, PUSH edits (CAB
 * have no editable param: PUSH opens MODEL). */
static void render_chain(void)
{
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[32];
    uint8_t order[8];
    chain_order(order);
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < CHAIN_ROWS; row++) {
        int y = LIST_TOP + row * 18;
        bool sel = row == ui_stub.chain_sel;
        uint8_t mod = row < 8 ? order[row] : 8;
        bool on = mod >= 8 ||
                  (preset->fx.enabled & block_info[mod].bit) != 0;
        bool nam_shown = nam_shown_block(mod);
        bool nam_off = nam_ghost_block(mod);
        if (nam_shown) on = true;
        ui_row_bg(y, 18, sel);
        if (nam_off) {
            /* Amber edge over the row's left bar; a 1px cyan
             * line beside it keeps the cursor visible. */
            ui_rect(12, y, 2, 18, UI_COL_AMBER);
            if (sel) ui_rect(14, y, 1, 18, UI_COL_CYAN);
        }
        snprintf(buf, sizeof(buf), "%02d", row + 1);
        ui_text(18, ui_cap_baseline(&FONT_PLEX500_9, y, 18),
                &FONT_PLEX500_9, buf,
                nam_off ? UI_COL_FAINT : UI_COL_DIM, 0);
        const char *label = nam_shown ? "NAM" :
                            mod < 8 ? block_info[mod].label : "MASTER";
        int base = ui_cap_baseline(&FONT_ARCH600_12, y, 18);
        ui_text(42, base, &FONT_ARCH600_12, label,
                nam_off ? UI_COL_DIM :
                sel ? UI_COL_CYAN : on ? UI_COL_INK : UI_COL_DIM, 0);
        int x = 42 + ui_text_w(&FONT_ARCH600_12, label, 0) + 6;
        char cap_buf[FLIP_NAM_NAME_LEN + 1];
        const char *model = nam_shown
            ? nam_capture_label(cap_buf, sizeof(cap_buf))
            : model_name(mod, model_current(mod));
        ui_text(x, ui_cap_baseline(&FONT_ARCH400_9, y, 18),
                &FONT_ARCH400_9, model,
                nam_off ? UI_COL_FAINT : UI_COL_DIM, 0);
        /* Value: the selected param when it lives in this block,
         * else the block primary. CAB shows none. */
        int8_t primary = mod < 8 ? block_info[mod].primary
                                 : FLIP_PARAM_MASTER;
        int disp = param_module(selected_param) == mod
                       ? selected_param : primary;
        if (disp >= 0 && !nam_shown &&
            !(ui_stub.chain_move && sel)) {
            snprintf(buf, sizeof(buf), "%d",
                     flip_app_param_value((uint8_t)disp));
            ui_text_right(188, ui_cap_baseline(&FONT_PLEX500_11, y, 18),
                          &FONT_PLEX500_11, buf,
                          nam_off ? UI_COL_DIM :
                          sel ? UI_COL_INK : UI_COL_DIM);
        }
        if (nam_off) ui_state_pill_nam(y, 18);
        else if (mod < 8) ui_state_pill(y, 18, on);
        if (ui_stub.chain_move && sel)
            ui_text_right(188, ui_cap_baseline(&FONT_PLEX500_9, y, 18),
                          &FONT_PLEX500_9, "MOVE", UI_COL_AMBER);
    }
    if (ui_stub.chain_move)
        render_footer("**enc** move block",
                      "**push** done \xC2\xB7 tails fixed");
    else {
        /* Block-instance accounting (split/16): main 8 +
         * split path B + duplicate extras, max 16. Split
         * itself is edited in the editor (PIDs 45..61). */
        char left[40];
        snprintf(left, sizeof(left),
                 "**enc** block \xC2\xB7 BLK %u/%d",
                 (unsigned)flip_fx_block_count(&preset->fx),
                 FLIP_BLOCK_MAX);
        render_footer(left, "**hold para** board");
    }
}

/* PEDALBOARD (docs/pedalboard.md): 4x4 stompboxes, serpentine
 * signal flow, over the existing blocks. LED teal = on and
 * audible (heard morph-live params), amber = armed but path B
 * off, dark = off; cyan outline = cursor; A-D tag = footswitch
 * assignment. Name 10px + model 9px per box (51x36). */
static const char *pedal_model_label(uint8_t target, char *buf,
                                     size_t cap)
{
    const flip_fx_params_t *fx = &current_preset.fx;
    if (target < 8) return model_name(target, model_current(target));
    switch (target) {
    case FLIP_PEDAL_PITCH: return flip_pitch_mode_name(fx->pitch.mode);
    case FLIP_PEDAL_SPLIT: return amp_model_name(fx->split.amp_model);
    case FLIP_PEDAL_DRIVE2:
        return drive_model_name(fx->split.drive2_model);
    case FLIP_PEDAL_MOD_B: {
        static const char *lite[FLIP_SPLIT_MOD_COUNT] = {
            "OFF", "TREMOLO", "PHASER", "WAH"
        };
        return lite[fx->split.mod_model < FLIP_SPLIT_MOD_COUNT
                        ? fx->split.mod_model : 0];
    }
    case FLIP_PEDAL_GATE_B: return "THRESH";
    case FLIP_PEDAL_COMP_B: return "LEVEL";
    case FLIP_PEDAL_EQ_B:
        snprintf(buf, cap, "%+d", (int)fx->split.eq_mid - 50);
        return buf;
    default: return flip_auto_shape_name(fx->auto_cfg.lfo_shape);
    }
}
static void render_pedalboard(void)
{
    char buf[16];
    /* First DRIVE/AMP pedal in board order becomes the NAM
     * pedal while in-chain sounds; the second stays ghost. */
    int nam_slot = -1;
    if (flip_nam_inchain())
        for (int i = 0; i < FLIP_PEDAL_SLOTS; i++) {
            uint8_t t = pedalboard_cfg.slot_target[i];
            if (t == FLIP_PEDAL_DRIVE || t == FLIP_PEDAL_AMP) {
                nam_slot = i;
                break;
            }
        }
    for (uint8_t slot = 0; slot < FLIP_PEDAL_SLOTS; slot++) {
        int x, y, w, h;
        flip_pedalboard_rect(slot, &x, &y, &w, &h);
        uint8_t target = pedalboard_cfg.slot_target[slot];
        bool on = flip_pedalboard_target_on(&morph_live, target);
        bool audible =
            flip_pedalboard_target_audible(&morph_live, target);
        bool sel = slot == ui_stub.pedal_sel;
        /* NAM in-chain: first DRIVE/AMP pedal is the active
         * NAM pedal (teal LED); the other is ghosted with an
         * amber edge and a hollow amber LED (not the filled
         * amber of an armed-but-inaudible split pedal); cyan
         * inner outline still marks the cursor. */
        bool nam_shown = (int)slot == nam_slot;
        bool nam_off = nam_inchain_block(target) && !nam_shown;
        if (nam_shown) { on = true; audible = true; }
        if (audible && !nam_off) ui_rrect(x, y, w, h, 3, UI_COL_PANEL);
        ui_rrect_outline(x, y, w, h, 3,
                         nam_off ? UI_COL_AMBER :
                         sel ? UI_COL_CYAN
                             : audible ? UI_COL_TEAL : UI_COL_EDGE);
        if (nam_off && sel)
            ui_rrect_outline(x + 1, y + 1, w - 2, h - 2, 2,
                             UI_COL_CYAN);
        /* Footswitch tag A-D, top-left. */
        for (int i = 0; i < FLIP_PEDAL_FS_COUNT; i++) {
            if (pedalboard_cfg.fs_slot[i] != slot) continue;
            char tag[2] = { (char)('A' + i), '\0' };
            ui_text(x + 3, y + 10, &FONT_PLEX500_9, tag,
                    nam_off ? UI_COL_FAINT : UI_COL_CYAN, 0);
        }
        /* LED, top-right. */
        if (nam_off)
            ui_rrect_outline(x + w - 8, y + 3, 5, 5, 2, UI_COL_AMBER);
        else
            ui_rrect(x + w - 8, y + 3, 5, 5, 2,
                     audible ? UI_COL_TEAL
                             : on ? UI_COL_AMBER : UI_COL_EDGE);
        const char *name = nam_shown ? "NAM"
                                     : flip_pedalboard_name(target);
        int nw = ui_text_w(&FONT_ARCH600_10, name, 0);
        ui_text(x + (w - nw) / 2, y + 20, &FONT_ARCH600_10, name,
                nam_off ? UI_COL_DIM :
                sel ? UI_COL_CYAN : on ? UI_COL_INK : UI_COL_DIM, 0);
        char cap_buf[16];
        const char *model = nam_shown
            ? nam_capture_label(cap_buf, sizeof(cap_buf))
            : pedal_model_label(target, buf, sizeof(buf));
        char trunc[16];
        snprintf(trunc, sizeof(trunc), "%s", model);
        int mw = ui_text_w(&FONT_ARCH400_9, trunc, 0);
        while (mw > w - 4 && trunc[0]) {
            trunc[strlen(trunc) - 1] = '\0';
            mw = ui_text_w(&FONT_ARCH400_9, trunc, 0);
        }
        ui_text(x + (w - mw) / 2, y + 31, &FONT_ARCH400_9, trunc,
                nam_off || !on ? UI_COL_FAINT : UI_COL_DIM, 0);
        /* Cable stub to the next pedal in signal order. */
        if (slot + 1 < FLIP_PEDAL_SLOTS) {
            int nx, ny, nw2, nh2;
            flip_pedalboard_rect((uint8_t)(slot + 1), &nx, &ny,
                                 &nw2, &nh2);
            if (ny == y) /* same row: 4 px gap */
                ui_rect(nx > x ? x + w : nx + nw2, y + h / 2, 4, 1,
                        UI_COL_LINE);
            else /* row end: drop down the shared column */
                ui_rect(x + w / 2, y + h, 1, 4, UI_COL_LINE);
        }
    }
    render_footer("**push** stomp \xC2\xB7 **para** model",
                  "**L/R** move \xC2\xB7 **hold** FS");
}

/* Preset slot name/sub without loading it: saved record name
 * from the bank, else the factory preset the loader would use
 * (all 80 slots have a factory voicing). */
static bool preset_slot_info(uint8_t slot, char *name, size_t cap,
                             const char **sub)
{
    if (bank_open &&
        flip_bank_read(&bank, slot, serial_buf,
                       sizeof(serial_buf)) == FLIP_PRESET_SERIAL_SIZE &&
        flip_preset_deserialize(&preset_data, serial_buf,
                                sizeof(serial_buf)) == 0) {
        snprintf(name, cap, "%s", preset_data.name);
        *sub = "Saved";
        return true;
    }
    snprintf(name, cap, "%s", factory_preset_name(slot));
    *sub = "Factory";
    return false;
}

/* PRESETS (mockup): 6-row window over the 80 slots, CURRENT
 * tag on the loaded slot (UNSAVED amber when dirty). */
static void render_presets(void)
{
    char buf[32], name[FLIP_PRESET_NAME_LEN];
    int start = (int)ui_stub.presets_sel - 2;
    if (start > FLIP_USER_PRESET_COUNT - 6)
        start = FLIP_USER_PRESET_COUNT - 6;
    if (start < 0) start = 0;
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < 6; row++) {
        int slot = start + row;
        int y = LIST_TOP + row * 27;
        bool sel = slot == ui_stub.presets_sel;
        const char *sub;
        (void)preset_slot_info((uint8_t)slot, name, sizeof(name), &sub);
        ui_row_bg(y, 27, sel);
        snprintf(buf, sizeof(buf), "P%02d", slot + 1);
        ui_text(18, ui_cap_baseline(&FONT_PLEX500_9, y, 27),
                &FONT_PLEX500_9, buf,
                sel ? UI_COL_CYAN : UI_COL_DIM, 0);
        ui_text(48, y + 14, &FONT_ARCH600_12, name,
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
        ui_text(48, y + 24, &FONT_ARCH400_9, sub, UI_COL_DIM, 0);
        if (slot == flip_preset_slot) {
            if (preset_dirty)
                ui_text_right(228,
                              ui_cap_baseline(&FONT_PLEX500_9, y, 27),
                              &FONT_PLEX500_9, "UNSAVED", UI_COL_AMBER);
            else
                ui_text_right(228,
                              ui_cap_baseline(&FONT_PLEX500_9, y, 27),
                              &FONT_PLEX500_9, "CURRENT", UI_COL_TEAL);
        }
    }
    render_footer("**enc** slot \xC2\xB7 **L/R** page",
                  "**push** load");
}

/* MODEL (mockup): model list for one block. DRIVE/AMP/MOD/
 * DLY/REV/CAB have DSP models; GATE/COMP list one model.
 * L/R toggles the block on/off. */
static void render_model(void)
{
    static const char *drive_desc[FLIP_DRIVE_MODEL_COUNT] = {
        "Clean level push", "Mid gain breakup",
        "Saturated distortion", "Thick gated fuzz",
        "Warm saturated tape push", "Bass-cut bright push",
        "Preamp-style drive"
    };
    static const char *amp_desc[FLIP_AMP_MODEL_COUNT] = {
        "Clean headroom", "Edge-of-breakup crunch",
        "Forward-mid lead", "Upper-mid bite",
        "Warm low-mid sag", "Scooped high gain",
        "Bright chime clean", "Round warm clean",
        "Dark mellow clean", "Bright scooped clean",
        "Touch-sensitive edge", "Loose low-mid blues",
        "Classic rock stack", "Raw garage grit",
        "Thick fuzzy sludge", "Tight scooped thrash",
        "Modern tight gain", "Huge slow doom",
        "Singing solo lead", "Flat bright acoustic"
    };
    static const char *mod_desc[FLIP_MOD_MODEL_COUNT] = {
        "Stereo detune sweep", "Allpass phase sweep",
        "LFO volume pulse", "Short comb sweep",
        "Full-wet pitch wobble", "Rotating speaker swirl",
        "Envelope filter sweep", "Stereo widening copy",
        "Random jump wah per beat", "Carrier sideband clang",
        "Held samples, few bits", "Rhythmic gate pattern",
        "Small-speaker band dirt"
    };
    static const char *cab_desc[FLIP_CAB_MODEL_COUNT] = {
        "Balanced 2x12 FIR", "Dark tight 1x12 FIR",
        "Bright deep 4x12 FIR", "User IR, editor loaded",
        "Boxy small 1x10", "Punchy 2x10", "Round 4x10",
        "Deep dark 1x15", "Huge low 2x15",
        "Airy open 1x12", "Wide open 2x12",
        "Focused closed 2x12", "Warm vintage 4x12",
        "Tight modern 4x12", "Bright 1x12",
        "Dark 2x12", "Scooped 4x12", "Forward-mid 2x12",
        "Lo-fi small 1x8", "Sub-heavy 2x12", "Airy bright 2x12"
    };
    static const char *block_desc[9] = {
        "Threshold noise gate", "Level compressor", "",
        "", "", "",
        "", "", "Preset master level"
    };
    static const char *delay_desc[FLIP_DELAY_MODEL_COUNT] = {
        "Clean ping-pong taps", "Dark feedback repeats",
        "Saturated tape repeats", "Full left-right bounce",
        "Repeats duck under playing", "Dotted rhythm taps",
        "Half and full dual taps", "Backwards segment repeats",
        "Chorused modulated repeats"
    };
    static const char *reverb_desc[FLIP_REVERB_MODEL_COUNT] = {
        "Long hall tail", "Short room tail",
        "Bright plate tail", "Spring tank character",
        "Slow-attack swell tail", "Octave sheen tail",
        "Very long dark cloud",
        "Spring with attack drip"
    };
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[48];
    int n = model_count(model_block);
    bool on = model_block >= 8 ||
              (preset->fx.enabled & block_info[model_block].bit) != 0;
    /* NAM in-chain: the whole DRIVE/AMP model list is dimmed
     * (grey text, amber row edge + NAM pill, popup below);
     * picking a model still edits the preset, unheard until
     * in-chain switches off. */
    bool nam_off = nam_inchain_block(model_block);
    int row_h = n >= 6 ? 25 : n >= 4 ? 34 : n == 3 ? 44 : 64;
    /* Long lists (20 amps, 21 cabs) scroll in a 5-row window
     * that follows the selection; short lists show whole. */
    int visible = n > 6 ? 5 : n;
    int start = (int)ui_stub.model_sel - 2;
    if (start > n - visible) start = n - visible;
    if (start < 0) start = 0;
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < visible; row++) {
        int i = start + row;
        int y = LIST_TOP + row * row_h;
        bool sel = i == ui_stub.model_sel;
        bool active = i == model_current(model_block);
        ui_row_bg(y, row_h, sel);
        if (nam_off) {
            ui_rect(12, y, 2, row_h, UI_COL_AMBER);
            if (sel) ui_rect(14, y, 1, row_h, UI_COL_CYAN);
        }
        const char *name = model_name(model_block, (uint8_t)i);
        ui_text(18, y + row_h / 2 - 2, &FONT_ARCH600_12, name,
                nam_off ? UI_COL_DIM :
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
        ui_text(18, y + row_h / 2 + 12, &FONT_ARCH400_9,
                model_block == 2 ? drive_desc[i] :
                model_block == 3 ? amp_desc[i] :
                model_block == 4 ? mod_desc[i] :
                model_block == 5 ? cab_desc[i] :
                model_block == 6 ? delay_desc[i] :
                model_block == 7 ? reverb_desc[i] :
                                   block_desc[model_block],
                nam_off ? UI_COL_FAINT : UI_COL_DIM, 0);
        if (active)
            ui_text_right(228, y + row_h / 2 - 2, &FONT_PLEX500_9,
                          "ACTIVE",
                          nam_off ? UI_COL_AMBER : UI_COL_TEAL);
    }
    /* Params summary + block state, mockup .model-params. */
    int y = LIST_TOP + visible * row_h + 8;
    int8_t primary = model_block < 8
        ? block_info[model_block].primary : FLIP_PARAM_MASTER;
    if (primary >= 0 && n > visible)
        snprintf(buf, sizeof(buf), "%s %d  %d/%d",
                 flip_app_param_name((uint8_t)primary),
                 flip_app_param_value((uint8_t)primary),
                 (int)ui_stub.model_sel + 1, n);
    else if (primary >= 0)
        snprintf(buf, sizeof(buf), "%s %d",
                 flip_app_param_name((uint8_t)primary),
                 flip_app_param_value((uint8_t)primary));
    else if (n > visible)
        snprintf(buf, sizeof(buf), "Model %d/%d",
                 (int)ui_stub.model_sel + 1, n);
    else
        snprintf(buf, sizeof(buf), "No editable parameter yet");
    ui_text(12, y + 9, &FONT_PLEX500_9, buf,
            nam_off ? UI_COL_FAINT : UI_COL_DIM, 0);
    if (nam_off) ui_state_pill_nam(y, 12);
    else if (model_block < 8) ui_state_pill(y, 12, on);
    render_footer("**enc** model \xC2\xB7 **L/R** on/off",
                  "**vol-/+** block \xC2\xB7 **push** apply");
}

/* PARAM (mockup, stage B): parameter tabs of the block, big
 * 48px mono value + unit, thin bar, range row, related params.
 * L/R moves parameter (tabs follow across blocks), encoder
 * edits, PUSH/HOME returns to CHAIN. EXP shows the real
 * assignment (default master; pedal transport not wired yet). */
static void render_param(void)
{
    static const uint16_t param_pid[FLIP_PARAM_COUNT] = {
        FLIP_PID_DRIVE, FLIP_PID_BASS, FLIP_PID_MID, FLIP_PID_TREBLE,
        FLIP_PID_GATE, FLIP_PID_COMP, FLIP_PID_DELAY_MS,
        FLIP_PID_DELAY_MIX, FLIP_PID_REVERB_MIX, FLIP_PID_MASTER,
        FLIP_PID_MOD_RATE, FLIP_PID_MOD_DEPTH, FLIP_PID_MOD_MIX
    };
    static const char *param_short[FLIP_PARAM_COUNT] = {
        "GAIN", "BASS", "MID", "TREBLE", "THRESH",
        "LEVEL", "TIME", "MIX", "MIX", "LEVEL",
        "RATE", "DEPTH", "MIX"
    };
    static const char *curve_names[] = { "LINEAR", "LOG", "EXP",
                                         "STEP" };
    const flip_param_meta_t *meta =
        flip_param_meta(param_pid[selected_param]);
    char buf[40];
    int value = flip_app_param_value(selected_param);
    int lo = meta ? (int)meta->min : 0;
    int hi = meta ? (int)meta->max : 100;
    uint8_t mod = param_module(selected_param);
    /* Tabs: every editable param of this block. */
    int tx = 12;
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++) {
        if (param_module(i) != mod) continue;
        bool sel = i == selected_param;
        int tw = ui_text_w(&FONT_ARCH600_10, param_short[i], 0);
        ui_text(tx, 68, &FONT_ARCH600_10, param_short[i],
                sel ? UI_COL_CYAN : UI_COL_DIM, 0);
        if (sel) ui_rect(tx, 72, tw, 2, UI_COL_CYAN);
        tx += tw + 16;
    }
    ui_rect(12, 74, FB_W - 24, 1, UI_COL_LINE);
    /* Big value + unit. */
    snprintf(buf, sizeof(buf), "%d", value);
    ui_text(12, 138, &FONT_PLEX500_48, buf, UI_COL_INK, 0);
    int vw = ui_text_w(&FONT_PLEX500_48, buf, 0);
    const char *unit = selected_param == FLIP_PARAM_DELAY_MS
                           ? "ms" : "/100";
    ui_text(12 + vw + 4, 138, &FONT_PLEX500_10, unit, UI_COL_DIM, 0);
    if (preset_dirty) {
        int uw = ui_text_w(&FONT_PLEX500_10, unit, 0);
        ui_text(12 + vw + 8 + uw, 138, &FONT_PLEX500_10, "UNSAVED",
                UI_COL_AMBER, 0);
    }
    /* Thin bar + range row. */
    ui_bar(12, 150, FB_W - 24, 4,
           (uint32_t)(((value - lo) * 100) / (hi - lo)), UI_COL_CYAN);
    snprintf(buf, sizeof(buf), "%d", lo);
    ui_text(12, 168, &FONT_PLEX500_9, buf, UI_COL_DIM, 0);
    snprintf(buf, sizeof(buf), "%s \xC2\xB7 %s",
             flip_app_param_name(selected_param),
             meta ? curve_names[meta->curve & 3u] : "LINEAR");
    int cw = ui_text_w(&FONT_ARCH500_9, buf, 0);
    ui_text((FB_W - cw) / 2, 168, &FONT_ARCH500_9, buf, UI_COL_DIM, 0);
    snprintf(buf, sizeof(buf), "%d", hi);
    ui_text_right(228, 168, &FONT_PLEX500_9, buf, UI_COL_DIM);
    /* Related: previous/next parameter, two columns. */
    ui_rect(12, 178, FB_W - 24, 1, UI_COL_LINE);
    uint8_t prev = (uint8_t)((selected_param + FLIP_PARAM_COUNT - 1) %
                             FLIP_PARAM_COUNT);
    uint8_t next = (uint8_t)((selected_param + 1) % FLIP_PARAM_COUNT);
    ui_text(12, 194, &FONT_ARCH500_9, flip_app_param_name(prev),
            UI_COL_DIM, 0);
    snprintf(buf, sizeof(buf), "%d", flip_app_param_value(prev));
    ui_text(12, 208, &FONT_PLEX500_11, buf, UI_COL_INK, 0);
    ui_text(126, 194, &FONT_ARCH500_9, flip_app_param_name(next),
            UI_COL_DIM, 0);
    snprintf(buf, sizeof(buf), "%d", flip_app_param_value(next));
    ui_text(126, 208, &FONT_PLEX500_11, buf, UI_COL_INK, 0);
    ui_text_right(228, 194, &FONT_ARCH500_9, "EXP", UI_COL_DIM);
    {
        const flip_param_meta_t *em =
            flip_param_meta(expr_assign_pid);
        ui_text_right(228, 208, &FONT_PLEX500_11,
                      em ? em->name : "\xE2\x80\x94", UI_COL_DIM);
    }
    render_footer("**enc** edit \xC2\xB7 **L/R** param",
                  "**push** chain");
}

/* Action chips (mockup .chips-row): equal flex cells, hairline
 * top + separators, active = teal text + 2px underline. */
static void ui_chips(int y, const char *const *labels, int n,
                     int active)
{
    ui_rect(12, y, FB_W - 24, 1, UI_COL_LINE);
    int w = (FB_W - 24) / n;
    for (int i = 0; i < n; i++) {
        int x = 12 + i * w;
        if (i) ui_rect(x, y + 4, 1, 14, UI_COL_LINE);
        int tw = ui_text_w(&FONT_ARCH600_10, labels[i], 0);
        ui_text(x + (w - tw) / 2,
                ui_cap_baseline(&FONT_ARCH600_10, y + 2, 20),
                &FONT_ARCH600_10, labels[i],
                i == active ? UI_COL_TEAL : UI_COL_DIM, 0);
        if (i == active) ui_rect(x + 4, y + 21, w - 8, 2, UI_COL_TEAL);
    }
}
static void ui_text_center(int baseline, const ui_font_t *f,
                           const char *txt, flip_color_t c)
{
    ui_text((FB_W - ui_text_w(f, txt, 0)) / 2, baseline, f, txt, c, 0);
}

/* TUNER (mockup, stage C): 56px note + cyan octave, Hz, nearest
 * string, cents scale with needle, state chips. Real pitch from
 * flip_tools; no confident pitch = NO SIGNAL, never a fake note. */
static void render_tuner(void)
{
    static const char *names[12] = {
        "C", "C#", "D", "D#", "E", "F",
        "F#", "G", "G#", "A", "A#", "B"
    };
    static const struct { uint8_t midi; const char *label; } strings[] = {
        { 40, "STRING E2" }, { 45, "STRING A2" }, { 50, "STRING D3" },
        { 55, "STRING G3" }, { 59, "STRING B3" }, { 64, "STRING E4" }
    };
    const flip_tuner_result_t *t = flip_tools_poll();
    char buf[40];
    if (t->valid) {
        const char *note = names[t->midi % 12u];
        snprintf(buf, sizeof(buf), "%u", (unsigned)(t->midi / 12u) - 1u);
        int nw = ui_text_w(&FONT_PLEX500_56, note, 0);
        int ow = ui_text_w(&FONT_ARCH600_20, buf, 0);
        int x = (FB_W - nw - ow) / 2;
        ui_text(x, 116, &FONT_PLEX500_56, note, UI_COL_INK, 0);
        ui_text(x + nw, 82, &FONT_ARCH600_20, buf, UI_COL_CYAN, 0);
        snprintf(buf, sizeof(buf), "%u.%u Hz",
                 (unsigned)(t->freq_mhz / 1000u),
                 (unsigned)((t->freq_mhz % 1000u) / 100u));
        ui_text_center(136, &FONT_PLEX500_12, buf, UI_COL_DIM);
        const char *str = strings[0].label;
        int best = 1000;
        for (size_t i = 0; i < sizeof(strings) / sizeof(strings[0]); i++) {
            int d = (int)t->midi - strings[i].midi;
            if (d < 0) d = -d;
            if (d < best) { best = d; str = strings[i].label; }
        }
        ui_text_center(150, &FONT_ARCH500_9, str, UI_COL_DIM);
    } else {
        ui_text_center(116, &FONT_PLEX500_56, "--", UI_COL_DIM);
        ui_text_center(136, &FONT_PLEX500_12, "-- Hz", UI_COL_DIM);
        ui_text_center(150, &FONT_ARCH500_9, "NO SIGNAL", UI_COL_AMBER);
    }
    /* Cents scale: -50..+50, ticks every 10, needle. */
    ui_rect(20, 172, 200, 1, UI_COL_LINE);
    for (int c = -50; c <= 50; c += 10) {
        int x = 120 + c * 2;
        if (c == 0) ui_rect(x - 1, 165, 2, 14, UI_COL_TEAL);
        else ui_rect(x, 168, 1, 9, UI_COL_EDGE);
    }
    int cents = t->valid ? (int)t->cents : 0;
    if (cents < -50) cents = -50;
    if (cents > 50) cents = 50;
    ui_rect(120 + cents * 2 - 1, 160, 2, 20,
            t->valid ? UI_COL_CYAN : UI_COL_EDGE);
    ui_text(20, 190, &FONT_PLEX500_9, "-50", UI_COL_DIM, 0);
    ui_text_center(190, &FONT_PLEX500_9, "0", UI_COL_DIM);
    ui_text_right(220, 190, &FONT_PLEX500_9, "+50", UI_COL_DIM);
    const char *state = !t->valid ? "NO SIGNAL" :
        cents >= -5 && cents <= 5 ? "IN TUNE" :
        cents < 0 ? "FLAT" : "SHARP";
    const char *chips[3] = { state,
                             ui_stub.tuner_mute ? "MUTED" : "MUTE",
                             "A440" };
    ui_chips(196, chips, 3, t->valid && cents >= -5 && cents <= 5
                                ? 0 : ui_stub.tuner_mute ? 1 : -1);
    render_footer("**push** mute", "**HOME** menu");
}

/* METRO (mockup + drum machine): 56px BPM, tempo name, beat
 * dots, then the backing machine: pattern/state line, 16-step
 * K/S/H velocity grid with playhead, row chips (BPM / DRUMS /
 * LEVEL / SWING / FILL; L/R selects, encoder edits, PUSH taps
 * on the BPM row and starts/stops drums on drum rows). Click
 * and drums share the grid (flip_tools.h), so the beat dots
 * and the step playhead never disagree. */
static void render_metro(void)
{
    char buf[40];
    flip_drum_status_t ds;
    flip_drum_status(&ds);
    ui_text_center(62, &FONT_ARCH500_9, "TEMPO", UI_COL_DIM);
    snprintf(buf, sizeof(buf), "%u", ui_stub.metro_bpm);
    ui_text_center(116, &FONT_PLEX500_56, buf, UI_COL_INK);
    const char *tempo = ui_stub.metro_bpm < 60 ? "Largo" :
        ui_stub.metro_bpm < 76 ? "Adagio" :
        ui_stub.metro_bpm < 108 ? "Andante" :
        ui_stub.metro_bpm < 132 ? "Moderato" :
        ui_stub.metro_bpm < 168 ? "Allegro" : "Presto";
    snprintf(buf, sizeof(buf), "BPM \xC2\xB7 %s \xC2\xB7 %u/4",
             tempo, ui_stub.metro_sig);
    ui_text_center(132, &FONT_ARCH500_11, buf, UI_COL_DIM);
    uint32_t beat = flip_tools_metro_beat() % ui_stub.metro_sig;
    int total = ui_stub.metro_sig * 8 + (ui_stub.metro_sig - 1) * 12;
    for (uint8_t i = 0; i < ui_stub.metro_sig; i++) {
        int x = (FB_W - total) / 2 + i * 20;
        bool hit = i == beat;
        ui_rrect(x, 140, 8, 8, 1,
                 hit ? (i == 0 ? UI_COL_TEAL : UI_COL_CYAN)
                     : UI_COL_EDGE);
    }
    /* Drum status line: pattern, transport, level/swing/fill. */
    snprintf(buf, sizeof(buf), "DRUMS %s %s LV%u SW%u%s",
             flip_drum_pattern_name(ds.pattern),
             ds.armed ? "ARMED" : ds.playing ? "PLAY" : "STOP",
             ds.level, ds.swing, ds.fill ? " FILL" : "");
    ui_text_center(162, &FONT_PLEX500_9, buf,
                   ds.playing || ds.armed ? UI_COL_TEAL
                                          : UI_COL_DIM);
    /* 16-step grid: kick/snare/hat rows, velocity as fill
     * strength (accent solid, ghost outline, open hat amber),
     * playhead column highlighted while playing. */
    static const flip_color_t voice_col[FLIP_DRUM_VOICES] = {
        UI_COL_TEAL, UI_COL_CYAN, UI_COL_DIM
    };
    for (uint8_t step = 0; step < FLIP_DRUM_STEPS; step++) {
        int x = 17 + step * 13;
        if ((ds.playing || ds.armed) && step == ds.step) {
            ui_rrect(x - 1, 166, 13, 26, 2, UI_COL_PANEL);
            ui_rect(x - 1, 190, 13, 2, UI_COL_TEAL);
        }
        for (uint8_t v = 0; v < FLIP_DRUM_VOICES; v++) {
            uint8_t vel = flip_drum_pattern_step(ds.pattern, v,
                                                 step);
            int y = 168 + v * 8;
            if (!vel) {
                ui_rect(x + 4, y + 2, 3, 2, UI_COL_EDGE);
            } else if (vel == 1) {
                ui_rrect_outline(x, y, 11, 6, 1, voice_col[v]);
            } else {
                ui_rrect(x, y, 11, 6, 1,
                         vel >= 4 ? UI_COL_AMBER : voice_col[v]);
            }
        }
    }
    const char *chips[5] = { "BPM", "DRUM", "LVL", "SWG", "FILL" };
    ui_chips(196, chips, 5, ui_stub.drum_sel % 5);
    render_footer(ui_stub.drum_sel == 0
                      ? "**push** tap \xC2\xB7 **L/R** row"
                      : "**push** drums \xC2\xB7 **enc** edit",
                  "**HOME** menu");
}

/* LOOPER: progress ring with state/time center, parameter
 * chips (MODE/QUANT/SPEED/REV, L/R selects, encoder edits).
 * Real transport over flip_tools looper (HI 3 s / LONG 6 s /
 * XL 12 s mu-law, quantize grid, undo/redo; docs/looper.md). */
static void render_looper(void)
{
    static const char *states[] = { "STOP", "REC", "PLAY", "OVERDUB" };
    static const char *modes[] = { "HI 3S", "LONG 6S", "XL 12S" };
    static const char *quants[] = { "Q OFF", "Q BEAT", "Q BAR" };
    /* sin/cos x256 every 5 degrees, integer only. */
    static const int16_t sin72[72] = {
        0,22,44,66,88,108,128,147,165,181,196,210,222,232,241,247,
        252,255,256,255,252,247,241,232,222,210,196,181,165,147,128,
        108,88,66,44,22,0,-22,-44,-66,-88,-108,-128,-147,-165,-181,
        -196,-210,-222,-232,-241,-247,-252,-255,-256,-255,-252,-247,
        -241,-232,-222,-210,-196,-181,-165,-147,-128,-108,-88,-66,
        -44,-22
    };
    static const int16_t cos72[72] = {
        256,255,252,247,241,232,222,210,196,181,165,147,128,108,88,
        66,44,22,0,-22,-44,-66,-88,-108,-128,-147,-165,-181,-196,
        -210,-222,-232,-241,-247,-252,-255,-256,-255,-252,-247,-241,
        -232,-222,-210,-196,-181,-165,-147,-128,-108,-88,-66,-44,-22,
        0,22,44,66,88,108,128,147,165,181,196,210,222,232,241,247,
        252,255
    };
    char buf[48];
    flip_looper_status_t lst;
    flip_looper_status(&lst);
    looper_sync_ui();
    uint8_t st = (uint8_t)lst.state;
    const char *state_label = states[st];
    if (lst.pending == FLIP_LOOP_PEND_REC ||
        lst.pending == FLIP_LOOP_PEND_PLAY)
        state_label = "ARM";
    else if (lst.pending == FLIP_LOOP_PEND_CLOSE)
        state_label = "REC Q";
    else if (lst.pending == FLIP_LOOP_PEND_OVERDUB)
        state_label = "PLAY Q";
    else if (lst.pending == FLIP_LOOP_PEND_EXIT_OVERDUB)
        state_label = "OD Q";
    uint32_t pct = st == FLIP_LOOP_REC
                       ? (lst.length_ms * 100u) / lst.max_ms
                       : lst.pos_pct;
    if (pct > 100u) pct = 100u;
    const int cx = 120, cy = 116, r = 44;
    for (int i = 0; i < 72; i++) { /* track ring */
        int x = cx + (sin72[i] * r) / 256;
        int y = cy - (cos72[i] * r) / 256;
        ui_rect(x - 2, y - 2, 4, 4, UI_COL_TRACK);
    }
    int steps = (int)(pct * 72u / 100u);
    flip_color_t arc = st == FLIP_LOOP_REC || st == FLIP_LOOP_OVERDUB
                           ? UI_COL_AMBER : UI_COL_TEAL;
    for (int i = 0; i < steps; i++) {
        int x = cx + (sin72[i] * r) / 256;
        int y = cy - (cos72[i] * r) / 256;
        ui_rect(x - 2, y - 2, 4, 4, arc);
    }
    int sw = ui_text_w(&FONT_ARCH600_14, state_label, 31);
    ui_text(cx - sw / 2, cy - 2, &FONT_ARCH600_14, state_label,
            st == FLIP_LOOP_REC ? UI_COL_AMBER : UI_COL_INK, 31);
    if (lst.length_ms)
        snprintf(buf, sizeof(buf), "%u.%us / %u.%us",
                 lst.length_ms / 1000u,
                 (lst.length_ms % 1000u) / 100u,
                 lst.max_ms / 1000u,
                 (lst.max_ms % 1000u) / 100u);
    else
        snprintf(buf, sizeof(buf), "NO LOOP / %u.%us",
                 lst.max_ms / 1000u,
                 (lst.max_ms % 1000u) / 100u);
    ui_text_center(cy + 14, &FONT_PLEX500_11, buf, UI_COL_DIM);
    if (lst.quant != FLIP_LOOP_QUANT_OFF)
        snprintf(buf, sizeof(buf), "%u BPM %u/4  %u.%02u BARS%s",
                 lst.bpm, lst.sig, lst.bars_x100 / 100u,
                 lst.bars_x100 % 100u,
                 lst.undo_available ? "  UNDO" :
                 lst.redo_available ? "  REDO" :
                 lst.length_ms && !lst.undo_possible
                     ? "  NO UNDO" : "");
    else
        snprintf(buf, sizeof(buf), "%s",
                 lst.undo_available ? "UNDO READY" :
                 lst.redo_available ? "REDO READY" :
                 lst.length_ms && !lst.undo_possible
                     ? "TOO LONG FOR UNDO" : "VOL-/+ UNDO");
    ui_text_center(cy + 28, &FONT_PLEX500_9, buf, UI_COL_DIM);
    char speed[12];
    snprintf(speed, sizeof(speed), "%u%%", lst.speed_pct);
    const char *chips[4] = { modes[lst.mode], quants[lst.quant],
                             speed,
                             lst.reverse ? "REV" : "FWD" };
    ui_chips(196, chips, 4, ui_stub.looper_sel % 4);
    render_footer("**push** rec/play \xC2\xB7 **vol-/+** undo",
                  "**L/R** select \xC2\xB7 **enc** edit");
}

/* SCENE (mockup): 2x2 cards over the real A-D snapshots.
 * ACTIVE = live scene, SAVED = enabled snapshot, EMPTY = first
 * visit clones the live sound. Each card shows its snapshot's
 * drive/master. Below, the live morph bar: A/B end labels,
 * heard percent + mode (MAN/RAMP/HOLD/AUTO), midpoint tick
 * where discrete models switch sides. */
static void render_scene(void)
{
    char buf[40];
    ui_rect(12, LIST_TOP, FB_W - 24, 124, UI_COL_LINE);
    for (uint8_t i = 0; i < 4; i++) {
        int x = 13 + (i & 1) * 108;
        int y = LIST_TOP + 1 + (i >> 1) * 62;
        bool sel = i == ui_stub.scene;
        ui_rect(x, y, 107, 61, UI_COL_BG);
        if (sel) {
            ui_rect(x, y, 107, 2, UI_COL_TEAL);
            ui_rrect_outline(x, y, 107, 61, 0, UI_COL_CYAN);
        }
        snprintf(buf, sizeof(buf), "%c", 'A' + i);
        ui_text(x + 8, y + 26, &FONT_ARCH600_20, buf,
                sel ? UI_COL_TEAL : UI_COL_DIM, 0);
        ui_text_right(x + 99, y + 14, &FONT_PLEX500_9,
                      sel ? "ACTIVE" :
                      flip_app_scene_enabled(i) ? "SAVED" : "EMPTY",
                      sel ? UI_COL_TEAL : UI_COL_DIM);
        const flip_fx_params_t *sp = flip_app_scene_params(i);
        snprintf(buf, sizeof(buf), "Snapshot %c", 'A' + i);
        ui_text(x + 8, y + 48, &FONT_ARCH400_9, buf, UI_COL_DIM, 0);
        if (flip_app_scene_enabled(i) &&
            (morph_cfg.scene_target_enabled & (1u << i)))
            snprintf(buf, sizeof(buf), "DRV %u VOL %u TGT %u%%",
                     sp->drive, sp->master,
                     morph_cfg.scene_target_pct[i]);
        else if (flip_app_scene_enabled(i))
            snprintf(buf, sizeof(buf), "DRV %u VOL %u",
                     sp->drive, sp->master);
        else
            snprintf(buf, sizeof(buf), "Clones live");
        ui_text(x + 8, y + 58, &FONT_ARCH400_9, buf, UI_COL_DIM, 0);
    }
    ui_text(12, 194, &FONT_ARCH600_11, "A", UI_COL_TEAL, 0);
    ui_text_right(228, 194, &FONT_ARCH600_11, "B", UI_COL_CYAN);
    snprintf(buf, sizeof(buf), "MORPH %u%% %s",
             (unsigned)(flip_app_morph_permille() / 10u),
             flip_morph_mode_name(flip_app_morph_mode()));
    ui_text_center(194, &FONT_PLEX500_9, buf, UI_COL_INK);
    ui_bar(12, 200, FB_W - 24, 4,
           flip_app_morph_permille() / 10u, UI_COL_TEAL);
    ui_rect(FB_W / 2 - 1, 198, 2, 8, UI_COL_DIM); /* midpoint */
    render_footer("**enc** morph \xC2\xB7 **L/R** scene",
                  "**hold push** cap B \xC2\xB7 **hold vol** auto");
}

/* MORPH (block 3): 9 block rows (mask + amount 0..200%) then
 * 4 scene-target rows (enable + percent). L/R selects, encoder
 * edits the value, PUSH toggles mask/enable, PARA resets the
 * whole config. The live position bar stays at the bottom so
 * amount edits are heard against the current sweep point. */
#define MORPH_ROWS 13 /* 9 blocks + 4 scene targets */
static void render_morph(void)
{
    char buf[40];
    int start = (int)ui_stub.morph_sel - 2;
    if (start > MORPH_ROWS - 6) start = MORPH_ROWS - 6;
    if (start < 0) start = 0;
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < 6; row++) {
        int i = start + row;
        int y = LIST_TOP + row * 24;
        bool sel = i == ui_stub.morph_sel;
        ui_row_bg(y, 24, sel);
        if (i < FLIP_MORPH_BLOCK_COUNT) {
            bool on = (morph_cfg.block_mask & (1u << i)) != 0;
            ui_text(18, y + 15, &FONT_ARCH500_11,
                    flip_morph_block_name((uint8_t)i),
                    sel ? UI_COL_CYAN :
                    on ? UI_COL_INK : UI_COL_DIM, 0);
            snprintf(buf, sizeof(buf), "%s %u%%",
                     on ? "ON" : "OFF", morph_cfg.amount[i]);
            ui_text_right(228, y + 15, &FONT_PLEX500_12, buf,
                          on ? UI_COL_TEAL : UI_COL_DIM);
            ui_bar(110, y + 10, 60, 3,
                   morph_cfg.amount[i] / 2u,
                   on ? UI_COL_TEAL : UI_COL_EDGE);
        } else {
            int sc = i - FLIP_MORPH_BLOCK_COUNT;
            bool on = (morph_cfg.scene_target_enabled &
                       (1u << sc)) != 0;
            snprintf(buf, sizeof(buf), "SCENE %c TGT", 'A' + sc);
            ui_text(18, y + 15, &FONT_ARCH500_11, buf,
                    sel ? UI_COL_CYAN :
                    on ? UI_COL_INK : UI_COL_DIM, 0);
            snprintf(buf, sizeof(buf), "%s %u%%",
                     on ? "ON" : "OFF",
                     morph_cfg.scene_target_pct[sc]);
            ui_text_right(228, y + 15, &FONT_PLEX500_12, buf,
                          on ? UI_COL_TEAL : UI_COL_DIM);
            ui_bar(110, y + 10, 60, 3,
                   morph_cfg.scene_target_pct[sc],
                   on ? UI_COL_TEAL : UI_COL_EDGE);
        }
    }
    snprintf(buf, sizeof(buf), "MORPH %u%% %s",
             (unsigned)(flip_app_morph_permille() / 10u),
             flip_morph_mode_name(flip_app_morph_mode()));
    ui_text_center(204, &FONT_PLEX500_9, buf, UI_COL_INK);
    ui_bar(12, 208, FB_W - 24, 4,
           flip_app_morph_permille() / 10u, UI_COL_TEAL);
    render_footer("**L/R** row \xC2\xB7 **enc** amount",
                  "**push** on/off \xC2\xB7 **vol-/+** reset");
}

/* PITCH (harmonizer, docs/pitch.md): ON/MODE/MIX/KEY/SCALE
 * rows, L/R selects, encoder edits, PUSH toggles, PARA cycles
 * the interval. The status line shows the interval actually
 * sounding and, for diatonic thirds, the detected note the
 * choice came from ("--" while the detector has no confident
 * note; the last interval is held, never faked). */
static void render_pitch(void)
{
    static const char *names[7] = {
        "HARMONY", "INTERVAL", "MIX", "KEY", "SCALE",
        "BEND", "RETUNE"
    };
    const flip_pitch_params_t *pc = &current_preset.fx.pitch;
    char buf[48];
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < 7; row++) {
        int y = LIST_TOP + row * 21;
        bool sel = row == ui_stub.pitch_sel % 7;
        ui_row_bg(y, 21, sel);
        ui_text(18, y + 15, &FONT_ARCH500_11, names[row],
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
        switch (row) {
        case 0:
            snprintf(buf, sizeof(buf), "%s", pc->on ? "ON" : "OFF");
            break;
        case 1:
            snprintf(buf, sizeof(buf), "%s",
                     flip_pitch_mode_name(pc->mode));
            break;
        case 2:
            snprintf(buf, sizeof(buf), "%u%%", pc->mix);
            ui_bar(118, y + 9, 52, 3, pc->mix,
                   pc->on ? UI_COL_TEAL : UI_COL_EDGE);
            break;
        case 3:
            snprintf(buf, sizeof(buf), "%s",
                     flip_pitch_key_name(pc->key));
            break;
        case 4:
            snprintf(buf, sizeof(buf), "%s",
                     flip_pitch_scale_name(pc->scale));
            break;
        case 5:
            snprintf(buf, sizeof(buf), "%u%%", pc->bend);
            ui_bar(118, y + 9, 52, 3, pc->bend,
                   pc->on ? UI_COL_TEAL : UI_COL_EDGE);
            break;
        default:
            snprintf(buf, sizeof(buf), "%+d ST", pc->retune);
            break;
        }
        ui_text_right(228, y + 15, &FONT_PLEX500_12, buf,
                      row == 0 && pc->on ? UI_COL_TEAL :
                      sel ? UI_COL_CYAN : UI_COL_INK);
    }
    int semi = flip_fx_pitch_semitones(&flip_fx);
    int note = flip_fx_pitch_note(&flip_fx);
    if (flip_pitch_needs_note(pc) && note >= 0)
        snprintf(buf, sizeof(buf), "%s%d %+d ST \xC2\xB7 MONO PRE-CHAIN",
                 flip_pitch_key_name((uint8_t)(note % 12)),
                 note / 12 - 1, semi);
    else if (flip_pitch_needs_note(pc))
        snprintf(buf, sizeof(buf), "-- %+d ST \xC2\xB7 MONO PRE-CHAIN",
                 semi);
    else
        snprintf(buf, sizeof(buf), "%+d ST \xC2\xB7 MONO PRE-CHAIN",
                 semi);
    ui_text_center(204, &FONT_PLEX500_9, buf,
                   pc->on ? UI_COL_TEAL : UI_COL_DIM);
    render_footer("**L/R** row \xC2\xB7 **enc** edit",
                  "**push** on/off \xC2\xB7 **vol-/+** mode");
}

/* KEYS (FM synth module, docs/keys.md): 13 rows (timbre A/B,
 * mode, split, balance, level, arp on/mode/div/gate/oct,
 * dedicated mode, auto-enter), 6 visible with scroll, L/R
 * selects, encoder edits, PUSH toggles arp (or the selected
 * DEDICATED/AUTO row), PARA cycles timbre A. Status line
 * shows held/active voices, the last arp note, and the
 * dedicated-mode state/source. */
static void render_keys(void)
{
    static const char *names[13] = {
        "TIMBRE A", "TIMBRE B", "MODE", "SPLIT", "BALANCE",
        "LEVEL", "ARP", "ARP MODE", "DIV", "GATE", "OCTAVES",
        "DEDICATED", "AUTO ENTER"
    };
    const flip_keys_config_t *c = flip_keys_config();
    flip_keys_status_t st;
    flip_keys_status(&st);
    char buf[48];
    int start = (int)ui_stub.keys_sel - 2;
    if (start > 13 - 6) start = 13 - 6;
    if (start < 0) start = 0;
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < 6; row++) {
        int i = start + row;
        int y = LIST_TOP + row * 24;
        bool sel = i == (int)(ui_stub.keys_sel % 13);
        ui_row_bg(y, 24, sel);
        ui_text(18, y + 16, &FONT_ARCH500_11, names[i],
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
        switch (i) {
        case 0:
            snprintf(buf, sizeof(buf), "%s",
                     flip_keys_timbre_name(c->timbre_a));
            break;
        case 1:
            snprintf(buf, sizeof(buf), "%s",
                     flip_keys_timbre_name(c->timbre_b));
            break;
        case 2:
            snprintf(buf, sizeof(buf), "%s",
                     flip_keys_mode_name(c->mode));
            break;
        case 3:
            snprintf(buf, sizeof(buf), "%s%d",
                     flip_pitch_key_name(
                         (uint8_t)(c->split_note % 12)),
                     c->split_note / 12 - 1);
            break;
        case 4:
            snprintf(buf, sizeof(buf), "%u%%", c->balance);
            ui_bar(118, y + 11, 52, 3, c->balance, UI_COL_TEAL);
            break;
        case 5:
            snprintf(buf, sizeof(buf), "%u%%", c->level);
            ui_bar(118, y + 11, 52, 3, c->level, UI_COL_TEAL);
            break;
        case 6:
            snprintf(buf, sizeof(buf), "%s",
                     c->arp_on ? "ON" : "OFF");
            break;
        case 7:
            snprintf(buf, sizeof(buf), "%s",
                     flip_keys_arp_mode_name(c->arp_mode));
            break;
        case 8:
            snprintf(buf, sizeof(buf), "%s",
                     flip_keys_div_name(c->arp_div));
            break;
        case 9:
            snprintf(buf, sizeof(buf), "%u%%", c->arp_gate);
            ui_bar(118, y + 11, 52, 3, c->arp_gate, UI_COL_TEAL);
            break;
        case 10:
            snprintf(buf, sizeof(buf), "%u", c->arp_oct);
            break;
        case 11:
            snprintf(buf, sizeof(buf), "%s",
                     keys_dedicated ? "ON" : "OFF");
            break;
        default:
            snprintf(buf, sizeof(buf), "%s",
                     c->auto_enter ? "ON" : "OFF");
            break;
        }
        ui_text_right(228, y + 16, &FONT_PLEX500_12, buf,
                      (i == 6 && c->arp_on) ||
                      (i == 11 && keys_dedicated) ||
                      (i == 12 && c->auto_enter) ? UI_COL_TEAL :
                      sel ? UI_COL_CYAN : UI_COL_INK);
    }
    if (keys_dedicated)
        snprintf(buf, sizeof(buf),
                 "DEDICATED %s \xC2\xB7 %u VOICES \xC2\xB7 %u HELD",
                 keys_entry_source == FLIP_KEYS_SRC_BLE ? "BLE" :
                 keys_entry_source == FLIP_KEYS_SRC_USB ? "USB" :
                 "MANUAL", st.active, st.held);
    else if (c->arp_on && st.arp_note >= 0)
        snprintf(buf, sizeof(buf),
                 "ARP %s%d %u/%u \xC2\xB7 %u BPM \xC2\xB7 %u HELD",
                 flip_pitch_key_name((uint8_t)(st.arp_note % 12)),
                 st.arp_note / 12 - 1, st.arp_step + 1u,
                 st.arp_steps, st.bpm, st.held);
    else
        snprintf(buf, sizeof(buf), "%u VOICES \xC2\xB7 %u HELD \xC2\xB7 %u BPM",
                 st.active, st.held, st.bpm);
    ui_text_center(204, &FONT_PLEX500_9, buf,
                   keys_dedicated || c->arp_on ? UI_COL_TEAL
                                                : UI_COL_DIM);
    render_footer("**L/R** row \xC2\xB7 **enc** edit",
                  "**push** arp/mode \xC2\xB7 **vol-/+** timbre");
}

/* AUTO (automation, docs/automation.md): 12 rows (LFO on/
 * shape/rate/sync/depth/target, envelope on/depth/target/
 * attack/release/sens), 6 visible with scroll, L/R selects,
 * encoder edits, PUSH toggles LFO, PARA toggles envelope.
 * Status line shows live LFO/envelope outputs. Target names
 * come from the param metadata (uppercased). */
static void auto_target_label(uint8_t pid, char *buf, uint32_t cap)
{
    const flip_param_meta_t *m = flip_param_meta(pid);
    const char *name = m ? m->name : "?";
    uint32_t i = 0;
    for (; name[i] && i + 1 < cap; i++) {
        char ch = name[i];
        if (ch == '_') ch = ' ';
        else if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
        buf[i] = ch;
    }
    buf[i] = '\0';
}
static void render_auto(void)
{
    static const char *names[12] = {
        "LFO", "SHAPE", "RATE", "SYNC", "LFO DEPTH", "LFO TARGET",
        "ENV", "ENV DEPTH", "ENV TARGET", "ATTACK", "RELEASE",
        "SENS"
    };
    const flip_auto_params_t *ac = &current_preset.fx.auto_cfg;
    char buf[48];
    int start = (int)ui_stub.auto_sel - 2;
    if (start > 12 - 6) start = 12 - 6;
    if (start < 0) start = 0;
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < 6; row++) {
        int i = start + row;
        int y = LIST_TOP + row * 24;
        bool sel = i == (int)(ui_stub.auto_sel % 12);
        ui_row_bg(y, 24, sel);
        ui_text(18, y + 16, &FONT_ARCH500_11, names[i],
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
        switch (i) {
        case 0:
            snprintf(buf, sizeof(buf), "%s", ac->lfo_on ? "ON" : "OFF");
            break;
        case 1:
            snprintf(buf, sizeof(buf), "%s",
                     flip_auto_shape_name(ac->lfo_shape));
            break;
        case 2: {
            uint32_t mh = flip_auto_rate_millihz(ac->lfo_rate);
            snprintf(buf, sizeof(buf), "%u.%02uHZ", mh / 1000u,
                     (mh % 1000u) / 10u);
            break;
        }
        case 3:
            snprintf(buf, sizeof(buf), "%s",
                     flip_auto_sync_name(ac->lfo_sync));
            break;
        case 4:
            snprintf(buf, sizeof(buf), "%u%%", ac->lfo_depth);
            ui_bar(118, y + 11, 52, 3, ac->lfo_depth, UI_COL_TEAL);
            break;
        case 5:
            auto_target_label(ac->lfo_target, buf, sizeof(buf));
            break;
        case 6:
            snprintf(buf, sizeof(buf), "%s", ac->env_on ? "ON" : "OFF");
            break;
        case 7:
            snprintf(buf, sizeof(buf), "%+d%%",
                     (int)ac->env_depth - 100);
            break;
        case 8:
            auto_target_label(ac->env_target, buf, sizeof(buf));
            break;
        case 9:
            snprintf(buf, sizeof(buf), "%u", ac->env_attack);
            ui_bar(118, y + 11, 52, 3, ac->env_attack, UI_COL_TEAL);
            break;
        case 10:
            snprintf(buf, sizeof(buf), "%u", ac->env_release);
            ui_bar(118, y + 11, 52, 3, ac->env_release, UI_COL_TEAL);
            break;
        default:
            snprintf(buf, sizeof(buf), "%u", ac->env_sens);
            ui_bar(118, y + 11, 52, 3, ac->env_sens, UI_COL_TEAL);
            break;
        }
        ui_text_right(228, y + 16, &FONT_PLEX500_12, buf,
                      (i == 0 && ac->lfo_on) ||
                      (i == 6 && ac->env_on) ? UI_COL_TEAL :
                      sel ? UI_COL_CYAN : UI_COL_INK);
    }
    snprintf(buf, sizeof(buf), "LFO %+d%% \xC2\xB7 ENV %d%% \xC2\xB7 %u BPM",
             (int)(auto_state.lfo_q15 * 100 / 32767),
             (int)(auto_state.env_norm_q15 * 100 / 32767),
             midi_clock.locked ? midi_clock.bpm : ui_stub.metro_bpm);
    ui_text_center(204, &FONT_PLEX500_9, buf,
                   flip_auto_active(ac) ? UI_COL_TEAL : UI_COL_DIM);
    render_footer("**L/R** row \xC2\xB7 **enc** edit",
                  "**push** lfo \xC2\xB7 **vol-/+** env");
}

/* SETTINGS (mockup .set-row): name + sub-description, mono
 * value right, cyan underline while editing. Rows 0-9 are real
 * preset state (brightness stub marked *); BT/USB/battery are
 * honest status rows (USB = live device state), not editable. */
static void render_settings(void)
{
    static const char *names[FLIP_SETTINGS_COUNT] = {
        "OUTPUT", "DITHER", "BRIGHTNESS", "MASTER", "INPUT",
        "EQ LOW", "EQ MID", "EQ HIGH", "DELAY FB", "REVERB DECAY",
        "BLUETOOTH", "USB", "BATTERY"
    };
    static const char *subs[FLIP_SETTINGS_COUNT] = {
        "Phones / amp / mixer", "TPDF output dither",
        "Wake level, no driver yet", "Preset master level",
        "Input gain, 50 = unity", "3-band EQ, 50 = flat",
        "3-band EQ, 50 = flat", "3-band EQ, 50 = flat",
        "Delay feedback amount", "Reverb decay amount",
        "BLE stack, RF unverified", "USB-MIDI + audio",
        "Stock scale estimate"
    };
    static const char *output_names[] = { "PHONES", "AMP", "MIXER" };
    const flip_fx_params_t *fx = &current_preset.fx;
    char value[24];
    char batt_sub[32];
    battery_sub(batt_sub, sizeof(batt_sub));
    int start = (int)ui_stub.settings_sel - 2;
    if (start > FLIP_SETTINGS_COUNT - 6)
        start = FLIP_SETTINGS_COUNT - 6;
    if (start < 0) start = 0;
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < 6; row++) {
        int i = start + row;
        int y = LIST_TOP + row * 27;
        bool sel = i == ui_stub.settings_sel;
        bool editing = sel && ui_stub.settings_edit;
        switch (i) {
        case 0: snprintf(value, sizeof(value), "%s",
                    output_names[fx->output_profile <= 2
                                     ? fx->output_profile : 0]);
            break;
        case 1: snprintf(value, sizeof(value), "%s",
                         fx->dither ? "ON" : "OFF"); break;
        case 2: snprintf(value, sizeof(value), "%u*",
                         ui_stub.brightness); break;
        case 3: snprintf(value, sizeof(value), "%d",
                    flip_app_param_value(FLIP_PARAM_MASTER)); break;
        case 4: snprintf(value, sizeof(value), "%u",
                         fx->input_gain); break;
        case 5: snprintf(value, sizeof(value), "%u", fx->eq_low); break;
        case 6: snprintf(value, sizeof(value), "%u", fx->eq_mid); break;
        case 7: snprintf(value, sizeof(value), "%u", fx->eq_high); break;
        case 8: snprintf(value, sizeof(value), "%u", fx->delay_fb); break;
        case 9: snprintf(value, sizeof(value), "%u",
                         fx->reverb_decay); break;
        case 11: snprintf(value, sizeof(value), "%s",
                          usb_value());
            break;
        case 12: battery_value(value, sizeof(value)); break;
        default: snprintf(value, sizeof(value), "OFF"); break;
        }
        ui_row_bg(y, 27, sel);
        ui_text(18, y + 14, &FONT_ARCH500_11, names[i],
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
        ui_text(18, y + 24, &FONT_ARCH400_9,
                i == 12 ? batt_sub : subs[i], UI_COL_DIM, 0);
        int vw = ui_text_w(&FONT_PLEX500_12, value, 0);
        int vbase = ui_cap_baseline(&FONT_PLEX500_12, y, 27);
        ui_text(228 - vw, vbase, &FONT_PLEX500_12, value,
                editing ? UI_COL_CYAN :
                i >= FLIP_SETTINGS_EDITABLE ? UI_COL_DIM : UI_COL_INK,
                0);
        if (editing)
            ui_rect(228 - vw, vbase + 3, vw, 2, UI_COL_CYAN);
    }
    render_footer(ui_stub.settings_edit ? "**enc** edit"
                                        : "**enc** scroll",
                  "**push** edit \xC2\xB7 **HOME** menu");
}

/* STAGE (mockup): big P## + name, NEXT preset, block dots,
 * meta-strip. Same controls as HOME. */
static void render_stage(void)
{
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[40], name[FLIP_PRESET_NAME_LEN];
    const char *sub;
    snprintf(buf, sizeof(buf), "P%02u", flip_preset_slot + 1);
    ui_text(12, 78, &FONT_PLEX500_28, buf, UI_COL_CYAN, 0);
    ui_text(12, 108, &FONT_ARCH600_20, preset->name, UI_COL_INK, 0);
    if (preset_dirty) {
        int nw = ui_text_w(&FONT_ARCH600_20, preset->name, 0);
        ui_text(16 + nw, 108, &FONT_ARCH600_20, "*", UI_COL_AMBER, 0);
    }
    uint8_t next = (uint8_t)(setlist.active
        ? setlist.entries[(setlist.pos + 1u) % setlist.count]
        : (flip_preset_slot + 1) % FLIP_USER_PRESET_COUNT);
    (void)preset_slot_info(next, name, sizeof(name), &sub);
    snprintf(buf, sizeof(buf), "NEXT P%02u \xC2\xB7 %s", next + 1, name);
    ui_text(12, 126, &FONT_PLEX500_9, buf, UI_COL_DIM, 0);
    uint8_t order[8];
    chain_order(order);
    for (int i = 0; i < 8; i++) {
        bool on = (preset->fx.enabled &
                   block_info[order[i]].bit) != 0;
        /* NAM in-chain: NAM position dot teal (sounding), the
         * ghost DRIVE/AMP dot hollow amber. */
        if (nam_ghost_block(order[i]))
            ui_rrect_outline(12 + i * 14, 140, 6, 6, 1, UI_COL_AMBER);
        else
            ui_rrect(12 + i * 14, 140, 6, 6, 1,
                     on || nam_shown_block(order[i])
                         ? UI_COL_TEAL : UI_COL_EDGE);
        if (order[i] == chain_row_module(ui_stub.chain_sel))
            ui_rrect_outline(10 + i * 14, 138, 10, 10, 2,
                             UI_COL_CYAN); /* encoder cursor */
    }
    ui_rect(12, 162, FB_W - 24, 1, UI_COL_LINE);
    int base = 180;
    snprintf(buf, sizeof(buf), "VOL %d",
             flip_app_param_value(FLIP_PARAM_MASTER));
    ui_text(12, base, &FONT_PLEX500_9, buf, UI_COL_INK, 0);
    snprintf(buf, sizeof(buf), "BPM %u", ui_stub.metro_bpm);
    ui_text(72, base, &FONT_PLEX500_9, buf, UI_COL_INK, 0);
    if (setlist.active)
        snprintf(buf, sizeof(buf), "SET %u/%u",
                 setlist.pos + 1u, setlist.count);
    else
        snprintf(buf, sizeof(buf), "SCENE %c",
                 'A' + (ui_stub.scene & 3u));
    ui_text(132, base, &FONT_PLEX500_9, buf, UI_COL_TEAL, 0);
    if (expr_seen)
        snprintf(buf, sizeof(buf), "EXP %u%%", expr_permille / 10u);
    else
        snprintf(buf, sizeof(buf), "EXP \xE2\x80\x94");
    ui_text_right(228, base, &FONT_PLEX500_9, buf, UI_COL_DIM);
    render_meters(190);
    render_footer("**L/R** preset \xC2\xB7 **enc** block",
                  "**push** model");
}

static void render_rename(void)
{
    /* 15 char cells, cursor underlined cyan. Cells past the
     * first NUL are blank: the name buffer can hold residue
     * from a longer previous preset name (snprintf only
     * terminates, it does not clear the tail). */
    bool ended = false;
    for (int i = 0; i < 15; i++) {
        int x = 15 + i * 14;
        if (!rename_buf[i]) ended = true;
        char c[2] = { ended ? ' ' : rename_buf[i], '\0' };
        bool sel = i == rename_cursor;
        if (sel) ui_rrect(x - 2, 92, 13, 30, 2, UI_COL_PANEL);
        ui_text(x, 112, &FONT_ARCH600_14, c,
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
        if (sel) ui_rect(x - 2, 120, 13, 2, UI_COL_CYAN);
    }
    ui_text(12, 150, &FONT_ARCH400_9,
            "Encoder changes the character", UI_COL_DIM, 0);
    render_footer("**enc** char \xC2\xB7 **L/R** move",
                  "**push** done \xC2\xB7 **HOME** cancel");
}
static void render_dialog(void)
{
    static const char *unsaved_opts[3] = {
        "Save and switch", "Discard edits", "Cancel"
    };
    static const char *save_opts[3] = {
        "Save preset", "Rename preset", "Cancel"
    };
    static const char *reset_opts[2] = { "Reset defaults", "Cancel" };
    static const char *install_opts[3] = {
        "FLIPSIDE stock", "My backup", "Decide later"
    };
    const char **opts = dialog_kind == 1 ? unsaved_opts :
                        dialog_kind == 3 ? reset_opts :
                        dialog_kind == 4 ? install_opts : save_opts;
    int opt_count = dialog_kind == 3 ? 2 : 3;
    ui_rrect(24, 58, 192, 124, 4, UI_COL_FOOTER);
    ui_rrect_outline(24, 58, 192, 124, 4, UI_COL_LINE);
    ui_text(36, 82, &FONT_ARCH600_14,
            dialog_kind == 1 ? "Unsaved edits" :
            dialog_kind == 3 ? "Reset CONNECT?" :
            dialog_kind == 4 ? "First install" : "Preset",
            UI_COL_INK, 0);
    if (dialog_kind == 1) {
        char buf[40];
        snprintf(buf, sizeof(buf), "Switch to P%02u?",
                 dialog_pending_slot + 1u);
        ui_text(36, 98, &FONT_ARCH400_9, buf, UI_COL_DIM, 0);
    } else if (dialog_kind == 4) {
        ui_text(36, 98, &FONT_ARCH400_9,
                dialog_sel == 0 ? "80 curated presets, written now" :
                dialog_sel == 1 ? "Keep slots, restore via editor" :
                                  "Ask again next boot",
                UI_COL_DIM, 0);
    }
    for (int i = 0; i < opt_count; i++) {
        int y = 120 + i * 22;
        bool sel = i == dialog_sel;
        if (sel) {
            ui_rrect(32, y - 13, 176, 20, 2, UI_COL_PANEL);
            ui_rect(32, y - 13, 2, 20, UI_COL_CYAN);
        }
        ui_text(42, y, &FONT_ARCH500_12, opts[i],
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
    }
    render_footer("**enc/L/R** choose",
                  "**push** confirm \xC2\xB7 **HOME** cancel");
}
/* SETLIST (mockup system): ordered entries, 6-row window like
 * PRESETS. ACTIVE marks the live position; CURRENT the loaded
 * preset when the list is not driving navigation. */
static void render_setlist(void)
{
    char buf[32], name[FLIP_PRESET_NAME_LEN];
    const char *sub;
    int start = (int)ui_stub.setlist_sel - 2;
    if (start > (int)setlist.count - 6) start = (int)setlist.count - 6;
    if (start < 0) start = 0;
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < 6 && start + row < setlist.count; row++) {
        int i = start + row;
        uint8_t slot = setlist.entries[i];
        int y = LIST_TOP + row * 27;
        bool sel = i == ui_stub.setlist_sel;
        (void)preset_slot_info(slot, name, sizeof(name), &sub);
        ui_row_bg(y, 27, sel);
        if (setlist.active && i == setlist.pos)
            ui_rect(12, y + 4, 2, 19, UI_COL_TEAL);
        snprintf(buf, sizeof(buf), "%02d", i + 1);
        ui_text(18, ui_cap_baseline(&FONT_PLEX500_9, y, 27),
                &FONT_PLEX500_9, buf,
                sel ? UI_COL_CYAN : UI_COL_DIM, 0);
        snprintf(buf, sizeof(buf), "P%02u", slot + 1u);
        ui_text(42, ui_cap_baseline(&FONT_PLEX500_9, y, 27),
                &FONT_PLEX500_9, buf,
                sel ? UI_COL_CYAN : UI_COL_DIM, 0);
        ui_text(72, y + 14, &FONT_ARCH600_12, name,
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
        ui_text(72, y + 24, &FONT_ARCH400_9, sub, UI_COL_DIM, 0);
        if (setlist.active && i == setlist.pos)
            ui_text_right(228, ui_cap_baseline(&FONT_PLEX500_9, y, 27),
                          &FONT_PLEX500_9, "ACTIVE", UI_COL_TEAL);
        else if (slot == flip_preset_slot)
            ui_text_right(228, ui_cap_baseline(&FONT_PLEX500_9, y, 27),
                          &FONT_PLEX500_9, "CURRENT", UI_COL_DIM);
    }
    render_footer("**enc** entry \xC2\xB7 **L/R** move",
                  "**push** play \xC2\xB7 **vol-/+** add");
}

/* GLOBAL EQ (mockup system): five band columns, 0 dB centre
 * line, bars up (boost, teal/cyan) and down (cut), value in dB
 * on top, frequency below. Output correction, not preset state:
 * the placement line says so on screen. */
static void render_global_eq(void)
{
    static const char *freq_label[FLIP_GEQ_BANDS] = {
        "80", "250", "800", "2.5K", "8K"
    };
    const flip_global_eq_t *eq = flip_app_global_eq();
    const int top = 58, height = 118, centre = top + height / 2;
    for (int b = 0; b < FLIP_GEQ_BANDS; b++) {
        int x = 12 + b * 44, w = 36;
        bool sel = b == ui_stub.eq_sel % FLIP_GEQ_BANDS;
        if (sel) ui_rrect(x, top, w, height, 3, UI_COL_PANEL);
        ui_rrect_outline(x, top, w, height, 3,
                         sel ? UI_COL_CYAN : UI_COL_LINE);
        /* +-6 dB gridlines + 0 dB centre */
        ui_rect(x + 3, centre - 26, w - 6, 1, UI_COL_TRACK);
        ui_rect(x + 3, centre + 26, w - 6, 1, UI_COL_TRACK);
        ui_rect(x + 3, centre, w - 6, 1, UI_COL_EDGE);
        int g = eq->gain_x2[b];
        int bar_h = (g < 0 ? -g : g) * 52 / FLIP_GEQ_GAIN_X2_MAX;
        flip_color_t bar = !eq->enabled ? UI_COL_EDGE :
                           sel ? UI_COL_CYAN : UI_COL_TEAL;
        if (bar_h > 0)
            ui_rrect(x + 11, g > 0 ? centre - bar_h : centre + 1,
                     14, bar_h, 2, bar);
        else
            ui_rect(x + 11, centre - 1, 14, 3, bar);
        char buf[12];
        int ag = g < 0 ? -g : g;
        snprintf(buf, sizeof(buf), "%s%d.%d", g > 0 ? "+" :
                 g < 0 ? "-" : "", ag / 2, (ag % 2) * 5);
        int tw = ui_text_w(&FONT_PLEX500_10, buf, 0);
        ui_text(x + (w - tw) / 2, top + 15, &FONT_PLEX500_10, buf,
                sel ? UI_COL_CYAN : UI_COL_INK, 0);
        tw = ui_text_w(&FONT_ARCH500_9, freq_label[b], 0);
        ui_text(x + (w - tw) / 2, top + height + 14,
                &FONT_ARCH500_9, freq_label[b],
                sel ? UI_COL_CYAN : UI_COL_DIM, 0);
    }
    /* ON/OFF pill + placement (honest: global, post-chain). */
    ui_rrect_outline(12, 196, 44, 14, 2,
                     eq->enabled ? UI_COL_TEAL : UI_COL_EDGE);
    const char *state = eq->enabled ? "ON" : "OFF";
    int tw = ui_text_w(&FONT_PLEX500_9, state, 0);
    ui_text(12 + (44 - tw) / 2, ui_cap_baseline(&FONT_PLEX500_9, 196, 14),
            &FONT_PLEX500_9, state,
            eq->enabled ? UI_COL_TEAL : UI_COL_DIM, 0);
    ui_text(64, ui_cap_baseline(&FONT_ARCH400_9, 196, 14),
            &FONT_ARCH400_9, "POST-CHAIN \xC2\xB7 PRE-MASTER",
            UI_COL_DIM, 0);
    render_footer("**enc** gain \xC2\xB7 **L/R** band",
                  "**push** on/off \xC2\xB7 **vol-/+** flat");
}


/* CONNECT / SYSTEM (mockup system, settings-style rows).
 * CONNECT shows the real BLE endpoint state (flip_ble_app):
 * the peripheral, GATT BLE-MIDI server and bond journal
 * (slot 124) live in the app, but the AC791N HAL refuses
 * every transmission, so on chip the radio row says
 * RF UNVERIF and nothing claims advertising or a connection
 * that never happened; on the host loopback it shows
 * CONNECTED/ENCRYPTED with the negotiated PHY/DLE/CSA.
 * Footswitch rows edit the persisted Chocolate Plus
 * assignment (slot 125, morph actions included). SYSTEM is
 * scroll-only status: build hash,
 * bank journal, battery EST/--% (stock scale), flash LOCKED
 * (no chip write path proven; backup goes through the
 * editor protocol). */
#ifndef FLIP_GIT_HASH
#define FLIP_GIT_HASH "unknown"
#endif
static void render_info_rows(const char *const *names,
                             const char *const *subs,
                             char values[][20], int count, int sel,
                             bool editing)
{
    int start = sel - 2;
    if (start > count - 6) start = count - 6;
    if (start < 0) start = 0;
    ui_rect(12, LIST_TOP, FB_W - 24, 1, UI_COL_LINE);
    for (int row = 0; row < 6 && start + row < count; row++) {
        int i = start + row;
        int y = LIST_TOP + row * 27;
        bool s = i == sel;
        bool ed = s && editing;
        ui_row_bg(y, 27, s);
        ui_text(18, y + 14, &FONT_ARCH500_11, names[i],
                s ? UI_COL_CYAN : UI_COL_INK, 0);
        ui_text(18, y + 24, &FONT_ARCH400_9, subs[i],
                UI_COL_DIM, 0);
        int vw = ui_text_w(&FONT_PLEX500_12, values[i], 0);
        int vbase = ui_cap_baseline(&FONT_PLEX500_12, y, 27);
        ui_text(228 - vw, vbase, &FONT_PLEX500_12, values[i],
                ed ? UI_COL_CYAN : UI_COL_INK, 0);
        if (ed) ui_rect(228 - vw, vbase + 3, vw, 2, UI_COL_CYAN);
    }
}
static const char *usb_state_name(void)
{
    return usb_value();
}
static void render_connect(void)
{
    static const char *names[FLIP_CONNECT_COUNT] = {
        "BLE RADIO", "BLE-MIDI", "FOOT A", "FOOT B", "FOOT C",
        "FOOT D", "HOLD A", "HOLD B", "HOLD C", "HOLD D",
        "EXPRESSION", "EXP CAL", "EXP CURVE", "USB",
        "USB HOST", "BLE RX", "DBL A", "DBL B", "DBL C",
        "DBL D", "MIDI LEARN"
    };
    static const char *subs_fixed[FLIP_CONNECT_COUNT] = {
        "", "", "Tap CC20", "Tap CC21", "Tap CC22", "Tap CC23",
        "Hold 600ms CC20", "Hold 600ms CC21",
        "Hold 600ms CC22", "Hold 600ms CC23",
        "Pedal to parameter", "Push: heel, toe, push",
        "Response curve", "USB-MIDI + audio",
        "OTG facts UNVERIFIED", "Packets / malformed",
        "Double-tap 350ms", "Double-tap 350ms",
        "Double-tap 350ms", "Double-tap 350ms",
        "Push: arm, press CC"
    };
    const flip_ble_app_status_t *ble = flip_ble_app_status();
    char radio_sub[40], midi_sub[32];
    snprintf(radio_sub, sizeof(radio_sub),
             "Bonds %u, %s, PHY 1M, %u oct",
             ble->bond_count, ble->csa2 ? "CSA#2" : "CSA#1",
             ble->max_tx_octets);
    snprintf(midi_sub, sizeof(midi_sub), "%s",
             ble->state == FLIP_BLE_APP_ENCRYPTED
                 ? "Encrypted, Chocolate ready"
             : ble->state == FLIP_BLE_APP_CONNECTED
                 ? "Connected, not encrypted"
             : ble->have_rng ? "Waiting for peer"
                             : "No RNG wired yet");
    const char *subs[FLIP_CONNECT_COUNT];
    for (int i = 0; i < FLIP_CONNECT_COUNT; i++)
        subs[i] = subs_fixed[i];
    subs[0] = radio_sub;
    subs[1] = midi_sub;
    /* static: 16 rows x 20 B would bust the 512 B stack
     * budget; render is main-loop only, never reentrant. */
    static char values[FLIP_CONNECT_COUNT][20];
    const flip_ble_midi_stats_t *st = flip_ble_midi_stats();
    snprintf(values[0], 20, "%s", flip_ble_app_state_name());
    snprintf(values[1], 20, "%s",
             ble->state == FLIP_BLE_APP_ENCRYPTED ? "ENCRYPTED"
             : ble->state == FLIP_BLE_APP_CONNECTED
                 ? "CONNECTED" : "WAIT PEER");
    for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++) {
        snprintf(values[2 + i], 20, "%s",
                 flip_app_footswitch_action_name(
                     footswitch_cfg.action[i]));
        snprintf(values[6 + i], 20, "%s",
                 flip_app_footswitch_action_name(
                     footswitch_cfg.hold_action[i]));
    }
    const flip_param_meta_t *m =
        flip_param_meta(footswitch_cfg.expr_pid);
    snprintf(values[10], 20, "CC%u %s", footswitch_cfg.expr_cc,
             footswitch_cfg.expr_pid == FLIP_EXPR_TARGET_MORPH
                 ? "morph" : m ? m->name : "?");
    if (expr_cal_stage == 1)
        snprintf(values[11], 20, "HEEL %d", expr_raw);
    else if (expr_cal_stage == 2)
        snprintf(values[11], 20, "TOE %d", expr_raw);
    else
        snprintf(values[11], 20, "%u-%u %d%%",
                 footswitch_cfg.expr_min, footswitch_cfg.expr_max,
                 (int)(expr_permille / 10u));
    snprintf(values[12], 20, "%s",
             footswitch_cfg.expr_curve == FLIP_EXPR_CURVE_SOFT
                 ? "SOFT"
             : footswitch_cfg.expr_curve == FLIP_EXPR_CURVE_EXP
                 ? "EXP" : "LINEAR");
    snprintf(values[13], 20, "%s", usb_state_name());
    /* Host role is gated on hardware facts nobody has traced
     * yet (flip_usb_host.h): GATED until bring-up supplies
     * them, never a faked host state. */
    snprintf(values[14], 20, "%s",
             flip_usb_host_blockers() ? "GATED"
                                      : flip_usb_role_name(
                                            flip_usb_host_status()
                                                ->role));
    snprintf(values[15], 20, "%u/%u", (unsigned)st->rx_packets,
             (unsigned)st->malformed);
    for (int i = 0; i < FLIP_FOOTSWITCH_COUNT; i++)
        snprintf(values[16 + i], 20, "%s",
                 flip_app_footswitch_action_name(
                     footswitch_cfg.double_action[i]));
    if (learn_kind == FLIP_LEARN_SWITCH)
        snprintf(values[20], 20, "PRESS SW %c",
                 'A' + (int)learn_target);
    else if (learn_kind == FLIP_LEARN_EXPRESSION)
        snprintf(values[20], 20, "MOVE PEDAL");
    else if (learn_kind == FLIP_LEARN_PARAM)
        snprintf(values[20], 20, "SEND CC");
    else
        snprintf(values[20], 20, "OFF");
    render_info_rows(names, subs, values, FLIP_CONNECT_COUNT,
                     ui_stub.connect_sel, ui_stub.connect_edit);
    render_footer(ui_stub.connect_edit ? "**enc** assign"
                                       : "**enc** scroll",
                  ui_stub.connect_sel == 11
                      ? "**push** cal \xC2\xB7 **vol-/+** defaults"
                  : (ui_stub.connect_sel >= 2 &&
                     ui_stub.connect_sel <= 10) ||
                        ui_stub.connect_sel == 12 ||
                        (ui_stub.connect_sel >= 16 &&
                         ui_stub.connect_sel <= 19)
                      ? "**push** edit \xC2\xB7 **vol-/+** defaults"
                      : "**vol-/+** defaults");
}
static void render_system(void)
{
    static const char *names[FLIP_SYSTEM_COUNT] = {
        "VERSION", "PRESET", "BANK", "BATTERY", "POWER",
        "FLASH", "BACKUP", "BLE RADIO", "USB", "CPU", "BOOT"
    };
    static const char *subs_fixed[FLIP_SYSTEM_COUNT] = {
        "", "", "", "Stock scale estimate",
        "Charge trend + USB model",
        "No chip write proven", "Editor chunked records",
        "Endpoint in app, RF unverif", "USB-MIDI + audio",
        "Block load, relieve = drive 1x",
        "Safe after 3 faulted boots"
    };
    char bank_sub[32];
    char batt_sub[32];
    char ver_sub[32];
    battery_sub(batt_sub, sizeof(batt_sub));
    const char *subs_p[FLIP_SYSTEM_COUNT];
    char values[FLIP_SYSTEM_COUNT][20];
    for (int i = 0; i < FLIP_SYSTEM_COUNT; i++)
        subs_p[i] = subs_fixed[i];
    snprintf(ver_sub, sizeof(ver_sub), "Build %s", FLIP_GIT_HASH);
    subs_p[0] = ver_sub;
    subs_p[1] = current_preset.name;
    if (bank_open)
        snprintf(bank_sub, sizeof(bank_sub),
                 "Journal gen %u, %u appends",
                 (unsigned)bank.generation,
                 (unsigned)bank.stat_appends);
    else
        snprintf(bank_sub, sizeof(bank_sub),
                 "Factory presets only");
    subs_p[2] = bank_sub;
    subs_p[3] = batt_sub;
    snprintf(values[0], 20, "v%s", FLIP_VERSION_STRING);
    snprintf(values[1], 20, "P%02u/%02u", flip_preset_slot + 1,
             FLIP_USER_PRESET_COUNT);
    snprintf(values[2], 20, "%s", bank_open ? "OPEN" : "CLOSED");
    battery_value(values[3], 20);
    {
        const flip_power_status_t *pw = flip_power_status();
        snprintf(values[4], 20, "%s",
                 pw->state != FLIP_POWER_ACTIVE
                     ? flip_power_state_name(pw->state)
                     : flip_power_charge_name(pw->charge));
    }
    snprintf(values[5], 20, "LOCKED");
    snprintf(values[6], 20, "READY");
    snprintf(values[7], 20, "%s", flip_ble_app_state_name());
    snprintf(values[8], 20, "%s", usb_state_name());
    snprintf(values[9], 20, "%u%% PK %u%%%s",
             (unsigned)(uint8_t)(cpu_load_permille / 10u > 255u
                                     ? 255u : cpu_load_permille / 10u),
             (unsigned)(uint8_t)(cpu_peak_permille / 10u > 255u
                                     ? 255u : cpu_peak_permille / 10u),
             flip_fx_relieve(&flip_fx) ? " RLV" : "");
    snprintf(values[10], 20, "%s",
             safemode.safe ? "SAFE MODE" :
             safemode.fail_streak ? "FAULT STREAK" : "OK");
    render_info_rows(names, subs_p, values, FLIP_SYSTEM_COUNT,
                     ui_stub.system_sel, false);
    render_footer("**enc** scroll", "**HOME** menu");
}

/* NAM (dedicated mode): model identity + honest resource state.
 * ON means the FX chain, morph and looper are bypassed and the
 * history overlays the looper arena; the model rate is shown
 * against the device rate because there is no resampler. */
static void render_nam(void)
{
    const flip_nam_status_t *st = flip_nam_status();
    char buf[48];
    const char *state = st->dedicated ? "ON" :
                        st->loaded ? "READY" : "NO MODEL";
    ui_text(12, 84, &FONT_ARCH600_20, state,
            st->dedicated ? UI_COL_TEAL : UI_COL_INK, 0);
    ui_text_right(228, 84, &FONT_PLEX500_9,
                  st->synthetic ? "SYNTHETIC" :
                  st->persisted ? "SAVED" :
                  st->loaded ? "RAM ONLY" : "EDITOR UPLOAD",
                  st->dedicated ? UI_COL_TEAL : UI_COL_DIM);
    snprintf(buf, sizeof(buf), "%s",
             st->loaded ? st->name : "Push loads synthetic test");
    ui_text(12, 104, &FONT_ARCH500_11, buf, UI_COL_DIM, 0);
    ui_rect(12, 114, FB_W - 24, 1, UI_COL_LINE);
    /* Input/output trims as bars (10..400% -> 0..100). */
    snprintf(buf, sizeof(buf), "IN %u%%", st->input_gain_pct);
    ui_text(12, 132, &FONT_PLEX500_9, buf, UI_COL_INK, 0);
    ui_bar(70, 126, 110, 4,
           (st->input_gain_pct - 10u) * 100u / 390u, UI_COL_CYAN);
    snprintf(buf, sizeof(buf), "OUT %u%%", st->output_gain_pct);
    ui_text(12, 150, &FONT_PLEX500_9, buf, UI_COL_INK, 0);
    ui_bar(70, 144, 110, 4,
           (st->output_gain_pct - 10u) * 100u / 390u, UI_COL_TEAL);
    if (nam_lib_present_count() > 0)
        snprintf(buf, sizeof(buf), "CAP %u/%u \xC2\xB7 %u SAVED \xC2\xB7 %lu HZ",
                 nam_lib_active < FLIP_NAM_LIB_COUNT
                     ? nam_lib_active + 1u : 0u,
                 FLIP_NAM_LIB_COUNT, nam_lib_present_count(),
                 (unsigned long)st->sample_rate);
    else if (st->loaded)
        snprintf(buf, sizeof(buf), "MODEL %lu HZ \xC2\xB7 DEV 44118",
                 (unsigned long)st->sample_rate);
    else
        snprintf(buf, sizeof(buf), "A2-LITE \xC2\xB7 1871 WEIGHTS");
    ui_text(12, 168, &FONT_PLEX500_9, buf, UI_COL_DIM, 0);
    snprintf(buf, sizeof(buf), "%s",
             st->dedicated ? "CHAIN+MORPH+LOOPER BYPASSED"
                           : "PUSH: DEDICATED ON/OFF");
    ui_text(12, 182, &FONT_PLEX500_9, buf,
            st->dedicated ? UI_COL_AMBER : UI_COL_DIM, 0);
    render_meter_row(192, "IN",
                     (uint32_t)st->peak_in * 100u / 32768u);
    render_meter_row(204, "OUT",
                     (uint32_t)st->peak_out * 100u / 32768u);
    render_footer("**push** on/off \xC2\xB7 **enc** in",
                  nam_lib_present_count() > 1
                      ? "**para** next cap \xC2\xB7 **HOME** menu"
                      : "**L/R** out \xC2\xB7 **HOME** menu");
}

void flip_app_render_ui(void)
{
    fb_clear(UI_COL_BG);
    render_header();
    switch (ui_mode) {
    case UI_HOME: render_home(); break;
    case UI_CHAIN: render_chain(); break;
    case UI_PARAM: render_param(); break;
    case UI_TUNER: render_tuner(); break;
    case UI_METRO: render_metro(); break;
    case UI_LOOPER: render_looper(); break;
    case UI_SCENE: render_scene(); break;
    case UI_SETTINGS: render_settings(); break;
    case UI_STAGE: render_stage(); break;
    case UI_PRESETS: render_presets(); break;
    case UI_MODEL: render_model(); break;
    case UI_RENAME: render_rename(); break;
    case UI_GLOBAL_EQ: render_global_eq(); break;
    case UI_SETLIST: render_setlist(); break;
    case UI_CONNECT: render_connect(); break;
    case UI_SYSTEM: render_system(); break;
    case UI_NAM: render_nam(); break;
    case UI_MORPH: render_morph(); break;
    case UI_PITCH: render_pitch(); break;
    case UI_KEYS: render_keys(); break;
    case UI_AUTO: render_auto(); break;
    case UI_PEDALBOARD: render_pedalboard(); break;
    default: render_home(); break;
    }
    /* Persistent NAM in-chain popup over the timed hint pill
     * while DRIVE/AMP is focused (no deadline, see helper). */
    render_nam_inchain_popup();
    if (dialog_kind) render_dialog();
    /* VOL overlay over every screen (pot move or VOL-/+):
     * mockup .overlay panel, thin bar. */
    if (overlay_visible && !dialog_kind && ui_mode != UI_RENAME) {
        char buf[24];
        ui_rrect(32, 86, 176, 68, 4, UI_COL_FOOTER);
        ui_rrect_outline(32, 86, 176, 68, 4, UI_COL_LINE);
        ui_text(44, 104, &FONT_ARCH500_9, "VOLUME", UI_COL_DIM, 0);
        snprintf(buf, sizeof(buf), "%u", overlay_pct);
        ui_text(44, 136, &FONT_PLEX500_28, buf, UI_COL_INK, 0);
        ui_bar(44, 144, 152, 4, overlay_pct, UI_COL_CYAN);
    }
    /* Meter decay once per render; rendering owns no other state. */
    flip_fx.peak_in = (flip_fx.peak_in * 7) / 8;
    flip_fx.peak_out = (flip_fx.peak_out * 7) / 8;
    flip_nam_decay_peaks();
    flip_lcd_draw_rect(0, 0, FB_W, FB_H, fb);
}

int flip_app_main_iter(void)
{
    /* Watchdog: feed the hardware watchdog and the deadline
     * model every main-loop pass; an expiry here means the
     * previous pass stalled beyond the timeout (counted in
     * the model, logged once per expiry). */
    flip_hal_wdt_feed();
    if (flip_safemode_wdt_expired(&safemode, flip_hal_ms()))
        flip_log("flip_app: watchdog deadline missed (%u)\n",
                 (unsigned)safemode.wdt_missed);
    flip_safemode_wdt_feed(&safemode, flip_hal_ms());
    /* Sample the volume pot here only (handle_input signature is
     * unchanged). First sample after init is the baseline: adopt
     * it as the runtime trim, no overlay, no gain jump. Later
     * samples update the stored reading silently; a move of more
     * than the deadband from the accepted gain updates the gain
     * and shows the overlay (percent = permille / 10). */
    /* Battery gauge: sample the ch9 slot at 4 Hz. With the
     * shipped unverified calibration this tracks the raw count
     * and the low-confidence stock-scale estimate; the percent
     * stays unknown until hardware confirms the channel and
     * divider (flip_battery.h). */
    {
        uint32_t now = flip_hal_ms();
        if (!battery_seen ||
            (uint32_t)(now - battery_last_ms) >= 250u) {
            battery_seen = true;
            battery_last_ms = now;
            flip_battery_feed((int32_t)flip_hal_read_adc(3));
        }
    }
    uint32_t pot = flip_hal_read_volume_pct();
    if (pot > 1000u) pot = 1000u;
    pot_last = pot;
    if (!pot_seen) {
        pot_seen = true;
        pot_gain = pot;
    } else {
        uint32_t delta = pot > pot_gain ? pot - pot_gain
                                        : pot_gain - pot;
        if (delta > FLIP_POT_DEADBAND_PERMILLE) {
            pot_gain = pot;
            overlay_show(pot / 10u);
        }
    }

    if (geq_save_pending &&
        (int32_t)(geq_save_deadline_ms - flip_hal_ms()) <= 0)
        (void)flip_app_global_eq_save();
    if (pedal_save_pending &&
        (int32_t)(pedal_save_deadline_ms - flip_hal_ms()) <= 0)
        (void)flip_app_pedalboard_save();
    if (setlist_save_pending &&
        (int32_t)(setlist_save_deadline_ms - flip_hal_ms()) <= 0)
        (void)flip_app_setlist_save();
    if (fs_save_pending &&
        (int32_t)(fs_save_deadline_ms - flip_hal_ms()) <= 0)
        (void)flip_app_footswitch_save();
    /* Looper metadata: poll for changes the transport wrappers
     * cannot see (cap/boundary auto-close in the ISR, tempo
     * edits on METRO) and debounce-save slot 92. Never while
     * recording/overdubbing: the loop is still changing. */
    if (flip_looper_state() != FLIP_LOOP_REC &&
        flip_looper_state() != FLIP_LOOP_OVERDUB &&
        looper_metadata_sig() != looper_saved_sig &&
        !looper_save_pending)
        looper_schedule_save();
    if (looper_save_pending &&
        (int32_t)(looper_save_deadline_ms - flip_hal_ms()) <= 0) {
        if (flip_looper_state() == FLIP_LOOP_REC ||
            flip_looper_state() == FLIP_LOOP_OVERDUB)
            looper_save_deadline_ms = flip_hal_ms() + 500u;
        else
            (void)flip_app_looper_save();
    }

    if (drum_save_pending &&
        (int32_t)(drum_save_deadline_ms - flip_hal_ms()) <= 0)
        (void)flip_app_drum_save();
    if (keys_save_pending &&
        (int32_t)(keys_save_deadline_ms - flip_hal_ms()) <= 0)
        (void)flip_app_keys_save();

    /* Diatonic-third note feed: run pending tuner analysis in
     * the main loop and hand the confident note to the DSP.
     * Dropouts hold the last interval (flip_pitch_set_note). */
    if (flip_pitch_needs_note(&flip_fx.params.pitch)) {
        const flip_tuner_result_t *t = flip_tools_poll();
        flip_fx_set_pitch_note(&flip_fx, t->midi, t->valid);
    }

    flip_app_footswitch_poll(flip_hal_ms());
    flip_ble_app_poll(flip_hal_ms());
    /* USB-host MIDI keyboard detection: enumeration of a
     * MIDI device (host role is gated on hardware facts
     * today, flip_usb_host.h) auto-enters dedicated KEYS;
     * leaving HOST_READY exits it. Edge-triggered here so
     * the portable host module stays app-free. */
    {
        static bool usb_host_midi_seen = false;
        const flip_usb_host_status_t *hs = flip_usb_host_status();
        bool ready = hs->role == FLIP_USB_ROLE_HOST_READY &&
                     hs->plan.midi_interface >= 0;
        if (ready != usb_host_midi_seen) {
            usb_host_midi_seen = ready;
            flip_app_keys_controller_event(FLIP_KEYS_SRC_USB,
                                           ready);
        }
    }
    uint32_t buttons = flip_hal_read_buttons();
    int32_t enc = flip_hal_read_encoder_delta();
    flip_app_handle_input(buttons, enc);

    /* Power model (flip_power.h) on the battery cadence:
     * charging trend, idle dim/sleep, low-battery save. The
     * app owns the actions the events ask for. Activity is
     * panel input or real input signal (peak above ~-30 dBFS
     * of the Q21 meter scale), so playing never sleeps. */
    {
        uint32_t now = flip_hal_ms();
        if (!power_seen ||
            (uint32_t)(now - power_last_ms) >= 250u) {
            power_seen = true;
            power_last_ms = now;
            flip_usb_state_t us = flip_hal_usb_state();
            flip_power_input_t pin;
            pin.now_ms = now;
            pin.battery = flip_battery_status();
            pin.usb = us == FLIP_USB_CONFIGURED
                          ? FLIP_POWER_USB_CONFIGURED
                          : us == FLIP_USB_ATTACHED
                                ? FLIP_POWER_USB_ATTACHED
                                : FLIP_POWER_USB_OFF;
            pin.activity = buttons != 0 || enc != 0 ||
                           flip_fx.peak_in > (1 << 16);
            pin.preset_dirty = preset_dirty;
            pin.streaming = flip_usb_audio_capture_streaming() ||
                            flip_usb_audio_playback_streaming();
            uint32_t ev = flip_power_tick(&pin);
            if (ev & FLIP_POWER_EV_SAVE_PRESET)
                flip_power_save_done(flip_app_save_preset() == 0);
            if (ev & FLIP_POWER_EV_DIM)
                (void)flip_lcd_backlight(15);
            if (ev & (FLIP_POWER_EV_UNDIM | FLIP_POWER_EV_WAKE))
                (void)flip_lcd_backlight(ui_stub.brightness);
            if (ev & FLIP_POWER_EV_SLEEP_ENTER)
                (void)flip_lcd_backlight(0);
        }
    }

    /* Overlay expiry: unsigned-delta deadline check. Remaining
     * time wraps to a huge value once the deadline passes, so
     * anything outside 1..FLIP_OVERLAY_MS means expired. Visible
     * for exactly FLIP_OVERLAY_MS after the triggering frame. */
    if (overlay_visible && ui_mode != UI_RENAME) {
        uint32_t remaining = overlay_deadline_ms - flip_hal_ms();
        if (remaining == 0u || remaining > FLIP_OVERLAY_MS)
            overlay_visible = false;
    }

    /* While USB audio streams, isochronous frames have a 1 ms
     * deadline and no retry, but a full UI render blocks the
     * main loop (and therefore the USB poll) far longer. Input
     * above still runs every iteration; only the render is
     * throttled to 5 fps while streaming, with an immediate
     * render on any input activity so the panel stays honest.
     * Not streaming: render every iteration, as before. */
    {
        bool streaming = flip_usb_audio_capture_streaming() ||
                         flip_usb_audio_playback_streaming();
        uint32_t now = flip_hal_ms();
        if (flip_power_status()->state == FLIP_POWER_SLEEP) {
            /* Blank panel, muted output; input above still
             * polls for wake every iteration. */
        } else if (!streaming || buttons != 0 || enc != 0 ||
            (uint32_t)(now - last_render_ms) >= 200u) {
            flip_app_render_ui();
            last_render_ms = now;
        }
    }
    flip_hal_wdt_feed();
    return 0;
}
