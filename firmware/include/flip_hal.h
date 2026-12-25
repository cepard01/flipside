#ifndef FLIP_HAL_H
#define FLIP_HAL_H

/*
 * flip_hal.h — Hardware Abstraction Layer (HAL)
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N / pi32v2)
 *
 * This header defines the common interface between firmware and hardware.
 * The same source compiles for:
 *   - PC (1:1 hardware emulator in flip_emu.c)
 *   - JieLi pi32v2 chip (real implementations in hal_jieli.c)
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ========================================================================
 *  Platform constants
 * ======================================================================== */

/* Native sample rate of the hardware (44118 Hz on the real Pocket AMP) */
#define FLIP_SAMPLE_RATE      44118u

/* Audio block size (frames per channel). The chip ALNK DMA half is
 * 64 frames (LEN 128 words, as stock); the HAL ISR runs two of
 * these blocks per half, so host and chip share this contract. */
#define FLIP_BLOCK_SIZE       32u

/* Audio sample: Q15 fixed-point in host pipeline, Q21 internally in DSP */
typedef int16_t flip_sample_t;

/* ALNK wire format (chip HAL only; kept here so host tests cover it):
 * samples are 24-bit, right-aligned in int32. RX arrives NOT
 * sign-extended (bits 31..24 zero, bit 23 is the sign) — verified on
 * a unit by pendel-bsp (MPL-2.0, pa_audio.h) and consistent with the
 * stock-firmware DI spike (docs/stock-emulation-feasibility.md).
 * Shifting the raw word right without sign extension turns negative
 * samples into large positives, so sign-extend from bit 23 first,
 * then drop the low 8 bits to reach Q15. TX is Q15 << 7: full-scale
 * Q15 lands at -6 dBFS of the 24-bit range, deliberate headroom
 * (same convention as pendel-bsp). */
static inline int16_t flip_alnk_rx_to_q15(uint32_t raw)
{
    return (int16_t)((int32_t)(raw << 8) >> 16);
}

static inline int32_t flip_alnk_q15_to_tx(int16_t sample)
{
    return (int32_t)sample * 128;   /* << 7 without shifting negatives */
}

/* ========================================================================
 *  Audio callbacks (implemented by the app)
 * ======================================================================== */

/* Called by the audio driver to fill one output block.
 * in_l / in_r may be NULL (silence input) when no signal is present.
 * nframes is always <= FLIP_BLOCK_SIZE. */
typedef void (*flip_audio_cb_t)(const int16_t *in_l, const int16_t *in_r,
                                int16_t *out_l, int16_t *out_r,
                                uint32_t nframes, void *user_data);

/* ========================================================================
 *  Initialization / shutdown
 * ======================================================================== */

/* Initialize the whole HAL. Returns 0 on success, <0 on failure.
 * Deterministic fresh state: flash erased, input defaults, no audio
 * setup. Calling init again without deinit is a no-op success (it
 * must not reset flash or reopen devices). Missing display/audio
 * device in the emulator degrades to headless/silence, never fatal. */
int flip_hal_init(void);

/* Shut down the HAL. Idempotent; stops audio and clears its setup,
 * so a later init starts from the deterministic defaults above. */
void flip_hal_deinit(void);

/* Main loop: pump input/audio and run app iterations until power
 * off (Esc/window close in the emulator, or the app asks to exit).
 * Returns 0 on exit, <0 if called before flip_hal_init (or after
 * deinit). Call after flip_hal_init + flip_app_init. */
int flip_hal_run(void);

/* ========================================================================
 *  Audio
 * ======================================================================== */

/* Configure the audio callback. Only the native FLIP_SAMPLE_RATE /
 * FLIP_BLOCK_SIZE are supported: anything else (or a NULL callback,
 * or setup while running) returns <0, never silently ignored. */
int flip_audio_setup(flip_audio_cb_t cb, void *user_data,
                     uint32_t sample_rate, uint32_t block_size);

