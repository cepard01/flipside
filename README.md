<p align="center"><img src="assets/banner.png" alt="FLIPSIDE — Flip your tone." width="100%"></p>

<p align="center">
  <img alt="License GPL-3.0-only" src="https://img.shields.io/badge/license-GPL--3.0--only-22D3EE">
  <img alt="Platform AC791N" src="https://img.shields.io/badge/platform-JieLi%20AC791N-2DD4BF">
  <img alt="Status emulator-proven" src="https://img.shields.io/badge/status-emulator--proven%2C%20not%20flashed-F59E0B">
  <img alt="Stock coverage" src="https://img.shields.io/badge/stock%20coverage-~62%25-22D3EE">
</p>

# FLIPSIDE

**Flip your tone.** Original open-source firmware for the M-VAVE / Donner
Pocket AMP (JieLi AC791N/WL82, pi32v2), built clean-room with a 1:1 chip
emulator so everything is proven on PC before any hardware is touched.

> ⚠️ **Not flashed, not hardware-proven.** FLIPSIDE runs and is tested in
> the host emulator and the 1:1 Pocket AMP emulator. Flashing stays locked
> until a 1 MiB backup exists and recovery is rehearsed —
> see [`firmware/docs/flash-safety.md`](firmware/docs/flash-safety.md).

<p align="center"><img src="assets/screens.png" alt="FLIPSIDE screens" width="100%"></p>

## Stock coverage — measured 2026-12-23

Honest comparison against the official Pocket AMP firmware. Percentages
count *working, tested* behavior in the emulators — not code presence,
not plans. Full detail: [`firmware/docs/parity-map.md`](firmware/docs/parity-map.md).

| Category | Stock | FLIPSIDE | Coverage |
|---|---|---|---:|
| Presets | 80 slots, 80 factory | 80 slots (P01–P80), 4 factory voicings, save/rename/backup | **70%** |
| Blocks | 8 blocks, reorderable | GATE COMP DRIVE AMP MOD CAB DLY REV, pre-tails reorder | **90%** |
| Amp models | 20 | 6 AMP + 4 DRIVE, original voicings | **40%** |
| Cab sims / IR | 20 + user IR | 3 cabs + user IR ≤128 taps (RAM only) | **35%** |
| MOD / DLY / REV | full sets | 4 + 4 + 4 models, stereo MOD | **80%** |
| Tuner / metronome / looper | tuner | tuner + metronome + 3 s looper w/ overdub/reverse | **100%** |
| UI | 240×240 panel UI | 16 screens, signal-chain HOME, dialogs, rename | **90%** |
| USB | MIDI + audio + editor | USB-MIDI + editor SysEx; **no USB audio** | **60%** |
| Bluetooth | BLE control + audio | BLE-MIDI decoder only; **radio UNVERIFIED, no BT audio** | **25%** |
| Footswitch / expression | Chocolate Plus | CC20–23 assignable + CC11 expression (virtual peer) | **70%** |
| Persistence | presets survive power | journal bank, atomic, power-cut tested (emulator) | **90%** |
| Battery / power | gauge + states | `--%` honest placeholder, channel UNVERIFIED | **10%** |
| Firmware update | `.fwsc` OTA | packager + dry-run planner; SFC/container unproven | **20%** |
| **Overall vs stock** | | | **~62%** |

**Beyond stock:** global 5-band EQ, setlist, KEYS FM synth (16 voices),
live pedalboard mode in the host emulator, backup/restore, NAM A2-Lite
benchmark (dedicated-mode only). **Parked by design:** A↔B morph, the
original FLIPSIDE differentiator, until the base is hardware-proven.

### Test evidence (2026-12-23, local HEAD)

| Check | Result |
|---|---|
| `make test` (host suites, panel parity, fwsc, flash-plan, DI render, live-mock) | ✅ PASS |
| Cross-compile pi32v2 | ✅ `flipside.bin` 151,228 B |
| Chip emulator realtime, 4 factory presets | ✅ 3915 halves/6000 ms each, peaks 1455–7260 |
| LCD frames in realtime run | ⚠️ CLEAN 29 vs floor 30 (known, audio exact) |
| `make check` sanitizers | ⚠️ timed out on this VM, not a failure verdict |
| Real hardware | ❌ never flashed — backup rule |

## Quick start

```bash
cd firmware && make emu

# Live pedalboard: guitar in, FLIPSIDE DSP, sound out
./build/flipside_emu --live --preset 2
./build/flipside_emu --live --input-device pipewire --preset 3

# Offline DI render
./build/flipside_emu --di di.wav --render out.wav --preset 2

# Tests
make test
```

Live-audio routing (PipeWire/Pocket AMP as USB interface):
[`firmware/docs/live-audio.md`](firmware/docs/live-audio.md).

## Repository layout

```
flipside/
├── assets/          # branding: banner/logo (SVG+PNG), screen frames
├── firmware/        # the firmware (GPL-3.0-only) + host emulator
│   ├── app/ dsp/ hal/ emu/ tests/ tools/ docs/
├── emulator/        # 1:1 Pocket AMP emulator (boots stock/Onyx/Pendel/FLIPSIDE)
├── reverse-engineering/  # study notes (clean-room: facts, never copied code)
└── README.md
```

## Design

Cyan/teal on slate, no red. Color means state: cyan = selection,
teal = active, amber = warning. Archivo + IBM Plex Mono, sentence case,
hairlines over fills — tuned for a 240×240 ST7789, not for HTML.

<p align="center"><img src="assets/home.png" alt="FLIPSIDE HOME" width="420"></p>

## Legal

- FLIPSIDE firmware: **GPL-3.0-only**, original code.
- `pendel-bsp` hardware facts reused under MPL-2.0 with PA-MOD attribution.
- Stock/Onyx/Pendel app and DSP code is **never copied** — study only.
- No stock firmware binaries are committed to this repo.

## Safety

Read [`firmware/docs/flash-safety.md`](firmware/docs/flash-safety.md) first.
Never write real flash without a verified 1 MiB backup.
