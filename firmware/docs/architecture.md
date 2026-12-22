# FLIPSIDE architecture and base invariants

Base first: no feature lands until it passes the gate at the bottom of
this document. This file is the contract future code is reviewed against.

## Layers

```
app/    presets, parameter editing, UI, main loop (portable)
dsp/    fixed-point DSP primitives + effects chain (portable)
include/ flip_hal.h (hardware contract), flip_dsp.h, flip_fx.h
emu/    PC emulator implementing the HAL (X11, ALSA, NOR model)
tools/  .fwsc packager/verifier (host Python)
tests/  offline verification with stub HAL (real app/DSP sources)
```

The same `app/` + `dsp/` sources compile for the emulator and for the
pi32v2 chip. Only the HAL implementation differs. Emulator-only code must
never leak into `app/` or `dsp/`.

## Timing / threading model

- Single-threaded everywhere. No audio thread (the ALSA pump runs from
  the main loop; this was a deliberate fix for SIGFPE/thread crashes).
- Audio: 44118 Hz, 32-frame blocks = 0.725 ms per block. The per-sample
  path is pure Q21 fixed point: no `pow/exp/log`, no heap, no locks, no
  I/O, no unbounded loops. Coefficients are precomputed in
  `flip_fx_set_params` (parameter-change time only).
- UI renders at ~60 fps into a 240x240 RGB565 framebuffer.
- Latency budget: one block in + one block out = ~1.45 ms plus codec;
  anything adding block buffering must justify itself here.

## Memory budgets

- No heap allocation in `app/`/`dsp/` (static state only). The emulator
  may allocate at init (SRAM model) and must handle failure.
- `flip_fx_chain_t` is a few tens of KiB (delay line 900 ms int16 +
  reverb buffers); allocate statically, never on the stack.
- Stack: audio path uses small fixed arrays only (<= 32 frames). The
  240x240 framebuffer is static, not stack.
- Flash: 1 MiB NOR, app at 0x4000, OTA staging at 0xB8000, chip key
  0x980F. See `flash-safety.md`. Nothing writes real flash without two
  compared 1 MiB backups.

## Numeric invariants

- Host samples int16 Q15; internal Q21 with headroom clamp at +/-32.0.
- Every arithmetic helper saturates. Negation is saturating
  (`flip_q21_neg_sat`): `-INT32_MIN` is UB and must never be written.
- Never left-shift a possibly-negative value (UB); multiply instead.
- Every public entry point NULL-guards its pointers.
- `flip_fx_set_params` clamps every field, including normalizing the
  `dither` bool via byte read (corrupt storage must not create an
  invalid `_Bool` load).
- Feedback buffers flush to zero below ~8 Q15 LSBs, so silence in
  guarantees silence out in finite time (no limit cycles).

## Error-handling policy

- HAL functions return 0 on success, negative on failure; they validate
  pointers, ranges and overflow (`addr > SIZE - len`, never
  `addr + len > SIZE`).
- Missing ALSA device or display is never fatal in the emulator:
  degrade to silence/headless and log it.
- Parsers (`.fwsc`) reject truncated/corrupt/oversize input with a
  clean error, never a crash; fuzz tests enforce this.

## HAL contract (summary; flip_hal.h is authoritative)

- `flip_flash_write` programs NOR (1->0 only, no erase);
  `flip_flash_erase_sector` erases one aligned 4 KiB sector to 0xFF.
- `flip_lcd_draw_rect` clips to the display; source stride is the
  unclipped width.
- `flip_hal_ms/us` are monotonic (CLOCK_MONOTONIC in the emulator).
- Audio callback: `in_l/in_r` may be NULL (silence), `nframes <= 32`.

## Feature gate checklist

A feature (morph, tuner, looper, scenes, ...) may merge only when:

1. `make check` passes: `-Werror` build, unit tests, ASan/UBSan,
   static analysis.
2. It has offline tests with deterministic seeds, including corrupt /
   extreme inputs, and silence-in/silence-out still holds.
3. No heap, no libm transcendentals, no unbounded loops in the audio
   path; coefficients precomputed at parameter-change time.
4. State is statically allocated and its size is documented above.
5. English docs/comments, GPL-3.0-only, original code (Pendel/Onyx are
   study references only).
6. Nothing flashes real hardware; packaging changes keep the
   plaintext/SFC warning until encryption is proven against the loader.
