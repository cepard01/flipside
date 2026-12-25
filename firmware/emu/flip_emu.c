/*
 * flip_emu.c — Minimal hardware emulator (PC target)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * Single-threaded emulator:
 *   - X11 window showing the LCD framebuffer (RGB565 -> X11 pixels),
 *     or --headless for CI (framebuffer kept in memory, optional PPM dump)
 *   - Optional ALSA audio (compile-time detected, non-blocking, pumped
 *     from the main loop — no audio thread, no SIGFPE risk). If ALSA or a
 *     sound device is unavailable it falls back to silence gracefully.
 *   - Keyboard input mapped to buttons/encoder
 *   - NOR flash model (1->0 programming, sector erase), SRAM, real time
 *
 * Usage: flipside_emu [--headless] [--frames N] [--dump-frame out.ppm]
 *                     [--tone] [--no-audio] [--live] [--preset N]
 *   --tone feeds a synthetic DI riff into the chain (demo / smoke test).
 *   --live plays like a real pedalboard: a capture thread reads the
 *   guitar from ALSA into a ring buffer, the main loop pops 32-frame
 *   blocks through the same app/DSP chain and writes ALSA playback.
 *   --input-device/--output-device pick ALSA names (default "default";
 *   use hw:/plughw: names for a specific interface), --live-channel
 *   auto|left|right|stereo (default auto = loudest channel duplicated),
 *   --live-gain DB (input trim, default 0), --live-meter SECONDS
 *   (input level log period, default 1, 0 = warnings/final only),
 *   --list-audio-devices prints ALSA PCM names, --live-mock
 *   file.wav feeds the ring from a looping WAV instead of a device
 *   (smoke test). If live capture cannot open, it falls back to the
 *   synthetic --tone riff instead of dying. See docs/live-audio.md.
 *
 * The SAME app sources (app/, dsp/) compile here and on the chip.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#define FLIP_HOST_SIM 1
#define _POSIX_C_SOURCE 199309L

#include "flip_hal.h"
#include "flip_app.h"
#include "flip_ble_midi.h"
#include "flip_emu.h"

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
#include <pthread.h>
#include <stdatomic.h>
#include "flip_live_ring.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <math.h>

#ifdef FLIP_HAVE_ALSA
#include <alloca.h>
#include <alsa/asoundlib.h>
#endif

/* ========================================================================
 *  Emulated memory (tiny fake)
 * ======================================================================== */

static uint8_t  emu_flash[FLIP_FLASH_SIZE];
static uint8_t *emu_sram = NULL;
static uint32_t emu_sram_size = 0x80000; /* 512 KiB */

static bool     emu_running = true;
static bool     emu_initialized = false;
static bool     emu_headless = false;
static bool     emu_flash_persistent = false;
static bool     emu_flash_valid = false; /* image holds NOR state */
/* Set by main()'s flags, read by the ALSA path; omit when neither is
 * compiled in (headless contract test without ALSA) so the build
 * stays warning-free in every configuration. */
#if defined(FLIP_HAVE_ALSA) || !defined(FLIP_EMU_NO_MAIN)
static bool     emu_no_audio = false;
#endif
static bool     emu_tone = false;
static bool     emu_live = false;       /* --live pedalboard mode */
static const char *emu_live_mock = NULL;/* --live-mock file.wav */
static const char *emu_input_device = "default";
static const char *emu_output_device = "default";
static int      emu_live_channel = 3;   /* 0 L, 1 R, 2 stereo, 3 auto */
static double   emu_live_gain_db = 0.0;
static double   emu_live_meter_s = 1.0; /* 0 = no periodic meter */
static uint32_t emu_max_frames = 0;      /* 0 = run until Esc */
#ifndef FLIP_EMU_NO_MAIN
static const char *emu_dump_path = NULL;
#endif

/* Monotonic clock base so flip_hal_ms() returns real elapsed time. */
static uint64_t emu_start_ns = 0;
/* Virtual clock for deterministic tests: when enabled, ms/us read
 * only this counter (advanced explicitly), never the wall clock. */
static bool     emu_virtual_clock = false;
static uint64_t emu_virtual_ns = 0;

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
/* Scaled blit buffer: window is LCD*scale, XPutImage does no
 * scaling, so expand nearest-neighbour before pushing. Without
 * this the LCD rendered 240x240 in the corner of a 720 window. */
#define EMU_MAX_SCALE 3
static uint32_t emu_xpix_scaled[FLIP_LCD_WIDTH * EMU_MAX_SCALE *
                                FLIP_LCD_HEIGHT * EMU_MAX_SCALE];
static void emu_blit_scaled(void)
{
    int w = FLIP_LCD_WIDTH * emu_scale;
    for (int y = 0; y < FLIP_LCD_HEIGHT; y++)
        for (int x = 0; x < FLIP_LCD_WIDTH; x++) {
            uint32_t px = emu_xpix[y * FLIP_LCD_WIDTH + x];
            for (int dy = 0; dy < emu_scale; dy++)
                for (int dx = 0; dx < emu_scale; dx++)
                    emu_xpix_scaled[(y * emu_scale + dy) * w +
                                    x * emu_scale + dx] = px;
        }
}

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

#define EMU_BTN_KNOWN FLIP_BTN_ALL
static uint32_t emu_buttons = 0;
static uint32_t emu_mouse_button = 0; /* panel button held by mouse */
/* Presses latched until the app polls: a tap shorter than the
 * 16 ms UI frame used to vanish between polls (dead keys). */
static uint32_t emu_buttons_latched = 0;
static int32_t  emu_encoder_delta = 0;

/* Saturating accumulate: injected/X11 deltas must never overflow
 * into UB or wrap the sign. */
static void emu_encoder_add(int32_t delta)
{
    int64_t v = (int64_t)emu_encoder_delta + delta;
    if (v > INT32_MAX) v = INT32_MAX;
    if (v < INT32_MIN) v = INT32_MIN;
    emu_encoder_delta = (int32_t)v;
}
static uint32_t emu_volume_pct = 1000;
/* Battery slot [3] defaults to 3600 = stock ch9 900 << 2 (the
 * chip emulator's near-full default), inside the stock full
 * zone; the generic 2048 would sit in the stock red zone. */
static uint32_t emu_adc[4] = {2048, 2048, 2048, 3600};

static uint64_t emu_tone_n = 0;        /* --tone sample counter */
static uint32_t emu_audio_hash = 2166136261u; /* FNV of pumped output */
static uint64_t emu_audio_blocks = 0;

/* Audio state (declared here: init/deinit reset it deterministically). */
static flip_audio_cb_t emu_audio_cb = NULL;
static void *emu_audio_user = NULL;
static bool emu_audio_running = false;

/* ========================================================================
 *  HAL implementation (emulator)
 * ======================================================================== */

int flip_hal_init(void)
{
    /* Double init is a no-op: it must not reset flash, reopen the
     * display or leak. Deinit first for a deterministic fresh state. */
    if (emu_initialized) return 0;

    /* Default init erases flash (deterministic tests). With the
     * persistence hook on, the image survives deinit/init like real
     * NOR across a reboot; the first init still starts erased. */
    if (!emu_flash_persistent || !emu_flash_valid)
        memset(emu_flash, 0xFF, sizeof(emu_flash));
    emu_flash_valid = true;
    memset(emu_xpix, 0, sizeof(emu_xpix));
    emu_buttons = 0;
    emu_mouse_button = 0;
    emu_encoder_delta = 0;
    emu_volume_pct = 1000;
    for (int i = 0; i < 4; i++) emu_adc[i] = 2048;
    emu_adc[3] = 3600; /* battery: stock full zone (see above) */
    emu_running = true;
    emu_tone_n = 0;
    emu_audio_hash = 2166136261u;
    emu_audio_blocks = 0;
    emu_audio_cb = NULL;
    emu_audio_user = NULL;
    emu_audio_running = false;
    free(emu_sram);
    emu_sram = calloc(1, emu_sram_size);
    if (!emu_sram) {
        return -1;
    }
    /* Monotonic clock: set once, never rewound by deinit/re-init. */
    if (emu_start_ns == 0) emu_start_ns = emu_clock_ns();

    if (emu_headless) {
        emu_initialized = true;
        flip_log("emu: headless mode (no X11 window)\n");
        return 0;
    }

    /* X11 display */
    emu_dpy = XOpenDisplay(NULL);
    if (!emu_dpy) {
        /* Missing display is never fatal: degrade to headless. */
        flip_log("emu: cannot open X display, continuing headless\n");
        emu_headless = true;
        emu_initialized = true;
        return 0;
    }

    int screen = DefaultScreen(emu_dpy);
    Window root = RootWindow(emu_dpy, screen);

    int win_w = FLIP_LCD_WIDTH * emu_scale;
    int win_h = FLIP_LCD_HEIGHT * emu_scale + FLIP_EMU_PANEL_HEIGHT;

    emu_win = XCreateSimpleWindow(emu_dpy, root, 0, 0, win_w, win_h, 0,
                                  BlackPixel(emu_dpy, screen),
                                  WhitePixel(emu_dpy, screen));
    XStoreName(emu_dpy, emu_win, "Flipside — Pocket AMP Emulator");
    XSelectInput(emu_dpy, emu_win,
                 ExposureMask | KeyPressMask | KeyReleaseMask |
                 ButtonPressMask | ButtonReleaseMask);

    emu_gc = XCreateGC(emu_dpy, emu_win, 0, NULL);
    if (!emu_gc) {
        XCloseDisplay(emu_dpy); emu_dpy = NULL;
        free(emu_sram); emu_sram = NULL;
        return -1;
    }

    emu_ximg = XCreateImage(emu_dpy, CopyFromParent, 24, ZPixmap, 0,
                            (char *)emu_xpix_scaled,
                            FLIP_LCD_WIDTH * emu_scale,
                            FLIP_LCD_HEIGHT * emu_scale, 8, 0);
    if (!emu_ximg) {
        XCloseDisplay(emu_dpy); emu_dpy = NULL; emu_gc = 0;
        free(emu_sram); emu_sram = NULL;
        return -1;
    }

    /* Confirmation pattern: green border + grey centre, proving the
     * X11 pipeline works before the app takes over. */
    for (uint16_t y = 0; y < FLIP_LCD_HEIGHT; y++) {
        for (uint16_t x = 0; x < FLIP_LCD_WIDTH; x++) {
            uint32_t c = 0x0841; /* blue-grey */
            if (x < 6 || x > FLIP_LCD_WIDTH - 7 ||
                y < 6 || y > FLIP_LCD_HEIGHT - 7)
                c = 0x07E0; /* green RGB565 */
            emu_xpix[y * FLIP_LCD_WIDTH + x] = (uint32_t)rgb565_to_xpixel((uint16_t)c);
        }
    }
    emu_blit_scaled();
    XPutImage(emu_dpy, emu_win, emu_gc, emu_ximg,
              0, 0, 0, 0, FLIP_LCD_WIDTH * emu_scale,
              FLIP_LCD_HEIGHT * emu_scale);
    XFlush(emu_dpy);

    XMapWindow(emu_dpy, emu_win);
    XFlush(emu_dpy);

    emu_initialized = true;
    flip_log("emu: initialized (flash %u MiB, sram %u KiB)\n",
             FLIP_FLASH_SIZE / (1024 * 1024), emu_sram_size / 1024);
    return 0;
}

