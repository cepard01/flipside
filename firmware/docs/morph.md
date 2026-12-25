# Morph A↔B

FLIPSIDE's differentiator: every preset carries **two timbres** and
morph sweeps continuously between them, like a wah for the whole
rig. Implemented 2026-12-24 (Pedro released it from parked);
**block 3 (2026-12-24)** adds per-block mask/amount and scene
A–D morph targets (below). Proven in the host + chip emulators,
**not flashed** — the usual backup rule applies
(`flash-safety.md`).

## The two sides

- **Side A** is the active scene's live parameter set
  (`current_preset.fx`). Scenes A–D each give morph a different A.
- **Side B** is the preset record's `fx_b` set (schema field that
  existed since the preset format was designed). It is per-preset,
  not per-scene.
- The DSP hears a **separate interpolated live set**
  (`morph_live`). Morphing never writes stored A or B, so sweeping
  to B and back loses nothing.
- **Factory presets** ship a distinct B derived deterministically
  from A: clean presets get a driven, wetter B; hot presets get a
  cleaner, wetter B; mid presets push drive + space; master
  compensates the drive change. Factory B keeps A's models, so
  the sweep is continuous with no midpoint jump.
- **Stored presets** keep whatever `fx_b` was saved. Presets saved
  before morph existed have `fx_b` = a copy of A, so morph does
  nothing until you capture a B (below). Nothing is silently
  rewritten.

## Position and interpolation

Position is a permille **0..1000** (0 = pure A, 1000 = pure B),
commanded by any control and **smoothed in the audio path**
(one-pole, ~25 ms) so knob/pedal/CC steps do not zipper. The DSP
additionally smooths master/delay-mix/reverb-mix per sample.

- Parameters whose `flip_param` metadata says `morphable`
  (drive, EQ, gate/comp, delay time/feedback/mix, reverb
  mix/decay, mod rate/depth/mix, input gain, master) interpolate
  linearly, rounded to nearest. Endpoints are exact.
- **Discrete** fields — amp/drive/mod/delay/reverb/cab models,
  output profile, block-enable mask, dither, slot order — take
  side B's value from the **midpoint (≥500 permille)** on, side
  A's below it. There is no halfway amp model; the SCENE bar has
  a midpoint tick so you can see where the switch flips.
  Delay/reverb tails keep running across the flip.
- **Editing while morphed edits side A** (the active scene), and
  the edit is heard through the current morph mix. Side B is
  never changed by parameter edits. To change B, capture it
  (below) — the workflow is: dial A → capture B → dial the new
  A → morph between them.
- **Preset or scene load resets morph to A** (manual mode), so a
  preset/scene always sounds like itself first — unless that
  scene has a morph target (block 3, below). Position and mode
  are runtime state, never saved in the preset.

## Per-block morph + scene targets (block 3)

Each preset carries a **morph config**: for each of the 9 user
blocks — GATE, COMP, DRIVE, AMP, MOD, CAB, DLY, REV, MASTER
(EQ parameters belong to AMP; input gain, output profile and
dither belong to MASTER) — a **mask bit** and an **amount
0–200%**, plus a **morph target per scene A–D** (percent +
enable bit).

- A block's effective position is `permille × amount / 100`,
  clamped to 1000, when its mask bit is set, else 0. So amount
  100 is the classic full sweep, 50 reaches halfway at full
  sweep, 200 reaches B at half sweep, and a **masked block stays
  on side A at every position** (its parameters, model, enable
  bit — everything). Discrete fields flip to B when *that
  block's* effective position reaches 500, so an amount-200
  block flips its model at 25% global, an amount-50 block only
  at the very end. The slot order flips only when every
  reorderable block (GATE..CAB) is past its midpoint; masking
  any of them pins side A's order.
- At 0‰ the result is always exact A. At 1000‰ masked and
  amount-<100 blocks are partway to B **by design** — that is
  the point of the feature (e.g. morph only the space, keep the
  amp pinned). The default config (all on, 100%, no targets) is
  bit-identical to the original morph.
