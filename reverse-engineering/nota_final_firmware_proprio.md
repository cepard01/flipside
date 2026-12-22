# Dossier — Building our own firmware (M-VAVE / Donner Pocket AMP, JieLi AC791N)

> Note: this file keeps its original Portuguese filename
> (`nota_final_firmware_proprio.md`) so existing references do not break;
> the content is in English, like the rest of the FLIPSIDE project.

**Project:** `flipside`
**Basis of analysis:** read-only reverse engineering of
- **Pendel** (hugelton/Pendel, v1.1.0, GPL-3.0-only + pendel-bsp MPL-2.0) — `_repos/Pendel`
- **Pocket Onyx** (28spawn/Onyx, v1.19, GPL-3.0-only) — `/home/cepos/Desktop/pocketonyx/custom-fw`

Detailed reports: `notes/01-pendel-platform.md`, `notes/02-pendel-dsp.md`, `notes/03-onyx-platform.md`, `notes/04-onyx-dsp.md`.

---

## 1. What we have in hand (fact)

| Item | Pendel | Onyx (Pocket Onyx) |
|------|--------|--------------------|
| Target | M-VAVE Pocket AMP | M-VAVE/Donner (same AC791N / WL82 SoC) |
| SoC/CPU | JieLi AC79 (WL82), pi32v2 32-bit | JieLi AC791N / WL82, pi32v2 (q32DSP) |
| Toolchain | JieLi clang `-target pi32v2 -mcpu=r3` | same (`PI32_CC`, `pi32v2-ld`, objcopy) |
| Flash | 1 MiB SPI NOR (JEDEC `0x856014`, P25Q80) | 1 MiB (same SFC policy / key `0x980F`) |
| RAM | ~72 KiB app + POOL ~368 KiB | ~96 KiB app + POOL 147,456 B |
| Audio | 44118 Hz, 32 frames/block (~725 µs) | 44.1 kHz, 64 samples/block (~1.451 ms) |
| Chain | IN → EFX1 → EFX2 → EFX3 → AMP → TAPE | 8 reorderable slots (DYN→DRIVE→AMP→CAB→EQ→MOD→DLY→REV) |
| UI | 240×240 ST7789 (init **not verified on hardware**) | 240×240 (ST7789 vs ST7735S — **discrepancy**) |
| Controls | 6 buttons (PH6/PH8/PH9/PA0/PA1/PA3) + encoder PC0/PC1 | 6 buttons + encoder (same board) |
| USB | Device FS: app `1209:000A`, loader `1209:000B`, MIDI+CDC+UAC | `1209:0001`, MIDI EP1, CDC EP2/3, UAC EP4 |
| BLE | never enabled | BLE-MIDI 1.0 (Optimist stack) |
| Boot | m-bootloader 1.2, 2-boot guard, 3 s stall, 5 s self-rescue | CRT0 entry.S, 5 s self-rescue, boot guard |
| Installation | `.fwsc` + `pa_install.py` / web installer (Web MIDI SysEx) | `.ufw/.fwsc` + `pa_install.py` / web editor |
| Download mode | UBOOT `4C4A:8057` via jl-uboot-tool / softkey SysEx | `USB_KEY 0x16EF` → `4C4A:8057`, RP2040 dongle |

**Key conclusion:** the two projects are alternative firmwares for the **same
board**. A firmware of our own naturally inherits:
- the **hardware BSP** (MPL-2.0, `pendel-bsp`: clocks, flash, GPIO, LCD, ALNK audio, USB device, entry.S) — reusable with little adaptation;
- the **packaging and installation pipeline** (`.fwsc`, SFC/XOR `0x980F`, OTA loader at `0xB8000`, `pa_install.py`, web installer);
- the **audio model** (blocks, Q21, effects chain);
- the **recovery path** (mask-ROM UBOOT, jl-uboot-tool, RP2040 dongle).

---

## 2. Legal stack — what may and may not be reused