void flip_hal_deinit(void)
{
    /* Idempotent. Stops audio and clears its setup, so a later init
     * starts from deterministic defaults. The monotonic clock base
     * is kept: flip_hal_ms/us never go backwards. */
    flip_audio_stop();
    emu_tone_n = 0;
    emu_audio_cb = NULL;
    emu_audio_user = NULL;
    emu_running = false;
    emu_initialized = false;
    if (emu_dpy) {
        XCloseDisplay(emu_dpy);
        emu_dpy = NULL;
        emu_ximg = NULL;   /* owned by display connection */
        emu_gc = 0;
        emu_win = 0;
    }
    free(emu_sram);
    emu_sram = NULL;
}

#ifdef FLIP_HAVE_ALSA
static snd_pcm_t *emu_pcm_play = NULL;
static snd_pcm_t *emu_pcm_cap = NULL;
static unsigned int emu_cap_channels = 2;
static unsigned int emu_cap_rate = 0;
static unsigned int emu_play_rate = 0;

static void emu_alsa_quiet(const char *file, int line, const char *func,
                           int err, const char *fmt, ...)
{
    (void)file; (void)line; (void)func; (void)err; (void)fmt;
}

static snd_pcm_format_t emu_cap_format = SND_PCM_FORMAT_S16_LE;
static char emu_cap_device_used[128] = "";
static char emu_play_device_used[128] = "";

typedef struct {
    snd_pcm_format_t format;
    unsigned int channels;
    unsigned int rate;
} emu_alsa_try_t;

/* One negotiation attempt. Every failure logs device + format/ch/rate
 * + stage + snd_strerror: "capture failed" alone is undebuggable on
 * PipeWire systems (busy card vs playback-only device vs format). */
static int emu_alsa_try(snd_pcm_t **pcm, const char *device,
                        snd_pcm_stream_t stream, emu_alsa_try_t want)
{
    const char *what = stream == SND_PCM_STREAM_CAPTURE
                           ? "capture" : "playback";
    const char *stage = "open";
    snd_lib_error_set_handler(emu_alsa_quiet);
    int err = snd_pcm_open(pcm, device, stream, SND_PCM_NONBLOCK);
    if (err < 0) goto fail;
    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    stage = "hw_params_any";
    if ((err = snd_pcm_hw_params_any(*pcm, hw)) < 0) goto fail_close;
    stage = "set_access";
    if ((err = snd_pcm_hw_params_set_access(
             *pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0)
        goto fail_close;
    stage = "set_format";
    if ((err = snd_pcm_hw_params_set_format(*pcm, hw, want.format)) < 0)
        goto fail_close;
    stage = "set_channels";
    if ((err = snd_pcm_hw_params_set_channels(*pcm, hw,
                                              want.channels)) < 0)
        goto fail_close;
    unsigned int rate = want.rate;
    stage = "set_rate_near";
    if ((err = snd_pcm_hw_params_set_rate_near(*pcm, hw, &rate,
                                               NULL)) < 0)
        goto fail_close;
    snd_pcm_uframes_t period = emu_live ? FLIP_BLOCK_SIZE : 128;
    snd_pcm_hw_params_set_period_size_near(*pcm, hw, &period, NULL);
    snd_pcm_uframes_t buffer = emu_live ? 256 : 1024;
    snd_pcm_hw_params_set_buffer_size_near(*pcm, hw, &buffer);
    stage = "hw_params";
    if ((err = snd_pcm_hw_params(*pcm, hw)) < 0) goto fail_close;
    stage = "prepare";
    if ((err = snd_pcm_prepare(*pcm)) < 0) goto fail_close;
    /* Read back what was actually granted. */
    snd_pcm_hw_params_current(*pcm, hw);
    unsigned int channels = want.channels;
    snd_pcm_hw_params_get_channels(hw, &channels);
    snd_pcm_hw_params_get_rate(hw, &rate, NULL);
    snd_pcm_hw_params_get_period_size(hw, &period, NULL);
    snd_pcm_hw_params_get_buffer_size(hw, &buffer);
    if (stream == SND_PCM_STREAM_CAPTURE) {
        emu_cap_channels = channels;
        emu_cap_rate = rate;
        emu_cap_format = want.format;
        snprintf(emu_cap_device_used, sizeof(emu_cap_device_used),
                 "%s", device);
    } else {
        emu_play_rate = rate;
        snprintf(emu_play_device_used, sizeof(emu_play_device_used),
                 "%s", device);
    }
    flip_log("emu: ALSA %s '%s': %s %u ch, %u Hz, period %lu, "
             "buffer %lu\n", what, device,
             snd_pcm_format_name(want.format), channels, rate,
             (unsigned long)period, (unsigned long)buffer);
    if (rate != FLIP_SAMPLE_RATE)
        flip_log("emu: WARNING ALSA %s rate %u Hz != DSP %u Hz: with "
                 "hw: this drifts pitch and fills/starves the ring; "
                 "plughw:/pipewire/default resample\n",
                 what, rate, FLIP_SAMPLE_RATE);
    return 0;
fail_close:
    snd_pcm_close(*pcm);
    *pcm = NULL;
fail:
    flip_log("emu: ALSA %s '%s' %s/%uch/%uHz failed at %s: %s (%d)\n",
             what, device, snd_pcm_format_name(want.format),
             want.channels, want.rate, stage, snd_strerror(err), err);
    if (err == -EBUSY)
        flip_log("emu: hint: device busy — PipeWire probably owns "
                 "the card; use --input-device pipewire (and set "
                 "the Pocket AMP as default source in wpctl), or "
                 "stop PipeWire grabbing it\n");
    if (err == -ENODEV || err == -ENOENT)
        flip_log("emu: hint: no such %s device — arecord -l / "
                 "aplay -l show cards/devices (a card can be "
                 "playback-only on dev 0; try plughw:CARD,1)\n",
                 what);
    return strcmp(stage, "open") == 0 ? -2 : -1;
}

static int emu_alsa_open_device(snd_pcm_t **pcm, const char *device,
                                snd_pcm_stream_t stream)
{
    /* Negotiation ladder: native first, then the rates/formats USB
     * pedalboards actually offer. Capture converts S24/S32/mono in
     * emu_cap_read(); playback write path is S16 stereo only. */
    static const emu_alsa_try_t cap_tries[] = {
        { SND_PCM_FORMAT_S16_LE, 2, FLIP_SAMPLE_RATE },
        { SND_PCM_FORMAT_S16_LE, 2, 48000 },
        { SND_PCM_FORMAT_S16_LE, 2, 44100 },
        { SND_PCM_FORMAT_S16_LE, 1, 48000 },
        { SND_PCM_FORMAT_S16_LE, 1, 44100 },
        { SND_PCM_FORMAT_S24_LE, 2, 48000 },
        { SND_PCM_FORMAT_S32_LE, 2, 48000 },
        { SND_PCM_FORMAT_S24_3LE, 2, 48000 },
    };
    static const emu_alsa_try_t play_tries[] = {
        { SND_PCM_FORMAT_S16_LE, 2, FLIP_SAMPLE_RATE },
        { SND_PCM_FORMAT_S16_LE, 2, 48000 },
        { SND_PCM_FORMAT_S16_LE, 2, 44100 },
    };
    const emu_alsa_try_t *tries =
        stream == SND_PCM_STREAM_CAPTURE ? cap_tries : play_tries;
    size_t n = stream == SND_PCM_STREAM_CAPTURE
                   ? sizeof(cap_tries) / sizeof(cap_tries[0])
                   : sizeof(play_tries) / sizeof(play_tries[0]);
    for (size_t i = 0; i < n; i++) {
        int rc = emu_alsa_try(pcm, device, stream, tries[i]);
        if (rc == 0) return 0;
        if (rc == -2) break; /* open failed: format ladder won't help */
    }
    return -1;
}

/* Requested device first; on failure fall back through the
 * PipeWire/Pulse ALSA plugins before giving up to tone/silence.
 * Direct hw:/plughw: commonly fails EBUSY while PipeWire owns the
 * card (CachyOS), and 'pipewire' is the way in then — but it routes
 * to the default source, so say so loudly. */
static int emu_alsa_open(snd_pcm_t **pcm, snd_pcm_stream_t stream)
{
    const char *device = stream == SND_PCM_STREAM_CAPTURE
                             ? emu_input_device : emu_output_device;
    const char *what = stream == SND_PCM_STREAM_CAPTURE
                           ? "capture" : "playback";
    if (emu_alsa_open_device(pcm, device, stream) == 0) return 0;
    static const char *fallbacks[] = { "pipewire", "pulse", "default" };
    for (size_t i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]);
         i++) {
        if (strcmp(device, fallbacks[i]) == 0) continue;
        flip_log("emu: ALSA %s '%s' failed, trying fallback '%s'\n",
                 what, device, fallbacks[i]);
        if (emu_alsa_open_device(pcm, fallbacks[i], stream) == 0) {
            flip_log("emu: WARNING %s is on fallback '%s', which "
                     "routes to the PipeWire default %s — set the "
                     "Pocket AMP as default with wpctl status / "
                     "wpctl set-default ID, and watch the live "
                     "meter\n", what, fallbacks[i],
                     stream == SND_PCM_STREAM_CAPTURE ? "source"
                                                      : "sink");
            return 0;
        }
    }
    flip_log("emu: ALSA %s: requested '%s' and fallbacks "
             "pipewire/pulse/default all failed. Checks: arecord -l ; "
             "aplay -l ; wpctl status ; pactl list short sources ; "
             "pw-record /tmp/di.wav && aplay /tmp/di.wav ; "
             "--list-audio-devices\n", what, device);
    return -1;
}

/* Read up to `frames` capture frames, decoded to stereo S16
 * (mono duplicated, S24/S32 shifted down). Returns frames read or
 * a negative ALSA error. */
static snd_pcm_sframes_t emu_cap_read(int16_t *inter, uint32_t frames)
{
    uint8_t raw[FLIP_BLOCK_SIZE * 2 * 4];
    if (frames > FLIP_BLOCK_SIZE) frames = FLIP_BLOCK_SIZE;
    snd_pcm_sframes_t got = snd_pcm_readi(emu_pcm_cap, raw, frames);
    if (got <= 0) return got;
    unsigned int bps = emu_cap_format == SND_PCM_FORMAT_S24_3LE ? 3
                       : emu_cap_format == SND_PCM_FORMAT_S16_LE ? 2
                                                                 : 4;
    for (snd_pcm_sframes_t i = 0; i < got; i++) {
        int16_t out[2] = { 0, 0 };
        for (unsigned int ch = 0; ch < emu_cap_channels && ch < 2;
             ch++) {
            const uint8_t *p = raw +
                ((size_t)i * emu_cap_channels + ch) * bps;
            int32_t v;
            if (bps == 2)
                v = (int16_t)(p[0] | ((uint16_t)p[1] << 8));
            else if (bps == 3)
                v = ((int32_t)(p[0] | (p[1] << 8) | (p[2] << 16))
                     << 8) >> 16;
            else
                v = (int32_t)(p[0] | (p[1] << 8) | (p[2] << 16) |
                              ((uint32_t)p[3] << 24)) >> 16;
            out[ch] = (int16_t)v;
        }
        if (emu_cap_channels == 1) out[1] = out[0];
        inter[i * 2] = out[0];
        inter[i * 2 + 1] = out[1];
    }
    return got;
}

