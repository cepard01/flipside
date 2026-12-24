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
  PH9=VOL-, PA0=VOL+, PA1=LEFT, PA3=RIGHT (active-low), encoder
  PC0/PC1 quadrature; `FLIP_BTN_PARA` is emulator-only, never
  reported on chip. The panel is scanned by a TIMER1 interrupt
  at 1 ms (IRQ 5, priority 6, above the audio ISR's 3; stock
  scans its panel from this timer at 2 ms): one encoder step
  per full detent, buttons debounced over 3 samples with
  latched press edges. Polling between renders lost detents
  and taps (render blocks ~100–300 ms), and audio-ISR sampling
  still aliased (entry gaps 5–9 ms measured in the chip
  emulator while a DSP half overran); `emulator/tools/
  morph-check.py` pins the SCENE encoder sweep end to end.
  TIMER1 register setup (CON 0x10500 low nibble 9 = crystal,
  PRD 24000) is from the emulator's stock-derived timer model,
  UNVERIFIED on hardware.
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
  battery PC10 ch9 (stock-traced: stock firmware in the chip
  emulator starts ch9 conversions at the pot's rate -- 1690 vs
  ch2 1688 in 4 s, plus ch15 bandgap 114, rising to 2882 in
  12 s; report line `saradc conversions:`), SDK divider/delay,
  10-bit, timeout keeps the last value, analog pins with
  DIE/pulls off. The stock icon scale on ch9 is measured
  (red below 550, fill 4/18 px at 550, 13/18 at 600, full at
  >=625, 10-bit; ch15 injection does not move it;
  `emulator/tools/battery-scale-check.py`). The divider stays
  UNVERIFIED until hardware measures it, so no percent.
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
  ch9 is stock-traced with its icon scale measured (see
  SARADC above); the divider is not.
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
  pendel-bsp MPL-2.0; no Pendel/Onyx/stock app code). Composite
  UAC1 + USB-MIDI: IF0 audio control, IF1 capture streaming
  (alt 1: isochronous IN EP2), IF2 playback streaming (alt 1:
  isochronous OUT EP3), IF3 MIDI streaming (bulk EP1 pair);
  stereo 16-bit PCM at a fixed 44.1 kHz both ways, no
  sampling-frequency control advertised (SET_CUR stalls
  honestly). Capture taps the final processed output (pot trim
  included); playback mixes post-chain before master mute/pot
  trim. The chip audio clock is 44118 Hz against the 44100 Hz
  USB rate: rings absorb the 0.04% drift and over/underrun
  counters account for dropped/silence frames. VID/PID
  1209:4653 (provisional pid.codes PID, NOT registered yet),
  product "FLIPSIDE Pocket AMP". EP0 standard requests
  (descriptors, address/config/interface alt settings, status,
  endpoint halt), bus reset/suspend/resume, editor SysEx
  (flip_proto 7-bit packed) + CC/PC into the app handlers,
  replies out bulk IN. Poll-driven from the HAL main loop with a
  bounded 25 ms service window while the host is active, plus
  EP2/EP3 service from the audio ISR and LCD-blit row polls
  while streaming (the 1 ms isochronous deadline cannot wait
  for main-loop bursts; render throttles to 5 fps while
  streaming); a silent SIE (no cable) is probed once a second
  with bounded waits. Proven in the Pocket AMP emulator only
  (`emulator/tools/flipside-usb-check.py` enumeration/identity/
  editor round-trips; `flipside-usb-audio-check.py` UAC data
  probe: 7420 capture packets, 0 empty, playback 7419/7419
  acked (per-DSP-block ISR iso service + 1 ms main-poll
  cadence; continuous main polling held the SIE busy flag
  against the ISR service and measured ~14% empty),
  host sine peak visible in the capture tap). UNVERIFIED on
  hardware: VBUS sensing (none wired; presence = SIE answers),
  pull-up drive, USB clock domain, real-host enumeration, SIE
  timing in ISR context. No CDC endpoints.
- **Battery gauge**: logic real (`app/flip_battery.c`: EMA
  filter, percent mapping, LOW/CRITICAL/FULL hysteresis,
  invalid/rail sample handling, simulated-ADC host tests, UI
  states in status bar/SETTINGS/SYSTEM). The shipped gauge
  reports the measured stock scale (zone RED/NORMAL/FULL +
  fill permille, anchors in `flip_battery.h`) and the raw ch9
  count, with `--%`: the divider is UNVERIFIED, a percent is
  not derivable from the stock icon's 18 px fill, and none is
  invented. A verified calibration
  (`flip_battery_set_calibration`) is the only change needed
  once hardware measures the divider.
- **Clock reprogramming** (320 MHz m-bootloader case), power
  rails (VDC14/SYSVDD raise), Bluetooth/Wi-Fi: untouched.
- **Flashing**: blocked — see `sfc-research-notes.md` (container
  is not vendor UFW, SFC unverified against a captured vector,
  1 MiB backup + rehearsed recovery required).