/* Start capture/playback. <0 if not set up or already running; a
 * missing device still starts (silence) in the emulator. Stop is
 * idempotent and keeps the setup for a later start. */
int flip_audio_start(void);
void flip_audio_stop(void);

/* Read the physical volume potentiometer (0..1000).
 * Implemented in hardware; in the emulator it reads a virtual slider/keyboard. */
uint32_t flip_hal_read_volume_pct(void);

/* ========================================================================
 *  Input (buttons, encoder, pots)
 * ======================================================================== */

/* Button masks. PUSH is the encoder knob push (chip pin PH6).
 * PARA is a legacy/emulator-only next-preset alias: the chip has
 * six physical buttons (PUSH/HOME/MINUS/PLUS/LEFT/RIGHT) and no
 * PARA pin, so the chip HAL never reports FLIP_BTN_PARA. */
#define FLIP_BTN_HOME    (1u << 0)
#define FLIP_BTN_PARA    (1u << 1)
#define FLIP_BTN_MINUS   (1u << 2)
#define FLIP_BTN_PLUS    (1u << 3)
#define FLIP_BTN_LEFT    (1u << 4)
#define FLIP_BTN_RIGHT   (1u << 5)
#define FLIP_BTN_PUSH    (1u << 6)
#define FLIP_BTN_ALL     (FLIP_BTN_HOME | FLIP_BTN_PARA | FLIP_BTN_MINUS | \
                          FLIP_BTN_PLUS | FLIP_BTN_LEFT | FLIP_BTN_RIGHT | \
                          FLIP_BTN_PUSH)

/* Read current button state (1 = pressed, active-low on hardware). */
uint32_t flip_hal_read_buttons(void);

/* Read encoder delta since last call (positive = clockwise). */
int32_t flip_hal_read_encoder_delta(void);

/* Read a generic potentiometer (0..4095, 12 bits). channel = 0..3;
 * an invalid channel reads 0. */
uint32_t flip_hal_read_adc(uint32_t channel);

/* ========================================================================
 *  Display (ST7789 240x240, SPI1)
 * ======================================================================== */

#define FLIP_LCD_WIDTH  240
#define FLIP_LCD_HEIGHT 240

/* RGB565 pixel */
typedef uint16_t flip_color_t;

/* Send a rectangle of pixels to the display. In the emulator it updates the
 * preview window; on hardware it writes via SPI1. Partially
 * off-screen rects are clipped (source stride stays w); a rect
 * fully off-screen or with NULL pixels returns <0; w or h = 0 is a
 * successful no-op. */
int flip_lcd_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       const flip_color_t *pixels);

/* Clear the screen with a color. */
int flip_lcd_clear(flip_color_t color);

/* Set backlight (0..100); >100 returns <0. */
int flip_lcd_backlight(uint32_t pct);

/* ========================================================================
 *  Flash (SPI NOR 1 MiB)
 * ======================================================================== */

#define FLIP_FLASH_SIZE       (1u * 1024u * 1024u)
#define FLIP_FLASH_SECTOR     4096u
#define FLIP_FLASH_PAGE       256u

/* The ONLY range running firmware may program/erase: the preset
 * journal. Everything else is read-only at runtime -- boot head,
 * app image, stock VM, and above all the per-unit tail
 * [0xBD000,0x100000) (BTIF radio identity/calibration, OTP/USER,
 * USR factory bundle, key_mac). Erasing BTIF can permanently lose
 * Bluetooth calibration/identity; no runtime path needs it.
 * docs/bluetooth-calibration.md, docs/flash-safety.md. */
#define FLIP_FLASH_WRITABLE_BASE 0x65000u
#define FLIP_FLASH_WRITABLE_END  0xA5000u
#define FLIP_FLASH_BTIF_BASE     0xBD000u

