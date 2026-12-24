# NAM A2-Lite dedicated mode

FLIPSIDE can run a Neural Amp Modeler **A2-Lite** capture as a
dedicated mode: the model replaces the whole signal chain.
Original fixed-point implementation (`dsp/flip_nam.c`), written
from the public A2-Lite topology and `.nam` file-format facts
only — no NAM code or weights are copied, and no model ships
with the firmware (a deterministic synthetic test model is
built in so the mode can be exercised without a capture).

## Topology

23 dilated-conv layers, 3 channels (= bottleneck), mono in/out,
LeakyReLU ~0.01, no gating/FiLM. Kernels `6x7, 6x7, 15, 15,
6x7`; dilations `1,3,7,17,41,101,239` per 7-stack, degridding
pair `d=1,13`. Per layer: dilated conv + bias + mixin from the
raw input, activation feeds both the head sum and a residual
1x1. Head: causal conv 3->1, k=16, bias, times head_scale.
Receptive field 6,347 samples. Weights: **1,871**. Compute:
**1,731 MAC/sample** = 76.4 MMAC/s at the device rate
44,118 Hz.

## What "dedicated" trades away

NAM does not fit *alongside* the chain, so enabling it is
explicit and total:

- The FX chain (GATE..REV), A↔B morph and the looper are
  bypassed/disabled while NAM is on. Tuner capture, metronome
  click, KEYS synth, USB audio, footswitch bypass/mute and the
  volume pot still apply.
- The activation history (6,354 samples x 3 ch int16 =
  37.2 KiB) **overlays the looper buffer**: POOL headroom
  alone is ~15.8 KiB, so there is nowhere else for it to live.
  Entering NAM clears any loop; the looper returns (empty)
  when NAM is switched off. Resident weights (3,742 B int16)
  live in POOL, so a loaded model survives looper use.
- Uploading a model claims the same arena for staging, so an
  upload interrupts NAM/looper (dedicated switches off) but
  never races the audio ISR; a failed commit keeps the old
  model resident.
- Boot always starts with dedicated **off**; a persisted model
  reloads ready to switch on from the NAM screen (HOME cycle,
  after SYSTEM) or the editor.

## Accepted .nam subset

The editor and `tools/nam_convert.py` parse the JSON envelope
(`version`/`architecture`/`config`/`weights`/`sample_rate`/
`metadata`) and accept exactly:

- a plain `WaveNet` leaf with **1,871 weights** whose config,
  when present, matches the A2-Lite shape (3 channels, kernels
  and dilations above, LeakyReLU, no gating/FiLM/grouped conv,
  head kernel 16), or
- a `SlimmableContainer` (the usual A2 file) containing such a
  leaf — the Lite leaf is used, the Full leaf is ignored.

Everything else is rejected with the reason: A2-Full and
standard NAM (wrong weight count/channels), LSTM, Sequential,
gated/FiLM variants, non-finite weights. Recognized config
mismatches are hard rejects so a different topology can never
be silently misread as A2-Lite; unknown keys are ignored.

Honest incompatibilities:

- **Sample rate.** Models are trained at 48 kHz; the device
  runs 44,118 Hz with no resampler (the CPU budget has no room
  for one), so modeled time constants shift ~8% (the capture
  plays slightly slower/darker). Non-48 kHz files are rejected
  unless explicitly allowed in the converter.
- **Quantization.** Weights are stored per-group normalized
  int16 (below); activations are Q11 clamped to ±8.0. Against
  a float reference on a generated model the fixed-point path
  measures correlation 0.9997, RMS ratio 0.986, max error
  0.006 FS (`tests/flip_nam_test.c`). That is a generated
  model, not a real capture — no sound-quality claim for real
  .nam files is made until one is measured on hardware.
- **Calibration metadata.** `loudness` maps to the default
  output trim (`gain_dB = -18 - loudness`, clamped); input/
  output level calibration (`input_level_dbu` etc.) is not
  applied — input/output trims are manual (NAM screen encoder
  = input, L/R = output; editor fields too).
