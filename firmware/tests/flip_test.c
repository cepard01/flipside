/*
 * flip_test.c — Offline verification for FLIPSIDE (no sound card, no X11)
 *
 * Feeds a synthetic DI signal through the real app + DSP chain and checks:
 * output is non-silent and bounded for every factory preset, drive models
 * behave differently, delay produces a tail, preset/parameter input
 * navigation works, tap tempo sets delay time, and the rendered UI frame
 * is non-blank. HAL is stubbed here; app/DSP sources are the real ones.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_app.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

/* ---------------- HAL stubs ---------------- */

static flip_color_t captured[FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT];

void flip_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
}
void flip_log_hex(const uint8_t *data, uint32_t len) { (void)data; (void)len; }
int flip_lcd_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       const flip_color_t *pixels)
{
    for (uint16_t r = 0; r < h && y + r < FLIP_LCD_HEIGHT; r++)
        for (uint16_t c = 0; c < w && x + c < FLIP_LCD_WIDTH; c++)
            captured[(y + r) * FLIP_LCD_WIDTH + (x + c)] = pixels[r * w + c];
    return 0;
}
int flip_lcd_clear(flip_color_t color)
{
    for (uint32_t i = 0; i < FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT; i++)
        captured[i] = color;
    return 0;
}
int flip_lcd_backlight(uint32_t pct) { (void)pct; return 0; }
uint32_t flip_hal_read_buttons(void) { return 0; }
int32_t flip_hal_read_encoder_delta(void) { return 0; }
uint32_t flip_hal_read_adc(uint32_t channel) { (void)channel; return 2048; }
uint32_t flip_hal_read_volume_pct(void) { return 800; }
uint32_t flip_hal_ms(void) { return 0; }
uint32_t flip_hal_us(void) { return 0; }
void flip_hal_wdt_feed(void) {}
void flip_hal_wdt_stop(void) {}
int flip_hal_init(void) { return 0; }
void flip_hal_deinit(void) {}
int flip_hal_run(void) { return 0; }
int flip_audio_setup(flip_audio_cb_t cb, void *user_data,
                     uint32_t sample_rate, uint32_t block_size)
{ (void)cb; (void)user_data; (void)sample_rate; (void)block_size; return 0; }
int flip_audio_start(void) { return 0; }
void flip_audio_stop(void) {}
int flip_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{ (void)addr; memset(buf, 0xFF, len); return 0; }
int flip_flash_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{ (void)addr; (void)buf; (void)len; return 0; }
int flip_flash_erase_sector(uint32_t addr) { (void)addr; return 0; }

/* ---------------- test helpers ---------------- */

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

/* Synthetic DI: plucked low E / A riff, 32-frame blocks. */
static void render_di(double seconds, double *rms_out, int *peak_out,
                      double *dc_out)
{
    uint32_t total = (uint32_t)(seconds * FLIP_SAMPLE_RATE);
    double sum_sq = 0.0, sum = 0.0;
    int peak = 0;
    for (uint32_t base = 0; base < total; base += FLIP_BLOCK_SIZE) {
        int16_t in_l[FLIP_BLOCK_SIZE], in_r[FLIP_BLOCK_SIZE];
        int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            uint32_t n = base + i;
            double t = (double)n / FLIP_SAMPLE_RATE;
            double note_t = fmod(t, 0.25);
            double freq = ((n / (FLIP_SAMPLE_RATE / 4)) % 2) ? 110.0 : 82.4;
            double env = exp(-note_t * 9.0);
            double v = sin(2.0 * 3.141592653589793 * freq * t) * 0.7 +
                       sin(4.0 * 3.141592653589793 * freq * t) * 0.25;
            in_l[i] = in_r[i] = (int16_t)(v * env * 16000.0);
        }
        flip_app_process_block(in_l, in_r, out_l, out_r, FLIP_BLOCK_SIZE);
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            sum_sq += (double)out_l[i] * out_l[i];
            sum += out_l[i];
            int a = abs(out_l[i]);
            if (a > peak) peak = a;
        }
    }
    *rms_out = sqrt(sum_sq / total);
    *peak_out = peak;
    *dc_out = sum / total;
}

