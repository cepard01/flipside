# SBC decoder research: what exists, what a decoder needs, why not yet

Status 2026-12-23, local research only. Nothing here was flashed,
pushed, or measured on hardware. Clean-room note: this document
and the unpack stage it describes were written from the A2DP/SBC
frame facts already pinned in this repo, the public IETF RTP-SBC
draft summary of the profile, license summaries, and the encoder
vectors already in `firmware/tests/`. No existing decoder source
was opened and no allocation/filterbank table values were copied
or reproduced from memory. Where a number below is an estimate,
it says so.

## What is proven today

The provable half of SBC (the mandatory A2DP codec; the codec
itself is specified in Appendix B of the Bluetooth SIG A2DP
specification, per the IETF draft below) now has three stages:

1. **Frame boundary** (`flip_sbc_parse`): syncword, header fields,
   frame-length formula, CRC-8 over header + join bits + scale
   factors. Pinned against real ffmpeg encoder output.
2. **Packet layer** (`flip_a2dp_*`): RTP-style media packets,
   fragmentation/reassembly, delivery of validated frames only.
3. **Frame unpack** (`flip_sbc_unpack`, new): from a validated
   frame, extracts the joint-stereo join bits (one per subband),
   the scale factors (4 bits each, channel-major: all subbands of
   channel 0, then channel 1), and the exact bit offset/length of
   the encoded audio-data region plus padding-bit count. It
   refuses anything `flip_sbc_parse` did not fully validate
   (whole frame present, CRC correct), zeroes its output on
   failure, and re-derives its bounds instead of trusting them:
   `audio_bit_offset + audio_bit_len + padding_bits ==
   frame_len * 8` with `padding_bits` in 0..7, or it returns an
   error. No bit outside the validated frame is read.

Evidence for stage 3 (manual host test against
`firmware/app/flip_bt_audio.c`, vectors verbatim from
`firmware/tests/flip_test.c`, also clean under ASan/UBSan):

- joint stereo 44.1 kHz, bitpool 5: join = 1,1,1,1,1,1,1,0;
  scale ch0 = 11,5,4,3,2,3,2,2, ch1 = 0,0,0,0,0,0,0,2;
  audio at bit 104, 80 bits, no padding, frame 23 bytes.
- mono 44.1 kHz, bitpool 19: scale = 11,6,5,3,3,3,2,3;
  audio at bit 64, 304 bits, frame 46 bytes.
- stereo 44.1 kHz, bitpool 29: both channels' scale factors are
  11,5,4,3,2,3,2,2 (identical halves are what pins the
  channel-major order, together with the joint frame's ch0
  matching them); audio at bit 96, 464 bits, frame 70 bytes.
- a synthetic 4-subband joint frame (CRC computed with the
  already-pinned CRC-8) covers the non-byte-aligned audio region
  no encoder vector covers: audio at bit 68, 40 bits, 4 padding
  bits. This proves offset arithmetic only, not encoder behaviour
  in 4-subband mode.
- corrupt-CRC and truncated frames are rejected with the output
  zeroed; NULL output is `FLIP_SBC_BAD_ARG`.

Known gaps in the current vectors: all three encoder frames are
44.1 kHz, 16 blocks, 8 subbands, loudness allocation. Nothing yet
pins 4-subband, dual-channel, SNR allocation, other block counts
or sample rates, or the semantic meaning of the last join bit
(transmitted, 0 in the vector) and of the zero scale factors on
joined subbands of channel 1 (observed, not interpreted here).

## Update 2026-12-24: experimental pipeline landed (not spec-exact)

The legitimate-spec route below is still blocked (no Appendix B
material in repo), so the fallback was built instead: the full
pipeline *structure* with FLIPSIDE's own documented conventions,
clearly marked UNVERIFIED, so allocation/dequantisation/joint/
synthesis state and A2DP->PCM plumbing are proven self-consistent
and the spec material, when obtained, swaps in at known stage
boundaries. Nothing here decodes real SBC audio correctly and
nothing is wired to a speaker or transport.

