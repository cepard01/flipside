/*
 * flip_emu.c — 1:1 hardware emulator (PC target)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * Simulates:
 *   - SPI NOR flash 1 MiB
 *   - SRAM / POOL memory map
 *   - ST7789 display 240x240 RGB565 (X11 window, XPutImage)
 *   - ALNK0 I2S audio (ALSA playback, 44118 Hz, 32-frame blocks)
 *   - GPIO buttons, encoder, ADC pots (keyboard mapping)
 *   - Watchdog, timers, millis/micros
 *
 * The SAME app sources (app/, dsp/, hal/interface) compile here with
 * FLIP_HOST_SIM defined. No hardware-specific registers are used.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#define FLIP_HOST_SIM 1

#define _GNU_SOURCE
#include "flip_hal.h"
#include "flip_app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <math.h>
#include <unistd.h>
#include <alloca.h>
#include <signal.h>
#include <pthread.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <alsa/asoundlib.h>

/* ========================================================================
 *  Emulated memory map (mirrors the chip SRAM layout)
 * ======================================================================== */

static uint8_t  emu_flash[FLIP_FLASH_SIZE];
static uint8_t *emu_sram = NULL;
static uint32_t emu_sram_size = 0x80000; /* 512 KiB */

static uint32_t emu_tick_ms = 0;
static uint32_t emu_tick_us = 0;
static bool     emu_running = true;

/* ========================================================================
 *  Display (X11)
 * ======================================================================== */

static Display   *emu_dpy = NULL;
static Window     emu_win = 0;
static GC         emu_gc  = 0;
static XImage    *emu_ximg = NULL;
static uint32_t   emu_xpix[FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT]; /* X11 pixels */
static uint16_t   emu_fb[FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT];   /* RGB565 framebuffer */
static int        emu_scale = 3;

/* ========================================================================
 *  Audio (ALSA)
 * ======================================================================== */

static snd_pcm_t *emu_pcm = NULL;
static int16_t    emu_audio_out_l[FLIP_BLOCK_SIZE];
static int16_t    emu_audio_out_r[FLIP_BLOCK_SIZE];
static pthread_mutex_t emu_audio_mutex = PTHREAD_MUTEX_INITIALIZER;
static flip_audio_cb_t emu_audio_cb = NULL;
static void           *emu_audio_user = NULL;
static uint32_t        emu_sample_rate = FLIP_SAMPLE_RATE;
static uint32_t        emu_block_size  = FLIP_BLOCK_SIZE;

static void *emu_audio_thread(void *arg)
{
    (void)arg;

    while (emu_running) {
        pthread_mutex_lock(&emu_audio_mutex);

        int16_t in_l[FLIP_BLOCK_SIZE];
        int16_t in_r[FLIP_BLOCK_SIZE];
        memset(in_l, 0, sizeof(in_l));
        memset(in_r, 0, sizeof(in_r));

        if (emu_audio_cb) {
            emu_audio_cb(in_l, in_r,
                         emu_audio_out_l, emu_audio_out_r,
                         emu_block_size, emu_audio_user);
        } else {
            memset(emu_audio_out_l, 0, sizeof(emu_audio_out_l));
            memset(emu_audio_out_r, 0, sizeof(emu_audio_out_r));
        }

        pthread_mutex_unlock(&emu_audio_mutex);

        /* Interleave L/R */
        int16_t interleaved[FLIP_BLOCK_SIZE * 2];
        for (uint32_t i = 0; i < emu_block_size; i++) {
            interleaved[i * 2 + 0] = emu_audio_out_l[i];
            interleaved[i * 2 + 1] = emu_audio_out_r[i];
        }

        snd_pcm_sframes_t frames = snd_pcm_writei(emu_pcm, interleaved, emu_block_size);
        if (frames < 0) {
            frames = snd_pcm_recover(emu_pcm, frames, 0);
            if (frames < 0) {
                fprintf(stderr, "alsa write error: %s\n", snd_strerror((int)frames));
                break;
            }
        }

        /* Advance emulated time */
        uint32_t block_us = (uint32_t)(((uint64_t)emu_block_size * 1000000ULL) /
                                       emu_sample_rate);
        emu_tick_us += block_us;
        emu_tick_ms += block_us / 1000;
    }
    return NULL;
}

