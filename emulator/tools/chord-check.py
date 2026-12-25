#!/usr/bin/env python3
"""FLIPSIDE save-chord timing characterization (LEFT+RIGHT = PA1+PA3).

The firmware (read-only here; this tool never edits it) saves a preset
on the PA1+PA3 chord only in CHAIN/PARAM, latched until both pins are
released, and a chord already held on another screen arms nothing.
Its HAL scans the panel from TIMER1 at 1 ms with a 3-sample
debounce and latched press edges (hal/hal_jieli.c panel_sample),
so bounce trains are filtered before the chord logic and a short
hold between renders still registers. This probe measures where the
save lands as skew, hold time, bounce and starting screen vary.

Observable: the preset bank (flash 0x65000..0xa5000) in the
--flash-out chip image, diffed against a no-keys baseline run (the
bank header FLBH is already written at boot, so its mere presence
proves nothing), plus the report's flash-op count.

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/chord-check.py [--require]

Observed 2026-12-23 (addendum 5), updated 2026-12-24 for the
TIMER1 panel scan, pinned below: in CHAIN the chord
saves with bounce on either/both pins, with press skew up to 300 ms
either order, and from a 5 ms hold up (1-2 ms is under the
3-sample debounce and is missed; before the scan, <=20 ms could
fall between main-loop samples). In HOME
it never saves, clean or bounced -- the addendum-4 "bounce chord
does not save" was a HOME chord, not a bounce effect. A chord held
while entering CHAIN arms nothing until released and re-pressed.
A mismatch is a firmware behavior change to review, not
automatically a model bug.
"""
import argparse, functools, os, re, subprocess, sys, tempfile

print = functools.partial(print, flush=True)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MS = 3200
# Explicit 60 ms HOME tap: a bare --keys tap is 150 ms, perceived
# as a HOME long-press in CHAIN (save dialog, navigation stalls;
# measured 2026-12-25, see morph-check.py / tools-check.py).
CHAIN = "800-860:PH8"  # HOME -> CHAIN, where the chord saves


def chord(t0, hold=400, skew=0, first="PA1", bounce=()):
    second = "PA3" if first == "PA1" else "PA1"
    out = []
    for pin, t in ((first, t0), (second, t0 + skew)):
        b = ":bounce" if pin in bounce else ""
        out.append(f"{t}-{t0 + hold}:{pin}{b}")
    return ",".join(out)


CASES = [
    # (name, keys, expect_save)
    ("clean-sim-400", f"{CHAIN},{chord(1200)}", True),
    ("bounce-sim-400", f"{CHAIN},{chord(1200, bounce=('PA1', 'PA3'))}", True),
    ("bounce-left-400", f"{CHAIN},{chord(1200, bounce=('PA1',))}", True),
    ("bounce-right-400", f"{CHAIN},{chord(1200, bounce=('PA3',))}", True),
    ("bounce-sim-1500", f"{CHAIN},{chord(1200, hold=1500, bounce=('PA1', 'PA3'))}", True),
]
for skew in (1, 5, 20, 100, 300):
    CASES.append((f"skew-left-first-{skew}ms",
                  f"{CHAIN},{chord(1200, hold=800, skew=skew)}", True))
for skew in (20, 100):
    CASES.append((f"skew-right-first-{skew}ms",
                  f"{CHAIN},{chord(1200, hold=800, skew=skew, first='PA3')}", True))
for hold in (1, 2, 5, 10, 20, 25, 30, 35, 40, 45, 50):
    # 1 ms panel scan + 3-sample debounce + latched edges:
    # 1-2 ms holds are filtered, >=5 ms saves
    CASES.append((f"clean-sim-hold-{hold}ms",
                  f"{CHAIN},{chord(1200, hold=hold)}", hold >= 5))
for phase in (0, 7, 13, 21):
    CASES.append((f"clean-sim-hold-30ms-phase{phase}",
                  f"{CHAIN},{chord(1200 + phase, hold=30)}", True))
CASES += [
    ("home-chord-clean", chord(1200), False),
    ("home-chord-bounce", chord(1200, bounce=("PA1", "PA3")), False),
    # chord held while entering CHAIN arms nothing; released and
    # pressed again in CHAIN it saves
    ("held-entering-then-repress",
     f"{chord(1000, hold=1000)},1400-1460:PH8,{chord(2300)}", True),
    ("held-entering-only", f"{chord(1000, hold=1000)},1400-1460:PH8", False),
]


def run_case(emu, xip, keys):
    with tempfile.TemporaryDirectory(prefix="chord-") as d:
        os.makedirs(os.path.join(d, "work"))
        r = subprocess.run(
            [emu, "--fast", "--bin", xip, "--board", "pocketamp",
             "--entry", "02000120", "--ms", str(MS), "--keys", keys,
             "--flash-out", "flash.bin"],
            cwd=d, capture_output=True, timeout=600)
        report = (r.stdout + r.stderr).decode(errors="replace")
        flash = open(os.path.join(d, "flash.bin"), "rb").read()
    ops = re.search(r"flash ops=(\d+)", report)
    return (r.returncode, flash[0x65000:0xa5000],
            int(ops.group(1)) if ops else -1, report)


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
        _, baseline, base_ops, _ = run_case(emu, xip, "3000:PH9")
        print(f"baseline (no chord): flash_ops={base_ops}")
        for name, keys, expect in CASES:
            rc, bank, ops, report = run_case(emu, xip, keys)
            saved = bank != baseline
            errs = []
            if rc != 0:
                errs.append(f"exit {rc}")
            if "display_on=true" not in report:
                errs.append("display off")
            if expect is not None and saved != expect:
                errs.append(f"saved={saved} expected={expect}")
            print(f"{'FAIL' if errs else 'PASS'} {name}: "
                  f"saved={saved} flash_ops={ops}"
                  + (f" ERR {'; '.join(errs)}" if errs else ""))
            ok &= not errs
    finally:
        os.remove(xip)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
