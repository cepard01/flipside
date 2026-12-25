#!/usr/bin/env python3
"""FLIPSIDE NAM A2-Lite dedicated-mode chip-path check.

One run: DI 440 Hz in, HOME x13 (HOME -> CHAIN -> TUNER ->
METRO -> LOOPER -> SCENE -> SETTINGS -> STAGE -> PRESETS ->
GLOBAL EQ -> SETLIST -> CONNECT -> SYSTEM -> NAM), PUSH
(PH6) on the NAM screen loads the synthetic test model and
switches dedicated mode on (chain/morph/looper bypassed,
history over the looper arena). Asserts:

  frame  NAM screen snapshot before/after PUSH differs;
  WAV    the dedicated tail is audible (peak/RMS floors);
  log    audio halves keep real-time pace for the whole run
         (the NAM tail is where an overrun would starve
         halves: 1,731 MAC/sample at 44,118 Hz), LCD frames
         flowing, no unknown MMIO.

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/nam-check.py [--require]
"""
import argparse
import hashlib
import io
import math
import os
import re
import struct
import subprocess
import sys
import tempfile
import wave

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MS = 12000
# HOME taps every 500 ms from 1000 ms: 13 taps land on NAM at
# 7000 ms; PUSH at 7600 ms enables synthetic dedicated mode.
# Explicit 60 ms taps: a bare 150 ms tap reads as a HOME
# long-press in CHAIN (save dialog) and navigation stalls there,
# so the run never reached NAM (measured 2026-12-25).
KEYS = ("700:di:440," +
        ",".join(f"{1000 + 500 * i}-{1060 + 500 * i}:PH8"
                 for i in range(13)) +
        ",7600:PH6")
SNAPS = [(7400, "nam-off"), (9000, "nam-on")]
# 12000 ms at 64-frame halves / 44117.6 Hz = 8268 halves steady
# state. Measured 2026-12-24: 7829 halves (deficit 439 =
# ~220 boot offset + ~220 one-time at the first synthetic
# load; the deficit is identical at 12/18/24 s and on
# on-off-on, so steady-state NAM keeps real-time pace and the
# one-time cost is first-touch of the load path in the
# emulator cycle model). Floor 7600 catches a steady overrun
# (which would starve a large share of the 4.4 s tail) while
# leaving margin for that one-time cost.
HALVES_FLOOR = 7600
FRAMES_FLOOR = 30
PEAK_FLOOR = 500
RMS_FLOOR = 200


def run_once(emu, xip):
    with tempfile.TemporaryDirectory(prefix="nam-") as d:
        os.makedirs(os.path.join(d, "work"))
        wav = os.path.join(d, "out.wav")
        r = subprocess.run(
            [emu, "--fast", "--bin", xip, "--board", "pocketamp",
             "--entry", "02000120", "--ms", str(MS),
             "--keys", KEYS,
             "--snap", ",".join(str(ms) for ms, _ in SNAPS),
             "--wav", wav],
            cwd=d, capture_output=True, timeout=900)
        report = (r.stdout + r.stderr).decode(errors="replace")
        snaps = {}
        for ms, label in SNAPS:
            p = os.path.join(d, "work", f"lcd_{ms}.bmp")
            snaps[label] = open(p, "rb").read() \
                if os.path.exists(p) else b""
        wav_bytes = open(wav, "rb").read() \
            if os.path.exists(wav) else b""
    return r.returncode, report, snaps, wav_bytes


def wav_tail_stats(wav_bytes):
    if not wav_bytes:
        return 0, 0.0
    with wave.open(io.BytesIO(wav_bytes)) as w:
        sr, n = w.getframerate(), w.getnframes()
        samples = struct.unpack(f"<{n * w.getnchannels()}h",
                                w.readframes(n))
    mono = samples[::2]
    tail = mono[int(9.0 * sr):int(11.5 * sr)]
    if not tail:
        return 0, 0.0
    peak = max(abs(s) for s in tail)
    rms = math.sqrt(sum(s * s for s in tail) / len(tail))
    return peak, rms


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--require", action="store_true")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release",
                               "fm1-emu")))
    args = ap.parse_args()
    emu = os.path.abspath(args.emu)
    fw = os.environ.get("FLIPSIDE_BIN", "")
    if not fw or not os.path.exists(fw):
        print("SKIP flipside: $FLIPSIDE_BIN unset/missing")
        return 1 if args.require else 0
    if not os.path.exists(emu):
        print(f"FAIL: {emu} not built")
        return 1
    fd, xip = tempfile.mkstemp(suffix="-xip.bin")
    with os.fdopen(fd, "wb") as fh:
        fh.write(b"\0" * 0x120 + open(fw, "rb").read())
    try:
        rc, report, snaps, wav_bytes = run_once(emu, xip)
    finally:
        os.remove(xip)
    errs = []
    if rc != 0:
        errs.append(f"exit {rc}")
    if "display_on=true" not in report:
        errs.append("display off")
    halves = re.search(r"(\d+) audio halves", report)
    frames = re.search(r"lcd frames=(\d+)", report)
    if not halves or int(halves.group(1)) < HALVES_FLOOR:
        errs.append(f"audio halves "
                    f"{halves.group(1) if halves else '?'} "
                    f"(floor {HALVES_FLOOR})")
    if not frames or int(frames.group(1)) < FRAMES_FLOOR:
        errs.append(f"lcd frames "
                    f"{frames.group(1) if frames else '?'}")
    mmio = re.search(r"(\d+) unknown MMIO", report)
    if mmio and int(mmio.group(1)) > 0:
        errs.append(f"unknown MMIO {mmio.group(1)}")
    hashes = {label: hashlib.sha256(snaps[label]).hexdigest()[:12]
              for _, label in SNAPS}
    if not snaps["nam-off"] or not snaps["nam-on"] or \
            hashes["nam-off"] == hashes["nam-on"]:
        errs.append(f"NAM screen did not change on PUSH {hashes}")
    peak, rms = wav_tail_stats(wav_bytes)
    if peak < PEAK_FLOOR or rms < RMS_FLOOR:
        errs.append(f"dedicated tail inaudible peak={peak} "
                    f"rms={rms:.0f}")
    print(f"{'FAIL' if errs else 'PASS'} nam-dedicated: "
          f"halves={halves.group(1) if halves else '?'}/{MS}ms "
          f"frames={frames.group(1) if frames else '?'} "
          f"snaps={hashes} tail_peak={peak} tail_rms={rms:.0f}" +
          (f" ERR {'; '.join(errs)}" if errs else ""))
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main())