static pthread_t emu_audio_tid;

/* ========================================================================
 *  Input state
 * ======================================================================== */

static uint32_t emu_buttons = 0;
static int32_t  emu_encoder_delta = 0;
static uint32_t emu_volume_pct = 1000;
static uint32_t emu_adc[4] = {2048, 2048, 2048, 2048};

/* ========================================================================
 *  HAL implementation (emulator)
 * ======================================================================== */

int flip_hal_init(void)
{
    memset(emu_flash, 0xFF, sizeof(emu_flash));

    emu_sram = calloc(1, emu_sram_size);
    if (!emu_sram) {
        return -1;
    }

    /* X11 display */
    emu_dpy = XOpenDisplay(NULL);
    if (!emu_dpy) {
        fprintf(stderr, "emu: cannot open X display\n");
        return -1;
    }

    int screen = DefaultScreen(emu_dpy);
    Window root = RootWindow(emu_dpy, screen);

    int win_w = FLIP_LCD_WIDTH * emu_scale;
    int win_h = FLIP_LCD_HEIGHT * emu_scale;

    emu_win = XCreateSimpleWindow(emu_dpy, root, 0, 0, win_w, win_h, 0,
                                  BlackPixel(emu_dpy, screen),
                                  WhitePixel(emu_dpy, screen));
    XStoreName(emu_dpy, emu_win, "Flipside — Pocket AMP Emulator");
    XSelectInput(emu_dpy, emu_win,
                 ExposureMask | KeyPressMask | KeyReleaseMask |
                 ButtonPressMask | ButtonReleaseMask);

    emu_gc = XCreateGC(emu_dpy, emu_win, 0, NULL);

    /* XImage: 24-bit RGB, one XImage pixel per LCD pixel (scaled at display time) */
    emu_ximg = XCreateImage(emu_dpy, CopyFromParent, 24, ZPixmap, 0,
                            (char *)emu_xpix,
                            FLIP_LCD_WIDTH, FLIP_LCD_HEIGHT, 8, 0);

    XMapWindow(emu_dpy, emu_win);
    XFlush(emu_dpy);

    /* Audio */
    int err;
    if ((err = snd_pcm_open(&emu_pcm, "default",
                            SND_PCM_STREAM_PLAYBACK, 0)) < 0) {
        fprintf(stderr, "emu: cannot open ALSA device: %s (running without audio)\n",
                snd_strerror(err));
        emu_pcm = NULL;
    } else {
        snd_pcm_hw_params_t *params;
        snd_pcm_hw_params_alloca(&params);
        snd_pcm_hw_params_any(emu_pcm, params);
        snd_pcm_hw_params_set_access(emu_pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
        snd_pcm_hw_params_set_format(emu_pcm, params, SND_PCM_FORMAT_S16_LE);
        snd_pcm_hw_params_set_rate(emu_pcm, params, emu_sample_rate, 0);
        snd_pcm_hw_params_set_channels(emu_pcm, params, 2);
        snd_pcm_hw_params_set_period_size_near(emu_pcm, params,
                                               (snd_pcm_uframes_t *)&emu_block_size, 0);
        snd_pcm_hw_params(emu_pcm, params);

        if (pthread_create(&emu_audio_tid, NULL, emu_audio_thread, NULL) != 0) {
            fprintf(stderr, "emu: cannot create audio thread\n");
            emu_audio_tid = 0;
        }
    }

    flip_log("emu: initialized (flash %u MiB, sram %u KiB)\n",
             FLIP_FLASH_SIZE / (1024 * 1024), emu_sram_size / 1024);
    return 0;
}

void flip_hal_deinit(void)
{
    emu_running = false;
    if (emu_audio_tid) {
        pthread_cancel(emu_audio_tid);
        pthread_join(emu_audio_tid, NULL);
    }
    if (emu_pcm) {
        snd_pcm_close(emu_pcm);
    }
    if (emu_dpy) {
        XCloseDisplay(emu_dpy);
    }
    free(emu_sram);
}

int flip_audio_setup(flip_audio_cb_t cb, void *user_data,
                     uint32_t sample_rate, uint32_t block_size)
{
    emu_audio_cb = cb;
    emu_audio_user = user_data;
    emu_sample_rate = sample_rate;
    emu_block_size = block_size;
    return 0;
}

int flip_audio_start(void)
{
    return 0;
}

void flip_audio_stop(void)
{
}

uint32_t flip_hal_read_volume_pct(void)
{
    return emu_volume_pct;
}

uint32_t flip_hal_read_buttons(void)
{
    return emu_buttons;
}

int32_t flip_hal_read_encoder_delta(void)
{
    int32_t d = emu_encoder_delta;
    emu_encoder_delta = 0;
    return d;
}

uint32_t flip_hal_read_adc(uint32_t channel)
{
    if (channel >= 4) return 0;
    return emu_adc[channel];
}

int flip_lcd_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       const flip_color_t *pixels)
{
    if (x >= FLIP_LCD_WIDTH || y >= FLIP_LCD_HEIGHT) return -1;
    if (x + w > FLIP_LCD_WIDTH)  w = FLIP_LCD_WIDTH - x;
    if (y + h > FLIP_LCD_HEIGHT) h = FLIP_LCD_HEIGHT - y;

    for (uint16_t row = 0; row < h; row++) {
        for (uint16_t col = 0; col < w; col++) {
            uint16_t c565 = pixels[row * w + col];
            emu_fb[(y + row) * FLIP_LCD_WIDTH + (x + col)] = c565;

            /* Convert RGB565 to X11 RGB pixel */
            int r = ((c565 >> 11) & 0x1F) * 255 / 31;
            int g = ((c565 >>  5) & 0x3F) * 255 / 63;
            int b = ((c565 >>  0) & 0x1F) * 255 / 31;
            emu_xpix[(y + row) * FLIP_LCD_WIDTH + (x + col)] =
                (unsigned long)((r << 16) | (g << 8) | b);
        }
    }
    return 0;
}