#ifndef FLIP_EMU_NO_MAIN
/* --list-audio-devices: ALSA PCM names usable as --input-device /
 * --output-device, plus the PipeWire checks (CachyOS default). */
static int emu_list_audio_devices(void)
{
    void **hints = NULL;
    snd_lib_error_set_handler(emu_alsa_quiet);
    flip_log("emu: ALSA PCM devices (name [io] description):\n");
    if (snd_device_name_hint(-1, "pcm", &hints) == 0 && hints) {
        for (void **h = hints; *h; h++) {
            char *name = snd_device_name_get_hint(*h, "NAME");
            char *desc = snd_device_name_get_hint(*h, "DESC");
            char *ioid = snd_device_name_get_hint(*h, "IOID");
            if (name)
                flip_log("  %-28s [%s] %s\n", name,
                         ioid ? ioid : "in/out",
                         desc ? desc : "");
            free(name); free(desc); free(ioid);
        }
        snd_device_name_free_hint(hints);
    }
    flip_log("emu: shell checks: arecord -l ; aplay -l ; wpctl status ; "
             "pactl list short sources\n"
             "emu: record check: arecord -D plughw:CARD,DEV -f S16_LE "
             "-r 44100 -c 2 -d 5 /tmp/di.wav && aplay /tmp/di.wav\n"
             "emu: PipeWire check: pw-record /tmp/di.wav (Ctrl-C) && "
             "aplay /tmp/di.wav\n");
    return 0;
}
#endif /* FLIP_EMU_NO_MAIN */
#endif /* FLIP_HAVE_ALSA */

/* ---- Live input: capture thread -> ring -> main-loop pump ---- */
static flip_live_ring_t emu_live_ring;
static pthread_t emu_live_thread;
static atomic_bool emu_live_thread_run = false;
static bool emu_live_active = false; /* ring is the input source */
static uint64_t emu_live_started_ns = 0;
static uint64_t emu_live_watchdog_ns = 0;

/* Diagnostics, written by the producer thread, read after join. */
static uint32_t emu_live_peak_l = 0, emu_live_peak_r = 0; /* overall */
static uint32_t emu_live_int_peak_l = 0, emu_live_int_peak_r = 0;
static uint64_t emu_live_frames_in = 0;
static uint64_t emu_live_clipped = 0;
static uint32_t emu_live_silent_secs = 0;
static bool emu_live_silence_warned = false;
static int emu_live_auto_sel = 0; /* 0 left, 1 right */
static double emu_live_smooth_l = 0.0, emu_live_smooth_r = 0.0;
static uint64_t emu_live_meter_last_ns = 0;

static double emu_dbfs(uint32_t peak)
{
    if (peak == 0) return -99.0;
    return 20.0 * log10((double)peak / 32768.0);
}
static const char *emu_live_channel_name(void)
{
    switch (emu_live_channel) {
    case 0: return "left";
    case 1: return "right";
    case 2: return "stereo";
    default: return emu_live_auto_sel ? "auto(right)" : "auto(left)";
    }
}
static void emu_live_meter_log(bool final)
{
    flip_live_ring_stats_t st = flip_live_ring_stats(&emu_live_ring);
    uint32_t pl = final ? emu_live_peak_l : emu_live_int_peak_l;
    uint32_t pr = final ? emu_live_peak_r : emu_live_int_peak_r;
    char bar_l[11], bar_r[11];
    for (int i = 0; i < 10; i++) {
        bar_l[i] = emu_dbfs(pl) > -50.0 + 5.0 * i ? '#' : '-';
        bar_r[i] = emu_dbfs(pr) > -50.0 + 5.0 * i ? '#' : '-';
    }
    bar_l[10] = bar_r[10] = '\0';
    flip_log("emu: live %s in L [%s] %.1f dBFS (%u) R [%s] %.1f dBFS "
             "(%u) sel=%s gain %+.1f dB ring %u f underruns %llu "
             "dropped %llu clipped %llu\n",
             final ? "final" : "meter", bar_l, emu_dbfs(pl), pl,
             bar_r, emu_dbfs(pr), pr, emu_live_channel_name(),
             emu_live_gain_db, st.count,
             (unsigned long long)st.underruns,
             (unsigned long long)st.dropped,
             (unsigned long long)emu_live_clipped);
    if (!final) emu_live_int_peak_l = emu_live_int_peak_r = 0;
}

static int16_t emu_live_apply_gain(int32_t v)
{
    double g = pow(10.0, emu_live_gain_db / 20.0);
    double out = (double)v * g;
    if (out > 32767.0) { emu_live_clipped++; return 32767; }
    if (out < -32768.0) { emu_live_clipped++; return -32768; }
    return (int16_t)lrint(out);
}

static void emu_live_push_mapped(const int16_t *inter, uint32_t frames)
{
    int16_t mapped[FLIP_BLOCK_SIZE * 2];
    for (uint32_t base = 0; base < frames; base += FLIP_BLOCK_SIZE) {
        uint32_t n = frames - base;
        if (n > FLIP_BLOCK_SIZE) n = FLIP_BLOCK_SIZE;
        uint32_t block_peak_l = 0, block_peak_r = 0;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t al = (uint32_t)abs((int)inter[(base + i) * 2]);
            uint32_t ar = (uint32_t)abs((int)inter[(base + i) * 2 + 1]);
            if (al > block_peak_l) block_peak_l = al;
            if (ar > block_peak_r) block_peak_r = ar;
        }
        if (block_peak_l > emu_live_peak_l)
            emu_live_peak_l = block_peak_l;
        if (block_peak_r > emu_live_peak_r)
            emu_live_peak_r = block_peak_r;
        if (block_peak_l > emu_live_int_peak_l)
            emu_live_int_peak_l = block_peak_l;
        if (block_peak_r > emu_live_int_peak_r)
            emu_live_int_peak_r = block_peak_r;
        /* Auto: loudest channel wins, smoothed so a mono DI on
         * either side sticks instead of chattering per block. */
        emu_live_smooth_l = fmax((double)block_peak_l,
                                 emu_live_smooth_l * 0.98);
        emu_live_smooth_r = fmax((double)block_peak_r,
                                 emu_live_smooth_r * 0.98);
        if (emu_live_channel == 3 &&
            fmax(emu_live_smooth_l, emu_live_smooth_r) > 64.0)
            emu_live_auto_sel =
                emu_live_smooth_r > emu_live_smooth_l ? 1 : 0;
        for (uint32_t i = 0; i < n; i++) {
            int16_t l = inter[(base + i) * 2];
            int16_t r = inter[(base + i) * 2 + 1];
            if (emu_live_channel == 0 ||
                (emu_live_channel == 3 && emu_live_auto_sel == 0))
                r = l;
            else if (emu_live_channel == 1 ||
                     (emu_live_channel == 3 && emu_live_auto_sel == 1))
                l = r;
            mapped[i * 2] = emu_live_apply_gain(l);
            mapped[i * 2 + 1] = emu_live_apply_gain(r);
        }
        flip_live_ring_push(&emu_live_ring, mapped, n);
        emu_live_frames_in += n;
    }
    uint64_t now = emu_clock_ns();
    if (emu_live_meter_last_ns == 0) emu_live_meter_last_ns = now;
    double elapsed = (double)(now - emu_live_meter_last_ns) / 1e9;
    if (emu_live_meter_s > 0.0 && elapsed >= emu_live_meter_s) {
        uint32_t peak = emu_live_int_peak_l > emu_live_int_peak_r
                            ? emu_live_int_peak_l : emu_live_int_peak_r;
        emu_live_meter_log(false);
        emu_live_meter_last_ns = now;
        if (peak < 32) { /* below about -60 dBFS for a whole period */
            emu_live_silent_secs++;
            if (!emu_live_silence_warned &&
                emu_live_frames_in > FLIP_SAMPLE_RATE * 2u) {
                emu_live_silence_warned = true;
                flip_log("emu: WARNING live input is silent (peak "
                         "%.1f dBFS). 'default' on PipeWire is often "
                         "the wrong source (mic/muted), not your "
                         "pedalboard. Check: arecord -l ; wpctl "
                         "status ; pactl list short sources ; "
                         "pw-record /tmp/di.wav && aplay /tmp/di.wav. "
                         "Then pick the card explicitly, e.g. "
                         "--input-device plughw:CARD,DEV "
                         "--live-channel auto --live-gain 12\n",
                         emu_dbfs(peak));
            }
        } else {
            emu_live_silent_secs = 0;
        }
        if (peak > 30000)
            flip_log("emu: WARNING live input near clipping "
                     "(%.1f dBFS); lower interface gain or use "
                     "--live-gain -6\n", emu_dbfs(peak));
    }
}

#ifdef FLIP_HAVE_ALSA
static void *emu_live_capture_thread(void *arg)
{
    (void)arg;
    int16_t inter[FLIP_BLOCK_SIZE * 2];
    while (atomic_load(&emu_live_thread_run)) {
        int ready = snd_pcm_wait(emu_pcm_cap, 100);
        if (ready < 0) {
            if (snd_pcm_recover(emu_pcm_cap, ready, 1) < 0) break;
            continue;
        }
        if (ready == 0) continue;
        snd_pcm_sframes_t got = emu_cap_read(inter, FLIP_BLOCK_SIZE);
        if (got > 0) emu_live_push_mapped(inter, (uint32_t)got);
        else if (got < 0 && got != -EAGAIN &&
                 snd_pcm_recover(emu_pcm_cap, (int)got, 1) < 0)
            break;
    }
    return NULL;
}
#endif

/* --live-mock: loop a 16-bit PCM WAV (mono/stereo, native-ish rate;
 * no resampling, it is a smoke source) into the ring at real pace. */
static void *emu_live_mock_thread(void *arg)
{
    (void)arg;
    FILE *f = fopen(emu_live_mock, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = size > 44 ? malloc((size_t)size) : NULL;
    if (!raw || fread(raw, 1, (size_t)size, f) != (size_t)size) {
        free(raw); fclose(f); return NULL;
    }
    fclose(f);
    uint16_t channels = 0;
    const uint8_t *data = NULL;
    uint32_t data_len = 0;
    for (uint32_t off = 12; off + 8 <= (uint32_t)size; ) {
        uint32_t len = (uint32_t)raw[off + 4] |
                       ((uint32_t)raw[off + 5] << 8) |
                       ((uint32_t)raw[off + 6] << 16) |
                       ((uint32_t)raw[off + 7] << 24);
        if (off + 8 + len > (uint32_t)size) break;
        if (memcmp(raw + off, "fmt ", 4) == 0 && len >= 16)
            channels = (uint16_t)(raw[off + 10] | (raw[off + 11] << 8));
        else if (memcmp(raw + off, "data", 4) == 0) {
            data = raw + off + 8; data_len = len;
        }
        off += 8 + len + (len & 1u);
    }
    if (!data || (channels != 1 && channels != 2)) { free(raw); return NULL; }
    uint32_t frames = data_len / (2u * channels);
    uint32_t pos = 0;
    while (atomic_load(&emu_live_thread_run) && frames > 0) {
        int16_t inter[FLIP_BLOCK_SIZE * 2];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            const uint8_t *sp = data + (size_t)pos * 2u * channels;
            int16_t l = (int16_t)(sp[0] | ((uint16_t)sp[1] << 8));
            int16_t r = (int16_t)(channels == 2
                            ? (sp[2] | ((uint16_t)sp[3] << 8)) : (uint16_t)l);
            inter[i * 2] = l; inter[i * 2 + 1] = r;
            pos = (pos + 1) % frames;
        }
        emu_live_push_mapped(inter, FLIP_BLOCK_SIZE);
        struct timespec ts = { 0, (long)(1000000000ULL *
                               FLIP_BLOCK_SIZE / FLIP_SAMPLE_RATE) };
        nanosleep(&ts, NULL);
    }
    free(raw);
    return NULL;
}

