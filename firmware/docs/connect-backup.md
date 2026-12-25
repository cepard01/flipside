# CONNECT / SYSTEM, BLE-MIDI, Chocolate Plus, backup/restore

Status as of 2026-12-24. Everything here runs in the host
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
  < 64. With no hold action assigned the tap fires on press
  (legacy); with a hold action (CONNECT HOLD A-D rows) the
  tap fires on a short release and the hold action fires
  after 600 ms held (main-loop poll; release after a hold
  fires nothing). They **shadow** the parameter CCs 21/22/23 (delay
  mix / reverb mix / mod mix stay editable via UI/editor).
- Expression pedal defaults to **CC11** (standard expression
  controller) driving the assigned parameter (default MASTER).
  The expression CC may not be 20-23 (it would be unreachable).
  Calibration (block L): CONNECT **EXP CAL** captures heel
  then toe from the live raw CC (PUSH steps; span < 8 steps
  rejected, old calibration kept), **EXP CURVE** picks
  LINEAR/SOFT/EXP; values outside the span clamp. Defaults
  0/127 linear = uncalibrated. Tap tempo (METRO PUSH or the
  TAP TEMPO footswitch action) and MIDI clock (0xF8, 24 PPQN,
  USB + BLE) both set delay + metronome BPM together; clock
  locks after one measured beat, stop/>2 s silence/tap
  unlocks. Preset/scene switches spill delay/reverb tails
  (3 s) and crossfade 512 samples (gapless, measured in
  `flip_test`).
- Assignable actions: none, preset -/+, scene A/B/C/D (apply
  that parameter snapshot at once, tails preserved, morph
  resets to A), morph ramp/hold/auto/capture-B
  (docs/morph.md), tuner
  (enter/leave screen), looper transport, bypass (dry input to
  output, runtime only), master mute (runtime only), setlist
  -/+, tap tempo. Preset/setlist steps keep the unsaved-edit
  dialog guard.
- Defaults: A preset -, B preset +, C tuner, D looper.
- Assignment persists in reserved bank slot **125** (`FLFS`
  magic/version/CRC32 record; preset schema untouched), is
  editable on the CONNECT screen (PUSH edit, encoder/L/R assign,
  PARA defaults, 2 s debounce save) and via editor
  `GET/SET_FOOTSWITCH` (0x55/0x56, SET saves at once; payload
  `[action A..D, expr_cc, expr_pid u16 LE, hold A..D, expr_min,
  expr_max, expr_curve, 0, morph_cc, morph_ramp_ms u16 LE,
  morph_auto_bars]` = 19 B; legacy 7/15 B SETs keep the
  appended fields). Slot 125 record is v3 now; v1/v2 records
  load with hold/calibration/morph defaulted.

## Editor backup/restore

`FLIP_CMD_BACKUP` (0x30) / `FLIP_CMD_RESTORE` (0x31), chunked
over the same editor transports (USB-MIDI and BLE-MIDI SysEx).
Records (v3, the default): kind 0-79 preset slots (P01-P80),
80 global EQ (bank 126), 81 setlist (127), 82 footswitch
(125), 83 user IR (123), 84 looper config/metadata (92),
85 drums (93), 86 KEYS (94), 87 NAM meta (120), 88-123 NAM
capture parts in order captures 0-5 x chunks 0-5 (bank bases
80, 86, 96, 102, 108, 114) — 124 records, 16-byte present
mask. Each record is the raw 768 B bank payload in six
128 B chunks. The backup request version byte (manifest
payload[1], info payload[2], chunk payload[3]) selects the
numbering: absent or `3` = v3, `2` = the previous 84-record
set (kinds 0-83, 11-byte mask), `1` = legacy v1 (0-39
presets, 40/41/42 globals, 43 records, 6-byte mask); any
other version byte is an ERROR. Kinds 0-83 mean the same in
v2 and v3. A restore manifest is declared in batches
because 124 entries exceed the 256 B proto payload: v3
begin sub-op 6 + append sub-op 7, v2 begin 4 + append 5
(same 6-byte entry format), v1 begin sub-op 0 keeps v1
numbering for the session, so an old backup lands in the
same bank slots. Full sub-op layout is documented at
`editor_backup` in `app/flip_app.c`.

- Backup manifest/info/chunk report `present`: 0 absent
  (preset never saved, IR never committed, NAM meta/part
  never stored), 1 valid, 2 stored but corrupt (raw bytes
  still readable). Global/config records (80-82, 84-86)
  absent from the bank back up as their current serialized
  state, so they are always present=1. A stored NAM
  chunk-0 tombstone is a real record (present=1).
