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
- UI renders into a 240x240 RGB565 framebuffer, full redraw +
  full-frame flush per render. Host emulator gates renders to
  ~60 fps; on the chip path a render is ~150 ms (hal_jieli.c
  comment; chip-emulator runs show ~10 LCD frames/s), throttled
  to 5 fps while USB audio streams. QA audit 2026-12-25 (host,
  shared VM, relative): worst screen HOME 358 us/frame, all 21
  screens 18-358 us host render -- the chip cost is the SPI
  flush, not the drawing. Dirty-row flush is the documented
  lever, blocked on consumers that assume a full frame per
  render (preset/UI audit captures).
- Latency budget: one block in + one block out = ~1.45 ms plus codec;
  anything adding block buffering must justify itself here.

## Memory budgets

- No heap allocation in `app/`/`dsp/` (static state only). The emulator
  may allocate at init (SRAM model) and must handle failure.
- `flip_fx_chain_t` measured 96,824 B BSS on host (delay line 900 ms
  int16 = ~79 KiB dominates); allocate statically, never on the stack.
  Host emulator text ~42 KiB; framebuffer 115,200 B static.
- Portable (`app/` + `dsp/`) size budgets, enforced mechanically by
  `tools/check_base.py` in `make check` (host `-O2` proxy until the
  pi32v2 cross-build can measure the real thing): text <= 400 KiB
  (384 -> 400 KiB 2026-12-25 QA audit: backup v3 + preset sets
  v2/v3/install choice + SFX MOD set landed unbumped, measured
  399,337 B at cbc602d, gate was failing; cross bin 296,056 B
  vs 397,312 B load gate. POOL capacity correction same audit:
  app.ld LENGTH 0x59F00 = 368,384 B, not 368 KiB/376,832 B as
  older notes below claim -- at cbc602d .pool was 368,064 B,
  only 320 B free; ble_ep/ble_bonds/cap/nam_w moved to .bss
  (72 KiB RAM window, ~31 KiB used) freeing POOL to 354,820 B,
  13,564 B headroom, cross .bss 44,408 B of 73,728 B)
  (measured 85,482 B after faithful-UI stage 0+1: 2bpp Archivo/Plex
  bitmap fonts + HOME, docs/ui-foundation.md; budget bumped
  32 -> 36 -> 44 -> 46 -> 48 -> 50 KiB across the DSP/UI blocks,
  50 -> 96 KiB for the font foundation — the app flash area
  is 659,456 B and the pi32v2 cross binary is 43,672 B against the
  397,312 B load-image gate before the preset bank, so portable
  text at 128 KiB keeps >65% flash headroom; bumped 96 -> 112 ->
  128 KiB across stages A/B/C font subsets, measured 121,722 B;
  128 -> 144 KiB for AMP/MOD DSP + model tables + schema v2,
  measured 136,524 B; 144 -> 148 KiB for USB-MIDI
  dispatch/descriptors + global 5-band EQ DSP/screen/editor,
  measured 148,180 B; 148 -> 152 KiB for setlist
  screen/navigation/persistence/editor, measured 152,930 B,
  cross bin ~140 KiB vs the 397,312 B gate; 152 -> 164 KiB for
  BLE-MIDI decoder + footswitch assignment + editor
  backup/restore + CONNECT/SYSTEM screens, measured 164,170 B,
  docs/connect-backup.md; 164 -> 168 KiB for KEYS FM synth,
  measured 167,722 B, cross bin 150,620 B; 168 -> 176 KiB for
  20 amp + 20 cab voicings / 80 factory presets + UAC1 audio +
  battery gauge, measured 178,311 B, cross bin 159,476 B; 176 -> 192 KiB for BLE ATT/GATT server + A2DP/RTP SBC unpacking + battery EST model, measured 190,645 B; 192 -> 208 KiB for portable BLE LL/L2CAP/SMP stack + SBC unpack stage, measured 205,189 B, cross bin 172,188 B; 208 -> 224 KiB for BLE radio HAL/scheduler + AES-CCM/c1/s1 crypto, measured 219,155 B host, cross bin not measured this block; 224 -> 256 KiB for BLE bonding persistence + LL control procedures + LE Secure Connections P-256/CMAC/f4/f5/f6, measured 247,051 B host, cross bin not measured this block;
  320 -> 336 KiB 2026-12-24 for the pitch/harmonizer
  (dsp/flip_pitch.c dual-tap shifter + PITCH screen + PH record
  extension), measured 331,941 B host, cross bin in README test
  evidence vs the 397,312 B load gate; 336 -> 352 KiB
  2026-12-24 for assignable LFO/envelope automation
  (dsp/flip_auto.c + AUTO screen + AU record extension),
  measured 350,727 B host, cross bin in README test evidence;
  352 -> 384 KiB 2026-12-24 as a single integrated bump for the
  four parallel blocks merged onto 2f045b9 (baseline already
  375,468 B from gap-equivalents + KEYS dedicated, unbumped):
  85 ms long-IR module +3,912 B (docs/ir85.md), BT-music
  coexistence scheduler/mixer +3,605 B
  (docs/bt-music-coexistence.md), split16 duplicate blocks
  +4,819 B (docs/split16.md), NAM 6-capture library +2,668 B
  (docs/nam-a2lite.md); measured integrated text 390,472 B,
  data 10,308 B, BSS 394,713 B (within 390 KiB); cross bin
  not re-measured at integration (no JieLi toolchain there);
  256 -> 288 KiB 2026-12-24: blocks G/H/I (BLE app wiring,
  power/OTA-sim/USB-host model, DSP quality) had already passed
  256 KiB without a bump, block J telemetry adds ~5.5 KiB,
  measured 279,524 B host, cross bin 213,852 B vs the 397,312 B
  load gate; 288 -> 320 KiB 2026-12-24 for NAM A2-Lite dedicated
  mode, measured 303,416 B host, cross bin 231,688 B),
  data <= 11,264 B
  (9,216 -> 11,264 B in the same integrated bump: baseline at
  2f045b9 measured 9,868 B, unbumped gap/KEYS tables, split16
  param rows +440 B for a measured integrated 10,308 B;
  IR85/BT-coexist/NAM-library add 0 data; 8,756 B after automation
  shape/sync/AUTO-row/param
  tables 2026-12-24; 7,980 B after KEYS expanded timbre/name
  tables; 7,436 B after pitch name/param tables;
  6,964 B after drum pattern/name tables;
  6,660 B after morph action/mode name tables; 6,128 B after amp/cab/preset tables + UAC1
  descriptors; rodata on chip), BSS <= 390 KiB (real SRAM budget:
  docs/memory-map.md) (measured 381,047 B host proxy after block J telemetry
  (~1.7 KiB log ring/counters, RAM window on chip: cross .bss
  27,888 B of 72 KiB, .pool unchanged ~19 KiB headroom);
  376,555 B after
  block G app BLE endpoint + bond store + GATT wired into the
  app/chip path; endpoint+bonds are .pool on chip, cross
  .pool 357,572 B of 376,832 B, ~19 KiB headroom; earlier
  369,998 B after
  UAC1 capture/playback rings (~4.2 KiB) + battery gauge;
  real cross .pool 352,452 B of 368 KiB, ~24 KiB headroom;
  earlier 364,888 B after BLE scratch + restore staging +
  USB backup-chunk reply scratch = framebuffer
  + chain + bank state + 132,354 B looper mu-law buffer + user
  IR state ~1.2 KiB; real cross .pool ~344 KiB of 368 KiB,
  ~21 KiB headroom left — morph state traded against that:
  morph engine + live param set are ~72 B of BSS, no POOL). Headroom is small on
  purpose: exceeding a
  budget means documenting the new state here and bumping the
  budget in the same commit, never silent growth.
