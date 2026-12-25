# Pocket AMP emulator

A 1:1 board-level emulator for the M-VAVE Pocket AMP (JieLi AC791N / WL82,
pi32v2), built on the MIT-licensed [fm1-emu](https://github.com/joakimeriksson/fm1-emu)
by Joakim Eriksson (same chip family: FM-1 / SMK-37). The Pocket AMP board
profile, panel script actions and CLI additions are original work for the
FLIPSIDE project. Upstream attribution and license: see `LICENSE`.

Goal: run **any** Pocket AMP firmware — official stock, Onyx, Pendel,
FLIPSIDE — before anything is flashed to hardware, and validate boot,
panel, LCD and audio behavior against the real board wiring.

## Status (2026-12-23 morning, local only — nothing pushed)

All four firmwares boot and answer the panel headless with `--fast`:
official stock, Onyx 1.19, Pendel (built from source) and FLIPSIDE,
panel scenarios 4/4 PASS with pinned frame hashes (below). Unknown
MMIO inventory (continuation block, 8000 ms each with panel/DI and
USB data where the firmware has a stack, BLE peer on stock): stock
2 reads (the null page, 0x0/0x4, kept visible as a diagnostic),
Onyx/Pendel/FLIPSIDE zero. Nothing else is unmodeled in those runs;
the report's total counts accesses the capped log drained, and
null-page accesses are tagged. The preset store survives a reboot from a dumped flash
image. This is a validation tool, not a flashing proof: the SPL
handover is synthesized, the Pocket AMP clock runs at its stock
360 MHz (below), LCD gamma is not exercised, and
SFC has no captured vendor vector (see SFC + Limits). Decisions
waiting on Pedro are listed at the end.

## Board profile (validated against the stock firmware trace)

- ALNK full duplex: TX channel 0, RX channel 1 (FM-1 uses TX ch 3)
- LCD ST7789-class 240x240, D/C on PB5 (not PC8), RASET 40..279,
  MADCTL 0x60, COLMOD 0x55, INVON
- Panel pins: PA0 VOL+, PA1 LEFT, PA3 RIGHT, PH6 PUSH, PH8 HOME, PH9 VOL-
- SARADC: volume pot ch 2, battery ch 9 (near-full default)
- Flash 1 MiB, app area 0x4000..0xA5000, entry 0x02000120

Per-peripheral fidelity (modeled / stored / UNVERIFIED / absent) is
graded in [Limits / UNVERIFIED](#limits--unverified) below and in the
continuation notes; the checks that pin it are the chip-* stages in
[`../firmware/docs/test-matrix.md`](../firmware/docs/test-matrix.md).

## Quickstart (clean checkout)

Needs a stable Rust toolchain (`rustup` default is fine; no nightly
features) and Python 3 for the scenario tools. No firmware package is
in this repo: stock/Onyx `.fwsc` files and Pendel/FLIPSIDE `app.bin`
builds are local validation inputs, never committed.

```sh
git clone <this-repo> pocketamp-emu && cd pocketamp-emu
cargo test --locked --release -p fm1-isa -p fm1-core -p fm1-soc -p fm1-emu -p fm1-map
cargo build --locked --release -p fm1-emu
mkdir -p work out   # LCD snapshots land in work/, WAVs/logs in out/
tools/ci-boot-smoke.sh            # synthetic image only, no firmware
python3 tools/determinism-check.py  # synthetic x2, byte-identical

# with local firmware files, the real checks (each SKIPs unset env):
STOCK_FWSC=/path/Pocket_AMP.fwsc ONYX_FWSC=/path/Onyx_1.19.fwsc \
PENDEL_BIN=/path/pendel-app.bin FLIPSIDE_BIN=/path/flipside.bin \
  python3 tools/panel-scenarios.py --require
STOCK_FWSC=/path/Pocket_AMP.fwsc ONYX_FWSC=/path/Onyx_1.19.fwsc \
PENDEL_BIN=/path/pendel-app.bin python3 tools/usb-scenario.py --require
tools/boot-test.sh stock /path/Pocket_AMP.fwsc 2000
tools/preset-store-test.sh /path/flipside.bin
```

On Pedro's VM the toolchain lives outside `$HOME/.cargo`, so prefix
cargo with `RUSTUP_HOME=$HOME/workspace/toolchains/rust/rustup
CARGO_HOME=$HOME/workspace/toolchains/rust/cargo
PATH=$CARGO_HOME/bin:$PATH` (the `Run` examples below assume that).

## Run

```sh
cargo build --release -p fm1-emu

# official / Onyx package (board from package identity)
./target/release/fm1-emu --fast --fwsc Pocket_AMP.fwsc --ms 2000 \
  --snap 1900 --wav out.wav --keys '1000:PA3,1300:di:440'

# USB cable + host enumeration (headless): SIE answers, host resets and
# enumerates, report ends with the captured descriptors in hex;
# FM1_USB_TRACE=1 logs each transaction/descriptor served
./target/release/fm1-emu --fast --usb --fwsc Pocket_AMP.fwsc --ms 3000

# USB class data probe (MIDI bulk + audio iso both ways, counters reported)
# and a virtual BLE peer (connect + BLE-MIDI note, IRQ 29; UNVERIFIED semantics)
./target/release/fm1-emu --fast --usb-data --fwsc Pocket_AMP.fwsc --ms 3000
./target/release/fm1-emu --fast --fwsc Pocket_AMP.fwsc --ms 4000 \
  --ble-peer '2000:connect,2200:midi:903c64,2600:midi:803c00,3000:disconnect'
# BLE GATT layer (MTU + fragmented write), USB editor surface, bus actions
./target/release/fm1-emu --fast --fwsc Pocket_AMP.fwsc --ms 6000 \
  --ble-peer '2000:connect,2200:gatt:8080903c64,2600:mtu:100,2800:disconnect'
./target/release/fm1-emu --fast --usb-editor --fwsc Pocket_AMP.fwsc --ms 6000
./target/release/fm1-emu --fast --usb-data --fwsc Pocket_AMP.fwsc --ms 8000 \
  --usb-bus '2500:suspend,3500:resume,4500:reset'

# bare app.bin (FLIPSIDE / Pendel): pad 0x120, board flag, entry
python3 -c "open('/tmp/xip.bin','wb').write(b'\0'*0x120+open('app.bin','rb').read())"
./target/release/fm1-emu --fast --bin /tmp/xip.bin --board pocketamp \
  --entry 02000120 --ms 2000 --snap 1900 --wav out.wav
```

`--fast` runs the block runner (micro-op blocks, JIT, idle/loop skipping,
core 1 in slices) instead of stepping every instruction of both cores —
the stock boot is mostly idle/testset polling, and stepping it was ~40x
slower than real time on this VM; with `--fast` a 2000 ms stock boot is
~0.8 s CPU with byte-identical frame/WAV. Without `--fast` (or with
`FM1_NO_BLOCKS`, or a per-instruction debug aid: `--trace`, `--break-pc`,
`--watch`) the reference loop steps every instruction, with the histogram
and interrupt counts. `FM1_NO_JIT` keeps blocks + skipping, no JIT.
LCD snapshots land in `work/lcd_<ms>.bmp`.

Panel script (`--keys`, times in ms): `PA0 PA1 PA3 PH6 PH8 PH9` taps,
`pot:512` volume pot (SARADC ch2), `adc9:900` raw ADC, `di:440` /
`di:440x250` DI sine into ALNK RX.

## Verified boots (2026-12-23, local)

| Firmware | Source | Result |
|---|---|---|
| Official stock | user-supplied `.fwsc` | UI P01, DI audible in WAV (peak 2151) |
| Onyx 1.19 | submodule release `.fwsc` | UI chain screen |
| Pendel dev | built from source (pi32v2, 161044 B) | HOME, push/right/home panel scenario PASS (114 frames, timed LCD) |
| FLIPSIDE | `make cross` app.bin | HOME UI, PA3 changes preset |

First FLIPSIDE boot found a real HAL bug: TIMER4 was never enabled
(assumed SPL left it running) and the LCD delay spun forever. Fixed in
FLIPSIDE HAL (local commit, pending push approval).

## Overnight 2026-12-23 (local only, no push)

- SFC controller modeled at 0x40200 (mode stored, busy reads idle);
  fm1-emu package boots pass the chip key/SFCENC state (2026-12-23).
- `--flash-out FILE` dumps the NOR chip; `tools/preset-store-test.sh`
  boots FLIPSIDE, saves via LEFT+RIGHT chord in CHAIN, asserts the
  journal bank header (FLBH at 0x65000, 792 non-blank bytes) and bank
  stability across reboot from the dumped image: PASS.
- RF/BLE registers (0x14000 block, 0x3101c) stored: stock unknown MMIO
  fell from 9358 accesses to ~90 in a 2-3 s run. Radio not modeled.
- Remaining unknown MMIO modeled (stored registers, one functional
  bit): Wi-Fi MAC/BBP window 0x30000..0x31fff, SFC/clock-divider/AES
  region 0x40000..0x41fff, clock/power block incl. RST_SRC 0x100c0,
  P33 mailbox 0x13e00/04, unidentified 0x13400/0x13600 blocks, and
  the Pocket AMP PLL/PMU block 0x16a00..0x16a1f (PMU status 0x16a10
  bit 16 = charging, active low, driven by the USB cable state).
  Stock unknown MMIO: 90 accesses / 23 addresses -> 0 in both the
  2000 ms headless run (identical instructions/interrupts/audio
  halves) and a 3000 ms panel/DI run. Semantics beyond stored
  readback are UNVERIFIED (radio, dividers, AES, reset-cause bits,
  0x13400/0x13600 identity, charging polarity).
- Stock panel scenario (PA3 x2, PH8, DI 440 Hz): 108 LCD frames,
  2063 audio halves in 3000 ms emulated; ~121 s wall on this VM
  (~40x slower than real time).
- BLE fidelity (local, `crates/fm1-soc/src/ble.rs`, original MIT):
  only the stock firmware initializes BLE. Traced with
  `FM1_BLE_TRACE=1` (RF/BT/ICFG accesses with emulated ms; `full`
  adds the calibration-hot BBP port 0x3101c and RF-die SPI
  0x14028/0x1402c, ~390k accesses in the first second). Stock
  sequence per boot: RF calibration at ~238 ms (0x14040/0x1405c/
  0x1404c, 0x30f00/0x30f04 RMW, MAC 0x31004, BBP port write pairs,
  0x31100/0x31104/0x31330..0x31348/0x30308; repeats ~243/340/386 ms),
  then at ~387 ms `WL_BTEN` 0x14000 = 0x80 -> 0xc0080 -> 0xc0081,
  baseband config (0x2fc40/0x2fc78/0x2fc88, AGC table via
  0x2fd98/0x2fd9c, 0x2fc00..0x2fc28, .bd_base 0x2fc44 = 0x01c10c24,
  0x2000c..0x20168), BLE block 0x2fc80 = 1, engine 0x28000 = 1
  (bits 13/14 pulsed), ICFG unmasking IRQ 29/45 (0x1eef10c =
  0x5f0001, 0x1eef114 = 0x550055), and ~235 ms later the link-open
  column burst (0x28020/0x2801c, columns 0..16, IEN/G2EN/IACK,
  final column 14 = 0x8000) plus BR descriptor setup
  (0x200c0/0x20018/0x2001c/0x200e4/0x2fd40). After that the stock
  firmware touches no BLE register for 8.7 s: it waits for engine
  interrupts that the old model (baseband reads 0, writes dropped)
  never raised, and its IEN read-modify-writes lost bits
  (0x100 instead of 0x101).
  The model stores baseband words (RMW accumulates), implements
  IEN 0x28028 / IACK 0x2802c (write-1-to-clear, reads 0) / IPND
  0x28030 / STAT 0x28038 (bit 1 busy reads idle, bit 7 flag acked
  by bit 6) / G2EN 0x2804c / G2PND 0x28050 / column port
  0x2801c/20/24, tracks off -> rf-enabled -> baseband-ready ->
  advertising-ready (column 14 bit 15 with the event IRQ enabled),
  and raises a periodic event interrupt (IRQ 45, IPND bit 0, STAT
  flag) every 100 ms while advertising-ready. Validated: stock
  reaches advertising-ready at 1243 ms (second boot; first boot
  resets at 626 ms before link-open), its ISR reads IEN = 0x101,
  IPND = 1, acks IACK = 1, reads G2PND/G2EN, STAT = 0x80, writes
  STAT = 0xc0, exactly the pendel-bsp register facts; 88 events in
  a 10 s run, LCD frames unchanged (73), unknown MMIO still only
  the 2 null-page reads. Stock panel scenario PASS with pinned
  frame hashes plus a `ble_state: advertising-ready` assertion
  (22 events by 3300 ms). Refuted: baseband-reads-0 (RMW bit loss),
  BBP-port-stored (blank UI, earlier bisect). UNVERIFIED: radio,
  advertising interval/timing (100 ms is a round model value),
  column 14 bit 15 semantics, and every register meaning beyond
  stored readback + the status words above. fm1-emu prints
  `ble state=... events=...` plus a `ble peer ...` line.
- BLE virtual peer (local, same file): `--ble-peer
  '2000:connect,2200:midi:903c64,2600:midi:803c00,3000:disconnect'`
  (also `T:rx:HEX` raw payloads; actions before advertising-ready
  defer until the link opens, RX implies connect). UNVERIFIED
  semantics, only from the register facts above: connect pends
  IPND bit 0 / IRQ 45 + STAT flag and moves to `connected`
  (periodic events continue); an RX packet queues in the model,
  pends IPND bit 8 / IRQ 29 + STAT flag, mirrors length/sequence/
  bytes into spare columns 17..; IACK bit 8 pops the queue and
  re-pends while packets remain. The payload is deliberately NOT
  written into the `.bd_base` RAM descriptor window: no
  connected-state trace exists, so a guessed descriptor format
  would corrupt firmware RAM. Instead modeled-register accesses
  while RX-pending (plus the first connection-event sequence) are
  logged in the `ble peer ... isr_accesses=[...]` report line.
  Validated on stock (4000 ms): survives connect + 2 BLE-MIDI
  packets + disconnect, LCD frames unchanged (65), unknown MMIO
  still the 2 null-page reads, and its RX ISR is distinct from the
  event ISR: reads IEN = 0x101, IPND = 0x100, IACK = 0, writes
  IACK = 0x100 (both packets acked; no G2/STAT/column reads, so
  payload consumption, if any, happens outside that ISR or not at
  all without real connection/GATT state). UNVERIFIED: everything
  past the pend/ack bits — connection parameters, GATT, where RX
  payloads land in RAM, TX. Unit tests in `ble.rs` + a SoC script
  test pin IRQ 29 pending/ack.
- USB class data (local, `crates/fm1-soc/src/usb.rs`): `--usb-data`
  (implies `--usb`) exercises the configured device's class paths
  after SET_CONFIGURATION, `--usb-midi 'T:903c64'` injects timed
  host MIDI. The captured configuration is parsed into
  interfaces/endpoints (report `usb interface ...` lines,
  cross-checked against the descriptor bytes by
  `tools/usb-scenario.py`, which now runs `--usb-data` and pins
  stock data floors). Probe: MIDI bulk OUT note on/off + bulk IN
  polls, audio iso IN recording (SET_INTERFACE alt, SET_CUR where
  offered; PCM decoded at 1/2/3/4-byte subframes — the stock
  24-bit stream included), audio iso OUT playback (440 Hz sine at
  the format's rate/channels/sample size), interrupt IN polls;
  ACK/NAK/STALL and probe control errors counted in the
  `usb data ...` line, counters cumulative across the stock
  reset/re-enumeration. Vendor/unknown bulk endpoints are listed,
  never poked with an invented payload. Stock (316-byte
  configuration): IF0 audio-control, IF1 audio-streaming alt1
  EP0x03 iso OUT max270, IF2 audio-streaming alt1 EP0x83 iso IN
  max270 (2 ch, 24-bit, 44100 Hz both), IF3 audio-control, IF4
  MIDI-streaming EP0x84 bulk IN / EP0x04 bulk OUT max64. At
  3000 ms with DI 440 Hz: midi_out_packets=3 (note on before the
  reset, on+off after), midi_in_packets=0 (no echo — reported, not
  assumed), audio_in ~2000 packets, 0 empty/underruns, peak
  ~13000, 0 clipped; audio_out ACK on every packet (~2000, 0
  NAK/STALL); no probe errors; LCD frames unchanged. That proves
  the firmware's USB stack accepts MIDI bulk and streams audio
  both ways in the model; whether it acts on the MIDI notes
  musically is not observable headless.
  2063 audio halves in 3000 ms emulated. (The ~121 s wall figure
  from before `--fast` is superseded: the 3300 ms scenario now runs
  in ~1.6 s wall on this VM; see Performance.)

## Continuation 2026-12-23 (hardening + fidelity, local only)

- **Parser/queue hardening**: non-ASCII hex in `--keys`/`--ble-peer`/
  `--usb-midi` (and the shared fm1-soc script) panicked slicing the
  string at byte offsets; hex now parses byte-wise with payload caps,
  reversed holds / taps at u64::MAX / DI past Nyquist / absurd encoder
  spins are refused, and the script queue (100k actions), BLE RX queue
  (64, counted), USB host-MIDI queue (4096 packets, `midi_out_dropped`
  in the report) and device SysEx reassembly (64 KiB) are bounded.
  Saturating time/encoder arithmetic; `.fwsc` container block cap.
- **LCD DMA timed by default on this board** (as on the SMK-37;
  `lcd_timed` is tri-state, `FM1_LCD_INSTANT` forces the old instant
  model, FM-1 default unchanged). SPI1 transfers take their wire time
  at 60 MHz/(BAUD+1): panel frames stock 121 -> 114 (BLE
  advertising-ready 1222 -> 1242 ms), Onyx 72, Pendel 112 -> 114,
  FLIPSIDE 1215 -> 93 (its redraw is DMA-bound on hardware; instant
  transfers let it redraw ~13x too often). 10 of 20 panel hashes
  re-recorded after visual review of every frame (same screens and
  navigation, redraw/meter phase only); panel 4/4 PASS twice.
- **NOR flash**: page program wraps within its 256-byte page and
  erase commits on CS release, as on the chip (both were linear /
  on-address before); an empty program is not an operation.
  FLIPSIDE's driver already never crosses a page; preset-store PASS.
- **SARADC/GPIO**: Pocket AMP ch0/ch1 are ordinary ADC channels, not
  FM-1 matrix rows (they read 0 before); all 16 channels + ack/IRQ
  pinned. Panel pins configured as outputs read their OUT bit.
  MADCTL/COLMOD are stored, not applied (UNVERIFIED). ALNK overrun
  catch-up, pend-survives-disable, and timer extremes (PRD 0,
  CNT past PRD, largest prescaler exact) are pinned by tests; PWM
  and timer source-select modes have no register facts in this repo
  and stay unmodeled (see the fidelity matrix).
- **Determinism**: `tools/determinism-check.py` runs synthetic,
  stock (panel+DI+USB data+BLE peer combined) and FLIPSIDE twice and
  asserts byte-identical report/WAV/snapshots/flash, with wall times
  (stock 1.66 s, FLIPSIDE 2.51 s on this VM). Boot smoke: ci-boot-smoke
  0.18 s wall; boot-test 4/4 at 2000 ms emulated in 0.92-1.79 s wall.

## Continuation 2026-12-23 (BLE GATT / USB editor / peripherals / perf, local only)

- **BLE GATT layer** (`--ble-peer 'T:mtu:100,T:gatt:HEX'`): the virtual
  peer gains an ATT MTU (default 23, per-connection, reset on
  disconnect) and characteristic writes fragmented at MTU-3 into the
  RX queue, atomically (a write that does not fit whole is dropped
  whole). Disconnect/reconnect counters; firmware column writes while
  connected are logged (`tx_columns`) as the only observable TX-side
  surface. Peer-layer semantics UNVERIFIED against the stock stack.
  Stock probe: 44-byte write at MTU 23 (3 fragments), MTU 100 (1),
  disconnect, reconnect at the default MTU (3) -- 7/7 fragments acked,
  `tx_columns=[]` (no TX column write observed), frames unchanged.
- **USB editor surface** (`--usb-editor`, `--usb-bus
  'T:suspend,T:resume,T:reset'`): standard requests only --
  GET_CONFIGURATION/INTERFACE/STATUS, unadvertised descriptor
  indexes, alternate-setting switching away and back,
  CLEAR/SET_FEATURE(ENDPOINT_HALT) with IN polls, SysEx identity
  request + 200-byte fragmented SysEx, SET_CONFIGURATION 0 and back;
  every outcome recorded (a stall is the firmware's answer). Suspend
  stops SOF/transactions (INTRUSB bits UNVERIFIED). Observed: stock
  stalls GET_INTERFACE 3/4 and GET_STATUS interface, serves config
  index 1 as config 0, ACKs SET_FEATURE(ENDPOINT_HALT) but the IN
  poll NAKs (not actually halted), no SysEx identity reply,
  SET_CONFIGURATION 0/1 correct; Onyx answers every interface and
  stalls SET_FEATURE. Alt-switching away/back during data-probe
  streaming stops stock audio (the host does not re-SET_CUR).
  Suspend 1 s + scripted reset: stock re-enumerates, audio resumes.
  No vendor request/payload is invented.
- **Peripherals**: SPI2 CON done bit is timed like its IRQ (they
  disagreed); UART TX DMA completes after its bytes' wire time at
  31250 baud instead of instantly; panel contact bounce is
  scriptable (`--keys 'T:PA3:bounce'`, deterministic ~1.4 ms train;
  stock bounce tap = clean tap, 83 frames); watchdog
  feed/stop/period-change semantics pinned (period change without a
  feed keeps the deadline -- model rule, UNVERIFIED). RTC is a
  stored P33 bank only and I2C is not mapped: no register facts in
  this repo, so neither is invented (fidelity matrix).
- **Perf**: `tools/perf-check.py` profiles boot/panel median wall
  with byte-identical report/WAV asserted. LCD DMA now consumes
  pixel pairs a window row at a time (`Lcd::feed_dma`, equivalence
  with per-byte feed pinned over random streams/windows/chunkings).
  Interleaved A/B x7 on this VM: stock panel median 1.232 -> 1.134 s,
  FLIPSIDE 2.602 -> 2.419 s (~7-8%), output identical.

## Clock (360 MHz stock)

The Pocket AMP board now boots at its stock CPU clock, 360 MHz
(`Board::cpu_mhz`; `machine::Options::mhz` is `Option`, `None` = the
board's stock clock, and fm1-emu pins another with `--clock-mhz N`,
alias `--mhz`). FM-1/SMK-37 keep the upstream nominal 240 MHz: their
timing calibrations and pinned hashes were taken there, and the live/
web/plugin front ends still pin their own clock explicitly.

Evidence chain for 360: same chip and M-VAVE loader as the FM-1, where
it was read off units — PLL1 = 24 MHz / 12 * 270 = 540 MHz, system
clock 2/3 of it, HSB /2, LSB /3 (pendel-bsp `fm1_clock.h`; FLIPSIDE's
HAL clock check compares the same values), and the app is entered at
360 MHz (docs/isa-notes.md). **UNVERIFIED** on a Pocket AMP unit
itself: no loop timing or register readback from that board is in
either repo, so this is the same-bootloader extrapolation. The
bootloader's clock registers are seeded on the Pocket AMP board
before the run (CLK_SYS_CON 0x10014 = 6, PLL1 0x119a8/0x119ac =
0x0940022b/0x0750310c, HSB 0x10008 = 0x00010200, MUX 0x1000c =
0x1c1), so a firmware checking the stock clock sees it; writes to
them still do not move the modeled clock (dividers unmodeled).

Every timed peripheral already derived real time from `Periph::hz`
(TIMER4/TIMER0-3/TIMER5 from the 24 MHz crystal ratios, ALNK at
24 MHz/544, OS tick, SPI1 60 MHz/(BAUD+1), SPI2, UART, ADC, USB
1 ms frames, BLE event, watchdog, script/snapshot ms), so a virtual
millisecond stays a real one at 360; the one fixed-240 leftover,
the BLE trace's ms stamp, now uses `Periph::ms()`.

Validated at the new default: stock panel scenario PASS with all
five frame hashes unchanged (121 LCD frames vs 129 at 240, BLE
advertising-ready 1222 ms vs 1243, deliberate reset 612 ms vs 623
in a 10 s run — CPU-bound init finishing earlier in real time);
FLIPSIDE PASS after re-recording home/preset-next/param (frames
reviewed visually: same screens, redraw phase; 1215 frames vs 810,
WAV byte-identical, sha256 `58ffb437...` both clocks). Seeding the
clock registers alone (pinned 240 MHz) moves the stock reset
626 -> 623 ms and 10 s frames 73 -> 65; without seeding the 240 MHz
WAV is byte-identical to before, so the stock firmware does read
the clock setup and takes the stock-clock path. Perf (stock 10 s
DI, interleaved A/B, median wall on this shared VM): 240 MHz 2.49 s,
360 MHz 2.40 s — idle skipping absorbs the 1.5x cycles (skipped
2.21G -> 3.39G, instructions ~215M both). Onyx/Pendel scenarios were
re-run in the continuation block: Onyx PASS with all hashes unchanged
at 360; Pendel splash-or-home/home moved the same way FLIPSIDE's did
(same HOME screen reviewed visually, waveform redraw phase; 112
frames vs 113 at 240, WAV clock-dependent) and were re-recorded —
`--clock-mhz 240` reproduces the old Pendel hashes exactly and 360
is deterministic across two runs. Panel scenarios at the stock
clock: 4/4 PASS (stock 121, Onyx 72, Pendel 112, FLIPSIDE 1215).

## SFC (flash decryption)

Package boots (`--fwsc`) hand the model the chip key derived from
the package's `isd_config.ini` blob plus the loader's SFCENC state:
CON=3, plain window UNENC_L..UNENC_H from the protected image's end
(stock: flash 0xb5000) to 0x07ffffff. Below the window the XIP view
decrypts what the chip holds; inside it reads as stored; firmware
writes to SFCENC (0x40300/08/0c) re-read the shown blocks, and a
bare `--bin` boot has no key (chip as stored). Stock ends at CON=3
with the plain window from 0xb5000, frame/WAV unchanged.

The decrypt formula was cross-checked against FLIPSIDE's RE notes
(`firmware/docs/sfc-research-notes.md`): 32-byte blocks, block at
flash address A seeded `k0 = chip_key ^ (((A - 0x4000) >> 2) &
0xffff)` (chip key 0x980f on this board), byte XOR `k & 0xff`, then
`k = ((k << 1) ^ (0x1021 if k & 0x8000)) & 0xffff`. The emulator's
`fwsc::unscramble`/`unmask` and the XIP block path implement exactly
that (seed truncation to 16 bits included: the keystream repeats at
flash 0x44000). Test vectors computed from the documented formula
alone — first/second block, last block below 0xb5000, seed wrap, a
known plaintext/ciphertext pair at 0x5000, partial block — are
pinned in `fwsc::tests::sfc_keystream_matches_documented_formula_unverified`,
and the encrypted-window behavior (decrypt below, plain inside,
window move, CON=1/0, no-key) in
`soc::tests::sfc_encrypted_window_decrypts_below_the_plain_window`.
They agree with FLIPSIDE's independent `sfc_crypt` hand-computed
head bytes. **UNVERIFIED**: no captured vendor plaintext/ciphertext
vector exists in either repo, so this pins the documented
algorithm, not the hardware; the stock package booting through the
decrypt is indirect evidence only. Chip-key derivation from
`isd_config` is implemented here (upstream fm1-emu) but the RE notes
do not specify it, and SFC controller timing / XIP gating
(0x40200 busy, read mode) is stored-register only. None of this
closes the flashing gate: vendor container format, a captured
vector, and the twice-compared 1 MiB backup are still missing.

## Performance (`--fast`)

Profiled 2026-12-23 by RIP sampling (no `perf` on this VM: ptrace
sampling at 2 ms over a 20000 ms stock run, ~1600 samples) —
hotspots: `run_blocks` ~25% (inlined runner), `pair_hold` ~14%,
JIT-generated code ~12%, the careful pair path
(`exec_careful`/`exec_fast_paired`/`block_at`/`finish`) ~17%
combined, `decode_win` ~3%. Safe win taken: `pair_hold`'s
per-register piece loop (a `step_by` iterator with a `div` per
call) is now branchless piece-mask expansion with an unchanged-
register fast path, and `pair_commit` skips zero masks; equivalence
checked against the old algorithm on 200k values and pinned by
`pair_hold_masks_are_the_changed_pieces`. Interleaved A/B (stock
`--fwsc --ms 10000`, DI 440 Hz, CPU seconds, median of 5):
1.80 s -> 1.71 s (~5%; a second round measured 1.88 -> 1.73),
frame and WAV byte-identical (stock scenario hashes unchanged,
WAV sha256 `a82eab68...` both sides). Remaining hotspots are the
runner/JIT core and were left alone: no semantics risk for single-
digit gains overnight. Absolute numbers are this small shared VM's;
the shape (boot-heavy, then idle skipping) is the portable part.

## Limits / UNVERIFIED

- SPL/bootrom handover is synthesized (user mode, boot params, PLL0
  and Pocket AMP clock bootloader values), not executed.
- CPU clock: Pocket AMP at its stock 360 MHz by default (see Clock;
  `--clock-mhz` pins another), FM-1/SMK-37 at the upstream nominal
  240. 360 on the Pocket AMP is extrapolated from FM-1 units with the
  same chip/loader, UNVERIFIED on that board; clock-divider/PLL
  writes are stored registers and do not move the modeled clock, and
  per-instruction cost is still 1 cycle (the strict cost model is
  calibrated in 240 MHz cycles).
- LCD gamma/porch/power init not validated by emulation.
- BLE radio itself (advertising on air, connection/GATT state, RX
  payload placement in RAM, timing), Wi-Fi radio,
  analog SARADC behavior, AES and clock dividers: register/state
  model only (see BLE fidelity above), not hardware fidelity. USB: the SoC's
  SIE + host model (upstream fm1-emu) is now reachable headless via
  `fm1-emu --usb` (cable from power-on; Pocket AMP PMU charging bit reads
  active; host bus-resets and enumerates once the firmware raises its
  pull-up: GET_DESCRIPTOR device/configuration/strings, SET_ADDRESS,
  SET_CONFIGURATION; a stalled manufacturer/serial string is skipped).
  The report captures the descriptor bytes exactly as served
  (`tools/usb-scenario.py` asserts structure + byte-identical descriptors
  across two runs; stock: 3654:7756 "Pocket AMP", manufacturer
  "Jieli Technology", 316-byte configuration, enumerates before and
  after its deliberate 623 ms reset; `--usb-data` class probe and
  stock results above). UNVERIFIED: real-host timing, class
  behavior past the probe (MIDI note effect, audio routing/gain,
  vendor requests), SIE access time (1 us estimate), charging
  polarity, and
  the second USB PHY (0x16800, stored + ready-bit on PocketAmp,
  mirroring SMK-37).
  SFC: package boots now hand the chip key + loader SFCENC state to
  the model (stock ends at CON=3, plain window from 0xb5000, frame/WAV
  unchanged); decrypt formula matches FLIPSIDE's RE notes but has no
  captured vendor vector, controller timing/XIP gating UNVERIFIED.
  Nothing here proves a flash is safe alone: 1 MiB backup rule
  still applies.
- Stock/Onyx/Pendel binaries are validation-only, never committed here.

## Panel scenarios + CI

`tests/panel-scenarios.json` + `tools/panel-scenarios.py`: scripted
panel runs per firmware (stock preset/push/home, Onyx chain nav,
Pendel splash/push/right/home, FLIPSIDE HOME -> preset -> CHAIN ->
PARAM) with sha256 frame-hash assertions on each LCD snapshot and
distinct-frame checks where a key must change the screen. Firmware
paths come from env vars (`STOCK_FWSC`, `ONYX_FWSC`, `PENDEL_BIN`,
`FLIPSIDE_BIN`); unset = SKIP. `--record` rewrites the hashes after
reviewing the frames in `out/panel-<name>-<label>.bmp`.

`.github/workflows/ci.yml` runs `cargo test --locked --release` on the emulator crates
(fm1-isa/core/soc/emu/map; fm1-live/web/plugin have their own
workflows),
builds the emulator and runs `tools/ci-boot-smoke.sh`. No firmware
package runs in CI: stock is user-supplied/validation-only, Onyx and
Pendel binaries are not redistributed here, FLIPSIDE builds in its
own repo. The CI smoke uses a synthetic nop-slide image (CLI, board
entry, snapshot/WAV writing) plus manifest validation; it does not
prove any firmware boots. Real boots stay local via
`tools/boot-test.sh` and the panel scenarios (or `FLIPSIDE_BIN` on a
self-hosted runner).

Current recorded state (2026-12-23, 360 MHz + timed LCD DMA):
stock PASS (114 frames), Onyx PASS (72), Pendel PASS (114) and
FLIPSIDE PASS (93), 20 hashes pinned, frames reviewed visually;
final verification sweep re-ran panel 4/4, USB 3/3, determinism,
soak (short), fault, input, audio, chord and roundtrip PASS with
409 release tests (isa/core/soc/emu/map). The first recording that
night, before the clock/timed-LCD blocks, was 129/72/113/810.
The stock scenario previously failed with 1 blank
frame: storing the BBP port 0x3101c verbatim (5ce5c17) left the stock
firmware waiting on it; the port now reads idle. Pendel (built from
source with the JieLi pi32v2 toolchain, app.bin 161044 B) first stuck
on its splash: the emulator pended ALNK channel 3 (bit 7, an FM-1
habit) on the Pocket AMP board too, Pendel acks only channels 0/1,
and IRQ 11 stormed (13.2M interrupts in 1200 ms), starving its main
loop until its 3 s watchdog reset. PocketAmp now pends only the
channels CON1 sets up, and CON0 half bits read as 12+ch (pendel-bsp,
verified on a unit) instead of bit 15 only. Onyx chain-right was
re-recorded after the fix (PA3 lands as preset P01 -> P02, frame
reviewed; its other hashes unchanged).

## Decisions for Pedro

Nothing below was done overnight; all of it waits for your word.

1. **Push**: the emulator work (this branch included) and the
   FLIPSIDE HAL TIMER4 fix are local only. Push to your repos, keep
   local, or split (emulator yes / FLIPSIDE later)?
2. **Upstream**: offer the Pocket AMP board profile to fm1-emu
   upstream (MIT, attribution in `LICENSE`), or keep it a local
   FLIPSIDE tool for now?
3. **Next fidelity block**: clock, BLE peer/GATT, USB editor/bus,
   soak/fault/input/audio and CLI hardening blocks are done
   (above). Remaining choice: real connected BLE, deeper USB
   editor, NAM A2-Lite, or wiring the FLIPSIDE audio callback on
   the chip path (its silence is a missing registration, see
   `MORNING-REPORT-2026-12-23.md` addendum 5) — plus whether the
   timed LCD stays the default (`FM1_LCD_INSTANT=1` reverts).
4. **Flashing stays blocked** until: twice-compared 1 MiB backup,
   a captured SFC vector or vendor-format package, and a rehearsed
   recovery path. The emulator does not change that gate.
5. **LCD gamma** is UNVERIFIED by emulation; only a hardware photo
   comparison closes it. Worth doing next time the unit is on the
   desk, before UI colors are judged final.
