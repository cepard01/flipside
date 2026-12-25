# BT music + app simultaneously: feasibility and proven subset

Status 2026-12-24, host/emulator model only. Nothing here was
flashed or measured on hardware, and no real phone has played
music into this firmware. This document records what was
proven, the arithmetic behind it, and exactly where the proof
stops.

## The question

Can the Pocket AMP play a Bluetooth backing track (A2DP/SBC
from the phone) while the same phone edits presets over BLE
(GATT/BLE-MIDI editor), without either starving the guitar
path (32-frame blocks at 44118 Hz, 0.725 ms period)?

Short answer: **the CPU/RAM/scheduling side fits with wide
margin in the model; the radio side is still UNVERIFIED.**
There is no classic-BT (BR/EDR) transport in this repo, the
AC791N radio HAL refuses transmission, the SBC decoder is
experimental (not spec-exact), and whether stock firmware
receives backing audio over classic A2DP vs BLE is UNVERIFIED
(`flip_bt_audio.h`). What landed is the coexistence layer that
sits between those pieces once they exist:
`app/flip_bt_coexist.c` + `tests/flip_bt_coexist_test.c`.

## Design: three workloads, three deadlines

| Workload | Where it runs | Bounded by |
|---|---|---|
| Guitar block + music mix/duck | audio path, `flip_bt_coexist_mix()` | ring pop + linear resample + gain ramp + saturate; never decodes, never touches GATT |
| A2DP packet feed | packet callback, `flip_bt_coexist_feed_a2dp()` | RTP/SBC validation (existing `flip_a2dp`) + copy into a 6-slot encoded queue; overflow drops oldest + counts |
| SBC decode + editor PDUs | main loop, `flip_bt_coexist_tick(budget)` | explicit work-unit budget; decode first, editor with leftover only |

Priority rule inside a tick: decode queued SBC frames first
(one frame always runs if the ring has room — progress
guarantee, overrun counted); editor PDUs run only with
leftover budget and only when no decode is pending or the PCM
ring is ≥75% full (decode waiting on space, so the editor is
not delaying music). The editor can be delayed by music;
music is never delayed by the editor. A full editor queue
drops the newest PDU and counts it — ATT timeout + central
retry is the honest backpressure.

Mixer: music at −3 dB default, ducking toward −12 dB relative
as a guitar peak envelope (fast attack, ~370 ms release)
rises above threshold; gain smoothed per block and ramped per
sample. SBC rate (44.1/48 kHz) is linearly resampled to the
native 44118 Hz. The ring primes at 512 frames (~11.6 ms)
before music starts and re-primes after an underrun, so a
jitter gap mutes cleanly (counted) instead of chattering.

## CPU model (modelled, not measured on pi32v2)

1 work unit ≈ 1 fixed-point MAC-class operation. Costs are in
code (`flip_bt_coexist_decode_cost/gatt_cost`), not just here:

- SBC decode, stereo 128-sample frame: 128×2×40 = **10,240
  units** (synthesis ~36 MAC/sample/channel per
  `flip_sbc_synth.h`, allocation/dequantisation amortised).
  Needed every 4 audio blocks → 2,560 units/block average.
- GATT editor PDU: 200 + 8×len units; a 247-byte PDU is
  2,176 units, a typical editor write far less.
- Mix: 12 units/frame → 384 units/block.

Default tick budget 60,000 units per 0.725 ms block assumes
the documented-but-UNVERIFIED 360 MHz clock (261k cycles per
block) and caps coexistence at ~25% of it, leaving the rest
to guitar DSP/UI. Sensitivity: even at a pessimistic
4 cycles/unit, average coexistence load (~2,960 units/block
measured in the timeline test, incl. editor traffic) is
~11,800 cycles/block ≈ 4.5% of the block period; the worst
modelled tick in the test (a 5-frame A2DP burst decoded at
once) was 52,256 units ≈ 80% of one block period at
4 cycles/unit, still inside it, and that burst is 14.5 ms of
audio arriving at once. The allocation water-fill loop in the
experimental decoder is the least predictable part
(bitpool×entries iterations); a spec-exact decoder's
allocation is table-driven and cheaper, so this model is
conservative there.