static int emu_live_start(void)
{
    flip_live_ring_init(&emu_live_ring);
    emu_live_peak_l = emu_live_peak_r = 0;
    emu_live_int_peak_l = emu_live_int_peak_r = 0;
    emu_live_frames_in = 0;
    emu_live_clipped = 0;
    emu_live_silent_secs = 0;
    emu_live_silence_warned = false;
    emu_live_auto_sel = 0;
    emu_live_smooth_l = emu_live_smooth_r = 0.0;
    emu_live_meter_last_ns = 0;
    emu_live_started_ns = emu_clock_ns();
    emu_live_watchdog_ns = 0;
    atomic_store(&emu_live_thread_run, true);
    void *(*fn)(void *) = emu_live_mock ? emu_live_mock_thread : NULL;
#ifdef FLIP_HAVE_ALSA
    if (!fn) fn = emu_live_capture_thread;
#endif
    if (!fn || pthread_create(&emu_live_thread, NULL, fn, NULL) != 0) {
        atomic_store(&emu_live_thread_run, false);
        flip_live_ring_destroy(&emu_live_ring);
        return -1;
    }
    emu_live_active = true;
    return 0;
}

static void emu_live_stop(void)
{
    if (!emu_live_active) return;
    atomic_store(&emu_live_thread_run, false);
    pthread_join(emu_live_thread, NULL);
    emu_live_meter_log(true);
    {
        flip_live_ring_stats_t st = flip_live_ring_stats(&emu_live_ring);
        flip_log("emu: live stats pushed %llu popped %llu dropped %llu "
                 "underruns %llu ring %u frames (%.1f ms)\n",
                 (unsigned long long)st.pushed,
                 (unsigned long long)st.popped,
                 (unsigned long long)st.dropped,
                 (unsigned long long)st.underruns, st.count,
                 (double)st.count * 1000.0 / FLIP_SAMPLE_RATE);
        if (st.pushed == 0)
            flip_log("emu: WARNING live capture delivered ZERO frames: "
                     "wrong/muted source or device busy. Check "
                     "arecord -l, wpctl status, then "
                     "--input-device plughw:CARD,DEV\n");
        else if (emu_live_peak_l < 32 && emu_live_peak_r < 32)
            flip_log("emu: WARNING live capture ran but stayed silent "
                     "(both channels < -60 dBFS): wrong source, "
                     "muted input, or guitar not reaching this "
                     "device. Verify with pw-record /tmp/di.wav && "
                     "aplay /tmp/di.wav\n");
    }
    flip_live_ring_destroy(&emu_live_ring);
    emu_live_active = false;
}

int flip_audio_setup(flip_audio_cb_t cb, void *user_data,
                     uint32_t sample_rate, uint32_t block_size)
{
    /* Only the native rate/block are supported. Anything else is
     * rejected, never silently ignored (the pump runs at the native
     * rate/block, so accepting another would lie to the caller). */
    if (!cb || sample_rate != FLIP_SAMPLE_RATE ||
        block_size != FLIP_BLOCK_SIZE) return -1;
    if (emu_audio_running) return -1;
    emu_audio_cb = cb;
    emu_audio_user = user_data;
    return 0;
}

int flip_audio_start(void)
{
    if (!emu_audio_cb) return -1;   /* setup first */
    if (emu_audio_running) return -1;
    emu_audio_running = true;       /* logical state, even if silent */
#ifdef FLIP_HAVE_ALSA
    if (emu_no_audio) {
        flip_log("emu: audio disabled (--no-audio)\n");
        return 0;
    }
    if (emu_alsa_open(&emu_pcm_play, SND_PCM_STREAM_PLAYBACK) < 0) {
        flip_log("emu: no ALSA playback device '%s', continuing silent\n",
                 emu_output_device);
        emu_pcm_play = NULL;
        if (!emu_live) return 0; /* graceful fallback, never fatal */
        /* Live without playback still runs (mock/headless evidence);
         * the fixed-cadence pump consumes the ring. */
    }
    if (emu_live && !emu_live_mock &&
        emu_alsa_open(&emu_pcm_cap, SND_PCM_STREAM_CAPTURE) < 0) {
        emu_pcm_cap = NULL;
        emu_tone = true; /* Pedro's fallback: synthetic DI, never die */
        flip_log("emu: live capture '%s' failed, falling back to "
                 "synthetic DI riff (--tone)\n", emu_input_device);
    } else if (!emu_live &&
               emu_alsa_open(&emu_pcm_cap, SND_PCM_STREAM_CAPTURE) < 0) {
        flip_log("emu: no ALSA capture device, input is %s\n",
                 emu_tone ? "synthetic DI riff" : "silence");
        emu_pcm_cap = NULL;
    }
    if (emu_live && (emu_live_mock || emu_pcm_cap)) {
        if (emu_live_start() == 0) {
            flip_log("emu: LIVE pedalboard: %s -> ring %u frames -> "
                     "DSP -> %s (%u Hz, %u-frame blocks, channel %s, "
                     "gain %+.1f dB, meter %.1f s)\n",
                     emu_live_mock ? emu_live_mock : emu_input_device,
                     FLIP_LIVE_RING_FRAMES, emu_output_device,
                     FLIP_SAMPLE_RATE, FLIP_BLOCK_SIZE,
                     emu_live_channel_name(), emu_live_gain_db,
                     emu_live_meter_s);
            if (!emu_live_mock &&
                strcmp(emu_input_device, "default") == 0)
                flip_log("emu: NOTE input 'default' = PipeWire/ALSA "
                         "default source, often the mic, NOT your "
                         "pedalboard. Watch the live meter; if silent "
                         "run arecord -l / wpctl status and use "
                         "--input-device plughw:CARD,DEV\n");
        } else {
            emu_tone = true;
            flip_log("emu: live thread failed, synthetic DI fallback\n");
        }
    }
    flip_log("emu: ALSA audio running (%u Hz, %u-frame blocks)\n",
             FLIP_SAMPLE_RATE, FLIP_BLOCK_SIZE);
#else
    if (emu_live && emu_live_mock && emu_live_start() == 0)
        flip_log("emu: LIVE mock %s -> ring -> DSP (no ALSA build)\n",
                 emu_live_mock);
    else if (emu_live) {
        emu_tone = true;
        flip_log("emu: built without ALSA, live falls back to --tone\n");
    } else
        flip_log("emu: built without ALSA, continuing silent\n");
#endif
    return 0;
}

void flip_audio_stop(void)
{
    /* Idempotent; the callback setup is kept for a later start. */
    emu_audio_running = false;
    emu_live_stop();
#ifdef FLIP_HAVE_ALSA
    if (emu_pcm_play) { snd_pcm_close(emu_pcm_play); emu_pcm_play = NULL; }
    if (emu_pcm_cap)  { snd_pcm_close(emu_pcm_cap);  emu_pcm_cap = NULL; }
#endif
}

/* Synthetic DI riff for --tone: decaying plucked notes, mono. */
static int16_t emu_tone_sample(void)
{
    static const double notes[] = { 82.4, 82.4, 98.0, 110.0,
                                    82.4, 82.4, 123.5, 146.8 };
    uint64_t n = emu_tone_n;
    uint64_t per_note = FLIP_SAMPLE_RATE / 4;
    double freq = notes[(n / per_note) % 8];
    double t = (double)(n % per_note) / FLIP_SAMPLE_RATE;
    double env = exp(-t * 9.0);
    double v = sin(2.0 * 3.141592653589793 * freq * t) * 0.7 +
               sin(4.0 * 3.141592653589793 * freq * t) * 0.25;
    emu_tone_n = n + 1;
    return (int16_t)(v * env * 20000.0);
}

/* One deterministic audio block: capture/tone/silence in, callback,
 * hash the output. Returns interleaved output in inter[]. */
static void emu_audio_block(int16_t *inter)
{
    int16_t in_l[FLIP_BLOCK_SIZE], in_r[FLIP_BLOCK_SIZE];
    int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
    bool have_input = false;
    if (emu_live_active) {
        /* Live: exactly one DSP block from the ring, or silence on
         * underrun (counted) — never tone mixed under the guitar. */
        if (flip_live_ring_pop(&emu_live_ring, inter, FLIP_BLOCK_SIZE)) {
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                in_l[i] = inter[i * 2];
                in_r[i] = inter[i * 2 + 1];
            }
            have_input = true;
        } else {
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                in_l[i] = in_r[i] = 0;
            have_input = true; /* silence, not fallback */
        }
    }
#ifdef FLIP_HAVE_ALSA
    if (!have_input && emu_pcm_cap) {
        snd_pcm_sframes_t avail = snd_pcm_avail_update(emu_pcm_cap);
        if (avail < 0) {
            /* Overrun/error: recover instead of wedging forever. */
            if (snd_pcm_recover(emu_pcm_cap, (int)avail, 1) == 0)
                avail = snd_pcm_avail_update(emu_pcm_cap);
        }
        if (avail >= (snd_pcm_sframes_t)FLIP_BLOCK_SIZE) {
            snd_pcm_sframes_t got = emu_cap_read(inter,
                                                 FLIP_BLOCK_SIZE);
            if (got == (snd_pcm_sframes_t)FLIP_BLOCK_SIZE) {
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                    in_l[i] = inter[i * 2];
                    in_r[i] = inter[i * 2 + 1];
                }
                have_input = true;
            } else if (got < 0 && got != -EAGAIN) {
                snd_pcm_recover(emu_pcm_cap, (int)got, 1);
            }
            /* Partial capture is dropped: the block falls back to
             * tone/silence, never a half-stale buffer. */
        }
    }
#endif
    if (!have_input) {
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            int16_t v = emu_tone ? emu_tone_sample() : 0;
            in_l[i] = v;
            in_r[i] = v;
        }
    }
    emu_audio_cb(in_l, in_r, out_l, out_r, FLIP_BLOCK_SIZE,
                 emu_audio_user);
    for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
        inter[i * 2] = out_l[i];
        inter[i * 2 + 1] = out_r[i];
        emu_audio_hash ^= (uint16_t)out_l[i];
        emu_audio_hash *= 16777619u;
        emu_audio_hash ^= (uint16_t)out_r[i];
        emu_audio_hash *= 16777619u;
    }
    emu_audio_blocks++;
}

/* Pump audio from the main loop. With a playback device, process
 * blocks while it has room (partial writes are completed, underrun
 * recovered). Without one (headless/no device), pump a fixed number
 * of blocks per call so headless audio is deterministic and the
 * callback actually runs. No threads, never blocks. */