/* Read from flash. Returns 0 on success, <0 on NULL buf (len > 0)
 * or any range outside [0, FLIP_FLASH_SIZE] (overflow-safe: addr
 * near UINT32_MAX is rejected, never wrapped). len = 0 is a
 * successful no-op, NULL buf included, at any addr <= size. */
int flip_flash_read(uint32_t addr, uint8_t *buf, uint32_t len);

/* Program flash (NOR 1->0 only, no erase). Same bounds rules as
 * read. One call never crosses a FLIP_FLASH_PAGE boundary (real
 * parts wrap/fault there): chunk writes at page boundaries. */
int flip_flash_write(uint32_t addr, const uint8_t *buf, uint32_t len);

/* Erase one aligned 4 KiB sector to 0xFF, inside the writable
 * fence only. Unaligned, out-of-range or protected addr <0. */
int flip_flash_erase_sector(uint32_t addr);

/* ========================================================================
 *  Time / watchdog
 * ======================================================================== */

/* Return milliseconds (monotonic, wraps at 2^32 ms ~49 days).
 * 0 before the first flip_hal_init; never goes backwards across
 * deinit/re-init. On chip the 24 MHz TIMER4 wraps every ~179 s;
 * the HAL extends it with an epoch accumulated in flip_hal_run
 * (and on every ms/us read), so the 179 s wrap never reaches
 * callers as long as the run loop (or a read) runs at least once
 * per wrap period. UNVERIFIED on hardware. */
uint32_t flip_hal_ms(void);

/* Return microseconds (monotonic, wraps at 2^32 us ~71 min). */
uint32_t flip_hal_us(void);

/* Feed the watchdog. Call periodically from the main loop. */
void flip_hal_wdt_feed(void);

/* Disable the watchdog (boot/recovery only). */
void flip_hal_wdt_stop(void);

/* Chip only: read-only check of the stock 360 MHz clock setup.
 * Returns a mismatch bitmask (0 = stock setup present); never
 * reprograms clocks. Emulator HAL does not implement this. */
uint32_t flip_hal_clock_check(void);

/* ========================================================================
 *  USB device (MIDI/editor, chip stack in hal/flip_usb_jieli.c)
 * ======================================================================== */

/* Honest link state for the status icon / settings row: OFF = no
 * answering SIE/host (host emulator always OFF: it has no cable
 * model; the chip binary in the Pocket AMP emulator is where
 * enumeration is proven), ATTACHED = pull-up asserted / SIE
 * answering but not configured, CONFIGURED = host set a
 * configuration and the MIDI endpoints are live. */
typedef enum {
    FLIP_USB_OFF = 0, FLIP_USB_ATTACHED, FLIP_USB_CONFIGURED
} flip_usb_state_t;
flip_usb_state_t flip_hal_usb_state(void);
/* Service the device stack once (main-loop context, never ISR):
 * enumeration, bulk MIDI dispatch into the app handlers, reply
 * queueing. Cheap and bounded when OFF (one probe per second on
 * chip). HAL run loops call this; the chip loop additionally
 * services a short window while flip_hal_usb_needs_service(). */
void flip_hal_usb_poll(void);
bool flip_hal_usb_needs_service(void);

/* ========================================================================
 *  Crash record (telemetry fault import, block J)
 * ======================================================================== */

/* Last fatal-vector record, kept in .noinit on chip so it
 * survives the watchdog reset that follows a fault. regs are
 * r0..r15 from the crt0 fatal frame. flip_hal_last_crash
 * returns false when no valid record exists (always, in the
 * host emulator: it has no fatal vectors). Read-only. */
typedef struct {
    uint32_t count, vec, rets, psr, icfg, usp, ssp, sp;
    uint32_t regs[16];
} flip_crash_info_t;
bool flip_hal_last_crash(flip_crash_info_t *out);

/* ========================================================================
 *  Log / console (CDC-ACM or stdout on emulator)
 * ======================================================================== */

void flip_log(const char *fmt, ...);
void flip_log_hex(const uint8_t *data, uint32_t len);

#endif /* FLIP_HAL_H */
