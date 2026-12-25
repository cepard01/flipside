#!/usr/bin/env python3
"""FLIPSIDE chip-path real-time check across the factory presets.

Real-time was first proven on preset 1 (CLEAN) only. The other
factory voicings run the same block graph with different drive
models and mixes, so each one gets its own run: tap RIGHT (PA3)
to the preset, inject DI 440 Hz, run 6000 ms, and assert the
audio half count keeps up with the modeled rate.

Expected steady state: 64-frame halves at 24 MHz/544 =
44117.6 Hz -> 2067 halves per 3000 ms. A cold 6000 ms run
loses the ~320 ms boot offset (~220 halves), so the floor is
4134 - 320 = 3814 halves; the measured CLEAN run lands ~3915.
UI must stay alive too (>= 30 LCD frames; the starved build
managed 3), and the WAV must be audible (peak > 500). Zero
starved halves are asserted too (fm1-emu report): the DMA half
count keeps pace even when the firmware misses refills and the
DMA replays a stale buffer, so the count alone cannot prove
real-time (measured 2026-12-25: morph sweep 1150 starved with
a perfect 7223 halves; see tools/switch-stress-check.py).

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/realtime-check.py
    REALTIME_SAMPLED=1 ...  # + sampled P05/P28/P41/P66/P80 (wet/MOD)
"""
import os, re, struct, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PRESETS = ["CLEAN", "CRUNCH", "HIGH GAIN", "LEAD"]
# Sampled new factory presets (wet + MOD = worst case), selected
# by USB-MIDI program change; USB enumeration costs LCD frames,
# so their frame floor is lower -- halves/peak stay exact.
SAMPLED = [(5, "GLASS LAKE"), (28, "STADIUM"), (41, "CLOUD CHORUS"),
           (66, "THRASH LEAD"), (80, "FLIPSIDE")]
SAMPLED_FRAMES_FLOOR = 25
MS = 6000
HALVES_FLOOR = 3814  # 2*2067 steady minus boot-offset allowance
FRAMES_FLOOR = 30
PEAK_FLOOR = 500


def run_preset(emu, xip, index, program=None):
    taps = [f"{800 + 300 * i}:PA3" for i in range(index)]
    keys = ",".join(taps + ["1700:di:440"])
    extra = (["--usb-midi", f"1000:c0{program - 1:02x}"]
             if program else [])
    with tempfile.TemporaryDirectory(prefix="realtime-") as d:
        wav = os.path.join(d, "out.wav")
        r = subprocess.run(
            [emu, "--fast", "--ms", str(MS), "--keys", keys,
             "--wav", wav, "--bin", xip, "--board", "pocketamp",
             "--entry", "02000120"] + extra,
            capture_output=True, timeout=600)
        report = (r.stdout + r.stderr).decode(errors="replace")
        data = open(wav, "rb").read()
    samples = struct.unpack_from(f"<{(len(data) - 44) // 2}h", data, 44)
    peak = max((abs(s) for s in samples), default=0)
    halves = int(re.search(r"(\d+) audio halves", report).group(1))
    frames = int(re.search(r"lcd frames=(\d+)", report).group(1))
    m = re.search(r"(\d+) starved", report)
    starved = int(m.group(1)) if m else -1
    return halves, frames, peak, starved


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
        for i, name in enumerate(PRESETS):
            halves, frames, peak, starved = run_preset(emu, xip, i)
            good = (halves >= HALVES_FLOOR and frames >= FRAMES_FLOOR
                    and peak >= PEAK_FLOOR and starved == 0)
            ok &= good
            print(f"{'PASS' if good else 'FAIL'} preset {i + 1} {name}: "
                  f"{halves} halves/{MS} ms (floor {HALVES_FLOOR}), "
                  f"starved {starved}, {frames} lcd frames, "
                  f"wav peak {peak}", flush=True)
        if os.environ.get("REALTIME_SAMPLED"):
            for program, name in SAMPLED:
                halves, frames, peak, starved = run_preset(
                    emu, xip, 0, program)
                good = (halves >= HALVES_FLOOR
                        and frames >= SAMPLED_FRAMES_FLOOR
                        and peak >= PEAK_FLOOR and starved == 0)
                ok &= good
                print(f"{'PASS' if good else 'FAIL'} sampled "
                      f"P{program:02d} {name}: {halves} halves/{MS} ms "
                      f"(floor {HALVES_FLOOR}), starved {starved}, "
                      f"{frames} lcd frames, wav peak {peak}",
                      flush=True)
    finally:
        os.remove(xip)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