- `flip_sbc_synth` (+ generated `app/flip_sbc_tables.h` from
  `tools/gen_sbc_tables.py`): pseudo-QMF cosine-modulated
  analysis/synthesis pair, 4/8 subbands, prototype derived
  mathematically (Kaiser beta=8 windowed ideal low-pass, cutoff
  1.1*pi/(2M), length 20M; parameters chosen by reconstruction-SNR
  sweep of that derivation). Fixed-point roundtrip measured in
  `tests/flip_sbc_decode_test.c`: white-noise PR SNR 63.5 dB
  (M=8) / 57.1 dB (M=4) at delay 20M-1 samples. Polyphase form:
  matrixing + 20-block C/D history, ~36 MAC/output sample/channel.
- `flip_sbc_decode`: water-filling bit allocation by scale factor
  (exact budget consumption incl. leftover/cap cases),
  midpoint dequantisation in block/channel/subband order,
  joint-stereo (L+R)/2/(L-R)/2 reconstruction with per-channel
  scale factors, synthesis, parameter-change state reset, and an
  A2DP frame-callback sink (`flip_sbc_a2dp_sink_cb`) that appends
  PCM and drops whole frames on overflow. Decoder state ~3.6 KiB
  caller-owned.
- Evidence (own encoder in the test, same conventions): tone
  roundtrips 44-56 dB SNR across mono/stereo/joint/dual, 4/8
  subbands, 4/8/16 blocks; stereo noise at bitpool 53: 13.2 dB;
  A2DP packets (2 frames/packet + fragmented frame) through the
  real receiver produce PCM byte-identical to direct decode;
  corrupt/truncated frames rejected without disturbing state.
  The pinned ffmpeg vectors decode to bounded, non-silent PCM of
  the right length -- audio correctness explicitly NOT claimed
  (e.g. joined channel-1 scale factors of zero starve the
  difference channel under our allocation, proving divergence
  from the spec rule).
- Size: portable text 205,189 -> 211,563 B host (within the
  existing 208 KiB invariants budget, no bump); no new BSS
  (state is caller-owned). pi32v2 cycles UNVERIFIED.

## Decoder pipeline: remaining stages

A full SBC-to-PCM decoder continues from `flip_sbc_unpacked_t`:

1. **Bit allocation.** From scale factors, allocation method
   (loudness/SNR), sample rate, channel mode, join bits and
   bitpool, compute how many bits each subband sample of each
   channel received. This is a defined procedure in the spec,
   including loudness offset tables indexed by sample rate and
   subband (separate tables for 4 and 8 subbands) and different
   bitpool sharing per channel mode (mono/dual independent,
   stereo/joint shared). The decoder must reproduce the
   encoder's allocation *exactly*; being off by one bit anywhere
   desynchronises every following sample in the frame. This is
   the stage that cannot be approximated or guessed.
2. **Dequantisation.** Read each audio sample with its allocated
   bit width (samples with zero allocated bits are zero) and
   reconstruct a subband sample from the quantised value, the
   number of levels, and the subband's scale factor (a power of
   two), in the spec's sample order (block, channel, subband).
   Needs the exact reconstruction formula and fixed-point scaling
   convention; a divide per sample is the naive cost (see CPU).
3. **Joint-stereo reconstruction.** For joined subbands the two
   channels were coded as sum/difference; recover left/right.
   Needs the spec rule for which scale factor applies and the
   exact arithmetic (halving/rounding) to match reference PCM.
4. **Synthesis polyphase filterbank.** Per block and channel,
   turn 4 or 8 subband samples into 4 or 8 PCM samples. This is
   the bulk of the work and all of the persistent state: a delay
   line per channel (order 160 int32 values for 8 subbands in
   typical formulations), a cosine/matrixing step, and windowing
   with the spec's prototype coefficients (separate sets for 4
   and 8 subbands), plus output scaling and clipping to int16.
   State must be reset correctly on stream start and on any
   parameter change the spec allows mid-stream.
5. **Integration (not codec, but required to hear anything).**
   Sample-rate handling (SBC 44.1/48 kHz vs the native 44118 Hz
   audio path), a jitter/ring buffer between packet arrival and
   the 32-frame (0.725 ms) audio blocks, mixing with the guitar
   path, and concealment or muting on dropped/corrupt frames.
   And before all of that, a proven transport: how the stock
   Pocket AMP receives backing-track audio is still UNVERIFIED
   (see `flip_bt_audio.h`), so there is currently nothing real
   to feed a decoder.

