#!/usr/bin/env bash
# FLIPSIDE preset store vs emulated NOR: boot, enter CHAIN (HOME), save
# chord (LEFT+RIGHT held), dump flash, assert journal bank header, reboot
# from the dumped chip image and assert it boots with the bank intact.
# Usage: tools/preset-store-test.sh <flipside-app.bin>
set -euo pipefail
cd "$(dirname "$0")/.."
fw=$1
mkdir -p out work
python3 -c "import sys;open('/tmp/flip-xip.bin','wb').write(b'\0'*0x120+open(sys.argv[1],'rb').read())" "$fw"
run() {
  timeout 240 ./target/release/fm1-emu --fast --bin /tmp/flip-xip.bin \
    --board pocketamp --entry 02000120 --ms 3000 --snap 2900 "$@"
}
run --flash-out out/flip-flash.bin \
  --keys '800:PH8,1200-1600:PA1,1200-1600:PA3' > out/flip-save.log 2>&1
grep -E "lcd frames=[1-9]" out/flip-save.log >/dev/null || { echo "FAIL: no LCD frames (save run)"; exit 1; }
python3 - <<'EOF'
d = open('out/flip-flash.bin','rb').read()
assert len(d) == 1 << 20, len(d)
assert d[0x65000:0x65004] == b'FLBH', d[0x65000:0x65004]
bank = d[0x65000:0xa5000]
print(f"bank header FLBH ok, {sum(1 for x in bank if x != 0xff)} non-blank bytes")
EOF
run --raw-flash out/flip-flash.bin --flash-out out/flip-flash2.bin \
  > out/flip-reboot.log 2>&1
grep -E "display_on=true" out/flip-reboot.log >/dev/null || { echo "FAIL: display off (reboot)"; exit 1; }
python3 - <<'EOF'
a = open('out/flip-flash.bin','rb').read()[0x65000:0xa5000]
b = open('out/flip-flash2.bin','rb').read()[0x65000:0xa5000]
assert a[:64] == b[:64], "bank header changed across reboot"
print("bank header stable across reboot")
EOF
echo "PASS preset-store"
