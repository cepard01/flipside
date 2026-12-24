#!/usr/bin/env python3
"""Full FLIPSIDE test matrix (block F).

One command, honest summary: every stage reports PASS / FAIL /
SKIP (with the reason) and its wall time. A missing toolchain is
a SKIP, never a silent pass; any FAIL makes the exit code 1.

Stages (default = full):
  host-test    make WERROR=1 test
               (all host suites incl. preset/UI audit, panel
               parity, fwsc + flash-plan python tests, DI render
               determinism, live-mock)
  sanitize     make WERROR=1 test-sanitize  (ASan+UBSan suites)
  invariants   make invariants              (base mechanical gates)
  analyze      make analyze                 (cppcheck/-fanalyzer)
  cross        make cross                   (pi32v2; SKIP when no
               JieLi toolchain is found)
  emulator     cargo test in ../emulator    (SKIP when no cargo)

Usage:
  python3 tools/test_matrix.py [--quick] [--only a,b] [--timeout S]

--quick runs host-test + invariants only.
Logs: build/test-matrix/<stage>.log (full output per stage).
License: GPL-3.0-only.
"""

import argparse
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

FW = Path(__file__).resolve().parent.parent
LOG_DIR = FW / "build" / "test-matrix"


def find_jieli() -> Path | None:
    for cand in (os.environ.get("JIELI_ROOT"), "/opt/jieli",
                 str(Path.home() / "workspace/toolchains/jieli")):
        if cand and (Path(cand) / "pi32v2/bin/clang").exists():
            return Path(cand)
    return None


def run_stage(name, cmd, cwd, env=None, timeout=1800):
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    log = LOG_DIR / f"{name}.log"
    start = time.monotonic()
    try:
        with log.open("w") as fh:
            fh.write(f"$ {' '.join(cmd)}  (cwd={cwd})\n")
            fh.flush()
            proc = subprocess.run(cmd, cwd=cwd, env=env, stdout=fh,
                                  stderr=subprocess.STDOUT,
                                  timeout=timeout)
        rc = proc.returncode
    except subprocess.TimeoutExpired:
        rc = -1
        with log.open("a") as fh:
            fh.write(f"\nTIMEOUT after {timeout}s\n")
    dur = time.monotonic() - start
    status = "PASS" if rc == 0 else "FAIL"
    print(f"[{status}] {name:<12} {dur:6.1f}s  log={log}")
    if rc != 0:
        tail = log.read_text(errors="replace").splitlines()[-15:]
        for line in tail:
            print(f"    {line}")
    return status


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--quick", action="store_true",
                    help="host-test + invariants only")
    ap.add_argument("--only", default="",
                    help="comma list of stages to run")
    ap.add_argument("--timeout", type=int, default=1800,
                    help="per-stage timeout seconds")
    args = ap.parse_args()

    jieli = find_jieli()
    cargo = shutil.which("cargo")
    env = dict(os.environ)
    if jieli:
        env["JIELI_ROOT"] = str(jieli)

    stages = [
        ("host-test", ["make", "WERROR=1", "test"], FW, env, None),
        ("sanitize", ["make", "WERROR=1", "test-sanitize"], FW, env, None),
        ("invariants", ["make", "invariants"], FW, env, None),
        ("analyze", ["make", "analyze"], FW, env, None),
        ("cross", ["make", "WERROR=1", "cross"], FW, env,
         None if jieli else "no JieLi toolchain "
         "(set JIELI_ROOT or install /opt/jieli)"),
        ("emulator", ["cargo", "test", "--release"], FW.parent / "emulator",
         env, None if cargo else "no cargo on PATH"),
    ]
    if args.quick:
        stages = [s for s in stages if s[0] in ("host-test", "invariants")]
    if args.only:
        want = {x.strip() for x in args.only.split(",") if x.strip()}
        stages = [s for s in stages if s[0] in want]
        if not stages:
            print(f"no stages match --only {args.only!r}")
            return 2

    print(f"FLIPSIDE test matrix: {len(stages)} stage(s), "
          f"jieli={jieli or 'none'}, cargo={cargo or 'none'}")
    results = {}
    for name, cmd, cwd, senv, skip in stages:
        if skip:
            print(f"[SKIP] {name:<12} {skip}")
            results[name] = "SKIP"
        else:
            results[name] = run_stage(name, cmd, cwd, senv, args.timeout)

    failed = [n for n, r in results.items() if r == "FAIL"]
    skipped = [n for n, r in results.items() if r == "SKIP"]
    print("matrix: " + ", ".join(f"{n}={r}" for n, r in results.items()))
    if failed:
        print(f"MATRIX FAIL: {', '.join(failed)}")
        return 1
    print("MATRIX PASS" + (f" (skipped: {', '.join(skipped)})"
                           if skipped else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
