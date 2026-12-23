#!/usr/bin/env python3
"""FLIPSIDE tuner + metronome + looper check on the chip path.

Tuner: HOME x2 (PH8) reaches TUNER, DI 440 Hz in; the screen must
stay alive (LCD frames), audio halves keep real-time pace, and the
WAV stays audible (mute off by default). Pitch accuracy itself is
pinned by the host suite (tests/flip_test.c: 82/110/196/440/452 Hz
note+cents); this run proves the chip path survives capture+poll.

Metronome: HOME x3 reaches METRO with no DI; the WAV must contain
the click (peak from the accent) while halves keep pace -- click
audio exists only if flip_tools mixes it in the ISR.

Looper: HOME x4 reaches LOOPER, PUSH (PH6) records 1 s of DI
440 Hz, PUSH closes to PLAY, DI silenced -- the WAV tail must
still carry the loop while halves keep pace.

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/tools-check.py
"""
import os, re, struct, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MS = 6000
HALVES_FLOOR = 3814  # same floor as realtime-check.py


def run(emu, xip, keys):
    with tempfile.TemporaryDirectory(prefix="tools-") as d:
        wav = os.path.join(d, "out.wav")
        r = subprocess.run(
            [emu, "--fast", "--ms", str(MS), "--keys", keys,
             "--wav", wav, "--bin", xip, "--board", "pocketamp",
             "--entry", "02000120"],
            capture_output=True, timeout=600)
        report = (r.stdout + r.stderr).decode(errors="replace")
        data = open(wav, "rb").read()
    samples = struct.unpack_from(f"<{(len(data) - 44) // 2}h", data, 44)
    peak = max((abs(s) for s in samples), default=0)
    tail = samples[len(samples) // 2:]
    tail_peak = max((abs(s) for s in tail), default=0)
    halves = int(re.search(r"(\d+) audio halves", report).group(1))
    frames = int(re.search(r"lcd frames=(\d+)", report).group(1))
    return halves, frames, peak, tail_peak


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
    ok = True
    try:
        h, f, p, _t = run(emu, xip, "800:PH8,1100:PH8,1400:di:440")
        good = h >= HALVES_FLOOR and f >= 30 and p >= 500
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} tuner DI440: {h} halves, "
              f"{f} lcd frames, wav peak {p}")
        h, f, p, _t = run(emu, xip, "800:PH8,1100:PH8,1400:PH8")
        good = h >= HALVES_FLOOR and f >= 30 and p >= 4000
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} metronome click: {h} halves, "
              f"{f} lcd frames, wav peak {p}")
        # LOOPER: HOME x4, PUSH rec with DI, PUSH play, DI off.
        # Keys are ms from boot; loop records ~1.2 s, then the
        # second half of the WAV is loop-only over silence.
        h, f, p, t = run(emu, xip,
                         "800:PH8,1100:PH8,1400:PH8,1700:PH8,"
                         "2000:di:440,2300:PH6,3500:PH6,3800:di:0x0")
        good = h >= HALVES_FLOOR and f >= 30 and t >= 500
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} looper DI440 loop: "
              f"{h} halves, {f} lcd frames, wav tail peak {t}")
    finally:
        os.remove(xip)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
