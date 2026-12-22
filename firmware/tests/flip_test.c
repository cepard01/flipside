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

    /* ---- Base hardening: extremes must saturate, never UB ---- */
    {
        CHECK(flip_q21_to_q15(INT32_MAX) == 32767, "q21->q15 saturates high");
        CHECK(flip_q21_to_q15(INT32_MIN) == -32768, "q21->q15 saturates low");
        CHECK(flip_q21_neg_sat(INT32_MIN) == INT32_MAX, "neg_sat(INT32_MIN)");
        CHECK(flip_q21_mul(INT32_MAX, INT32_MAX) == FLIP_Q21_ONE,
              "q21_mul saturates");
        CHECK(flip_soft_ceiling(INT32_MIN, 1000, FLIP_Q21_ONE - 1) < 0,
              "soft_ceiling(INT32_MIN) bounded negative");
        flip_biquad_t bq;
        flip_biquad_init(NULL, 0, 0, 0, 0, 0);          /* must not crash */
        CHECK(flip_biquad_process(NULL, 12345) == 0, "biquad NULL guard");
        flip_biquad_init(&bq, INT32_MAX, INT32_MIN, INT32_MAX,
                         INT32_MIN, INT32_MIN);
        int32_t y = flip_biquad_process(&bq, INT32_MAX);
        CHECK(y >= -FLIP_Q21_ONE && y <= FLIP_Q21_ONE,
              "biquad extreme coefficients stay saturated");
        /* Corrupt/out-of-range params are clamped by set_params. */
        flip_fx_params_t wild;
        memset(&wild, 0xFF, sizeof(wild));
        wild.delay_ms = 0xFFFF;
        flip_fx_set_params(&flip_fx, &wild);
        CHECK(flip_fx.params.drive <= 100 && flip_fx.params.master <= 100 &&
              flip_fx.params.delay_ms <= 900 &&
              flip_fx.params.drive_model < FLIP_DRIVE_MODEL_COUNT,
              "set_params clamps corrupt parameter struct");
        int16_t in[FLIP_BLOCK_SIZE], out_l[FLIP_BLOCK_SIZE],
                out_r[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
            in[i] = (i & 1) ? 32767 : -32768;
        int peak = 0;
        for (int blk = 0; blk < 200; blk++) {
            flip_fx_process(&flip_fx, in, in, out_l, out_r, FLIP_BLOCK_SIZE);
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                if (abs(out_l[i]) > peak) peak = abs(out_l[i]);
        }
        CHECK(peak <= 32767, "full-scale square wave stays bounded");
        flip_fx_process(NULL, in, in, out_l, out_r, FLIP_BLOCK_SIZE);
        flip_fx_process(&flip_fx, NULL, NULL, out_l, out_r, FLIP_BLOCK_SIZE);
        flip_fx_set_params(NULL, &wild);
        flip_fx_set_params(&flip_fx, NULL);
        flip_fx_init(NULL, NULL);
        CHECK(1, "NULL guards in fx entry points do not crash");
        flip_app_load_preset(0);
        flip_app_handle_input(0, INT32_MAX);
        CHECK(flip_app_param_value(flip_app_selected_param()) <= 100,
              "extreme encoder delta clamps, no overflow");
        flip_app_handle_input(0, INT32_MIN);
        CHECK(flip_app_param_value(flip_app_selected_param()) >= 0,
              "extreme negative encoder delta clamps");
    }

    /* ---- Fuzz: random params + random input, deterministic seed ---- */
    {
        uint32_t rng = 0xC0FFEE11u;
        int peak = 0;
        for (int iter = 0; iter < 3000; iter++) {
            flip_fx_params_t rp;
            uint8_t *bytes = (uint8_t *)&rp;
            for (size_t i = 0; i < sizeof(rp); i++) {
                rng = rng * 1664525u + 1013904223u;
                bytes[i] = (uint8_t)(rng >> 24);
            }
            flip_fx_set_params(&flip_fx, &rp);   /* clamped internally */
            for (int blk = 0; blk < 8; blk++) {
                int16_t in_l[FLIP_BLOCK_SIZE], in_r[FLIP_BLOCK_SIZE];
                int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                    rng = rng * 1664525u + 1013904223u;
                    in_l[i] = (int16_t)(rng >> 16);
                    rng = rng * 1664525u + 1013904223u;
                    in_r[i] = (int16_t)(rng >> 16);
                }
                flip_fx_process(&flip_fx, in_l, in_r, out_l, out_r,
                                FLIP_BLOCK_SIZE);
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                    if (abs(out_l[i]) > peak) peak = abs(out_l[i]);
                    if (abs(out_r[i]) > peak) peak = abs(out_r[i]);
                }
            }
        }
        printf("fuzz peak=%d (3000 random param sets x 8 blocks)\n", peak);
        CHECK(peak <= 32768, "fuzz: output always bounded (int16 range)");
        CHECK(flip_fx.peak_out <= (32 << 21), "fuzz: internal state bounded");
        /* After fuzz abuse, silence must still decay (no stuck state). */
        flip_app_load_preset(0);
        int16_t silence[FLIP_BLOCK_SIZE] = {0};
        int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
        int tail = 0;
        for (int blk = 0; blk < 11000; blk++) {
            flip_app_process_block(silence, silence, out_l, out_r,
                                   FLIP_BLOCK_SIZE);
            if (blk >= 9600)
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                    if (abs(out_l[i]) > tail) tail = abs(out_l[i]);
        }
        printf("post-fuzz silence tail peak=%d\n", tail);
        CHECK(tail < 64, "fuzz: state recovers, silence decays after abuse");
    }

    /* ---- Determinism: same seed + same input -> identical output ---- */
    {
        uint32_t sums[2];
        for (int run = 0; run < 2; run++) {
            flip_app_init();
            flip_app_load_preset(2);
            flip_fx_reset_tails(&flip_fx);
            double rms, dc; int peak;
            render_di(1.0, &rms, &peak, &dc);
            sums[run] = (uint32_t)(rms * 1000.0) ^ ((uint32_t)peak << 8);
        }
        CHECK(sums[0] == sums[1], "deterministic: identical render twice");
    }

    /* ---- Long-run stability: 60 s of audio, no drift/blowup ---- */
    {
        flip_app_load_preset(3);
        flip_fx_reset_tails(&flip_fx);
        double rms, dc; int peak;
        render_di(60.0, &rms, &peak, &dc);
        printf("long-run 60s rms=%.0f peak=%d dc=%.1f\n", rms, peak, dc);
        CHECK(rms > 200.0 && peak <= 32767 && fabs(dc) < 300.0,
              "long-run 60s stable");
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
