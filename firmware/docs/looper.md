# Looper expansion (block 2, 2026-12-24)

Local block on top of the NAM commit (`dfc77b4`). No push, no
flash. Same source on PC and chip (`dsp/flip_tools.c`), English,
GPL-3.0-only, original code.

## What changed

The looper was mono mu-law, 3 s, overdub/reverse/varispeed, in a
132,354 B POOL arena that NAM dedicated mode claims. It now has:

- **Length/quality modes** in the same arena. The live signal is
  low-passed (binomial FIR `[1 6 15 20 15 6 1]/64`, cascaded for
  XL) and decimated before mu-law storage; playback linearly
  interpolates back up.

  | Mode | Decimation | Max loop | Audio bandwidth | Undo up to |
  |------|-----------:|---------:|----------------:|-----------:|
  | HI   | 1 | 3.0 s  | full 44,118 Hz stored rate | 1.5 s |
  | LONG | 2 | 6.0 s  | ~11 kHz | 3.0 s |
  | XL   | 4 | 12.0 s | ~5.5 kHz (lo-fi) | 6.0 s |

  Measured on host (`tests/flip_looper_test.c`): LONG keeps a
  440 Hz tone at peak 9,852 and cuts 15 kHz to 132; XL cuts
  8 kHz to 32. The mode can only change with no loop recorded —
  a stored loop is never reinterpreted at another rate.

- **Quantize OFF/BEAT/BAR** to the metronome grid (BPM + time
  signature; tap tempo and MIDI clock mirror into it every
  block). Transport arms record/play to start on the next
  beat/bar, arms close to land on the next grid point, and arms
  overdub on/off to land on the next loop wrap. Pressing again
  while armed forces the action now; a forced close snaps the
  length to the nearest beat/bar (trim or silence-pad). The
  grid phase advances in `flip_looper_audio` while quantize is
  on (even stopped) and the metronome click follows the same
  grid, so click and loop cannot drift apart. The app runs the
  looper before the metronome tools in a block, so the click is
  never recorded into the loop. Enabling quantize starts a
  fresh grid; changing BPM re-grids the phase. A quantize unit
  longer than the mode cap (e.g. one slow bar in HI) closes at
  the cap instead of a whole bar — the status bars readout
  shows the honest length.

- **Undo/redo of the last overdub layer**, ping-ponging the
  arena halves: entering overdub snapshots the loop into the
  other half (main-loop copy while playing; the ISR only reads
  the active half), undo/redo flip which half plays. Only the
  last layer is undoable; a new overdub replaces the snapshot
  and clears redo (arming a quantized overdub already replaces
  it, since the copy cannot wait for the wrap; undo becomes
  available when overdub actually starts). A loop longer than one half (table above)
  uses the whole arena and has **no undo** — the screen shows
  `NO UNDO` / `TOO LONG FOR UNDO` and the status reports
  `undo_possible=false` instead of pretending. Overdub decay
  (old layer ×7/8) now applies once per stored sample per pass
  even at varispeed < 100% or in decimated modes (previously it
  compounded while the playhead dwelled on an index); indices
  skipped at high varispeed keep the old layer.

- **Persistence: metadata yes, audio via editor file.** Config
  (mode/quant/speed/reverse/tempo) plus last-loop metadata
  (stored samples, bars, audio CRC32) persist in spare bank
  slot 92 (`FLLP` record, debounced saves, editor SET saves at
  once; backup v3 kind 84, docs/connect-backup.md) and restore
  at boot. Loop **audio is not written to
  flash**: a full loop is up to 132,354 B, the journal's spare
  slots 93..122 hold 736 usable bytes each (~21 KiB total), and
  one audio save would append ~180 journal records and force
  garbage-collection copies of the whole live set — space and
  NOR wear both say no. Carving a raw audio region out of the
  app area was also rejected: it would cap firmware growth and
  loader preservation of that region is UNVERIFIED
  (`flash-safety.md`). Instead the editor downloads/uploads the
  stored mu-law bytes as a `.flloop` file (header metadata +
  CRC32) over `LOOP_CHUNK`; upload validates length + CRC
  before the loop becomes playable, and a failed commit leaves
  no loop rather than a half-loaded one.

- **UI / editor / footswitch.** LOOPER screen: ring + state
  (including `ARM`/`REC Q`/`PLAY Q`/`OD Q` while quantize-armed),
  length/max, BPM/bars/undo line, and MODE/QUANT/SPEED/REV
  chips — LEFT/RIGHT selects a chip, encoder edits it, PUSH is
  transport, PARA is undo/redo toggle, LEFT+RIGHT stops /
  cancels an arm / clears. (This replaces the old L/R-speed and
  PARA-reverse bindings; reverse is the REV chip now.) Editor:
  looper panel with transport/stop/undo/redo, config apply, and
  `.flloop` download/upload with progress
  (`GET_LOOP 0x59` / `SET_LOOP 0x5A` / `LOOP_CHUNK 0x5B`,
  payload layouts at `looper_status_payload` in `flip_app.c`).
  Footswitch actions appended (persisted IDs never renumber):
  `LOOP UNDO`, `LOOP REDO`, `LOOP STOP` — assignable tap or
  hold, e.g. hold D (transport) for undo.

## NAM arena respect

The arena is unchanged: 132,354 B, still the only block big
enough for the NAM activation history + upload staging.
Claiming it stops and clears any loop including the undo
snapshot; transport/audio/export are no-ops or refused while
claimed; release hands it back empty. The quantize grid pauses
while dedicated mode skips `flip_looper_audio` (it still
advances through the metronome click path on the METRO screen).
Entering NAM still loses the loop — download it first if it
matters.

## Honest limits

- Mono, mu-law noise floor, linear-interpolation playback:
  LONG/XL are bandwidth trades, not hi-fi. XL is a sketchpad.
- One undo layer, and only up to half-arena loops (table).
- Quantize aligns to the pedal's own grid/tempo; it does not
  detect tempo from playing, and varispeed/reverse change the
  effective loop tempo after recording.
- Loop audio does not survive power loss on the pedal itself;
  only config/metadata do. `.flloop` is the audio persistence.
- Download is refused during REC/OVERDUB/armed so it never
  tears against the ISR; stop or play first. Upload stops and
  clears the current loop at begin.
- Hardware UNVERIFIED (nothing flashed): chip-path evidence is
  the Pocket AMP emulator (`emulator/tools/looper-check.py`),
  host tests, and the cross build's linker ASSERTs.

## Tests

- `firmware/tests/flip_looper_test.c` (standalone, wired into
  `make test` + `make test-sanitize`): mode caps, bandwidth,
  undo/redo, long-loop no-undo, decay-once, quantize armed
  start/close/play/overdub/exit exact sample counts, snap
  trim/pad, click-grid alignment, import/export CRC, arena
  claim/release, reverse/varispeed.
- `firmware/tests/flip_test.c`: UI chips, editor protocol,
  one-bar quantized LONG loop through the app, footswitch
  undo/redo, chunk roundtrip, slot-92 persistence across
  re-init.
- `editor/tests/editor.test.mjs`: status/file codecs, mock
  transport/undo/transfer, footswitch action names.
- `emulator/tools/looper-check.py`: chip-path real-time pace
  while recording/playing/overdubbing a loop, WAV tail audible
  after DI silence, LOOPER screen snapshot changes.

The quantize grid is also the drum machine's grid: with quantize
on, starting the drums arms them to the next bar so loop and
backing begin on the same sample, and the drums are never
recorded into the loop (they mix after the looper in the block).
See docs/drums.md.