static void emu_audio_pump(void)
{
    if (!emu_audio_cb || !emu_audio_running) return;
    if (emu_live_active && !emu_live_mock) {
        uint64_t now = emu_clock_ns();
        flip_live_ring_stats_t st = flip_live_ring_stats(&emu_live_ring);
        if (st.pushed == 0 && emu_live_started_ns != 0 &&
            now - emu_live_started_ns > 2000000000ULL &&
            now - emu_live_watchdog_ns > 5000000000ULL) {
            emu_live_watchdog_ns = now;
            flip_log("emu: WARNING live capture '%s' delivered no "
                     "frames yet. Wrong/muted PipeWire source? "
                     "arecord -l ; wpctl status ; pw-record "
                     "/tmp/di.wav && aplay /tmp/di.wav ; then "
                     "--input-device plughw:CARD,DEV\n",
                     emu_input_device);
        } else if (st.pushed > 0 && st.underruns > st.popped / 4 + 100 &&
                   now - emu_live_watchdog_ns > 5000000000ULL) {
            emu_live_watchdog_ns = now;
            flip_log("emu: WARNING live underruns %llu (capture slower "
                     "than playback; rate mismatch or wrong device?)\n",
                     (unsigned long long)st.underruns);
        }
    }
#ifdef FLIP_HAVE_ALSA
    if (emu_pcm_play) {
        int16_t inter[FLIP_BLOCK_SIZE * 2];
        for (int guard = 0; guard < 64; guard++) {
            snd_pcm_sframes_t avail = snd_pcm_avail_update(emu_pcm_play);
            if (avail < 0) {
                if (snd_pcm_recover(emu_pcm_play, (int)avail, 1) < 0)
                    return;
                continue;
            }
            if (avail < (snd_pcm_sframes_t)FLIP_BLOCK_SIZE) return;
            emu_audio_block(inter);
            /* Complete partial writes; recover once on underrun. */
            snd_pcm_uframes_t done = 0;
            bool recovered = false;
            while (done < FLIP_BLOCK_SIZE) {
                snd_pcm_sframes_t w = snd_pcm_writei(
                    emu_pcm_play, inter + done * 2,
                    FLIP_BLOCK_SIZE - done);
                if (w > 0) { done += (snd_pcm_uframes_t)w; continue; }
                if (w == -EAGAIN) return; /* retry next pump */
                if (!recovered &&
                    snd_pcm_recover(emu_pcm_play, (int)w, 1) == 0) {
                    recovered = true;
                    continue;
                }
                return;
            }
        }
        return;
    }
#endif
    /* Silent/headless: fixed cadence, deterministic. */
    {
        int16_t inter[FLIP_BLOCK_SIZE * 2];
        for (int i = 0; i < 23; i++) emu_audio_block(inter);
    }
}

uint32_t flip_hal_read_volume_pct(void)
{
    return emu_volume_pct;
}

uint32_t flip_hal_read_buttons(void)
{
    uint32_t b = emu_buttons | emu_buttons_latched;
    emu_buttons_latched = 0;
    return b;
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
    if (w == 0 || h == 0) return 0;    /* empty rect: no-op */
    if (!pixels) return -1;
    if (x >= FLIP_LCD_WIDTH || y >= FLIP_LCD_HEIGHT) return -1;
    uint16_t src_w = w;        /* source stride survives clipping */
    if ((uint32_t)x + w > FLIP_LCD_WIDTH)  w = FLIP_LCD_WIDTH - x;
    if ((uint32_t)y + h > FLIP_LCD_HEIGHT) h = FLIP_LCD_HEIGHT - y;

    for (uint16_t row = 0; row < h; row++) {
        for (uint16_t col = 0; col < w; col++) {
            uint16_t c565 = pixels[(uint32_t)row * src_w + col];
            emu_xpix[(y + row) * FLIP_LCD_WIDTH + (x + col)] =
                (uint32_t)rgb565_to_xpixel(c565);
        }
    }
    return 0;
}

int flip_lcd_clear(flip_color_t color)
{
    uint32_t total = FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT;
    unsigned long xp = rgb565_to_xpixel(color);
    for (uint32_t i = 0; i < total; i++) {
        emu_xpix[i] = (uint32_t)xp;
    }
    return 0;
}

int flip_lcd_backlight(uint32_t pct)
{
    if (pct > 100) return -1;
    return 0;
}

/* Flash */
int flip_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (addr > FLIP_FLASH_SIZE) return -1;
    if (len == 0) return 0;             /* no-op, NULL buf allowed */
    if (!buf) return -1;
    if (len > FLIP_FLASH_SIZE - addr) return -1;
    memcpy(buf, emu_flash + addr, len);
    return 0;
}

int flip_flash_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    if (addr > FLIP_FLASH_SIZE) return -1;
    if (len == 0) return 0;             /* no-op, NULL buf allowed */
    if (!buf) return -1;
    if (len > FLIP_FLASH_SIZE - addr) return -1;
    /* NOR page program: one call never crosses a page boundary.
     * Real parts wrap or fault there; callers chunk at
     * FLIP_FLASH_PAGE, which is portable across parts. */
    if (len > FLIP_FLASH_PAGE - (addr % FLIP_FLASH_PAGE)) return -1;
    /* Calibration fence: runtime writes only in the journal. */
    if (addr < FLIP_FLASH_WRITABLE_BASE ||
        addr + len > FLIP_FLASH_WRITABLE_END) return -1;
    for (uint32_t i = 0; i < len; i++) {
        emu_flash[addr + i] &= buf[i];  /* 1->0 only, no erase */
    }
    return 0;
}

int flip_flash_erase_sector(uint32_t addr)
{
    if (addr % FLIP_FLASH_SECTOR != 0 ||
        addr > FLIP_FLASH_SIZE - FLIP_FLASH_SECTOR ||
        addr < FLIP_FLASH_WRITABLE_BASE ||
        addr + FLIP_FLASH_SECTOR > FLIP_FLASH_WRITABLE_END) {
        return -1;
    }
    memset(emu_flash + addr, 0xFF, FLIP_FLASH_SECTOR);
    return 0;
}

/* Time */
uint32_t flip_hal_ms(void)
{
    if (emu_virtual_clock)
        return (uint32_t)(emu_virtual_ns / 1000000ULL);
    if (emu_start_ns == 0) return 0;
    return (uint32_t)((emu_clock_ns() - emu_start_ns) / 1000000ULL);
}

uint32_t flip_hal_us(void)
{
    if (emu_virtual_clock)
        return (uint32_t)(emu_virtual_ns / 1000ULL);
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
    if (!fmt) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fflush(stdout);
}

void flip_log_hex(const uint8_t *data, uint32_t len)
{
    if (!data) return;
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
    uint32_t before = emu_buttons;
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
        case XK_Return:
        case XK_KP_Enter:
                          emu_buttons = pressed ? (emu_buttons | FLIP_BTN_PUSH)
                                                  : (emu_buttons & ~FLIP_BTN_PUSH); break;
        /* Encoder keys step on press only: press+release used to
         * count two steps per tap. */
        case XK_Up:       if (pressed) emu_encoder_add(1); break;
        case XK_Down:     if (pressed) emu_encoder_add(-1); break;
        default: break;
    }
    if (pressed) emu_buttons_latched |= emu_buttons & ~before;
}

/* Draw the labeled front panel below the LCD from the same pure
 * geometry the hit test uses; held buttons invert. */
static void emu_draw_panel(void)
{
    if (!emu_dpy || !emu_win || !emu_gc) return;
    int win_w = FLIP_LCD_WIDTH * emu_scale;
    int win_h = FLIP_LCD_HEIGHT * emu_scale + FLIP_EMU_PANEL_HEIGHT;
    int screen = DefaultScreen(emu_dpy);
    XSetForeground(emu_dpy, emu_gc, BlackPixel(emu_dpy, screen));
    XFillRectangle(emu_dpy, emu_win, emu_gc, 0,
                   FLIP_LCD_HEIGHT * emu_scale,
                   (unsigned)win_w, FLIP_EMU_PANEL_HEIGHT);
    for (int i = 0; i < FLIP_EMU_PANEL_REGIONS; i++) {
        flip_emu_panel_region_t r;
        if (flip_emu_panel_region(i, win_w, win_h, &r) != 0) continue;
        bool held = r.button != 0 && (emu_buttons & r.button) != 0;
        XSetForeground(emu_dpy, emu_gc,
                       held ? WhitePixel(emu_dpy, screen)
                            : BlackPixel(emu_dpy, screen));
        XFillRectangle(emu_dpy, emu_win, emu_gc, r.x, r.y,
                       (unsigned)r.w, (unsigned)r.h);
        XSetForeground(emu_dpy, emu_gc,
                       held ? BlackPixel(emu_dpy, screen)
                            : WhitePixel(emu_dpy, screen));
        XDrawRectangle(emu_dpy, emu_win, emu_gc, r.x, r.y,
                       (unsigned)(r.w - 1), (unsigned)(r.h - 1));
        static int char_w = 0; /* default font, queried once */
        if (char_w == 0) {
            XFontStruct *fs =
                XQueryFont(emu_dpy, XGContextFromGC(emu_gc));
            char_w = fs ? XTextWidth(fs, "M", 1) : 6;
            if (fs) XFreeFontInfo(NULL, fs, 1);
        }
        int tw = char_w * (int)strlen(r.label);
        XDrawString(emu_dpy, emu_win, emu_gc,
                    r.x + (r.w - tw) / 2, r.y + r.h / 2 + 4,
                    r.label, (int)strlen(r.label));
    }
}

