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


/* ------------------------------------------------------------------ */
/* UI foundation (stage 0, docs/ui-foundation.md): exact mockup       */
/* tokens, 2bpp Archivo/Plex bitmap text, primitives, status bar,     */
/* topbar and hint pill. Other screens still render with the legacy   */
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
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) ui_px(x + i, y + j, c);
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
static void ui_rrect(int x, int y, int w, int h, int r, flip_color_t c)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            if (!ui_corner_cut(i, j, w, h, r)) ui_px(x + i, y + j, c);
}
static void ui_rrect_outline(int x, int y, int w, int h, int r,
                             flip_color_t c)
{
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
            uint32_t bit = 0;
            for (int j = 0; j < g->h; j++)
                for (int i = 0; i < g->w; i++, bit++) {
                    uint8_t byte = f->bits[g->off + bit / 4];
                    uint8_t lv = (uint8_t)((byte >> (6 - 2 * (bit % 4))) & 3u);
                    if (lv) {
                        int px = gx + i, py = gy + j;
                        if (px >= 0 && px < FB_W && py >= 0 && py < FB_H)
                            fb[py * FB_W + px] =
                                ui_blend(color, fb[py * FB_W + px], lv);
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

/* Legacy 5x7 font (screens awaiting their faithful stage), row-major: glyph[row] holds 5 pixels in bits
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
/* Legacy-screen colors alias the exact mockup tokens (flip_ui.h). */
enum {
    COL_BG = UI_COL_BG, COL_PANEL = UI_COL_PANEL, COL_FG = UI_COL_INK,
    COL_MUTED = UI_COL_DIM, COL_PRIMARY = UI_COL_CYAN,
    COL_SECONDARY = UI_COL_TEAL, COL_ACCENT = UI_COL_TEAL,
    COL_WARN = UI_COL_AMBER, COL_DESTRUCTIVE = UI_COL_AMBER,
    COL_CYAN = UI_COL_CYAN, COL_ORANGE = UI_COL_TEAL,
    COL_BLACK = UI_COL_BG, COL_TRACK = UI_COL_TRACK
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

/* Status bar (mockup): BT/USB icons, center alerts, battery.
 * Honest states: no BT/USB stack in the firmware yet, so both
 * icons render OFF; battery channel ch9 is UNVERIFIED, so the
 * shell stays empty with "--%" - never an invented percent. */
static void render_statusbar(void)
{
    ui_icon_bt(12, 10, UI_COL_ICONOFF, true);
    ui_icon_usb(30, 10, UI_COL_ICONOFF, true);
    char alerts[32] = "";
    uint32_t in_pct = (flip_fx.peak_in * 100u) >> 21;
    uint32_t out_pct = (flip_fx.peak_out * 100u) >> 21;
    if (flip_looper_state() == FLIP_LOOP_REC ||
        flip_looper_state() == FLIP_LOOP_OVERDUB)
        snprintf(alerts, sizeof(alerts), "REC");
    if (ui_stub.tuner_mute)
        snprintf(alerts + strlen(alerts), sizeof(alerts) - strlen(alerts),
                 "%sMUTE", alerts[0] ? "  " : "");
    if (in_pct >= 98u || out_pct >= 98u)
        snprintf(alerts + strlen(alerts), sizeof(alerts) - strlen(alerts),
                 "%sCLIP", alerts[0] ? "  " : "");
    if (alerts[0]) {
        int w = ui_text_w(&FONT_PLEX500_9, alerts, 0); /* .1em */
        ui_text((FB_W - w) / 2, ui_cap_baseline(&FONT_PLEX500_9, 8, 16),
                &FONT_PLEX500_9, alerts, UI_COL_AMBER, 0);
    }
    /* Battery: "--%" + empty shell + nub (mockup geometry). */
    int shell_x = 228 - 4 - 3 - 22;
    int pw = ui_text_w(&FONT_PLEX500_10, "--%", 0);
    ui_text(shell_x - 4 - pw, ui_cap_baseline(&FONT_PLEX500_10, 8, 16),
            &FONT_PLEX500_10, "--%", UI_COL_DIM, 0);
    ui_rrect_outline(shell_x, 11, 22, 10, 2, UI_COL_DIM);
    ui_rect(shell_x + 23, 14, 2, 4, UI_COL_DIM);
    ui_rect(12, 23, FB_W - 24, 1, UI_COL_LINE); /* hairline */
}

/* Topbar (mockup): HOME/STAGE = chip P## + preset name 16px +
 * scene tag or UNSAVED; other screens = title 14 + sub 8 + meta. */
static void render_header(void)
{
    render_statusbar();
    char buf[24];
    if (ui_mode == UI_HOME || ui_mode == UI_STAGE) {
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
            snprintf(buf, sizeof(buf), "SCENE %c",
                     'A' + (ui_stub.scene & 3u));
            int w = ui_text_w(&FONT_PLEX500_9, buf, 0);
            ui_rrect(228 - w - 9, 37, 5, 5, 1, UI_COL_TEAL); /* bottom = text baseline */
            ui_text(228 - w, ui_cap_baseline(&FONT_PLEX500_9, 28, 22),
                    &FONT_PLEX500_9, buf, UI_COL_DIM, 0);
        }
    } else {
        static const char *subs[UI_MODE_COUNT] = {
            "", "PARAMETERS", "", "A440 REFERENCE", "TEMPO",
            "3S LOOP", "SCENES A-D", "GENERAL", ""
        };
        const char *title = ui_mode_label(ui_mode);
        const char *sub = subs[ui_mode];
        if (ui_mode == UI_PARAM) sub = flip_app_param_name(selected_param);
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
 * are the real DSP chain (GATE COMP DRIVE TONE / EQ CAB DLY REV);
 * AMP/MOD of the mockup do not exist in the DSP yet - product
 * decision pending, never faked. Selection = block owning the
 * selected parameter (current semantics; mockup enc=block /
 * push=model lands with the MODEL screen stage). */
static void render_home(void)
{
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[40];
    static const struct { uint8_t bit; const char *label; } fx_ind[] = {
        { FLIP_FX_GATE, "GATE" }, { FLIP_FX_COMP, "COMP" },
        { FLIP_FX_DRIVE, "DRIVE" }, { FLIP_FX_TONE, "TONE" },
        { FLIP_FX_EQ, "EQ" },     { FLIP_FX_CAB, "CAB" },
        { FLIP_FX_DELAY, "DLY" }, { FLIP_FX_REVERB, "REV" },
    };
    static const int8_t param_block[FLIP_PARAM_COUNT] = {
        2, 3, 3, 3, 0, 1, 6, 6, 7, -1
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
    models[2] = preset->fx.drive_model == 2 ? "HI GAIN" :
        drive_model_name(preset->fx.drive_model);
    models[3] = "B\xC2\xB7M\xC2\xB7T"; models[4] = "3-BAND";
    models[5] = "FIR"; models[6] = "DIGITAL"; models[7] = "STEREO";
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
            bool sel = param_block[selected_param] == (int8_t)mod;
            ui_rrect(x, y, 41, 36, 4, UI_COL_PANEL);
            ui_rrect_outline(x, y, 41, 36, 4,
                             sel ? UI_COL_CYAN : UI_COL_LINE);
            if (sel) ui_rrect_outline(x + 1, y + 1, 39, 34, 3,
                                      UI_COL_CYAN);
            ui_rect(x + 1, y + 5, 2, 26, on ? UI_COL_TEAL : UI_COL_EDGE);
            const char *label = fx_ind[mod].label;
            /* One weight down from variant C (Pedro: too thick);
             * gamma levels kept, so stems stay visible at 9/10px.
             * Tracking 0: measured width == drawn width, centered. */
            int lw = ui_text_w(&FONT_ARCH500_10, label, 0);
            ui_text(x + (41 - lw) / 2, y + 16, &FONT_ARCH500_10, label,
                    sel ? UI_COL_CYAN : on ? UI_COL_INK : UI_COL_DIM, 0);
            int mw = ui_text_w(&FONT_ARCH500_9, models[mod], 0);
            ui_text(x + 3 + (38 - mw) / 2, y + 27, &FONT_ARCH500_9, /* clear of teal edge */
                    models[mod],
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
        "DRIVE", "TONE", "TONE", "TONE", "GATE",
        "COMP", "DLY", "DLY", "REV", "MASTER"
    };
    static const char *param_short[FLIP_PARAM_COUNT] = {
        "GAIN", "BASS", "MID", "TREBLE", "THRESH",
        "LEVEL", "TIME", "MIX", "MIX", "LEVEL"
    };
    int value = flip_app_param_value(selected_param);
    int bar_max = (selected_param == FLIP_PARAM_DELAY_MS) ? 900 : 100;
    ui_rect(12, 140, FB_W - 24, 1, UI_COL_LINE);
    ui_rect(12, 165, FB_W - 24, 1, UI_COL_LINE);
    int bx = 12;
    int pbase = ui_cap_baseline(&FONT_ARCH500_9, 141, 24);
    ui_text(bx, pbase, &FONT_ARCH500_9,
            param_block_name[selected_param], UI_COL_CYAN, 0);
    bx += ui_text_w(&FONT_ARCH500_9, param_block_name[selected_param], 0);
    snprintf(buf, sizeof(buf), " \xC2\xB7 %s", param_short[selected_param]);
    ui_text(bx, pbase, &FONT_ARCH500_9, buf, UI_COL_DIM, 0);
    snprintf(buf, sizeof(buf), "%d", value);
    int vw = ui_text_w(&FONT_PLEX500_14, buf, 0);
    ui_text(228 - vw, ui_cap_baseline(&FONT_PLEX500_14, 141, 24),
            &FONT_PLEX500_14, buf, UI_COL_INK, 0);
    /* Grid: label zone 12..84, bar 92..196, value right at 228. */
    ui_bar(92, 151, 104, 4,
           (uint32_t)((value * 100) / bar_max), UI_COL_CYAN);
    render_meters(170);
    /* Info-strip: BPM / scene / EXP / VOL (EXP has no pedal yet). */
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
    ui_text(150 + ew + 4, base, &FONT_PLEX500_10, "\xE2\x80\x94",
            UI_COL_DIM, 0);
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
    render_footer("**L/R** preset \xC2\xB7 **enc** edit",
                  "**push** param");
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
    render_footer("**enc** select", "**push** edit \xC2\xB7 **L+R** save");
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
    render_footer("**enc** edit \xC2\xB7 **L/R** param", "**push** chain");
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
    render_footer("**push** mute","**HOME** menu");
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
    render_footer("**push** tap \xC2\xB7 **enc** BPM","**HOME** menu");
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
    render_footer("**push** rec/play","**L+R** stop");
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
    render_footer("**L/R** scene \xC2\xB7 **enc** morph","**HOME** menu");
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
    render_footer(ui_stub.settings_edit ? "**enc** edit" : "**enc** scroll",
                  "**push** edit \xC2\xB7 **HOME** menu");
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
    render_meters(190);
    render_footer("**L/R** preset \xC2\xB7 **enc** edit","**HOME** menu");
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
