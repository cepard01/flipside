#!/usr/bin/env python3
"""Boot/panel wall-time profile for the Pocket AMP board.

Runs each available scenario --runs times (default 5) and prints the
median wall time plus the report/WAV hashes, asserting every run is
byte-identical (a perf change that moves output is a bug, not a
speedup). Compare two binaries by running this twice with --emu:

    cargo build --locked --release -p fm1-emu
    cp target/release/fm1-emu /tmp/fm1-emu-before   # before a change
    STOCK_FWSC=... FLIPSIDE_BIN=... python3 tools/perf-check.py --emu /tmp/fm1-emu-before
    STOCK_FWSC=... FLIPSIDE_BIN=... python3 tools/perf-check.py

Absolute numbers are this small shared VM's; interleaved A/B medians
on the same machine are the portable comparison. Firmware binaries
are validation-only and never committed; unset env vars SKIP.
"""
import argparse, hashlib, os, statistics, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def sha(data):
    return hashlib.sha256(data).hexdigest()[:16]


def run_once(emu, argv, workdir):
    os.makedirs(os.path.join(workdir, "work"), exist_ok=True)
    t0 = time.monotonic()
    r = subprocess.run([emu] + argv, cwd=workdir, capture_output=True,
                       timeout=int(os.environ.get("PERF_TIMEOUT", "600")))
    wall = time.monotonic() - t0
    wav = os.path.join(workdir, "out.wav")
    return r.returncode, sha(r.stdout + r.stderr), \
        sha(open(wav, "rb").read()) if os.path.exists(wav) else None, wall


def scenario(emu, name, argv, runs):
    results = []
    for _ in range(runs):
        with tempfile.TemporaryDirectory(prefix=f"perf-{name}-") as d:
            results.append(run_once(emu, argv, d))
    walls = [r[3] for r in results]
    same = len({r[:3] for r in results}) == 1
    print(f"{'PASS' if same else 'FAIL'} {name}: median {statistics.median(walls):.2f}s "
          f"min {min(walls):.2f}s runs {runs} report={results[0][1]} wav={results[0][2]}"
          + ("" if same else f" OUTPUT DIFFERS {results}"))
    return same


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--require", action="store_true",
                    help="fail instead of skip when firmware unset")
    args = ap.parse_args()
    emu = os.path.abspath(args.emu)
    if not os.path.exists(emu):
        print(f"FAIL: {emu} not built (cargo build --release -p fm1-emu)")
        return 1
    ok = True
    with tempfile.TemporaryDirectory(prefix="perf-synth-") as d:
        img = os.path.join(d, "zeros.bin")
        open(img, "wb").write(b"\0" * (0x120 + 512 * 1024))
        ok &= scenario(emu, "synthetic-boot", [
            "--fast", "--bin", img, "--board", "pocketamp",
            "--entry", "02000120", "--steps", "100000",
            "--wav", "out.wav"], args.runs)
    stock = os.environ.get("STOCK_FWSC", "")
    if stock and os.path.exists(stock):
        ok &= scenario(emu, "stock-panel", [
            "--fast", "--fwsc", os.path.abspath(stock), "--ms", "4000",
            # 60 ms PH8 tap (bare tap = 150 ms HOME long-press)
            "--keys", "1000:PA3,1300:di:440,2000-2060:PH8",
            "--wav", "out.wav"], args.runs)
    else:
        print("SKIP stock-panel: $STOCK_FWSC unset/missing")
        ok &= not args.require
    flipside = os.environ.get("FLIPSIDE_BIN", "")
    if flipside and os.path.exists(flipside):
        with tempfile.TemporaryDirectory(prefix="perf-flip-") as d:
            img = os.path.join(d, "xip.bin")
            open(img, "wb").write(b"\0" * 0x120 + open(flipside, "rb").read())
            ok &= scenario(emu, "flipside-panel", [
                "--fast", "--bin", img, "--board", "pocketamp",
                "--entry", "02000120", "--ms", "3000",
                "--keys", "800:PA3,1000:di:440",
                "--wav", "out.wav"], args.runs)
    else:
        print("SKIP flipside-panel: $FLIPSIDE_BIN unset/missing")
        ok &= not args.require
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
