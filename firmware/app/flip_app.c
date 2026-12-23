/*
 * flip_app.c — Application: presets, parameter editing, UI, audio
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_app.h"
#include "flip_param.h"
#include "flip_tools.h"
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
 * 40 slots costs no per-slot RAM. */
static flip_preset_t current_preset;
static uint8_t selected_param = FLIP_PARAM_DRIVE;
static uint32_t prev_buttons = 0;
/* UI state: boot HOME. Reset by flip_app_init. */
static ui_mode_t ui_mode = UI_HOME;
static flip_ui_stub_t ui_stub;
static uint32_t metro_last_tap_ms = 0;
/* Volume-pot runtime trim + VOL overlay. pot_gain is the accepted
 * trim in permille (1000 = unity until the first main-iteration
 * sample adopts the baseline); pot_last is the most recent raw
 * sample. The deadband compares against pot_gain, not pot_last,
 * so slow drift accumulates and still triggers. */
#define FLIP_POT_DEADBAND_PERMILLE 12u
#define FLIP_OVERLAY_MS 1200u
static bool pot_seen = false;
static uint32_t pot_gain = 1000;
static uint32_t pot_last = 1000;
static bool overlay_visible = false;
static uint32_t overlay_pct = 0;
static uint32_t overlay_deadline_ms = 0;
static uint32_t hint_deadline_ms = 0; /* dynamic hint bar (mockup L1) */
/* Preset bank state. Static (never stack): bank index ~1 KiB,
 * serialized preset 768 B, schema data ~0.7 KiB. */
static flip_bank_t bank;
static bool bank_open = false;
static bool preset_dirty = false;
static bool save_chord_latched = false;
static uint8_t serial_buf[FLIP_PRESET_SERIAL_SIZE];
static flip_preset_data_t preset_data;
_Static_assert(FLIP_BANK_REGION_BASE +
               2u * FLIP_BANK_HALF_SECTORS * FLIP_STORE_SECTOR == 0xA5000u,
               "bank region must end at the app-area boundary");

/* ------------------------------------------------------------------ */
/* Factory presets                                                    */
/* ------------------------------------------------------------------ */

static flip_fx_params_t base_params(void)
{
    flip_fx_params_t p;
    memset(&p, 0, sizeof(p));
    p.enabled = FLIP_FX_ALL;
    p.input_gain = 50;
    p.bass = p.mid = p.treble = 50;
    p.eq_low = p.eq_mid = p.eq_high = 50;
    p.delay_ms = 380;
    p.delay_fb = 35;
    p.master = 80;
    p.dither = true;
    for (uint8_t i = 0; i < 8; i++) p.order[i] = i;
    return p;
}

static void make_factory_preset(uint8_t slot)
{
    flip_fx_params_t p = base_params(); /* default voicing */
    const char *name = "CLEAN";
    switch (slot % FLIP_FACTORY_PRESET_COUNT) {
    case 0:

    p = base_params();
    p.drive_model = FLIP_DRIVE_CLEAN; p.drive = 25;
    p.gate = 15; p.comp = 45;
    p.bass = 55; p.mid = 45; p.treble = 60;
    p.delay_mix = 18; p.reverb_mix = 35; p.reverb_decay = 55;
    name = "CLEAN";

        break;
    case 1:
    p = base_params();
    p.drive_model = FLIP_DRIVE_CRUNCH; p.drive = 55;
    p.gate = 25; p.comp = 20;
    p.bass = 58; p.mid = 62; p.treble = 55;
    p.delay_mix = 12; p.reverb_mix = 22; p.reverb_decay = 45;
    name = "CRUNCH";

        break;
    case 2:
    p = base_params();
    p.drive_model = FLIP_DRIVE_HIGH_GAIN; p.drive = 70;
    p.gate = 55; p.comp = 10;
    p.bass = 62; p.mid = 38; p.treble = 60;
    p.eq_low = 55; p.eq_mid = 45; p.eq_high = 55;
    p.delay_mix = 8; p.reverb_mix = 15; p.reverb_decay = 40;
    name = "HIGH GAIN";

        break;
    case 3:
    p = base_params();
    p.drive_model = FLIP_DRIVE_CRUNCH; p.drive = 80;
    p.gate = 35; p.comp = 35;
    p.bass = 50; p.mid = 70; p.treble = 58;
    p.delay_ms = 460; p.delay_fb = 45; p.delay_mix = 32;
    p.reverb_mix = 40; p.reverb_decay = 65;
    name = "LEAD";
        break;
    default:
        break;
    }
    current_preset.fx = p;
    if (slot < FLIP_FACTORY_PRESET_COUNT)
        snprintf(current_preset.name, FLIP_PRESET_NAME_LEN, "%s", name);
    else
        snprintf(current_preset.name, FLIP_PRESET_NAME_LEN,
                 "USER %02u", (unsigned)slot + 1u);
}

uint8_t flip_app_preset_count(void) { return FLIP_USER_PRESET_COUNT; }

const flip_preset_t *flip_app_current_preset(void)
{
    return &current_preset;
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
        return true;
    }
    make_factory_preset(slot);
    return false;
}

void flip_app_load_preset(uint8_t slot)
{
    flip_preset_slot = (uint8_t)(slot % FLIP_USER_PRESET_COUNT);
    bool stored = load_slot(flip_preset_slot);
    preset_dirty = false; /* unsaved edits are discarded on load */
    flip_fx_set_params(&flip_fx, &current_preset.fx);
    flip_master_volume = (uint32_t)current_preset.fx.master * 10u;
    flip_log("flip_app: preset %u %s (%s)\n", flip_preset_slot + 1,
             current_preset.name,
             stored ? "bank" : "factory");
}