- Stack: audio path uses small fixed arrays only (<= 32 frames). The
  240x240 framebuffer is static, not stack.
- Flash: 1 MiB NOR, app at 0x4000, OTA staging at 0xB8000, chip key
  0x980F. See `flash-safety.md`. Nothing writes real flash without two
  compared 1 MiB backups.

## Preset storage

The app is wired to the preset bank (`include/flip_bank.h`, 128-slot
append-only journal, two-half GC, CRC + commit-last atomicity):
boot and navigation load the stored record for the slot, falling
back to the factory preset when the slot is empty/corrupt or the
bank cannot open (both headers invalid and non-blank: nothing is
erased, saves fail, factory presets play). Saving is explicit —
LEFT+RIGHT chord in the CHAIN screen or `flip_app_save_preset()`
— and unsaved edits
(UI "*") are discarded by navigating away. The bank region is the
tail of the app area, `[0x65000, 0xA5000)` (2 x 32 sectors): the VM
region is only 96 KiB with OTA staging inside it, and
BTIF/OTP/USR/key_mac are protected. The load image must end before
0x65000 (`app.ld` ASSERT + Makefile bin-size gate). UNVERIFIED on
hardware: a loader rewriting the whole app area would erase
presets, so packager/loader preservation of this region is required
before any real flash. Verified offline by
`tests/flip_bank_app_test.c` (round-trip across a simulated reboot
via the emulator flash-persistence hook, corruption fallback,
sampled power-loss cuts during save).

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

