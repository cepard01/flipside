# FLIPSIDE documentation

Design notes, measurements and honest status for the FLIPSIDE firmware.
Everything here describes emulator/host evidence unless a document says
otherwise: **FLIPSIDE has never been flashed to real hardware.**

## Start here

| Doc | What it covers |
|---|---|
| [flash-safety.md](flash-safety.md) | **Read first.** Backup rule, recovery gate, why flashing is locked |
| [factory-presets.md](factory-presets.md) | Curated stock preset set v2 (9 categories, scenes A-D) + install choice: stock vs own backup |
| [parity-map.md](parity-map.md) | Stock-firmware parity map behind the README coverage table |
| [split16.md](split16.md) | Duplicate-block feasibility (RAM/CPU per type) + split path B extras reaching 16 instances |
| [ultrarig-gap-map.md](ultrarig-gap-map.md) | Clean-room feature comparison and remaining gaps, labelled partial where partial |
| [architecture.md](architecture.md) | Architecture and base invariants (portable source, HAL split) |
| [release-checklist.md](release-checklist.md) | Gate any future release must pass |
| [releasing.md](releasing.md) | Semver policy, tag plan, draft release notes |
| [bluetooth-calibration.md](bluetooth-calibration.md) | BTIF calibration fence, radio-off/BLE user-build plan |
| [test-matrix.md](test-matrix.md) | Test matrix, preset/UI audit, evidence conventions |

## Features (beyond stock)

| Doc | What it covers |
|---|---|
| [morph.md](morph.md) | A↔B morph: sweep, capture, per-block mask/amount, scene targets |
| [nam-a2lite.md](nam-a2lite.md) | NAM A2-Lite inference, dedicated and in-chain lite modes |
| [looper.md](looper.md) | Looper HI/LONG/XL, quantize grid, undo/redo, editor loop files |
| [drums.md](drums.md) | Drum/backing machine on the metronome grid |
| [pitch.md](pitch.md) | Harmonizer, whammy and retune modes |
| [keys.md](keys.md) | KEYS synth and dedicated piano/synth mode |
| [automation.md](automation.md) | Assignable LFO + envelope automation |
| [pedalboard.md](pedalboard.md) | Pedalboard mode: 16 stompboxes over existing blocks, assignable slots + footswitch stomps |
| [dsp-quality.md](dsp-quality.md) | DSP quality measurements and budgets |
| [ir85.md](ir85.md) | 85 ms long IR: partitioned-convolution DSP proven standalone, integration blockers |

## Platform and hardware

| Doc | What it covers |
|---|---|
| [memory-map.md](memory-map.md) | AC791N/WL82 memory map and RAM budget |
| [hal-status.md](hal-status.md) | HAL status per peripheral, verified vs unverified |
| [power.md](power.md) | Battery scale, charging/idle/low-battery power model |
| [ble-radio-hal.md](ble-radio-hal.md) | BLE radio HAL, crypto, connection-event scheduler |
| [connect-backup.md](connect-backup.md) | CONNECT/SYSTEM screens, BLE-MIDI, Chocolate Plus, backup/restore |
| [usb-host.md](usb-host.md) | USB OTG/host mode research and model |
| [telemetry.md](telemetry.md) | Read-only USB telemetry/debug protocol and host tool |
| [sfc-research-notes.md](sfc-research-notes.md) | SFC encryption research — what blocks flashing |
| [sbc-decoder-research.md](sbc-decoder-research.md) | SBC/A2DP pipeline status, spec-exactness limits |
| [bt-music-coexistence.md](bt-music-coexistence.md) | BT music + BLE editor simultaneously: scheduler/mixer proof, CPU/RAM model, radio limits |
| [pesquisa-ble-bt-fwsc.md](pesquisa-ble-bt-fwsc.md) | Early BLE/Bluetooth/.fwsc research notes (Portuguese, historical) |

## UI and emulation

| Doc | What it covers |
|---|---|
| [firmware-design.md](firmware-design.md) | Device UI design as implemented (240×240, cyan/teal) |
| [ui-foundation.md](ui-foundation.md) | UI foundation plan and HOME screen |
| [ui-mockup.html](ui-mockup.html) | Approved UI mockup (open in a browser) |
| [emulator.md](emulator.md) | Host emulator usage |
| [live-audio.md](live-audio.md) | Live pedalboard routing (PipeWire / USB interface) |
| [stock-emulation-feasibility.md](stock-emulation-feasibility.md) | Running stock firmware under emulation |

## Elsewhere in the repo

- Editor: [`../../editor/README.md`](../../editor/README.md)
- Chip emulator: [`../../emulator/README.md`](../../emulator/README.md) and
  [`../../emulator/POCKETAMP.md`](../../emulator/POCKETAMP.md)
- Firmware overview: [`../README.md`](../README.md)
- Contributing: [`../../CONTRIBUTING.md`](../../CONTRIBUTING.md)
