# UltraRig gap map (clean-room feature comparison)

Comparison against the publicly described feature set of
UltraRig alpha14 "Tank Mini" (AC791N, PolyForm Strict,
binary-only, SFC-encrypted `app.bin`), as reported by the
project owner from its public feature list / site. This is a
**feature-level** comparison only: no code, assets, preset
names or voicings were copied or inspected; every FLIPSIDE
equivalent below is an original implementation. Where a
number is UltraRig's, it is their published claim, not a
measurement by this project. FLIPSIDE hardware status is
unchanged throughout: never flashed, radio/USB/codec paths
UNVERIFIED on real hardware (host + emulator evidence only).

## Full published feature map vs FLIPSIDE

| UltraRig alpha14 (published) | FLIPSIDE today | Status |
|---|---|---|
| 40 effects, up to 16 blocks in any order | Fixed block set (gate/comp/drive/amp/mod/cab/delay/reverb + pitch pre-chain + automation), reorderable slot graph, many models per block (7 drive / 20 amp / 13 mod / 9 delay / 8 reverb / 20 cab+IR); split path B duplicate gate/comp/drive2/EQ/mod-lite reaches **16 instances** (fixed topology, [split16.md](split16.md)) | Partial: 16 instances, **not 16 arbitrary** (no duplicate delay/reverb/cab/mod-ring) |
| Parallel split A/B (L/R, Wide) | **Split lite + duplicates**: second mono gate→comp→drive→drive2→tone→EQ→mod-lite→cab path, MIX/LR/WIDE modes, PIDs 45..61, "SP"+"S2" record extensions | Partial: path B is lite (1x saturation, mod-lite only, no delay/reverb of its own) |
| 15 NAM A2-Lite captures **inside the chain**, native 48 kHz | **6 captures stored, 1 active** in dedicated mode **or in-chain lite** (NAM replaces DRIVE+AMP+split; MOD/CAB/DELAY/REVERB tails run; looper out, arena claim); switch loads from flash (editor/protocol/PARA); device rate 44.118 kHz, USB alt2 48k resamples USB only | Partial: 6/15 stored (90 journal slots needed vs 39 free; 15 resident = 57 KiB weights vs ~16-19 KiB POOL headroom), lite tails, native 48 kHz est. 92-113% NAM alone / 123-148% full tails — proof in docs/nam-a2lite.md |
| 8 cab IRs, 85 ms | 1 user IR, **256 taps (~5.8 ms) direct** + 20 built-in FIR voicings; legacy 128-tap records still load. **85 ms mono DSP proven standalone** (hybrid head-direct + partitioned FFT tail, zero added latency, 63,440 B looper-arena, `dsp/flip_ir85.c`, docs/ir85.md) but **not wired** into cab/editor/UI | **Gap**: integration blocked on arena ownership + persistence slots (docs/ir85.md) |
| 32 presets x 4 scenes | **80 presets x 4 scenes A–D** + morph side B + setlist | Ahead |
| MIDI USB + Bluetooth | USB-MIDI + BLE-MIDI stack/GATT proven in loopback/emulator; radio not working on hardware yet | Partial |
| Bluetooth music playback + app control simultaneously | SBC/A2DP pipeline in emulator (not spec-exact tables), BLE app layer; **coexistence scheduler + ducking mixer host-proven standalone** (`app/flip_bt_coexist.c`, docs/bt-music-coexistence.md: ~3 s loopback, 1,055/1,055 frames, 0 underruns, editor PDUs unstarved) but **not instantiated in flip_app** (15,704 B caller-owned state vs POOL headroom), no BR/EDR transport, radio UNVERIFIED | **Gap**: scheduling/mixing proven, simultaneous music+app on hardware not |
| USB audio 48 kHz / 24-bit, 3 channels (processed / dry reamp / both) | UAC1 alt1 44.1k/16 + **alt2 48k/24-bit container** (cubic resampler 44118<->48000 in USB poll, source int16<<8), capture wet/dry/split 2ch | Partial: no 3rd channel, 24-bit is container only, hardware UNVERIFIED |
| Footswitch tap / double-tap / hold + LED colours | Tap / **double-tap (350 ms)** / hold (600 ms) assignable per switch; Chocolate LEDs are the controller's own (no colour control sent) | Mostly; LED colours gap |
| MIDI learn (Chocolate) | **Learn-by-pressing**: switch CC pairing, parameter CC bindings (8), expression CC; persisted (record v4), pedal CONNECT row + editor | Closed |
| LIVE knobs (real-time parameter control) | Panel encoder/knobs, expression, MIDI CC incl. learned bindings, editor sliders, morph | Equivalent |
| Tuner incl. low B (5-string bass) | Tuner with note detection (also feeds harmonizer); low-B range not specifically proven | Partial |
| 6-band EQ with bass crossover | Global 5-band EQ + per-preset 3-band tone/EQ; no crossover split | Partial |
| Whammy (footswitch/expression bend) | **WHAMMY mode**: continuous bend 0..+12 st, expression/CC29/footswitch-held, dry replaced by mix | Closed (mono, +12 max) |
| Pitch retune | **RETUNE mode**: constant −12..+12 st, dry replaced by mix | Closed |
| Obi wah (random jump per beat) | **OBI WAH MOD model**: sample-and-hold filter jumps to a random ladder step each LFO cycle (set RATE to the beat) | Closed |
| Tape boost / treble booster / preamp drive | **TAPE BST / TREBLE / PREAMP drive models** (original voicings, pre-drive bass trim) | Closed |
| Drip spring | **DRIP reverb model**: spring voicing + attack-triggered resonant drip ping | Closed |
| Freeze / momentary blocks | Freeze pad (held), MOMENT MOD/DRIVE (held invert), WHAMMY held | Closed (chain-level) |
| Doubler, rotary, vibrato, shimmer | All exist as original MOD/reverb models | Closed |
| Dual delay | DUAL delay model (1/2 + full taps) + dotted/ping-pong/reverse/modulated | Closed |
| Preset share incl. capture + IR | **Editor share bundle** (.flipside-bundle.json): preset record + NAM FNM1 + IR taps, CRC-checked, Web Share/download, multi-file + drag/drop import | Closed in editor* |
| Editor drag/drop multi-file | Drag/drop anywhere (bundle/.nam/.wav → bundle importer, library/backup JSON → library), multi-file bundle import | Closed |
| Editor undo | **Undo/redo stack** for parameter edits (coalesced drags, Ctrl+Z/Y) | Closed |
| Copy diagnostics | **Copy diagnostics** button (transport/preset/battery/CPU/NAM/footswitch/learn/values/log tail; clipboard or download) | Closed |
| Battery display in editor | **GET_DEVICE_STATUS**: battery label with honesty rules (~NN% EST until calibration verified), zone, CPU, safe mode | Closed |
| Pairing security (Bluetooth) | BLE bonding/LESC crypto in loopback; interop with a real phone unproven | Partial |
| Safe mode / watchdog / backup installer | Safe mode after 3 faulted boots + watchdog model + chunked backup/restore with CRC journal; **no firmware installer** (flashing blocked: 1 MiB backup + SFC unproven) | Partial |
| EN/ES languages | English only (repo + UI) | **Gap: no Spanish** |
| CPU load / relieve | CPU permille meter (SYSTEM + editor status) + RELIEVE (drive 1x) | Closed |

