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
flip_fx_chain_t flip_fx;
flip_morph_t flip_morph;

static flip_preset_t presets[FLIP_FACTORY_PRESET_COUNT];
static uint8_t selected_param = FLIP_PARAM_DRIVE;
static uint32_t prev_buttons = 0;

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

static void make_factory_presets(void)
{
    flip_fx_params_t p;

    p = base_params();
    p.drive_model = FLIP_DRIVE_CLEAN; p.drive = 25;
    p.gate = 15; p.comp = 45;
    p.bass = 55; p.mid = 45; p.treble = 60;
    p.delay_mix = 18; p.reverb_mix = 35; p.reverb_decay = 55;
    strcpy(presets[0].name, "CLEAN");
    presets[0].fx = p;

    p = base_params();
    p.drive_model = FLIP_DRIVE_CRUNCH; p.drive = 55;
    p.gate = 25; p.comp = 20;
    p.bass = 58; p.mid = 62; p.treble = 55;
    p.delay_mix = 12; p.reverb_mix = 22; p.reverb_decay = 45;
    strcpy(presets[1].name, "CRUNCH");
    presets[1].fx = p;

    p = base_params();
    p.drive_model = FLIP_DRIVE_HIGH_GAIN; p.drive = 70;
    p.gate = 55; p.comp = 10;
    p.bass = 62; p.mid = 38; p.treble = 60;
    p.eq_low = 55; p.eq_mid = 45; p.eq_high = 55;
    p.delay_mix = 8; p.reverb_mix = 15; p.reverb_decay = 40;
    strcpy(presets[2].name, "HIGH GAIN");
    presets[2].fx = p;

    p = base_params();
    p.drive_model = FLIP_DRIVE_CRUNCH; p.drive = 80;
    p.gate = 35; p.comp = 35;
    p.bass = 50; p.mid = 70; p.treble = 58;
    p.delay_ms = 460; p.delay_fb = 45; p.delay_mix = 32;
    p.reverb_mix = 40; p.reverb_decay = 65;
    strcpy(presets[3].name, "LEAD");
    presets[3].fx = p;

    /* Morph side B for each preset: the "other side" of the tone. */
    p = presets[0].fx; /* CLEAN -> warm crunch, dry */
    p.drive_model = FLIP_DRIVE_CRUNCH; p.drive = 60; p.comp = 15;
    p.bass = 60; p.mid = 65; p.treble = 48;
    p.delay_mix = 4; p.reverb_mix = 10; p.master = 84;
    presets[0].fx_b = p;
    p = presets[1].fx; /* CRUNCH -> glassy clean with ambience */
    p.drive_model = FLIP_DRIVE_CLEAN; p.drive = 18; p.comp = 55;
    p.bass = 52; p.mid = 42; p.treble = 66;
    p.delay_mix = 26; p.reverb_mix = 42; p.master = 76;
    presets[1].fx_b = p;
    p = presets[2].fx; /* HIGH GAIN -> scooped rhythm wall */
    p.drive = 88; p.gate = 70; p.bass = 70; p.mid = 28; p.treble = 66;
    p.delay_mix = 0; p.reverb_mix = 6; p.master = 82;
    presets[2].fx_b = p;
    p = presets[3].fx; /* LEAD -> ambient clean swell */
    p.drive_model = FLIP_DRIVE_CLEAN; p.drive = 22; p.comp = 60;
    p.mid = 48; p.treble = 62; p.delay_ms = 620; p.delay_mix = 45;
    p.reverb_mix = 60; p.reverb_decay = 80; p.master = 72;
    presets[3].fx_b = p;
}

uint8_t flip_app_preset_count(void) { return FLIP_FACTORY_PRESET_COUNT; }

const flip_preset_t *flip_app_current_preset(void)
{
    return &presets[flip_preset_slot];
}

void flip_app_load_preset(uint8_t slot)
{
    flip_preset_slot = (uint8_t)(slot % FLIP_FACTORY_PRESET_COUNT);
    flip_morph_set_sides(&flip_morph, &presets[flip_preset_slot].fx,
                         &presets[flip_preset_slot].fx_b);
    flip_fx_params_t eff;
    flip_morph_current_params(&flip_morph, &eff);
    flip_fx_set_params(&flip_fx, &eff);
    flip_master_volume = (uint32_t)presets[flip_preset_slot].fx.master * 10u;
    flip_log("flip_app: preset %u %s\n", flip_preset_slot + 1,
             presets[flip_preset_slot].name);
}

