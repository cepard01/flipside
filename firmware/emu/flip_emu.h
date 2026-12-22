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

/* Scripted gestures over the injection hooks above: each gesture
 * drives real app frames (flip_app_main_iter) on the virtual clock
 * (enabled by the first gesture), so timing is deterministic and
 * headless tests exercise the exact input path a finger would.
 * A tap holds the button for FLIP_EMU_GESTURE_TAP_MS, then releases
 * and settles the same span. A hold keeps it pressed for the given
 * duration, running a frame every FLIP_EMU_GESTURE_STEP_MS so any
 * long-press sampling in the app/control plane sees every step;
 * the button fires its rising edge once, however long the hold.
 * Encoder detents are delivered one per frame, never coalesced.
 * The button must be exactly one known FLIP_BTN_* bit; other held
 * buttons are preserved. Returns 0, or -1 (nothing injected, clock
 * untouched) when uninitialized or the argument is out of range
 * (hold 1..60000 ms, detents -10000..10000 excluding 0). */
#define FLIP_EMU_GESTURE_STEP_MS 10u
#define FLIP_EMU_GESTURE_TAP_MS 50u
int flip_emu_gesture_tap(uint32_t button);
int flip_emu_gesture_hold(uint32_t button, uint32_t duration_ms);
int flip_emu_gesture_encoder(int32_t detents);

/* FNV-1a hash of the whole framebuffer: frame identity for
 * determinism assertions without dumping pixels. */
uint32_t flip_emu_frame_hash(void);

/* Virtual clock: when enabled, flip_hal_ms/us read only the
 * explicitly advanced counter (deterministic tests, no wall-clock
 * leakage). Disabling returns to the monotonic wall clock. */
void flip_emu_set_virtual_clock(bool enabled);
void flip_emu_advance_ms(uint32_t ms);

/* Headless audio evidence: FNV-1a hash of every pumped output
 * sample and the pumped block count since init. Without a playback
 * device the pump runs a fixed cadence, so both are deterministic. */
void flip_emu_inject_volume_pct(uint32_t pct);
void flip_emu_inject_adc(uint32_t channel, uint32_t value);
void flip_emu_set_tone(bool enabled);
uint32_t flip_emu_pump_audio(uint32_t blocks);
uint32_t flip_emu_audio_hash(void);
uint64_t flip_emu_audio_blocks(void);

#ifdef __cplusplus
}
#endif

#endif /* FLIP_EMU_H */