- `flip_flash_write` programs NOR (1->0 only, no erase) and never
  crosses a 256 B page boundary in one call (callers chunk);
  `flip_flash_erase_sector` erases one aligned 4 KiB sector to 0xFF.
  Bounds are overflow-safe; zero-length read/write is a no-op.
- `flip_lcd_draw_rect` clips to the display; source stride is the
  unclipped width. Fully off-screen/NULL is an error, empty is a no-op.
- `flip_hal_ms/us` are monotonic (CLOCK_MONOTONIC in the emulator),
  0 before first init, never rewound by deinit/re-init.
- Audio setup accepts only the native 44118 Hz / 32-frame block;
  unsupported values are rejected, never silently ignored. Start
  requires setup, double start/re-setup while running is an error,
  stop/deinit are idempotent. Callback: `in_l/in_r` may be NULL
  (silence), `nframes <= 32`.
- Init is deterministic (erased flash, input defaults, no audio
  setup); double init without deinit is a no-op, not a reset. The
  emulator-only `flip_emu_set_flash_persistent` hook keeps the flash
  image across deinit/init to simulate a reboot (real NOR persists).
- Enforced offline by `tests/flip_hal_test.c` against the real
  emulator HAL (headless, `FLIP_EMU_NO_MAIN`), in `make test` and
  the ASan/UBSan gate. Emulator-only test hooks live in
  `emu/flip_emu.h`; portable code must never include it.

## Feature gate checklist

A feature (morph, tuner, looper, scenes, ...) may merge only when:

1. `make check` passes: `-Werror` build, unit tests, ASan/UBSan,
   static analysis (cppcheck when installed, plus GCC `-fanalyzer`
   over portable + emulator + tests whenever the compiler supports
   it, so analysis is never silently skipped on a plain GCC host),
   and `tools/check_base.py` invariants (no heap or
   unsafe string calls in `app/`/`dsp/`/`include/`, no libm
   transcendentals outside `dsp/flip_fx.c` coefficient design,
   per-function stack <= 512 B, no unbounded dynamic stack, portable
   text/data/BSS within the budgets above, and a reproducible build:
   portable objects compiled twice from different trees with debug
   info are byte-identical, no `__DATE__`/`__TIME__`/`__TIMESTAMP__`
   in portable code; the version stamp is the git hash, never a
   build timestamp).
2. It has offline tests with deterministic seeds, including corrupt /
   extreme inputs, and silence-in/silence-out still holds.
3. No heap, no libm transcendentals, no unbounded loops in the audio
   path; coefficients precomputed at parameter-change time.
4. State is statically allocated and its size is documented above.
5. English docs/comments, GPL-3.0-only, original code (Pendel/Onyx are
   study references only).
6. Nothing flashes real hardware; packaging changes keep the
   plaintext/SFC warning until encryption is proven against the loader.
