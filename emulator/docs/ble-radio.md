# BLE radio — register/fact inventory (Pocket AMP profile)

Research notes for the emulator's BLE model
(`crates/fm1-soc/src/ble.rs`, original work, MIT like the rest of the
emulator). This page separates what is **traced** (the stock Pocket
AMP firmware's own register accesses, `FM1_BLE_TRACE`, 2026-12-23),
what is a **register fact** (pendel-bsp, MPL-2.0 — facts only, no
code copied), what is **model invention** (UNVERIFIED scaffold), and
what is **absent** (no fact in this repo; not invented). Nothing here
is a claim that anything is on air, and nothing here is copied from
stock/Onyx/Pendel code.

## What exists

### RF / calibration window (stored; radio not modeled)

| Address | Traced behaviour | Model |
|---|---|---|
| `0x14000` `WL_BTEN` | `0x80 -> 0xc0080 -> 0xc0081` at ~387 ms; bit 0 = RF/BT domain enable | bit 0 tracked (state machine), word stored for RMW |
| `0x14028`/`0x1402c` | RF-die SPI, ~390k accesses in the first second with the BBP port | stored (bisected harmless) |
| `0x14040`/`0x1405c`/`0x1404c` | RF calibration burst at ~238 ms, repeats ~243/340/386 ms | stored |
| `0x14000..0x140ff` | RF/BLE block | stored readback |

### Wi-Fi MAC/BBP window `0x30000..0x31fff` (stored)

Traced: `0x30f00`/`0x30f04` RMW (`|= 0x400` / `|= 0x800`, x9),
MAC `0x31004 = 3`, BBP port write pairs at `0x3101c`,
`0x31100`/`0x31104`/`0x31330..0x31348`/`0x30308`, `0x3030c = 0x1e`.
Model: stored, except `0x3101c` reads 0 (idle) — storing it verbatim
left the stock firmware waiting and its LCD task never drew (1 blank
frame instead of 108+; bisected 2026-12-23). Whether this window is
Wi-Fi, RF calibration, or both on this board is **not established**;
the model takes no position beyond stored readback + idle port.

### BT baseband `0x20000..0x2ffff` (stored + modeled status words)

Traced config: `0x2fc40`/`0x2fc78`/`0x2fc88`, AGC table via
`0x2fd98`/`0x2fd9c`, `0x2fc00..0x2fc28`, `.bd_base` window base
`0x2fc44 = 0x01c10c24` (stock value; each firmware writes its own),
`0x2000c..0x20168`, BR descriptor setup
`0x200c0`/`0x20018`/`0x2001c`/`0x200e4`/`0x2fd40`.
Model: stored readback (RMW accumulates — reading 0 lost IEN bits,
`0x100` instead of `0x101`), `0x2fc44` kept as the window base.

Modeled words (pendel-bsp register facts; stock ISR behaviour in
emulation matches them):

| Address | Name | Semantics modeled |
|---|---|---|
| `0x2fc80` | BLE block enable | bit 0 tracked, word stored |
| `0x28000` | engine control | bit 0 tracked (stock pulses bits 13/14), word stored |
| `0x2801c`/`0x28020`/`0x28024` | column port cmd/data/result | cmd = column<<10 \| link<<4 \| op; op 5 = write, 2 = read; 4 links x 32 columns kept (stock writes link 0, columns 0..16) |
| `0x28028` | IEN | bit n = event, bit 8+n = RX, per link |
| `0x2802c` | IACK | write-1-to-clear, reads 0 |
| `0x28030` | IPND | pending bits, writes dropped |
| `0x28038` | STAT | bit 7 flag (acked by writing bit 6); bit 1 busy reads idle, never set in the model |
| `0x2804c`/`0x28050` | second group enable/pending | enable bits stored, bit 8+n acks pending; **nothing in the model ever pends this group** (no source fact) |
| `0x2001c` | clock-compare arm | self-clearing: written 1, reads 0; capture word `0x20020` reads 0 (no clock model) |

Interrupts: event = IRQ 45, RX = IRQ 29 (stock unmasks both in ICFG:
`0x1eef10c = 0x5f0001`, `0x1eef114 = 0x550055`). Stock event ISR in
emulation: reads IEN `0x101`, IPND `1`, acks IACK `1`, reads
G2PND/G2EN, STAT `0x80`, writes STAT `0xc0`. Stock RX ISR (virtual
peer): reads IEN/IPND `0x100`, writes IACK `0x100`, no G2/STAT/column
reads — payload consumption, if any, is outside that ISR or does not
happen without real connection/GATT state.

### Bring-up state machine (model, from the traced sequence)

`off -> rf-enabled` (`WL_BTEN` bit 0) `-> baseband-ready`
(`0x2fc80` bit 0 + `0x28000` bit 0) `-> advertising-ready` (final
link-open column write, column 14 = `0x8000`, with the event IRQ
enabled; stock reaches it at ~1222-1243 ms depending on clock/LCD
timing) `-> connected` (virtual peer only). While advertising-ready
or connected the model raises a periodic event interrupt every
100 ms (round model value, UNVERIFIED timing). Powering any enable
bit down drops the peer, queue, pendings and deferred script.

## Model invention (UNVERIFIED, labelled in code)

- Virtual peer (`--ble-peer`): connect pends IPND bit 0/IRQ 45, RX
  pends bit 8/IRQ 29, IACK bit 8 pops one queued packet and
  re-pends while more remain. Payloads are mirrored into spare
  link-0 columns 17..31 (len/present/sequence/24 payload bytes) as a
  diagnostic exposure — **not** where hardware puts them.
- GATT layer: ATT MTU (default 23, per-connection, reset on
  disconnect; spec constants, not stock measurements) and
  characteristic writes fragmented at MTU-3, dropped whole if they
  do not fit the 64-packet RX queue.
- Firmware column writes while connected are logged (`tx_columns`)
  as the only observable TX-side surface; stock has never been seen
  to write one in emulation.
- Counted, never silent: unknown column ops, columns >= 32, peer RX
  truncated to 251 bytes, mirror truncations (`col_unknown=`,
  `col_range=`, `rx_truncated=`, `mirror_truncated=` in the
  `ble peer ...` report line).
- Pinned model rules with no trace behind them: second group never
  pends, STAT busy never set, clearing column 14 does not leave
  advertising-ready, masking IEN drops the line but not the pending
  bit. Tests name these as model rules, not hardware claims.

## Absent — the actual gaps

No fact in this repo establishes any of these; implementing them now
would be invention, so they stay unmodeled until a trace or a
register fact exists:

1. **On-air behaviour**: advertising payload/interval/channels,
   device address source, scan response, connection parameters.
2. **RX descriptor format**: where payloads land in the `.bd_base`
   RAM window (programmed at `0x200c0`/`0x20018`/`0x2001c`/
   `0x200e4`/`0x2fd40`). No connected-state trace exists; writing a
   guessed format would corrupt firmware RAM.
3. **TX path**: no descriptor/column format is known; only the
   `tx_columns` evidence log exists.
4. **Pairing/bonding/SMP, ATT/GATT database**: service/characteristic
   handles (incl. the BLE-MIDI characteristic as the stock stack
   exposes it), MTU the stock stack actually negotiates.
5. **Central role**: scanning/connecting out (what a KEYS mode or a
   Chocolate Plus link would need from FLIPSIDE firmware) — the
   traced stock sequence is peripheral bring-up only.
6. **Column semantics** beyond "14 bit 15 ends link-open", links
   1-3, the second interrupt group's source, STAT busy timing,
   sleep/clock behaviour (`0x2001c` capture), RF calibration meaning.
7. **FLIPSIDE firmware side**: no chip BLE stack exists yet; the
   CONNECT screen says so honestly and only the BLE-MIDI packet
   decoder is real. This emulator model is the scaffold a future
   stack would be developed against — it does not make the radio
   work on hardware.

Next evidence step (when wanted): a connected-state stock trace
(`FM1_BLE_TRACE` + the `isr_accesses` log) against a peer that
completes a real connection, or register facts for the descriptor
window. Until then: stored + status words + counted unknowns.

## Stock peer run (2026-12-23)

Stock package, `--ble-peer '2500:connect,2700:midi:903c64,3200:disconnect'`,
4 s: `advertising-ready` at 1242 ms, 28 engine events, peer
connects=1 disconnects=1, RX 1 packet/5 bytes acked, no unknown
column ops/truncations, TX columns still never written by stock.
ISR accesses match the modeled words (event IEN/IPND/IACK/G2/STAT,
RX IEN/IPND/IACK). This is emulator-model evidence only: on-air
behaviour, GATT database and descriptor format stay UNVERIFIED
(absent list above), and FLIPSIDE firmware has no radio stack yet.

## Access census + link-open burst (2026-12-23, second trace)

Stock package, `FM1_BLE_TRACE=1`, 6 s, peer
`2500:connect,2700:midi:903c64,3000:gatt:903e64,3500:rx:9c000000,5000:disconnect`
(3 RX packets / 12 bytes acked, TX columns still never written):
1578 logged accesses. Before advertising-ready (1242 ms): RF 100,
Wi-Fi/BBP window 156, BT baseband 574, ICFG 176. Advertising
(1242-2500 ms): 227 accesses, all BT baseband, 17 distinct
addresses. Connected (2500-5000 ms): 246 accesses, only the six
ISR status words (`0x28028/2c/30/38`, `0x2804c/50`) -- no column
port, no descriptor/RAM window, no RF, no classic-BT/audio
register activity of any kind; after disconnect the same six.
So the virtual peer proves the stock ISR ack path and nothing
past it: payload consumption, GATT and any BT-audio path remain
absent/UNVERIFIED (a real LL connection is still the missing
evidence, per the absent list).

The link-open column burst is deterministic: identical 28 writes
at 1242 ms in peer and no-peer runs -- columns 0..16 cleared,
then 14=`0x0320`, 1=`0x8000`, 15=`0xc000`, 8=`0x41a5`,
6=`0x2000`, 2/7/0 cleared, 14 cleared, 0 cleared, finally
14=`0x8000`. Replayed verbatim in
`stock_link_open_column_burst_replayed_verbatim` (only the final
write flips the model to advertising-ready; final columns
1=`0x8000`, 6=`0x2000`, 8=`0x41a5`, 14=`0x8000`, 15=`0xc000`,
rest 0). What those values mean stays UNVERIFIED.

## Connection-event scheduler model + firmware loopback (2026-12-24)

`ConnSchedule` (in `crates/fm1-soc/src/ble.rs`) models connection
anchors, channel selection algorithm #1, slave-latency skipping
and supervision timeout from the specification, mirroring the
firmware's portable scheduler (`firmware/app/flip_ble_radio.c`,
with original AES-128/CCM/c1/s1 crypto in `flip_ble_crypto.c`).
The firmware loopback proves advertise -> CONNECT_IND -> SMP
pairing -> LL encryption -> BLE-MIDI CC/PC + editor notify
central<->peripheral in the host emulator
(`firmware/tests/flip_ble_radio_test.c`, docs:
`firmware/docs/ble-radio-hal.md`).

This changes nothing above about the AC791N: the scheduler is a
specification model, not a register program; the stock periodic
event and virtual-peer semantics stay exactly as traced, and
RF/baseband behaviour remains UNVERIFIED. The firmware's AC791N
HAL stub refuses every transmission
(`FLIP_BLE_RADIO_ERR_UNVERIFIED`) until a hardware-proven
baseband driver exists.