\* Bundle NAM inclusion uses the capture file loaded in the
editor: the pedal cannot read its stored capture back over
the protocol, so exporting a bundle for a capture that only
exists on the pedal requires re-selecting the .nam file.
Stated in the export log, not hidden.

## Where FLIPSIDE already exceeds it

| Area | FLIPSIDE | UltraRig (published) |
|---|---|---|
| Presets | **80** presets x 4 scenes + morph B | 32 x 4 |
| Morph | Per-block morph A↔B (manual/hold/auto/expression) | Not listed |
| Looper | Looper with undo/redo, tempo quantize | Not listed |
| Drums | Drum/backing machine, patterns | Not listed |
| KEYS | Polyphonic FM synth (9 timbres, split/layer, arpeggiator) | Not listed |
| Harmonizer | Diatonic harmonizer fed by tuner note detection | Not listed (whammy/retune instead; now both) |
| Automation | Assignable LFO/envelope automation per preset | Not listed |
| Openness | GPL-3.0 source, host emulator + chip emulator, test matrix | Binary-only, encrypted image |
| Editor | Web editor, chunked backup/restore, library, share bundle, undo, diagnostics | App control (details not compared) |

## Gaps closed in earlier blocks (original equivalents)

1. **Freeze + momentary blocks** — freeze captures a short
   mono loop (1024 frames; a stereo buffer overflows the
   chip POOL region, proven by the cross link) of the
   processed output and sustains it under the live signal
   while held (footswitch action `FREEZE`, press/release);
   `MOMENT MOD` / `MOMENT DRIVE` enable that block only
   while the switch is held, restoring the prior enable
   state on release. Chain-level, not per-block in a
   16-block chain.
