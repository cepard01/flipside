#!/usr/bin/env bash
# Boot smoke test: run a firmware headless and assert LCD frames + audio.
# Usage: tools/boot-test.sh <name> <fwsc-or-appbin> [ms]
set -euo pipefail
cd "$(dirname "$0")/.."
name=$1; fw=$2; ms=${3:-2000}
mkdir -p out work
snap=$((ms-100))
if [[ $fw == *.fwsc ]]; then
  timeout 180 ./target/release/fm1-emu --fast --fwsc "$fw" --ms "$ms" \
    --snap "$snap" --wav "out/$name.wav" --keys '1000:di:440' > "out/$name.log" 2>&1
else
  python3 -c "import sys;open('/tmp/$name-xip.bin','wb').write(b'\0'*0x120+open(sys.argv[1],'rb').read())" "$fw"
  timeout 180 ./target/release/fm1-emu --fast --bin "/tmp/$name-xip.bin" \
    --board pocketamp --entry 02000120 --ms "$ms" --snap "$snap" \
    --wav "out/$name.wav" --keys '1000:di:440' > "out/$name.log" 2>&1
fi
grep -E "lcd frames=[1-9]" "out/$name.log" >/dev/null || { echo "FAIL $name: no LCD frames"; tail -5 "out/$name.log"; exit 1; }
grep -E "display_on=true" "out/$name.log" >/dev/null || { echo "FAIL $name: display off"; exit 1; }
grep -E "audio halves" "out/$name.log" >/dev/null || { echo "FAIL $name: no audio halves"; exit 1; }
test -s "work/lcd_$snap.bmp" || { echo "FAIL $name: no LCD snapshot"; exit 1; }
test -s "out/$name.wav" || { echo "FAIL $name: empty wav"; exit 1; }
if grep -q "unknown MMIO" "out/$name.log"; then
  echo "WARN $name: $(grep -o '[0-9]* unknown MMIO accesses at [0-9]* addresses' "out/$name.log")"
fi
echo "PASS $name: $(grep -o 'lcd frames=[0-9]*' "out/$name.log") $(grep -o 'time [0-9]* ms' "out/$name.log")"