static void emu_pump_events(void)
{
    int win_w = FLIP_LCD_WIDTH * emu_scale;
    int win_h = FLIP_LCD_HEIGHT * emu_scale + FLIP_EMU_PANEL_HEIGHT;
    while (XPending(emu_dpy)) {
        XEvent ev;
        XNextEvent(emu_dpy, &ev);
        switch (ev.type) {
            case KeyPress:
            case KeyRelease: {
                /* X autorepeat sends Release+Press pairs while a
                 * key is held; without filtering, long-press never
                 * fires and short actions repeat. Drop the pair. */
                if (ev.type == KeyRelease && XPending(emu_dpy)) {
                    XEvent next;
                    XPeekEvent(emu_dpy, &next);
                    if (next.type == KeyPress &&
                        next.xkey.keycode == ev.xkey.keycode &&
                        next.xkey.time == ev.xkey.time) {
                        XNextEvent(emu_dpy, &next);
                        break;
                    }
                }
                KeySym ks = XLookupKeysym(&ev.xkey, 0);
                emu_handle_key(ks, ev.type == KeyPress);
            } break;
            case ButtonPress: {
                const flip_emu_panel_region_t *r =
                    flip_emu_panel_hit(ev.xbutton.x, ev.xbutton.y,
                                       win_w, win_h);
                if (r && r->button != 0) {
                    emu_mouse_button = r->button;
                    emu_buttons |= r->button;
                    emu_buttons_latched |= r->button;
                } else if (r) {
                    emu_encoder_add(r->detents); /* click = 1 detent */
                }
            } break;
            case ButtonRelease:
                /* Release clears the mouse-held button wherever the
                 * pointer ended up; a stuck panel button is worse
                 * than releasing a keyboard-held one. */
                emu_buttons &= ~emu_mouse_button;
                emu_mouse_button = 0;
                break;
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

#ifndef FLIP_EMU_NO_MAIN
static void emu_audio_adapter(const int16_t *in_l, const int16_t *in_r,
                              int16_t *out_l, int16_t *out_r,
                              uint32_t nframes, void *user_data)
{
    (void)user_data;
    flip_app_process_block(in_l, in_r, out_l, out_r, nframes);
}

static int emu_dump_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", FLIP_LCD_WIDTH, FLIP_LCD_HEIGHT);
    for (uint32_t i = 0; i < FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT; i++) {
        uint32_t px = emu_xpix[i];
        uint8_t rgb[3] = { (uint8_t)(px >> 16), (uint8_t)(px >> 8),
                           (uint8_t)px };
        if (fwrite(rgb, 1, 3, f) != 3) { fclose(f); return -1; }
    }
    if (fclose(f) != 0) return -1;
    return 0;
}
#endif /* FLIP_EMU_NO_MAIN */

/* Main loop (HAL contract): pump input/audio, run one app iteration
 * per UI frame (~60 fps windowed, every iteration headless), push
 * the framebuffer, until Esc/window close, the app asks to exit
 * (flip_app_main_iter < 0), or the --frames limit is reached. */
/* USB: the host emulator has no cable/host model, so the honest
 * state is OFF and polling is a no-op. Enumeration is proven by
 * running the chip binary in the Pocket AMP emulator instead
 * (emulator/tools/flipside-usb-check.py). */
flip_usb_state_t flip_hal_usb_state(void) { return FLIP_USB_OFF; }
/* No fatal vectors in the host emulator: no crash record. */
bool flip_hal_last_crash(flip_crash_info_t *out)
{
    (void)out;
    return false;
}
void flip_hal_usb_poll(void) { }
bool flip_hal_usb_needs_service(void) { return false; }

int flip_hal_run(void)
{
    if (!emu_initialized) return -1; /* init first: contract */
    uint32_t last_ms = flip_hal_ms();
    uint32_t frames = 0;
    while (emu_running) {
        if (!emu_headless && emu_dpy) emu_pump_events();
        emu_audio_pump();
        flip_hal_usb_poll();

        uint32_t now_ms = flip_hal_ms();
        if (emu_headless || now_ms - last_ms >= 16) { /* ~60 fps UI */
            last_ms = now_ms;
            frames++;

            if (flip_app_main_iter() < 0)
                emu_running = false;

            /* Push framebuffer to screen */
            if (emu_dpy && emu_ximg && emu_win) {
                emu_blit_scaled();
                XPutImage(emu_dpy, emu_win, emu_gc, emu_ximg,
                          0, 0, 0, 0, FLIP_LCD_WIDTH * emu_scale,
                          FLIP_LCD_HEIGHT * emu_scale);
                emu_draw_panel();
                XFlush(emu_dpy);
            }
        }

        if (emu_max_frames != 0 && frames >= emu_max_frames)
            emu_running = false;

        struct timespec ts = {0, 1000000L}; /* 1 ms */
        nanosleep(&ts, NULL);
    }
    return 0;
}

/* Emulator-only test hooks (not part of the HAL contract): force
 * headless mode and probe the framebuffer from contract tests. */
void flip_emu_set_headless(bool headless)
{
    emu_headless = headless;
}

void flip_emu_set_flash_persistent(bool persistent)
{
    emu_flash_persistent = persistent;
}

uint32_t flip_emu_lcd_pixel(uint16_t x, uint16_t y)
{
    if (x >= FLIP_LCD_WIDTH || y >= FLIP_LCD_HEIGHT) return 0;
    return emu_xpix[y * FLIP_LCD_WIDTH + x];
}

void flip_emu_inject_buttons(uint32_t mask)
{
    emu_buttons = mask & EMU_BTN_KNOWN; /* unknown bits never pass */
}

void flip_emu_inject_encoder(int32_t delta)
{
    emu_encoder_add(delta);
}

void flip_emu_set_virtual_clock(bool enabled)
{
    emu_virtual_clock = enabled;
}

void flip_emu_advance_ms(uint32_t ms)
{
    emu_virtual_ns += (uint64_t)ms * 1000000ULL;
}

/* Scripted gestures (see flip_emu.h): original implementation.
 * One frame = set input state, run the real app iteration, then
 * advance the virtual clock; the press frame therefore carries the
 * gesture start timestamp and held frames sample every step. */
static bool emu_gesture_button_ok(uint32_t button)
{
    return button != 0 && (button & (button - 1u)) == 0 &&
           (button & EMU_BTN_KNOWN) == button;
}

static int emu_gesture_frame(uint32_t buttons, uint32_t advance_ms)
{
    emu_buttons = buttons & EMU_BTN_KNOWN;
    int rc = flip_app_main_iter();
    flip_emu_advance_ms(advance_ms);
    return rc < 0 ? -1 : 0;
}

int flip_emu_gesture_tap(uint32_t button)
{
    if (!emu_initialized || !emu_gesture_button_ok(button)) return -1;
    emu_virtual_clock = true;
    uint32_t base = emu_buttons & ~button;
    int rc = emu_gesture_frame(base | button, FLIP_EMU_GESTURE_TAP_MS);
    if (emu_gesture_frame(base, FLIP_EMU_GESTURE_TAP_MS) < 0) rc = -1;
    return rc;
}

int flip_emu_gesture_hold(uint32_t button, uint32_t duration_ms)
{
    if (!emu_initialized || !emu_gesture_button_ok(button) ||
        duration_ms == 0 || duration_ms > 60000u)
        return -1;
    emu_virtual_clock = true;
    uint32_t base = emu_buttons & ~button;
    int rc = emu_gesture_frame(base | button, 0); /* press edge at t0 */
    uint32_t elapsed = 0;
    while (elapsed < duration_ms) {
        uint32_t step = duration_ms - elapsed;
        if (step > FLIP_EMU_GESTURE_STEP_MS)
            step = FLIP_EMU_GESTURE_STEP_MS;
        flip_emu_advance_ms(step);
        if (emu_gesture_frame(base | button, 0) < 0) rc = -1;
        elapsed += step;
    }
    /* Release frame at t0 + duration_ms; clock not advanced past it,
     * so flip_hal_ms() after a hold reads exactly start + duration. */
    if (emu_gesture_frame(base, 0) < 0) rc = -1;
    return rc;
}

int flip_emu_gesture_encoder(int32_t detents)
{
    if (!emu_initialized || detents == 0 ||
        detents > 10000 || detents < -10000)
        return -1;
    emu_virtual_clock = true;
    int32_t step = detents > 0 ? 1 : -1;
    uint32_t count = (uint32_t)(detents > 0 ? detents : -detents);
    int rc = 0;
    for (uint32_t i = 0; i < count; i++) {
        emu_encoder_add(step); /* one detent per frame, uncoalesced */
        if (emu_gesture_frame(emu_buttons, FLIP_EMU_GESTURE_STEP_MS) < 0)
            rc = -1;
    }
    return rc;
}

/* Front-panel geometry (see flip_emu.h): nine equal cells across
 * the strip below the LCD, inset so gaps between regions are dead
 * zones. Pure function of window size; no X11 types involved. */
static const struct { const char *label; uint32_t button; int32_t detents; }
emu_panel_controls[FLIP_EMU_PANEL_REGIONS] = {
    { "HOME", FLIP_BTN_HOME, 0 },  { "PARA", FLIP_BTN_PARA, 0 },
    { "VOL-", FLIP_BTN_MINUS, 0 }, { "VOL+", FLIP_BTN_PLUS, 0 },
    { "LEFT", FLIP_BTN_LEFT, 0 },  { "RIGHT", FLIP_BTN_RIGHT, 0 },
    { "PUSH", FLIP_BTN_PUSH, 0 },
    { "ENC-", 0, -1 },             { "ENC+", 0, 1 },
};

int flip_emu_panel_region(int idx, int win_w, int win_h,
                          flip_emu_panel_region_t *out)
{
    if (!out || idx < 0 || idx >= FLIP_EMU_PANEL_REGIONS ||
        win_w < FLIP_EMU_PANEL_REGIONS * 16 ||
        win_h <= FLIP_EMU_PANEL_HEIGHT)
        return -1;
    int cell = win_w / FLIP_EMU_PANEL_REGIONS;
    out->label = emu_panel_controls[idx].label;
    out->button = emu_panel_controls[idx].button;
    out->detents = emu_panel_controls[idx].detents;
    out->x = idx * cell + 6;
    out->y = win_h - FLIP_EMU_PANEL_HEIGHT + 12;
    out->w = cell - 12;
    out->h = FLIP_EMU_PANEL_HEIGHT - 24;
    return 0;
}

const flip_emu_panel_region_t *flip_emu_panel_hit(int x, int y,
                                                  int win_w, int win_h)
{
    /* Single-threaded emulator: one scratch region, valid until
     * the next hit/region call. Callers copy what they keep. */
    static flip_emu_panel_region_t hit;
    if (x < 0 || y < 0 || x >= win_w || y >= win_h) return NULL;
    for (int i = 0; i < FLIP_EMU_PANEL_REGIONS; i++) {
        if (flip_emu_panel_region(i, win_w, win_h, &hit) != 0)
            return NULL;
        if (x >= hit.x && x < hit.x + hit.w &&
            y >= hit.y && y < hit.y + hit.h)
            return &hit;
    }
    return NULL; /* LCD area or gap between regions */
}

/* Pump exactly n silent/headless blocks (test hook): the same code
 * path flip_hal_run uses without a playback device. No-op unless
 * audio is set up and running. Returns blocks pumped. */
void flip_emu_inject_volume_pct(uint32_t pct)
{
    emu_volume_pct = pct > 1000 ? 1000 : pct;
}

void flip_emu_inject_adc(uint32_t channel, uint32_t value)
{
    if (channel < 4) emu_adc[channel] = value > 4095 ? 4095 : value;
}

void flip_emu_set_tone(bool enabled)
{
    emu_tone = enabled;
}

uint32_t flip_emu_pump_audio(uint32_t blocks)
{
    if (!emu_audio_cb || !emu_audio_running) return 0;
    int16_t inter[FLIP_BLOCK_SIZE * 2];
    for (uint32_t i = 0; i < blocks; i++) emu_audio_block(inter);
    return blocks;
}

uint32_t flip_emu_audio_hash(void)
{
    return emu_audio_hash;
}

uint64_t flip_emu_audio_blocks(void)
{
    return emu_audio_blocks;
}

uint32_t flip_emu_frame_hash(void)
{
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT; i++) {
        hash ^= emu_xpix[i] & 0xFFFFFFu;
        hash *= 16777619u;
    }
    return hash;
}


#ifndef FLIP_EMU_NO_MAIN
/* ---- DI audition render (original implementation) ----
 * Feed a DI capture (16-bit PCM WAV, mono or stereo, any rate)
 * through the real app chain offline and write a stereo WAV.
 * Deterministic: same input + preset => byte-identical output,
 * so tone changes can be regression-compared by hash. Linear
 * resampling to the native rate; 1 s tail for delay/reverb. */
static uint32_t emu_rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t emu_rd16le(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static void emu_wr32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void emu_wr16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

static int emu_render_di(const char *in_path, const char *out_path,
                         int preset)
{
    FILE *f = fopen(in_path, "rb");
    if (!f) { fprintf(stderr, "emu: cannot open DI %s\n", in_path); return 1; }
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize < 44 || fsize > 256L * 1024 * 1024) {
        fprintf(stderr, "emu: DI file size unreasonable\n");
        fclose(f); return 1;
    }
    uint8_t *raw = malloc((size_t)fsize);
    if (!raw || fread(raw, 1, (size_t)fsize, f) != (size_t)fsize) {
        fprintf(stderr, "emu: cannot read DI\n");
        free(raw); fclose(f); return 1;
    }
    fclose(f);
    if (memcmp(raw, "RIFF", 4) != 0 || memcmp(raw + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "emu: DI is not a WAV file\n");
        free(raw); return 1;
    }
    uint16_t channels = 0, bits = 0, fmt = 0;
    uint32_t rate = 0;
    const uint8_t *data = NULL;
    uint32_t data_len = 0;
    for (uint32_t off = 12; off + 8 <= (uint32_t)fsize; ) {
        uint32_t len = emu_rd32le(raw + off + 4);
        if (off + 8 + len > (uint32_t)fsize) break;
        if (memcmp(raw + off, "fmt ", 4) == 0 && len >= 16) {
            fmt = emu_rd16le(raw + off + 8);
            channels = emu_rd16le(raw + off + 10);
            rate = emu_rd32le(raw + off + 12);
            bits = emu_rd16le(raw + off + 22);
        } else if (memcmp(raw + off, "data", 4) == 0) {
            data = raw + off + 8;
            data_len = len;
        }
        off += 8 + len + (len & 1u);
    }
    if (fmt != 1 || bits != 16 || (channels != 1 && channels != 2) ||
        rate < 4000 || rate > 384000 || !data) {
        fprintf(stderr, "emu: DI must be 16-bit PCM mono/stereo WAV\n");
        free(raw); return 1;
    }
    uint32_t in_frames = data_len / (2u * channels);
    uint64_t out_frames64 = (uint64_t)in_frames * FLIP_SAMPLE_RATE / rate
                            + FLIP_SAMPLE_RATE; /* + 1 s tail */
    if (out_frames64 > 60ull * 60 * FLIP_SAMPLE_RATE) {
        fprintf(stderr, "emu: DI too long\n");
        free(raw); return 1;
    }
    uint32_t out_frames = (uint32_t)out_frames64;
    int16_t *out = calloc((size_t)out_frames * 2, sizeof(int16_t));
    if (!out) { free(raw); return 1; }

    emu_headless = true;
    if (flip_hal_init() < 0) { free(raw); free(out); return 1; }
    flip_app_init();
    if (preset >= 0) flip_app_load_preset((uint8_t)preset);

    uint32_t hash = 2166136261u;
    int32_t peak = 0;
    double sumsq = 0.0;
    for (uint32_t base = 0; base < out_frames; base += FLIP_BLOCK_SIZE) {
        int16_t in_l[FLIP_BLOCK_SIZE], in_r[FLIP_BLOCK_SIZE];
        int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            uint64_t pos = (uint64_t)(base + i) * rate / FLIP_SAMPLE_RATE;
            int16_t v = 0;
            if (pos < in_frames) {
                const uint8_t *sp = data + pos * 2u * channels;
                v = (int16_t)emu_rd16le(sp);
                if (channels == 2)
                    v = (int16_t)(((int32_t)v +
                                   (int16_t)emu_rd16le(sp + 2)) / 2);
            }
            in_l[i] = v;
            in_r[i] = v;
        }
        flip_app_process_block(in_l, in_r, out_l, out_r, FLIP_BLOCK_SIZE);
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE && base + i < out_frames;
             i++) {
            out[(base + i) * 2] = out_l[i];
            out[(base + i) * 2 + 1] = out_r[i];
            hash ^= (uint16_t)out_l[i]; hash *= 16777619u;
            hash ^= (uint16_t)out_r[i]; hash *= 16777619u;
            int32_t a = out_l[i] < 0 ? -(int32_t)out_l[i] : out_l[i];
            if (a > peak) peak = a;
            sumsq += (double)out_l[i] * out_l[i];
        }
    }
    flip_hal_deinit();
    free(raw);

    FILE *o = fopen(out_path, "wb");
    if (!o) { fprintf(stderr, "emu: cannot write %s\n", out_path);
              free(out); return 1; }
    uint8_t hdr[44];
    uint32_t data_bytes = out_frames * 4u;
    memcpy(hdr, "RIFF", 4); emu_wr32le(hdr + 4, 36 + data_bytes);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    emu_wr32le(hdr + 16, 16); emu_wr16le(hdr + 20, 1);
    emu_wr16le(hdr + 22, 2); emu_wr32le(hdr + 24, FLIP_SAMPLE_RATE);
    emu_wr32le(hdr + 28, FLIP_SAMPLE_RATE * 4u);
    emu_wr16le(hdr + 32, 4); emu_wr16le(hdr + 34, 16);
    memcpy(hdr + 36, "data", 4); emu_wr32le(hdr + 40, data_bytes);
    bool ok = fwrite(hdr, 1, 44, o) == 44 &&
              fwrite(out, 2, (size_t)out_frames * 2, o) ==
                  (size_t)out_frames * 2;
    if (fclose(o) != 0) ok = false;
    free(out);
    if (!ok) { fprintf(stderr, "emu: render write failed\n"); return 1; }
    double rms = out_frames ? sqrt(sumsq / out_frames) : 0.0;
    printf("emu: rendered %u frames @%u Hz preset %d peak %d rms %.1f "
           "hash %08x -> %s\n", out_frames, FLIP_SAMPLE_RATE, preset,
           peak, rms, hash, out_path);
    return 0;
}


