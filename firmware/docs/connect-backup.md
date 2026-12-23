# CONNECT / SYSTEM, BLE-MIDI, Chocolate Plus, backup/restore

Status as of 2026-12-23. Everything here runs in the host
emulator and the offline tests; nothing has been flashed.

## Honest scope: no BLE radio yet

`app/flip_ble_midi.c` is a portable BLE-MIDI **packet decoder**:
header/timestamp bytes, running status, real-time bytes,
multi-packet SysEx, malformed counting. CC/PC dispatch into the
same app handlers USB-MIDI uses, and editor SysEx
(`F0 'F' 'S'` + 7-bit-packed `flip_proto` frame + `F7`) goes to
`flip_app_editor_handle`, with the packed reply emitted as
BLE-MIDI packets (<= 20 bytes) through a TX sink.

There is **no chip BLE stack**: the AC791N radio/HAL path is
UNVERIFIED, nothing advertises/pairs/connects, and the CONNECT
screen says `BLE RADIO / UNVERIFIED` rather than faking a
connection. Packets today come from a virtual peer:
`flipside_emu --headless --ble-check` injects Chocolate Plus
presses, expression, PC and a garbage packet through the real
decoder and prints the stats. A future proven radio HAL feeds
the same `flip_ble_midi_rx_packet` entry point.

## Chocolate Plus footswitch + expression

- Switches A-D are CC20-23, press = value >= 64, release
  ignored. They **shadow** the parameter CCs 21/22/23 (delay
  mix / reverb mix / mod mix stay editable via UI/editor).
- Expression pedal defaults to **CC11** (standard expression
  controller) driving the assigned parameter (default MASTER).
  The expression CC may not be 20-23 (it would be unreachable).
- Assignable actions: none, preset -/+, scene A/B (stub
  selection only, morph is parked, no DSP change), tuner
  (enter/leave screen), looper transport, bypass (dry input to
  output, runtime only), master mute (runtime only), setlist
  -/+. Preset/setlist steps keep the unsaved-edit dialog guard.
- Defaults: A preset -, B preset +, C tuner, D looper.
- Assignment persists in reserved bank slot **125** (`FLFS`
  magic/version/CRC32 record; preset schema untouched), is
  editable on the CONNECT screen (PUSH edit, encoder/L/R assign,
  PARA defaults, 2 s debounce save) and via editor
  `GET/SET_FOOTSWITCH` (0x55/0x56, SET saves at once; payload
  `[action A..D, expr_cc, expr_pid u16 LE]`).

## Editor backup/restore

`FLIP_CMD_BACKUP` (0x30) / `FLIP_CMD_RESTORE` (0x31), chunked
over the same editor transports (USB-MIDI and BLE-MIDI SysEx).
Records (v2): kind 0-79 preset slots (P01-P80), 80 global EQ
(bank 126), 81 setlist (127), 82 footswitch (125) — 83 records,
11-byte present mask. Each record is the raw 768 B bank payload
in six 128 B chunks. A full v2 restore manifest is declared in
batches (begin sub-op 4 + append sub-op 5) because 83 entries
exceed the 256 B proto payload. Legacy v1 numbering (0-39
presets, 40/41/42 globals, 43 records) remains readable and
restorable: append version byte `1` to backup requests, and
restore begin sub-op 0 keeps v1 numbering for the session, so
an old backup lands in the same bank slots. Full sub-op layout
is documented at `editor_backup` in `app/flip_app.c`.

- Backup manifest/info/chunk report `present`: 0 absent (preset
  never saved), 1 valid, 2 stored but corrupt (raw bytes still
  readable). Global records absent from the bank back up as
  their current serialized state.
- Restore declares the set with per-record CRC32 first, stages
  one record at a time, and **validates CRC + record format
  before any write**. Commit appends to the bank journal, so
  each record is atomic against power loss; earlier committed
  records stay committed if a later one is rejected
  (per-record, not whole-set, atomicity).
- Restoring an absent preset is a reported skip (status 1):
  the journal has no tombstone, so a stored preset cannot be
  erased back to factory through restore.

## CONNECT / SYSTEM screens

Appended after SETLIST in the HOME cycle (established order
untouched). CONNECT: BLE radio UNVERIFIED, BLE-MIDI decoder
ready, footswitch A-D assignments, expression CC/target, USB
state, BLE RX/malformed stats. SYSTEM (scroll-only): build git
hash, preset, bank journal generation/appends, battery `--%`
(ch9 unverified), flash LOCKED (no chip write proven; backup
via editor), backup ready, BLE radio, USB state.
