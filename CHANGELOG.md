# Changelog

All notable changes to FLIPSIDE are documented here. The format is
based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and the project uses [Semantic Versioning](https://semver.org/)
(see [`firmware/docs/releasing.md`](firmware/docs/releasing.md)).

> **Status:** FLIPSIDE has never been flashed. Every entry below is
> proven in the host emulator and/or the 1:1 Pocket AMP chip
> emulator only; hardware paths stay marked UNVERIFIED until a
> 1 MiB backup exists and recovery is rehearsed.

## [Unreleased]

### Added
- QA: editor headless DOM smoke test (zero-dependency element
  stub: boot, unique/present ids, mock connect/disconnect) and
  fake-port/device tests for the WebMIDI/WebUSB transports,
  moved into the testable `flip-core`; SysEx reassembly capped
  at the largest legal frame (304 B, oversize dropped/resynced).
  Editor tests 38 -> 42.
- QA: test matrix gains `chip-usb`, `chip-usb-audio`,
  `chip-nam`, `chip-chord` and `chip-roundtrip` stages (nine
  chip-emulator checks total), each with the same honest SKIP
  when a toolchain is missing and never testing a stale binary.
- QA: deterministic seeded fuzzing of the external parsers and
  chip-emulator checks wired as test-matrix stages; stale docs
  synced (release checklist, editor README, emulator links).
- PEDALBOARD screen (22nd): 4x4 serpentine stompbox grid over the
  16 existing blocks, teal/amber LEDs, footswitch A-D tags,
  clickable editor, layout persisted (slot 122); duplicate
  delay/reverb documented as not fitting RAM.
- NAM in-chain is explicit in the UI: the NAM block shows in the
  chain with the capture name, DRIVE/AMP render disabled
  (grey/amber) with a persistent bottom popup on focus.
- QA: rapid preset/scene switching no longer muffles output
  (crossfade retrigger), morph CC24 sweep no longer starves DMA
  halves in the chip emulator (starved=0 under switch stress);
  `--dump-screens` walks all 22 screens with mode assertions and
  runs in `make test`; RENAME no longer shows residue from a
  longer previous preset name past the NUL terminator.
- SFX MOD models appended (IDs 9..12, schema v3 unchanged):
  RING MOD, BITCRUSHER, SLICER and LO-FI RADIO on the existing
  RATE/DEPTH/MIX parameters, original DSP reusing existing
  state slots (zero POOL growth), wired into the panel UI and
  web editor with spectral/behavioral host tests. Feature-level
  gap vs OpenPocket documented in
  `firmware/docs/openpocket-gap-map.md` (no code/assets copied;
  2 s delay investigated and documented as not fitting the
  POOL headroom, clamp stays 900 ms).
- Project versioning: root `VERSION` file as the single source of
  truth, mirrored into the firmware (`firmware/include/flip_version.h`,
  shown on the SYSTEM screen), the web editor (header + diagnostics)
  and this changelog, with an editor test that fails on drift.
- Release process doc (`firmware/docs/releasing.md`): semver policy,
  tag plan and draft release notes. No tag is created or pushed
  without Pedro's explicit authorization for that release.

## [0.9.0-alpha.1] - unreleased candidate

First versioned candidate. Not tagged, not published, not flashed:
it exists so the tree, the firmware, the editor and the docs all
name the same build while hardware bring-up is pending.

### Added
- Original clean-room firmware for the M-VAVE / Donner Pocket AMP
  (JieLi AC791N/WL82): GATE/COMP/DRIVE/AMP/MOD/CAB/DLY/REV chain,
  20 amp + 20 cab voicings, reorderable pre-tails blocks, split
  path B reaching 16 block instances.
- A<->B morph per preset (encoder, expression, MIDI CC, footswitch
  ramp/hold, tempo-synced auto), per-block mask/amount and scene
  A-D morph targets.
- 80 named factory presets x 4 scenes, curated for church/show
  live use (SUNDAY CLEAN, PRAISE DRIVE, GLORY LEAD, ...), with an
  install-time choice between FLIPSIDE stock presets and the
  user's own backup; approximate import of stock Pocket AMP Tools
  backups in the editor.
- NAM A2-Lite neural captures: dedicated mode and in-chain lite,
  6-capture library, editor upload; user cab IR up to 256 taps
  (85 ms partitioned-convolution DSP proven standalone, not yet
  integrated).
- Looper (HI/LONG/XL, quantize, undo/redo), drum/backing machine,
  metronome, tuner, pitch/harmonizer + whammy/retune, KEYS FM
  synth with a dedicated piano/synth mode that auto-enters when a
  MIDI keyboard appears, assignable LFO/envelope automation.
- USB-MIDI + editor SysEx protocol, UAC1 audio (44.1 kHz/16-bit
  and 48 kHz/24-bit container, wet/dry/split capture), read-only
  USB telemetry; single-file web editor with preset/IR library,
  share bundles and full backup/restore v3 (124 records, incl.
  the NAM library).
- Original BLE stack (LL/L2CAP/SMP, ATT/GATT, AES-CCM, LE Secure
  Connections) proven in loopback/emulator; Chocolate Plus
  footswitch + expression, MIDI learn. Public builds keep the
  radio off; BLE is a user build, and the BTIF calibration region
  is fenced against writes (see
  `firmware/docs/bluetooth-calibration.md`).
- 1:1 Pocket AMP chip emulator plus host emulator; ~80% honest
  stock-firmware coverage by tested behavior (README table).

### Known limits
- Never flashed; LCD gamma, USB physical layer, BLE radio, codec
  and battery divider are UNVERIFIED on real hardware.
- Flashing is locked until two identical 1 MiB backups of the
  target unit exist and recovery (jl-uboot-tool + RP2040) is
  rehearsed. Losing the per-unit BTIF calibration can disable
  Bluetooth permanently.
- SBC/A2DP pipeline is not spec-exact; 15 NAM captures in-chain
  at 48 kHz and 16 arbitrary blocks exceed the measured RAM/CPU
  budget and are documented as gaps, not features.

[Unreleased]: https://github.com/cepard01/flipside/compare/v0.9.0-alpha.1...HEAD