- Restore declares the set with per-record CRC32 first,
  stages one record at a time, and **validates CRC +
  record format before any write** (magic/version/internal
  CRC/field ranges; NAM parts must name their own
  capture/chunk with a sane total/data_len, meta active
  must be 0-5 or 0xFF). Commit appends to the bank
  journal, so each record is atomic against power loss;
  earlier committed records stay committed if a later one
  is rejected (per-record, not whole-set, atomicity).
  Commit reloads the affected state (preset, EQ, setlist,
  footswitch, IR, looper/drums/KEYS config).
- NAM commit reload: the library is rescanned; a commit
  that does not touch the active capture leaves the
  sounding model alone. A commit touching the active
  capture (its parts, or meta naming a new active) reloads
  that capture like select — dedicated/in-chain switch off
  for staging and the sounding mode is restored after.
  While a capture set is incomplete/torn the load fails
  and the previous RAM model keeps sounding in the
  restored mode (never a torn model); the completing part
  takes over. A definitive clear (chunk-0 tombstone for
  the active capture, or meta active=0xFF replacing a
  previous active) switches NAM off and drops the resident
  model.
- Restoring an absent record (present=0) is a reported
  skip (status 1) for every kind: the journal has no
  tombstone for presets/config, and an absent NAM part or
  meta must not erase a stored capture or the active
  selection — clearing NAM goes through the stored
  tombstone/meta records, never through absence.
  Restoring a cleared (len-0) IR record does clear the
  live IR (that record is present, not absent).
- Not in any backup version: loop audio (editor
  `.flloop` file), BLE bonds (bank 124), boot/safe-mode
  record (95).

## Scenes, user IR, SET_PRESET

- **Scenes A-D** are parameter snapshots inside each preset
  record (schema v3 already carried them). Scene A is the base
  (`fx`); selecting an empty scene clones the live sound and
  marks the preset dirty, edits belong to the active scene,
  and switching preserves delay/reverb tails. The active scene
  is runtime only (preset load starts on A, morph resets to
  side A). Side B (`fx_b`) is the morph target: factory B per
  preset, capture B (SCENE long PUSH / footswitch / editor),
  swept by encoder, expression, CC24 or footswitch
  ramp/hold/auto (docs/morph.md). Panel: SCENE screen
  L/R/PUSH apply, PARA snapshots the live sound into the next
  scene, encoder morphs, long PARA toggles auto-morph. Footswitch actions SCENE_A..D apply
  directly (C/D are appended action IDs, slot-125 records from
  older builds keep their meaning).
- **User IR** uploads chunked (`IR_CHUNK` stages taps in RAM);
  `IR_COMMIT` validates (non-silent), appends one CRC32 record
  to spare bank slot **123** before changing the live chain,
  and reloads at boot, so power loss during commit leaves the
  old or the new IR. Commit total 0 persists a cleared
  tombstone. Response `[len u16, persisted u8]`; `persisted=0`
  only when the bank is closed and the IR loaded RAM-only.
- **SET_PRESET** (`0x21`) writes a whole 768 B preset record
  (scenes + side B included) to a user slot 0..79 in six 128 B
  chunks: begin `[0, slot, crc32 LE]`, chunk
  `[1, slot, idx, data]`, commit `[2, slot]`, abort `[3]`.
  Commit validates chunk mask, declared CRC32 and the preset
  schema before the journal append (power-cut atomic).
  Writing the resident slot reloads it, discarding unsaved
  edits; spare/reserved slots are rejected. Its staging buffer
  is shared with RESTORE; the two sessions exclude each other.

## CONNECT / SYSTEM screens

Appended after SETLIST in the HOME cycle (established order
untouched). CONNECT: BLE radio UNVERIFIED, BLE-MIDI decoder
ready, footswitch A-D assignments, expression CC/target, USB
state, BLE RX/malformed stats. SYSTEM (scroll-only): build git
hash, preset, bank journal generation/appends, battery `--%`
(stock scale), flash LOCKED (no chip write proven; backup
via editor), backup ready, BLE radio, USB state.

## Editor companion

`editor/flipside-editor.html` (repo root) is the single-file
web/desktop editor for this protocol: preset select + whole-record
write, all 26 PIDs, global EQ, setlist, footswitch assignment,
user-IR WAV upload (128 taps at 44118 Hz) and backup/restore to a
`.flipside-backup.json` file (editor client and firmware
both speak backup v3, 124 records incl. looper/drums/keys
config + NAM library, with v2/84 fallback — see
`docs/official-import.md`, which also documents the clean-room
official-stock preset import into the editor library). Transports: an
in-page mock loopback, WebMIDI SysEx, and WebUSB bulk on the
MIDI interface (honest failure when the OS MIDI driver owns it).
Protocol gaps (no block on/off, rename, scene-select or save-live
command) are shown read-only or done explicitly through a whole
preset record, never faked. See `editor/README.md`; tests:
`node --test editor/tests/editor.test.mjs`.
