<p align="center"><img src="assets/banner.svg" alt="FLIPSIDE — Flip your tone." width="100%"></p>

<p align="center">
  <img alt="License GPL-3.0-only" src="https://img.shields.io/badge/license-GPL--3.0--only-22D3EE">
  <img alt="Platform AC791N" src="https://img.shields.io/badge/platform-JieLi%20AC791N-2DD4BF">
  <img alt="Status emulator-proven" src="https://img.shields.io/badge/status-emulator--proven%2C%20not%20flashed-F59E0B">
  <img alt="Stock coverage" src="https://img.shields.io/badge/stock%20coverage-~80%25-22D3EE">
  <img alt="Clean-room original code" src="https://img.shields.io/badge/clean--room-original%20code-0F766E">
  <img alt="Version" src="https://img.shields.io/badge/version-v0.9.0-alpha.1-F59E0B">
  <img alt="Presets" src="https://img.shields.io/badge/presets-80%20%C3%97%204%20scenes-164E63">
</p>

<p align="center">
  <a href="#highlights">Highlights</a> ·
  <a href="#stock-coverage--measured-2026-12-24">Stock coverage</a> ·
  <a href="#quick-start">Quick start</a> ·
  <a href="#documentation">Documentation</a> ·
  <a href="#repository-layout">Repository layout</a> ·
  <a href="CONTRIBUTING.md">Contributing</a>
</p>

# FLIPSIDE

**Flip your tone.** Original open-source firmware for the M-VAVE / Donner
Pocket AMP (JieLi AC791N/WL82, pi32v2), built clean-room with a 1:1 chip
emulator so everything is proven on PC before any hardware is touched.

> ⚠️ **Not flashed, not hardware-proven.** FLIPSIDE runs and is tested in
> the host emulator and the 1:1 Pocket AMP emulator. Flashing stays locked
> until a 1 MiB backup exists and recovery is rehearsed —
> see [`firmware/docs/flash-safety.md`](firmware/docs/flash-safety.md).

**Version:** v0.9.0-alpha.1 (unreleased candidate, untagged) — Semantic
Versioning, pre-1.0/alpha until a build is hardware-proven. Single
source of truth: [`VERSION`](VERSION); history in
[`CHANGELOG.md`](CHANGELOG.md), process in
[`firmware/docs/releasing.md`](firmware/docs/releasing.md).

<p align="center"><img src="assets/screens.png" alt="FLIPSIDE panel screens rendered by the emulator" width="100%"></p>

<p align="center"><sub>Panel renders from the emulator (240×240 ST7789 UI, cyan/teal on slate).
The UI has since grown to 22 screens and 80 presets; treat this frame as a
style reference, not a current feature census.</sub></p>

## Highlights

- **A↔B morph** — two timbres per preset, swept continuously by encoder,
  expression, MIDI CC, footswitch ramp/hold or tempo-synced auto, with
  per-block mask/amount and scene A–D morph targets.
- **NAM A2-Lite** — original fixed-point neural-capture inference, as a
  dedicated mode or in-chain lite (tails keep running), loaded from the editor.
- **Looper + drums + metronome** on one tempo grid: HI/LONG/XL looper with
  quantize and undo/redo, 8 authored drum/backing patterns with swing and fills.
- **Pitch/harmonizer, whammy and retune** — diatonic thirds that follow the
  played note, plus continuous bend and constant-shift modes.
- **KEYS synth** — 16-voice FM/harmonic synth (14 timbres, split/layer,
  arpeggiator) with a dedicated piano/synth mode that auto-enters when a
  MIDI keyboard appears.
- **Assignable automation** — per-preset LFO and envelope follower routable
  to any continuous parameter.
- **Proven before hardware** — same portable source on PC and chip (HAL
  aside), a 1:1 Pocket AMP chip emulator, and a single-file web editor with
  preset/IR library, share bundles and backup/restore.


## Stock coverage — measured 2026-12-24

Honest comparison against the official Pocket AMP firmware. Percentages
count *working, tested* behavior in the emulators — not code presence,
not plans. Overall is the unweighted mean of the 13 categories below
(1045/13 ≈ 80.4%); earlier ~83%/~87% figures were not derivable from
this table and are retired. Full detail and gap audit:
[`firmware/docs/parity-map.md`](firmware/docs/parity-map.md).

