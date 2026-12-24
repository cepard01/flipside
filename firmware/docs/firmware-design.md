# FLIPSIDE device UI design (as implemented)

240x240 ST7789-class LCD, RGB565, MADCTL 0x60, drawn through
`flip_lcd_draw_rect()` from a static framebuffer. Single entry
`flip_app_render_ui()` called by `flip_app_main_iter()`. C11, no
heap in render, integer bars only, 5x7 font at scale 1/2/3
(`fb_putc`/`fb_puts`), uppercase text, footer scale 1 always.
Deterministic frame hash: golden frames in
`tests/flip_scripted_input_test.c` (regenerate with
`FLIP_PRINT_GOLDEN=1 ./build/flip_scripted_input_test | grep golden`,
justify in the commit). Visual mockup: `ui-mockup.html`.

## Tokens (RGB565)

| Token | Value | Use |
|---|---|---|
| bg | 0x0841 | screen background (STAGE: 0x0000) |
| panel | 0x2945 | top bar, overlay |
| fg | 0xFFFF | primary text |
| muted | 0x4208 | disabled/off, bar track |
| primary | 0x18C6 | on-dot, morph/cents bar |
| secondary | 0x4338 | related-param text |
| accent | 0x07E0 | active/selected (always also inverted) |
| warn | 0xFC60 | dirty `*`, shell labels, VOL overlay |
| destructive | 0xF800 | clipping (also `CLIP` text), REC, muted |
| cyan | 0x07FF | brand FLIP, IN meter |
| orange | 0xFC60 | brand SIDE, OUT meter |

Color is never the sole indicator: active inverts, dirty shows
`*`, clipping shows `CLIP`, off reads `OFF`.

## Screens (`ui_mode_t`)

HOME cycles top modes: HOME -> CHAIN -> TUNER -> METRO -> LOOPER
-> SCENE -> SETTINGS -> STAGE -> HOME. PARAM is a sub-screen
(PUSH from HOME/STAGE/CHAIN, PUSH or HOME returns to CHAIN).

1. **HOME** — top bar (brand, screen, P01/40, dirty `*`), large
   preset name, 2x4 FX grid (GATE COMP DRV TONE / EQ CAB DLY REV,
   accent+inverted on, muted off), selected param + bar, IN/OUT
   meters, footer. LEFT/RIGHT presets, encoder quick-edit.
2. **CHAIN** — 6-row scrolling window over the 10 editable
   params, selected row inverted accent, module on/off dot +
   ON/OFF label. Encoder/LEFT/RIGHT select, PUSH edits (PARAM),
   LEFT+RIGHT chord saves.
3. **PARAM** — param name, large value, bar, range + curve from
   param metadata, neighbour params. Encoder edits, LEFT/RIGHT
   switch param, chord saves.
4. **TUNER** — shell: `--`, NO SIGNAL, cents bar with centred
   needle, mute stub (PUSH). No pitch detector yet; never fakes
   a note.
5. **METRO** — shell: BPM large, 4/4, beat LEDs from HAL clock,
   tap tempo (PUSH), encoder/LEFT/RIGHT BPM. No click audio yet.
6. **LOOPER** — shell: STOP/REC/PLAY transport (PUSH), progress
   bar (clock placeholder, labelled SHELL), speed (LEFT/RIGHT,
   encoder), reverse (PARA). No loop buffer yet.
7. **SCENE** — A/B/C/D snapshot cards (ACTIVE/SAVED/EMPTY,
   drive/master per scene). LEFT/RIGHT/PUSH apply a scene
   (empty clones the live sound, tails preserved), PARA
   snapshots the live sound into the next scene; morph bar
   (encoder) sweeps A<->B live (long PUSH captures B, long
   PARA toggles auto-morph; docs/morph.md).
8. **SETTINGS** — OUTPUT profile, DITHER, MASTER are real preset
   state (dirty on edit); BRIGHTNESS is a stub (no backlight
   driver) and never dirties. Encoder scrolls, PUSH toggles edit.
9. **STAGE** — high-contrast HOME: black bg, huge P## + preset
   name, master bar, big meters. Same controls as HOME.

VOL-/+ step preset master by 5 on every screen with the VOL
overlay; volume pot is a runtime trim with the same overlay
(see `flip_app.h`). Save chord works in CHAIN/PARAM only.

## Divergences from stock panel behavior

Pinned in `tests/flip_panel_parity_test.c` + `parity-map.md`:
HOME cycles 8 top modes (first press still opens the chain
list, matching stock HOME); PARA is an emulator-only next-preset
alias; HOME/STAGE encoder quick-edits; VOL+/- is a dirty preset
edit; pot is runtime trim; save is an explicit chord. Long-press
shortcuts are not wired in the app yet (control-plane long-press
exists in `flip_control`, app input is edge-only) — deferred,
not faked.