2. **Doubler** MOD model (short modulated stereo widening,
   ~9–25 ms, opposite LFO per side). Rotary, vibrato and
   shimmer reverb already existed as original models.
3. **Safe mode + watchdog model** — consecutive faulted
   boots counted in a CRC record (bank slot 95); after 3,
   boot skips NAM/IR/KEYS/looper/drums loads, lands on a
   factory preset and flags SAFE on the SYSTEM screen.
   Watchdog deadline model tracks main-loop feeding; the
   chip HAL already arms/feeds the hardware watchdog.
   Honest limit: a hang that neither faults nor trips the
   watchdog reset path is only counted if the reset happens.
4. **USB capture mode** — wet / dry (reamp) / split
   (L = wet, R = dry) within the existing 2-channel UAC1
   stream. Not 48 kHz/24-bit and not 3-channel.
5. **CPU load meter + relieve** — audio-block CPU load
   (permille, EMA + peak) on SYSTEM and in the editor
   device status; `RELIEVE` disables drive 2x oversampling
   instead of turning effects off.

## Gaps closed in this block (original equivalents)

1. **MIDI learn** — learn-by-pressing for a footswitch slot
   (next press CC becomes its `switch_cc`, stealing swaps),
   a parameter (8 persisted CC→PID bindings, winning over
   the fixed CC map), or the expression pedal CC. Pedal:
   CONNECT → MIDI LEARN row cycles the armed target.
   Persisted in footswitch record v4 (v1–v3 still load);
   editor GET/SET_FOOTSWITCH payload grows 19→51 B
   (length-gated, legacy forms still accepted).
2. **Whammy + retune** — new pitch modes WHAMMY (bend
   PID 43, CC29, expression-assignable, WHAMMY footswitch
   action bends while held) and RETUNE (−12..+12 st,
   PID 44). Both replace the dry signal by mix instead of
   harmonizing over it; fractional-semitone ratio via table
   interpolation. Bend/retune persist in the preset "PW"
   extension (offset 400). Mono, bend range 0..+12 st
   (no +24, no dive-bomb below unity).
3. **Obi wah** — MOD model 8: sample-and-hold band-pass
   jumps to a random step from a fixed ladder on each LFO
   cycle; RATE sets jumps/second (≈2 Hz = 120 BPM quarter
   notes), DEPTH = resonance/sweep width. Deterministic
   seeded LCG so renders reproduce.
4. **Tape boost / treble booster / preamp drive** — drive
   models 4–6 with a pre-drive bass-trim stage (legacy
   models bit-identical). Original voicings: warm dark
   saturated push / bass-cut bright push / tighter preamp
   drive.
5. **Drip spring** — reverb model 7: spring voicing plus
   an attack-triggered resonant ping whose centre glides
   down as the excitation decays.
6. **Double-tap footswitch actions** — per-switch
   `double_action`; with one assigned, the tap defers
   350 ms so a second press fires the double action
   instead (poll flushes the tap on expiry). Momentary
   actions (freeze/moment/whammy/morph-hold) stay
   immediate and ignore double assignment. Editable on
   CONNECT (DBL A–D) and in the editor.
