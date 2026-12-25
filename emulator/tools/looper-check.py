#!/usr/bin/env python3
"""FLIPSIDE looper chip-path real-time check (block 2).

One run: HOME x4 (PH8) reaches LOOPER, DI 440 Hz in, PUSH
(PH6) records ~1.2 s, PUSH closes to PLAY, PUSH overdub,
PUSH back to PLAY, DI silenced -- the WAV tail must still
carry the loop while audio halves keep real-time pace (the
overdub + playback + decimation FIR path is where an overrun
would starve halves) and LCD frames keep flowing. LOOPER
screen snapshots before recording and during playback must
differ (state/chips render on the chip path).

Quantize/undo/mode semantics are pinned sample-exact by the
host suite (firmware/tests/flip_looper_test.c); this run
proves the cross-compiled chip path survives them in real
time. Hardware remains UNVERIFIED (nothing flashed).

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/looper-check.py
"""
import os, re, struct, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MS = 9000
# 64-frame halves at 44117.6 Hz = 6201 halves / 9000 ms steady
# state, minus the ~320-half boot offset allowance used by
# realtime-check.py / tools-check.py.
HALVES_FLOOR = 5800
FRAMES_FLOOR = 30
TAIL_PEAK_FLOOR = 500
# Explicit 60 ms HOME taps: a bare 150 ms tap reads as a HOME
# long-press in CHAIN (save dialog) and navigation stalls there,
# so the run never reached LOOPER (measured 2026-12-25).
KEYS = ("800-860:PH8,1100-1160:PH8,1400-1460:PH8,1700-1760:PH8,"
        "2000:di:440,2300:PH6,3500:PH6,3800:PH6,5000:PH6,"
        "5300:di:0x0")
SNAPS = [(1900, "looper-empty"), (5600, "looper-play")]


def main():
    emu = os.path.abspath(os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    fw = os.environ.get("FLIPSIDE_BIN", "")
    if not os.path.exists(emu) or not os.path.exists(fw):
        print("FAIL: emulator or $FLIPSIDE_BIN missing")
        return 1
    fd, xip = tempfile.mkstemp(suffix="-xip.bin")
    with os.fdopen(fd, "wb") as fh:
        fh.write(b"\0" * 0x120 + open(fw, "rb").read())
    try:
        with tempfile.TemporaryDirectory(prefix="looper-") as d:
            os.makedirs(os.path.join(d, "work"))
            wav = os.path.join(d, "out.wav")
            r = subprocess.run(
                [emu, "--fast", "--ms", str(MS), "--keys", KEYS,
                 "--snap", ",".join(str(ms) for ms, _ in SNAPS),
                 "--wav", wav, "--bin", xip, "--board", "pocketamp",
                 "--entry", "02000120"],
                cwd=d, capture_output=True, timeout=900)
            report = (r.stdout + r.stderr).decode(errors="replace")
            snaps = {}
            for ms, label in SNAPS:
                p = os.path.join(d, "work", f"lcd_{ms}.bmp")
                snaps[label] = open(p, "rb").read() \
                    if os.path.exists(p) else b""
            data = open(wav, "rb").read() if os.path.exists(wav) else b""
    finally:
        os.remove(xip)
    samples = struct.unpack_from(f"<{(len(data) - 44) // 2}h", data, 44) \
        if len(data) > 44 else ()
    tail = samples[2 * len(samples) // 3:]
    tail_peak = max((abs(s) for s in tail), default=0)
    m = re.search(r"(\d+) audio halves", report)
    halves = int(m.group(1)) if m else 0
    m = re.search(r"lcd frames=(\d+)", report)
    frames = int(m.group(1)) if m else 0
    snap_ok = bool(snaps["looper-empty"]) and \
        snaps["looper-empty"] != snaps["looper-play"]
    good = (halves >= HALVES_FLOOR and frames >= FRAMES_FLOOR
            and tail_peak >= TAIL_PEAK_FLOOR and snap_ok)
    print(f"{'PASS' if good else 'FAIL'} looper rec/play/overdub: "
          f"{halves} halves/{MS} ms (floor {HALVES_FLOOR}), "
          f"{frames} lcd frames, wav tail peak {tail_peak}, "
          f"snapshots {'differ' if snap_ok else 'SAME/missing'}")
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
