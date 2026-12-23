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

- GPIO buttons/encoder: stock pin map PH6=PUSH (knob), PH8=HOME,
  PH9=VOL-, PA0=VOL+, PA1=LEFT, PA3=RIGHT (active-low);
  `FLIP_BTN_PARA` is emulator-only, never reported on chip.
  (Port map corrected to 0x40-stride blocks
  PA 0x50000/PB 0x50040/PC 0x50080/PH 0x501C0, OUT/IN/DIR/DIE/PU/PD
  at +0/+4/+8/+0xC/+0x10/+0x14 per pendel-bsp fm1_gpio.h; the
  earlier 0x20-stride map addressed wrong registers), ALNK0 audio double-buffer + IRQ 11 ISR,
  SFC/SPI0 NOR flash (JEDEC, erase/program/read, XIP off/on),
  `flip_flash_*` wrappers with bounds + 256 B NOR page rule. The
  driver entry points (`fl_jedec/erase4k/prog/read_ram`, 2,412 B)
  execute from `.ram_text` in SRAM (copied by flip_cstart), called
  from XIP through FL_FAR pointers (23-bit direct-call range);
  helpers are always_inline, program data is staged to RAM first
  (source may be .rodata), read destinations in the XIP window are
  rejected, IRQs stay off for the whole operation (erase can block
  audio up to its 500 ms timeout). `tools/check_ramtext.py` gates
  every cross build: entry points inside .ram_text, no XIP
  references in its disassembly. UNVERIFIED on hardware.
- P33 mailbox + watchdog arm/feed/stop (PA-MOD `fm1_sys.h`).
- SARADC (PA-MOD `fm1_adc.h`): CON 0x13100 / RES 0x13104 — note
  0x13E00 is the P33 mailbox, not the ADC. Volume PA10 ch2
  (confirmed vs stock: ch2 sweep moved the stock volume overlay),
  battery PC10 ch9 **UNVERIFIED** (RE notes only; driving ch9 in
  the stock spike changed nothing visible — cached/thresholded or
  wrong channel), SDK divider/delay, 10-bit, timeout keeps the
  last value, analog pins with DIE/pulls off. Battery channel and
  scaling are provisional until hardware confirms them.
- SPI1 hardware + DMA LCD (PA-MOD `pa_lcd_hw.h`, verified on unit
  there): CON 0x4021, BAUD 1, cmd via BUF, data via ADR/CNT DMA,
  done bit15 / clear bit14, timeout counter, RGB565 byte-swapped
  row staging, init args staged to RAM (DMA cannot read XIP),
  SWRESET + 50/150 ms wrapper delays. `FLIP_LCD_BITBANG` keeps the
  GPIO fallback (PB3/PB2 pins UNVERIFIED; real bus is PB6/PB7).
  The ST7789-class init table lives in `hal/flip_lcd_init.h` as
  host-testable data (PA-MOD pendel-bsp, MPL-2.0); gamma/porch/
  power entries remain UNVERIFIED. Stock-firmware emulation
  (2026-12-22, see `stock-emulation-feasibility.md`) confirms
  from the stock SPI1 trace: D/C on PB5, CASET 0..239, RASET
  40..279, MADCTL 0x60, COLMOD 0x55, INVON + DISPON — exactly
  those values are pinned by the host test against the table
  and the CASET/RASET window encoder, so the +40 row offset and
  ST7789-class assumption match stock. That comparison also
  caught a real bug: `flip_lcd_draw_rect` truncated the RASET
  row end to a byte (279 -> 23) for windows ending below row
  216; both draw paths now share the 16-bit encoder.
  ALNK TX channel 0 / RX channel 1 (ADR0/ADR1, LEN 128) likewise
  matches the HAL. Emulator consistency, not hardware proof.
  Follow-up input/DI spike (same doc): stock responds to all six
  buttons + encoder + volume pot ch2 on exactly the HAL pins
  (GPIO DIR/DIE/PU trace matches), DI sine on RX reaches TX within
  ~1-2 halves. The HAL discrepancies from that comparison are
  fixed: ALNK LEN 128 words/half with 64-frame half buffers (ISR
  runs 2x 32-frame app blocks), RX conversion sign-extends bit 23,
  PC5/PC9 default to stock levels (PC OUT 0x1C0). Battery SARADC
  ch9 remains UNVERIFIED (stock UI did not confirm it).
- `flip_hal_ms/us` from TIMER4 (24 MHz) with a 64-bit epoch
  accumulated in `flip_hal_run` and on every read, so the raw
  ~179 s counter wrap never reaches callers (only the documented
  2^32 ms/us wrap remains; sampling at least once per wrap period
  is required, the run loop spins far faster). 0 before first
  init, never rewound by deinit/re-init. UNVERIFIED on hardware.
  `flip_hal_clock_check()`
  read-only comparison against stock 360 MHz register values
  (CLK_SYS_CON/PLL1/HSB/CLK_MUX) — reports mismatches, never
  reprograms clocks (reprogramming must run from RAM, IRQs off).
- Minimal original `snprintf/vsnprintf` (vendor libc lacks them;
  verified with `nm`), `flip_log` deliberate no-op until a console
  exists. Real crt0 (`hal/crt0.S` + `flip_cstart`, PA-MOD from
  pendel-bsp MPL-2.0): SPL handover probe, own stacks, IRQ/vector
  init with 128 fatal stubs + .noinit crash record, .bss/.pool
  zero, .data/.ram_text copy. UNVERIFIED on hardware.

## Not implemented / blocked

- **Boot**: crt0 + real memory map landed (see `memory-map.md`:
  SRAM 512 KiB partitioned, framebuffer + DSP chain in the 368 KiB
  POOL, linker ASSERTs on every region), but nothing has booted on
  hardware. SPL handover, LCD init and clock inheritance remain
  UNVERIFIED; flashing stays blocked below.
- **USB device**: original FLIPSIDE stack (`hal/flip_usb_jieli.c`)
  over the JieLi/MUSB register window (PA-MOD register facts from
  pendel-bsp MPL-2.0; no Pendel/Onyx/stock app code). USB-MIDI
  only: audio-control + MIDI-streaming interfaces, bulk EP1
  OUT/IN, VID/PID 1209:4653 (provisional pid.codes PID, NOT
  registered yet), product "FLIPSIDE Pocket AMP". EP0 standard
  requests (descriptors, address/config/interface, status,
  endpoint halt), bus reset/suspend/resume, editor SysEx
  (flip_proto 7-bit packed) + CC/PC into the app handlers,
  replies out bulk IN. Poll-driven from the HAL main loop with a
  bounded 25 ms service window while the host is active; a silent
  SIE (no cable) is probed once a second with bounded waits.
  Proven in the Pocket AMP emulator only
  (`emulator/tools/flipside-usb-check.py`, usb-scenario flipside):
  enumeration, identity, editor round-trips. UNVERIFIED on
  hardware: VBUS sensing (none wired; presence = SIE answers),
  pull-up drive, USB clock domain, real-host enumeration. No CDC
  or USB-audio (UAC) endpoints yet.
- **Clock reprogramming** (320 MHz m-bootloader case), power
  rails (VDC14/SYSVDD raise), Bluetooth/Wi-Fi: untouched.
- **Flashing**: blocked — see `sfc-research-notes.md` (container
  is not vendor UFW, SFC unverified against a captured vector,
  1 MiB backup + rehearsed recovery required).