| Component | License | May it be copied into our own firmware? | Condition |
|-----------|---------|------------------------------------------|-----------|
| pendel-bsp (hardware layer: clocks, flash, GPIO, LCD, audio, entry.S) | MPL-2.0 | **Yes, if reused** | keep the license notices, mark changes `PA-MOD` (as Onyx does) |
| Pendel app (efx, looper, tuner, UI, main) | GPL-3.0-only | Legally yes under GPL-3.0, but **FLIPSIDE does not copy it** (see decision below) | study notes only; app/DSP/UI written as original code |
| Onyx app (DSP, NAM, FX, 8 slots, presets) | GPL-3.0-only | Legally yes under GPL-3.0, but **FLIPSIDE does not copy it** (see decision below) | study notes only; app/DSP/UI written as original code |
| JieLi SDK, 3 files (`uboot.boot`, `cfg_tool.bin`, `eq_cfg_hw.bin`) | Apache-2.0 | Yes (to assemble a `.fwsc` image) | download from `pkgman.jieliapp.com` / Gitee, do not redistribute blindly |
| RF start-up table (vendor) | Apache-2.0 | Yes | the only vendor-derived table permitted in Onyx |
| Optimist BLE stack | GPL-3.0-only OR MPL-2.0 | Yes | same condition as the BSP |
| NAM (Steven Atkinson) WaveNet | MIT (NAM) | Yes | A2/A2-Lite architecture |
| Official M-VAVE firmware | proprietary | **No** | do not redistribute; only recognized by SHA-256 for returning to stock |

### License decision (made)

**Pedro chose GPL-3.0-only for FLIPSIDE, with original code.** Concretely:

- FLIPSIDE's own app/DSP code is licensed **GPL-3.0-only**.
- Pendel and Onyx app code is **not copied** into FLIPSIDE — those projects
  serve as study material only (these reverse-engineering notes), and the
  app/DSP/UI is implemented from scratch.
- If `pendel-bsp` is reused, it stays under its own **MPL-2.0** terms
  (notices kept, changes marked), which is compatible with distributing the
  combined work under GPL-3.0-only.
- The JieLi SDK files used to assemble a `.fwsc` image remain
  **Apache-2.0**; the stock M-VAVE firmware remains **proprietary** and is
  never redistributed.

