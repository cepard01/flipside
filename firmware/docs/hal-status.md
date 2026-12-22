# HAL status — JieLi AC791N/WL82 (2026-12-22)

Cross build verified with the vendor toolchain
(`jieli-linux-toolchains-20260730.1`, clang 4.0.1, `-target pi32v2
-mcpu=r3`): zero warnings, `flipside.bin` 37,536 B
(.text 0x928C, .data 0x14, .bss 0x34314 = 213,780 B).
App flash area [0x4000, 0xA5000) is 659,456 B — the binary fits with
large margin. **Nothing here is verified on flipside hardware yet**;
register protocols marked PA-MOD are adapted from pendel-bsp
(MPL-2.0), some verified on a unit by that project.

## Implemented in `hal/hal_jieli.c`

- GPIO buttons/encoder (port map corrected to 0x40-stride blocks
  PA 0x50000/PB 0x50040/PC 0x50080/PH 0x501C0, OUT/IN/DIR/DIE/PU/PD
  at +0/+4/+8/+0xC/+0x10/+0x14 per pendel-bsp fm1_gpio.h; the
  earlier 0x20-stride map addressed wrong registers), ALNK0 audio double-buffer + IRQ 11 ISR,
  SFC/SPI0 NOR flash (JEDEC, erase/program/read, XIP off/on),
  `flip_flash_*` wrappers with bounds + 256 B NOR page rule.
- P33 mailbox + watchdog arm/feed/stop (PA-MOD `fm1_sys.h`).
- SARADC (PA-MOD `fm1_adc.h`): CON 0x13100 / RES 0x13104 — note
  0x13E00 is the P33 mailbox, not the ADC. Volume PA10 ch2,
  battery PC10 ch9, SDK divider/delay, 10-bit, timeout keeps the
  last value, analog pins with DIE/pulls off. Battery scaling is
  provisional (RE notes: thresholds uncalibrated).
- SPI1 hardware + DMA LCD (PA-MOD `pa_lcd_hw.h`, verified on unit
  there): CON 0x4021, BAUD 1, cmd via BUF, data via ADR/CNT DMA,
  done bit15 / clear bit14, timeout counter, RGB565 byte-swapped
  row staging, init args staged to RAM (DMA cannot read XIP),
  SWRESET + 50/150 ms wrapper delays. `FLIP_LCD_BITBANG` keeps the
  GPIO fallback (PB3/PB2 pins UNVERIFIED; real bus is PB6/PB7).
  The ST7789-class init table is explicitly UNVERIFIED in its
  bsp source, gamma provenance unknown, controller identity
  disputed (ST7789 vs ST7735S in Onyx notes), and the RASET +40
  row offset in draw vs init-only in Pendel is unresolved.
- `flip_hal_ms/us` from TIMER4 (24 MHz), `flip_hal_clock_check()`
  read-only comparison against stock 360 MHz register values
  (CLK_SYS_CON/PLL1/HSB/CLK_MUX) — reports mismatches, never
  reprograms clocks (reprogramming must run from RAM, IRQs off).
- Minimal original `snprintf/vsnprintf` (vendor libc lacks them;
  verified with `nm`), `flip_log` deliberate no-op until a console
  exists, `_start` entry that assumes loader-provided stack and
  .data/.bss setup.

## Not implemented / blocked

- **crt0**: real stack setup, .data copy, .bss clear, vector table,
  RAM-text flash driver placement. `_start` is a link-complete
  placeholder, UNVERIFIED. This blocks any boot attempt.
- **RAM layout**: `app.ld` grants 512 KiB RAM at 0x01C00000, but
  pendel-bsp maps RAMTEXT 24 KiB + RAM 96 KiB + NOINIT, with
  0x01C7FD50+ reserved (boot info/mailbox/vectors). Our .bss alone
  is ~209 KiB (framebuffer 115,200 B + DSP chain ~97 KiB), which
  likely exceeds the real SRAM budget — needs a measured memory
  map and probably framebuffer/chain diet before hardware.
- **USB device** (MIDI EP1, CDC EP2/3, UAC EP4): a full stack
  exists in pendel-bsp `chip/usb.c` (MPL-2.0, poll-driven at 2 kHz,
  composite descriptors). Integrating it is a deliberate
  vendor-BSP reuse decision (attribution, PA-MOD marking, size),
  not done here; no fake stub pretends USB works. Editor protocol
  transport therefore remains unbound on chip.
- **Clock reprogramming** (320 MHz m-bootloader case), power
  rails (VDC14/SYSVDD raise), Bluetooth/Wi-Fi: untouched.
- **Flashing**: blocked — see `sfc-research-notes.md` (container
  is not vendor UFW, SFC unverified against a captured vector,
  1 MiB backup + rehearsed recovery required).
