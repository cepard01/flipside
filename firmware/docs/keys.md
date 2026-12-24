# KEYS — BLE/USB MIDI synth module + dedicated piano/synth mode

Pedro's keyboard has Bluetooth MIDI, so the Pocket AMP can act as a
pocket sound module: keyboard -> BLE-MIDI -> KEYS -> headphones/amp.
A sampled acoustic piano does not fit 1 MiB flash; KEYS is an
original fixed-point two-operator FM synth (`dsp/flip_keys.c`, no
samples, no libm/heap/division-heavy work in the ISR).

## Timbres

14 voicings, each a modulator ratio + decaying FM index over a sine
carrier, with optional 2nd/3rd-harmonic and detuned-carrier layers
and its own attack / decay-to-sustain / release envelope:

| Timbre | Character |
|---|---|
| EP TINE | the original KEYS voice (14x tine attack, ~3 s decay) |
| EP SOFT | mellower EP, detuned body, longer decay |
| DX BELL | 3.5x modulator bell, bright attack |
| ORGAN | sustained, drawbar-ish 2nd/3rd harmonics |
| PAD | slow attack (~270 ms), detuned, sustained |
| STRINGS | bowed attack, harmonic + detune layers, sustained |
| BASS | strong fundamental + 2nd, fast decay (split default) |
| PLUCK | fast-decaying plucked string |
| LEAD | sustained square-ish (3rd harmonic) lead |
| GRAND | acoustic-grand approximation: bright hammer FM + harmonics, long decay, velocity-bright |
| UPRIGHT | boxier upright approximation, stronger 2nd, faster decay |
| MARIMBA | hollow 4:1 partial, short woody decay |
| FLUTE | near-sine, breath attack, sustained |
| CHOIR | slow detuned vowel-ish pad |

16 voices, velocity-squared amplitude, voice stealing (quietest
first), sustain pedal CC64, all-notes-off CC120/123, pitch bend
+-2 st (integer exp approximation in the setter; per-sample cost
is one multiply). Held voices keep the timbre they started with;
timbre changes apply to new notes.

## Dedicated KEYS mode

Pedro's rule: piano/synth and guitar FX do not run together
(that would overload the AC791N and neither is needed while
the other plays). Dedicated mode gives KEYS the whole audio
path: guitar chain, NAM (dedicated/in-chain), morph,
automation, looper, tuner/metronome, drums and USB playback
do not run at all; master mute, volume-pot trim and USB
capture still apply. Voices render keyboard-panned (low
notes left, high notes right) instead of the mono mix used
when KEYS layers over the guitar (auto-enter off).

- **Auto-enter** (default on): a note-on arriving over
  BLE-MIDI or USB-MIDI is a keyboard announcing itself and
  enters the mode, jumping to the KEYS screen. A USB-host
  MIDI device enumerating does the same (host role itself
  stays gated on hardware facts, docs/usb-host.md). A bare
  BLE link does NOT trigger it — Chocolate Plus / phone are
  not keyboards.
- **Manual enter/exit**: KEYS screen DEDICATED row, CC30
  (>=64 on, <64 off), KEYS MODE footswitch action, editor
  `SET_KEYS` subop 14.
- **Manual exit while connected** suppresses auto re-entry
  until the controller disconnects (next notes stay in
  guitar mode); disconnect of the auto-entry source exits
  back to the screen the mode was entered from.
- **Auto-enter off**: KEYS screen AUTO ENTER row / editor
  subop 15, persisted in slot 94 (record v2; v1 loads with
  auto on). Notes then mix over the guitar chain as before.
- Boot is never dedicated. Entering stops drums and turns
  NAM off; exiting silences held voices (no stuck notes).

## Routing: SINGLE / SPLIT / LAYER

Global config (not per preset): timbre A, timbre B, mode, split
note (default middle C), balance (timbre B level %), module level %.

