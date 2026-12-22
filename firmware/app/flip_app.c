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

static flip_preset_t presets[FLIP_FACTORY_PRESET_COUNT];
static uint8_t selected_param = FLIP_PARAM_DRIVE;
static uint32_t prev_buttons = 0;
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
    flip_fx_params_t p;
    switch (slot) {
    case 0:

    p = base_params();
    p.drive_model = FLIP_DRIVE_CLEAN; p.drive = 25;
    p.gate = 15; p.comp = 45;
    p.bass = 55; p.mid = 45; p.treble = 60;
    p.delay_mix = 18; p.reverb_mix = 35; p.reverb_decay = 55;
    memcpy(presets[0].name, "CLEAN", sizeof("CLEAN"));
    presets[0].fx = p;

        break;
    case 1:
    p = base_params();
    p.drive_model = FLIP_DRIVE_CRUNCH; p.drive = 55;
    p.gate = 25; p.comp = 20;
    p.bass = 58; p.mid = 62; p.treble = 55;
    p.delay_mix = 12; p.reverb_mix = 22; p.reverb_decay = 45;
    memcpy(presets[1].name, "CRUNCH", sizeof("CRUNCH"));
    presets[1].fx = p;

        break;
    case 2:
    p = base_params();
    p.drive_model = FLIP_DRIVE_HIGH_GAIN; p.drive = 70;
    p.gate = 55; p.comp = 10;
    p.bass = 62; p.mid = 38; p.treble = 60;
    p.eq_low = 55; p.eq_mid = 45; p.eq_high = 55;
    p.delay_mix = 8; p.reverb_mix = 15; p.reverb_decay = 40;
    memcpy(presets[2].name, "HIGH GAIN", sizeof("HIGH GAIN"));
    presets[2].fx = p;

        break;
    case 3:
    p = base_params();
    p.drive_model = FLIP_DRIVE_CRUNCH; p.drive = 80;
    p.gate = 35; p.comp = 35;
    p.bass = 50; p.mid = 70; p.treble = 58;
    p.delay_ms = 460; p.delay_fb = 45; p.delay_mix = 32;
    p.reverb_mix = 40; p.reverb_decay = 65;
    memcpy(presets[3].name, "LEAD", sizeof("LEAD"));
    presets[3].fx = p;
        break;
    default:
        break;
    }
}

static void make_factory_presets(void)
{
    for (uint8_t i = 0; i < FLIP_FACTORY_PRESET_COUNT; i++)
        make_factory_preset(i);
}

uint8_t flip_app_preset_count(void) { return FLIP_FACTORY_PRESET_COUNT; }

const flip_preset_t *flip_app_current_preset(void)
{
    return &presets[flip_preset_slot];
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
        memcpy(presets[slot].name, preset_data.name,
               FLIP_PRESET_NAME_LEN);
        presets[slot].name[FLIP_PRESET_NAME_LEN - 1] = '\0';
        presets[slot].fx = preset_data.fx;
        return true;
    }
    make_factory_preset(slot);
    return false;
}

void flip_app_load_preset(uint8_t slot)
{
    flip_preset_slot = (uint8_t)(slot % FLIP_FACTORY_PRESET_COUNT);
    bool stored = load_slot(flip_preset_slot);
    preset_dirty = false; /* unsaved edits are discarded on load */
    flip_fx_set_params(&flip_fx, &presets[flip_preset_slot].fx);
    flip_master_volume = (uint32_t)presets[flip_preset_slot].fx.master * 10u;
    flip_log("flip_app: preset %u %s (%s)\n", flip_preset_slot + 1,
             presets[flip_preset_slot].name,
             stored ? "bank" : "factory");
}

int flip_app_save_preset(void)
{
    if (!bank_open) return -1;
    /* The app edits name+fx only; side B/scenes are not app state
     * yet, so a save stores fx as B and disabled scenes. */
    memset(&preset_data, 0, sizeof(preset_data));
    memcpy(preset_data.name, presets[flip_preset_slot].name,
           FLIP_PRESET_NAME_LEN);
    preset_data.fx = presets[flip_preset_slot].fx;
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
    make_factory_presets();
    /* Blank region formats; corrupt region (both headers invalid,
     * non-blank) stays closed: factory presets, saves fail, and
     * nothing is erased without an explicit factory reset. */
    bank_open = flip_bank_init_hal(&bank, FLIP_BANK_REGION_BASE,
                                   FLIP_BANK_HALF_SECTORS) == 0;
    if (!bank_open)
        flip_log("flip_app: preset bank unavailable, factory only\n");
    flip_fx_init(&flip_fx, &presets[0].fx);
    flip_preset_slot = 0;
    selected_param = FLIP_PARAM_DRIVE;
    prev_buttons = 0;
    save_chord_latched = false;
    flip_app_load_preset(0);
    flip_log("flip_app: initialized, %u presets, bank %s\n",
             FLIP_FACTORY_PRESET_COUNT, bank_open ? "open" : "closed");
}