- NAM is **not in the 84-record backup**; it has its own
  upload path and persists separately (below).

## Compact binary (FNM1) and upload protocol

The editor (or `tools/nam_convert.py model.nam -o model.fnm`)
quantizes to a 3,878 B binary: 136 B header (magic `FNM1`,
version, synthetic flag, sample rate, weight count, input/
output trim %, 24-char name, 72 group exponents, CRC32) +
1,871 int16 weights in .nam stream order. Quantization:
activations Q11; each weight group (rechannel, per-layer
conv/mixin/1x1, head, head_scale) is normalized by its
exponent `e`, `value = q/2048 * 2^e`, `|q| <= 4095` (2047
for the two k=15 conv groups — that bound is what keeps every
int32 accumulator provably in range, and load-time validation
enforces it, so crafted binaries cannot overflow the ISR).
Biases are plain Q11. Large weights normalize by exponent
instead of clipping; the converter/editor report any clipped
values (biases beyond ±16, or exponents beyond ±8).

Editor protocol (flip_proto.h): `NAM_CHUNK` 0x42 stages binary
bytes, `NAM_COMMIT` 0x43 `[total u16, crc32 u32]` validates,
persists, then loads RAM (dedicated stays off); `GET_NAM`
0x44 / `SET_NAM` 0x45 reply with the 40 B status payload
(dedicated/loaded/synthetic/persisted, trims, sample rate,
name, samples). SET subops: 0 off, 1 on, 2 synthetic+on,
3 clear, 4 input %, 5 output %.

Persistence: the binary spans six 768 B journal records, kept
in two A/B sets (bank slots 80..85 and 86..91) with
generation ordering — a save writes the inactive set's chunks
1..5 first and chunk 0 last, so power loss leaves the old set
readable or the new set complete, never a torn mix. Clear
writes a tombstone generation. With the bank closed the model
loads RAM-only and the status says `persisted=0`.

## Synthetic / generated test model

PUSH on the NAM screen with no model loaded (or editor
"Synthetic test", or `SET_NAM` subop 2) loads a deterministic
structured test model (identity-ish dilated layers + decaying
head; same recipe in firmware, `tools/nam_convert.py
--synthetic test.nam`, so the generated .nam can be uploaded
through the real loader and compared). It sounds like a mild
nonlinear amp, does not clip on a hot sine, and its tail
decays to silence — all asserted in `tests/flip_nam_test.c`.

## Measured

- Host fixed-point vs float reference (generated model):
  corr **0.9997**, RMS ratio **0.986**, max err **0.0062 FS**
  after warmup. (Rounding shifts matter: floor shifts biased
  every layer negative and cost ~10% RMS.)
- Cross pi32v2: `flipside.bin` **231,688 B** (load gate
  397,312 B); `.pool` 361,024 / 376,832 B (~15.8 KiB headroom),
  `.bss` 28,528 / 73,728 B. NAM object: 4,710 B text.
- Chip emulator (`emulator/tools/nam-check.py`, synthetic
  dedicated tail with DI 440 Hz, 12 s run): **7,829 halves,
  107 LCD frames, tail peak 1,783 / RMS 1,241**, NAM off/on
  snapshots differ. Deficit vs steady state is 439 halves:
  ~220 boot offset + ~220 one-time at the first synthetic
  load. The deficit is identical at 12/18/24 s and across
  on-off-on, so steady-state NAM (1,731 MAC/sample) keeps
  real-time pace in the emulator cycle model; the one-time
  first-load cost (~320 ms of halves) is a known wart —
  likely first-touch XIP cost of the load path in the model,
  unproven either way on silicon.
- Real hardware: **never flashed** (backup rule), real-capture
  quality and true realtime on silicon unproven. The emulator
  cycle model is the only realtime evidence.
