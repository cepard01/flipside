# DSP quality — block I (2026-12-24, local, not flashed)

Amp/cab quality deepening + MOD/DLY/REV expansion to
stock-like counts. All implementations are original; only
the model *counts* (MOD 7, DLY 9, REV 7) match the stock
class of device. Reproduce every number below with
`python3 tools/dsp_quality_study.py` (stdlib only).

## Drive/amp anti-aliasing: 2x oversampled saturation

The shared DRIVE+AMP saturation stage now runs at 88.2 kHz:
the gained signal is interpolated at the midpoint between
samples (3-point Lagrange, weights -1/8, 3/4, 3/8), shaped,
and decimated with the [1 2 1]/4 kernel (null at fs, so
fold-down images near fs are strongly attenuated). Output
latency grows by one sample (23 us).

Measured alias/legit-harmonic power (sine into the shape,
post-drive one-pole included; lower is better):

| f0 | gain | 1x (old) | 2x (new) | improvement |
|---:|---:|---:|---:|---:|
| 3 kHz | 5 | -35.0 dB | -44.5 dB | 9.6 dB |
| 3 kHz | 20 | -15.6 dB | -30.0 dB | 14.4 dB |
| 3 kHz | 60 | -15.7 dB | -21.7 dB | 6.0 dB |
| 5 kHz | 5 | -19.5 dB | -28.2 dB | 8.7 dB |
| 5 kHz | 20 | -10.0 dB | -17.6 dB | 7.6 dB |
| 5 kHz | 60 | -10.8 dB | -17.6 dB | 6.9 dB |
| 6 kHz | 5 | -16.7 dB | -28.6 dB | 11.9 dB |
| 6 kHz | 20 | -8.3 dB | -14.3 dB | 5.9 dB |
| 6 kHz | 60 | -9.2 dB | -15.2 dB | 6.0 dB |

(The simulation uses the exact legacy shape curve, whose
`mul_wide` clamps make it saturate harder than the ideal
rational tanh — see the comment in `soft_shape`. That
voicing is preserved bit-close; only the sample rate of
the saturation changed.)

Through the real chain (DIST + RECTO, drive 90, 5 kHz sine,
DRIVE+AMP only) the host test measures **-27.9 dB** and
gates at -18 dB.

Cost: one extra `soft_shape` per channel per sample. That
is paid for by rewriting `soft_shape` itself: the old form
divided in 64 bits, a `__divdi3` libcall per sample per
channel on pi32v2 (32-bit division is a single instruction
there). The new two-step unsigned 32-bit division recovers
full Q21 precision (input truncation costs <1 Q15 LSB).
Net effect on the chip path is measured by
`emulator/tools/realtime-check.py`, not estimated here.

4x oversampling was not taken: it would need two more
shapes per channel plus a longer decimation filter for
roughly another 6-10 dB, against a 64-frame ISR budget
that also has to fit the cab FIR and tails. 2x is the
honest sweet spot for this SoC.

## Cab IR length study

Built-in cab FIR: **48 -> 64 taps** (Hamming-windowed sinc,
symmetric, 32 MAC/channel). User IR stays **<=128 taps**.

| fc | N | MAC/ch | latency | passband ripple | stopband max |
|---:|---:|---:|---:|---:|---:|
| 4.0 kHz | 48 | 24 | 0.53 ms | 0.28 dB | -54.9 dB |
| 4.0 kHz | **64** | **32** | **0.71 ms** | **0.04 dB** | **-57.5 dB** |
| 4.0 kHz | 96 | 48 | 1.08 ms | 0.02 dB | -57.6 dB |
| 5.6 kHz | 48 | 24 | 0.53 ms | 0.04 dB | -61.5 dB |
| 5.6 kHz | **64** | **32** | **0.71 ms** | **0.03 dB** | **-60.3 dB** |
| 5.6 kHz | 96 | 48 | 1.08 ms | 0.03 dB | -61.6 dB |
| 7.0 kHz | 48 | 24 | 0.53 ms | 0.03 dB | -55.0 dB |
| 7.0 kHz | **64** | **32** | **0.71 ms** | **0.03 dB** | **-60.3 dB** |
| 7.0 kHz | 96 | 48 | 1.08 ms | 0.02 dB | -61.4 dB |

64 taps fixes the one real defect of 48 (0.28 dB ripple on
the darkest cabs) for +8 MAC/channel and +0.18 ms. 96 taps
gains <0.1 dB ripple and ~1 dB stopband for double the
48-tap MACs and +0.55 ms — not worth it on this budget.

User IR at 256 taps was rejected for now: direct
convolution would go 128 -> 256 MAC/channel in the worst
case (every sample, both channels), the history ring would
grow ~1 KiB, and the window only reaches 5.8 ms — still
far from a full cab capture. If a future block wants
longer IRs, the honest route is partitioned convolution
or a dedicated mode, not a bigger direct FIR in the ISR.

## MOD / DLY / REV expansion (IDs append, schema unchanged)

- **MOD 4 -> 7**: VIBRATO (full-wet modulated delay),
  ROTARY (short modulated delay + feedback + quadrature
  amplitude LFO), AUTO-WAH (envelope-followed state-variable
  band-pass; DEPTH = sweep, RATE = release, MIX = blend).
- **DLY 4 -> 9**: DUCKING (repeats duck under the dry
  envelope, bloom in gaps), DOTTED (3/4 + full taps),
  DUAL (1/2 + full taps, opposite weighting per channel),
  REVERSE (previous segment backwards, edge-faded; segment
  capped at half the delay line), MODULATED (chorused
  repeats, +-4 ms sweep, interpolated reads).
- **REV 4 -> 7**: SWELL (slow-attack wet), SHIMMER (octave
  sheen from a rectified, low-passed, DC-tracked tail —
  **not** a true pitch shift; that needs a second delay
  line the budget does not have), CLOUD (longest feedback,
  darkest damping, extra wet low-pass).

Legacy IDs 0..3 in each family never renumber; preset
schema stays v3 (same u8 fields, wider range, old firmware
clamps). PID ranges widen to match. A few factory presets
now use the new models where the name fits (SLOW SWELL,
CLOUD CHORUS, DREAM POP, FUNK CHOP, GOLDEN HOUR,
MIDNIGHT CLEAN, LEAD SINGER, ARENA ROCK, ECHO CANYON,
TAPE GHOST, GLASS ECHO); the 80-preset audit re-gates
levels/clipping.

Host gates: every MOD/DLY/REV model audible, distinct
within its family, never hard-clipping, tails decaying to
near-silence after 3.5 s (no limit cycle, no runaway
feedback at delay_fb 45 / decay 60).