| Category | Stock | FLIPSIDE | Coverage |
|---|---|---|---:|
| Presets | 80 slots, 80 factory | 80 slots (P01–P80), 80 curated factory voicings (set v2, 9 categories, scenes A-D), install choice stock-vs-backup, save/rename/backup, approximate import of stock backups (Pocket AMP Tools JSON) into the editor library | **95%** |
| Blocks | 8 blocks, reorderable | GATE COMP DRIVE AMP MOD CAB DLY REV, pre-tails reorder | **90%** |
| Amp models | 20 | 20 AMP + 7 DRIVE, original voicings (not stock clones), 2x-oversampled saturation | **75%** |
| Cab sims / IR | 20 + user IR | 20 cabs (64-tap FIR) + user IR ≤256 taps direct (persisted; legacy 128-tap records still load) | **75%** |
| MOD / DLY / REV | full sets | 13 MOD + 9 DLY + 8 REV models, stereo MOD (doubler, obi wah, ring mod, bitcrusher, slicer, lo-fi radio, drip spring…) | **85%** |
| Tuner / metronome / looper | tuner | tuner + metronome + looper HI 3 s / LONG 6 s / XL 12 s, quantize, undo/redo, editor loop files | **100%** |
| UI | 240×240 panel UI | 22 screens (incl. PEDALBOARD), signal-chain HOME, dialogs, rename | **90%** |
| USB | MIDI + audio + editor | USB-MIDI + editor SysEx + UAC1 audio alt1 44.1 kHz/16-bit and alt2 48 kHz/24-bit container, wet/dry/split capture for reamping (emulator 100% iso frames, 0 empty; hardware UNVERIFIED) | **85%** |
| Bluetooth | BLE control + audio | BLE-MIDI + original LL/L2CAP/SMP + ATT/GATT + AES-128/CCM/c1/s1 crypto + connection-event scheduler, endpoint wired into app/chip path with bond journal + CONNECT real state, CSA#2/DLE/PHY(1M) procedures, LE Secure Connections Just Works offered by default in the app (f4/f5/f6 pinned to Core Spec Part H Appendix D sample data; legacy fallback), Chocolate CC via loopback-proven encrypted link; A2DP/RTP SBC unpacking + SBC-shaped synthesis pipeline (own-encoder roundtrip, **not spec-exact**); **AC791N RF UNVERIFIED** | **70%** |
| Footswitch / expression | Chocolate Plus | CC20–23 tap/double-tap/hold assignable, MIDI learn-by-pressing, tap tempo, MIDI clock sync, CC11 expression with heel/toe calibration + curve (encrypted BLE loopback), preset spillover/gapless crossfade | **85%** |
| Persistence | presets survive power | journal bank, atomic, power-cut tested (emulator); full backup v3 (124 records: presets + IR + NAM library + configs) with v1/v2 restore | **90%** |
| Battery / power | gauge + states | stock ch9 scale measured (red <550, full >=625, ch15-invariant), shell fills on it, `~NN% EST` low-confidence model, charging/idle/low-battery power model; divider + charge pin UNVERIFIED | **55%** |
| Firmware update | `.fwsc` OTA | packager + vendor-shaped validation/dry-run + OTA staging simulation (power-cut matrix on NOR model); SFC/vendor acceptance unproven, cannot flash | **50%** |
| **Overall vs stock** | unweighted mean of the 13 rows above | | **~80%** |

