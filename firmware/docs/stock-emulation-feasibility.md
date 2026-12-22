# Running the stock firmware under emulation — feasibility

Pedro's idea (2026-12-22): run the official Pocket AMP firmware in
our emulator to check our HAL/register assumptions against real
stock behavior. Verdict: **feasible, and far cheaper than building
an instruction-set simulator — but not with artifacts currently in
this repo, and not to "100%"**.

## Why our emulator cannot do it today

`emu/flip_emu.c` runs FLIPSIDE *source* compiled for the host behind
the HAL. It does not emulate pi32v2 instructions, so it cannot
execute a stock binary. The Pendel/Onyx "simulators" have the same
shape (host-compiled behind shims) and are equally unable to run
stock code.

## Stock artifacts in this repo: none bootable

- `firmware_analysis/` holds only three small encrypted UFW blobs
  (`isd_config_packa`, `script.ver`, `farg.cfg`).
- The `Pocket AMP.fwsc` (767,028 B, `Pocket AMP_105`), `flash.bin`,
  `app.bin` and friends described in
  `reverse-engineering/firmware-analysis/REVERSE_ENGINEERING_ANALYSIS.md`
  are **not in the tree**: `.gitignore` excludes `*.bin/*.fwsc/*.ufw`.
  No SPL, no flash dump.
- Pendel submodule is initialized (with pendel-bsp); pocketonyx is
  not (empty directory).

A spike therefore starts with Pedro supplying the official update
package locally, outside git. Stock firmware is proprietary: study
for interoperability only, never redistribute, never copy stock
code into FLIPSIDE, no flashing, no device dump without Pedro's
explicit go plus the 1 MiB backup procedure.

## Instruction-set emulators that already exist

- **joakimeriksson/fm1-emu** (MIT, Rust) — emulates the M-VAVE FM-1,
  the **same AC791N/WL82 SoC**, 1 MiB flash, 240x240 LCD, dual-core;
  runs stock and community firmware unmodified from `.fwsc`;
  headless mode, USB-MIDI, tracing. It already models a second
  board (SMK-37) with a different panel — exactly the Pocket AMP
  situation. Best candidate: the work is a Pocket AMP *board
  profile*, not a SoC emulator.
- **simonjohansson/fm1-emulator** (GPL-2.0, QEMU-based) — runs stock
  FM-1 V15; narrower compatibility. Useful as cross-check.
- **jvitkauskas/pi32v2-isa** (MIT-0) — open ISA reference (1,171
  instruction forms, 1,085 hardware-confirmed) plus its own objdump.
- Vendor toolchain ships no simulator (verified locally: clang/ld/
  objcopy only). Unicorn and upstream QEMU have no pi32v2.
  jl-uboot-tool is a mask-ROM flasher/dumper, not an emulator.

## Peripheral models, ranked by boot criticality

Critical: dual-core CPU + IRQ, SRAM/XIP memory map, SFC flash and
its regions, clocks/P33 watchdog (stubbable), timers, GPIO/pinmux.
Next: LCD SPI1+DMA (the most valuable trace: settles ST7789 vs
ST7735S and the RASET offset), ALNK full-duplex audio (**input** is
the delta vs FM-1), SARADC, USB. BLE: stub/skip. Register
documentation we already hold is good (pendel-bsp, RE notes,
`hal-status.md`, `memory-map.md`).

## Milestones and honest effort

- **M0 spike, 0.5–2 person-days**: build fm1-emu headless, run
  FLIPSIDE/Pendel images, then the stock Pocket AMP package; record
  where it stops and the first MMIO writes. Needs a Rust toolchain
  and the official package from Pedro.
- **M1 boot-to-LCD**: 3–10 pd total. **M2 interactive + audio**:
  5–15 pd. **M3 USB/SysEx**: 10–25 pd.
- Writing our own ISS from scratch: 60–120+ pd. Not recommended.

## What it would and would not validate

Validates what stock actually executes: SFC decode formula (closes
the "no captured vector" blocker), entry/crt0 behavior, LCD/ALNK/
GPIO sequences, preset-bank region handling by the loader.

