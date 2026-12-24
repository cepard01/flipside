# Flipside — Open-source Firmware for M-VAVE / Donner Pocket AMP

Open-source custom firmware for the **M-VAVE / Donner Pocket AMP** (JieLi
AC791N / WL82, `pi32v2` core), built around a **1:1 hardware emulator** so you
can develop and test everything on your PC before flashing the real device.

> ⚠️ Early work in progress. Not affiliated with M-VAVE or Donner.

## Reverse Engineering Status (Target Firmware: Pocket AMP_105 / Onyx)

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
- **GPIO buttons, encoder, ADC pots** — keyboard-mapped (`h`=HOME, `p`=PARA, `-`/`+`=VOL, arrows, Enter=PUSH)
- **Watchdog, timers, millis/micros**

The same `app/` and `dsp/` sources compile for both the emulator and the chip.

## Base first

FLIPSIDE is being built base-first (Pedro's order, 2026-12-22): an
armored foundation before features. `make check` is the gate —
`-Werror` build, unit/fuzz/long-run tests, ASan/UBSan, static
analysis. See `docs/architecture.md` (invariants + feature gate),
`docs/parity-map.md` (stock parity by design), `docs/flash-safety.md`
and `docs/release-checklist.md`. Tuner/looper landed through
that gate; A<->B morph followed 2026-12-24 (`docs/morph.md`):
two timbres per preset, permille sweep, capture B, encoder /
expression / CC24 / footswitch ramp+hold+auto controls.

## Build

### Host (emulator) — recommended for development

```bash
cd firmware
make            # builds flipside_emu
make run        # builds and runs the emulator
```

Emulator keys (PLAY screen at boot; HOME toggles the CHAIN list):
- `h` / `H` — HOME button (PLAY <-> CHAIN parameter list)
- `Enter` — knob PUSH (PLAY: open CHAIN EDIT; CHAIN: SELECT <-> EDIT)
- `←` / `→` — LEFT / RIGHT (PLAY: previous/next preset; CHAIN: select parameter; both together in CHAIN save the preset to the flash bank)
- `p` / `P` — PARA button (PLAY only: next preset, emulator alias)
- `-` / `=` — VOL- / VOL+ (preset master volume -/+ 5)
- `↑` / `↓` — encoder (CHAIN SELECT: move selection; EDIT/PLAY: edit)
- `Esc` — quit

Headless / CI usage:

```bash
./build/flipside_emu --headless --frames 120 --tone --dump-frame frame.ppm
make test   # offline DSP/UI/input tests + .fwsc packager tests
```

Audio is optional: ALSA is detected at build time; without ALSA or a
sound device the emulator runs silent instead of crashing. `--tone`
feeds a synthetic DI riff into the chain. `--live` plays like a real
pedalboard — guitar in via an ALSA capture thread + ring buffer,
through the same DSP chain, out via ALSA playback
(`--input-device/--output-device/--live-channel/--live-mock`;
capture failure falls back to `--tone`). See `docs/live-audio.md`.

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
- [x] Preset storage in flash (128-slot journal bank wired into the
      app: load on boot/navigation, explicit save, factory fallback;
      emulator-verified, hardware region UNVERIFIED — see
      `docs/architecture.md`)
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