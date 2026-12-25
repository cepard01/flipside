#!/usr/bin/env python3
"""FLIPSIDE tuner + metronome + looper + drums + pitch + keys + auto check (chip).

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

Drums: HOME x3 reaches METRO, RIGHT (PA3) selects the DRUMS
row, PUSH (PH6) starts the backing with no DI -- the WAV must
carry kick/snare peaks well above the click alone while halves
keep pace (synth + shared grid on the chip path).

Pitch: HOME x7 reaches PITCH, PUSH (PH6) switches the harmonizer
on (OCT UP, mix 50) over DI 220 Hz -- segmented Goertzel power at
440 Hz in the WAV tail must jump versus the same run with pitch
off (segmented because the dual-tap crossfade is not phase-
coherent over long windows; docs/pitch.md).

KEYS: HOME x8 reaches KEYS, PUSH (PH6) switches the arpeggiator
on, and a held C-major chord arrives over scripted USB-MIDI
(--usb-midi note-ons, no note-offs; the BLE peer cannot connect
while the app radio is UNVERIFIED/off) -- the WAV tail must
carry the arpeggiated synth while halves keep pace (16-voice
FM + arp trigger work on the chip path; docs/keys.md).

AUTO: HOME x9 reaches AUTO; panel rows/encoder configure a
12 Hz square LFO at depth 100 targeting MASTER over constant
DI 220 Hz, then PUSH switches it on. Short-window RMS in the
tail must swing hard versus the identical run without PUSH
(assignable automation really moving a parameter on the chip
path; docs/automation.md).

Panel taps are explicit 60 ms holds (tap() below): a bare
--keys tap is 150 ms, which the firmware perceives as a HOME
long-press in CHAIN (save dialog; navigation stalls there and
every scenario silently runs on the wrong screen -- measured
2026-12-25, see morph-check.py). With bare taps this check
reported pitch P440/P220 identical on/off (PUSH opened PARAM,
the harmonizer never engaged) and auto swing 2.33 vs 1.58
(encoder edits in CHAIN, not AUTO). 60 ms taps reach the named
screens: pitch ratio 0.2200 vs 0.0007 off, auto swing 7.61 vs
1.30 off. (Tuner 28 frames was separate and real: TUNER was
reached, but the int64 autocorrelation over a 2048 window
starved the render; fixed in flip_tools.c -- int32 scaled
correlation, conf^2 peak picking, 1536 window -- now 35.)

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/tools-check.py
"""
import math, os, re, struct, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MS = 6000
HALVES_FLOOR = 3814  # same floor as realtime-check.py


def tap(t, pin):
    """Explicit 60 ms panel tap at t ms (see docstring: a bare
    150 ms tap reads as a HOME long-press and stalls in CHAIN)."""
    return f"{t}-{t + 60}:{pin}"


def home(*times):
    return ",".join(tap(t, "PH8") for t in times)