int main(void)
{
    printf("flipside offline test\n");
    flip_app_init();
    CHECK(flip_app_preset_count() >= 4, "at least 4 factory presets");

    double rms_by_preset[FLIP_FACTORY_PRESET_COUNT];
    for (uint8_t s = 0; s < flip_app_preset_count(); s++) {
        flip_app_load_preset(s);
        flip_fx_reset_tails(&flip_fx);
        double rms, dc;
        int peak;
        render_di(2.0, &rms, &peak, &dc);
        rms_by_preset[s] = rms;
        printf("preset %u %-10s rms=%.0f peak=%d dc=%.1f\n",
               s + 1, flip_app_current_preset()->name, rms, peak, dc);
        char msg[80];
        snprintf(msg, sizeof(msg), "preset %u non-silent (rms>200)", s + 1);
        CHECK(rms > 200.0, msg);
        snprintf(msg, sizeof(msg), "preset %u bounded (peak<=32767)", s + 1);
        CHECK(peak <= 32767, msg);
        snprintf(msg, sizeof(msg), "preset %u low DC offset (|dc|<300)", s + 1);
        CHECK(fabs(dc) < 300.0, msg);
    }
    CHECK(rms_by_preset[2] != rms_by_preset[0],
          "high-gain preset differs from clean preset");

    /* Silence in -> (near) silence out once tails decay. */
    flip_app_load_preset(0);
    flip_fx_reset_tails(&flip_fx);
    {
        int16_t silence[FLIP_BLOCK_SIZE] = {0};
        int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
        int peak = 0;
        /* 3 s of silence; measure only the last second (tails decayed). */
        for (int b = 0; b < 4200; b++) {
            flip_app_process_block(silence, silence, out_l, out_r,
                                   FLIP_BLOCK_SIZE);
            if (b >= 2800)
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                    if (abs(out_l[i]) > peak) peak = abs(out_l[i]);
        }
        printf("silence tail peak=%d\n", peak);
        CHECK(peak < 64, "silence in stays near-silent out");
    }

    /* Delay tail: impulse, then measure energy around the delay time. */
    flip_app_load_preset(3);   /* LEAD: 460 ms delay, mix 32 */
    flip_fx_reset_tails(&flip_fx);
    {
        double tail_energy = 0.0;
        for (uint32_t base = 0; base < FLIP_SAMPLE_RATE; base += FLIP_BLOCK_SIZE) {
            int16_t in_l[FLIP_BLOCK_SIZE] = {0}, in_r[FLIP_BLOCK_SIZE] = {0};
            int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
            if (base == 0) in_l[0] = in_r[0] = 24000;
            flip_app_process_block(in_l, in_r, out_l, out_r, FLIP_BLOCK_SIZE);
            if (base > FLIP_SAMPLE_RATE * 35 / 100 &&
                base < FLIP_SAMPLE_RATE * 60 / 100)
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                    tail_energy += (double)out_l[i] * out_l[i];
        }
        printf("delay tail energy=%.0f\n", tail_energy);
        CHECK(tail_energy > 1000.0, "delay produces an audible tail");
    }

    /* Input navigation. */
    flip_app_load_preset(0);
    flip_app_handle_input(FLIP_BTN_PARA, 0);
    CHECK(flip_preset_slot == 1, "PARA advances to next preset");
    flip_app_handle_input(FLIP_BTN_PARA, 0);   /* held: no retrigger */
    CHECK(flip_preset_slot == 1, "held PARA does not retrigger");
    flip_app_handle_input(0, 0);
    flip_app_handle_input(FLIP_BTN_HOME, 0);
    CHECK(flip_preset_slot == 0, "HOME goes to previous preset");
    flip_app_handle_input(0, 0);
    flip_app_handle_input(FLIP_BTN_RIGHT, 0);
    CHECK(flip_app_selected_param() == FLIP_PARAM_BASS,
          "RIGHT selects next parameter");
    flip_app_handle_input(0, 0);
    int before = flip_app_param_value(FLIP_PARAM_BASS);
    flip_app_handle_input(0, +7);
    CHECK(flip_app_param_value(FLIP_PARAM_BASS) == before + 7,
          "encoder edits selected parameter");
    flip_app_handle_input(0, -1000);
    CHECK(flip_app_param_value(FLIP_PARAM_BASS) == 0,
          "parameter clamps at minimum");

    /* Tap tempo: two taps 500 ms apart -> 500 ms delay. */
    flip_app_tap_tempo(10000);
    flip_app_tap_tempo(10500);
    CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == 500,
          "tap tempo sets delay time");

    /* ---- A<->B morph ---- */
    {
        flip_morph_t m;
        flip_fx_params_t a = flip_app_current_preset()->fx;
        flip_fx_params_t b = a;
        b.drive = 90; b.bass = 90; b.reverb_mix = 0; b.master = 40;
        b.delay_ms = 800; b.drive_model = FLIP_DRIVE_HIGH_GAIN;
        a.drive = 10; a.bass = 10; a.reverb_mix = 80; a.master = 90;
        a.delay_ms = 100;
        flip_morph_init(&m, &a, &b);
        flip_fx_params_t eff;
        flip_morph_current_params(&m, &eff);
        CHECK(eff.drive == a.drive && eff.delay_ms == a.delay_ms,
              "morph at 0 equals side A exactly");
        flip_morph_set_knob(&m, 1000);
        for (int i = 0; i < 2000; i++) flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        flip_morph_current_params(&m, &eff);
        CHECK(eff.drive == b.drive && eff.delay_ms == b.delay_ms &&
              eff.drive_model == b.drive_model,
              "morph at 1000 settles exactly on side B");
        flip_morph_set_knob(&m, 500);
        for (int i = 0; i < 2000; i++) flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        flip_morph_current_params(&m, &eff);
        CHECK(eff.drive >= 48 && eff.drive <= 52 &&
              eff.delay_ms >= 440 && eff.delay_ms <= 460,
              "morph midpoint interpolates continuous params");
        /* Smoothing: one block after a full jump, position barely moved. */
        flip_morph_set_knob(&m, 0);
        for (int i = 0; i < 2000; i++) flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        flip_morph_set_knob(&m, 1000);
        flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        CHECK(flip_morph_permille(&m) < 100,
              "morph smoothing prevents zipper jump in one block");
        /* Hold ramp: 1000 ms ramp reaches B in about 1 s of blocks. */
        flip_morph_set_knob(&m, 0);
        for (int i = 0; i < 2000; i++) flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        flip_morph_set_ramp_ms(&m, 1000);
        flip_morph_hold(&m, true);
        uint32_t frames_1s = FLIP_SAMPLE_RATE;
        for (uint32_t f = 0; f < frames_1s; f += FLIP_BLOCK_SIZE)
            flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        CHECK(flip_morph_permille(&m) > 900,
              "hold-switch ramp reaches B in ~ramp time");
        /* Release mid-ramp freezes position. */
        flip_morph_set_knob(&m, 0);
        for (int i = 0; i < 2000; i++) flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        flip_morph_hold(&m, true);
        for (int i = 0; i < 200; i++) flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        flip_morph_hold(&m, false);
        for (int i = 0; i < 2000; i++) flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        uint32_t frozen = flip_morph_permille(&m);
        CHECK(frozen > 50 && frozen < 950,
              "releasing hold freezes morph mid-way");
        /* Auto-morph oscillates. */
        flip_morph_set_auto(&m, true, 120);
        uint32_t lo = 1000, hi = 0;
        for (uint32_t f = 0; f < FLIP_SAMPLE_RATE * 2; f += FLIP_BLOCK_SIZE) {
            flip_morph_advance(&m, FLIP_BLOCK_SIZE);
            uint32_t pm = flip_morph_permille(&m);
            if (pm < lo) lo = pm;
            if (pm > hi) hi = pm;
        }
        CHECK(hi > 800 && lo < 200, "auto-morph sweeps A<->B at tempo");
        /* MIDI CC learn + drive. */
        flip_morph_set_auto(&m, false, 120);
        flip_morph_midi_learn(&m, true);
        CHECK(flip_morph_midi_cc(&m, 11, 127), "MIDI learn binds first CC");
        for (int i = 0; i < 2000; i++) flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        CHECK(flip_morph_permille(&m) > 990, "MIDI CC 127 drives morph to B");
        CHECK(!flip_morph_midi_cc(&m, 7, 0), "unbound CC ignored");
        flip_morph_midi_cc(&m, 11, 0);
        for (int i = 0; i < 2000; i++) flip_morph_advance(&m, FLIP_BLOCK_SIZE);
        CHECK(flip_morph_permille(&m) < 10, "MIDI CC 0 drives morph to A");
    }

    /* UI render is non-blank. */
    memset(captured, 0, sizeof(captured));
    flip_app_render_ui();
    {
        uint32_t distinct = 0;
        for (uint32_t i = 0; i < FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT; i++) {
            bool seen = false;
            for (uint32_t j = 0; j < i && j < 4096; j++)
                if (captured[j] == captured[i]) { seen = true; break; }
            if (!seen) distinct++;
            if (distinct > 8) break;
        }
        printf("ui distinct colors (sampled)=%u\n", distinct);
        CHECK(distinct > 4, "UI frame is non-blank (multiple colors)");
    }

    printf(failures ? "RESULT: %d FAILURE(S)\n" : "RESULT: ALL PASS\n",
           failures);
    return failures ? 1 : 0;
}