/* Deterministic screen dumps: walk every screen with scripted
 * gestures and dump one PPM per screen (docs/emulator.md).
 * The walk covers all UI_MODE_COUNT screens and asserts the
 * mode after each step, so a new screen or a navigation change
 * fails here instead of silently mislabelling frames (the walk
 * once stopped at 17 screens while the UI had grown to 22).
 * Step encoding: positive = tap that button, negative = hold
 * that button 700 ms (long-press). */
static int emu_dump_screens(const char *dir)
{
    static const struct {
        const char *name; ui_mode_t mode; int32_t steps[3];
    } walk[] = {
        { "home",       UI_HOME,       { 0, 0, 0 } },
        { "chain",      UI_CHAIN,      { FLIP_BTN_HOME, 0, 0 } },
        { "param",      UI_PARAM,      { FLIP_BTN_PUSH, 0, 0 } },
        { "pedalboard", UI_PEDALBOARD,
          { FLIP_BTN_PUSH, -(int32_t)FLIP_BTN_PARA, 0 } },
        { "model",      UI_MODEL,
          { -(int32_t)FLIP_BTN_PARA, FLIP_BTN_PARA, 0 } },
        { "tuner",      UI_TUNER,
          { FLIP_BTN_PUSH, FLIP_BTN_HOME, 0 } },
        { "metro",      UI_METRO,      { FLIP_BTN_HOME, 0, 0 } },
        { "looper",     UI_LOOPER,     { FLIP_BTN_HOME, 0, 0 } },
        { "scene",      UI_SCENE,      { FLIP_BTN_HOME, 0, 0 } },
        { "morph",      UI_MORPH,      { FLIP_BTN_HOME, 0, 0 } },
        { "pitch",      UI_PITCH,      { FLIP_BTN_HOME, 0, 0 } },
        { "keys",       UI_KEYS,       { FLIP_BTN_HOME, 0, 0 } },
        { "auto",       UI_AUTO,       { FLIP_BTN_HOME, 0, 0 } },
        { "settings",   UI_SETTINGS,   { FLIP_BTN_HOME, 0, 0 } },
        { "stage",      UI_STAGE,      { FLIP_BTN_HOME, 0, 0 } },
        { "presets",    UI_PRESETS,    { FLIP_BTN_HOME, 0, 0 } },
        { "global-eq",  UI_GLOBAL_EQ,  { FLIP_BTN_HOME, 0, 0 } },
        { "setlist",    UI_SETLIST,    { FLIP_BTN_HOME, 0, 0 } },
        { "connect",    UI_CONNECT,    { FLIP_BTN_HOME, 0, 0 } },
        { "system",     UI_SYSTEM,     { FLIP_BTN_HOME, 0, 0 } },
        { "nam",        UI_NAM,        { FLIP_BTN_HOME, 0, 0 } },
        { "rename",     UI_RENAME,
          { FLIP_BTN_HOME, -(int32_t)FLIP_BTN_PUSH, 0 } },
    };
    _Static_assert(sizeof(walk) / sizeof(walk[0]) == UI_MODE_COUNT,
                   "dump-screens walk must cover every UI screen");
    for (size_t i = 0; i < sizeof(walk) / sizeof(walk[0]); i++) {
        for (int t = 0; t < 3 && walk[i].steps[t]; t++) {
            int32_t step = walk[i].steps[t];
            int rc = step > 0
                ? flip_emu_gesture_tap((uint32_t)step)
                : flip_emu_gesture_hold((uint32_t)-step, 700);
            if (rc < 0) return -1;
        }
        if (strcmp(walk[i].name, "setlist") == 0) {
            /* Ordered list with a live position for the frame. */
            const uint8_t entries[5] = { 0, 2, 1, 3, 5 };
            (void)flip_app_setlist_set(entries, 5, false);
            flip_app_setlist_step(1); /* active, pos 1, P03 */
        }
        if (strcmp(walk[i].name, "global-eq") == 0) {
            /* Non-flat curve so the frame shows bars both ways. */
            flip_global_eq_t eq = { .enabled = true,
                .gain_x2 = { 8, 4, -6, 6, 10 } };
            flip_app_set_global_eq(&eq, false);
        }
        flip_app_main_iter();
        if (flip_app_ui_mode() != walk[i].mode) {
            flip_log("emu: screen %s expected mode %d, got %d\n",
                     walk[i].name, (int)walk[i].mode,
                     (int)flip_app_ui_mode());
            return -1;
        }
        char path[512];
        snprintf(path, sizeof(path), "%s/%s.ppm", dir, walk[i].name);
        if (emu_dump_ppm(path) < 0) return -1;
        flip_log("emu: screen %s mode %d -> %s\n", walk[i].name,
                 (int)flip_app_ui_mode(), path);
        if (strcmp(walk[i].name, "setlist") == 0)
            flip_app_load_preset(0); /* restore for extra frames */
    }
    /* Extra gate frames after the walk: model lists, param,
     * unsaved dialog, rename, chain-move. */
    {
        char path[512];
        (void)flip_emu_gesture_tap(FLIP_BTN_HOME); /* rename cancel -> HOME */
        (void)flip_emu_gesture_encoder(1); /* DRIVE -> AMP block */
        (void)flip_emu_gesture_tap(FLIP_BTN_PUSH); /* MODEL AMP */
        flip_app_main_iter();
        snprintf(path, sizeof(path), "%s/model-amp.ppm", dir);
        if (emu_dump_ppm(path) < 0) return -1;
        (void)flip_emu_gesture_tap(FLIP_BTN_PARA); /* next: MOD */
        flip_app_main_iter();
        snprintf(path, sizeof(path), "%s/model-mod.ppm", dir);
        if (emu_dump_ppm(path) < 0) return -1;
        (void)flip_emu_gesture_tap(FLIP_BTN_PARA); /* next: CAB */
        flip_app_main_iter();
        snprintf(path, sizeof(path), "%s/model-cab.ppm", dir);
        if (emu_dump_ppm(path) < 0) return -1;
        (void)flip_emu_gesture_tap(FLIP_BTN_PUSH); /* apply, HOME */
        (void)flip_emu_gesture_encoder(1); /* AMP -> MOD block */
        (void)flip_emu_gesture_tap(FLIP_BTN_HOME); /* CHAIN */
        (void)flip_emu_gesture_tap(FLIP_BTN_PUSH); /* PARAM MOD */
        flip_app_main_iter();
        snprintf(path, sizeof(path), "%s/param-mod.ppm", dir);
        if (emu_dump_ppm(path) < 0) return -1;
        (void)flip_emu_gesture_tap(FLIP_BTN_PUSH); /* back CHAIN */
        (void)flip_emu_gesture_tap(FLIP_BTN_HOME); /* TUNER */
        /* Walk HOME cycle back to HOME for the dialog frames
         * (TUNER..NAM->HOME = 16 taps). */
        for (int k = 0; k < 16; k++)
            (void)flip_emu_gesture_tap(FLIP_BTN_HOME);
        (void)flip_emu_gesture_tap(FLIP_BTN_PLUS); /* dirty */
        (void)flip_emu_gesture_tap(FLIP_BTN_RIGHT); /* dialog */
        flip_app_main_iter();
        snprintf(path, sizeof(path), "%s/dialog.ppm", dir);
        if (emu_dump_ppm(path) < 0) return -1;
        (void)flip_emu_gesture_tap(FLIP_BTN_HOME); /* cancel */
        (void)flip_emu_gesture_hold(FLIP_BTN_PUSH, 700); /* rename */
        flip_app_main_iter();
        snprintf(path, sizeof(path), "%s/rename.ppm", dir);
        if (emu_dump_ppm(path) < 0) return -1;
        (void)flip_emu_gesture_tap(FLIP_BTN_HOME); /* cancel */
        (void)flip_emu_gesture_encoder(4); /* DRIVE -> DLY block */
        (void)flip_emu_gesture_tap(FLIP_BTN_PUSH); /* MODEL */
        flip_app_main_iter();
        snprintf(path, sizeof(path), "%s/model-dly.ppm", dir);
        if (emu_dump_ppm(path) < 0) return -1;
        (void)flip_emu_gesture_tap(FLIP_BTN_PUSH); /* apply, HOME */
        (void)flip_emu_gesture_tap(FLIP_BTN_HOME); /* CHAIN */
        (void)flip_emu_gesture_encoder(-4); /* MASTER -> MOD row */
        (void)flip_emu_gesture_hold(FLIP_BTN_PUSH, 700); /* move */
        flip_app_main_iter();
        snprintf(path, sizeof(path), "%s/chain-move.ppm", dir);
        if (emu_dump_ppm(path) < 0) return -1;
    }
    return 0;
}


