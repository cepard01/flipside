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
  editor       node --test ../editor/tests  (SKIP without node)
  sanitize     make WERROR=1 test-sanitize  (ASan+UBSan suites)
  invariants   make invariants              (base mechanical gates)
  analyze      make analyze                 (cppcheck/-fanalyzer)
  cross        make cross                   (pi32v2; SKIP when no
               JieLi toolchain is found)
  emulator     cargo test in ../emulator    (SKIP when no cargo)
  chip-prep    make WERROR=1 cross + cargo build --release
               -p fm1-emu (build only -- cargo test stays in the
               emulator stage; incremental no-op when cross /
               emulator already ran, and what makes --only chip
               standalone)
  chip-realtime  ../emulator/tools/realtime-check.py
  chip-morph     ../emulator/tools/morph-check.py --require
  chip-switch    ../emulator/tools/switch-stress-check.py --require
  chip-tools     ../emulator/tools/tools-check.py
  chip-usb       ../emulator/tools/flipside-usb-check.py
  chip-usb-audio ../emulator/tools/flipside-usb-audio-check.py
  chip-nam       ../emulator/tools/nam-check.py --require
  chip-chord     ../emulator/tools/chord-check.py --require
  chip-roundtrip ../emulator/tools/roundtrip-check.py --require

The chip-* checks run the cross-built flipside.bin on the fm1-emu
chip emulator (env FLIPSIDE_BIN / FM1_EMU, which all nine scripts
accept; morph/switch/nam/chord/roundtrip also get --require so a
missing bin fails instead of self-skipping, and usb/usb-audio/
realtime/tools fail on a missing bin by themselves). They need BOTH toolchains -- JieLi to
build a fresh flipside.bin and cargo to build a fresh fm1-emu --
and SKIP naming whichever is missing; a stale bin/emu left on
disk is never silently tested. If chip-prep fails, the checks
SKIP rather than run against whatever binary was already there.
Each check is minutes of emulated time, so they are separate
stages with their own timeouts and are not in --quick.

Usage:
  python3 tools/test_matrix.py [--quick] [--only a,b] [--timeout S]

--quick runs host-test + invariants only.
--only chip runs chip-prep + all nine chip checks; naming any
single chip-* check auto-adds chip-prep before it.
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
EMU = FW.parent / "emulator"
LOG_DIR = FW / "build" / "test-matrix"
CHIP_CHECKS = ("chip-realtime", "chip-morph", "chip-switch",
               "chip-tools", "chip-usb", "chip-usb-audio",
               "chip-nam", "chip-chord", "chip-roundtrip")


def find_jieli() -> Path | None:
    for cand in (os.environ.get("JIELI_ROOT"), "/opt/jieli",
                 str(Path.home() / "workspace/toolchains/jieli")):
        if cand and (Path(cand) / "pi32v2/bin/clang").exists():
            return Path(cand)
    return None


def find_cargo():
    """(cargo_path, env_updates) or (None, {}).

    Probes PATH, ~/.cargo/bin, and the documented
    ~/workspace/toolchains/rust install (emulator/POCKETAMP.md),
    whose rustup shims only work with CARGO_HOME/RUSTUP_HOME set.
    """
    cand = shutil.which("cargo")
    if cand:
        return Path(cand), {}
    cand = Path.home() / ".cargo/bin/cargo"
    if cand.exists():
        return cand, {}
    root = Path.home() / "workspace/toolchains/rust"
    cand = root / "cargo/bin/cargo"
    if cand.exists():
        return cand, {"CARGO_HOME": str(root / "cargo"),
                      "RUSTUP_HOME": str(root / "rustup")}
    return None, {}