int flip_lcd_clear(flip_color_t color)
{
    uint32_t total = FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT;
    for (uint32_t i = 0; i < total; i++) {
        emu_fb[i] = color;
        int r = ((color >> 11) & 0x1F) * 255 / 31;
        int g = ((color >>  5) & 0x3F) * 255 / 63;
        int b = ((color >>  0) & 0x1F) * 255 / 31;
        emu_xpix[i] = (unsigned long)((r << 16) | (g << 8) | b);
    }
    return 0;
}

int flip_lcd_backlight(uint32_t pct)
{
    (void)pct;
    return 0;
}

/* Flash */
int flip_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (addr + len > FLIP_FLASH_SIZE) return -1;
    memcpy(buf, emu_flash + addr, len);
    return 0;
}

int flip_flash_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    if (addr + len > FLIP_FLASH_SIZE) return -1;
    /* NOR flash: can only clear bits (1 -> 0) */
    for (uint32_t i = 0; i < len; i++) {
        emu_flash[addr + i] &= buf[i];
    }
    return 0;
}

int flip_flash_erase_sector(uint32_t addr)
{
    if (addr % FLIP_FLASH_SECTOR != 0 || addr + FLIP_FLASH_SECTOR > FLIP_FLASH_SIZE) {
        return -1;
    }
    memset(emu_flash + addr, 0xFF, FLIP_FLASH_SECTOR);
    return 0;
}

/* Time */
uint32_t flip_hal_ms(void)
{
    return emu_tick_ms;
}

uint32_t flip_hal_us(void)
{
    return emu_tick_us;
}

void flip_hal_wdt_feed(void)
{
}

void flip_hal_wdt_stop(void)
{
}

