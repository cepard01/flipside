#!/usr/bin/env python3
"""Flash-image save/restore roundtrip determinism (FLIPSIDE).

There is no machine-state savestate in this emulator: persistence is
the NOR chip image (--flash-out / --raw-flash) and LCD snapshots are
BMP files (--snap). This probe pins that both roundtrip
deterministically:

  save      boot, CHAIN, save chord -> flash image A (bank written)
  reboot    --raw-flash A, twice -> flash image B, LCD snap, WAV and
            report byte-identical across the two reboots, and the
            preset bank in B identical to A's (a plain reboot does
            not rewrite the bank)
  re-save   --raw-flash A + save chord again, twice -> image C
            byte-identical across runs (journal append is
            deterministic from the same restored image)

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/roundtrip-check.py [--require]
"""
import argparse, functools, hashlib, os, subprocess, sys, tempfile

print = functools.partial(print, flush=True)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# 60 ms HOME tap: a bare 150 ms tap reads as a HOME long-press in
# CHAIN (save dialog, navigation stalls; measured 2026-12-25).
SAVE_KEYS = "800-860:PH8,1200-1600:PA1,1200-1600:PA3"


def run(emu, xip, keys, raw_flash=None):
    with tempfile.TemporaryDirectory(prefix="roundtrip-") as d:
        os.makedirs(os.path.join(d, "work"))
        argv = [emu, "--fast", "--bin", xip, "--board", "pocketamp",
                "--entry", "02000120", "--ms", "3000", "--snap", "2900",
                "--wav", "out.wav", "--flash-out", "flash.bin"]
        if keys:
            argv += ["--keys", keys]
        if raw_flash:
            with open(os.path.join(d, "raw.bin"), "wb") as fh:
                fh.write(raw_flash)
            argv += ["--raw-flash", "raw.bin"]
        r = subprocess.run(argv, cwd=d, capture_output=True, timeout=600)
        out = {}
        for name in ("flash.bin", "out.wav", os.path.join("work", "lcd_2900.bmp")):
            p = os.path.join(d, name)
            out[name] = open(p, "rb").read() if os.path.exists(p) else b""
        out["report"] = (r.stdout + r.stderr)
        out["rc"] = r.returncode
        return out


def digest(b):
    return hashlib.sha256(b).hexdigest()[:12]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--require", action="store_true")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    args = ap.parse_args()
    emu = os.path.abspath(args.emu)
    path = os.environ.get("FLIPSIDE_BIN", "")
    if not path or not os.path.exists(path):
        print("SKIP flipside: $FLIPSIDE_BIN unset/missing")
        return 1 if args.require else 0
    if not os.path.exists(emu):
        print(f"FAIL: {emu} not built")
        return 1
    fd, xip = tempfile.mkstemp(suffix="-xip.bin")
    with os.fdopen(fd, "wb") as fh:
        fh.write(b"\0" * 0x120 + open(path, "rb").read())
    ok = True
    try:
        save = run(emu, xip, SAVE_KEYS)
        a = save["flash.bin"]
        errs = []
        if save["rc"] != 0 or len(a) != 1 << 20:
            errs.append(f"save rc={save['rc']} flash={len(a)}B")
        print(f"{'FAIL' if errs else 'PASS'} save: flash {digest(a)} "
              f"snap {digest(save[os.path.join('work', 'lcd_2900.bmp')])}"
              + (f" ERR {'; '.join(errs)}" if errs else ""))
        ok &= not errs

        boots = [run(emu, xip, "", raw_flash=a) for _ in range(2)]
        errs = []
        for name in ("flash.bin", "out.wav",
                     os.path.join("work", "lcd_2900.bmp"), "report"):
            if boots[0][name] != boots[1][name]:
                errs.append(f"reboot {name} differs x2")
        if boots[0]["flash.bin"][0x65000:0xa5000] != a[0x65000:0xa5000]:
            errs.append("plain reboot rewrote the preset bank")
        if b"display_on=true" not in boots[0]["report"]:
            errs.append("display off on reboot")
        print(f"{'FAIL' if errs else 'PASS'} reboot x2 from restored image: "
              f"flash {digest(boots[0]['flash.bin'])} "
              f"snap {digest(boots[0][os.path.join('work', 'lcd_2900.bmp')])} "
              f"wav {digest(boots[0]['out.wav'])}"
              + (f" ERR {'; '.join(errs)}" if errs else ""))
        ok &= not errs

        resaves = [run(emu, xip, SAVE_KEYS, raw_flash=a) for _ in range(2)]
        errs = []
        if resaves[0]["flash.bin"] != resaves[1]["flash.bin"]:
            errs.append("re-save flash differs x2")
        if resaves[0]["flash.bin"] == a:
            errs.append("re-save did not append to the journal")
        print(f"{'FAIL' if errs else 'PASS'} re-save x2 from restored image: "
              f"flash {digest(resaves[0]['flash.bin'])}"
              + (f" ERR {'; '.join(errs)}" if errs else ""))
        ok &= not errs
    finally:
        os.remove(xip)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
