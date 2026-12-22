# Flipside — Open-source Firmware for M-VAVE / Donner Pocket AMP

Open-source custom firmware for the **M-VAVE / Donner Pocket AMP** (JieLi
AC791N / WL82, `pi32v2` core), built around a **1:1 hardware emulator** so you
can develop and test everything on your PC before flashing the real device.

> ⚠️ Early work in progress. Not affiliated with M-VAVE or Donner.

## What's in this repo

| Directory | Contents |
|-----------|----------|
| `include/` | Public headers: `flip_hal.h` (hardware abstraction), `flip_dsp.h` (fixed-point Q21 DSP) |
| `app/` | Application base: main loop, audio block processing, state |
| `dsp/` | DSP primitives (`flip_dsp.c`) + full effects chain (`flip_fx.c`) |
| `tests/` | Offline verification (`make test`, no sound card/X11 needed) |
| `docs/` | Flash-safety guide and hardware notes |
| `emu/` | **1:1 hardware emulator** (X11 display + ALSA audio) |
| `tools/` | Firmware packaging tools (`.fwsc` builder) |
| `build/` | Build output (gitignored) |

## The emulator (1:1 hardware simulation)

The emulator in `emu/flip_emu.c` simulates the real hardware so you can develop
without risk of bricking:

- **SPI NOR flash 1 MiB** — faithful NOR semantics (can only clear bits `1→0`, sector erase)
- **SRAM / POOL** — same memory map as the chip
- **ST7789 display 240×240 RGB565** — X11 window
- **ALNK0 I2S audio** — ALSA playback at 44118 Hz, 32-frame blocks
- **GPIO buttons, encoder, ADC pots** — keyboard-mapped (`h`=HOME, `p`=PARA, `-`/`+`=VOL, arrows=encoder)
- **Watchdog, timers, millis/micros**

The same `app/` and `dsp/` sources compile for both the emulator and the chip.

## Base first

FLIPSIDE is being built base-first (Pedro's order, 2026-12-22): an
armored foundation before features. `make check` is the gate —
`-Werror` build, unit/fuzz/long-run tests, ASan/UBSan, static
analysis. See `docs/architecture.md` (invariants + feature gate),
`docs/parity-map.md` (stock parity by design), `docs/flash-safety.md`
and `docs/release-checklist.md`. Morph/tuner/looper land only through
that gate.

## Build

### Host (emulator) — recommended for development

```bash
cd firmware
make            # builds flipside_emu
make run        # builds and runs the emulator
```

Emulator keys:
- `h` / `H` — HOME button (previous preset)
- `p` / `P` — PARA button (next preset)
- `-` / `=` — VOL- / VOL+ (master volume)
- `↑` / `↓` — encoder (edit selected parameter)
- `←` / `→` — LEFT / RIGHT buttons (select parameter)
- `Esc` — quit

Headless / CI usage:

```bash
./build/flipside_emu --headless --frames 120 --tone --dump-frame frame.ppm
make test   # offline DSP/UI/input tests + .fwsc packager tests
```

Audio is optional: ALSA is detected at build time and pumped
single-threaded from the main loop; without ALSA or a sound device the
emulator runs silent instead of crashing. `--tone` feeds a synthetic DI
riff into the chain.

### Cross-compile for the chip (JieLi pi32v2)

Requires the JieLi toolchain (`clang -target pi32v2`, `pi32v2-ld`).

```bash
JIELI_ROOT=/path/to/jieli/toolchain ./build.sh
# or:
make cross JIELI_ROOT=/path/to/jieli/toolchain
```

Output: `build/flipside.bin` — ready to be packaged into `flipside.fwsc` with
the tools in `tools/`.

## Project status

- [x] HAL interface (`flip_hal.h`)
- [x] DSP primitives (biquad, DC blocker, soft ceiling, Q21/Q15)
- [x] Effects chain (`flip_fx.c`): gate, compressor, clean/crunch/
      high-gain drive, Bass/Mid/Treble tone stack, 3-band parametric EQ,
      FIR cab simulation, tap-tempo delay, Schroeder reverb, master,
      soft-ceiling limiter, TPDF dither — first complete implementation,
      verified offline, not yet tuned on real hardware
- [x] 4 factory presets (Clean, Crunch, High Gain, Lead) with
      navigation + parameter editing and a real UI (meters, effect
      indicators, parameter bar)
- [x] 1:1 emulator (X11 display, optional single-threaded ALSA audio,
      headless mode, NOR flash model)
- [x] `.fwsc` packager with manifest/checksums + NOR install simulation
      (**not yet installable on real hardware**: SFC encryption is not
      implemented/verified — see `docs/flash-safety.md`, do not flash)
- [ ] Preset storage in flash
- [ ] Cross-build verified with the JieLi pi32v2 toolchain
- [ ] On-hardware bring-up (BSP, LCD init, audio ISR)

## License

GPL-3.0-only. See `LICENSE`.

## Safety

Read [`docs/flash-safety.md`](docs/flash-safety.md) before touching real
hardware. **Always back up your device's full flash (1 MiB, twice,
byte-compared) before flashing anything.** A bad flash can brick the unit;
recovery requires the JieLi mask-ROM download mode (`jl-uboot-tool`) or an
external RP2040 transporter dongle. Current `.fwsc` output must not be
flashed yet (see the guide).
