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
| `dsp/` | DSP primitives: biquads, DC blocker, soft ceiling, gain |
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

## Build

### Host (emulator) — recommended for development

```bash
cd firmware
make            # builds flipside_emu
make run        # builds and runs the emulator
```

Emulator keys:
- `h` / `H` — HOME button
- `p` / `P` — PARA button
- `-` / `=` — VOL- / VOL+
- `↑` / `↓` — encoder (left/right)
- `←` / `→` — LEFT / RIGHT buttons
- `Esc` — quit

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
- [x] Application base (main loop, audio processing, input)
- [x] 1:1 emulator (X11 display + ALSA audio)
- [ ] Effects chain (drive, filter, delay, reverb...)
- [ ] Amplifier models + tone stack
- [ ] Presets / settings storage
- [ ] `.fwsc` packaging tool
- [ ] Flash layout matching the Pocket AMP (app `0x4000`, staging `0xB8000`, etc.)

## License

GPL-3.0-only. See `LICENSE`.

## Safety

This firmware writes to SPI flash on the real device. **Always back up your
device's full flash (1 MiB) before flashing anything.** A bad flash can brick
the unit; recovery requires the JieLi mask-ROM download mode (`jl-uboot-tool`)
or an external RP2040 transporter dongle.