int flip_app_save_preset(void)
{
    if (!bank_open) return -1;
    /* The app edits name+fx only; side B/scenes are not app state
     * yet, so a save stores fx as B and disabled scenes. */
    memset(&preset_data, 0, sizeof(preset_data));
    memcpy(preset_data.name, current_preset.name,
           FLIP_PRESET_NAME_LEN);
    preset_data.fx = current_preset.fx;
    preset_data.fx_b = preset_data.fx;
    for (int i = 0; i < FLIP_SCENE_COUNT; i++)
        preset_data.scenes[i] = preset_data.fx;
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

bool flip_app_preset_dirty(void) { return preset_dirty; }

flip_bank_t *flip_app_bank(void) { return bank_open ? &bank : NULL; }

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
    flip_fx_init(&flip_fx, &current_preset.fx);
    flip_tools_init();
    flip_preset_slot = 0;
    selected_param = FLIP_PARAM_DRIVE;
    prev_buttons = 0;
    save_chord_latched = false;
    ui_mode = UI_HOME;
    memset(&ui_stub, 0, sizeof(ui_stub));
    ui_stub.metro_bpm = 120;
    ui_stub.metro_sig = 4;
    ui_stub.looper_speed = 100;
    ui_stub.brightness = 80;
    metro_last_tap_ms = 0;
    pot_seen = false;
    pot_gain = 1000;
    pot_last = 1000;
    overlay_visible = false;
    overlay_pct = 0;
    overlay_deadline_ms = 0;
    hint_deadline_ms = flip_hal_ms() + 2600u;
    flip_app_load_preset(0);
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
    flip_fx_process(&flip_fx, in_l, in_r, out_l, out_r, nframes);
    /* Tuner capture / metronome click behind their screens. The
     * click mixes over the chain output; tuner mute silences it
     * (capture still hears the dry input). */
    flip_tools_audio(in_l, in_r, out_l, out_r, nframes,
                     ui_mode == UI_TUNER, ui_mode == UI_METRO,
                     ui_stub.metro_bpm, ui_stub.metro_sig);
    /* Looper records the post-chain output and mixes playback
     * over it; keeps running on other screens once started. */
    flip_looper_audio(out_l, out_r, nframes);
    if (ui_mode == UI_TUNER && ui_stub.tuner_mute && out_l && out_r) {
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
}

/* ------------------------------------------------------------------ */
/* Parameter editing                                                  */
/* ------------------------------------------------------------------ */

static const char *param_names[FLIP_PARAM_COUNT] = {
    "DRIVE", "BASS", "MID", "TREBLE", "GATE",
    "COMP", "DELAY MS", "DELAY MIX", "REVERB", "MASTER"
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
            (ui_mode == UI_SETTINGS && ui_stub.settings_edit))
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
    flip_fx_set_params(&flip_fx, p);
    flip_master_volume = (uint32_t)p->master * 10u;
}

void flip_app_tap_tempo(uint32_t now_ms)
{
    uint16_t ms = flip_fx_tap_tempo(&flip_fx, now_ms);
    current_preset.fx.delay_ms = ms;
    preset_dirty = true;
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

/* Settings rows: 0 OUTPUT profile (real), 1 DITHER (real),
 * 2 BRIGHTNESS (stub), 3 MASTER (real, mirrors VOL). */
#define FLIP_SETTINGS_COUNT 4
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
    default: {
        uint8_t saved = selected_param;
        selected_param = FLIP_PARAM_MASTER;
        flip_app_edit_param(delta);
        selected_param = saved;
        return;
    }
    }
    preset_dirty = true;
    flip_fx_set_params(&flip_fx, &current_preset.fx);
}

static const char *drive_model_name(uint8_t m)
{
    static const char *names[FLIP_DRIVE_MODEL_COUNT] = {
        "CLEAN", "CRUNCH", "HIGH GAIN"
    };
    return names[m < FLIP_DRIVE_MODEL_COUNT ? m : 0];
}

/* Model switching per block (mockup): only DRIVE has DSP models
 * today (CLEAN/CRUNCH/HIGH GAIN); other blocks honestly have no
 * model list yet. PARA cycles while DRIVE is selected. */
static void cycle_drive_model(void)
{
    current_preset.fx.drive_model = (uint8_t)(
        (current_preset.fx.drive_model + 1u) % FLIP_DRIVE_MODEL_COUNT);
    preset_dirty = true;
    flip_fx_set_params(&flip_fx, &current_preset.fx);
}

