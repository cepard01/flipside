#!/usr/bin/env python3
"""Stock battery scale probe: what the official firmware's icon
does with SARADC ch9, measured black-box.

Injects adc9 (and adc15) from t=0 into the stock package,
snapshots the LCD at 3.9 s and measures the battery icon
(top-right): red-outline pixels (255,0,0) and fill pixels
(197,198,197). Anchors pinned here are the calibration
constants in firmware/include/flip_battery.h:

    ch9 0..549 red, no fill | 550 fill 4/18 px | 600 fill 13/18
    624 fill 17/18 | 625..1023 full 18/18, saturating

ch15 (bandgap) must not move the icon (600 with ch15=1023 ==
600 with the 512 default; also verified at 12 s by hand).
The conversion report must show ch9 at the pot's rate and
ch15 present (ch2/ch9/ch15 counts in the 4 s run).

    STOCK_FWSC=/path/Pocket_AMP.fwsc \\
        python3 tools/battery-scale-check.py [--require]
"""
import argparse, os, struct, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# (keys, expected fill px, expected red px)
CASES = [
    ("0:adc9:0", 0, 160),
    ("0:adc9:549", 0, 160),
    ("0:adc9:550", 20, 0),
    ("0:adc9:600", 74, 0),
    ("0:adc9:600,0:adc15:1023", 74, 0),
    ("0:adc9:624", 96, 0),
    ("0:adc9:625", 100, 0),
    ("0:adc9:1023", 100, 0),
]


def read_bmp(path):
    """Minimal BMP reader (24/32 bpp, uncompressed) -> (w, h, px)."""
    data = open(path, "rb").read()
    if data[:2] != b"BM":
        raise ValueError("not a BMP")
    off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    if bpp not in (24, 32):
        raise ValueError(f"unsupported bpp {bpp}")
    stride = ((w * bpp + 31) // 32) * 4
    px = {}
    for y in range(abs(h)):
        row = off + y * stride
        sy = y if h < 0 else abs(h) - 1 - y
        for x in range(w):
            i = row + x * (bpp // 8)
            b, g, r = data[i], data[i + 1], data[i + 2]
            px[(x, sy)] = (r, g, b)
    return w, abs(h), px


def run_case(emu, fwsc, keys):
    with tempfile.TemporaryDirectory(prefix="batt-") as d:
        os.makedirs(os.path.join(d, "work"))
        env = dict(os.environ, FM1_ADC_QUIET="1")
        r = subprocess.run(
            [emu, "--fast", "--fwsc", os.path.abspath(fwsc),
             "--ms", "4000", "--snap", "3900", "--keys", keys],
            cwd=d, env=env, capture_output=True, timeout=300)
        report = (r.stdout + r.stderr).decode(errors="replace")
        _, _, px = read_bmp(os.path.join(d, "work", "lcd_3900.bmp"))
    fill = sum(1 for (x, y), c in px.items()
               if 190 <= x < 240 and y < 40 and c == (197, 198, 197))
    red = sum(1 for (x, y), c in px.items()
              if 190 <= x < 240 and y < 40 and c == (255, 0, 0))
    sar = [l for l in report.splitlines() if "saradc conversions" in l]
    return fill, red, sar[0] if sar else ""


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--require", action="store_true")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    args = ap.parse_args()
    fwsc = os.environ.get("STOCK_FWSC", "")
    if not fwsc or not os.path.exists(fwsc):
        print("SKIP stock battery scale: $STOCK_FWSC unset/missing")
        return 1 if args.require else 0
    if not os.path.exists(args.emu):
        print(f"FAIL: {args.emu} not built")
        return 1
    ok = True
    for keys, want_fill, want_red in CASES:
        fill, red, sar = run_case(args.emu, fwsc, keys)
        good = fill == want_fill and red == want_red
        if keys == "0:adc9:600":
            good = good and "ch9=" in sar and "ch15=" in sar
            print(f"  {sar}")
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} {keys}: "
              f"fill {fill}px (want {want_fill}), "
              f"red {red}px (want {want_red})")
    print("RESULT:", "ALL BATTERY-SCALE CHECKS PASS" if ok else "FAILURES")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