- **Scene targets:** selecting a scene with an enabled target
  **ramps** morph from wherever it is commanded to the scene's
  percent over the ramp time (distance-scaled), instead of
  resetting to A. Re-selecting the active scene re-ramps to its
  target (footswitch recall). Preset load resets to A first,
  then applies scene A's target. Scenes without a target keep
  the legacy reset, and factory presets ship no targets, so
  nothing changes until you set one. A direct position command
  (encoder/pedal/CC/editor) cancels a target ramp like any ramp.
- Config edits mark the preset dirty and are heard at once at
  the current position; scene-target edits take effect on the
  next scene select/load.

## Controls

| Control | How |
|---|---|
| Panel encoder | SCENE screen: encoder sweeps morph |
| Block mask/amount + scene targets (panel) | **MORPH screen** (HOME cycle after SCENE): L/R selects one of 13 rows (9 blocks, then scene A–D targets), encoder edits amount/target %, **PUSH** toggles mask/target-enable, **PARA** resets the whole config. SCENE cards show `TGT nn%` for scenes with an enabled target |
| Capture B (panel) | SCENE screen: **long PUSH** copies side A into B (short PUSH still applies next scene; PARA still snapshots into next scene) |
| Auto-morph (panel) | SCENE screen: **long PARA** toggles tempo-synced auto |
| Expression pedal | Assign expression target to **morph** on CONNECT (cycle past the last parameter) or via editor; heel/toe calibration + curve apply as usual. Pedal sweeps never dirty the preset |
| MIDI CC | **CC24** by default. Free because CC20–23 are the Chocolate Plus switches, CC11 is the default expression CC, and no parameter uses 24 (parameter CCs are 7/21/22/23, the last three shadowed by the switches). Configurable in the footswitch record; if expression is moved onto the same number, expression wins |
| Footswitch (Chocolate CC20–23) | Assignable actions **MORPH RAMP** (tap: ramp to the opposite side over the ramp time; tap again mid-ramp reverses), **MORPH HOLD** (ramp while held, release freezes mid-way — needs the tap slot with no hold action, since it must see press+release; as a hold-slot action it degrades to ramp toggle), **MORPH AUTO** (toggle auto), **MORPH CAP B** (capture B) |
| Editor protocol | `GET_MORPH` 0x57 / `SET_MORPH` 0x58 (below) |

The newest control wins: a direct position command (encoder,
pedal, CC, editor) cancels ramp/hold/auto.

**Switch-ramp** time defaults to 1500 ms for a full A→B sweep
(100..10000 ms, persisted). **Auto-morph** is a raised-cosine
A→B→A cycle per N bars (default 1 bar = 4 beats, 1..8 bars,
persisted) at the current tempo — MIDI clock BPM when locked,
otherwise the metronome BPM. Enabling auto anchors the cycle at
the current position heading toward B; disabling freezes the
position where it is.

## UI

SCENE screen, below the scene cards: **A** and **B** end labels,
`MORPH nn% MODE` (heard percent + MAN/RAMP/HOLD/AUTO), the live
bar, and the midpoint tick. Footer hints show encoder/L/R and
the long-press capture/auto actions. The MORPH screen (next in
the HOME cycle) lists the 9 block rows (ON/OFF + amount % + bar)
and 4 scene-target rows, with the live position bar at the
bottom so amount edits are heard against the current sweep.

## Persistence

- Side B lives in the preset record (`fx_b`), so preset
  save/load and editor **backup/restore** carry it with no format
  change. Capture B marks the preset dirty like any edit.
- The morph config (block 3) lives in a magic-tagged extension
  in the preset record's padding at offset 256 (`"MB"` v1:
  mask u16 LE, amount[9], scene_target_pct[4],
  scene_target_enabled), inside the record CRC span, schema
  still v3. **Migration:** records written before block 3 have
  no extension and load with the default config; unknown
  extension versions also fall back to default instead of
  losing the preset; wild values are sanitized on load. Older
  firmware loads the preset ignoring the extension (its next
  save drops the config, preset intact) rather than rejecting
  the record. An all-zero in-RAM config means "unset" (legacy
  memset construction) and serializes as the default. Backup/
  restore carries the extension as part of the raw record, and
  an editor whole-record write now carries the current config
  (side B still clones A there — see limits).