7. **Preset share bundle** — editor `.flipside-bundle.json`
   carrying the preset record (exact device capture when
   clean, live rebuild otherwise, stated in the log) plus
   optional NAM FNM1 capture and IR taps, each CRC32
   checked; Web Share with download fallback; import
   applies preset → NAM (dedicated ON, confirmed) → IR
   through the normal protocol writes. Multi-file import
   (.nam + .wav pair) and drag/drop anywhere.
8. **Editor undo + copy diagnostics + battery** — undo/
   redo stack for parameter edits (slider drags coalesce,
   Ctrl+Z / Ctrl+Shift+Z / Ctrl+Y), copy-diagnostics
   snapshot, and battery/CPU display from the new
   read-only `GET_DEVICE_STATUS` (0x68) command, with the
   battery honesty label preserved (~NN% EST, never a
   bare percent until calibration is verified).

## Remaining gaps (honest, by feasibility)

- 16 arbitrary blocks: a second full chain does not fit
  (delay line + reverb alone ~90 KiB; POOL headroom ~160 B).
  Proven subset implemented ([split16.md](split16.md)):
  duplicate gate/comp/drive2/EQ/mod-lite on split path B,
  +116 B chain state, 16 instances max in fixed topology,
  extras off = bit-identical. Duplicate delay/reverb/cab-FIR/
  chorus-ring remain infeasible in the headroom.
- 15 NAM captures in-chain at 48 kHz: a 6-capture library
  (1 active, in-chain lite, SET_NAM subops 6-10 +
  GET_NAM_LIB) is implemented; 15 stored need 90 journal
  records vs 39 free slots (180 live records vs 160 per
  journal half), 15 resident need 57,210 B of weights vs
  ~16-19 KiB POOL headroom, and native 48 kHz scales the
  113-136% full-tails estimate to ~123-148%, so tails stay
  lite and the device stays at 44,118 Hz (USB alt2 48k
  resamples the USB stream only). Full proof in
  docs/nam-a2lite.md. Bundle export cannot read the pedal's
  stored capture back. Note the library spends spare slots
  96..120, so the 85 ms IR persistence plan below (22 of 27
  free slots) needs a different storage plan.
- 85 ms IRs: ~3750 taps. Direct = 7500 MAC/frame stereo
  (infeasible; 256 direct = 512, implemented). **Mono DSP
  now implemented + host-tested standalone**
  (dsp/flip_ir85.c, docs/ir85.md): head 128 taps direct +
  tail partitioned FFT overlap-save P=128, **zero added
  latency** (tail offset absorbs the block delay), 277
  mul/sample worst case, 63,440 B arena (fits the 132,354 B
  looper arena, mutually exclusive with looper and NAM),
  error floor ~-96 dBFS vs direct reference. Not wired
  into cab/editor/UI: blockers are arena ownership
  arbitration (single-bool claim, no owner), stereo variant
  + chip-emulator spike proof, upload protocol (256-tap
  cap) and persistence: the original A/B plan needed 22 of
  27 spare bank slots, but the NAM library now spends spare
  slots 96..120, so IR persistence needs a new storage plan.
- BT music + app at once: coexistence scheduling/ducking
  proven standalone (above); remaining blockers are a
  BR/EDR A2DP transport (none in repo, stock transport
  UNVERIFIED), spec-exact SBC, radio time-slicing on the
  AC791N, and placing the 15,704 B state (halve the ring,
  overlay idle state, or spend POOL headroom).
- 3-channel USB (wet stereo + dry mono in one stream;
  SPLIT mode covers wet+dry in 2ch), pairing interop with
  a real phone, Chocolate LED colours: descriptor/clock/
  radio work, unverified on hardware.
- 6-band EQ with bass crossover (have 5-band global +
  3-band per-preset, no crossover), tuner low-B proof,
  Spanish UI, firmware backup installer (flash path
  blocked pending 1 MiB backup + SFC proof).
- Whammy is mono +12 st max; obi wah jumps on the LFO
  cycle, not on a detected beat grid (set RATE to tempo).
