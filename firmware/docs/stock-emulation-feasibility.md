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

## Follow-up spike (2026-12-22 evening): inputs, DI, MMIO

The board profile grew panel inputs and a DI source (original code
in the spike clone; patch + upstream PR draft kept with the spike
artifacts, **not submitted upstream** — Pedro decides). One
deterministic 7600 ms run (212 LCD frames, 5234 audio halves, one
621 ms reset, no more) scripted every input in sequence, with a
frame snapshot after each (BMPs + hashes outside git):

| input (pin) | stock UI response |
|---|---|
| RIGHT (PA3) | preset P01 -> P02 |
| LEFT (PA1) | preset P02 -> P01 |
| VOL+ (PA0) | PresetVol overlay 60 -> 65 |
| VOL- (PH9) | PresetVol 65 -> 60 |
| HOME (PH8) | toggles to chain list (FX Noise Gate++, AMP 1, MOD Chorus, DLY Analog, REV Room, CAB 1) |
| encoder +3 (PC0/PC1) | selection FX -> DLY (3 steps down) |
| encoder -6 | selection DLY -> MOD (only ~1 step registered: 2 ms/quadrature-state injection likely aliases against the stock poll; direction sign matches) |
| knob push (PH6) | MOD row outline turns red (edit mode) |
| volume pot SARADC ch2 = 900 / 100 | master overlay 88 / 10 (= value/1023) — **ch2 volume confirmed** |
| SARADC ch9 = 150 | no visible change (frame hash identical to pre-pot frame): battery-on-ch9 **not confirmed** by this test (icon may be cached/thresholded, or the channel differs) |

GPIO write trace at run end validates the HAL pin map against
stock: PA DIR 0x50B / DIE+PU 0x10B (buttons PA0/PA1/PA3 in+pull-up,
PA8 audio in, PA10 analog in without pull-up), PH DIR/DIE/PU 0x340
(PH6/PH8/PH9), PC DIR 0x403 / DIE 0x3E3 / PU 0x3 (encoder PC0/PC1
in+pull-up, PC10 analog in, PC5..PC9 outputs), PB DIR 0x80 (PB7
in), PB OUT 0x22 (CS PB1 + D/C PB5 high). One discrepancy: stock
PC OUT ends at 0x1C0 (PC6/PC7/PC8 high, **PC5/PC9 low**) while our
HAL drives PC5..PC9 all high as "power enables" — recheck before
hardware; PC5/PC9 may be enables for something stock keeps off
(BLE/USB?) or active-low.

DI into ALNK RX: a 440 Hz sine at 250 permille of full scale
(24-bit right-aligned, not sign-extended) injected at 6600 ms
appears in the TX wav at the first half boundary at/after injection
(onset frame 291008 = half 4547; wav timeline offset makes this
"within ~1-2 halves", i.e. ≲3 ms, not a precise latency). Steady
state: dominant 440 Hz (Goertzel), RMS ~192 / peak 384 int16 in
both channels — quiet because the volume pot sat at 100/1023 from
the input sequence; the chain (gate/amp/chorus/delay/reverb/cab)
passes DI to TX with no resets and no half-rate change (5234
halves / 7600 ms = LEN 128 words = 64 stereo frames per half,
~1.45 ms). Silence before injection is exact digital zero, so the
stock chain adds no dither/noise floor in emulation.

HAL discrepancies found by comparison (fixed 2026-12-22, see
hal-status.md: LEN 128 words/64-frame half with two 32-frame app
blocks per half, sign-extended RX conversion unit-tested, PC5/PC9
defaulting to stock levels, battery ch9 marked UNVERIFIED):
our ALNK `LEN` is set to 32 while stock uses 128 words/half and
our half buffer holds 64 words — LEN, buffer size and the ISR's
32-frame block disagree with each other and with stock; the ISR
input conversion `(sample >> 9) & 0xFFFF` mishandles the
not-sign-extended 24-bit RX format (negative samples wrap to large
positive); PC5/PC9 as above.

Unknown MMIO identified via the community BSP register names
(pendel-bsp, MPL-2.0; facts only): 0x14000 = WL_BTEN (BT/RF
enable), 0x14028/0x1402C = RF-die SPI port (busy bits [22:20]),
0x14040..0x1405C = BLE/RF register group, 0x3101C = BBP port
(bit17 start, bit16 read), 0x16A10 = second USB PHY block
(0x16800..0x16A1F, polled ~40x/s), 0x40200 = SFC CON. All are
BLE/USB/flash-controller blocks our HAL does not need for
boot/UI/audio; benign stub defaults suffice in emulation. Counts
in the 7600 ms run: 0x14028 r4921/w4928, 0x1402C w447, 0x3101C
r36/w72, 0x1405C r5/w5, 0x16A10 r319 — the RF init burst is
front-loaded, then only the USB PHY poll continues.
