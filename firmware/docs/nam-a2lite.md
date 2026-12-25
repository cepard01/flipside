# NAM A2-Lite capture library (6 stored, 1 active)

FLIPSIDE can run a Neural Amp Modeler **A2-Lite** capture as a
dedicated mode (the model replaces the whole signal chain) or
in-chain lite (NAM replaces DRIVE+AMP+split, tails run). Up to
**6 captures are stored** in the flash journal with **1 active**
in RAM; switching loads the chosen capture from flash. Why not
15, and why not native 48 kHz, is proven below.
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
- NAM is in the **backup v3** set (meta kind 87 + capture
  parts 88-123, docs/connect-backup.md); v1/v2 backups do
  not carry it. It also has its own upload path (below).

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
bytes, `NAM_COMMIT` 0x43 `[total u16, crc32 u32, index u8?]`
validates, persists to that library slot (omitted index =
active, else slot 0), then loads RAM (dedicated stays off);
`GET_NAM` 0x44 / `SET_NAM` 0x45 reply with the 44 B status
payload (dedicated/inchain/loaded/synthetic/persisted, trims,
sample rate, name, samples, library count/active/mask). SET
subops: 0 off, 1 dedicated on, 2 synthetic+dedicated, 3 clear
active capture, 4 input %, 5 output %, 6 in-chain on,
7 synthetic+in-chain, 8 select capture, 9 clear capture,
10 next capture. `GET_NAM_LIB` 0x46 `[index]` replies with the
36 B entry payload (present/active/synthetic, trims, rate,
name) so the editor lists the library without loading each
capture. On the pedal, PARA on the NAM screen steps to the
next stored capture when more than one is saved.

In-chain UI is explicit about the trade: while in-chain lite
sounds, the capture itself appears in the chain — the first
DRIVE/AMP position in preset order renders as an active NAM
block (capture name underneath, teal edge/LED) on HOME, CHAIN
and PEDALBOARD, and the remaining DRIVE/AMP position renders
grey/faint with an amber edge (never red; NAM pill instead of
ON/OFF in CHAIN, MODEL list dimmed likewise). The status bar
shows NAM, and a bottom popup pill —
`NAM IN-CHAIN - DRIVE/AMP unavailable` — stays up while the
encoder/PARA cursor sits on the ghost block (it replaces the
timed hint pill; the NAM block itself needs no warning).
Preset state is untouched: DRIVE/AMP edits still land and are
heard again when in-chain switches off. The editor mirrors
this with a banner over the signal chain, a NAM block/pedal in
the DRIVE position, the AMP block/pedal greyed, and an
`IN-CHAIN ON` status line whenever the `GET_NAM` status
reports `inchain`.

Persistence: each capture spans six 768 B journal records
(bases 80, 86, 96, 102, 108, 114; active-capture meta in slot
120; 121..122 stay spare), generation-ordered with chunk 0
committed last. The old single-model A/B sets (80..91) become
captures 0 and 1 in place: newest generation is active, and a
newest tombstone (user cleared the model) keeps both hidden
and is pinned by tombstoning both sets before the first
library meta write, so a cleared capture never resurrects.
Trade-off vs A/B: replacing a capture is in-place, so power
loss mid-replace loses **that** capture (generation/CRC
mismatch on load, never silently played; boot falls back to
another stored capture); the other five and the RAM-resident
model are untouched. With the bank closed the model loads
RAM-only and the status says `persisted=0`. Switching is a
main-loop operation (6 flash reads + CRC + transpose, duration
unmeasured on hardware): a preset-change gap with the history
re-zeroed (~6,347-sample receptive-field warmup), not a
seamless morph. A failed switch keeps the previous RAM model
and restores the sounding mode (history re-zeroed).

## Why not 15 captures at native 48 kHz (feasibility proof)

Storage. One capture is 3,878 B = 6 journal records (736 B
payload each). 15 captures need 90 records single-copy, 180
with A/B atomicity. The 128-slot journal already owns 80
preset slots and 9 global slots (92..95, 123..127), leaving
39 — enough for 6 captures (36 records) + meta + 2 spare, no
more without deleting presets. The journal geometry agrees:
one half holds 160 records; the library brings live records
to 126 (34 appends between GCs), while 15 captures would need
180 live records, more than a half can hold at all. Packing
weights to 12 bits would shrink a capture to ~5 records
(7 captures) and a packed cross-slot stream to 7 as well;
neither reaches 15, and both were rejected for format/
atomicity risk against +1 capture. This also spends the spare
slots the 85 ms IR gap entry wanted for A/B persistence
(22 of 27): that feature now needs a different storage plan.

RAM. Only the active capture is resident: weights 3,742 B +
72 B exponents in POOL, history 37.2 KiB overlaying the
looper arena. 15 resident captures would need 15 x 3,814 B =
57,210 B of weights alone against ~16-19 KiB POOL headroom;
15 histories (558 KiB) exceed total SRAM. Stored-in-flash +
load-on-switch is the only shape that fits, hence 6 stored /
1 active.

CPU / sample rate. NAM is 1,731 MAC/sample: 76.4 MMAC/s at
the device rate 44,118 Hz, 83.1 MMAC/s at 48 kHz (+8.8%).
The standing estimate is NAM alone at ~85-104% of the cycle
budget at 44,118 Hz, and 113-136% with full stereo MOD +
256-tap IR + delay + reverb tails (hence in-chain *lite*).
Scaled to native 48 kHz that is ~92-113% for NAM alone and
~123-148% with full tails — over budget before any resampler.
The USB alt2 48 kHz/24-bit setting does not change this: its
cubic resampler lives in the USB poll path and converts
between the 44,118 Hz device clock and 48 kHz USB packets;
the DSP (and the capture's time constants, shifted ~8%) stay
at 44,118 Hz. Running the model itself at 48 kHz would need
the whole device clock at 48 kHz or an in-chain resampler
pair, both adding CPU the budget does not have. Native
48 kHz in-chain NAM is therefore **not feasible** on this
budget estimate; hardware cycle measurement could revise the
estimate but cannot change the storage/RAM counts.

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
