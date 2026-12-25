# FLIPSIDE Editor

Single-file web/desktop companion for the FLIPSIDE editor protocol:
[`flipside-editor.html`](flipside-editor.html). Open it in a browser —
from `file://`, any static host, or a desktop wrapper. No build step,
no dependencies, no network calls.

## What it does

Everything goes through the firmware editor protocol
(`firmware/include/flip_proto.h`, handler in `firmware/app/flip_app.c`):
SysEx `F0 'F' 'S'` + 7-bit-packed `flip_proto` frame + `F7`, CRC16 on
the frame, one request outstanding at a time (the protocol has no
sequence numbers).

- **Preset**: resident preset name/slot/scene/dirty state, select any
  of P01–P80 (discards unsaved edits, like the firmware does), and
  write a whole schema-v3 preset record to a slot (`SET_PRESET`)
  built from the live parameters.
- **Chain + parameters**: model selectors for DRIVE/AMP/MOD/CAB/DLY/REV
  and sliders for every non-model PID (62 stable PIDs total, ranges
  and defaults from `firmware/dsp/flip_param.c`). Values shown are the
  device-echoed, clamped values.
- **Morph A↔B** (`GET/SET_MORPH` 0x57/0x58): A–B slider (0–1000‰,
  midpoint tick where discrete fields flip to B), Capture B, ramp
  toggle, tempo-synced auto, press-and-hold ramp, and a live
  heard-‰/target/mode (MAN/RAMP/HOLD/AUTO) readout with CC, ramp ms,
  auto bars and BPM. The editor polls `GET_MORPH` only while the
  position is moving. Editing parameters edits side A; capture marks
  the preset dirty and saving on the pedal persists side B (an editor
  record write still clones A into B — the protocol cannot read B
  back; the per-block config is carried into the written record).
  Preset select resets morph to A unless scene A has a target,
  like the firmware. **Per-block morph** rows (mask checkbox +
  amount 0–200% per block; unchecked stays on A) and **scene
  morph target** rows (enable + percent per scene A–D; selecting
  such a scene ramps morph there) edit the preset's morph config
  live via `SET_MORPH` subops 5–8, with a Reset blocks button;
  `GET_MORPH` appends carry the config (28 B, older firmware's
  11 B reply defaults it).
- **Global EQ** (5 bands, ±12 dB), **setlist** (≤32, step ±) and
  **Chocolate Plus** assignment (A–D tap/hold actions including the
  MORPH RAMP/HOLD/AUTO/CAP B actions, expression CC driving a
  parameter or MORPH, morph CC/ramp-ms/auto-bars; the full 51 B
  `GET/SET_FOOTSWITCH` form, preserving device expression
  calibration) — all save-at-once editor commands.
- **NAM A2-Lite dedicated mode**: load a `.nam` capture (plain
  1,871-weight WaveNet leaf, or the usual A2 `SlimmableContainer`
  file — its Lite leaf is used), quantize to the compact FNM1
  binary in-page, upload via `NAM_CHUNK`/`NAM_COMMIT` (persisted
  on the pedal, A/B bank sets), switch dedicated mode on/off,
  load the synthetic test model, clear the model, and set
  input/output trims. Dedicated mode replaces chain+morph+looper
  on the pedal; the capture library is part of the v3 backup below.
  When the device status reports NAM **in-chain**, a banner over
  the signal chain says DRIVE/AMP are unavailable (the capture
  replaces them), the DRIVE/AMP blocks and pedals render
  greyed with an amber edge, and the NAM status line reads
  `IN-CHAIN ON - DRIVE/AMP unavailable`; DRIVE/AMP edits still
  land in the preset, unheard until in-chain switches off.
  See `../firmware/docs/nam-a2lite.md`.
- **Looper**: transport/stop/undo/redo, mode (HI 3 s / LONG 6 s /
  XL 12 s), quantize OFF/BEAT/BAR, speed/reverse/BPM/signature
  apply (saved on the pedal, bank slot 92), and loop audio
  download/upload as a `.flloop` file via `LOOP_CHUNK` — audio
  does not fit the pedal flash journal, so the file is its
  persistence. See `../firmware/docs/looper.md`.
- **User cab IR**: load a WAV (PCM16/24/32 or float32, mono/stereo),
  downmix + resample to the device rate 44118 Hz, truncate to
  **256 taps (~5.8 ms)**, peak-normalise, upload via
  `IR_CHUNK`/`IR_COMMIT`, or clear the device IR.
