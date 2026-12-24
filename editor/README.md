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
  and sliders for every non-model PID (26 stable PIDs total, ranges
  and defaults from `firmware/dsp/flip_param.c`). Values shown are the
  device-echoed, clamped values.
- **Global EQ** (5 bands, ±12 dB), **setlist** (≤32, step ±) and
  **Chocolate Plus** assignment (A–D actions, expression CC/PID) —
  all save-at-once editor commands.
- **User cab IR**: load a WAV (PCM16/24/32 or float32, mono/stereo),
  downmix + resample to the device rate 44118 Hz, truncate to
  **128 taps (~2.9 ms)**, peak-normalise, upload via
  `IR_CHUNK`/`IR_COMMIT`, or clear the device IR.
- **Backup/restore**: full 84-record backup (80 presets + global EQ,
  setlist, footswitch, user IR) to one `.flipside-backup.json` file
  (base64 raw 768 B records + CRC32), and restore with the firmware's
  manifest → validate → per-record commit flow. Absent presets are
  recorded as absent and restore as a reported skip.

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
- Morph A↔B is parked in the firmware and absent here.

## Tests

```bash
node --test editor/tests/editor.test.mjs
```

16 tests, no browser or pedal needed: the pure `flip-core` script is
extracted from the HTML and checked against the firmware sources
(PID metadata, model and factory names — a drift guard), golden frame
bytes cross-checked against compiled `flip_proto.c`, pack7/CRC
vectors, preset-record and backup-file roundtrips, WAV→IR conversion,
and full mock loopback (params, EQ, setlist, footswitch, IR, record
write, 84-record backup → restore into a fresh device, corrupt-record
rejection, request serialisation and timeout).

## License

GPL-3.0-only, same as the firmware (see `../firmware/LICENSE`).