## RAM / CPU estimate for AC791N (360 MHz, POOL)

Estimates only; nothing measured on pi32v2 or hardware. The
360 MHz figure is the stock clock setup the HAL checks for
(`flip_hal.h`), itself UNVERIFIED on a real device, as are the
memory boundaries in `docs/memory-map.md` (72 KiB `.data/.bss`
window, 368 KiB POOL of which recent cross builds leave only
~21-24 KiB headroom).

Decoder state, sized for the worst case (16 blocks, 8 subbands,
2 channels), int32 fixed point:

| State | Estimate |
|---|---|
| Synthesis delay lines, 2 ch x ~160 x int32 | ~1.3 KiB |
| Subband samples, 16 x 2 x 8 x int32 (int16 halves it) | ~1.0 KiB |
| PCM out, one frame, 128 x 2 x int16 | 0.5 KiB |
| Scale factors / bits / join / scratch | < 0.1 KiB |
| Input frame buffer (already exists in the A2DP receiver) | 1.0 KiB |
| **Total mutable state** | **~3-4 KiB** |

Tables are read-only and belong in flash/XIP, not RAM: loudness
offsets are tens of bytes; prototype window coefficients are
tens of values per subband mode (hundreds of bytes as int16/int32);
any cosine table is the same order, or it can be folded into the
matrixing step. Code size for a fixed-point decoder is a few KiB
(a published embedded implementation is summarised at ~2.3 KiB
Thumb2 `-Os`; pi32v2 will differ). Conclusion: decoder state fits
the 72 KiB `.bss` window easily and must **not** go in POOL. The
POOL risk is integration, not the codec: a 100 ms stereo jitter
buffer at 44.1 kHz int16 is ~17.6 KiB, which would consume most
of the current POOL headroom on its own. Buffer depth is a
product decision to make with that number in view.

CPU, derived rather than measured: synthesis dominates. In the
standard formulation, per block and channel the matrixing step
is ~16x8 multiply-accumulates and windowing/output ~8x10, i.e.
roughly 26 MAC per output sample per channel. Stereo 44.1 kHz
is therefore ~2.3M MAC/s; dequantisation adds one reconstruction
per subband sample (128 per channel per frame, ~345 frames/s),
which is minor unless implemented with a true divide per sample.
At 360 MHz, even a pessimistic 10 cycles per MAC is ~23M
cycles/s, about 6% of the CPU; 2-4 cycles per MAC (plausible
fixed-point, cache/XIP permitting) is 1.3-2.5%. That suggests a
decoder is affordable *alongside* the guitar DSP, but the real
questions are pi32v2 MAC throughput, XIP flash wait states, and
worst-case latency inside the 0.725 ms block budget, none of
which this estimate answers. It must be measured (emulator cycle
counting first, then hardware) before backing-track audio is
promised, exactly as `docs/parity-map.md` already states.

## Spec material and test vectors needed

Before writing decoder code, obtain and record provenance for:

- The A2DP specification Appendix B text itself (Bluetooth SIG):
  frame format, bit-allocation procedure, loudness offset
  tables, dequantisation and joint-stereo reconstruction rules,
  synthesis filterbank equations and prototype coefficients,
  scaling/clipping, and parameter-change/reset semantics. Also
  the per-mode bitpool limits (the IETF draft states bitpool
  must not exceed 16x subbands for mono/dual and 32x subbands
  for stereo/joint; the current parser accepts the generic
  2..250 range, and whether unpack/decoder should enforce the
  stricter per-mode cap is an open decision, not silently
  changed here).
- Confirmation from that text of the two observations this stage
  deliberately did not interpret: the last join bit, and joined
  subbands' channel-1 scale factors.
- Reference vectors generated black-box (encoder/decoder as
  oracle, source not read): the full parameter matrix that a
  sink must accept — 4 sample rates x 4 block counts x 4 channel
  modes x 2 allocation methods x 2 subband counts x min/typical/
  max bitpool — with reference PCM, plus silence, sine, noise
  and impulse inputs (impulse exposes filterbank state errors),
  long streams (state drift), and corrupt/truncated frames.
  Decide the pass criterion up front: bit-exact against a
  fixed-point reference, or bounded error/SNR against a float
  reference. "Sounds fine" is not a criterion.