**Beyond stock:** global 5-band EQ, setlist, KEYS FM synth (16 voices,
14 timbres, split/layer, tempo-synced arpeggiator, dedicated piano/synth mode with MIDI-keyboard auto-entry; KEYS screen,
editor section, CC27/CC28, config persisted —
[`firmware/docs/keys.md`](firmware/docs/keys.md)),
live pedalboard mode in the host emulator, backup/restore, read-only
USB telemetry/debug protocol (log ring, counters, allowlisted RAM/reg
dump, fault record + host tool, docs in `firmware/docs/telemetry.md`),
**NAM A2-Lite** (original fixed-point inference,
.nam subset loader in the editor, 6-capture library stored
on the pedal (1 active, switch from editor/protocol/NAM
screen; 15 captures and native 48 kHz proven infeasible on
storage/RAM/CPU), dedicated mode bypasses chain/morph/looper, in-chain
lite replaces DRIVE+AMP+split while MOD/CAB/DLY/REV tails run —
[`firmware/docs/nam-a2lite.md`](firmware/docs/nam-a2lite.md)),
and **A↔B morph**
(the original FLIPSIDE differentiator, released 2026-12-24): two
timbres per preset, continuous permille sweep with midpoint
discrete switching, capture B, factory B per preset, encoder /
expression / CC24 / footswitch ramp+hold+auto controls, plus
per-block mask/amount (9 blocks, 0–200%) and scene A–D morph
targets (block 3, MORPH screen + editor rows)
([`firmware/docs/morph.md`](firmware/docs/morph.md)), and a
**drum/backing machine**: 8 authored 16-step patterns
(ROCK/POP/FUNK/METAL/BALLAD/REGGAE/BOSSA/SHUFFLE) with original
kick/snare/hat synthesis locked to the metronome/looper-quantize
grid (tap tempo and MIDI clock move it, quantize arms its start
to the bar), swing, 4th-bar fill, METRO screen step grid,
footswitch start/stop + pattern-next, editor section, config
persisted (boot stopped)
([`firmware/docs/drums.md`](firmware/docs/drums.md)), and a
**pitch/harmonizer**: monophonic dual-tap pitch shifter
(original fixed-point DSP, ~16 ms wet latency, dry undelayed)
with octave/fifth/diatonic-third intervals in key/scale (thirds
track the played note via the tuner detector), parallel mix
pre-chain, PITCH screen, editor section, CC25/CC26 and
footswitch actions, persisted per preset/scene/morph side
([`firmware/docs/pitch.md`](firmware/docs/pitch.md)), and
**assignable automation**: per-preset LFO (sine/tri/square/saw/
random, free 0.05–12 Hz or tempo-synced divisions, bipolar depth)
plus an input envelope follower (attack/release/sens, signed
depth/ducking), each assignable to any continuous parameter,
AUTO screen, editor section, footswitch toggles, persisted in
the preset record
([`firmware/docs/automation.md`](firmware/docs/automation.md)).
Morph, NAM, drums, pitch, KEYS and automation are beyond stock,
so the ~80% stock-coverage figure above is unchanged by them.
The editor also carries a **preset/IR library**: a local,
shareable `.flipside-library.json` collection (tags, favorites,
search) with exact single-record capture of a saved preset slot
or the device IR, backup-file extraction, and apply-to-slot /
upload-IR through the normal editor protocol.

**More beyond-stock equivalents** (original clean-room implementations
of publicly described feature ideas — no third-party code, assets,
preset names or voicings copied; honest gap map with remaining
shortfalls in [`firmware/docs/ultrarig-gap-map.md`](firmware/docs/ultrarig-gap-map.md)):
freeze pad and momentary MOD/DRIVE blocks, doubler/rotary/vibrato/
shimmer, parallel split lite (second drive→tone→cab path, MIX/L/R/WIDE)
with duplicate gate/comp/drive2/EQ/mod-lite blocks reaching
16 instances ([`firmware/docs/split16.md`](firmware/docs/split16.md)),
MIDI learn-by-pressing, whammy/retune, obi wah, tape/treble/preamp
drive voicings, drip spring reverb, double-tap footswitch actions,
safe mode after repeated faulted boots, CPU load meter + relieve,
USB wet/dry/split capture, and editor share bundles (preset + NAM + IR),
undo/redo, copy-diagnostics and battery/CPU device status. Partial
equivalents stay labelled partial in the gap map (e.g. 6 of 15 NAM captures,
256-tap IR in-chain (85 ms DSP standalone, not wired), 16 block instances
but not arbitrary duplicate delay/reverb/cab, English-only UI).

### Test evidence (2026-12-23/24, local HEAD)

