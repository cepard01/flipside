#ifndef FLIP_EMU_H
#define FLIP_EMU_H

/*
 * flip_emu.h — Emulator-only test hooks (NOT part of the HAL contract).
 * Portable app/dsp code must never include this; it exists so offline
 * contract tests can force headless mode and probe the framebuffer.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Force headless mode (no X11 window) before flip_hal_init(). */
void flip_emu_set_headless(bool headless);

/* Framebuffer probe: converted pixel at (x, y), 0 outside the panel. */
uint32_t flip_emu_lcd_pixel(uint16_t x, uint16_t y);

/* Keep the NOR flash image across flip_hal_deinit/init (simulated
 * reboot) instead of the default deterministic erase on init.
 * Turning it off makes the next init erase again. */
void flip_emu_set_flash_persistent(bool persistent);

/* Scripted input: set the button mask the HAL reports and queue an
 * encoder delta (accumulates until read), exactly as X11 keys do.
 * Lets headless tests drive the real app input path deterministically. */
void flip_emu_inject_buttons(uint32_t mask);
void flip_emu_inject_encoder(int32_t delta);

/* FNV-1a hash of the whole framebuffer: frame identity for
 * determinism assertions without dumping pixels. */
uint32_t flip_emu_frame_hash(void);

#ifdef __cplusplus
}
#endif

#endif /* FLIP_EMU_H */
