# Memory map and RAM budget (AC791N / WL82)

Measured 2026-12-22 against repo evidence. Nothing here was measured
on hardware; every boundary below is UNVERIFIED on a real device.

## Sources

- `reverse-engineering/_repos/Pendel/firmware/bsp/examples/hwtest/app.ld`
  (pendel-bsp, MPL-2.0): XIP `0x02000120`, RAMTEXT `0x01C00000` 24 KiB,
  RAM `0x01C08000` 96 KiB, NOINIT `0x01C7C000` `0x3D50`, stacks
  `0x01C74100..0x01C7A000` / `0x01C7A100..0x01C7C000` with 256 B guard
  bands, `0x01C7FD50..` reserved (boot info, mailbox, vector table).
- Pendel app layout (`firmware/pa/app.ld`, layout facts only): RAM
  72 KiB at `0x01C08000`, POOL `0x01C1A000` length `0x59F00`
  (368 KiB) for big zeroed buffers, TRACE `0x01C73F00` 256 B.
- `firmware/bsp/docs/BOARD_IO.md`: DMA-usable SRAM span
  `[0x01C00000, 0x01C7FD50)`.
- `reverse-engineering/nota_final_firmware_proprio.md`: app SRAM from
  `0x01C00000`, large POOL arena zeroed at boot, crt0 copies
  `.ram_text`/`.data`, zeroes `.bss`.

Conclusion: SRAM is 512 KiB at `0x01C00000`, but partitioned. The
earlier "96 KiB RAM" reading (and the old `app.ld` granting a flat
512 KiB at `0x01C00000`) were both wrong: 96 KiB is only the hwtest
`.data/.bss` window, and the flat grant collided with RAMTEXT, the
stacks, NOINIT and the reserved boot area.

## FLIPSIDE layout (`firmware/app.ld`)

| Region  | Origin       | Size    | Contents |
|---------|--------------|---------|----------|
| xip     | `0x02000120` | 640 KiB | `.text`/`.rodata`, load images |
| ramtext | `0x01C00000` | 24 KiB  | `.ram_text` (flash-busy code: SPI NOR driver, 2,412 B) |
| (gap)   | `0x01C06000` | 8 KiB   | unused; debug STATUS at `0x01C07F00` |
| ram     | `0x01C08000` | 72 KiB  | `.data`, `.bss` |
| pool    | `0x01C1A000` | 368 KiB | `.pool` big zeroed buffers |
| trace   | `0x01C73F00` | 256 B   | reserved, untouched |
| stacks  | `0x01C74000` | 32 KiB  | user + supervisor, 256 B guards |
| noinit  | `0x01C7C000` | `0x3D50`| crash record, survives resets |
| reserved| `0x01C7FD50` | —       | boot info, mailbox, vectors `0x01C7FE00` |

Linker ASSERTs fail the cross link if `.bss`, `.pool`, `.text` or the
`.data` load image overflow their regions.

## Consumers (cross build, 2026-12-22)

Before this change: `.text` 37,564 B, `.data` 20 B, `.bss` 213,812 B
all granted from `0x01C00000` (colliding with RAMTEXT/stacks).

Symbol audit of that `.bss`:

| Symbol | Bytes | Notes |
|--------|-------|-------|
| `fb` (framebuffer) | 115,200 | 240x240 RGB565, full frame |
| `flip_fx` (DSP chain) | 96,824 | delay line 79,412 (900 ms mono int16), reverb combs/allpasses ~16,160, rest state/coefs |
| HAL audio buffers | 1,024 | in/out double buffers |
| `lcd_row` | 480 | LCD DMA staging row |
| everything else | ~300 | presets, control, store, bank state |

After: `fb` and `flip_fx` are placed in `.pool` (section attribute,
chip build only; host is a no-op), reverb buffers are exact-length
flat arrays (-1,992 B). Measured cross ELF 2026-12-22 (main
0400eb3): `.text` 37,908 B, `.ram_text` 2,412 B, `.data` 24 B,
`.bss` 5,020 B in the 72 KiB RAM window, `.pool` 210,048 B of
368 KiB — 166,784 B pool free for future IR,
looper or morph state. The 900 ms delay maximum and the full
framebuffer are kept: both fit honestly, so no musical or UI
tradeoff was needed. If POOL pressure appears later, the documented
levers are a line-buffer UI (-~114 KiB) and a shorter delay max
(-88 B per ms), in that order.

## Gates

- `app.ld` ASSERTs: hard per-region limits at cross-link time.
- `tools/check_base.py`: portable BSS budget 352 KiB (host proxy);
  looper mu-law buffer (132,354 B, .pool) leaves ~22 KiB POOL
  headroom; bump consciously.
- Per-function stack budget 512 B (existing gate); user stack is
  ~24 KiB, supervisor ~8 KiB.