void flip_app_handle_input(uint32_t buttons, int32_t encoder_delta)
{
    uint32_t pressed = buttons & ~prev_buttons;   /* rising edges */
    prev_buttons = buttons;
    if (pressed || encoder_delta)
        hint_deadline_ms = flip_hal_ms() + 2600u;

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
    } else if (ui_mode == UI_CHAIN || ui_mode == UI_PARAM) {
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
            flip_looper_stop_clear();
        }
    } else {
        save_chord_latched = true; /* held elsewhere: arm nothing */
    }

    /* HOME cycles top modes (PARAM returns to CHAIN); PUSH is
     * context action. Transitions first, so buttons/encoder
     * below act in the resulting screen. */
    if (pressed & FLIP_BTN_HOME) {
        static const ui_mode_t cycle[] = {
            UI_CHAIN, UI_TUNER, UI_METRO, UI_LOOPER,
            UI_SCENE, UI_SETTINGS, UI_STAGE, UI_HOME
        };
        ui_mode = ui_mode == UI_PARAM ? UI_CHAIN
                                      : cycle[ui_mode == UI_HOME ? 0 :
                                              ui_mode == UI_CHAIN ? 1 :
                                              ui_mode - UI_TUNER + 2];
        if (ui_mode != UI_SETTINGS) ui_stub.settings_edit = false;
    }
    if (pressed & FLIP_BTN_PUSH) {
        switch (ui_mode) {
        case UI_HOME: case UI_STAGE: case UI_CHAIN:
            ui_mode = UI_PARAM; break;
        case UI_PARAM: ui_mode = UI_CHAIN; break;
        case UI_TUNER: ui_stub.tuner_mute = !ui_stub.tuner_mute; break;
        case UI_METRO: { /* tap tempo stub: interval -> BPM */
            uint32_t now = flip_hal_ms();
            uint32_t dt = now - metro_last_tap_ms;
            if (metro_last_tap_ms && dt >= 250u && dt <= 1500u)
                ui_stub.metro_bpm = (uint16_t)(60000u / dt);
            metro_last_tap_ms = now;
            break;
        }
        case UI_LOOPER:
            flip_looper_transport();
            break;
        case UI_SCENE:
            ui_stub.scene = (uint8_t)((ui_stub.scene + 1u) & 3u);
            break;
        case UI_SETTINGS:
            ui_stub.settings_edit = !ui_stub.settings_edit;
            break;
        default: break;
        }
    }

    /* LEFT/RIGHT/PARA in the resulting screen. */
    if (!chord_suppress) {
        int lr = (pressed & FLIP_BTN_RIGHT) ? 1 :
                 (pressed & FLIP_BTN_LEFT) ? -1 : 0;
        if (ui_mode == UI_HOME || ui_mode == UI_STAGE) {
            /* Both edges apply in order (chord in HOME navigates
             * away and back, discarding edits, never saves). */
            if (pressed & FLIP_BTN_LEFT)
                flip_app_load_preset((uint8_t)(
                    flip_preset_slot + FLIP_USER_PRESET_COUNT - 1));
            if (pressed & FLIP_BTN_RIGHT)
                flip_app_load_preset(
                    (uint8_t)(flip_preset_slot + 1));
        } else if (lr) {
            switch (ui_mode) {
            case UI_CHAIN: case UI_PARAM:
                move_selection(lr); break;
            case UI_METRO:
                ui_stub.metro_bpm = (uint16_t)clamp_u8(
                    (int)ui_stub.metro_bpm + lr, 40, 240);
                if (ui_stub.metro_bpm < 40) ui_stub.metro_bpm = 40;
                break;
            case UI_LOOPER:
                ui_stub.looper_speed = clamp_u8(
                    (int)ui_stub.looper_speed + lr * 5, 50, 150);
                flip_looper_set_speed(ui_stub.looper_speed);
                break;
            case UI_SCENE:
                ui_stub.scene = (uint8_t)((ui_stub.scene + lr) & 3);
                break;
            case UI_SETTINGS:
                ui_stub.settings_sel = (uint8_t)(
                    (ui_stub.settings_sel + lr + FLIP_SETTINGS_COUNT) %
                    FLIP_SETTINGS_COUNT);
                ui_stub.settings_edit = false;
                break;
            default: break;
            }
        }
        if (pressed & FLIP_BTN_PARA) {
            if ((ui_mode == UI_CHAIN || ui_mode == UI_PARAM) &&
                selected_param == FLIP_PARAM_DRIVE)
                cycle_drive_model();
            else if (ui_mode == UI_HOME || ui_mode == UI_STAGE)
                flip_app_load_preset(
                    (uint8_t)(flip_preset_slot + 1));
            else if (ui_mode == UI_LOOPER) {
                ui_stub.looper_reverse = !ui_stub.looper_reverse;
                flip_looper_set_reverse(ui_stub.looper_reverse);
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
        case UI_CHAIN: move_selection(encoder_delta); break;
        case UI_METRO: {
            int bpm = (int)ui_stub.metro_bpm +
                      (int)clamp_delta(encoder_delta);
            ui_stub.metro_bpm = (uint16_t)(bpm < 40 ? 40 :
                                           bpm > 240 ? 240 : bpm);
            break;
        }
        case UI_LOOPER:
            ui_stub.looper_speed = clamp_u8(
                (int)ui_stub.looper_speed +
                    (int)clamp_delta(encoder_delta), 50, 150);
            flip_looper_set_speed(ui_stub.looper_speed);
            break;
        case UI_SCENE:
            ui_stub.morph_pct = clamp_u8(
                (int)ui_stub.morph_pct +
                    (int)clamp_delta(encoder_delta), 0, 100);
            break;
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

static FLIP_POOL flip_color_t fb[FB_W * FB_H];

static void fb_clear(flip_color_t c)
{
    for (uint32_t i = 0; i < FB_W * FB_H; i++) fb[i] = c;
}

static void fb_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                    flip_color_t c)
{
    if (x >= FB_W || y >= FB_H) return;
    if ((uint32_t)x + w > FB_W) w = (uint16_t)(FB_W - x);
    if ((uint32_t)y + h > FB_H) h = (uint16_t)(FB_H - y);
    for (uint16_t row = 0; row < h; row++)
        for (uint16_t col = 0; col < w; col++)
            fb[(y + row) * FB_W + (x + col)] = c;
}

/* 5x7 font, row-major: glyph[row] holds 5 pixels in bits
 * 4..0 (bit 4 = leftmost). Original glyphs authored for
 * FLIPSIDE; covers 0x20..0x5A, lowercase folds to upper. */
static const uint8_t font5x7[96][7] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /*   */
    {0x04,0x04,0x04,0x04,0x04,0x00,0x04}, /* ! */
    {0x0a,0x0a,0x0a,0x00,0x00,0x00,0x00}, /* " */
    {0x0a,0x0a,0x1f,0x0a,0x1f,0x0a,0x0a}, /* # */
    {0x04,0x0f,0x15,0x0e,0x05,0x1e,0x04}, /* $ */
    {0x18,0x19,0x01,0x02,0x04,0x08,0x13}, /* % */
    {0x0e,0x11,0x11,0x0e,0x15,0x12,0x0d}, /* & */
    {0x04,0x04,0x08,0x00,0x00,0x00,0x00}, /* \' */
    {0x01,0x02,0x04,0x04,0x04,0x02,0x01}, /* ( */
    {0x10,0x08,0x04,0x04,0x04,0x08,0x10}, /* ) */
    {0x00,0x0a,0x04,0x1f,0x04,0x0a,0x00}, /* * */
    {0x00,0x04,0x04,0x1f,0x04,0x04,0x00}, /* + */
    {0x00,0x00,0x00,0x00,0x0c,0x0c,0x08}, /* , */
    {0x00,0x00,0x00,0x1f,0x00,0x00,0x00}, /* - */
    {0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}, /* . */
    {0x01,0x01,0x02,0x04,0x08,0x10,0x10}, /* / */
    {0x0e,0x13,0x15,0x19,0x11,0x11,0x0e}, /* 0 */
    {0x04,0x0c,0x14,0x04,0x04,0x04,0x1f}, /* 1 */
    {0x0e,0x11,0x01,0x02,0x04,0x08,0x1f}, /* 2 */
    {0x1f,0x02,0x04,0x02,0x01,0x11,0x0e}, /* 3 */
    {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, /* 4 */
    {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}, /* 5 */
    {0x04,0x08,0x10,0x1e,0x11,0x11,0x0e}, /* 6 */
    {0x1f,0x01,0x02,0x02,0x04,0x04,0x04}, /* 7 */
    {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, /* 8 */
    {0x0e,0x11,0x11,0x0f,0x01,0x02,0x04}, /* 9 */
    {0x00,0x0c,0x0c,0x00,0x0c,0x0c,0x00}, /* : */
    {0x00,0x0c,0x0c,0x00,0x0c,0x0c,0x08}, /* ; */
    {0x02,0x04,0x08,0x10,0x08,0x04,0x02}, /* < */
    {0x00,0x00,0x1f,0x00,0x1f,0x00,0x00}, /* = */
    {0x08,0x04,0x02,0x01,0x02,0x04,0x08}, /* > */
    {0x0e,0x11,0x01,0x02,0x04,0x00,0x04}, /* ? */
    {0x0e,0x11,0x17,0x15,0x17,0x10,0x0e}, /* @ */
    {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, /* A */
    {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}, /* B */
    {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, /* C */
    {0x1e,0x11,0x11,0x11,0x11,0x11,0x1e}, /* D */
    {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, /* E */
    {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}, /* F */
    {0x0e,0x11,0x10,0x13,0x11,0x11,0x0e}, /* G */
    {0x11,0x11,0x11,0x1f,0x11,0x11,0x11}, /* H */
    {0x1f,0x04,0x04,0x04,0x04,0x04,0x1f}, /* I */
    {0x1f,0x01,0x01,0x01,0x01,0x11,0x0e}, /* J */
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, /* K */
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1f}, /* L */
    {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, /* M */
    {0x11,0x19,0x19,0x15,0x13,0x13,0x11}, /* N */
    {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, /* O */
    {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}, /* P */
    {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, /* Q */
    {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}, /* R */
    {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, /* S */
    {0x1f,0x04,0x04,0x04,0x04,0x04,0x04}, /* T */
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, /* U */
    {0x11,0x11,0x11,0x11,0x11,0x0a,0x04}, /* V */
    {0x11,0x11,0x11,0x15,0x15,0x1b,0x11}, /* W */
    {0x11,0x0a,0x04,0x04,0x04,0x0a,0x11}, /* X */
    {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, /* Y */
    {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}, /* Z */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
};
static void fb_putc(uint16_t x, uint16_t y, char ch, flip_color_t fg,
                    flip_color_t bg, uint8_t scale)
{
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    if (ch < 0x20 || ch > 0x5a) return;
    const uint8_t *glyph = font5x7[ch - 0x20];
    for (uint16_t row = 0; row < 7; row++) {
        for (uint16_t col = 0; col < 5; col++) {
            flip_color_t c = (glyph[row] & (1 << (4 - col))) ? fg : bg;
            fb_rect((uint16_t)(x + col * scale), (uint16_t)(y + row * scale),
                    scale, scale, c);
        }
    }
}

static void fb_puts(uint16_t x, uint16_t y, const char *s, flip_color_t fg,
                    flip_color_t bg, uint8_t scale)
{
    while (*s) {
        fb_putc(x, y, *s, fg, bg, scale);
        x = (uint16_t)(x + 6 * scale);
        s++;
    }
}

/* Design tokens (docs/firmware-design.md). Color is never the
 * sole indicator: active also inverts, dirty also shows "*",
 * clipping also shows "CLIP", off also reads OFF/muted label. */
/* Approved mockup palette (flipside-ui-mockup, L1): slate bg
 * #101417, panel #1d262e, fg #f0f3f4, muted #8b969e, cyan
 * #35c4dc = selection, teal #2fbf9b = active, amber #e8a33d =
 * warning/rec/clip. No red, no orange, no green: color only
 * ever means state. */
enum {
    COL_BG = 0x10A2, COL_PANEL = 0x1925, COL_FG = 0xF7BE,
    COL_MUTED = 0x8CB3, COL_PRIMARY = 0x363B, COL_SECONDARY = 0x2DF3,
    COL_ACCENT = 0x2DF3, COL_WARN = 0xED07, COL_DESTRUCTIVE = 0xED07,
    COL_CYAN = 0x363B, COL_ORANGE = 0x2DF3, COL_BLACK = 0x0000,
    COL_TRACK = 0x2945
};

static void fb_bar(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                   uint32_t pct, flip_color_t fg)
{
    if (pct > 100u) pct = 100u;
    uint16_t fill = (uint16_t)(((uint32_t)w * pct) / 100u);
    fb_rect(x, y, fill, h, fg);
    fb_rect((uint16_t)(x + fill), y, (uint16_t)(w - fill), h,
            COL_TRACK);
}

static const char *ui_mode_label(ui_mode_t m)
{
    static const char *labels[UI_MODE_COUNT] = {
        "HOME", "CHAIN", "PARAM", "TUNER", "METRO",
        "LOOPER", "SCENE", "SETTINGS", "STAGE"
    };
    return labels[m];
}

/* Top bar: brand, screen label, preset slot. */
static void render_header(void)
{
    char buf[16];
    fb_rect(0, 0, FB_W, 40, COL_PANEL);
    fb_puts(8, 6, "FLIP", COL_CYAN, COL_PANEL, 2);
    fb_puts(56, 6, "SIDE", COL_ORANGE, COL_PANEL, 2);
    snprintf(buf, sizeof(buf), "P%02u/%02u", flip_preset_slot + 1,
             FLIP_USER_PRESET_COUNT);
    fb_puts(FB_W - 8 - 6 * 12, 6, buf, COL_FG, COL_PANEL, 2);
    fb_puts(8, 26, ui_mode_label(ui_mode), COL_FG, COL_PANEL, 1);
    if (preset_dirty)
        fb_puts((uint16_t)(14 + strlen(ui_mode_label(ui_mode)) * 6),
                26, "*", COL_WARN, COL_PANEL, 1);
}

/* Dynamic hint bar (mockup): floating pill shown for 2.6 s after
 * any input or screen change, hidden otherwise so the chain owns
 * the screen. Layout never shifts: the pill overlays the bottom. */
static void render_footer(const char *hint)
{
    if ((int32_t)(hint_deadline_ms - flip_hal_ms()) <= 0) return;
    uint16_t w = (uint16_t)(strlen(hint) * 6 + 16);
    if (w > FB_W - 16) w = FB_W - 16;
    fb_rect(8, FB_H - 24, w, 16, COL_PANEL);
    fb_rect(8, FB_H - 24, 2, 16, COL_CYAN);
    fb_puts(16, FB_H - 20, hint, COL_FG, COL_PANEL, 1);
}

static void render_meters(uint16_t y, uint16_t w)
{
    uint32_t in_pct = (flip_fx.peak_in * 100u) >> 21;
    uint32_t out_pct = (flip_fx.peak_out * 100u) >> 21;
    bool clip = in_pct >= 98u || out_pct >= 98u;
    fb_puts(8, (uint16_t)(y + 2), "IN", COL_FG, COL_BG, 1);
    fb_bar(32, y, w, 9, in_pct,
           in_pct >= 98u ? COL_DESTRUCTIVE : COL_CYAN);
    fb_puts(8, (uint16_t)(y + 16), "OUT", COL_FG, COL_BG, 1);
    fb_bar(32, (uint16_t)(y + 14), w, 9, out_pct,
           out_pct >= 98u ? COL_DESTRUCTIVE : COL_ORANGE);
    if (clip)
        fb_puts((uint16_t)(36 + w), (uint16_t)(y + 2), "CLIP",
                COL_DESTRUCTIVE, COL_BG, 1);
}

static void render_home(void)
{
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[40];
    fb_puts(8, 52, preset->name, COL_FG, COL_BG, 3);
    if (preset_dirty)
        fb_puts((uint16_t)(8 + strlen(preset->name) * 18), 52, "*",
                COL_WARN, COL_BG, 3);
    /* L1 signal chain (approved mockup): blocks in audio order
     * (preset order[] permutation), linked by arrows, teal =
     * active, slate = bypassed, cyan outline = block owning the
     * selected parameter. Two rows of four, wrap arrow at right. */
    static const struct { uint8_t bit; const char *label; } fx_ind[] = {
        { FLIP_FX_GATE, "GATE" }, { FLIP_FX_COMP, "COMP" },
        { FLIP_FX_DRIVE, "DRV" }, { FLIP_FX_TONE, "TONE" },
        { FLIP_FX_EQ, "EQ" },     { FLIP_FX_CAB, "CAB" },
        { FLIP_FX_DELAY, "DLY" }, { FLIP_FX_REVERB, "REV" },
    };
    static const int8_t param_block[FLIP_PARAM_COUNT] = {
        2, 3, 3, 3, 0, 1, 6, 6, 7, -1 /* DRIVE BASS MID TREBLE
                                          GATE COMP DLY DLY REV MST */
    };
    /* Display order = slot order for GATE..CAB (MOD slot reserved,
     * no DSP yet, not shown), then DELAY/REVERB tails bus. */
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
    chain[6] = 6; chain[7] = 7; /* DLY, REV */
    for (uint32_t i = 0; i < 8; i++) {
        uint8_t mod = chain[i];
        uint16_t x = (uint16_t)(8 + (i % 4) * 58);
        uint16_t y = (uint16_t)(84 + (i / 4) * 22);
        bool on = (preset->fx.enabled & fx_ind[mod].bit) != 0;
        fb_rect(x, y, 48, 16, on ? COL_ACCENT : COL_PANEL);
        if (param_block[selected_param] == (int8_t)mod) {
            fb_rect(x, y, 48, 2, COL_CYAN);
            fb_rect(x, (uint16_t)(y + 14), 48, 2, COL_CYAN);
            fb_rect(x, y, 2, 16, COL_CYAN);
            fb_rect((uint16_t)(x + 46), y, 2, 16, COL_CYAN);
        }
        fb_puts((uint16_t)(x + 4), (uint16_t)(y + 4), fx_ind[mod].label,
                on ? COL_BLACK : COL_MUTED,
                on ? COL_ACCENT : COL_PANEL, 1);
        if (i % 4 != 3)
            fb_puts((uint16_t)(x + 49), (uint16_t)(y + 4), ">",
                    COL_CYAN, COL_BG, 1);
        else if (i == 3)
            fb_puts((uint16_t)(x + 49), (uint16_t)(y + 4), "v",
                    COL_CYAN, COL_BG, 1);
    }
    int value = flip_app_param_value(selected_param);
    int bar_max = (selected_param == FLIP_PARAM_DELAY_MS) ? 900 : 100;
    snprintf(buf, sizeof(buf), "%s %d",
             flip_app_param_name(selected_param), value);
    fb_puts(8, 132, buf, COL_CYAN, COL_BG, 2);
    fb_bar(8, 152, 224, 12, (uint32_t)((value * 100) / bar_max),
           COL_CYAN);
    render_meters(174, 150);
    render_footer("L/R PRESET HOME MENU ENC EDIT");
}

/* CHAIN: 6-row scrolling window over the 10 editable params,
 * selected row inverted (accent), module on/off dot + label. */
static void render_chain(void)
{
    static const uint8_t param_bit[FLIP_PARAM_COUNT] = {
        FLIP_FX_DRIVE, FLIP_FX_TONE, FLIP_FX_TONE, FLIP_FX_TONE,
        FLIP_FX_GATE, FLIP_FX_COMP, FLIP_FX_DELAY, FLIP_FX_DELAY,
        FLIP_FX_REVERB, 0
    };
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[40];
    fb_puts(120, 26, preset->name, COL_FG, COL_PANEL, 1);
    int start = (int)selected_param - 2;
    if (start > FLIP_PARAM_COUNT - 6) start = FLIP_PARAM_COUNT - 6;
    if (start < 0) start = 0;
    for (int row = 0; row < 6; row++) {
        uint8_t i = (uint8_t)(start + row);
        uint16_t y = (uint16_t)(48 + row * 26);
        bool sel = i == selected_param;
        bool on = param_bit[i] == 0 ||
                  (preset->fx.enabled & param_bit[i]) != 0;
        flip_color_t row_bg = sel ? COL_CYAN : COL_BG;
        if (sel) fb_rect(4, y, FB_W - 8, 22, row_bg);
        fb_rect(10, (uint16_t)(y + 6), 10, 10,
                on ? COL_PRIMARY : COL_MUTED);
        if (i == FLIP_PARAM_DRIVE)
            snprintf(buf, sizeof(buf), "DRIVE %d %s",
                     flip_app_param_value(i),
                     drive_model_name(preset->fx.drive_model));
        else
            snprintf(buf, sizeof(buf), "%s %d %s",
                     flip_app_param_name(i), flip_app_param_value(i),
                     on ? "ON" : "OFF");
        fb_puts(28, (uint16_t)(y + 4), buf, sel ? COL_BLACK : COL_FG,
                row_bg, 2);
    }
    render_footer(selected_param == FLIP_PARAM_DRIVE
                  ? "ENC SELECT PUSH EDIT PARA MODEL"
                  : "ENC SELECT PUSH EDIT L+R SAVE");
}

/* PARAM: large value, bar, range/curve from param metadata,
 * related (neighbour) params. */
static void render_param(void)
{
    static const uint16_t param_pid[FLIP_PARAM_COUNT] = {
        FLIP_PID_DRIVE, FLIP_PID_BASS, FLIP_PID_MID, FLIP_PID_TREBLE,
        FLIP_PID_GATE, FLIP_PID_COMP, FLIP_PID_DELAY_MS,
        FLIP_PID_DELAY_MIX, FLIP_PID_REVERB_MIX, FLIP_PID_MASTER
    };
    static const char *curve_names[] = { "LINEAR", "LOG", "EXP",
                                         "STEP" };
    const flip_param_meta_t *meta =
        flip_param_meta(param_pid[selected_param]);
    char buf[40];
    int value = flip_app_param_value(selected_param);
    fb_puts(8, 52, flip_app_param_name(selected_param), COL_CYAN,
            COL_BG, 2);
    if (preset_dirty) fb_puts(200, 52, "*", COL_WARN, COL_BG, 2);
    snprintf(buf, sizeof(buf), "%d", value);
    fb_puts(8, 84, buf, COL_FG, COL_BG, 3);
    int lo = meta ? (int)meta->min : 0;
    int hi = meta ? (int)meta->max : 100;
    fb_bar(8, 120, 224, 16,
           (uint32_t)(((value - lo) * 100) / (hi - lo)), COL_ACCENT);
    if (selected_param == FLIP_PARAM_DRIVE) {
        snprintf(buf, sizeof(buf), "MODEL %s",
                 drive_model_name(
                     flip_app_current_preset()->fx.drive_model));
        fb_puts(120, 52, buf, COL_ACCENT, COL_BG, 1);
    }
    snprintf(buf, sizeof(buf), "RANGE %d-%d %s", lo, hi,
             meta ? curve_names[meta->curve & 3u] : "LINEAR");
    fb_puts(8, 146, buf, COL_FG, COL_BG, 1);
    uint8_t prev = (uint8_t)((selected_param + FLIP_PARAM_COUNT - 1) %
                             FLIP_PARAM_COUNT);
    uint8_t next = (uint8_t)((selected_param + 1) % FLIP_PARAM_COUNT);
    snprintf(buf, sizeof(buf), "< %s %d", flip_app_param_name(prev),
             flip_app_param_value(prev));
    fb_puts(8, 166, buf, COL_SECONDARY, COL_BG, 1);
    snprintf(buf, sizeof(buf), "> %s %d", flip_app_param_name(next),
             flip_app_param_value(next));
    fb_puts(8, 182, buf, COL_SECONDARY, COL_BG, 1);
    render_footer(selected_param == FLIP_PARAM_DRIVE
                  ? "ENC EDIT PARA MODEL PUSH CHAIN"
                  : "ENC EDIT L/R PARAM PUSH CHAIN");
}

/* TUNER: real autocorrelation pitch (flip_tools), analysis in
 * the main loop. No confident pitch renders NO SIGNAL, never a
 * fake note. PUSH toggles output mute. */
static void render_tuner(void)
{
    static const char *names[12] = {
        "C", "C#", "D", "D#", "E", "F",
        "F#", "G", "G#", "A", "A#", "B"
    };
    const flip_tuner_result_t *t = flip_tools_poll();
    char buf[40];
    if (t->valid) {
        snprintf(buf, sizeof(buf), "%s%u", names[t->midi % 12u],
                 (unsigned)(t->midi / 12u) - 1u);
        fb_puts(84, 64, buf, COL_FG, COL_BG, 3);
        snprintf(buf, sizeof(buf), "%u.%u HZ %+dC",
                 (unsigned)(t->freq_mhz / 1000u),
                 (unsigned)((t->freq_mhz % 1000u) / 100u),
                 (int)t->cents);
        fb_puts(64, 104, buf, COL_CYAN, COL_BG, 1);
    } else {
        fb_puts(84, 64, "--", COL_FG, COL_BG, 3);
        fb_puts(72, 104, "NO SIGNAL", COL_WARN, COL_BG, 1);
    }
    fb_bar(20, 140, 200, 10, 50, COL_PRIMARY);
    int needle = 118 + (t->valid ? (int)t->cents * 2 : 0);
    fb_rect((uint16_t)needle, 132, 4, 26, COL_ACCENT);
    fb_puts(20, 156, "-50", COL_FG, COL_BG, 1);
    fb_puts(104, 156, "0", COL_FG, COL_BG, 1);
    fb_puts(196, 156, "+50", COL_FG, COL_BG, 1);
    fb_puts(8, 186, ui_stub.tuner_mute ? "MUTED" : "MUTE OFF",
            ui_stub.tuner_mute ? COL_DESTRUCTIVE : COL_FG, COL_BG, 1);
    render_footer("PUSH MUTE HOME MENU");
}

/* METRONOME: real click audio (flip_tools, accent on beat 1);
 * beat indicator follows the audio beat counter. */
static void render_metro(void)
{
    char buf[40];
    snprintf(buf, sizeof(buf), "%u", ui_stub.metro_bpm);
    fb_puts(64, 64, buf, COL_FG, COL_BG, 3);
    fb_puts(150, 84, "BPM", COL_CYAN, COL_BG, 2);
    snprintf(buf, sizeof(buf), "%u/4", ui_stub.metro_sig);
    fb_puts(88, 116, buf, COL_FG, COL_BG, 1);
    uint32_t beat = flip_tools_metro_beat() % ui_stub.metro_sig;
    for (uint8_t i = 0; i < ui_stub.metro_sig; i++) {
        uint16_t x = (uint16_t)(72 + i * 28);
        bool on = i == beat;
        fb_rect(x, 150, 18, 18, on ? COL_ACCENT : COL_MUTED);
        snprintf(buf, sizeof(buf), "%u", i + 1);
        fb_puts((uint16_t)(x + 6), 156, buf,
                on ? COL_BLACK : COL_FG, on ? COL_ACCENT : COL_MUTED, 1);
    }
    render_footer("PUSH TAP ENC BPM HOME MENU");
}

/* LOOPER: real transport over the flip_tools looper. State is
 * mirrored into ui_stub each render (ISR may auto-close REC). */
static void render_looper(void)
{
    static const char *states[] = { "STOP", "REC", "PLAY", "OVERDUB" };
    char buf[40];
    ui_stub.looper_state = (uint8_t)flip_looper_state();
    fb_puts(8, 56, states[ui_stub.looper_state & 3u], COL_FG, COL_BG, 3);
    uint32_t pct = ui_stub.looper_state == FLIP_LOOP_REC
                       ? (flip_looper_length_ms() * 100u) / 3000u
                       : flip_looper_pos_pct();
    fb_bar(8, 110, 224, 16, pct,
           ui_stub.looper_state == FLIP_LOOP_REC ? COL_DESTRUCTIVE
                                                 : COL_ACCENT);
    snprintf(buf, sizeof(buf), "SPEED %u%% %s", ui_stub.looper_speed,
             ui_stub.looper_reverse ? "REVERSE" : "FORWARD");
    fb_puts(8, 146, buf, COL_FG, COL_BG, 1);
    if (flip_looper_length_ms())
        snprintf(buf, sizeof(buf), "LOOP %u.%us MAX 3.0s",
                 flip_looper_length_ms() / 1000u,
                 (flip_looper_length_ms() % 1000u) / 100u);
    else
        snprintf(buf, sizeof(buf), "NO LOOP");
    fb_puts(8, 170, buf, COL_MUTED, COL_BG, 1);
    render_footer("PUSH REC/PLAY L+R STOP");
}

/* SCENE shell: A/B/C/D selection + morph percent are stub
 * state; scene snapshots exist in the preset schema but scene
 * switching/morph DSP does not, and is not faked here. */
static void render_scene(void)
{
    char buf[40];
    for (uint8_t i = 0; i < 4; i++) {
        uint16_t x = (uint16_t)(8 + i * 58);
        bool sel = i == ui_stub.scene;
        fb_rect(x, 64, 52, 52, sel ? COL_ACCENT : COL_MUTED);
        snprintf(buf, sizeof(buf), "%c", 'A' + i);
        fb_puts((uint16_t)(x + 17), 82, buf,
                sel ? COL_BLACK : COL_FG, sel ? COL_ACCENT : COL_MUTED,
                3);
    }
    snprintf(buf, sizeof(buf), "MORPH %u%% (SHELL)",
             ui_stub.morph_pct);
    fb_puts(8, 140, buf, COL_FG, COL_BG, 1);
    fb_bar(8, 160, 224, 14, ui_stub.morph_pct, COL_PRIMARY);
    render_footer("L/R SCENE ENC MORPH HOME MENU");
}

/* SETTINGS: OUTPUT profile + DITHER + MASTER are real preset
 * state (dirty on edit); BRIGHTNESS is a stub (no backlight
 * driver yet) and never dirties the preset. */
static void render_settings(void)
{
    static const char *output_names[] = { "PHONES", "AMP", "MIXER" };
    char values[FLIP_SETTINGS_COUNT][24];
    snprintf(values[0], sizeof(values[0]), "%s",
             output_names[current_preset.fx.output_profile <= 2
                              ? current_preset.fx.output_profile : 0]);
    snprintf(values[1], sizeof(values[1]), "%s",
             current_preset.fx.dither ? "ON" : "OFF");
    snprintf(values[2], sizeof(values[2]), "%u (SHELL)",
             ui_stub.brightness);
    snprintf(values[3], sizeof(values[3]), "%d",
             flip_app_param_value(FLIP_PARAM_MASTER));
    static const char *names[FLIP_SETTINGS_COUNT] = {
        "OUTPUT", "DITHER", "BRIGHTNESS", "MASTER"
    };
    for (uint8_t i = 0; i < FLIP_SETTINGS_COUNT; i++) {
        uint16_t y = (uint16_t)(56 + i * 34);
        bool sel = i == ui_stub.settings_sel;
        flip_color_t row_bg = sel ? (ui_stub.settings_edit
                                         ? COL_WARN : COL_ACCENT)
                                  : COL_BG;
        if (sel) fb_rect(4, y, FB_W - 8, 28, row_bg);
        fb_puts(12, (uint16_t)(y + 7), names[i],
                sel ? COL_BLACK : COL_FG, row_bg, 2);
        fb_puts(150, (uint16_t)(y + 7), values[i],
                sel ? COL_BLACK : COL_CYAN, row_bg, 2);
    }
    render_footer(ui_stub.settings_edit
                      ? "ENC EDIT PUSH DONE HOME MENU"
                      : "ENC SCROLL PUSH EDIT HOME MENU");
}

/* STAGE: high-contrast HOME -- black bg, huge preset, master
 * bar, big meters. Same controls as HOME. */
static void render_stage(void)
{
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[40];
    snprintf(buf, sizeof(buf), "P%02u", flip_preset_slot + 1);
    fb_puts(8, 52, buf, COL_ACCENT, COL_BLACK, 3);
    fb_puts(8, 92, preset->name, COL_FG, COL_BLACK, 3);
    if (preset_dirty)
        fb_puts((uint16_t)(8 + strlen(preset->name) * 18), 92, "*",
                COL_WARN, COL_BLACK, 3);
    snprintf(buf, sizeof(buf), "MASTER %d",
             flip_app_param_value(FLIP_PARAM_MASTER));
    fb_puts(8, 140, buf, COL_FG, COL_BLACK, 2);
    fb_bar(8, 162, 224, 16,
           (uint32_t)flip_app_param_value(FLIP_PARAM_MASTER),
           COL_ACCENT);
    render_meters(190, 150);
    render_footer("L/R PRESET HOME MENU ENC EDIT");
}

void flip_app_render_ui(void)
{
    fb_clear(ui_mode == UI_STAGE ? COL_BLACK : COL_BG);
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
    default: render_home(); break;
    }
    /* VOL overlay over every screen (pot move or VOL-/+). */
    if (overlay_visible) {
        char buf[40];
        fb_rect(32, 92, 176, 56, COL_PANEL);
        fb_rect(32, 92, 176, 2, COL_WARN);
        fb_rect(32, 146, 176, 2, COL_WARN);
        fb_rect(32, 92, 2, 56, COL_WARN);
        fb_rect(206, 92, 2, 56, COL_WARN);
        snprintf(buf, sizeof(buf), "VOL %d", (int)overlay_pct);
        fb_puts(48, 102, buf, COL_FG, COL_PANEL, 2);
        fb_bar(48, 128, 144, 10, overlay_pct, COL_CYAN);
    }
    /* Meter decay once per render; rendering owns no other state. */
    flip_fx.peak_in = (flip_fx.peak_in * 7) / 8;
    flip_fx.peak_out = (flip_fx.peak_out * 7) / 8;
    flip_lcd_draw_rect(0, 0, FB_W, FB_H, fb);
}

int flip_app_main_iter(void)
{
    /* Sample the volume pot here only (handle_input signature is
     * unchanged). First sample after init is the baseline: adopt
     * it as the runtime trim, no overlay, no gain jump. Later
     * samples update the stored reading silently; a move of more
     * than the deadband from the accepted gain updates the gain
     * and shows the overlay (percent = permille / 10). */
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

    uint32_t buttons = flip_hal_read_buttons();
    int32_t enc = flip_hal_read_encoder_delta();
    flip_app_handle_input(buttons, enc);

    /* Overlay expiry: unsigned-delta deadline check. Remaining
     * time wraps to a huge value once the deadline passes, so
     * anything outside 1..FLIP_OVERLAY_MS means expired. Visible
     * for exactly FLIP_OVERLAY_MS after the triggering frame. */
    if (overlay_visible) {
        uint32_t remaining = overlay_deadline_ms - flip_hal_ms();
        if (remaining == 0u || remaining > FLIP_OVERLAY_MS)
            overlay_visible = false;
    }

    flip_app_render_ui();
    flip_hal_wdt_feed();
    return 0;
}
