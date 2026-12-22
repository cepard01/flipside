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

#ifdef __cplusplus
}
#endif

#endif /* FLIP_EMU_H */