- **Preset/IR library**: a local collection persisted in browser
  localStorage and exported/imported as one
  `.flipside-library.json` file (whole 768 B preset records, IR
  taps, tags, favorites, search). Capture is exact for a saved,
  unedited slot and for the device IR (single-record `BACKUP`
  read); an unsaved live sound is rebuilt from live values and
  labelled as such (scenes B–D/side B not captured). Import also
  accepts a full backup file, extracting every present preset +
  the user IR and reporting absent/corrupt/cleared skips, or an
  official-stock Pocket AMP Tools preset backup
  (`pocket-amp-upgrader/presets@1|@2|@3`) / single-preset JSON,
  converted approximately to FLIPSIDE voicings (tagged
  stock/imported, warnings logged, stock global EQ never
  overwritten; clean-room, see
  `../firmware/docs/official-import.md`).
  Applying an entry writes a preset record to the chosen slot or
  replaces the device IR, through the normal protocol.
- **Backup/restore**: full v3 124-record backup (80 presets + global
  EQ, setlist, footswitch, user IR, looper/drums/keys config, NAM
  capture library) to one `.flipside-backup.json` file (base64 raw
  768 B records + CRC32), falling back to v2/84 on older devices and
  accepting v2 files; restore uses the firmware's manifest →
  validate → per-record commit flow. Absent presets/captures are
  recorded as absent and restore as a reported skip. Loop audio
  (`.flloop`) and BLE bonds (re-pair) are honestly excluded.

## Transports (honest status)

| Transport | Status |
|---|---|
| **Mock device** | In-page protocol loopback mirroring the firmware handler (clamping, chunk sessions, restore atomicity, absent-preset skip). For trying the UI and for tests. No sound, nothing persists. |
| **WebMIDI** | Real SysEx transport. Needs a Chromium-class browser and the SysEx permission grant (`requestMIDIAccess({sysex:true})`). Pick the FLIPSIDE Pocket AMP ports; stock firmware does not speak this protocol and will not answer PING. |
| **WebUSB** | Raw bulk to the FLIPSIDE USB-MIDI interface (VID `0x1209` / PID `0x4653`, **provisional** in the firmware, interface 3, EP1 pair, USB-MIDI event packets). Chromium-class only. If the OS MIDI driver already owns the interface, claiming fails and the editor says so — use WebMIDI then. |

The firmware itself has never been flashed to hardware (see
`firmware/docs/flash-safety.md`), so a real-pedal connection is
unverified until PING answers. This editor never flashes firmware
and never writes flash directly; every write goes through the
editor protocol's own CRC + journal validation. A backup file is
preset/settings data, not a flash image.

## Protocol gaps, shown not faked

Protocol v1 has no block on/off, chain-reorder, rename, scene-select
or save-live command:

- Block enable dots are **read-only** (from `GET_PRESET`); toggle
  blocks and reorder the chain on the pedal.
- Saving from the editor writes a **whole preset record**: scene A =
  live sound, scenes B–D = disabled clones. Existing scenes in the
  target slot are replaced; the editor asks before writing.
- Preset grid names are the **factory** names. The protocol only
  reports the resident preset's name, so a renamed saved preset
  shows its real name only while resident.
- Morph side B cannot be read back or edited parameter-by-parameter
  over the protocol: Capture B copies side A, and a whole-record
  write from the editor clones A into B. Factory presets' distinct
  derived B is only reachable by sweeping, not by inspecting it here.

## Tests

```bash
node --test editor/tests/editor.test.mjs
```

42 tests, no browser or pedal needed: the pure `flip-core` script is
extracted from the HTML and checked against the firmware sources
(PID metadata, model and factory names — a drift guard), golden frame
bytes cross-checked against compiled `flip_proto.c`, pack7/CRC
vectors, preset-record and backup-file roundtrips, WAV→IR conversion,
and full mock loopback (params, EQ, setlist, footswitch incl. morph
fields and expression-to-morph, morph set/capture/ramp/hold/auto with
simulated time, per-block morph + scene targets and the record
extension/migration, IR, record write incl. side B, 124-record v3
backup (incl. NAM parts) → restore into a fresh device, v2
fallback/parse, stock preset import (@3/@1/single), corrupt-record
rejection, request
serialisation and timeout, NAM subset parse/quantize/upload),
SysEx reassembly capped at the largest legal frame (304 B,
oversize dropped and resynced), the WebMIDI/WebUSB transports
driven through fake ports/device (split/junk messages, bulk
pump/send, read/write error logging, close), and a headless DOM
smoke test (zero-dependency element stub built from the ids in
the HTML: both scripts boot, duplicate/missing ids fail, mock
connect renders, disconnect resets; layout and real-browser
APIs are not exercised).

## License

GPL-3.0-only, same as the firmware (see `../firmware/LICENSE`).