Does **not** validate: SPL handover, clock/PLL bring-up or power
(the emulator seeds a running SoC), the hardware SFC/XIP path,
analog/electrical behavior (SARADC scaling, LCD gamma, PC5–PC9
enables), erase timing, or CPU errata. Agreement with a model also
derived from community RE proves consistency, not silicon truth.
Hardware validation still needs the backup-first procedure on the
real device.

## Blockers right now

1. Official `.fwsc` package not in repo (Pedro supplies locally).
2. Rust toolchain not installed in the dev VM.
3. pocketonyx submodule uninitialized (minor; study reference).

## Spike results (2026-12-22, M0 done, M1 reached)

Pedro supplied the official package locally (767,028 B, identity
`Pocket AMP_105`, sha256 recorded in the sprint checkpoint; kept
outside git, never committed or redistributed). Rust stable
1.100.1 was installed under `~/workspace/toolchains/rust/`
(rustup script sha256 recorded in the checkpoint) and fm1-emu
(MIT, commit e8efd2a) built headless outside this repo. A small
original Pocket AMP board profile was added to that local clone
(patch kept with the spike artifacts, not vendored here):

1. `Board::PocketAmp` selected from the package identity.
2. **ALNK full duplex**: the stock firmware transmits on ALNK
   channel 0 (`ADR0` 0x12E10) and receives on channel 1 (`ADR1`
   0x12E14), `LEN` 128 words — exactly the channel assignment our
   HAL already uses. fm1-emu's FM-1 profile only modelled the
   FM-1 stock transmit channel 3 (`ADR3` 0x12E1C), so the audio
   DMA read address 0, the CPU guard raised the exception, and
   the stock fault handler reset the chip every ~4.5 ms. With
   ADR0/ADR1 modelled (RX half filled with silence), that loop
   is gone. This validates our ALNK register/channel assumptions
   against stock execution.
3. **LCD D/C on PB5** (CS PB1), not the FM-1's PC8. With the FM-1
   pin the panel received pixel data but no commands; with PB5
   the stock init sequence is visible on SPI1: CASET 0..239,
   RASET 40..279, MADCTL 0x60, COLMOD 0x55 (RGB565), INVON,
   DISPON, then banded RAMWR updates (240x10 strips). RASET +40,
   MADCTL 0x60 and RGB565 match our HAL init table; the
   controller is therefore ST7789-class as our table assumes
   (ST7735S would not take a 40..279 row window at 240 rows).
   Gamma/init provenance remains UNVERIFIED.

Boot evidence (headless batch runner, deterministic): entry
0x02000120, cpu1 released, ALNK IRQ 11 halves running, one chip
reset at 621 ms (deliberate, then boot continues), SARADC IRQ 24
and OS tick active, 66 LCD frames by 1500 ms, `display_on=true`,
framebuffer snapshot at 700/1500 ms identical
(sha256 9960a0b1... of the BMP, kept outside git) showing the
stock preset UI (P01, volume overlay, FX/MOD/DLY/REV/CAB blocks,
battery/link icons). By 3000 ms: 2063 audio halves, no further
resets. Package layout from the directory: app area at flash
0x4000, `app.bin` 0xB0874 at package offset 0x120, VM 0x8000 at
0xB5000, BTIF at 0xBD000 — note the stock app extends past our
preset-bank region start (0x65000), so loader region preservation
really is required before any flash (already flagged).

Still unknown / not validated: a handful of MMIO addresses the
model stubs (0x14028/0x1402C written ~5k times, 0x1405C,
0x3101C, 0x16A10 — likely BT/RF or clock/analog blocks), input
panel wiring (buttons/encoder/pots not yet mapped; the volume
overlay reads 50 from the default ADC state), USB, and everything
the feasibility section above lists as unprovable by emulation
(SPL, clocks, analog, SFC hardware path). The SFC package decode
in fm1-emu does execute the stock image correctly, which is
consistency evidence for the documented scramble formula, not a
captured-vector proof for our packager.

Next steps if pursued: map panel GPIO/ADC inputs so the stock UI
is interactive, feed DI audio into the ALNK RX half, trace USB
enumeration, and upstream the board profile to fm1-emu (MIT)
instead of carrying a local patch.
