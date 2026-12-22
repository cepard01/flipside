# Prompt — Develop the Flipside Pocket AMP UI

Use this prompt verbatim (or adapted) with a coding agent to implement the device UI.

---

## Task

Implement the on-device UI for the Flipside Pocket AMP firmware, matching the design
document and HTML mockup, **without changing the audio/DSP/control core**. Target the
240×240 ST7789-class LCD (RGB565, MADCTL 0x60) driven by `flip_lcd_draw_rect()`.
Deliverable: `flip_app_render_ui()` plus supporting helpers, fully covered by the
existing golden-frame regression tests.

## Read first (context)

- `firmware/docs/firmware-design.md` — sections 3 (design system), 4 (screens),
  16 (wireframes), 17 (menu tree), 18 (flows), 20 (tokens), 21 (typography).
- `firmware/docs/ui-mockup.html` — visual reference (device-LCD aesthetic).
- `firmware/app/flip_app.c` — current implementation (fb_putc/fb_puts/fb_rect,
  font5x7, render_ui).
- `firmware/app/flip_app.h`, `firmware/include/flip_hal.h` — HAL contract.
- `firmware/tests/flip_scripted_input_test.c` — golden frame hashes (must be
  regenerated on intentional UI change and justified in commit).

## Constraints

- C11, freestanding on target; host build with `-DFLIP_HOST_SIM`.
- No dynamic allocation in render path; no floating point in per-block code.
- Render must be deterministic: same state → same frame hash.
- All text uses the 5×7 base font (scale 1/2/3) via `fb_putc`/`fb_puts`.
  A bold 8×12 bitmap for scale-4 headers is a follow-up; do not invent fonts now.
- Colors are RGB565 16-bit constants; use the token table in design doc §20.
- Do not touch DSP, preset journal, NOR store, or SysEx parser.

## Design tokens (RGB565)

| Token | Value | Use |
|---|---|---|
| bg | 0x0841 | background (keep existing) or 0x0000 for OLED black |
| panel | 0x2945 | top bar |
| fg | 0xFFFF | primary text |
| muted | 0x4208 | secondary text |
| primary | 0x18C6 | headers (approx #1E1B4B) |
| secondary | 0x4338 | section accents |
| accent | 0x07E0 | active/on/confirmed (green) |
| warn | 0xFC60 | dirty/unsaved |
| destructive | 0xF800 | errors/clipping |
| cyan | 0x07FF | FLIP brand / input meter |
| orange | 0xFC60 | SIDE brand / output meter |

State rules: active = accent + inverted bar; disabled = muted; dirty = warn `*`;
clipping = destructive flash. Color is never the only indicator.

## Screens to implement (in priority order)

1. HOME (preset view) — top bar, large preset name, 2×4 FX grid, param+bar,
   IN/OUT meters, footer hints.
2. CHAIN (slot list) — 6 rows, selected highlight, on/off tags.
3. PARAM EDIT — value large, bar, related params, curve/range.
4. TUNER — note name large, cents bar, needle, mute toggle.
5. METRONOME — BPM large, time sig, beat LEDs, tap tempo.
6. LOOPER — waveform progress, state, transport chips, speed/reverse.
7. SCENE SELECT — A/B/C/D list, morph hint.
8. SETTINGS — scrollable list, edit values.
9. STAGE — full-screen high-contrast variant of HOME.

## Implementation requirements

- Keep `flip_app_render_ui()` as the single entry point called by `flip_app_main_iter()`.
- Split rendering into per-screen functions: `render_home()`, `render_chain()`, …
  to keep each under ~60 lines.
- Use a small state machine: `ui_mode_t { UI_HOME, UI_CHAIN, UI_PARAM, UI_TUNER,
  UI_METRO, UI_LOOPER, UI_SCENE, UI_SETTINGS, UI_STAGE }`.
- Navigation per design doc §17 (HOME cycles top modes; ENC push enters edit;
  LEFT/RIGHT presets; long-press shortcuts).
- All on-screen text uppercase where the 5×7 font only covers 0x20–0x5A
  (already lowercased to upper in `fb_putc`).
- Meters and bars use `fb_rect()` with integer widths; no sub-pixel.
- Footer hint line is scale 1, always present, context-sensitive.

## Golden frame tests

- The 7 golden hashes in `flip_scripted_input_test.c` will change. Regenerate
  with `FLIP_PRINT_GOLDEN=1 ./build/flip_scripted_input_test`, paste the new
  values, and explain the visual change in the commit message.
- Add new golden cases for CHAIN, TUNER, METRONOME, LOOPER, SETTINGS, STAGE
  when those screens land (one hash per state).

## Acceptance criteria

- `make` and `make test` pass (all existing + new tests).
- `make flip_scripted_input_test` passes with updated goldens.
- A frame dump (`--dump-frame`) of HOME visually matches `ui-mockup.html`.
- No regressions in audio hash tests.

## Out of scope (do not implement now)

- Bold 8×12 header font (follow-up).
- Icons beyond geometric glyphs.
- Light theme.
- Touch input (device has buttons only).

## Deliver

One commit per screen (or per logical group), each with regenerated goldens and a
short rationale. Update `firmware/docs/firmware-design.md` if any interaction changes.
