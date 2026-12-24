# Automation — assignable LFO + envelope

Per-preset modulation (`dsp/flip_auto.c`, integer-only, no heap):
one LFO and one input-envelope follower, each assignable to a
continuous preset parameter. This is a FLIPSIDE extra, beyond
stock. Hardware is UNVERIFIED; nothing here has been flashed.

## Sources

### LFO

- Shapes: `SINE`, `TRI`, `SQUARE`, `SAW`, `RANDOM`
  (sample-and-hold, a new deterministic LCG value each cycle).
- Free rate: knob 0–100 maps exponentially to 0.05–12 Hz.
- Sync: `FREE`, `2BAR`, `1BAR`, `1/2`, `1/4`, `1/8`, `1/16`,
  using MIDI-clock BPM when locked, otherwise metronome BPM.
  Bar divisions assume 4/4. The phase is continuous across
  preset/scene changes and is not phase-locked to the
  drum/looper bar grid.
- Depth is bipolar: depth 100 moves the target by ±50% of its
  full parameter span around the stored/morph-live base value;
  depth 50 moves it by ±25% of span.
- Default: off, sine, rate 35, free, depth 50, target
  `delay_mix`.

### Envelope follower

- Follows the peak of the stereo input block.
- Attack knob maps to an approximately 1–200 ms one-pole time
  constant; release maps to approximately 30–2,000 ms.
- Sensitivity moves the effective threshold/full-scale point:
  quiet playing can drive the full depth at high sensitivity,
  while low sensitivity requires near-full-scale input.
- Depth is signed, −100..+100. At full envelope, depth +100 adds
  the target's full span, +50 adds half span, and negative depth
  subtracts (ducking: play harder, target goes down).
- Default: off, depth +50, target `drive`, attack 20,
  release 40, sens 60.

## Targets and application

Targets are continuous/morphable PIDs below the automation
configuration itself: input gain, gate, comp, drive,
bass/mid/treble, EQ low/mid/high, delay ms/feedback/mix,
reverb mix/decay, master, MOD rate/depth/mix and pitch mix.
Model selectors and other discrete parameters are refused;
an invalid stored/editor target sanitizes back to the source
default (`delay_mix` for LFO, `drive` for envelope).

Automation runs once per audio block, after morph and before
the FX chain (not in NAM dedicated mode). It offsets a copy of
the morph-live parameter set and pushes that copy into the DSP
only when a quantized target value changed, so slow modulation
does not recompute coefficients every block. Stored side A,
side B and scenes are never overwritten by modulation. If both
sources target the same parameter, their offsets sum before
clamping to the parameter range. Turning both sources off (or
zeroing their effective depth) restores the morph-live base
exactly once.

Because the automation configuration PIDs are discrete, morph
treats the configuration as part of the MASTER module: during
an A↔B morph it switches from side A's configuration to side
B's at the morph midpoint (subject to the per-block morph
mask/amount), while continuous target base values interpolate.
The LFO/envelope runtime state itself is not reset by that
switch.

## Control surfaces

- **AUTO screen** (21st screen, HOME cycle after KEYS, before
  SETTINGS): 12 rows — LFO on/shape/rate/sync/depth/target,
  envelope on/depth/target/attack/release/sens. L/R selects,
  encoder edits, target rows cycle only assignable parameters,
  PUSH toggles LFO, PARA toggles envelope. The status line
  shows live LFO/envelope percentages and app BPM.
- **Editor**: Automation section using ordinary
  `GET_PARAM`/`SET_PARAM` PIDs 31–42. Target selectors offer
  only assignable PIDs; envelope depth is exposed signed.
- **Footswitch actions**: `AUTO LFO` and `AUTO ENV` (appended
  action IDs) toggle the sources in the current preset.

## Persistence

Configuration is per preset, per morph side and per scene.
It is stored in the preset record's `AU` v1 extension at
offset 324: six sets (fx, fx_b, scenes A–D) × 12 bytes in PID
order, with envelope depth stored as signed value + 100.
The compact schema-v3 parameter area remains frozen at 26
PIDs; older firmware ignores the extension, and pre-automation
records load both sources off with the defaults above.
Corrupt values clamp/sanitize on load instead of rejecting the
preset.

## Honest scope / verification

- Control rate is one update per audio block, quantized to
  whole parameter units. Very slow/small-depth modulation can
  therefore move in visible steps on coarse parameters; there
  is no per-sample parameter smoothing beyond the DSP's own
  parameter-change smoothing.
- Sync divisions assume 4/4 and follow tempo, but LFO phase is
  free-running rather than locked to drums/looper phase.
- Envelope attack/release are one-pole time constants, not
  exact linear ramp times, and sensitivity is a peak-level
  mapping, not a calibrated dB threshold on hardware.
- Verified by `tests/flip_auto_test.c` (defaults/sanitize,
  target cycling, rate table, shapes, tempo sync, random S&H,
  envelope attack/release/sens/ducking, offsets, AU
  roundtrip/migration/corruption), app tests in `flip_test.c`
  (editor PIDs, heard LFO/envelope movement, stored base
  untouched, exact restore, preset persistence, footswitch
  actions), the AUTO scripted golden + 21-screen audit, and
  editor tests (AU record extension, sparse target selectors,
  mock GET/SET and footswitch actions). Chip-emulator realtime
  is covered by the AUTO run in `emulator/tools/tools-check.py`;
  real hardware remains UNVERIFIED and unflashed.
