# Split/16 — duplicate blocks: feasibility proof + implemented subset

Question (UltraRig gap map): "40 effects, up to 16 blocks in any
order" vs FLIPSIDE's fixed 8-block chain + parallel split lite
(second mono drive→tone→cab path). Can duplicate block instances
reach 16, and which types fit?

Constraints at HEAD `2f045b9`: chip POOL headroom ~160 B (the
`flip_fx_chain_t` lives in `.pool`), `.bss` has room, XIP text has
room. A second full chain does not fit: the delay line alone is
79,412 B and the reverb buffers 14,168 B (~90 KiB together).
Hardware status unchanged: never flashed, emulator/host evidence
only.

## RAM / CPU per block type (measured from the structs)

State sizes are `sizeof` on the real types; CPU is the per-frame
operation count in the existing mono/stereo code (Q21 mul = one
64-bit multiply+shift, `soft_shape` = 5 mul + 2× 32-bit division).
Frame budget on chip: 360 MHz / 44,118 Hz ≈ 8,158 cycles/frame
for everything (audio ISR + UI + USB + BLE).

| Block | Duplicate state (mono) | CPU / frame (mono) | Fits ~160 B POOL? |
|---|---:|---:|---|
| GATE | env+gain+thr coef = 12 B | envelope + 1 mul | yes |
| COMP | env+gain+thr+makeup = 16 B | envelope + ≤1 div + 2 mul | yes |
| DRIVE 1x (split grade) | post-LP + 4 coefs = 20 B | 1 soft_shape + ~6 mul | yes |
| DRIVE 2x oversampled (main grade) | +3 OS state = 32 B | 2 soft_shape + interp/decim | state yes, CPU no* |
| AMP tone (2 shelves; main has 3 tone + 3 EQ biquads/ch = 168 B/ch) | 56 B | 2 biquads = 10 mul | already in split lite |
| EQ band (1 peaking biquad) | 28 B | 5 mul | yes |
| MOD tremolo / phaser-2 / wah | shared 16 B + phase/coefs 12 B | 3–6 mul | yes |
| MOD chorus/flanger/vibrato/rotary/doubler | 1024-sample ring = 2,048 B mono (4,096 stereo) | interp. read + write | **no** (ring) |
| CAB FIR 64 taps | history 128 B + shared taps | 32 MAC | **no** (history alone ≈ headroom) |
| CAB user IR 256 taps | history 512 B | 256 MAC | **no** |
| DELAY (900 ms mono line) | 79,412 B | taps + feedback | **no** |
| REVERB (4 combs + 2 allpasses) | 14,168 B + state | 6 buffer walks | **no** |
| PITCH/harmonizer | 4,144 B ring state | dual-tap interp. | **no** |

\* A second 2x-oversampled drive on path B would add 2 more
`soft_shape` (4 divisions) per frame on top of main stereo 2x
(4) + split drive 1x (1); the split path deliberately stays 1x
(relieve-grade aliasing on path B only, as before).

Conclusion: 16 *arbitrary* blocks (any type, any order, incl.
duplicate delay/reverb/cab/mod-ring) is infeasible in the POOL
headroom — by two orders of magnitude for the buffer blocks.
16 *instances* is reachable if the duplicates are the O(1)-state
types on the existing split path, in fixed topology.

## Implemented (original, this block)

Path B is now: **gate → comp → drive → drive2 → amp tone →
EQ mid → lite mod → cab**, each extra independently switchable,
all default off. Extras off (or split off) renders bit-identical
to split lite / legacy (host-tested with `memcmp`).

- Duplicate GATE (PIDs 51–52) and COMP (53–54): main-stage
  recipes at their own amounts, mono.
- Stacked DRIVE2 (55–57): second drive instance, all 7 models,
  1x saturation, no amp-voicing multiplier (tone already ran).
- Duplicate EQ mid band (58): 1 kHz peaking, ±15 dB, same
  centre/Q/range as main EQ mid; 50 = flat = stage skipped.
- Duplicate lite MOD (59–61): tremolo / 2-stage phaser /
  envelope wah — the MOD models whose state is O(1). Depth
  doubles as mix. Chorus-family needs the ring: not offered.
- Block accounting: `flip_fx_block_count()` = enabled main
  blocks (≤8) + split drive/amp/cab (3) + enabled extras (≤5)
  = **16 max** (`FLIP_BLOCK_MAX`). Shown on the panel CHAIN
  footer (`BLK n/16`) and in the editor split section.
- Persistence: PIDs 51–61 in the new `"S2"` record extension at
  offset 456 (6 param sets × 11 B, inside the CRC span; SP ends
  at 455, legacy M2 at 736). Absent S2 = extras off; older
  firmware ignores it. Editor mirrors serialize/parse.
- Editor: split section now exposes all PIDs 45–61 (split lite
  had none) with model selectors + active block count.
- Morph: continuous extra PIDs are morphable; on/model PIDs
  flip at the midpoint like other discrete params. Automation
  targets stay main-chain only (`pid < FLIP_PID_AUTO_LFO_ON`).

### RAM proof

`sizeof(flip_fx_chain_t)`: 107,148 B → **107,264 B (+116 B)** =
104 B extra state/coefs (gate 12 + comp 16 + drive2 20 + EQ 28
+ mod 28) + 12 B params (11 fields + alignment). Inside the
~160 B POOL headroom, ~44 B to spare. Pinned by a host test
(`<= 107148 + 128`). Preset record stays 768 B; in-RAM preset
grows 408 → 480 B (`.bss`, which has room).

### CPU proof (estimate, not chip-measured)

Worst case all extras on adds, per frame: gate ~7 ops, comp
~9 ops + 1 div, drive2 1 soft_shape (5 mul + 2 div) + 6 mul,
EQ 5 mul, mod ≤6 mul — ≈ 45 mul + 3 div on top of split lite's
~1 soft_shape + 4 biquads. That is the same order as one extra
main-chain mono block; the chip realtime margin is UNVERIFIED
(no cross toolchain / hardware in this environment — see
limits). `RELIEVE` still drops main drive to 1x if needed.

## Honest limits

- Not 16 arbitrary blocks: fixed topology, duplicates only of
  gate/comp/drive/EQ/mod-lite, only on path B, mono. No
  duplicate delay, reverb, cab FIR/IR, chorus-family mod, pitch
  or amp (beyond the split amp tone that already existed).
- Path B drives stay 1x (aliasing) — main chain keeps 2x.
- Split editing is editor-only (PIDs 45–61); the panel shows
  the block count but has no split screen yet.
- Cross-compile / chip-emulator realtime not re-proven here
  (no JieLi toolchain in this VM); host tests + size accounting
  are the evidence. Hardware UNVERIFIED, nothing flashed.
- `make invariants` was already red at HEAD (portable text
  375,468 B vs 360,448 budget, data 9,868 vs 9,216); this block
  adds +4,819 B text / +440 B data (param table rows + DSP/UI),
  BSS still inside budget. Budget bump left to whoever merges
  the parallel blocks, so the pre-existing overage is not
  silently absorbed here.