## Licensing / clean-room route

FLIPSIDE is GPL-3.0-only. This is a summary of options, not legal
advice; the choice is Pedro's.

- **Implement from the spec (clean-room).** Write original code
  from Appendix B, with table values transcribed from the spec
  document and their provenance recorded per table. Facts and
  coefficients required for interoperability are the strongest
  case for this route, but the spec is a copyrighted SIG
  document, so transcription should be minimal, attributed, and
  ideally reviewed. Black-box vectors from ffmpeg/libsbc
  (input/output only) validate without contaminating the code.
- **Adopt BlueZ libsbc.** The library is LGPL-2.1-or-later (its
  test applications are GPL-2.0-or-later). LGPL code can be
  combined into a GPL-3.0 work by taking the later-version
  option, but adopting it ends the clean-room story for this
  component, adds attribution/license-file obligations, and its
  size/API would need auditing against the budgets above. It is
  a legitimate route if chosen deliberately, not by copy-paste.
- **Adopt ffmpeg's SBC decoder.** Same LGPL-family analysis,
  plus it is written for a large framework; extraction cost and
  provenance are worse than libsbc.
- **Not usable:** implementations under non-commercial terms
  (e.g. the well-known "efficient SBC decoding" page states
  free for non-commercial use only), and any code of unknown
  license found in embedded projects. Reading such code to
  "get the idea" and retyping it is still copying for this
  project's purposes.
- Separate from copyright: SBC was designed as a low-complexity,
  royalty-free mandatory codec, but Bluetooth trademark and
  qualification rules apply to claiming Bluetooth compliance,
  which FLIPSIDE does not.

Clean-room protocol for whoever implements it: spec text and
black-box vectors only; no decoder source open during
implementation; every table carries a provenance comment (spec
section, or "generated by <script> from spec formula"); vectors
and their generation commands committed with the tests.

## Why not a spec-exact decoder yet

1. The allocation tables/procedure and filterbank coefficients
   are not in this repo from a legitimate source, and inventing
   or remembering them produces a decoder that desynchronises
   or outputs plausible noise — worse than no decoder, because
   it would look done.
2. There are no reference PCM vectors to prove a decoder
   against; the current vectors cover one parameter corner
   (44.1 kHz, 16 blocks, 8 subbands, loudness).
3. There is no proven transport to feed it: the stock BT-audio
   path is UNVERIFIED, so a decoder now would be tested only
   against synthetic input and could not be heard on device.
4. CPU/RAM above are estimates. POOL headroom is already thin,
   and the jitter buffer, resampling and mixing decisions that
   determine real cost have not been made.
5. The licensing route (spec implementation vs adopting LGPL
   libsbc) is a project decision that changes what code may be
   written; it should be chosen before, not after, the work.

Next provable steps, in order: obtain Appendix B and record
table provenance; generate the black-box vector matrix; implement
allocation + dequantisation against vectors (subband samples are
checkable before any filterbank exists); then synthesis; then
measure cycles in the emulator; only then integrate transport,
buffering and mixing.

## Sources

- IETF draft, RTP Payload Format for Bluetooth's SBC Audio Codec
  (profile summary, bitpool limits, Appendix B pointer):
  https://quimby.gnus.org/internet-drafts/draft-ietf-payload-rtp-sbc-02.txt
- OpenEmbedded list, libsbc license split (library LGPL-2.1+,
  test apps GPL-2.0+):
  https://lists.openembedded.org/g/openembedded-core/messages?page=4880&before=1510295227000000000&subsort=1
- Embedded SBC decoder summary (state shape, ~2.3 KiB Thumb2
  `-Os`; used for sizing only, no code or tables taken):
  https://deepwiki.com/rossumur/espflix/4.1-sbc-audio-decoder
- "Efficient SBC decoding" (fixed-point feasibility; license is
  non-commercial only, therefore not a source):
  <https://dmitry.gr/?r=05.Projects&proj=09. Efficient SBC decoding>
- In-repo: `firmware/include/flip_bt_audio.h`,
  `firmware/include/flip_a2dp.h`, `firmware/docs/memory-map.md`,
  `firmware/docs/architecture.md`, `firmware/docs/parity-map.md`,
  encoder vectors in `firmware/tests/flip_test.c`.
