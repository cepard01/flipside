# Test matrix + preset/UI audit

Updated 2026-12-25. Hardware paths stay UNVERIFIED until the
1 MiB backup + recovery rehearsal; everything below is
host/chip-emulator evidence.

## One command

```bash
cd firmware
make test-matrix              # full matrix, PASS/FAIL/SKIP summary
make test-matrix MATRIX_ARGS=--quick
python3 tools/test_matrix.py --only host-test,cross
python3 tools/test_matrix.py --only chip   # chip-emulator checks
```

Stages: `host-test` (`make WERROR=1 test`, incl. the
mode-asserted `--dump-screens` walk over all 22 screens),
`editor` (`node --test`, SKIP without node), `sanitize`
(ASan+UBSan), `invariants`, `analyze`, `cross` (pi32v2, SKIP
without a JieLi toolchain), `emulator` (`cargo test`, SKIP
without cargo), and the chip stages below. A missing toolchain
is a reported SKIP, never a silent pass. Per-stage logs land in
`build/test-matrix/`. Cargo is probed on PATH, in `~/.cargo/bin`,
and in `~/workspace/toolchains/rust` (with the `CARGO_HOME`/
`RUSTUP_HOME` its rustup shims need, per `emulator/POCKETAMP.md`).

## Chip-emulator checks (`chip-*`)

`chip-prep` builds a fresh cross `flipside.bin`
(`make WERROR=1 cross`) and a fresh `fm1-emu`
(`cargo build --release -p fm1-emu` — build only, `cargo test`
stays in the `emulator` stage, so nothing is tested twice; prep
is an incremental no-op when `cross`/`emulator` already ran).
Then nine checks run that bin on the chip emulator, via the
`FLIPSIDE_BIN`/`FM1_EMU` env all nine scripts accept
(morph/switch/nam/chord/roundtrip also get `--require`, so a
missing bin fails instead of self-skipping; usb/usb-audio/
realtime/tools fail on a missing bin by themselves):

- `chip-realtime` — `emulator/tools/realtime-check.py`: factory
  presets keep real-time pace, zero starved halves, UI alive.
- `chip-morph` — `emulator/tools/morph-check.py`: SCENE encoder
  morph sweep 0→50→100→0%, heard in the WAV, deterministic x2.
- `chip-switch` — `emulator/tools/switch-stress-check.py`: rapid
  preset/scene switching (panel + USB-MIDI), no starved halves,
  panel recovers.
- `chip-tools` — `emulator/tools/tools-check.py`: tuner,
  metronome, looper, drums, pitch, KEYS arp, AUTO LFO on chip.
- `chip-usb` — `emulator/tools/flipside-usb-check.py`: USB-MIDI
  enumeration (1209:4653), identity reply, editor SysEx
  PING/SET_PARAM/GET_PARAM, program change + CC on chip.
- `chip-usb-audio` — `emulator/tools/flipside-usb-audio-check.py`:
  UAC1 composite enumeration, both streaming alt settings, host
  sine EP3 → mix → capture EP2 peak proof.
- `chip-nam` — `emulator/tools/nam-check.py`: NAM screen,
  synthetic dedicated mode audible, real-time halves floor.
- `chip-chord` — `emulator/tools/chord-check.py`: LEFT+RIGHT
  save-chord skew/hold/bounce/screen characterization pinned
  against the flash bank image.
- `chip-roundtrip` — `emulator/tools/roundtrip-check.py`:
  save → flash image → reboot/re-save byte-identical
  determinism (bank, WAV, LCD snap, report).

They need **both** toolchains (JieLi for the bin, cargo for the
emulator) and SKIP naming whichever is missing — a stale
bin/emu on disk is never silently tested, and if `chip-prep`
fails the checks SKIP instead of running against an old binary.
`--only chip` = prep + all nine; naming one check (e.g.
`--only chip-morph`) auto-adds `chip-prep`. Each check is
minutes of emulated time, so they have separate stage timeouts
and are not in `--quick`.

## Factory preset quality audit

`tests/flip_preset_ui_audit_test.c` (wired into `make test` and
`make test-sanitize`) renders a hot chord DI through all 80
factory presets and gates clipping, peak headroom, RMS level
spread, and near-duplicates (parameter distance + log-band
spectrum fingerprint). Before this block: 223 hard-clipped
samples, RMS spread 5.78x, three preset pairs at parameter
distance 1 (P09/P77, P28/P80, P34/P64). Fixes: per-amp-family
and per-cab master/input loudness compensation in
`make_factory_preset` (factory voicing only, user presets
untouched), bass-cab headroom term, and re-voiced near-duplicate
table entries. After: **0 clipped samples, peak 31,722, RMS
3,556..8,763 (2.46x), min parameter distance 4**.

## UI screen completeness

The same audit drives the real input path through all 22
screens (HOME cycle + MODEL/PARAM/RENAME/PEDALBOARD
sub-screens), asserting each renders a non-blank, distinct
frame and survives encoder + L/R input: **22/22 reachable**.
`--dump-screens` walks the same 22 with a mode assertion per
frame and a compile-time count check against `UI_MODE_COUNT`,
and runs inside `make test`, so a new screen cannot silently
fall out of the contact sheet again.
