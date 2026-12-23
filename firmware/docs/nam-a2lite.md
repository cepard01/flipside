# NAM A2-Lite feasibility benchmark

Question (Pedro): how does a NAM fit in the Pocket AMP? Space was
never the problem; CPU and activation RAM are. This block measures
the exact public A2-Lite topology in fixed point, with synthetic
weights (`tools/nam_a2lite_bench.c`, original code, not in the
firmware build, no .nam loader, no quality claim).

## Topology (verified against public A2 sources)

23 layers, 3 channels (= bottleneck), mono in/out, LeakyReLU 0.01,
no gating/FiLM. Kernels `6x7, 6x7, 15, 15, 6x7`; dilations
`1,3,7,17,41,101,239` per 7-stack, degridding pair `d=1,13`.
Per layer: dilated conv + bias + mixin from raw input, activation
feeds both the skip/head sum and a residual 1x1. Head: causal
conv 3->1, k=16, bias, times head_scale. Receptive field 6,347
samples inclusive (~144 ms at 44,118 Hz; native rate is 48 kHz,
so running at our rate shifts the modeled time constants ~8% —
a resampler or rate-aware training is part of any real port).

Weights reconcile exactly: 3 + 21x72 + 2x153 + 49 + 1 = **1,871**
(3.7 KiB as int16). MACs: **1,731/sample** = 76.4 MMAC/s at
44,118 Hz.

## Measured

- Host (this VM, -O2, exact-size int16 rings): 5 s of audio in
  ~1.3 s wall = ~3.8x realtime. The per-tap modulo for exact-size
  rings is a large share; power-of-two rings remove it but grow
  activation RAM 37.2 -> 54.9 KiB.
- Activation history: 6,354 samples x 3 ch x int16 = **37.2 KiB**.
  POOL headroom today is ~19 KiB (looper holds 132 KiB), so NAM
  in firmware trades against looper length or delay line.
- pi32v2 cross object: 2,724 B (-O2). At 360 MHz the NAM alone
  gets **4.71 cycles/MAC** before the existing chain, UI, USB/BLE
  and memory stalls. Published reference: A2-Lite ~50% of a
  600 MHz Cortex-M7 (vendor claim); an ESP32-S3 port exists using
  both cores + vector int16. AC791N is single-core pi32v2 with no
  known SIMD MAC path in our HAL.

## Verdict

Plausible only as a dedicated mode (NAM replaces DRIVE+AMP+CAB,
looper shortened/disabled, block processing to amortize ring
indexing), and only an emulator realtime run with real weights
proves it. Next step if Pedro wants it: .nam A2-Lite weight
import (editor chunks, int16 quantization with per-layer scales)
+ emulator halves measurement. Not started; morph remains parked.