- Morph settings (dedicated CC, ramp ms, auto bars) and the
  expression-to-morph assignment persist in the footswitch
  record (bank slot 125), now **version 3**: morph bytes occupy
  the previously-reserved tail of the same CRC span. V1/V2
  records load with morph defaults (CC24, 1500 ms, 1 bar);
  backup/restore carries the v3 record as-is. Older firmware
  rejects a v3 record and falls back to footswitch defaults,
  so downgrading loses the assignment (presets, including
  side B, are unaffected).
- Expression-to-morph is a sentinel target (`0xFFFF`), **not** a
  new parameter PID: appending a PID would shift the schema-v3
  compact preset layout and corrupt stored records.

## Editor protocol

- `GET_MORPH` (0x57) → `[permille u16, target u16, mode,
  morph_cc, ramp_ms u16, auto_bars, bpm u16]` plus block-3
  appends `[block_mask u16, amount[9], scene_target_pct[4],
  scene_target_enabled, active_scene]` (28 B total, LE; older
  editors read the first 11).
- `SET_MORPH` (0x58), payload `[subop, value u16]`:
  0 = set permille, 1 = capture B, 2 = ramp toggle,
  3 = auto on/off, 4 = hold on/off,
  5 = set block amount (`value = block | amount<<8`),
  6 = set block enabled (`block | enabled<<8`),
  7 = set scene target (`scene | pct<<4 | enabled<<11`),
  8 = reset morph config. Invalid block/scene/amount/pct is an
  error reply with no state change. Reply is the GET payload.
- `GET_PRESET` appends `[morph permille u16, morph mode]`
  (25 B total; older editors read the first 20/22).
- `GET/SET_FOOTSWITCH` appends `[morph_cc, morph_ramp_ms u16,
  morph_auto_bars]` (19 B total; legacy 7/15 B SET forms still
  accepted and keep the morph fields).

## Honest limits

- One morph per preset (B is not per-scene), and only two sides.
  Per-block amounts scale the one sweep; they are not separate
  morph positions, and a block's discrete flip still happens at
  its own effective midpoint.
- Discrete model/enable flips at the midpoint are audible as a
  switch, not a crossfade — by design, and visible on the bar.
- Delay time interpolates, so repeats retime during a sweep
  (single delay line); the mix smoothing keeps it click-free.
- The web editor exposes morph (slider, capture B, ramp/auto/hold,
  mode/permille readout, footswitch morph fields, per-block
  mask/amount rows, scene-target rows, reset) over the protocol
  above, tested against its mock device; side B still cannot be
  read back or edited per-parameter over the protocol, and an
  editor whole-record write clones A into B (the morph config
  is carried into the written record).
- Not hardware-proven: no flash, no real pedal/switch test yet.
- Panel encoder on the chip path is proven by
  `emulator/tools/morph-check.py`: scripted `enc0:+50/+50/-100`
  (PC0/PC1 quadrature, 2 ms/state) on the SCENE screen sweeps
  the readout 0% → 50% → 100% → 0% with the WAV RMS moving
  with it, byte-identical across two runs. That check caught
  the panel sampling gap: polling the encoder between renders
  (or in the audio ISR, whose entry gaps measured 5–9 ms while
  a DSP half overran) lost whole detents. The HAL now scans
  the panel from TIMER1 at 1 ms, above the audio ISR's
  priority, one step per full detent, buttons debounced with
  latched press edges (`hal/hal_jieli.c` `panel_sample`).
- Realtime apply cost (2026-12-25): a CC24 sweep starved
  3424/8051 DMA halves (42%) in the chip emulator — not the
  interpolation arithmetic, but `flip_fx_set_params` redesigning
  23 biquads, the 64-tap cab FIR (128 sin/cos in double) and
  ~11 `pow()` coefficients on every 32-frame block while the
  position smoothed. Fixed in three layers, all bit-identical
  in result: `set_params` dirty-checks coefficient groups
  against the applied params (cab FIR/biquads only on cab-model
  change, channels share one design), morph applies are
  rate-limited to one per 128 frames at ≥5 permille movement
  (endpoints bypass), and `flip_morph_advance`/interpolation
  are fixed-point with cached coefficients (no division per
  block, no int64 division per PID). Proven by
  `emulator/tools/switch-stress-check.py` (all scenarios
  starved=0) plus host equivalence tests (incremental applies
  == fresh-init coefficients).
