# Pitch / harmonizer

Monophonic harmony voice, original fixed-point DSP
(`dsp/flip_pitch.c`, `include/flip_pitch.h`). Beyond stock: the
stock Pocket Amp has no harmonizer, so this does not change the
stock-coverage figure in the README. Hardware UNVERIFIED (never
flashed; host + chip-emulator evidence only).

## What it does

- Intervals: OCT DOWN (-12 st), OCT UP (+12, default), FIFTH UP
  (+7), FIFTH DOWN (-7), THIRD UP, THIRD DOWN, plus WHAMMY
  (continuous bend 0..+12 st, PID 43 / CC29 / expression /
  WHAMMY footswitch held) and RETUNE (constant -12..+12 st,
  PID 44). Whammy/retune replace the dry signal by MIX
  (100 = fully shifted) instead of harmonizing over it;
  bend/retune persist in the preset "PW" extension.
- Thirds are diatonic in the selected key (C..B) and scale
  (MAJOR / natural MINOR / CHROMATIC): the pedal tracks the
  played note with the tuner detector and picks the major or
  minor third that lands inside the scale. CHROMATIC (or no
  confident note yet) falls back to a major third (+4/-4).
- MIX 0..100 is a parallel wet level: the dry signal is never
  attenuated, so mix 50 = dry + harmony at half level.
- Mono, pre-chain: the harmony is summed into both channels
  right after the input gain/DC blocker, before the reorderable
  blocks, so it runs through gate/drive/amp/cab/delay/reverb
  like a second guitar. It is preset state, so scenes and morph
  side B carry their own harmony settings.

## DSP design

Time-domain dual-tap fractional-delay pitch shifter, written
from scratch for this project (no stock/Onyx/Pendel code):

- 2048-sample int16 ring (4 KiB BSS), always written, even when
  the block is off, so enabling it mid-note has history.
- Two read taps half a window apart; tap delay ramps at
  `1 - ratio` samples per sample; a smoothstep crossfade whose
  weights sum to 1 hides the window wrap.
- Window 1280 samples, base delay 64: mean wet latency 704
  samples, about 16 ms at 44,118 Hz. The dry path is not
  delayed, so playing feel is unaffected; only the harmony
  lags, like every harmonizer of this class.
- Fixed point, O(1) per sample, no division or libm in the
  audio path. Ratio and wet gain are one-pole smoothed per
  sample, so interval/mix changes glide instead of clicking.
- Off (or mix 0) fades the wet gain to exactly zero: renders
  with pitch off are bit-identical to pre-pitch firmware.

## Note detection for thirds

Octave/fifth modes need no detection. Diatonic thirds reuse the
tuner capture (2048-sample window, 1024-sample hop, analysis in
the main loop, never in the ISR): while a third is active the
capture runs even off the TUNER screen, and each confident
result is handed to the DSP. Consequences, honestly:

- A major/minor third switch can lag a note change by up to
  roughly 70 ms (capture + hop + analysis cadence).
- Dropouts hold the last interval instead of jumping.
- Chords are not separated: the detector follows the strongest
  fundamental, so the third can be wrong on polyphonic input.
  The whole waveform is shifted as one signal.

## Controls

- PITCH screen in the HOME cycle (after MORPH): L/R selects
  ON / INTERVAL / MIX / KEY / SCALE, encoder edits, PUSH
  toggles, PARA cycles the interval (and switches the block
  on). The status line shows the interval actually sounding
  and, for thirds, the detected note (`--` while none).
- Editor: "Pitch / harmonizer" section, PIDs 26..30
  (`pitch_on`, `pitch_mode`, `pitch_mix`, `pitch_key`,
  `pitch_scale`) over the usual GET/SET_PARAM.
- MIDI: CC26 on/off, CC25 mix. Expression can target
  `pitch_mix` like any PID.
- Footswitch actions PITCH (toggle) and PITCH MODE (next
  interval, switches on), assignable tap/hold like the rest.
- Morph: pitch follows the MOD block. Mix interpolates;
  on/mode/key/scale switch at the MOD midpoint; masking MOD
  holds the harmony at side A.
- NAM dedicated mode bypasses the whole FX chain, pitch
  included, same as morph/looper.

## Persistence

Preset schema stays v3, record size stays 768 B. The compact
v3 param sets are frozen at PIDs 0..25 so existing records do
not shift; pitch persists in a magic-tagged extension in the
record padding at offset 288 (`PH` v1: 6 param sets x
[on, mode, mix, key, scale], fx / fx_b / scenes A-D), the same
pattern as the morph `MB` extension:

- Pre-pitch records (no extension) load with defaults: off,
  OCT UP, mix 50, C major.
- Unknown extension version: defaults, preset still loads.
- Values are clamped through `flip_param_set` on load; corrupt
  bytes cannot reject the preset (record CRC still vouches).
- Older firmware ignores the extension and loads the preset
  without pitch. Backup/restore moves raw records, so the
  extension rides along.

## Known limits

- Crossfade is not pitch-synchronous (no PSOLA): a sustained
  pure tone can warble slightly as windows crossfade out of
  phase. Guitar harmonics mask most of it; the host test
  measures harmony power in short segments for exactly this
  reason instead of pretending phase coherence.
- Formants shift with the pitch (chipmunk up, dark down),
  inherent to time-domain shifting without formant correction.
- Wet latency ~16 ms; stacking pitch with high mix on fast
  passages will feel loose. Dry is unaffected.
- One harmony voice. No intelligent multi-voice, no detune
  doubler mode (yet).
