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

   Product design (end-to-end, no code yet): `firmware/docs/firmware-design.md` — screens,
   menus, navigation, stage/study modes, color system, roadmap.

## Reverse Engineering Status

### Status Legend
- ✅ **Complete** — Fully documented, understood, reproducible
- 🔄 **In Progress** — Partial understanding, work ongoing
- ❌ **Not Started** — Not yet analyzed
- ⚠️ **Unverified** — Documented but not hardware-validated

### Progress Map (as of 2026-12-22)

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                    POCKET AMP FIRMWARE REVERSE ENGINEERING                  │
├─────────────────────────────────────────────────────────────────────────────┤
│                                                                             │
│  PACKAGE & CONTAINER LAYER              STATUS    NOTES                     │
│  ├─ .fwsc / .ufw container format        ✅       Fully documented          │
│  ├─ Product marker encoding              ✅       "Pocket AMP_105"          │
│  ├─ UFW header + file table              ✅       8 entries, XOR 0xFFFF     │
│  ├─ Entry encryption (ENC stream)        ✅       Types 52, 251, 161        │
│  ├─ CRC16-CCITT (XMODEM)                 ✅       Polynomial 0x1021, init 0 │
│  └─ CRC32 (zlib)                         ✅       Manifest only             │
│                                                                             │
│  FLASH LAYOUT & PARTITIONS              STATUS    NOTES                     │
│  ├─ Head area (0x0-0x4000)               ✅       SPL, isd_config, JLFS     │
│  ├─ App area (0x4000-0xB5000)            ✅       SFC encrypted             │
│  ├─ VM/OTA staging (0xB5000-0xBD000)     ✅       Documented                │
│  ├─ BTIF (0xBD000-0xBE000)               ✅       Documented                │
│  ├─ OTP (0xBE000-0xBF000)                ✅       Documented                │
│  ├─ USR (0xBF000-0xFF000)                ✅       Documented                │
│  └─ key_mac (0xFF000-0x100000)           ✅       Documented                │
│                                                                             │
│  APP AREA STRUCTURE                     STATUS    NOTES                     │
│  ├─ SFC block cipher                     ✅       32-byte blocks, key 0x980F│
│  ├─ File table (app_area_head)           ✅       app.bin, cfg_tool, EXT    │
│  ├─ app.bin (723,060 bytes)              ✅       Extracted, CRC verified   │
│  ├─ cfg_tool.bin (383 bytes)             ✅       Extracted                 │
│  ├─ EXT_RESERVED table (128 bytes)       ✅       Documented                │
│  └─ Max custom app size                  ✅       724,185 bytes             │
│                                                                             │
│  ENCRYPTION SCHEMES                      STATUS    NOTES                     │
│  ├─ XOR/ENC stream (header/JLFS/UFW)     ✅       Self-inverse, CRC16-CCITT │
│  ├─ SFC (app area)                       ✅       Per-block key derivation  │
│  ├─ .fwsc product marker                 ✅       (c + i + 1) & 0xFF       │
│  └─ Chip key derivation                  ✅       isd_config.ini -> 0x980F  │
│                                                                             │
│  HARDWARE INTERFACES                     STATUS    NOTES                     │
│  ├─ ALNK0 audio (I2S-like)               ✅       44118 Hz, 32-frame blocks │
│  ├─ ST7789 LCD (SPI1)                    ⚠️       Init seq UNVERIFIED       │
│  ├─ GPIO (buttons, encoder, pots)        ✅       Pin mappings documented   │
│  ├─ SARADC (volume PA10, battery PC10)   🔄       Registers known, impl WIP │
│  ├─ USB Device FS (MIDI+CDC+UAC)         🔄       Endpoints known, stack WIP│
│  ├─ SPI NOR Flash (Puya P25Q80)          ✅       JEDEC 0x856014, 4KB sect  │
│  └─ Clock/PLL (24 MHz xtal, 360 MHz)     🔄       Needs hardware validation │
│                                                                             │
│  BOOT & RECOVERY                         STATUS    NOTES                     │
│  ├─ SPL (uboot.boot)                     ✅       Extracted from head       │
│  ├─ isd_config.ini (chip key)            ✅       Extracted from head       │
│  ├─ Mask-ROM download mode               ✅       jl-uboot-tool documented  │
│  ├─ RP2040 Transporter dongle            ✅       Hardware rescue documented│
│  ├─ Soft-key SysEx → UBOOT               ✅       Documented                │
│  ├─ Watchdog (P33)                       ✅       Registers documented      │
│  └─ Self-rescue (5s, 2 boots)            ✅       Documented                │
│                                                                             │
│  FIRMWARE COMPONENTS                     STATUS    NOTES                     │
│  ├─ Onyx app.bin (723 KB)                ✅       Extracted, pi32v2 binary  │
│  ├─ OTA loader (usb_hid_ota.bin)         ✅       19,969 bytes, plaintext   │
│  ├─ DSP chain (Pendel)                   ✅       Q15, 11 effects, looper   │
│  ├─ DSP chain (Onyx)                     ✅       Q21, 8 slots, NAM, CAB    │
│  ├─ UI framework (Pendel)                ✅       ST7789, scaled font       │
│  ├─ UI framework (Onyx)                  ✅       BLE editor, web editor    │
│  ├─ Preset system (Pendel)               ✅       Append-only journal       │
│  ├─ Preset system (Onyx)                 ✅       Flash bank + factory      │
│  └─ Editor protocol (SysEx)              ✅       Framing + parser done     │
│                                                                             │
│  FLIPSIDE IMPLEMENTATION                 STATUS    NOTES                     │
│  ├─ Emulator (X11 + ALSA)                ✅       Runs, 25 tests pass       │
│  ├─ DSP chain (gate→comp→drive→EQ→cab    ✅       Q21, 4 factory presets    │
│  │  →delay→reverb→limiter)                                           │
│  ├─ Preset journal (append-only, GC)     ✅       Dual-half, CRC32          │
│  ├─ Atomic NOR store (dual-slot)         ✅       CRC + sequence            │
│  ├─ Editor protocol (SysEx)              ✅       Framing + parser          │
│  ├─ Control plane (debounce, encoder)    ✅       MIDI CC/PC mapping        │
│  ├─ hal_jieli.c skeleton                 🔄       Registers, LCD, ALNK, WDT │
│  ├─ hal_jieli.c SARADC                   ❌       Not implemented           │
│  ├─ hal_jieli.c SPI1 DMA                 ❌       Not implemented           │
│  ├─ hal_jieli.c USB stack                ❌       Not implemented           │
│  ├─ JieLi pi32v2 toolchain               ❌       Not installed             │
│  ├─ Cross-compile for chip               ❌       Blocked on toolchain      │
│  ├─ .fwsc packager (SFC encryption)      🔄       Plaintext only currently  │
│  └─ Hardware validation                  ❌       Pending flash             │
│                                                                             │
└─────────────────────────────────────────────────────────────────────────────┘

**Overall Reverse Engineering: ~90% Complete**
- Package/flash/encryption: ✅ 100%
- Hardware interfaces: ~80% (LCD init unverified, USB/SARADC WIP)
- Flipside implementation: ~60% (emulator done, chip HAL incomplete)
```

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
│   ├── _repos/pocketonyx/     # Onyx reference implementation
│   ├── notes/                 # RE reports (01-04)
│   ├── firmware-analysis/     # Extracted binaries + analysis docs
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
