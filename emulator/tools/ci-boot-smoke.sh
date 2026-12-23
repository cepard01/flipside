#!/usr/bin/env bash
# CI boot smoke with a SYNTHETIC image only.
#
# No firmware package runs in CI: the official stock .fwsc is
# user-supplied and validation-only, Onyx/Pendel binaries are not
# redistributed here, and FLIPSIDE lives in its own repo. Real-firmware
# boots are local checks: tools/boot-test.sh <name> <fwsc-or-app.bin>
# and tools/panel-scenarios.py (see tests/panel-scenarios.json). If a
# FLIPSIDE app.bin is available (e.g. a self-hosted runner), set
# FLIPSIDE_BIN and this script boot-tests it too.
#
# The synthetic image is zeroed memory (a nop slide, as in
# crates/fm1-emu/tests/cli.rs): it proves the CLI loads a Pocket AMP
# board image at the real entry, runs to the step limit, and writes
# the LCD snapshot + WAV. It does NOT prove any firmware boots.
set -euo pipefail
cd "$(dirname "$0")/.."
emu=${FM1_EMU:-./target/release/fm1-emu}
test -x "$emu" || { echo "FAIL: $emu not built (cargo build --release -p fm1-emu)"; exit 1; }
mkdir -p out work
python3 -c "open('out/ci-synthetic.bin','wb').write(b'\\0'*(0x120+512*1024))"
"$emu" --fast --bin out/ci-synthetic.bin --board pocketamp \
  --entry 02000120 --steps 100000 --snap 0 \
  --wav out/ci-synthetic.wav > out/ci-synthetic.log 2>&1
grep -q "step limit" out/ci-synthetic.log || { echo "FAIL: no step limit"; tail -5 out/ci-synthetic.log; exit 1; }
test -s work/lcd_0.bmp || { echo "FAIL: no LCD snapshot"; exit 1; }
test -s out/ci-synthetic.wav || { echo "FAIL: empty wav"; exit 1; }
python3 tools/panel-scenarios.py --validate
echo "PASS ci-boot-smoke (synthetic nop slide; no firmware package in CI)"
if [[ -n "${FLIPSIDE_BIN:-}" ]]; then
  tools/boot-test.sh flipside-ci "$FLIPSIDE_BIN" 2000
fi
