# Emulator

The emulator runs the exact portable FLIPSIDE app/DSP source
host-compiled behind the HAL (`emu/flip_emu.c`): X11 240x240 panel
or headless, ALSA pump with silent fallback, NOR flash model,
scripted input, deterministic frame/audio hashes.

## Inspiration and clean-room line

Concepts studied from the Pocket Onyx emulator documentation
(submodule `reverse-engineering/_repos/pocketonyx`, read for study
only): running the real firmware core host-compiled, front-panel
gesture APIs (press/release/hold instead of raw levels), pot
injection, DI audition, level-law tests, state inspection. No Onyx
code was copied; every implementation here is original FLIPSIDE
code. Architecture ideas are not code, and provenance stays clean.

## DI audition render

```
flipside_emu --di capture.wav --render out.wav [--preset N]
```

Feeds a 16-bit PCM WAV (mono/stereo, any rate, linear-resampled to
44118 Hz) through the real chain offline, adds a 1 s tail, writes
stereo WAV and prints peak/RMS/FNV hash. Same input + preset gives
a byte-identical file, so tone changes regression-compare by hash
(`make test` proves determinism). This is the audition loop for
comparing presets and DSP changes without hardware.

## Scripted gestures (tests)

`flip_emu_gesture_tap/hold/encoder` (`emu/flip_emu.h`) drive the
real app input path the way a finger would: press frame, held
frames every 10 ms of virtual time, release frame; encoder detents
one per frame, never coalesced. Timing is exact on the virtual
clock (a 600 ms hold advances `flip_hal_ms()` by exactly 600 and
fires the rising edge once), other held buttons are preserved, and
invalid buttons/durations are rejected without injecting anything.
The scripted-input suite mirrors the hold/tap frame schedules into
the control plane to prove PRESS + one LONG_PRESS for a hold and
no LONG_PRESS for a tap.

## Front panel (X11)

The window carries a labeled panel strip below the LCD: HOME,
PARA, VOL-, VOL+, LEFT, RIGHT, PUSH, ENC-, ENC+. Clicking a button
holds it until mouse release (wherever the pointer ends up);
clicking an encoder zone steps one detent. Held buttons invert.
Keyboard input (h/p/-/=, arrows, Return/KP_Enter = knob PUSH, ESC)
shares the same state. PARA is an emulator-only next-preset alias;
the chip has no PARA pin (its six buttons are PUSH/HOME/VOL-/VOL+/
LEFT/RIGHT).
The geometry is a pure function (`flip_emu_panel_region/hit` in
`emu/flip_emu.h`, no X11 dependency): the headless contract suite
pins region order, labels, centers/corners, gaps, LCD-area and
out-of-window misses, and scaling with window size. The X11 drawing
itself is UNVERIFIED without a display in CI; headless mode is
unaffected.

## Golden frame hashes

The scripted-input suite pins exact FNV-1a frame hashes for the
key UI states: each factory preset, the wrapped-around clean
preset (must equal the first), the dirty `*` marker after an
encoder edit, CHAIN SELECT/EDIT list frames, a parameter edit on
a non-default selection, and PLAY after returning from CHAIN.
Rendering is headless and deterministic, so any hash change is a
UI change or a rendering regression. To regenerate after an
intentional UI change:

```
make build/flip_scripted_input_test
FLIP_PRINT_GOLDEN=1 ./build/flip_scripted_input_test | grep golden
```

Paste the printed values into `tests/flip_scripted_input_test.c`
and say why in the commit message.

## Determinism hooks (tests)

`emu/flip_emu.h`: scripted buttons/encoder (saturating, masked),
volume/ADC injection (clamped), virtual clock, tone generator with
reset on init/deinit, headless audio pump at fixed cadence with
output hash/block counters, frame hash, persistent-flash reboot
simulation. Every emulator feature lands with a deterministic
contract test in `tests/flip_hal_test.c` or the scripted-input
suite; gates stay in `make check`.