| Check | Result |
|---|---|
| `make test` (host suites, panel parity, fwsc, flash-plan, DI render, live-mock) | ✅ PASS |
| Cross-compile pi32v2 | ✅ `flipside.bin` 172,188 B |
| Chip emulator realtime, 4 + sampled P05/P28/P41/P66/P80 | ✅ 3915 halves/6000 ms each, peaks 1417–7254 |
| LCD frames in realtime run | ✅ CLEAN 61, others 62 (floor 30) |
| `make check` sanitizers | ⚠️ timed out on this VM, not a failure verdict |
| A↔B morph (2026-12-24) | ✅ host tests (interpolation/midpoint, capture, CC24, expression, ramp/hold/auto, persistence/backup, panel long-press), `make WERROR=1 test` + `test-sanitize` + `analyze` + `invariants` PASS, cross `flipside.bin` 224,208 B, chip emulator SCENE encoder sweep proven by `emulator/tools/morph-check.py` (enc0 +50/+50/−100 → 0/50/100/0%, frame+WAV+log, x2 byte-identical; panel now scanned by TIMER1 at 1 ms) |
| Morph block 3: per-block + scene targets (2026-12-24) | ✅ host tests (masked/amount-50/200 interpolation, enable-bit + slot-order pinning, scene-target ramp/re-select/preset-load, record-extension migration + sanitize, protocol subops 5–8, MORPH panel screen, auto-morph DI bounded/moving; 937 checks), editor 24 tests (config rows, record extension, mock subops), `make WERROR=1 test` + sanitizers (main/audit/scripted) + `analyze` + `invariants` PASS, cross `flipside.bin` 240,348 B, chip realtime 3915 halves/6000 ms ×4 presets + morph-check sweep (return snapshot moved 10200→10400 ms: torn/settling frame after timing shift, label already 0%) |
| LESC f4/f5/f6 vs Core Spec Part H Appendix D (2026-12-24) | ✅ D.2/D.3/D.4 vectors pass after fixing f5 salt/counters/address order; app offers SC by default, block G SC pairing + bonded reconnect PASS |
| NAM A2-Lite dedicated (2026-12-24) | ✅ host fixed-point vs float ref corr 0.9997 / RMS 0.986 / max err 0.0062 FS (generated model), editor+converter subset tests, cross `flipside.bin` 231,688 B, chip emulator `emulator/tools/nam-check.py` 7,829 halves/12 s + 107 frames + audible tail (steady-state realtime; ~220-half one-time first-load deficit, see docs/nam-a2lite.md); real capture + hardware UNVERIFIED |
| Drum/backing machine (2026-12-24) | ✅ host tests (pattern table, sample-exact onsets on the shared grid, swing delay, 4th-bar fill, quantize-armed start with looper, click sync, determinism; `tests/flip_drum_test.c` + app panel/editor/footswitch/persistence in `flip_test.c`), editor 25 tests (mock GET/SET_DRUM), `make WERROR=1 test` PASS, cross `flipside.bin` 244,260 B, chip emulator `emulator/tools/tools-check.py` drums run 3915 halves/6000 ms + 62 LCD frames, WAV peak 8191 vs 5000 click-only (pot trim scales both); hardware UNVERIFIED |
| Pitch/harmonizer (2026-12-24) | ✅ host spectral tests (octave/fifth/diatonic-third segmented Goertzel, all-keys thirds in scale, mix/bounds/silence/dropout; `tests/flip_pitch_test.c`) + app tests (PH record roundtrip/migration/clamp, morph MOD midpoint+mask, CC25/CC26, PITCH screen, detector A3→+3 st end to end), editor 26 tests (PIDs 26–30, PH extension, mock GET/SET), `make WERROR=1 test` + `test-sanitize` + `analyze` + `invariants` PASS (portable text/data/BSS 331,941/7,436/390,073 B; budgets bumped 320→336 KiB text, 7,168→7,680 B data, documented), cross `flipside.bin` 247,472 B, .pool 365,664/376,832 B (~10.9 KiB headroom), chip emulator `emulator/tools/tools-check.py` pitch run 6672 halves/10 s + 99 LCD frames, P440/P220 0.0007→0.2199 with OCT UP over DI 220 (tuner/metronome/looper/drums runs still PASS); hardware UNVERIFIED |
| KEYS expanded (2026-12-24) | ✅ host tests (9 timbres audible/release + envelope classes + spectral harmonic check, split/layer/balance/level routing, voice cap, bend ratio, exact arp sequences UP/DOWN/UP-DN/PLAYED + deterministic RAND, division/tempo step lengths, gate, sustain pool, arp transitions, sanitize; `tests/flip_keys_test.c`) + app tests (editor GET/SET_KEYS + error-keeps-state, slot-94 persistence, CC27/CC28, footswitch actions, arp through app path, KEYS screen golden + 20-screen audit), editor 27 tests (codec + mock + timbre drift guard), `make WERROR=1 test` + `test-sanitize` + `analyze` + `invariants` PASS (portable text/data/BSS 342,835/7,980/390,713 B; data budget bumped 7,680→8,192 B, documented), cross `flipside.bin` 252,952 B, .pool 366,176/376,832 B, chip emulator `emulator/tools/tools-check.py` keys run 6672 halves/10 s + 94 LCD frames, arp chord tail peak 1696 over scripted USB-MIDI (BLE peer cannot connect while radio UNVERIFIED; tuner/metronome/looper/drums/pitch runs PASS after idle fast-path restored tuner to 31 frames); hardware UNVERIFIED |
| Automation LFO/envelope (2026-12-24) | ✅ host tests (defaults/sanitize/target cycling, rate table, sine/tri/square/saw/random shapes, tempo sync, envelope attack/release/sens/ducking, offsets, AU roundtrip/migration/corruption; `tests/flip_auto_test.c`) + app tests (editor PIDs 31–42, heard LFO/envelope movement, stored base untouched, exact restore, preset persistence, AUTO LFO/ENV footswitch actions, AUTO screen golden + 21-screen audit), editor 28 tests (AU record extension, sparse target selectors, mock GET/SET + footswitch actions), `make WERROR=1 test` + `test-sanitize` + `analyze` + `invariants` PASS (portable text/data/BSS 350,727/8,756/390,885 B; budgets bumped 336→352 KiB text, 8,192→9,216 B data, documented), cross `flipside.bin` 258,252 B, .pool 365,440/376,832 B, chip emulator `emulator/tools/tools-check.py` AUTO run 10,119 halves/15 s + 144 LCD frames, square LFO→MASTER RMS swing 1.30 off → 7.01 on (tuner/metronome/looper/drums/pitch/keys runs PASS); hardware UNVERIFIED |
| Preset/IR library + 21-screen audit (2026-12-24) | ✅ editor 30 tests (library file roundtrip/tamper/duplicate/silent-IR rejection, search/merge keeping local tags+favorite, backup extraction with absent/corrupt skips, exact `backupRecord` capture, apply preset to another slot + device-IR FLIR parse through the mock; mock IR record fixed to the firmware FLIR layout ver@4/len@6/crc@272), `make WERROR=1 test` PASS, preset/UI audit 21/21 screens reachable via real input, non-blank and frame-distinct, 80 factory presets clip=0; hardware UNVERIFIED |
| Gap equivalents + KEYS dedicated (2026-12-24) | ✅ freeze/momentary, doubler, safe mode, USB dry/wet + 48 kHz/24-bit alt2, CPU relieve, MIDI learn, whammy/retune, obi wah, new drives, drip, double-tap, share bundle, parallel split lite, 256-tap IR, NAM in-chain lite, KEYS dedicated piano/synth mode with MIDI-keyboard auto-entry; `make WERROR=1 test` PASS at local HEAD; hardware UNVERIFIED |
| Real hardware | ❌ never flashed — backup rule |