/* ------------------------------------------------------------------ */
/* Audio                                                              */
/* ------------------------------------------------------------------ */

void flip_app_process_block(const int16_t *in_l, const int16_t *in_r,
                            int16_t *out_l, int16_t *out_r,
                            uint32_t nframes)
{
    flip_fx_process(&flip_fx, in_l, in_r, out_l, out_r, nframes);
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
    flip_fx_params_t *p = &presets[flip_preset_slot].fx;
    if (param == FLIP_PARAM_DELAY_MS) return p->delay_ms;
    uint8_t *v = param_ptr(p, param);
    return v ? *v : 0;
}

void flip_app_edit_param(int32_t delta)
{
    /* Clamp delta first: extreme encoder values must not overflow int. */
    if (delta > 1000) delta = 1000;
    if (delta < -1000) delta = -1000;
    flip_fx_params_t *p = &presets[flip_preset_slot].fx;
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
    presets[flip_preset_slot].fx.delay_ms = ms;
    preset_dirty = true;
}

/* ------------------------------------------------------------------ */
/* Input                                                              */
/* ------------------------------------------------------------------ */

void flip_app_handle_input(uint32_t buttons, int32_t encoder_delta)
{
    uint32_t pressed = buttons & ~prev_buttons;   /* rising edges */
    prev_buttons = buttons;

    if (pressed & FLIP_BTN_HOME) {
        flip_app_load_preset((uint8_t)(flip_preset_slot +
                                       FLIP_FACTORY_PRESET_COUNT - 1));
    }
    if (pressed & FLIP_BTN_PARA) {
        flip_app_load_preset((uint8_t)(flip_preset_slot + 1));
    }
    /* LEFT+RIGHT chord saves (existing buttons only). Latched so
     * holding the chord saves once; while both are held, parameter
     * selection is suppressed. Pressing the second button after the
     * first already moved the selection is harmless: no preset
     * change, no edit loss (unlike a HOME+PARA chord would cause). */
    bool save_chord = (buttons & (FLIP_BTN_LEFT | FLIP_BTN_RIGHT)) ==
                      (FLIP_BTN_LEFT | FLIP_BTN_RIGHT);
    if (save_chord) {
        if (!save_chord_latched) {
            save_chord_latched = true;
            (void)flip_app_save_preset();
        }
    } else {
        save_chord_latched = false;
        if (pressed & FLIP_BTN_LEFT) {
            selected_param = (uint8_t)(
                (selected_param + FLIP_PARAM_COUNT - 1) %
                FLIP_PARAM_COUNT);
        }
        if (pressed & FLIP_BTN_RIGHT) {
            selected_param = (uint8_t)((selected_param + 1) %
                                       FLIP_PARAM_COUNT);
        }
    }
    if (pressed & FLIP_BTN_MINUS) {
        uint8_t saved = selected_param;
        selected_param = FLIP_PARAM_MASTER;
        flip_app_edit_param(-5);
        selected_param = saved;
    }
    if (pressed & FLIP_BTN_PLUS) {
        uint8_t saved = selected_param;
        selected_param = FLIP_PARAM_MASTER;
        flip_app_edit_param(+5);
        selected_param = saved;
    }
    if (encoder_delta != 0) {
        flip_app_edit_param(encoder_delta);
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
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* 0x20 */
    {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04}, /* ! */
    {0x0a, 0x0a, 0x0a, 0x00, 0x00, 0x00, 0x00}, /* " */
    {0x0a, 0x0a, 0x1f, 0x0a, 0x1f, 0x0a, 0x0a}, /* # */
    {0x04, 0x0f, 0x14, 0x0e, 0x05, 0x1e, 0x04}, /* $ */
    {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}, /* % */
    {0x08, 0x14, 0x14, 0x08, 0x15, 0x12, 0x0d}, /* & */
    {0x06, 0x06, 0x04, 0x08, 0x00, 0x00, 0x00}, /* ' */
    {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}, /* ( */
    {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08}, /* ) */
    {0x04, 0x15, 0x0e, 0x1f, 0x0e, 0x15, 0x04}, /* * */
    {0x00, 0x04, 0x04, 0x1f, 0x04, 0x04, 0x00}, /* + */
    {0x00, 0x00, 0x00, 0x00, 0x06, 0x06, 0x04}, /* , */
    {0x00, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00}, /* - */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x06}, /* . */
    {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00}, /* / */
    {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e}, /* 0 */
    {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e}, /* 1 */
    {0x0e, 0x11, 0x01, 0x0e, 0x10, 0x10, 0x1f}, /* 2 */
    {0x1f, 0x01, 0x02, 0x06, 0x01, 0x11, 0x0e}, /* 3 */
    {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02}, /* 4 */
    {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e}, /* 5 */
    {0x07, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e}, /* 6 */
    {0x1f, 0x01, 0x01, 0x02, 0x04, 0x08, 0x10}, /* 7 */
    {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e}, /* 8 */
    {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x1c}, /* 9 */
    {0x00, 0x00, 0x04, 0x00, 0x04, 0x00, 0x00}, /* : */
    {0x00, 0x00, 0x04, 0x00, 0x04, 0x04, 0x08}, /* ; */
    {0x01, 0x02, 0x04, 0x08, 0x04, 0x02, 0x01}, /* < */
    {0x00, 0x00, 0x1f, 0x00, 0x1f, 0x00, 0x00}, /* = */
    {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08}, /* > */
    {0x0e, 0x11, 0x01, 0x06, 0x04, 0x00, 0x04}, /* ? */
    {0x0e, 0x11, 0x15, 0x17, 0x16, 0x10, 0x0f}, /* @ */
    {0x04, 0x0a, 0x11, 0x11, 0x1f, 0x11, 0x11}, /* A */
    {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}, /* B */
    {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e}, /* C */
    {0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e}, /* D */
    {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f}, /* E */
    {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10}, /* F */
    {0x0f, 0x11, 0x10, 0x10, 0x13, 0x11, 0x0f}, /* G */
    {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}, /* H */
    {0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e}, /* I */
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0c}, /* J */
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, /* K */
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f}, /* L */
    {0x11, 0x1b, 0x15, 0x15, 0x15, 0x11, 0x11}, /* M */
    {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}, /* N */
    {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}, /* O */
    {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10}, /* P */
    {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d}, /* Q */
    {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11}, /* R */
    {0x0e, 0x11, 0x10, 0x0e, 0x01, 0x11, 0x0e}, /* S */
    {0x1f, 0x15, 0x04, 0x04, 0x04, 0x04, 0x04}, /* T */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}, /* U */
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04}, /* V */
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0a}, /* W */
    {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11}, /* X */
    {0x11, 0x11, 0x0a, 0x04, 0x04, 0x04, 0x04}, /* Y */
    {0x1f, 0x01, 0x02, 0x0e, 0x08, 0x10, 0x1f}, /* Z */
    {0x0f, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0f}, /* [ */
    {0x00, 0x10, 0x08, 0x04, 0x02, 0x01, 0x00}, /* \ */
    {0x0f, 0x01, 0x01, 0x01, 0x01, 0x01, 0x0f}, /* ] */
    {0x04, 0x0a, 0x11, 0x00, 0x00, 0x00, 0x00}, /* ^ */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1f}, /* _ */
    {0x0c, 0x0c, 0x04, 0x02, 0x00, 0x00, 0x00}, /* ` */
    {0x00, 0x00, 0x0c, 0x02, 0x0e, 0x12, 0x0f}, /* a */
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x19, 0x16}, /* b */
    {0x00, 0x00, 0x0e, 0x11, 0x10, 0x11, 0x0e}, /* c */
    {0x01, 0x01, 0x0d, 0x13, 0x11, 0x13, 0x0d}, /* d */
    {0x00, 0x00, 0x0e, 0x11, 0x1f, 0x10, 0x0e}, /* e */
    {0x02, 0x05, 0x04, 0x0e, 0x04, 0x04, 0x04}, /* f */
    {0x00, 0x00, 0x0e, 0x13, 0x13, 0x0d, 0x01}, /* g */
    {0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11}, /* h */
    {0x04, 0x00, 0x0c, 0x04, 0x04, 0x04, 0x0e}, /* i */
    {0x02, 0x00, 0x02, 0x02, 0x02, 0x12, 0x0c}, /* j */
    {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12}, /* k */
    {0x0c, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e}, /* l */
    {0x00, 0x00, 0x1a, 0x15, 0x15, 0x15, 0x15}, /* m */
    {0x00, 0x00, 0x16, 0x19, 0x11, 0x11, 0x11}, /* n */
    {0x00, 0x00, 0x0e, 0x11, 0x11, 0x11, 0x0e}, /* o */
    {0x00, 0x00, 0x16, 0x19, 0x19, 0x16, 0x10}, /* p */
    {0x00, 0x00, 0x0d, 0x13, 0x13, 0x0d, 0x01}, /* q */
    {0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10}, /* r */
    {0x00, 0x00, 0x0f, 0x10, 0x0e, 0x01, 0x1e}, /* s */
    {0x04, 0x04, 0x1f, 0x04, 0x04, 0x05, 0x02}, /* t */
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0d}, /* u */
    {0x00, 0x00, 0x11, 0x11, 0x11, 0x0a, 0x04}, /* v */
    {0x00, 0x00, 0x11, 0x11, 0x15, 0x15, 0x0a}, /* w */
    {0x00, 0x00, 0x11, 0x0a, 0x04, 0x0a, 0x11}, /* x */
    {0x00, 0x00, 0x11, 0x11, 0x0f, 0x01, 0x11}, /* y */
    {0x00, 0x00, 0x1f, 0x02, 0x04, 0x08, 0x1f}, /* z */
    {0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02}, /* { */
    {0x04, 0x04, 0x04, 0x00, 0x04, 0x04, 0x04}, /* | */
    {0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08}, /* } */
    {0x08, 0x15, 0x02, 0x00, 0x00, 0x00, 0x00}, /* ~ */
    {0x04, 0x0e, 0x1b, 0x11, 0x11, 0x1f, 0x00}, /* 0x7f */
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