Host sanity (x86, `make build/flip_bt_coexist_test`, numbers
vary by machine): decode one stereo frame ~60–100 µs for
2.9 ms of audio, GATT PDU dispatch <0.1 µs, mix block
~0.4 µs of the 725 µs period. These prove the algorithms are
not accidentally quadratic; they are **not** chip timings.

## RAM (measured `sizeof`, caller-owned, no heap, no BSS)

| Piece | Bytes |
|---|---:|
| PCM ring 2048 stereo frames (~46 ms jitter) | 8,192 |
| SBC decoder state | 3,608 |
| A2DP receiver (incl. 1 KiB reassembly) | 1,064 |
| Encoded frame queue 6×192 B | 1,152 |
| Editor PDU queue 4×247 B | 988 |
| Scratch/config/stats | ~700 |
| **Total `flip_bt_coexist_t`** | **15,704** |

That is most of the ~19 KiB POOL headroom in
`docs/memory-map.md`, which is why this state is deliberately
**not instantiated in `flip_app` yet**: spending it before a
transport exists would be dead RAM. At integration time the
choices are explicit: halve the ring (−4 KiB, ~23 ms jitter),
overlay state that is idle while music plays (the NAM/looper
arena precedent), or accept the POOL spend with the number in
view. The module itself adds only text (compiled into host,
cross and test source lists; invariants gate checks budgets).

## Loopback evidence

`tests/flip_bt_coexist_test.c` (also under ASan/UBSan via
`make test-sanitize`):

- ~3 s concurrent timeline: 5-frame A2DP packets every
  14.5 ms (pinned ffmpeg stereo SBC vector through the real
  `flip_a2dp` receiver + experimental decoder), editor PING
  SysEx through the real GATT server every ~109 ms plus a
  4×CC burst, guitar silent/loud/silent thirds. Result:
  1,055/1,055 frames decoded, **0 underruns**, 32/32 editor
  PDUs processed, 28/28 PINGs answered by notification,
  editor latency 0 blocks, worst tick 52,256/60,000 units,
  average 2,959 units/block, ring high-water 1,336/2,048.
- Ducking measured on the music residual: RMS 636 unducked →
  238 under loud guitar (−8.5 dB at the test's guitar level;
  the −12 dB floor is approached as the envelope rises) →
  581 after the guitar stops.
- Priority: with budget for exactly one decode, the editor
  waits a tick and then runs (no starvation either way).
- Ring full: decode defers, editor still proceeds.
- Bounded queues: editor overflow drops newest, frame
  overflow drops oldest, a valid-but-oversize 412 B SBC frame
  is dropped whole — all counted, none truncated.
- Mono music duplicates to both channels.

## What is NOT proven (the honest limits)

1. **Radio coexistence.** BR/EDR A2DP (~325 kbps SBC at
   bitpool 53) and a BLE connection share one radio/antenna
   on the AC791N; how the controller time-slices them, and
   whether stock firmware even uses classic A2DP for backing
   tracks, is UNVERIFIED. No AVDTP/SDP/L2CAP/AVRCP exists
   here. Airtime collisions could still cause jitter beyond
   the 46 ms ring — unknowable until the radio HAL works.
2. **Spec-exact SBC.** The decoder's allocation/joint/synth
   conventions are FLIPSIDE's own; a real phone's stream
   would produce bounded, wrong audio today
   (`docs/sbc-decoder-research.md` has the clean-room route).
   Scheduling proof is unaffected: frame sizes, rates and
   decode structure are the real ones.
3. **Chip cycles.** 360 MHz, MAC throughput and XIP wait
   states are UNVERIFIED; the unit model + sensitivity table
   above is an estimate with margin, not a measurement.
4. **Editor handlers that write flash** (preset save, backup)
   cost far more than the modelled PDU dispatch and must be
   budgeted separately or kept out of the music-critical path
   at integration time.

## Integration seam (when a transport lands)

Feed A2DP packets from the media L2CAP callback into
`flip_bt_coexist_feed_a2dp`, queue ATT PDUs from the BLE
endpoint into `flip_bt_coexist_queue_gatt` instead of
dispatching inline, call `flip_bt_coexist_tick` once per
main-loop pass with `FLIP_BT_COEXIST_TICK_BUDGET` (scaled to
the pass period), place the state in `.pool` after the RAM
decision above, and call `flip_bt_coexist_mix` in
`flip_app_process_block` right after the USB playback mix so
master mute and pot trim govern BT music like every other
backing source.