## Quick start

```bash
cd firmware && make emu

# Live pedalboard: guitar in, FLIPSIDE DSP, sound out
./build/flipside_emu --live --preset 2
./build/flipside_emu --live --input-device pipewire --preset 3

# Offline DI render
./build/flipside_emu --di di.wav --render out.wav --preset 2

# Tests
make WERROR=1 test
```

Live-audio routing (PipeWire/Pocket AMP as USB interface):
[`firmware/docs/live-audio.md`](firmware/docs/live-audio.md).

The **editor** is a single file — open
[`editor/flipside-editor.html`](editor/flipside-editor.html) in a browser
(mock device built in; WebMIDI/WebUSB for real transports), see
[`editor/README.md`](editor/README.md). The **chip emulator** builds with
`cargo test --release` in [`emulator/`](emulator/README.md); it boots
official/Onyx/Pendel/FLIPSIDE images you supply locally — no firmware
binaries are included in this repo.

## Documentation

Start at the [docs index](firmware/docs/README.md). The essentials:

| Topic | Doc |
|---|---|
| Flash safety (read first) | [`firmware/docs/flash-safety.md`](firmware/docs/flash-safety.md) |
| Stock parity + honest gaps | [`firmware/docs/parity-map.md`](firmware/docs/parity-map.md), [`firmware/docs/ultrarig-gap-map.md`](firmware/docs/ultrarig-gap-map.md) |
| Architecture / memory / HAL | [`architecture.md`](firmware/docs/architecture.md), [`memory-map.md`](firmware/docs/memory-map.md), [`hal-status.md`](firmware/docs/hal-status.md) |
| Morph · NAM · looper · drums · pitch · KEYS · automation | [`morph.md`](firmware/docs/morph.md), [`nam-a2lite.md`](firmware/docs/nam-a2lite.md), [`looper.md`](firmware/docs/looper.md), [`drums.md`](firmware/docs/drums.md), [`pitch.md`](firmware/docs/pitch.md), [`keys.md`](firmware/docs/keys.md), [`automation.md`](firmware/docs/automation.md) |
| Editor | [`editor/README.md`](editor/README.md) |
| Chip emulator | [`emulator/README.md`](emulator/README.md), [`emulator/POCKETAMP.md`](emulator/POCKETAMP.md) |
| Contributing / security | [`CONTRIBUTING.md`](CONTRIBUTING.md), [`SECURITY.md`](SECURITY.md) |