void flip_app_render_ui(void)
{
    const flip_color_t bg     = 0x0841;  /* dark blue-grey */
    const flip_color_t panel  = 0x2945;  /* slate */
    const flip_color_t fg     = 0xFFFF;  /* white */
    const flip_color_t cyan   = 0x07FF;  /* FLIP side */
    const flip_color_t orange = 0xFC60;  /* SIDE side */
    const flip_color_t dim    = 0x4208;
    const flip_preset_t *preset = flip_app_current_preset();
    char buf[40];

    fb_clear(bg);
    fb_rect(0, 0, FB_W, 40, panel);
    fb_puts(8, 6, "FLIP", cyan, panel, 2);
    fb_puts(8 + 4 * 12, 6, "SIDE", orange, panel, 2);
    snprintf(buf, sizeof(buf), "%02u/%02u", flip_preset_slot + 1,
             FLIP_FACTORY_PRESET_COUNT);
    fb_puts(FB_W - 8 - 5 * 12, 6, buf, fg, panel, 2);
    fb_puts(8, 26, "POCKET AMP", fg, panel, 1);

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

    /* Selected parameter + value bar. */
    int value = flip_app_param_value(selected_param);
    int bar_max = (selected_param == FLIP_PARAM_DELAY_MS) ? 900 : 100;
    snprintf(buf, sizeof(buf), "%s %d", flip_app_param_name(selected_param),
             value);
    fb_puts(8, 132, buf, orange, bg, 2);
    uint16_t bar_w = (uint16_t)((value * 224) / bar_max);
    if (bar_w > 224) bar_w = 224;
    fb_rect(8, 152, bar_w, 12, orange);
    fb_rect((uint16_t)(8 + bar_w), 152, (uint16_t)(224 - bar_w), 12, dim);

    /* Real input/output peak meters (decayed here, set by DSP). */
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
    flip_fx.peak_in = (flip_fx.peak_in * 7) / 8;
    flip_fx.peak_out = (flip_fx.peak_out * 7) / 8;

    fb_puts(8, FB_H - 18, "H/P PRESET  L+R SAVE  ENC EDIT", fg, bg, 1);

    flip_lcd_draw_rect(0, 0, FB_W, FB_H, fb);
}

int flip_app_main_iter(void)
{
    uint32_t buttons = flip_hal_read_buttons();
    int32_t enc = flip_hal_read_encoder_delta();
    flip_app_handle_input(buttons, enc);
    flip_app_render_ui();
    flip_hal_wdt_feed();
    return 0;
}