void flip_app_init(void)
{
    make_factory_presets();
    flip_morph_init(&flip_morph, &presets[0].fx, &presets[0].fx_b);
    flip_fx_init(&flip_fx, &presets[0].fx);
    flip_preset_slot = 0;
    selected_param = FLIP_PARAM_DRIVE;
    prev_buttons = 0;
    flip_master_volume = (uint32_t)presets[0].fx.master * 10u;
    flip_log("flip_app: initialized, %u presets, current %s\n",
             FLIP_FACTORY_PRESET_COUNT, presets[0].name);
}

/* ------------------------------------------------------------------ */
/* Audio                                                              */
/* ------------------------------------------------------------------ */

void flip_app_process_block(const int16_t *in_l, const int16_t *in_r,
                            int16_t *out_l, int16_t *out_r,
                            uint32_t nframes)
{
    if (flip_morph_advance(&flip_morph, nframes)) {
        flip_fx_params_t eff;
        flip_morph_current_params(&flip_morph, &eff);
        flip_fx_set_params(&flip_fx, &eff);
        flip_master_volume = (uint32_t)eff.master * 10u;
    }
    flip_fx_process(&flip_fx, in_l, in_r, out_l, out_r, nframes);
}

void flip_app_morph_knob(uint32_t permille) { flip_morph_set_knob(&flip_morph, permille); }
void flip_app_morph_hold(bool held) { flip_morph_hold(&flip_morph, held); }
void flip_app_morph_auto(bool enabled, uint16_t bpm) { flip_morph_set_auto(&flip_morph, enabled, bpm); }
bool flip_app_morph_midi_cc(uint8_t cc, uint8_t value) { return flip_morph_midi_cc(&flip_morph, cc, value); }
uint32_t flip_app_morph_permille(void) { return flip_morph_permille(&flip_morph); }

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
    /* Edit the side the morph is currently closest to. */
    flip_fx_params_t *p = (flip_morph_permille(&flip_morph) >= 500)
        ? &presets[flip_preset_slot].fx_b : &presets[flip_preset_slot].fx;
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
    flip_morph_set_sides(&flip_morph, &presets[flip_preset_slot].fx,
                         &presets[flip_preset_slot].fx_b);
    flip_fx_params_t eff;
    flip_morph_current_params(&flip_morph, &eff);
    flip_fx_set_params(&flip_fx, &eff);
    flip_master_volume = (uint32_t)eff.master * 10u;
}

void flip_app_tap_tempo(uint32_t now_ms)
{
    uint16_t ms = flip_fx_tap_tempo(&flip_fx, now_ms);
    presets[flip_preset_slot].fx.delay_ms = ms;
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
    if (pressed & FLIP_BTN_LEFT) {
        selected_param = (uint8_t)((selected_param + FLIP_PARAM_COUNT - 1) %
                                   FLIP_PARAM_COUNT);
    }
    if (pressed & FLIP_BTN_RIGHT) {
        selected_param = (uint8_t)((selected_param + 1) % FLIP_PARAM_COUNT);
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

static flip_color_t fb[FB_W * FB_H];

static void fb_clear(flip_color_t c)
{
    for (uint32_t i = 0; i < FB_W * FB_H; i++) fb[i] = c;
}

static void fb_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                    flip_color_t c)
{
    if (x >= FB_W || y >= FB_H) return;
    if (x + w > FB_W) w = (uint16_t)(FB_W - x);
    if (y + h > FB_H) h = (uint16_t)(FB_H - y);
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

    /* Morph A<->B indicator: cyan (A) to orange (B). */
    uint32_t mp = flip_morph_permille(&flip_morph);
    fb_puts(8, 206, "A", cyan, bg, 1);
    fb_puts(FB_W - 14, 206, "B", orange, bg, 1);
    uint16_t mw = (uint16_t)((mp * 196) / 1000);
    fb_rect(20, 204, mw, 10, cyan);
    fb_rect((uint16_t)(20 + mw), 204, (uint16_t)(196 - mw), 10, orange);
    fb_puts(8, FB_H - 18, "H/P PRESET  ARROWS PARAM  ENC EDIT", fg, bg, 1);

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
