# Test matrix + preset/UI audit (block F, 2026-12-24)

Local overnight block on branch `overnight-f` (base `c28ddaf`).
No push, no flash, morph stays parked.

## One command

```bash
cd firmware
make test-matrix              # full matrix, PASS/FAIL/SKIP summary
make test-matrix MATRIX_ARGS=--quick
python3 tools/test_matrix.py --only host-test,cross
```

Stages: `host-test` (`make WERROR=1 test`), `sanitize`
(ASan+UBSan), `invariants`, `analyze`, `cross` (pi32v2, SKIP
without a JieLi toolchain), `emulator` (`cargo test`, SKIP
without cargo). A missing toolchain is a reported SKIP, never a
silent pass. Per-stage logs land in `build/test-matrix/`.

Result on this VM: host-test PASS, sanitize PASS, invariants
PASS, analyze PASS, cross PASS (`flipside.bin` 182,812 B),
emulator SKIP (no cargo on PATH).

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

The same audit drives the real input path through all 17
screens (HOME cycle incl. NAM + MODEL/PARAM sub-screens +
long-PUSH RENAME), asserting each renders a non-blank, distinct
frame and survives encoder + L/R input: **17/17 reachable**
(16/16 before the NAM screen landed 2026-12-24). Gap fixed:
PRESETS header still said "40 SLOTS" (now "80 SLOTS"); stale
header comments (40-slot list, "MOD does not exist yet") fixed.
Golden frames regenerated for the changed displayed masters.