## Repository layout

```
flipside/
├── assets/               # branding: banner/logo (SVG+PNG), panel renders
├── firmware/             # the firmware (GPL-3.0-only) + host emulator
│   ├── app/              # application: UI, presets, BLE/USB, persistence
│   ├── dsp/              # portable DSP: chain, morph, NAM, KEYS, pitch…
│   ├── hal/              # JieLi AC791N hardware abstraction (chip only)
│   ├── emu/              # host emulator front-end (live pedalboard, DI render)
│   ├── include/          # public headers / protocol definitions
│   ├── tests/            # host test suites (make WERROR=1 test)
│   ├── tools/            # packager, telemetry, converters, checkers
│   └── docs/             # design notes — start at docs/README.md
├── emulator/             # 1:1 Pocket AMP chip emulator (MIT, fm1-emu based)
├── editor/               # single-file web editor (mock/WebMIDI/WebUSB)
├── reverse-engineering/  # study notes (clean-room: facts, never copied code)
├── CONTRIBUTING.md · SECURITY.md · CODE_OF_CONDUCT.md
└── README.md
```

One portable source tree serves PC and chip: everything outside
`firmware/hal/` builds and is tested on the host, so behavior is proven
in emulation before any hardware is touched.

## Design

Cyan/teal on slate, no red. Color means state: cyan = selection,
teal = active, amber = warning. Archivo + IBM Plex Mono, sentence case,
hairlines over fills — tuned for a 240×240 ST7789, not for HTML.


## Contributing

Issues and pull requests are welcome — read
[`CONTRIBUTING.md`](CONTRIBUTING.md) first (clean-room rules, test
commands, flash-safety gate). Please follow the
[Code of Conduct](CODE_OF_CONDUCT.md); security reports go through
[`SECURITY.md`](SECURITY.md).

## Legal

- FLIPSIDE firmware: **GPL-3.0-only**, original code
  ([`firmware/LICENSE`](firmware/LICENSE)).
- Chip emulator: MIT, based on fm1-emu
  ([`emulator/LICENSE`](emulator/LICENSE)).
- `pendel-bsp` hardware facts reused under MPL-2.0 with PA-MOD attribution.
- Stock/Onyx/Pendel and other third-party app/DSP code is **never
  copied** — public feature descriptions and hardware facts only.
- No stock firmware binaries are committed to this repo.
- Not affiliated with M-VAVE, Donner or JieLi. Pocket AMP is their
  product; FLIPSIDE is an independent open-source firmware project.

## Safety

Read [`firmware/docs/flash-safety.md`](firmware/docs/flash-safety.md) first.
Never write real flash without a verified 1 MiB backup.