This replaces the earlier open recommendation ("proprietary/closed firmware
with an MPL-2.0 BSP and a from-scratch app, or derive directly from
Pendel/Onyx under GPL-3.0"): the from-scratch route was kept, and the
license chosen for that original code is GPL-3.0-only.

---

## 3. Consolidated platform (numbers to use in our firmware)

### 3.1 Memory and boot
- App executed in place (XIP) from `0x02000120` (flash `0x4000`).
- CRT0 (`entry.S`/`fm1_cstart`): sets up stacks, zeroes `.bss`, copies `.ram_text`/`.ramfn`/`.data` to SRAM, calls `pa_main_loop`.
- App SRAM from `0x01C00000`; large POOL arena zeroed at boot.
- Watchdog via P33 (`FM1_P3_WDT_CON=0x80`, clear key `0x5A`); boot guard with magic `"PND1"` (Pendel) / `0x52455343` (Onyx); 3 s stall; 2 failed boots → UBOOT.

### 3.2 1 MiB flash (Pocket AMP layout)
```
[0x000000,0x004000)  JLFS head + SPL (0xA0) + isd_config.ini
[0x004000,0x0A5000)  app (SFC-encrypted, key 0x980F)
[0x0A5000,0x0BD000)  VM + OTA staging [0xB8000,0x0BD000)
0x0BCF00             update record (OTA_RES)
0x0BD000             BTIF
0x0BE000             OTP
[0x0BF000,0x0FF000)  USR (40000 B)
0x0FF000             key_mac
```
- The loader only writes `[0x4000,0xA5000)` (app) or `[0xA5000,0xBD000)` (VM records). Never head/BTIF/OTP/USR.
- Maximum app area: Pendel `0xA0000`; Onyx `0x81CD9` (~531 KiB) — both fit before `0xA5000`.

### 3.3 `.fwsc` / `.ufw` package
- Fixed 32 B flash header; 32 B JLFS entries (`<HIIBBH16s`); CRC16 polynomial `0x1021`, init 0.
- SFC/XOR: each 32 B block with a stream cipher (poly `0x1021`), key `key ^ ((offset-base)>>2)`; `0xFFFF` for heads.
- Chip key `0x980F` derived from `isd_config.ini` via `chipkey_decode()`; a package for another chip is rejected before any erase.
- Identity: `"Pocket AMP_9XY"` (Pendel) / `"Pocket AMP_105"` (Onyx); loader `ota-<model>`; marker `PENDEL-LOADER-01` / `ONYX-LOADER-0001`.
- USB VID:PID: Pendel `1209:000A` (app), `1209:000B` (loader); Onyx `1209:0001`. UBOOT `4C4A:8057`, stock `3654:7756`.

### 3.4 SysEx protocol (reusable in our installer)
- Frame: `00 59 | cmd | len24le | payload | ~sum`; max payload 256 B.
- Onyx commands 1..84 + families `80..84` (custom), channel `7D` (flash/RAM/BLE diagnostics), OTA `F0 22 24 35`.
- Pendel: SysEx to enter UBOOT (soft key); `pa_install.py` validates the package by SHA-256 or marker.

### 3.5 Recovery (anti-brick)
- `jl-uboot-tool` (kagaimiq) enters the mask-ROM download mode; `pa_dev.py uboot` triggers it via SysEx.
- 1 MB backup taken twice and compared (prerequisite before any flash). See `firmware/docs/flash-safety.md`.
- XIAO RP2040 dongle (Transporter) forces download via D+/D− if the bootcode is corrupted.
- `jl_safe_flash.py` (IDENTITY/PROTECTED/ledger/journal/dry-run) — a safe-flashing model to reimplement.

---

## 4. Consolidated DSP (if our firmware does audio)

| Parameter | Pendel | Onyx |
|-----------|--------|------|
| Rate | 44118 Hz | 44.1 kHz |
| Block | 32 frames (~725 µs) | 64 samples (~1.451 ms) |
| Arithmetic | int16 / Q8 / Q16 (effects), ±65535 master | Q21 primary (`PA_Q21_ONE = 1<<21`) |
| CPU budget | ~725 µs/block | 522,448 cycles/block = 8,163 cycles/sample (@360 MHz assumed; datasheet 320 MHz) |
| Effects | drive, fuzz, filter, auto-wah, crush, phaser, flanger, tremolo, wobble, pitch, delay, room, noise, gain | DYN 5, DRIVE 6, EQ 3, MOD 7, DLY 9, REV 7 |
| AMP | clean/crunch/lead + tone stack | 20 factory amps + 4-band tone stack |
| TAPE | 9 s looper, 4-bit ADPCM (VOL+/VOL-) | — |
| NAM | — | A2-Lite (23 layers, 1871 weights, ~84 KB), 15 slots of 8 KB |
| CAB | — | partitioned FFT, 1024 taps, 16 partitions, Q18 |
| Drums | metronome, 1–8 beats | Groove Station, 13 voices @22.05 kHz, 40 grooves |
| Tuner | autocorr/YIN, E1–E6 | decimated YIN /4, 512 window, 58–1002 Hz, 62 cents hysteresis |

**Reusable from Onyx (not GPL if reimplemented):** `fixedpoint.h` (q21_mul, saturation, TPDF dither), `pa_oversample.h` (2-stage HIIR), `fft_conv.c` (plain C), `hw_accel.c` (accelerator `0x01EE0400` with CPU fallback), `tuner.c`, `drums_synth.c`.

---

## 5. Implementation plan — our own firmware (6 phases)

### Phase 0 — Toolchain and hello world on the chip (no brick risk)
1. Install the JieLi toolchain: `pkgman.jieliapp.com/s/linux-toolchain` (Linux) + post-build. Expected location: `/opt/jieli/...` with `bin/clang -target pi32v2`, `pi32v2-ld`, objcopy.
2. Download the 3 Apache-2.0 SDK files (Onyx's `get_sdk_files.py` shows the pinned Gitee URLs + SHA-256).
3. Clone `pendel-bsp` (MPL-2.0) and copy `boards/pocketamp/` as the hardware base.
4. Build a **minimal app** that only lights the backlight / blinks an LED and answers on CDC-ACM or USB MIDI. Flash **only via jl-uboot-tool in download mode** (not through the app loader yet).

### Phase 1 — Minimal BSP + empty app (safe boot)
- Port `board_pocket_amp.h` (ST7789 LCD pins, buttons, encoder, ADC).
- `app.ld` with XIP/RAMTEXT/RAM/POOL/NOINIT regions like Pendel/Onyx.
- Boot guard (our own magic, e.g. `"FLIP1"`), watchdog, stall detector, self-rescue to UBOOT.
- Flash code (SFC/XOR `0x980F`) and JEDEC `0x9F` read.
- **Do not write to the app flash yet** — validate via UBOOT / RAM dump.

### Phase 2 — Audio (ALNK0 ISR + block)
- ALNK0 I2S: PA4 MCLK, PA5 SCLK, PA6 LRCK, PA7 DAT0, PA8 DAT1; 64-frame halves.
- IRQ 11 ISR; process the block; mono output duplicated; volume from the PA10 potentiometer (SARADC ch2, 2% hysteresis).
- Rate: decide 44118 Hz (Pendel) or 44.1 kHz (Onyx). The nominal difference is ~400 ppm — not critical to start.

### Phase 3 — DSP engine (reimplement, do not copy GPL code)
- Block graph: input → DC blocker → effects → amplifier → output → master → DC blocker → dither.
- Q21 biquad filters, sigmoid/tanh LUTs, HIIR oversampling for drives.
- Minimal chain: 3 effects (Pendel) or 8 slots (Onyx) — start with 3.
- 4-bit ADPCM looper (optional, Pendel's differentiator).
- Budget: aim for ≤ 8,163 cycles/sample; measure with `audio_us` via console (Pendel exposes it).

### Phase 4 — UI (240×240 ST7789)
- RGB565 framebuffer over SPI1 (CS PB1, DC PB5, BL PA9 active-low).
- `MADCTL=0x60`, RASET lines 40..279. **Warning:** the LCD init is marked `UNVERIFIED` in Pendel — confirm on hardware before claiming it works.
- 5×7 fonts, icons, keycaps (Pendel's `gen_aa_font.py`, `gen_ui_palettes.py`, `gen_icons.py` tools are portable).
- State machine: HOME, preset, parameter editing, save, metronome, tuner.

### Phase 5 — Packaging and installer
- `pa_pkg_make.py` (generates `.fwsc` with JLFS head, SFC, encrypted app).
- `pa_install.py` + web installer (`paota.js`, `index.html`, Web MIDI SysEx) — adapt to our product identity.
- Fast install: CRC16+CRC32 comparison per sector, skip identical sectors, resume if power drops.

### Phase 6 — Recovery and distribution
- Document the mandatory 1 MB backup before the first flash (see `firmware/docs/flash-safety.md`).
- Keep a path back to the official firmware (recognized only by SHA-256).
- Releases with `SHA256SUMS`, `LICENSE`, `LICENSING.md`.

---

## 6. Risks and mitigations (must read before flashing)

| Risk | Source | Mitigation |
|------|--------|------------|
| **Brick** (corrupted flash, unit does not boot) | any flash write | 1 MB backup (2×, compared) BEFORE flashing. Have `jl-uboot-tool` + RP2040 dongle ready. Never trust "it's just one sector". |
| **Unverified LCD init** | Pendel `pa_lcd_init.h` UNVERIFIED; ST7789 vs ST7735S discrepancy in Onyx | Test the init on real hardware early; keep a "display-only" build to adjust MADCTL/gamma. |
| **Uncertain CPU clock** | 360 MHz assumed vs 320 MHz datasheet; load % ~11% optimistic | Do not size the DSP at the limit; measure `loops_per_ms` at boot (Pendel does this) and calibrate. |
| **pi32v2 64-bit multiplication bug** | `docs/CPU.md`: `int64_t` between 16-bit loads can corrupt a bit at 360 MHz | Avoid `int64_t` in critical firmware paths; use 32-bit Q21/Q31; test under the JieLi toolchain's `-O2`. |
| **Variable encoder behaviour** | Pendel: counter-clockwise may not use quadrature, per unit/batch | Encoder logging on the console; support both modes; per-unit calibration. |
| **Provisional battery thresholds** | 550/581/612 (Pendel) are PROVISIONAL | Calibrate on a unit while it discharges; do not power off on battery based on these at first. |
| **Second core (SMP) not validated** | Onyx `PA_FEAT_SMP_CPU1=0` off; cache/bus behaviour untested | Start with CPU1 off; only enable after measuring on hardware. |
| **NAM fits in ~84 KB RAM** | Onyx A2-Lite; A2-Full does not fit in the POOL | If using NAM, plan for A2-Lite and static allocation in the POOL. |
| **Toolchain not available locally** | system `clang` has no `pi32v2` target | Download the JieLi toolchain (Linux/Docker) — without it there is no build for the chip. Only host/WASM is possible with generic clang. |

---

## 7. Immediate next steps (suggested order)

1. **Download the JieLi toolchain** from `pkgman.jieliapp.com/s/linux-toolchain` (confirm whether registration is required).
2. **Back up 1 MB of your Pocket AMP** (if you already have a unit with firmware) via `jl-uboot-tool` before anything else — twice, byte-compared, hashes recorded (see `firmware/docs/flash-safety.md`).
3. **Copy `firmware/bsp/boards/pocketamp/`** from Pendel as the base of our BSP and create an empty app that only blinks the backlight / answers USB.
4. **License: decided** — GPL-3.0-only with original code; Pendel/Onyx app code is not copied (study notes only), `pendel-bsp` stays MPL-2.0 if reused. See §2.
5. **Create the repository** at `/home/cepos/Projects/flipside/firmware` with `bsp/`, `app/`, `tools/`, `web/` folders.

All numbers above come from static reading of the sources (`path:line` in the
4 note reports). No hardware flashing command was executed in that session.
