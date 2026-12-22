/*
 * flip_emu.c — Minimal hardware emulator (PC target)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * This is a deliberately SIMPLE emulator:
 *   - Single thread, no audio (ALSA removed to avoid timing/SIGFPE issues)
 *   - X11 window showing the LCD framebuffer (RGB565 -> X11 pixels)
 *   - Keyboard input mapped to buttons/encoder
 *   - Fake flash/SRAM/time for the HAL interface
 *
 * The SAME app sources (app/, dsp/) compile here and on the chip.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#define FLIP_HOST_SIM 1
#define _POSIX_C_SOURCE 199309L

#include "flip_hal.h"
#include "flip_app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <unistd.h>

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 199309L
#endif

#include <time.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>

/* ========================================================================
 *  Emulated memory (tiny fake)
 * ======================================================================== */

static uint8_t  emu_flash[FLIP_FLASH_SIZE];
static uint8_t *emu_sram = NULL;
static uint32_t emu_sram_size = 0x80000; /* 512 KiB */

static bool     emu_running = true;

/* Monotonic clock base so flip_hal_ms() returns real elapsed time. */
static uint64_t emu_start_ns = 0;

static uint64_t emu_clock_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* ========================================================================
 *  Display (X11)
 * ======================================================================== */

static Display   *emu_dpy = NULL;
static Window     emu_win = 0;
static GC         emu_gc  = 0;
static XImage    *emu_ximg = NULL;
static uint32_t   emu_xpix[FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT];
static int        emu_scale = 3;

static inline unsigned long rgb565_to_xpixel(uint16_t c565)
{
    int r = ((c565 >> 11) & 0x1F) * 255 / 31;
    int g = ((c565 >>  5) & 0x3F) * 255 / 63;
    int b = ((c565 >>  0) & 0x1F) * 255 / 31;
    return (unsigned long)((r << 16) | (g << 8) | b);
}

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
                 ExposureMask | KeyPressMask | KeyReleaseMask);

    emu_gc = XCreateGC(emu_dpy, emu_win, 0, NULL);

    emu_ximg = XCreateImage(emu_dpy, CopyFromParent, 24, ZPixmap, 0,
                            (char *)emu_xpix,
                            FLIP_LCD_WIDTH, FLIP_LCD_HEIGHT, 8, 0);

    /* Padrão de confirmação: borda verde + centro cinza, para provar que o
     * pipeline X11 -> tela funciona (não fica branco nem preto). */
    for (uint16_t y = 0; y < FLIP_LCD_HEIGHT; y++) {
        for (uint16_t x = 0; x < FLIP_LCD_WIDTH; x++) {
            uint32_t c = 0x0841; /* cinza-azulado */
            if (x < 6 || x > FLIP_LCD_WIDTH - 7 ||
                y < 6 || y > FLIP_LCD_HEIGHT - 7)
                c = 0x07E0; /* verde RGB565 */
            emu_xpix[y * FLIP_LCD_WIDTH + x] = rgb565_to_xpixel(c);
        }
    }
    XPutImage(emu_dpy, emu_win, emu_gc, emu_ximg,
              0, 0, 0, 0, FLIP_LCD_WIDTH, FLIP_LCD_HEIGHT);
    XFlush(emu_dpy);

    XMapWindow(emu_dpy, emu_win);
    XFlush(emu_dpy);

    emu_start_ns = emu_clock_ns();

    flip_log("emu: initialized (flash %u MiB, sram %u KiB)\n",
             FLIP_FLASH_SIZE / (1024 * 1024), emu_sram_size / 1024);
    return 0;
}

void flip_hal_deinit(void)
{
    emu_running = false;
    if (emu_dpy) {
        XCloseDisplay(emu_dpy);
    }
    free(emu_sram);
}

int flip_audio_setup(flip_audio_cb_t cb, void *user_data,
                     uint32_t sample_rate, uint32_t block_size)
{
    (void)cb; (void)user_data; (void)sample_rate; (void)block_size;
    /* No audio in the minimal emulator. */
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
            emu_xpix[(y + row) * FLIP_LCD_WIDTH + (x + col)] = rgb565_to_xpixel(c565);
        }
    }
    return 0;
}

int flip_lcd_clear(flip_color_t color)
{
    uint32_t total = FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT;
    unsigned long xp = rgb565_to_xpixel(color);
    for (uint32_t i = 0; i < total; i++) {
        emu_xpix[i] = xp;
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
    if (emu_start_ns == 0) return 0;
    return (uint32_t)((emu_clock_ns() - emu_start_ns) / 1000000ULL);
}

uint32_t flip_hal_us(void)
{
    if (emu_start_ns == 0) return 0;
    return (uint32_t)((emu_clock_ns() - emu_start_ns) / 1000ULL);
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

            flip_app_main_iter();

            /* Push framebuffer to screen */
            if (emu_dpy && emu_ximg && emu_win) {
                XPutImage(emu_dpy, emu_win, emu_gc, emu_ximg,
                          0, 0, 0, 0, FLIP_LCD_WIDTH, FLIP_LCD_HEIGHT);
                XFlush(emu_dpy);
            }
        }

        struct timespec ts = {0, 1000000L}; /* 1 ms */
        nanosleep(&ts, NULL);
    }

    flip_audio_stop();
    flip_hal_deinit();
    flip_log("emu: shutdown complete\n");
    return 0;
}
