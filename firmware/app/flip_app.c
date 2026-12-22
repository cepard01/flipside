/*
 * flip_app.c — Application: presets, parameter editing, UI, audio
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_app.h"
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
/* UI state: boot PLAY; mode meaningful in CHAIN (PLAY quick-edit
 * reports SELECT). Reset by flip_app_init. */
static flip_screen_t ui_screen = FLIP_SCREEN_PLAY;
static flip_edit_mode_t ui_mode = FLIP_MODE_SELECT;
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
    flip_preset_slot = 0;
    selected_param = FLIP_PARAM_DRIVE;
    prev_buttons = 0;
    save_chord_latched = false;
    ui_screen = FLIP_SCREEN_PLAY;
    ui_mode = FLIP_MODE_SELECT;
    pot_seen = false;
    pot_gain = 1000;
    pot_last = 1000;
    overlay_visible = false;
    overlay_pct = 0;
    overlay_deadline_ms = 0;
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
flip_screen_t flip_app_screen(void) { return ui_screen; }
flip_edit_mode_t flip_app_edit_mode(void) { return ui_mode; }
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

void flip_app_handle_input(uint32_t buttons, int32_t encoder_delta)
{
    uint32_t pressed = buttons & ~prev_buttons;   /* rising edges */
    prev_buttons = buttons;

    /* Save chord, CHAIN only: LEFT+RIGHT held saves once (latched
     * until both are released) and suppresses selection/nav while
     * held. The latch is evaluated on the screen the frame started
     * in: a chord already held in PLAY (where it is just the two
     * navigation edges) sets the latch, so entering CHAIN with the
     * chord still held cannot save by accident; release and press
     * again inside CHAIN. */
    bool chord = (buttons & (FLIP_BTN_LEFT | FLIP_BTN_RIGHT)) ==
                 (FLIP_BTN_LEFT | FLIP_BTN_RIGHT);
    bool chord_suppress = false;
    if (!chord) {
        save_chord_latched = false;
    } else if (ui_screen == FLIP_SCREEN_CHAIN) {
        chord_suppress = true;
        if (!save_chord_latched) {
            save_chord_latched = true;
            (void)flip_app_save_preset();
        }
    } else {
        save_chord_latched = true; /* held in PLAY: arm nothing */
    }

    /* Screen/mode transitions first, so the encoder (and the
     * buttons below) act in the resulting screen/mode. */
    if (pressed & FLIP_BTN_HOME) {
        if (ui_screen == FLIP_SCREEN_PLAY) {
            ui_screen = FLIP_SCREEN_CHAIN;
            ui_mode = FLIP_MODE_SELECT;
        } else {
            ui_screen = FLIP_SCREEN_PLAY;
            ui_mode = FLIP_MODE_SELECT;
        }
    }
    if (pressed & FLIP_BTN_PUSH) {
        if (ui_screen == FLIP_SCREEN_PLAY) {
            ui_screen = FLIP_SCREEN_CHAIN;
            ui_mode = FLIP_MODE_EDIT;
        } else {
            ui_mode = ui_mode == FLIP_MODE_SELECT ? FLIP_MODE_EDIT
                                                  : FLIP_MODE_SELECT;
        }
    }

    /* LEFT/RIGHT/PARA in the resulting screen. Preset navigation
     * exists only in PLAY (screen stays PLAY, unsaved edits are
     * discarded by the load); in CHAIN LEFT/RIGHT move selection
     * (mode unchanged) and PARA is ignored. While the save chord
     * is held in CHAIN, selection is suppressed. */
    if (ui_screen == FLIP_SCREEN_PLAY) {
        /* chord_suppress also blocks nav here: CHAIN chord + HOME
         * in one frame saves and leaves, it must not then navigate
         * on the chord's own edges. */
        if (!chord_suppress && (pressed & FLIP_BTN_LEFT)) {
            flip_app_load_preset((uint8_t)(flip_preset_slot +
                                           FLIP_USER_PRESET_COUNT - 1));
        }
        if (!chord_suppress && (pressed & FLIP_BTN_RIGHT)) {
            flip_app_load_preset((uint8_t)(flip_preset_slot + 1));
        }
        if (pressed & FLIP_BTN_PARA) {
            flip_app_load_preset((uint8_t)(flip_preset_slot + 1));
        }
    } else if (!chord_suppress) {
        if (pressed & FLIP_BTN_LEFT) move_selection(-1);
        if (pressed & FLIP_BTN_RIGHT) move_selection(+1);
    }

    /* VOL-/+ step the preset master by 5 on both screens, without
     * moving the selection. */
    if (pressed & FLIP_BTN_MINUS) {
        uint8_t saved = selected_param;
        selected_param = FLIP_PARAM_MASTER;
        flip_app_edit_param(-5);
        selected_param = saved;
        overlay_show(flip_master_volume / 10u);
    }
    if (pressed & FLIP_BTN_PLUS) {
        uint8_t saved = selected_param;
        selected_param = FLIP_PARAM_MASTER;
        flip_app_edit_param(+5);
        selected_param = saved;
        overlay_show(flip_master_volume / 10u);
    }

    /* Encoder last, in the resulting screen/mode: PLAY quick-edit
     * and CHAIN EDIT edit the parameter; CHAIN SELECT moves the
     * selection (suppressed while the save chord is held). */
    if (encoder_delta != 0) {
        if (ui_screen == FLIP_SCREEN_CHAIN &&
            ui_mode == FLIP_MODE_SELECT) {
            if (!chord_suppress) move_selection(encoder_delta);
        } else {
            flip_app_edit_param(encoder_delta);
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

static const uint8_t font5x7[96][7] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* 0x20 space */
    {0x00,0x00,0x2f,0x00,0x00,0x00,0x00}, /* ! */
    {0x00,0x07,0x00,0x07,0x00,0x00,0x00}, /* " */
    {0x00,0x14,0x7f,0x14,0x7f,0x14,0x00}, /* # */
    {0x00,0x24,0x2a,0x7f,0x2a,0x12,0x00}, /* $ */
    {0x00,0x62,0x64,0x08,0x13,0x23,0x00}, /* % */
    {0x00,0x36,0x49,0x55,0x22,0x50,0x00}, /* & */
    {0x00,0x00,0x05,0x03,0x00,0x00,0x00}, /* ' */
    {0x00,0x00,0x1c,0x22,0x41,0x00,0x00}, /* ( */
    {0x00,0x00,0x41,0x22,0x1c,0x00,0x00}, /* ) */
    {0x00,0x14,0x08,0x7e,0x08,0x14,0x00}, /* * */
    {0x00,0x08,0x08,0x3e,0x08,0x08,0x00}, /* + */
    {0x00,0x00,0x00,0x50,0x30,0x00,0x00}, /* , */
    {0x00,0x08,0x08,0x08,0x08,0x08,0x00}, /* - */
    {0x00,0x00,0x00,0x60,0x60,0x00,0x00}, /* . */
    {0x00,0x20,0x40,0x40,0x20,0x10,0x00}, /* / */
    {0x00,0x3c,0x42,0x42,0x42,0x3c,0x00}, /* 0 */
    {0x00,0x22,0x42,0x40,0x40,0x40,0x00}, /* 1 */
    {0x00,0x42,0x62,0x52,0x4a,0x46,0x00}, /* 2 */
    {0x00,0x24,0x4a,0x4a,0x4a,0x3c,0x00}, /* 3 */
    {0x00,0x08,0x18,0x28,0x48,0x7e,0x00}, /* 4 */
    {0x00,0x7e,0x40,0x40,0x40,0x7e,0x00}, /* 5 */
    {0x00,0x3c,0x40,0x40,0x40,0x3c,0x00}, /* 6 */
    {0x00,0x02,0x02,0x02,0x02,0x02,0x00}, /* 7 */
    {0x00,0x3c,0x42,0x42,0x42,0x3c,0x00}, /* 8 */
    {0x00,0x3e,0x42,0x42,0x42,0x3e,0x00}, /* 9 */
    {0x00,0x00,0x00,0x50,0x30,0x00,0x00}, /* : */
    {0x00,0x00,0x00,0x50,0x30,0x00,0x00}, /* ; */
    {0x00,0x08,0x14,0x22,0x41,0x00,0x00}, /* < */
    {0x00,0x14,0x14,0x14,0x14,0x14,0x00}, /* = */
    {0x00,0x00,0x41,0x22,0x14,0x08,0x00}, /* > */
    {0x00,0x04,0x02,0x41,0x22,0x3c,0x00}, /* ? */
    {0x00,0x3c,0x42,0x5a,0x5a,0x42,0x3c}, /* A */
    {0x00,0x7c,0x42,0x42,0x42,0x3c,0x00}, /* B */
    {0x00,0x3c,0x40,0x40,0x40,0x3c,0x00}, /* C */
    {0x00,0x7c,0x42,0x42,0x42,0x3c,0x00}, /* D */
    {0x00,0x7c,0x40,0x40,0x40,0x7c,0x00}, /* E */
    {0x00,0x7c,0x40,0x40,0x40,0x40,0x00}, /* F */
    {0x00,0x3c,0x40,0x40,0x40,0x3c,0x00}, /* G */
    {0x00,0x42,0x42,0x42,0x42,0x42,0x00}, /* H */
    {0x00,0x40,0x40,0x40,0x40,0x40,0x00}, /* I */
    {0x00,0x02,0x02,0x02,0x02,0x02,0x00}, /* J */
    {0x00,0x42,0x42,0x44,0x48,0x40,0x00}, /* K */
    {0x00,0x40,0x40,0x40,0x40,0x7c,0x00}, /* L */
    {0x00,0x42,0x42,0x42,0x42,0x42,0x00}, /* M */
    {0x00,0x42,0x42,0x42,0x42,0x42,0x00}, /* N */
    {0x00,0x3c,0x42,0x42,0x42,0x3c,0x00}, /* O */
    {0x00,0x7c,0x42,0x42,0x42,0x3c,0x00}, /* P */
    {0x00,0x42,0x42,0x42,0x42,0x3c,0x00}, /* Q */
    {0x00,0x7c,0x42,0x42,0x42,0x3c,0x00}, /* R */
    {0x00,0x3c,0x42,0x42,0x42,0x3c,0x00}, /* S */
    {0x00,0x40,0x40,0x40,0x40,0x40,0x00}, /* T */
    {0x00,0x42,0x42,0x42,0x42,0x42,0x00}, /* U */
    {0x00,0x42,0x42,0x42,0x42,0x42,0x00}, /* V */
    {0x00,0x42,0x42,0x42,0x42,0x42,0x00}, /* W */
    {0x00,0x42,0x42,0x42,0x42,0x42,0x00}, /* X */
    {0x00,0x42,0x42,0x42,0x42,0x42,0x00}, /* Y */
    {0x00,0x40,0x40,0x40,0x40,0x40,0x00}, /* Z */
    {0x00,0x3c,0x42,0x42,0x42,0x3c,0x00}, /* [ */
    {0x00,0x40,0x40,0x40,0x40,0x40,0x00}, /* \ */
    {0x00,0x3c,0x42,0x42,0x42,0x3c,0x00}, /* ] */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ^ */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* _ */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ` */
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

/* Shared header: brand + preset slot. Callers draw the second
 * header line (screen/preset/mode) and the body. */
static void render_header(flip_color_t panel, flip_color_t fg,
                          flip_color_t cyan, flip_color_t orange)
{
    char buf[40];
    fb_rect(0, 0, FB_W, 40, panel);
    fb_puts(8, 6, "FLIP", cyan, panel, 2);
    fb_puts(8 + 4 * 12, 6, "SIDE", orange, panel, 2);
    snprintf(buf, sizeof(buf), "P%02u/%02u", flip_preset_slot + 1,
             FLIP_USER_PRESET_COUNT);
    fb_puts(FB_W - 8 - 6 * 12, 6, buf, fg, panel, 2);
}

static void render_play(flip_color_t bg, flip_color_t panel,
                        flip_color_t fg, flip_color_t cyan,
                        flip_color_t orange, flip_color_t dim)
{
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[40];

    fb_puts(8, 26, "PLAY", fg, panel, 1);

    /* Preset name, large. */
    fb_puts(8, 52, preset->name, fg, bg, 3);
    if (preset_dirty) /* unsaved edits: "*" after the name */
        fb_puts((uint16_t)(8 + strlen(preset->name) * 18), 52, "*",
                orange, bg, 3);

    /* Effect on/off indicators. */
    static const struct { uint8_t bit; const char *label; } fx_ind[] = {
        { FLIP_FX_GATE, "GATE" }, { FLIP_FX_COMP, "COMP" },
        { FLIP_FX_DRIVE, "DRV" }, { FLIP_FX_TONE, "TONE" },
        { FLIP_FX_EQ, "EQ" },     { FLIP_FX_CAB, "CAB" },
        { FLIP_FX_DELAY, "DLY" }, { FLIP_FX_REVERB, "REV" },
    };
    for (uint32_t i = 0; i < sizeof(fx_ind) / sizeof(fx_ind[0]); i++) {
        uint16_t x = (uint16_t)(8 + (i % 4) * 58);
        uint16_t y = (uint16_t)(84 + (i / 4) * 20);
        bool on = (preset->fx.enabled & fx_ind[i].bit) != 0;
        fb_rect(x, y, 52, 15, on ? cyan : dim);
        fb_puts((uint16_t)(x + 4), (uint16_t)(y + 4), fx_ind[i].label,
                on ? bg : fg, on ? cyan : dim, 1);
    }

    /* Selected parameter + value bar (quick edit target). */
    int value = flip_app_param_value(selected_param);
    int bar_max = (selected_param == FLIP_PARAM_DELAY_MS) ? 900 : 100;
    snprintf(buf, sizeof(buf), "%s %d", flip_app_param_name(selected_param),
             value);
    fb_puts(8, 132, buf, orange, bg, 2);
    uint16_t bar_w = (uint16_t)((value * 224) / bar_max);
    if (bar_w > 224) bar_w = 224;
    fb_rect(8, 152, bar_w, 12, orange);
    fb_rect((uint16_t)(8 + bar_w), 152, (uint16_t)(224 - bar_w), 12, dim);

    /* Real input/output peak meters (decayed in render_ui). */
    uint16_t in_w = (uint16_t)((flip_fx.peak_in * 180) >> 21);
    uint16_t out_w = (uint16_t)((flip_fx.peak_out * 180) >> 21);
    if (in_w > 180) in_w = 180;
    if (out_w > 180) out_w = 180;
    fb_puts(8, 176, "IN", fg, bg, 1);
    fb_rect(32, 174, in_w, 9, cyan);
    fb_rect((uint16_t)(32 + in_w), 174, (uint16_t)(180 - in_w), 9, dim);
    fb_puts(8, 190, "OUT", fg, bg, 1);
    fb_rect(32, 188, out_w, 9, orange);
    fb_rect((uint16_t)(32 + out_w), 188, (uint16_t)(180 - out_w), 9, dim);

    fb_puts(8, FB_H - 18, "L/R PRESET HOME CHAIN ENC EDIT", fg, bg, 1);
}

/* Chain list: the 10 editable parameters in signal order, name +
 * value per row, selected row highlighted (cyan in SELECT, orange
 * in EDIT), preset name/slot + dirty + mode in the header. */
static void render_chain(flip_color_t bg, flip_color_t panel,
                         flip_color_t fg, flip_color_t cyan,
                         flip_color_t orange, flip_color_t dim)
{
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[40];
    (void)dim;

    fb_puts(8, 26, preset->name, fg, panel, 1);
    if (preset_dirty)
        fb_puts((uint16_t)(8 + strlen(preset->name) * 6), 26, "*",
                orange, panel, 1);
    const char *mode = ui_mode == FLIP_MODE_EDIT ? "EDIT" : "SELECT";
    fb_puts((uint16_t)(FB_W - 8 - strlen(mode) * 6), 26, mode,
            ui_mode == FLIP_MODE_EDIT ? orange : cyan, panel, 1);

    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++) {
        uint16_t y = (uint16_t)(46 + i * 16);
        bool sel = i == selected_param;
        flip_color_t row_bg = sel ? (ui_mode == FLIP_MODE_EDIT
                                         ? orange : cyan)
                                  : bg;
        if (sel) fb_rect(4, y, FB_W - 8, 15, row_bg);
        snprintf(buf, sizeof(buf), "%s %d", flip_app_param_name(i),
                 flip_app_param_value(i));
        fb_puts(12, (uint16_t)(y + 1), buf, sel ? bg : fg, row_bg, 2);
    }

    fb_puts(8, FB_H - 18,
            ui_mode == FLIP_MODE_EDIT ? "PUSH SELECT HOME PLAY L+R SAVE"
                                      : "PUSH EDIT HOME PLAY L+R SAVE",
            fg, bg, 1);
}

void flip_app_render_ui(void)
{
    const flip_color_t bg     = 0x0841;  /* dark blue-grey */
    const flip_color_t panel  = 0x2945;  /* slate */
    const flip_color_t fg     = 0xFFFF;  /* white */
    const flip_color_t cyan   = 0x07FF;  /* FLIP side */
    const flip_color_t orange = 0xFC60;  /* SIDE side */
    const flip_color_t dim    = 0x4208;

    fb_clear(bg);
    render_header(panel, fg, cyan, orange);
    if (ui_screen == FLIP_SCREEN_CHAIN)
        render_chain(bg, panel, fg, cyan, orange, dim);
    else
        render_play(bg, panel, fg, cyan, orange, dim);
    /* VOL overlay over either screen (pot move or VOL-/+). */
    if (overlay_visible) {
        char buf[40];
        fb_rect(32, 92, 176, 56, panel);
        fb_rect(32, 92, 176, 2, orange);
        fb_rect(32, 146, 176, 2, orange);
        fb_rect(32, 92, 2, 56, orange);
        fb_rect(206, 92, 2, 56, orange);
        snprintf(buf, sizeof(buf), "%s %d", "VOL", (int)overlay_pct);
        fb_puts(48, 102, buf, fg, panel, 2);
        uint16_t bar_w = (uint16_t)((overlay_pct * 144u) / 100u);
        fb_rect(48, 128, bar_w, 10, cyan);
        fb_rect((uint16_t)(48 + bar_w), 128, (uint16_t)(144 - bar_w),
                10, dim);
    }
    /* Existing meter decay, once per render on either screen.
     * Rendering owns no other state (overlay expiry lives in
     * flip_app_main_iter). */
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