def run_stage(name, commands, env=None, timeout=1800):
    """Run (cmd, cwd) pairs in order into one log; stop at the
    first failure. Timeout is the stage's total budget."""
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    log = LOG_DIR / f"{name}.log"
    start = time.monotonic()
    rc = 0
    with log.open("w") as fh:
        for cmd, cwd in commands:
            fh.write(f"$ {' '.join(cmd)}  (cwd={cwd})\n")
            fh.flush()
            remaining = timeout - (time.monotonic() - start)
            if remaining <= 0:
                fh.write(f"\nTIMEOUT after {timeout}s\n")
                rc = -1
                break
            try:
                proc = subprocess.run(cmd, cwd=cwd, env=env,
                                      stdout=fh,
                                      stderr=subprocess.STDOUT,
                                      timeout=remaining)
                rc = proc.returncode
            except subprocess.TimeoutExpired:
                fh.write(f"\nTIMEOUT after {timeout}s\n")
                rc = -1
            if rc != 0:
                break
    dur = time.monotonic() - start
    status = "PASS" if rc == 0 else "FAIL"
    print(f"[{status}] {name:<14} {dur:6.1f}s  log={log}")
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
                    help="comma list of stages to run "
                         "('chip' = chip-prep + all chip checks)")
    ap.add_argument("--timeout", type=int, default=1800,
                    help="per-stage timeout seconds")
    args = ap.parse_args()

    jieli = find_jieli()
    cargo, cargo_env = find_cargo()
    node = shutil.which("node")
    env = dict(os.environ)
    if jieli:
        env["JIELI_ROOT"] = str(jieli)
    if cargo:
        for key, val in cargo_env.items():
            env.setdefault(key, val)
        # rustup shims (rustc) live next to cargo
        env["PATH"] = f"{cargo.parent}:{env.get('PATH', '')}"

    jieli_skip = ("no JieLi toolchain "
                  "(set JIELI_ROOT or install /opt/jieli)")
    cargo_skip = ("no cargo (PATH, ~/.cargo/bin, or "
                  "~/workspace/toolchains/rust)")
    chip_missing = []
    if not jieli:
        chip_missing.append(jieli_skip)
    if not cargo:
        chip_missing.append(cargo_skip)
    chip_skip = "; ".join(chip_missing) or None
    chip_env = dict(env,
                    FLIPSIDE_BIN=str(FW / "build/flipside.bin"),
                    FM1_EMU=str(EMU / "target/release/fm1-emu"))

    def chip_check(script, *extra):
        return [([sys.executable, str(EMU / "tools" / script),
                  *extra], EMU)]

    stages = [
        ("host-test", [(["make", "WERROR=1", "test"], FW)], env, None),
        ("editor", [(["node", "--test",
                      "editor/tests/editor.test.mjs"], FW.parent)],
         env, None if node else "no node on PATH"),
        ("sanitize", [(["make", "WERROR=1", "test-sanitize"], FW)],
         env, None),
        ("invariants", [(["make", "invariants"], FW)], env, None),
        ("analyze", [(["make", "analyze"], FW)], env, None),
        ("cross", [(["make", "WERROR=1", "cross"], FW)], env,
         None if jieli else jieli_skip),
        ("emulator", [([str(cargo or "cargo"), "test", "--release"],
                       EMU)], env, None if cargo else cargo_skip),
        ("chip-prep",
         [(["make", "WERROR=1", "cross"], FW),
          ([str(cargo or "cargo"), "build", "--release",
            "-p", "fm1-emu"], EMU)],
         env, chip_skip),
        ("chip-realtime", chip_check("realtime-check.py"),
         chip_env, chip_skip),
        ("chip-morph", chip_check("morph-check.py", "--require"),
         chip_env, chip_skip),
        ("chip-switch",
         chip_check("switch-stress-check.py", "--require"),
         chip_env, chip_skip),
        ("chip-tools", chip_check("tools-check.py"),
         chip_env, chip_skip),
        ("chip-usb", chip_check("flipside-usb-check.py"),
         chip_env, chip_skip),
        ("chip-usb-audio",
         chip_check("flipside-usb-audio-check.py"),
         chip_env, chip_skip),
        ("chip-nam", chip_check("nam-check.py", "--require"),
         chip_env, chip_skip),
        ("chip-chord", chip_check("chord-check.py", "--require"),
         chip_env, chip_skip),
        ("chip-roundtrip",
         chip_check("roundtrip-check.py", "--require"),
         chip_env, chip_skip),
    ]
    if args.quick:
        stages = [s for s in stages if s[0] in ("host-test", "invariants")]
    if args.only:
        want = {x.strip() for x in args.only.split(",") if x.strip()}
        if "chip" in want:
            want.discard("chip")
            want.update(CHIP_CHECKS)
        unknown = want - {s[0] for s in stages}
        if unknown:
            print(f"unknown stage(s) {sorted(unknown)}; valid: "
                  + ", ".join([s[0] for s in stages] + ["chip"]))
            return 2
        if want & set(CHIP_CHECKS):
            want.add("chip-prep")
        stages = [s for s in stages if s[0] in want]

    print(f"FLIPSIDE test matrix: {len(stages)} stage(s), "
          f"jieli={jieli or 'none'}, cargo={cargo or 'none'}, "
          f"node={node or 'none'}")
    results = {}
    for name, commands, senv, skip in stages:
        if not skip and name in CHIP_CHECKS \
                and results.get("chip-prep") == "FAIL":
            skip = ("chip-prep failed (no fresh flipside.bin/"
                    "fm1-emu; not testing a stale binary)")
        if skip:
            print(f"[SKIP] {name:<14} {skip}")
            results[name] = "SKIP"
        else:
            results[name] = run_stage(name, commands, senv,
                                      args.timeout)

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
