# OpenPocket gap map — feature-level comparison

Status: local implementation + host tests only. Nothing here was
flashed, and no OpenPocket code was run, built or tested.

## Licence and attribution

OpenPocket (`isod89/openpocket`) is an open-source firmware for
the Donner Pocket X / BlackBox (JieLi AC791N), licensed
GPL-3.0-only with MPL/Apache/OFL exceptions listed in its
NOTICE. FLIPSIDE is also GPL-3.0-only, for the M-VAVE / Donner
Pocket AMP (same AC791N chip family, different product).

This map is a **feature-level reference only**: what capability
exists there, what FLIPSIDE has, and what remains a gap. No
OpenPocket code, assets, presets, tables or voicings were copied;
every implementation landed from this map is original FLIPSIDE
DSP written against FLIPSIDE's own chain, parameter model and
tests. Hardware facts reported for the Pocket X / BlackBox do
not transfer to the Pocket AMP automatically — each one is
marked UNVERIFIED below until measured on Pocket AMP hardware
(which still requires the 1 MiB backup + recovery rehearsal
gate in `flash-safety.md`).

## Implemented from this map (SFX set)

Four appended MOD models (IDs 9..12, append-only; IDs 0..8 keep
their meaning, preset schema v3 unchanged, same u8 field with a
wider range, old firmware clamps). They reuse the existing
RATE/DEPTH/MIX parameters and the existing `mod_ap` state slots,
so `sizeof(flip_fx_chain_t)` is unchanged (107,264 B, pinned by
`tests/flip_gap_test.c`) — zero POOL growth. UI model list,
HOME short labels and the web editor names are wired; the
editor drift-guard test pins firmware/editor name parity.

| Model | ID | RATE | DEPTH | MIX |
|---|---:|---|---|---|
| RING MOD | 9 | carrier ~4.8..768 Hz (LFO phase x96, exponential knob) | modulation amount (full = fundamental suppressed) | wet blend |
| BITCRUSHER | 10 | sample hold 1..64 samples | bit reduction 16 -> 2 bits | wet blend |
| SLICER | 11 | 8-step pattern cycle rate | gate depth (full = hard chop) | wet blend |
| LO-FI RADIO | 12 | band top ~300 Hz..3.4 kHz | saturation + mild quantization | wet blend |

Original-design notes: the ring carrier is derived as
`lfo_sine(phase) - lfo_sine(phase + half turn)` because
FLIPSIDE's `lfo_sine` is a unipolar bump — using it directly
would leak the fundamental through its DC term (measured:
fundamental 8328 vs sidebands ~2000 before the fix, 6 vs
~3994/3998 after). The right-channel carrier is a quarter turn
behind the left. Bitcrusher quantization is symmetric-magnitude
(no DC bias). Slicer steps share phase across channels and the
gain is one-pole smoothed (~64 samples) against clicks. Lo-fi
radio is a one-pole LP + one-pole HP cascade with soft
saturation; it adds no hiss, so silence in stays silence out
(all four decay to silence in tests).

Host evidence (`tests/flip_gap_test.c`, `make WERROR=1 test`):
ring sidebands dominate the fundamental >600x in amplitude;
bitcrusher small-diff fraction 0.99 (staircase) with
quantization harmonics well above the clean render; slicer
open/shut RMS 7600/5; lo-fi RMS 5152 (100 Hz) / 9073 (1 kHz) /
1911 (8 kHz); schema v3 round-trips the new IDs; PID clamps at
12. The generic all-models loop in `tests/flip_test.c` also
covers audibility/distinctness/boundedness/decay for IDs 9..12.

## Delay time: 2 s investigated, does not fit

OpenPocket reaches 2 s delay. FLIPSIDE's delay line is a mono
int16 ring of `FLIP_FX_DELAY_SAMPLES` = 39,706 samples
(900 ms at 44,118 Hz) = 79,412 B inside the chain struct.
2000 ms needs 88,236 samples = 176,472 B, i.e. **+97,060 B**.
Recent cross builds leave only ~10.9 KiB POOL headroom
(README coverage table), so the extension does not fit, and
raising the parameter clamp alone would be dishonest and
unsafe (reads would wrap into unrelated ring content), so the
clamp stays 30..900 ms everywhere (DSP, PID metadata, editor,
tap tempo).

Honest future options, none implemented: 8-bit mu-law delay
storage (88,236 B for 2 s, only +8,824 B over today, at a real
repeat-quality cost — the looper already proves mu-law on this
chip); a decimated long-delay mode; reclaiming POOL via the
line-buffer UI lever (~114 KiB, `memory-map.md`); or overlaying
the looper arena (conflicts with looper/NAM claims). Any of
these is a deliberate trade to schedule, not a clamp tweak.

## Comparison table

