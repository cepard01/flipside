/*
 * flip_app.c — Application base (main loop, audio, state)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_app.h"
#include "flip_hal.h"
#include "flip_dsp.h"
#include <string.h>
#include <stdio.h>

/* ========================================================================
 *  Application state
 * ======================================================================== */

uint8_t flip_preset_slot = 0;
uint32_t flip_master_volume = 1000; /* 0..1000 */

flip_audio_chain_t flip_chain;

/* ========================================================================
 *  Tone stack coefficient helpers
 * ======================================================================== */

/* Simple biquad low-shelf / high-shelf coefficient generation (Q21).
 * These are placeholders; replace with proper RBJ formulas as needed. */
static void flip_make_lowshelf(int32_t freq_hz, int32_t gain_db,
                               flip_biquad_t *bq)
{
    /* Placeholder: gentle shelf, flat response */
    flip_biquad_init(bq,
                     FLIP_Q21_ONE, 0, 0,
                     0, 0);
    (void)freq_hz;
    (void)gain_db;
}

static void flip_make_highshelf(int32_t freq_hz, int32_t gain_db,
                                flip_biquad_t *bq)
{
    flip_biquad_init(bq,
                     FLIP_Q21_ONE, 0, 0,
                     0, 0);
    (void)freq_hz;
    (void)gain_db;
}

/* ========================================================================
 *  Initialization
 * ======================================================================== */

void flip_app_init(void)
{
    /* DC blockers: r = 0.9978 in Q21 = 2092558 */
    flip_dc_blocker_init(&flip_chain.dc_in,  2092558);
    flip_dc_blocker_init(&flip_chain.dc_out, 2086663);

    /* Tone stack: bass 300 Hz, treble 5000 Hz, neutral gain */
    flip_make_lowshelf(300, 0, &flip_chain.bass);
    flip_make_highshelf(5000, 0, &flip_chain.treble);

    flip_chain.gain_q21  = FLIP_Q21_ONE;   /* 0 dB */
    flip_chain.master_q21 = FLIP_Q21_ONE;  /* 0 dB */
    flip_chain.knee_q21   = (int32_t)(0.891 * FLIP_Q21_ONE);
    flip_chain.ceil_q21   = FLIP_Q21_ONE - 1;

    flip_log("flip_app: initialized (preset %u)\n", flip_preset_slot);
}

/* ========================================================================
 *  Audio block processing
 * ======================================================================== */

void flip_app_process_block(const int16_t *in_l, const int16_t *in_r,
                            int16_t *out_l, int16_t *out_r,
                            uint32_t nframes)
{
    uint32_t i;

    for (i = 0; i < nframes; i++) {
        /* --- Input: convert Q15 -> Q21, default to silence if NULL --- */
        int32_t x_l = in_l ? flip_q15_to_q21(in_l[i]) : 0;
        int32_t x_r = in_r ? flip_q15_to_q21(in_r[i]) : 0;

        /* --- DC blocker (input) --- */
        x_l = flip_dc_blocker_process(&flip_chain.dc_in, x_l);
        x_r = flip_dc_blocker_process(&flip_chain.dc_in, x_r);

        /* --- Preamp gain --- */
        x_l = flip_apply_gain(x_l, flip_chain.gain_q21);
        x_r = flip_apply_gain(x_r, flip_chain.gain_q21);

        /* --- Tone stack (bass / treble) --- */
        x_l = flip_biquad_process(&flip_chain.bass, x_l);
        x_r = flip_biquad_process(&flip_chain.bass, x_r);
        x_l = flip_biquad_process(&flip_chain.treble, x_l);
        x_r = flip_biquad_process(&flip_chain.treble, x_r);

        /* --- Soft ceiling / limiter --- */
        x_l = flip_soft_ceiling(x_l, flip_chain.knee_q21, flip_chain.ceil_q21);
        x_r = flip_soft_ceiling(x_r, flip_chain.knee_q21, flip_chain.ceil_q21);

        /* --- Master volume --- */
        x_l = flip_apply_gain(x_l, flip_chain.master_q21);
        x_r = flip_apply_gain(x_r, flip_chain.master_q21);

        /* --- DC blocker (output) --- */
        x_l = flip_dc_blocker_process(&flip_chain.dc_out, x_l);
        x_r = flip_dc_blocker_process(&flip_chain.dc_out, x_r);

        /* --- Output: Q21 -> Q15 --- */
        out_l[i] = flip_q21_to_q15(x_l);
        out_r[i] = flip_q21_to_q15(x_r);
    }
}

