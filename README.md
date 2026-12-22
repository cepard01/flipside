# flipside — Open-source Firmware for M-VAVE / Donner Pocket AMP

This repository contains:

1. **Reverse-engineering notes** of two existing open-source firmwares for the same
   hardware (M-VAVE / Donner Pocket AMP, JieLi AC791N / WL82, `pi32v2`):
   - `reverse-engineering/_repos/Pendel` — cloned from hugelton/Pendel (v1.1.0, GPL-3.0-only)
   - `reverse-engineering/notes/` — read-only RE reports:
     - `01-pendel-platform.md` — hardware, boot, flash, OTA, UI
     - `02-pendel-dsp.md` — DSP, effects, tape/ADPCM, tuner, metronome
     - `03-onyx-platform.md` — Onyx hardware, partitions, SysEx/BLE, recovery
     - `04-onyx-dsp.md` — Onyx DSP, NAM, CAB, presets, UI, QA
   - `reverse-engineering/nota_final_firmware_proprio.md` — synthesis + legal stack + 6-phase plan

2. **Firmware base** (`firmware/`) — a new open-source firmware (GPL-3.0-only) built from
   scratch on top of the RE findings, with a **1:1 hardware emulator** so you can develop
   on PC before flashing the real device.

## Hardware target

| Item | Value |
|------|-------|
| SoC | JieLi AC791N / WL82 |
| CPU | pi32v2 (32-bit) |
| Flash | 1 MiB SPI NOR (JEDEC `0x856014`) |
| Audio | ALNK0 I2S, 44118 Hz, 32-frame blocks |
| Display | ST7789 240×240 RGB565, SPI1 |
| Controls | 6 buttons + encoder + 2 pots (volume, battery) |
| USB | Device FS: MIDI + CDC + UAC |

## Repository layout

```
flipside/
├── firmware/                  # New open-source firmware (GPL-3.0-only)
│   ├── include/               # flip_hal.h, flip_dsp.h
│   ├── app/                   # flip_app.c — main loop, audio, state
│   ├── dsp/                   # flip_dsp.c — biquads, DC blocker, soft ceiling
│   ├── emu/                   # flip_emu.c — 1:1 hardware emulator (X11 + ALSA)
│   ├── tools/                 # make_fwsc.py — .fwsc packager
│   ├── app.ld                 # Linker script for pi32v2
│   ├── Makefile               # host (emu) + cross (pi32v2) builds
│   ├── build.sh               # cross-build wrapper
│   ├── LICENSE                # GPL-3.0-only
│   └── README.md              # firmware-specific docs
├── reverse-engineering/
│   ├── _repos/Pendel/         # cloned hugelton/Pendel (read-only)
│   ├── notes/                 # RE reports (01-04)
│   └── nota_final_firmware_proprio.md  # synthesis + legal + plan
└── README.md                  # this file
```

## Quick start

### 1. Build and run the emulator (no hardware needed)

```bash
cd firmware
make            # builds flipside_emu
make run        # builds and runs the emulator
```

Emulator keys: `h`/`p` previous/next preset, `←`/`→` select parameter,
`↑`/`↓` encoder edits it, `-`/`=` master volume, `Esc` quit.

The firmware now has a complete first effects chain (gate, compressor,
clean/crunch/high-gain drive, tone stack, 3-band EQ, FIR cab, tap-tempo
delay, reverb, limiter), 4 factory presets with editing UI, optional
single-threaded ALSA audio with silent fallback, a headless mode, and
offline tests (`cd firmware && make test`).

### 2. Cross-compile for the real chip

Requires the JieLi toolchain (`clang -target pi32v2`):

```bash
JIELI_ROOT=/path/to/jieli/toolchain ./firmware/build.sh
# Output: firmware/build/flipside.bin
```

Then package with:

```bash
python3 firmware/tools/make_fwsc.py firmware/build/flipside.bin flipside.fwsc
```

## Legal / licensing

- The **new firmware** (`firmware/`) is GPL-3.0-only.
- The **Pendel** reference firmware is GPL-3.0-only (app) / MPL-2.0 (hardware layer `pendel-bsp`).
- The **Onyx** reference firmware is GPL-3.0-only.
- If you derive from Pendel/Onyx code, your work must remain GPL-3.0-only.
- The JieLi SDK files (`uboot.boot`, `cfg_tool.bin`, `eq_cfg_hw.bin`) are Apache-2.0 and
  must be downloaded separately from `pkgman.jieliapp.com` — they are **not** in this repo.

## Safety

Read [`firmware/docs/flash-safety.md`](firmware/docs/flash-safety.md) first.
**Always back up your device's full flash (1 MiB, twice, byte-compared)
before flashing anything.** Current `.fwsc` packager output is not yet
verified installable on real hardware (SFC encryption pending) and must
not be flashed yet.

Not affiliated with M-VAVE or Donner.
