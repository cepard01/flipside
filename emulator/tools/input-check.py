#!/usr/bin/env python3
"""Input fidelity probe per firmware: encoder spin/reversal, chords,
long-press boundaries.

The model (periph.rs): one quadrature state every 2 ms, 4 states per
detent, so a scripted spin is paced at 125 detents/s however large;
a reversal cancels the queued remainder arithmetically. What each
firmware *does* with that is observed here as frame/snapshot change
(the panel is the only headless readout), never asserted beyond
survival + determinism: same script twice, byte-identical report and
snapshots, display on, no unknown MMIO past the known floor.

Cases per firmware (each its own run, ~4.5 s emulated):
  spin-fast     enc0 +60 then -60 (paced 480 ms each way)
  spin-reversal enc0 +40, reversed -40 after 100 ms (mid-queue)
  chord         all six panel pins held together 600 ms
  long-press    PH6 held 100 / 500 / 1500 ms (boundary shape)
  bounce-chord  PA1+PA3 with contact bounce, held 400 ms

    STOCK_FWSC=... ONYX_FWSC=... PENDEL_BIN=... FLIPSIDE_BIN=... \
        python3 tools/input-check.py [--require]
"""
import argparse, functools, hashlib, os, re, subprocess, sys, tempfile

print = functools.partial(print, flush=True)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CASES = [
    ("spin-fast", "1500:enc0:+60,2600:enc0:-60"),
    ("spin-reversal", "1500:enc0:+40,1600:enc0:-40,2600:enc0:+5"),
    ("chord-all", ",".join(f"1500-2100:{p}" for p in
                           ("PA0", "PA1", "PA3", "PH6", "PH8", "PH9"))),
    ("long-press", "1500-1600:PH6,2200-2700:PH6,3300-4800:PH6"),
    ("bounce-chord", "1500-1900:PA1:bounce,1500-1900:PA3:bounce"),
]
MS = 5500
FIRMWARES = [("stock", "STOCK_FWSC", "fwsc", 2), ("onyx", "ONYX_FWSC", "fwsc", 0),
             ("pendel", "PENDEL_BIN", "bin", 0), ("flipside", "FLIPSIDE_BIN", "bin", 0)]


def run_case(emu, kind, path, keys):
    argv = ["--fast", "--ms", str(MS), "--snap", "1400,3000,5400",
            "--keys", keys]
    tmp = None
    if kind == "fwsc":
        argv += ["--fwsc", os.path.abspath(path)]
    else:
        fd, tmp = tempfile.mkstemp(suffix="-xip.bin")
        with os.fdopen(fd, "wb") as fh:
            fh.write(b"\0" * 0x120 + open(path, "rb").read())
        argv += ["--bin", tmp, "--board", "pocketamp", "--entry", "02000120"]
    outs = []
    try:
        for _ in range(2):
            with tempfile.TemporaryDirectory(prefix="input-") as d:
                os.makedirs(os.path.join(d, "work"))
                r = subprocess.run([emu] + argv, cwd=d, capture_output=True,
                                   timeout=600)
                snaps = {}
                for s in sorted(os.listdir(os.path.join(d, "work"))):
                    data = open(os.path.join(d, "work", s), "rb").read()
                    snaps[s] = hashlib.sha256(data).hexdigest()[:12]
                outs.append((r.returncode,
                             (r.stdout + r.stderr).decode(errors="replace"),
                             snaps))
    finally:
        if tmp:
            os.remove(tmp)
    return outs


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--require", action="store_true")
    ap.add_argument("--only", default="")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    args = ap.parse_args()
    emu = os.path.abspath(args.emu)
    if not os.path.exists(emu):
        print(f"FAIL: {emu} not built")
        return 1
    ok = True
    for name, env, kind, mmio_max in FIRMWARES:
        if args.only and name not in args.only.split(","):
            continue
        path = os.environ.get(env, "")
        if not path or not os.path.exists(path):
            print(f"SKIP {name}: ${env} unset/missing")
            ok &= not args.require
            continue
        for case, keys in CASES:
            (rc, report, snaps), (rc2, report2, snaps2) = run_case(
                emu, kind, path, keys)
            errs = []
            if rc != 0 or rc2 != 0:
                errs.append(f"exit {rc}/{rc2}")
            if report != report2 or snaps != snaps2:
                errs.append("nondeterministic x2")
            if "display_on=true" not in report:
                errs.append("display off")
            m = re.search(r"(\d+) unknown MMIO", report)
            if m and int(m.group(1)) > mmio_max:
                errs.append(f"unknown MMIO {m.group(1)}")
            frames = re.search(r"lcd frames=(\d+)", report)
            changed = len(set(snaps.values()))
            print(f"{'FAIL' if errs else 'PASS'} {name}/{case}: "
                  f"frames={frames.group(1) if frames else '?'} "
                  f"distinct-snaps={changed}/{len(snaps)} snaps={list(snaps.values())}"
                  + (f" ERR {'; '.join(errs)}" if errs else ""))
            ok &= not errs
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