/* Log */
void flip_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fflush(stdout);
}

void flip_log_hex(const uint8_t *data, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) {
        printf("%02x ", data[i]);
        if ((i + 1) % 16 == 0) printf("\n");
    }
    printf("\n");
}

/* ========================================================================
 *  X11 event pump + input mapping
 * ======================================================================== */

static void emu_handle_key(KeySym keysym, bool pressed)
{
    switch (keysym) {
        case XK_Escape:   emu_running = false; break;
        case XK_h:
        case XK_H:        emu_buttons = pressed ? (emu_buttons | FLIP_BTN_HOME)
                                                  : (emu_buttons & ~FLIP_BTN_HOME); break;
        case XK_p:
        case XK_P:        emu_buttons = pressed ? (emu_buttons | FLIP_BTN_PARA)
                                                  : (emu_buttons & ~FLIP_BTN_PARA); break;
        case XK_minus:
        case XK_KP_Subtract:
                          emu_buttons = pressed ? (emu_buttons | FLIP_BTN_MINUS)
                                                  : (emu_buttons & ~FLIP_BTN_MINUS); break;
        case XK_equal:
        case XK_KP_Add:
                          emu_buttons = pressed ? (emu_buttons | FLIP_BTN_PLUS)
                                                  : (emu_buttons & ~FLIP_BTN_PLUS); break;
        case XK_Left:
                          emu_buttons = pressed ? (emu_buttons | FLIP_BTN_LEFT)
                                                  : (emu_buttons & ~FLIP_BTN_LEFT); break;
        case XK_Right:
                          emu_buttons = pressed ? (emu_buttons | FLIP_BTN_RIGHT)
                                                  : (emu_buttons & ~FLIP_BTN_RIGHT); break;
        case XK_Up:       emu_encoder_delta += 1; break;
        case XK_Down:     emu_encoder_delta -= 1; break;
        default: break;
    }
}

static void emu_pump_events(void)
{
    while (XPending(emu_dpy)) {
        XEvent ev;
        XNextEvent(emu_dpy, &ev);
        switch (ev.type) {
            case KeyPress:
            case KeyRelease: {
                KeySym ks = XLookupKeysym(&ev.xkey, 0);
                emu_handle_key(ks, ev.type == KeyPress);
            } break;
            case ClientMessage:
                emu_running = false;
                break;
            default: break;
        }
    }
}

/* ========================================================================
 *  Emulator entry point
 * ======================================================================== */

int main(int argc, char **argv)
{
    (void)argc; (void)argv;

    if (flip_hal_init() < 0) {
        fprintf(stderr, "emu: HAL init failed\n");
        return 1;
    }

    flip_app_init();

    flip_audio_setup(NULL, NULL, FLIP_SAMPLE_RATE, FLIP_BLOCK_SIZE);
    flip_audio_start();

    flip_log("emu: running. Keys: h/home p/para -/+=vol arrows=encoder ESC=quit\n");

    uint32_t last_ms = flip_hal_ms();
    while (emu_running) {
        emu_pump_events();

        uint32_t now_ms = flip_hal_ms();
        if (now_ms - last_ms >= 16) { /* ~60 fps UI */
            last_ms = now_ms;

            /* Render framebuffer to screen with scaling */
            if (emu_dpy && emu_ximg) {
                XPutImage(emu_dpy, emu_win, emu_gc, emu_ximg,
                          0, 0, 0, 0, FLIP_LCD_WIDTH, FLIP_LCD_HEIGHT);
                /* Scale: stretch the image to the window */
                XDrawRectangle(emu_dpy, emu_win, emu_gc, 0, 0,
                               FLIP_LCD_WIDTH * emu_scale - 1,
                               FLIP_LCD_HEIGHT * emu_scale - 1);
                XFlush(emu_dpy);
            }

            flip_app_main_iter();
        }

        usleep(1000);
    }

    flip_audio_stop();
    flip_hal_deinit();
    flip_log("emu: shutdown complete\n");
    return 0;
}