def run(emu, xip, keys, ms=MS, extra=()):
    with tempfile.TemporaryDirectory(prefix="tools-") as d:
        wav = os.path.join(d, "out.wav")
        r = subprocess.run(
            [emu, "--fast", "--ms", str(ms), "--keys", keys,
             "--wav", wav, "--bin", xip, "--board", "pocketamp",
             "--entry", "02000120", *extra],
            capture_output=True, timeout=600)
        report = (r.stdout + r.stderr).decode(errors="replace")
        data = open(wav, "rb").read()
    samples = struct.unpack_from(f"<{(len(data) - 44) // 2}h", data, 44)
    peak = max((abs(s) for s in samples), default=0)
    tail = samples[len(samples) // 2:]
    tail_peak = max((abs(s) for s in tail), default=0)
    halves = int(re.search(r"(\d+) audio halves", report).group(1))
    frames = int(re.search(r"lcd frames=(\d+)", report).group(1))
    return halves, frames, peak, tail_peak, samples


def seg_power(samples, freq, rate=44118, seg=1024):
    """Mean Goertzel power over short segments (phase-incoherent
    sources still register; see pitch note above)."""
    samples = samples[::2]  # WAV is stereo interleaved; take L
    w = 2.0 * math.pi * freq / rate
    coeff = 2.0 * math.cos(w)
    total, count = 0.0, 0
    for base in range(0, len(samples) - seg + 1, seg):
        s1 = s2 = 0.0
        for x in samples[base:base + seg]:
            s0 = x + coeff * s1 - s2
            s2, s1 = s1, s0
        total += s1 * s1 + s2 * s2 - coeff * s1 * s2
        count += 1
    return total / count if count else 0.0


def rms_swing(samples, start_ms):
    """Max/min short-window RMS ratio (L channel) after start_ms."""
    mono = samples[::2]
    start = int(start_ms * 44118 / 1000)
    vals = []
    for base in range(start, len(mono) - 1024 + 1, 1024):
        seg = mono[base:base + 1024]
        vals.append(math.sqrt(sum(x * x for x in seg) / len(seg)))
    return max(vals) / max(min(vals), 1.0) if vals else 0.0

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
        h, f, p, _t, _s = run(emu, xip, home(800, 1100) + ",1400:di:440")
        good = h >= HALVES_FLOOR and f >= 30 and p >= 500
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} tuner DI440: {h} halves, "
              f"{f} lcd frames, wav peak {p}")
        h, f, click_peak, _t, _s = run(emu, xip, home(800, 1100, 1400))
        good = h >= HALVES_FLOOR and f >= 30 and click_peak >= 4000
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} metronome click: {h} halves, "
              f"{f} lcd frames, wav peak {click_peak}")
        # LOOPER: HOME x4, PUSH rec with DI, PUSH play, DI off.
        # Keys are ms from boot; loop records ~1.2 s, then the
        # second half of the WAV is loop-only over silence.
        h, f, p, t, _s = run(emu, xip,
                         home(800, 1100, 1400, 1700) +
                         ",2000:di:440," + tap(2300, "PH6") + "," +
                         tap(3500, "PH6") + ",3800:di:0x0")
        good = h >= HALVES_FLOOR and f >= 30 and t >= 500
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} looper DI440 loop: "
              f"{h} halves, {f} lcd frames, wav tail peak {t}")
        # DRUMS: HOME x3 -> METRO, RIGHT -> DRUMS row, PUSH start.
        h, f, p, _t, _s = run(emu, xip,
                          home(800, 1100, 1400) + "," +
                          tap(1700, "PA3") + "," + tap(2000, "PH6"))
        # Chip pot trim scales click and drums alike, so assert
        # the backing peak clearly above the click-only peak.
        good = (h >= HALVES_FLOOR and f >= 30 and p >= 7000
                and p > click_peak * 1.4)
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} drums backing: {h} "
              f"halves, {f} lcd frames, wav peak {p}")
        # PITCH: HOME x7 -> PITCH, PUSH on (OCT UP) over DI 220;
        # control run identical without the PUSH.
        keys = "800:di:220," + home(*[1000 + 500 * i
                                        for i in range(7)])
        _h, _f, _p, _t, off = run(emu, xip, keys, ms=10000)
        h, f, p, _t, on = run(emu, xip, keys + "," + tap(4500, "PH6"), ms=10000)
        tail_off = off[len(off) * 2 // 3:]
        tail_on = on[len(on) * 2 // 3:]
        ratio_off = (seg_power(tail_off, 440) /
                     max(seg_power(tail_off, 220), 1.0))
        ratio_on = (seg_power(tail_on, 440) /
                    max(seg_power(tail_on, 220), 1.0))
        good = (h >= HALVES_FLOOR * 10000 // MS and f >= 30
                and p >= 500
                and ratio_on > ratio_off * 10.0 and ratio_on > 0.05)
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} pitch oct-up DI220: "
              f"{h} halves, {f} lcd frames, wav peak {p}, "
              f"P440/P220 off={ratio_off:.4f} on={ratio_on:.4f}")
        # KEYS: HOME x8 -> KEYS, PUSH arp on, held chord via
        # scripted USB-MIDI (note-ons only, arp cycles it).
        keys = home(*[800 + 500 * i for i in range(8)])
        keys += "," + tap(4800, "PH6")
        midi = "5200:903c64,5400:904064,5600:904364"
        h, f, p, t, _s = run(emu, xip, keys, ms=10000,
                             extra=("--usb", "--usb-midi", midi))
        good = (h >= HALVES_FLOOR * 10000 // MS and f >= 30
                and t >= 1000)
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} keys arp chord: "
              f"{h} halves, {f} lcd frames, wav peak {p}, "
              f"tail peak {t}")
        # AUTO: HOME x9 -> AUTO. Configure square/12 Hz/depth
        # 100 -> MASTER with RIGHT/LEFT row selects + enc0, DI
        # 220 constant; control run is identical without PUSH.
        keys = ["800:di:220"]
        keys += [tap(1000 + 500 * i, "PH8") for i in range(9)]
        keys += [
            tap(5500, "PA3"), tap(5800, "PA3"),      # RATE row
            "6100:enc0:+65",             # rate 35 -> 100 (12 Hz)
            tap(6900, "PA3"), tap(7200, "PA3"),      # DEPTH row
            "7500:enc0:+50",             # depth 50 -> 100
            tap(8300, "PA3"),                  # TARGET row
            # Discrete rows step once per encoder event, so
            # space the detents instead of sending +3/+2 bursts
            # (the panel poll may aggregate a burst into one
            # direction step).
            "8600:enc0:+1", "8900:enc0:+1", "9200:enc0:+1",
            # delay_mix -> reverb_mix -> reverb_decay -> master
            tap(9500, "PA1"), tap(9800, "PA1"),
            tap(10100, "PA1"), tap(10400, "PA1"),
            "10700:enc0:+1", "11000:enc0:+1",
            # SINE -> TRI -> SQUARE
        ]
        base = ",".join(keys)
        _h, _f, _p, _t, off = run(emu, xip, base, ms=15000)
        h, f, p, _t, on = run(emu, xip, base + "," + tap(11300, "PH6"),
                              ms=15000)
        swing_off = rms_swing(off, 12000)
        swing_on = rms_swing(on, 12000)
        good = (h >= HALVES_FLOOR * 15000 // MS and f >= 30
                and p >= 500 and swing_on > 2.0
                and swing_on > swing_off * 1.5)
        ok &= good
        print(f"{'PASS' if good else 'FAIL'} auto lfo master: "
              f"{h} halves, {f} lcd frames, wav peak {p}, "
              f"rms swing off={swing_off:.2f} on={swing_on:.2f}")
    finally:
        os.remove(xip)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