/* Virtual BLE peer check (--ble-check): inject BLE-MIDI packets
 * through the real decoder (no radio exists; see
 * flip_ble_midi.h) and verify Chocolate Plus CC20-23,
 * expression CC11, PC and malformed counting end to end. */
static void emu_ble_tx(void *ctx, const uint8_t *pkt, uint16_t len)
{
    (void)ctx;
    printf("emu: ble tx");
    for (uint16_t i = 0; i < len; i++) printf(" %02x", pkt[i]);
    printf("\n");
}
static int emu_ble_check(void)
{
    uint8_t pkt[8];
    flip_ble_midi_reset();
    flip_app_load_preset(1);
    /* CC21 press = footswitch B (preset +): P02 -> P03. */
    int n = flip_ble_midi_encode_cc(21, 127, pkt, sizeof(pkt));
    flip_ble_midi_rx_packet(pkt, (uint16_t)n, emu_ble_tx, NULL);
    bool ok = flip_preset_slot == 2;
    /* CC20 press = footswitch A (preset -): back to P02. */
    n = flip_ble_midi_encode_cc(20, 127, pkt, sizeof(pkt));
    flip_ble_midi_rx_packet(pkt, (uint16_t)n, emu_ble_tx, NULL);
    ok = ok && flip_preset_slot == 1;
    /* Expression CC11 full -> assigned PID (MASTER) at max. */
    n = flip_ble_midi_encode_cc(11, 127, pkt, sizeof(pkt));
    flip_ble_midi_rx_packet(pkt, (uint16_t)n, emu_ble_tx, NULL);
    ok = ok && flip_app_current_preset()->fx.master == 100;
    /* PC 4 -> P05; garbage packet counted malformed. */
    n = flip_ble_midi_encode_pc(4, pkt, sizeof(pkt));
    flip_ble_midi_rx_packet(pkt, (uint16_t)n, emu_ble_tx, NULL);
    const uint8_t garbage[3] = { 0x00, 0x80, 0xB0 };
    flip_ble_midi_rx_packet(garbage, sizeof(garbage),
                            emu_ble_tx, NULL);
    const flip_ble_midi_stats_t *st = flip_ble_midi_stats();
    ok = ok && flip_preset_slot == 4 && st->cc == 3 && st->pc == 1 &&
         st->malformed == 1;
    printf("emu: ble-check %s (rx %u cc %u pc %u malformed %u, "
           "radio UNVERIFIED, virtual peer only)\n",
           ok ? "PASS" : "FAIL", (unsigned)st->rx_packets,
           (unsigned)st->cc, (unsigned)st->pc,
           (unsigned)st->malformed);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    const char *di_path = NULL, *render_path = NULL;
    const char *dump_screens_dir = NULL;
    bool ble_check = false;
    bool list_devices = false;
    int render_preset = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--di") == 0 && i + 1 < argc)
            di_path = argv[++i];
        else if (strcmp(argv[i], "--render") == 0 && i + 1 < argc)
            render_path = argv[++i];
        else if (strcmp(argv[i], "--preset") == 0 && i + 1 < argc) {
            /* 1-based like the pedal: --preset 2 = P02 (slot 1). */
            char *end = NULL;
            long n = strtol(argv[++i], &end, 10);
            if (!end || *end != '\0' || n < 1 || n > 80) {
                fprintf(stderr, "emu: --preset N is 1..80 "
                                "(2 = P02)\n");
                return 2;
            }
            render_preset = (int)n - 1;
        }
        else if (strcmp(argv[i], "--ble-check") == 0) ble_check = true;
        else if (strcmp(argv[i], "--headless") == 0) emu_headless = true;
        else if (strcmp(argv[i], "--no-audio") == 0) emu_no_audio = true;
        else if (strcmp(argv[i], "--tone") == 0) emu_tone = true;
        else if (strcmp(argv[i], "--live") == 0) emu_live = true;
        else if (strcmp(argv[i], "--input-live") == 0) emu_live = true;
        else if (strcmp(argv[i], "--live-mock") == 0 && i + 1 < argc) {
            emu_live = true; emu_live_mock = argv[++i];
        }
        else if (strcmp(argv[i], "--input-device") == 0 && i + 1 < argc) {
            emu_live = true; emu_input_device = argv[++i];
        }
        else if (strcmp(argv[i], "--output-device") == 0 && i + 1 < argc)
            emu_output_device = argv[++i];
        else if (strcmp(argv[i], "--live-channel") == 0 && i + 1 < argc) {
            const char *ch = argv[++i];
            emu_live = true;
            if (strcmp(ch, "left") == 0) emu_live_channel = 0;
            else if (strcmp(ch, "right") == 0) emu_live_channel = 1;
            else if (strcmp(ch, "stereo") == 0) emu_live_channel = 2;
            else if (strcmp(ch, "auto") == 0) emu_live_channel = 3;
            else { fprintf(stderr, "emu: --live-channel auto|left|right|stereo\n"); return 2; }
        }
        else if (strcmp(argv[i], "--live-gain") == 0 && i + 1 < argc) {
            char *end = NULL;
            emu_live = true;
            emu_live_gain_db = strtod(argv[++i], &end);
            if (!end || *end != '\0' || emu_live_gain_db < -24.0 ||
                emu_live_gain_db > 36.0) {
                fprintf(stderr, "emu: --live-gain DB (-24..+36, "
                                "e.g. 12)\n");
                return 2;
            }
        }
        else if (strcmp(argv[i], "--live-meter") == 0 && i + 1 < argc) {
            char *end = NULL;
            emu_live = true;
            emu_live_meter_s = strtod(argv[++i], &end);
            if (!end || *end != '\0' || emu_live_meter_s < 0.0 ||
                emu_live_meter_s > 60.0) {
                fprintf(stderr, "emu: --live-meter SECONDS "
                                "(0..60, 0=off)\n");
                return 2;
            }
        }
        else if (strcmp(argv[i], "--list-audio-devices") == 0 ||
                 strcmp(argv[i], "--list-devices") == 0)
            list_devices = true;
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
            emu_max_frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--dump-frame") == 0 && i + 1 < argc)
            emu_dump_path = argv[++i];
        else if (strcmp(argv[i], "--dump-screens") == 0 && i + 1 < argc)
            dump_screens_dir = argv[++i];
        else {
            fprintf(stderr, "usage: %s [--headless] [--frames N] "
                    "[--dump-frame out.ppm] [--tone] [--no-audio] "
                    "[--dump-screens dir] [--ble-check] [--list-audio-devices] [--live [--input-device NAME] [--output-device NAME] [--live-channel auto|left|right|stereo] [--live-gain DB] [--live-meter SECONDS] [--live-mock file.wav] [--preset N]] [--di in.wav --render out.wav [--preset N]]\n",
                    argv[0]);
            return 2;
        }
    }

    if (list_devices) {
#ifdef FLIP_HAVE_ALSA
        return emu_list_audio_devices();
#else
        fprintf(stderr, "emu: built without ALSA; use arecord -l / "
                        "aplay -l / wpctl status\n");
        return 1;
#endif
    }

    if (di_path || render_path) {
        if (!di_path || !render_path) {
            fprintf(stderr, "emu: --di and --render go together\n");
            return 2;
        }
        return emu_render_di(di_path, render_path, render_preset);
    }

    if (flip_hal_init() < 0) {
        fprintf(stderr, "emu: HAL init failed\n");
        return 1;
    }

    flip_app_init();
    if (render_preset >= 0) flip_app_load_preset((uint8_t)render_preset);

    if (ble_check) {
        int rc = emu_ble_check();
        flip_hal_deinit();
        return rc;
    }

    flip_audio_setup(emu_audio_adapter, NULL, FLIP_SAMPLE_RATE,
                     FLIP_BLOCK_SIZE);
    flip_audio_start();

    if (dump_screens_dir) {
        int rc = emu_dump_screens(dump_screens_dir);
        flip_audio_stop();
        flip_hal_deinit();
        return rc < 0 ? 1 : 0;
    }

    flip_log("emu: running. Keys: h=HOME p=PARA -/+=vol L/R arrows up/down=encoder Enter=PUSH ESC=quit\n");

    flip_hal_run();

    if (emu_dump_path) {
        if (emu_dump_ppm(emu_dump_path) == 0)
            flip_log("emu: framebuffer dumped to %s\n", emu_dump_path);
        else
            fprintf(stderr, "emu: cannot dump frame to %s\n", emu_dump_path);
    }

    flip_audio_stop();
    flip_hal_deinit();
    flip_log("emu: shutdown complete\n");
    return 0;
}
#endif /* FLIP_EMU_NO_MAIN */
