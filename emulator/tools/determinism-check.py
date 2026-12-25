#!/usr/bin/env python3
"""Repeat-run determinism + boot-smoke timing for the Pocket AMP board.

Runs each available scenario twice with identical inputs and asserts
byte-identical outputs: the emulator report (stdout+stderr), the WAV,
the LCD snapshot BMP and, where the run dumps it, the flash image.
Any difference is a determinism bug (hash-map order, wall clock,
unseeded randomness, thread timing), not a flaky test to re-run.

Scenarios:
  synthetic  always: a zeroed nop-slide image on the Pocket AMP board
             (no firmware needed; proves CLI + snapshot/WAV/flash-out
             determinism and gives a boot-smoke wall time)
  stock      $STOCK_FWSC: official package, panel + DI + USB data +
             BLE peer combined (the widest surface in one run)
  flipside   $FLIPSIDE_BIN: bare app.bin, panel nav + DI

Firmware binaries are validation-only and never committed; unset env
vars SKIP their scenario unless --require. Wall times are printed for
the boot smoke (this VM is small and shared: compare shapes, not
absolute numbers, across machines).

    STOCK_FWSC=/path/Pocket_AMP.fwsc FLIPSIDE_BIN=/path/flipside.bin \
        python3 tools/determinism-check.py [--require]
"""
import argparse, hashlib, os, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def sha(data):
    return hashlib.sha256(data).hexdigest()[:16]


def run_once(emu, argv, workdir):
    """One run in a fresh folder; returns (rc, {name: sha256}, wall_s)."""
    os.makedirs(os.path.join(workdir, "work"), exist_ok=True)
    t0 = time.monotonic()
    r = subprocess.run([emu] + argv, cwd=workdir, capture_output=True,
                       timeout=int(os.environ.get("DETERMINISM_TIMEOUT", "600")))
    wall = time.monotonic() - t0
    out = {"report": sha(r.stdout + r.stderr)}
    for name in ("out.wav", "flash.bin"):
        p = os.path.join(workdir, name)
        out[name] = sha(open(p, "rb").read()) if os.path.exists(p) else None
    snaps = sorted(os.listdir(os.path.join(workdir, "work")))
    out["snaps"] = {s: sha(open(os.path.join(workdir, "work", s), "rb").read())
                    for s in snaps}
    return r.returncode, out, wall


def scenario(emu, name, argv):
    results = []
    for _ in range(2):
        with tempfile.TemporaryDirectory(prefix=f"determinism-{name}-") as d:
            results.append(run_once(emu, argv, d))
    (rc1, out1, wall1), (rc2, out2, wall2) = results
    errs = []
    if rc1 != rc2:
        errs.append(f"exit codes differ: {rc1} vs {rc2}")
    if out1 != out2:
        for k in out1:
            if out1[k] != out2[k]:
                errs.append(f"{k} differs: {out1[k]} vs {out2[k]}")
    if errs:
        print(f"FAIL {name}: " + "; ".join(errs))
        return False
    print(f"PASS {name}: report={out1['report']} wav={out1['out.wav']} "
          f"flash={out1['flash.bin']} snaps={out1['snaps']} "
          f"identical x2, wall {wall1:.2f}s/{wall2:.2f}s")
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--require", action="store_true",
                    help="fail instead of skip when firmware unset")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    args = ap.parse_args()
    emu = os.path.abspath(args.emu)
    if not os.path.exists(emu):
        print(f"FAIL: {emu} not built (cargo build --release -p fm1-emu)")
        return 1
    ok = True

    with tempfile.TemporaryDirectory(prefix="determinism-synth-") as d:
        img = os.path.join(d, "zeros.bin")
        open(img, "wb").write(b"\0" * (0x120 + 512 * 1024))
        ok &= scenario(emu, "synthetic", [
            "--fast", "--bin", img, "--board", "pocketamp",
            "--entry", "02000120", "--steps", "100000", "--snap", "0",
            "--wav", "out.wav", "--flash-out", "flash.bin"])

    stock = os.environ.get("STOCK_FWSC", "")
    if stock and os.path.exists(stock):
        ok &= scenario(emu, "stock", [
            "--fast", "--fwsc", os.path.abspath(stock), "--ms", "4000",
            "--snap", "1900,3900", "--wav", "out.wav",
            "--flash-out", "flash.bin", "--usb-data",
            # 60 ms PH8 tap (bare tap = 150 ms HOME long-press)
            "--keys", "1000:PA3,1300:di:440,2000-2060:PH8",
            "--ble-peer", "2200:connect,2400:midi:903c64,"
                          "2600:midi:803c00,3000:disconnect"])
    else:
        print("SKIP stock: $STOCK_FWSC unset/missing")
        ok &= not args.require

    flipside = os.environ.get("FLIPSIDE_BIN", "")
    if flipside and os.path.exists(flipside):
        with tempfile.TemporaryDirectory(prefix="determinism-flip-") as d:
            img = os.path.join(d, "xip.bin")
            open(img, "wb").write(b"\0" * 0x120 + open(flipside, "rb").read())
            ok &= scenario(emu, "flipside", [
                "--fast", "--bin", img, "--board", "pocketamp",
                "--entry", "02000120", "--ms", "3000", "--snap", "2900",
                "--wav", "out.wav", "--flash-out", "flash.bin",
                "--keys", "800:PA3,1000:di:440"])
    else:
        print("SKIP flipside: $FLIPSIDE_BIN unset/missing")
        ok &= not args.require

    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