| Capability | OpenPocket (reported) | FLIPSIDE today | Verdict |
|---|---|---|---|
| Block architecture | 12 blocks, any order, incl. PITCH / SPECIAL FX / SYNTH / EQ blocks | 8 reorderable pre-tails blocks + pitch pre-chain + automation; split path B reaches 16 instances, fixed topology | Gap: not 12 arbitrary blocks |
| Special FX | envelope wah, ring mod, bitcrusher, slicer, lo-fi, square synth | envelope wah + obi wah existed; ring/bitcrusher/slicer/lo-fi added by this map; no square-synth SFX model | Mostly closed; square synth remains |
| Guitar synth | organ/strings/choir/mono/PWM/bass/12-string/acoustic/sitar/baritone from guitar input | KEYS FM synth is MIDI-driven (16 voices, timbres, arp); pitch/harmonizer is interval shift, not timbre synthesis from guitar | Gap: no guitar-input synth |
| NAM | 12 factory + 16 user captures, in-chain, two-core | 6 stored captures, 1 active, dedicated or in-chain lite (replaces DRIVE+AMP+split), single-core budget | Gap: count, two-core, full-chain residency |
| Amp models | fitted models | 20 original voicings + 7 drive, 2x-oversampled saturation; not fitted to reference amps | Different approach; fitted set is a gap |
| Leveling | LUFS leveling | per-preset trims, master smoothing, peak meters; no LUFS measurement/normalization | Gap |
| Delay | up to 2 s | 9 models, 30..900 ms (see investigation above) | Gap: time ceiling |
| Reverb | FDN / Dattorro | Schroeder combs+allpasses, 8 models (hall/room/plate/spring/swell/shimmer/cloud/drip) | Gap: topology/quality class |
| Compressor | multiple comp types | one comp voicing (+ split duplicate) | Gap |
| EQ | multiple EQ types | tone stack + 3-band preset EQ + global 5-band EQ | Partial |
| Cab | mic / detail controls | 20 FIR voicings + user IR <=256 taps; no mic position/detail parameters | Gap |
| Tube behavior | bias / sag controls | bias is baked per amp voicing; no user bias/sag parameters | Gap |
| Input | 24-bit, left channel only (reported) | host int16 stereo chain; codec/channel mapping UNVERIFIED on Pocket AMP | Bring-up note below |
| Installer / rescue | web installer + rescue path | packager + OTA staging simulation; flashing locked, SFC unproven | Gap |
| Reset behavior | PINR long-press reset off + boot reset diagnostics (reported) | safe-mode boot counter + watchdog model in host tests; no PINR fact for Pocket AMP | Bring-up note below |
| Overload | overload guard bypass | relieve mode (1x drive), peak meters, telemetry; no claimed equivalent guard/bypass | Partial |
| Diagnostics | DSP diagnostics | USB telemetry (log ring, counters, allowlisted dump), editor diagnostics | Partial |

FLIPSIDE strengths with no counterpart in the summary above
(kept, not traded away): A<->B morph, looper with
quantize/undo/varispeed, drum machine, KEYS MIDI synth,
split/16 duplicate blocks, setlist/scenes, full backup/restore,
assignable LFO/envelope automation.

## Hardware bring-up notes (UNVERIFIED on Pocket AMP)

- **PINR reset**: OpenPocket reportedly disables a PINR
  long-press reset and surfaces boot reset diagnostics on its
  hardware. Whether the Pocket AMP wires PINR the same way,
  what a long press does to a running FLIPSIDE build, and what
  reset-cause information survives boot are all UNVERIFIED.
  Treat as a bring-up checklist item (measure with backup +
  recovery in place), never as a relied-upon recovery path.
- **Left-only input**: the reported 24-bit left-only input is a
  Pocket X / BlackBox codec fact. FLIPSIDE's chain is stereo
  internally and its Pocket AMP codec path is UNVERIFIED; at
  bring-up, verify which ADC channel(s) the guitar input
  actually feeds and at what depth before assuming stereo
  input or copying any channel-mapping decision.
- **Two-core NAM / DSP load**: any two-core split, FDN reverb
  or guitar-synth pitch tracking must be re-budgeted against
  FLIPSIDE's measured POOL headroom (~10.9 KiB) and ISR budget;
  OpenPocket's numbers come from its own layout.

## Remaining gaps (priority order for future work)

1. Delay ceiling: pick a storage trade (mu-law / decimation /
   POOL reclaim) if 2 s is wanted; do not fake the clamp.
2. Guitar-input synth (pitch-tracked timbres) and square-synth
   SFX model.
3. NAM residency: more captures, true in-chain two-core.
4. Fitted amp models, LUFS leveling, comp/EQ type sets, cab
   mic/detail, user tube bias/sag.
5. FDN/Dattorro-class reverb within POOL/CPU budget.
6. Web installer/rescue once flashing itself is proven safe.
7. PINR/reset diagnostics and input channel mapping at
   hardware bring-up (UNVERIFIED until then).
