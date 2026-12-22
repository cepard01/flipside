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

/* Audio block size (frames per channel) */
#define FLIP_BLOCK_SIZE       32u

/* Audio sample: Q15 fixed-point in host pipeline, Q21 internally in DSP */
typedef int16_t flip_sample_t;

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

/* Initialize the whole HAL. Returns 0 on success, <0 on failure. */
int flip_hal_init(void);

/* Shut down the HAL. */
void flip_hal_deinit(void);

/* Main loop: returns when the firmware should power off. */
int flip_hal_run(void);

/* ========================================================================
 *  Audio
 * ======================================================================== */

/* Configure the audio callback and rate/block size. */
int flip_audio_setup(flip_audio_cb_t cb, void *user_data,
                     uint32_t sample_rate, uint32_t block_size);

/* Start / stop capture and playback. */
int flip_audio_start(void);
void flip_audio_stop(void);

/* Read the physical volume potentiometer (0..1000).
 * Implemented in hardware; in the emulator it reads a virtual slider/keyboard. */
uint32_t flip_hal_read_volume_pct(void);

/* ========================================================================
 *  Input (buttons, encoder, pots)
 * ======================================================================== */

/* Button masks */
#define FLIP_BTN_HOME    (1u << 0)
#define FLIP_BTN_PARA    (1u << 1)
#define FLIP_BTN_MINUS   (1u << 2)
#define FLIP_BTN_PLUS    (1u << 3)
#define FLIP_BTN_LEFT    (1u << 4)
#define FLIP_BTN_RIGHT   (1u << 5)

/* Read current button state (1 = pressed, active-low on hardware). */
uint32_t flip_hal_read_buttons(void);

/* Read encoder delta since last call (positive = clockwise). */
int32_t flip_hal_read_encoder_delta(void);

/* Read a generic potentiometer (0..4095, 12 bits). channel = 0..3. */
uint32_t flip_hal_read_adc(uint32_t channel);

/* ========================================================================
 *  Display (ST7789 240x240, SPI1)
 * ======================================================================== */

#define FLIP_LCD_WIDTH  240
#define FLIP_LCD_HEIGHT 240

/* RGB565 pixel */
typedef uint16_t flip_color_t;

/* Send a rectangle of pixels to the display. In the emulator it updates the
 * preview window; on hardware it writes via SPI1. */
int flip_lcd_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       const flip_color_t *pixels);

/* Clear the screen with a color. */
int flip_lcd_clear(flip_color_t color);

/* Set backlight (0..100). */
int flip_lcd_backlight(uint32_t pct);

/* ========================================================================
 *  Flash (SPI NOR 1 MiB)
 * ======================================================================== */

#define FLIP_FLASH_SIZE       (1u * 1024u * 1024u)
#define FLIP_FLASH_SECTOR     4096u
#define FLIP_FLASH_PAGE       256u

/* Read from flash. Returns 0 on success. */
int flip_flash_read(uint32_t addr, uint8_t *buf, uint32_t len);

/* Write to flash (program page, no erase). Returns 0 on success. */
int flip_flash_write(uint32_t addr, const uint8_t *buf, uint32_t len);

/* Erase a 4 KiB sector. Returns 0 on success. */
int flip_flash_erase_sector(uint32_t addr);

/* ========================================================================
 *  Time / watchdog
 * ======================================================================== */

/* Return milliseconds (monotonic, wraps at 2^32 ms ~49 days). */
uint32_t flip_hal_ms(void);

/* Return microseconds (wraps at 2^32 us ~71 min). */
uint32_t flip_hal_us(void);

/* Feed the watchdog. Call periodically from the main loop. */
void flip_hal_wdt_feed(void);

/* Disable the watchdog (boot/recovery only). */
void flip_hal_wdt_stop(void);

/* ========================================================================
 *  Log / console (CDC-ACM or stdout on emulator)
 * ======================================================================== */

void flip_log(const char *fmt, ...);
void flip_log_hex(const uint8_t *data, uint32_t len);

#endif /* FLIP_HAL_H */