/* ========================================================================
 *  Input handling
 * ======================================================================== */

void flip_app_handle_input(uint32_t buttons, int32_t encoder_delta)
{
    (void)buttons;
    (void)encoder_delta;
    /* TODO: implement preset navigation, parameter editing, save, etc. */
}

/* ========================================================================
 *  Mini framebuffer helpers (local)
 * ======================================================================== */

#define FB_W FLIP_LCD_WIDTH
#define FB_H FLIP_LCD_HEIGHT

static flip_color_t fb[FB_W * FB_H];

static void fb_clear(flip_color_t c)
{
    for (uint32_t i = 0; i < FB_W * FB_H; i++) {
        fb[i] = c;
    }
}

static void fb_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                    flip_color_t c)
{
    if (x >= FB_W || y >= FB_H) return;
    if (x + w > FB_W)  w = FB_W - x;
    if (y + h > FB_H)  h = FB_H - y;
    for (uint16_t row = 0; row < h; row++) {
        for (uint16_t col = 0; col < w; col++) {
            fb[(y + row) * FB_W + (x + col)] = c;
        }
    }
}

/* Draw a small glyph (5x7 font, bitmap encoded as rows) */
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
                    flip_color_t bg)
{
    if (ch < 0x20 || ch > 0x5a) return;
    const uint8_t *glyph = font5x7[ch - 0x20];
    for (uint16_t row = 0; row < 7; row++) {
        uint8_t bits = glyph[row];
        for (uint16_t col = 0; col < 5; col++) {
            flip_color_t c = (bits & (1 << (4 - col))) ? fg : bg;
            fb[(y + row) * FB_W + (x + col)] = c;
        }
    }
}

static void fb_puts(uint16_t x, uint16_t y, const char *s, flip_color_t fg,
                    flip_color_t bg)
{
    while (*s) {
        fb_putc(x, y, *s, fg, bg);
        x += 6;
        s++;
    }
}

/* ========================================================================
 *  UI rendering
 * ======================================================================== */

void flip_app_render_ui(void)
{
    /* Colors (RGB565) */
    const flip_color_t bg      = 0x0000; /* black */
    const flip_color_t panel   = 0x0841; /* dark gray-blue */
    const flip_color_t fg      = 0xffff; /* white */
    const flip_color_t accent  = 0xffe0; /* yellow */
    const flip_color_t red     = 0xf800;

    fb_clear(bg);

    /* Header bar */
    fb_rect(0, 0, FB_W, 34, panel);
    fb_rect(0, 34, FB_W, 2, accent);

    /* Title */
    fb_puts(8, 8, "FLIPSIDE", fg, panel);
    fb_puts(8, 18, "Pocket AMP  v0.1", fg, panel);

    /* Preset */
    char preset_str[32];
    snprintf(preset_str, sizeof(preset_str), "Preset %02u", flip_preset_slot + 1);
    fb_puts(FB_W - 8 - 6 * 14, 8, preset_str, fg, panel);

    /* Volume bar */
    fb_puts(8, 56, "VOL", fg, bg);
    uint16_t vol_w = (uint16_t)((flip_master_volume * 200) / 1000);
    fb_rect(44, 50, vol_w, 14, accent);
    fb_rect(44 + vol_w, 50, 200 - vol_w, 14, 0x1084);

    /* Simple level meters (mock: react to encoder/buttons) */
    static uint32_t frame = 0;
    frame++;
    uint8_t meter_l = 40 + (uint8_t)((frame * 7) % 120);
    uint8_t meter_r = 40 + (uint8_t)((frame * 11) % 110);
    fb_puts(8, 80, "L", fg, bg);
    fb_rect(20, 76, meter_l, 10, fg);
    fb_puts(8, 92, "R", fg, bg);
    fb_rect(20, 88, meter_r, 10, fg);

    /* Hint */
    fb_puts(8, FB_H - 24, "h=HOME p=PARA -/+=VOL arrows=ENC", 0x2945, bg);

    /* Push to display */
    flip_lcd_draw_rect(0, 0, FB_W, FB_H, fb);
}

/* ========================================================================
 *  Main loop iteration
 * ======================================================================== */

int flip_app_main_iter(void)
{
    uint32_t buttons = flip_hal_read_buttons();
    int32_t  enc = flip_hal_read_encoder_delta();

    flip_app_handle_input(buttons, enc);
    flip_app_render_ui();

    /* Feed watchdog */
    flip_hal_wdt_feed();

    return 0;
}