- **SINGLE**: every note plays timbre A.
- **SPLIT**: notes below the split note play timbre B at balance
  level (e.g. BASS under EP), notes at/above play timbre A.
- **LAYER**: every note stacks A (100%) + B (balance %); balance 0
  is A only.

## Arpeggiator

Tempo-synced to the app tempo (MIDI clock when locked, else
metronome BPM, fed every audio block). Modes UP / DOWN / UP-DN
(ping-pong, ends not repeated) / RAND (deterministic LCG) /
PLAYED (press order); divisions 1/4, 1/8, 1/8T, 1/16, 1/16T,
1/32; gate 5–100% of the step; 1–3 octaves (notes past 127 wrap
down an octave instead of vanishing). The held-note pool caps at
32 notes; the sustain pedal holds the pool, pedal-up empties it.
Arp notes go through the same split/layer routing. Switching the
arp on releases directly-sounding held notes into the pool (first
step immediate); switching it off sounds still-held notes
directly again.

Honest scope: the arp grid is free-running from the first held
note at the current BPM — it does **not** phase-lock to the
drum/looper bar grid, so starting mid-bar arpeggiates off the
drum downbeat until the notes are re-pressed.

## Control surfaces

- **KEYS screen** (20th screen, HOME cycle after PITCH): 13 rows
  (timbre A/B, mode, split, balance, level, arp on/mode/div/
  gate/octaves, dedicated, auto-enter), L/R selects, encoder
  edits, PUSH toggles arp (or the selected dedicated/auto
  row), PARA cycles timbre A. Status line: dedicated state +
  source, voices/held/BPM or the last arp note + step.
- **Editor**: `GET_KEYS` (0x5E) / `SET_KEYS` (0x5F), 22 B status
  payload (first 18 B legacy), `[subop, value u16]` sets
  (14 dedicated, 15 auto-enter; layout at
  `keys_status_payload` in flip_app.c); the web editor has a
  KEYS section with a faithful mock.
- **MIDI CC**: 27 = arp on/off, 28 = next timbre A, 30 =
  dedicated mode on/off (expression / morph CC win if moved
  onto those numbers).
- **Footswitch actions**: KEYS ARP, KEYS TIMBRE, KEYS MODE
  (appended IDs).
- **Persistence**: bank slot 94 (`FLKY` v2 record, CRC32;
  v1 loads with auto-enter on,
  debounced save, editor SET saves at once; not in the 84-record
  backup, like drum/looper config). Arp-on restores as saved; it
  only sounds while notes are held, so boot stays silent.

Notes enter through the existing BLE-MIDI packet decoder and
USB-MIDI dispatch with their transport source
(`flip_app_midi_note_from`), which is what auto-entry keys
on. Outside dedicated mode KEYS mixes after guitar bypass
(bypassing the chain never silences the keyboard), before
master mute and pot trim.

## Honest scope / verification

- The BLE **radio** stack is still UNVERIFIED (see
  connect-backup.md) — today notes arrive from the virtual peer /
  USB. Whether the AC791N must be BLE central or peripheral for
  Pedro's keyboard is a hardware test, not a guess.
- Verified: `tests/flip_keys_test.c` (every timbre audible +
  release, organ sustain vs pluck decay vs pad attack, spectral
  harmonic check, split/layer/balance/level routing, voice cap,
  bend ratio, exact arp sequences for UP/DOWN/UP-DN/PLAYED,
  deterministic RAND, division/tempo step lengths, gate, sustain
  pool, arp on/off transitions, config sanitize), app tests in
  `flip_test.c` (editor GET/SET + error keeps state, slot-94
  persistence across reboot, CC27/CC28, footswitch actions, arp
  audible through the app path), KEYS screen in the scripted
  golden tour + 20-screen audit, editor tests (codec + mock +
  timbre-name drift guard). Chip-path realtime with 16 layered
  voices is measured by the emulator tools-check keys run;
  hardware UNVERIFIED, not flashed.
