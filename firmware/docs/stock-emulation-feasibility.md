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
