#!/usr/bin/env python3
"""Audio-path measurement per firmware, DI -> TX WAV.

One run per firmware: silence, then DI sine segments (100/440/1000/
4000/8000 Hz at 250 permille, then 440 at 1000 permille for clipping).
Measured on the recorded WAV (stereo s16; the modeled frame rate is
24 MHz/544 = 44117.6 Hz):

  latency     DI onset (silence -> 440) to first TX sample over a
              threshold, corrected for the WAV's start offset
              (report ms - wav duration). Resolution is bounded by
              the firmware's audio half-buffer; treat as +-half.
  response    RMS per segment normalized to the 440 Hz segment
              (the preset's own voicing -- a sanity shape, not a
              flatness claim), dominant frequency by zero crossings.
  clipping    peak/RMS/crest at 250 vs 1000 permille DI.
  drift       measured 440 Hz segment frequency at the modeled rate;
              WAV header rate vs modeled rate.

Sanity asserted: tone present and dominant near the DI frequency in
the 440 segment, no DC runaway, header rate within 1 Hz of modeled.
Everything else is reported, per firmware, for the fidelity matrix.

    STOCK_FWSC=... ONYX_FWSC=... PENDEL_BIN=... FLIPSIDE_BIN=... \
        python3 tools/audio-check.py [--require]
"""
import argparse, functools, math, os, re, struct, subprocess, sys, tempfile

print = functools.partial(print, flush=True)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RATE = 24_000_000 / 544  # modeled I2S frame rate
SEG = [(2500, 440, 250), (4500, 100, 250), (6500, 1000, 250),
       (8500, 4000, 250), (10500, 8000, 250), (12500, 440, 1000)]
MS = 14500

FIRMWARES = [("stock", "STOCK_FWSC", "fwsc"), ("onyx", "ONYX_FWSC", "fwsc"),
             ("pendel", "PENDEL_BIN", "bin"), ("flipside", "FLIPSIDE_BIN", "bin")]
# FLIPSIDE chip audio was wired 2026-12-23 (callback registration,
# ICFG nibble, icfg master enable, ISR rti wrapper): DI 440 Hz now
# reaches TX in the emulator (peak ~7k at 250 permille). It is not
# real-time since the DSP optimization block (branch-light clamp,
# symmetric cab FIR, 32-bit divisions, stereo reverb one pass):
# 2068 halves in the 3000-6000 ms window (2067 expected), UI at
# 30+ frames, no watchdog resets. Boot offset ~320 ms accounts
# for the halves missing from a cold 3000 ms run. Onyx used to read
# offset-binary (DC ~+16384, clipped) — that was the model's decode:
# its TX words are 24-bit right-aligned without sign extension, and
# ALNK CON0/CON1/CON3/LEN are identical across all four firmwares,
# so there was no format bit to model. The decode now sign-extends
# bit 23; Onyx measures as a clean, quiet sine (rms ~41 at DI 250
# permille, DC ~0) and is asserted like stock/Pendel below.
KNOWN = {"flipside": "audible TX, real-time in emulator (2068/2067 halves per 3 s window)"}


def read_wav(path):
    d = open(path, "rb").read()
    rate = struct.unpack_from("<I", d, 24)[0]
    n = (len(d) - 44) // 4
    samples = struct.unpack_from(f"<{2 * n}h", d, 44)
    return rate, samples[0::2], samples[1::2]


def stats(x):
    if not x:
        return 0.0, 0, 0.0
    rms = math.sqrt(sum(v * v for v in x) / len(x))
    peak = max(max(x), -min(x))
    dc = sum(x) / len(x)
    return rms, peak, dc


def zc_freq(x, rate):
    crossings = sum(1 for a, b in zip(x, x[1:]) if a < 0 <= b)
    return crossings * rate / len(x) if x else 0.0


def goertzel(x, freq, rate):
    w = 2 * math.pi * freq / rate
    c = 2 * math.cos(w)
    s1 = s2 = 0.0
    for v in x:
        s0 = v + c * s1 - s2
        s2, s1 = s1, s0
    return math.sqrt(max(0.0, s1 * s1 + s2 * s2 - c * s1 * s2)) * 2 / len(x)


def measure(name, env, kind, emu, require):
    path = os.environ.get(env, "")
    if not path or not os.path.exists(path):
        print(f"SKIP {name}: ${env} unset/missing")
        return not require
    keys = ",".join(f"{t}:di:{f}x{a}" for t, f, a in SEG)
    argv = ["--fast", "--ms", str(MS), "--keys", keys, "--wav", "out.wav"]
    tmp = None
    if kind == "fwsc":
        argv += ["--fwsc", os.path.abspath(path)]
    else:
        fd, tmp = tempfile.mkstemp(suffix="-xip.bin")
        with os.fdopen(fd, "wb") as fh:
            fh.write(b"\0" * 0x120 + open(path, "rb").read())
        argv += ["--bin", tmp, "--board", "pocketamp", "--entry", "02000120"]
    try:
        with tempfile.TemporaryDirectory(prefix=f"audio-{name}-") as d:
            os.makedirs(os.path.join(d, "work"))
            r = subprocess.run([emu] + argv, cwd=d, capture_output=True,
                               timeout=600)
            report = (r.stdout + r.stderr).decode(errors="replace")
            rate, left, right = read_wav(os.path.join(d, "out.wav"))
    finally:
        if tmp:
            os.remove(tmp)
    m = re.search(r"time (\d+) ms", report)
    total_ms = int(m.group(1)) if m else MS
    wav_ms = len(left) / RATE * 1000
    offset_ms = total_ms - wav_ms  # WAV sample 0 sits this late in the run

    def seg(t0, t1):
        a = max(0, int((t0 - offset_ms) / 1000 * RATE))
        b = max(a, int((t1 - offset_ms) / 1000 * RATE))
        return left[a:b]

    errs = []
    if abs(rate - RATE) > 1:
        errs.append(f"wav header {rate} Hz vs modeled {RATE:.1f}")
    # latency: onset of the first 440 segment over the silence floor
    silence = seg(1500, 2400)
    s_rms, s_peak, _ = stats(silence)
    thresh = max(4 * s_peak, 200)
    onset = None
    start = max(0, int((2400 - offset_ms) / 1000 * RATE))
    for i in range(start, len(left)):
        if abs(left[i]) > thresh:
            onset = i
            break
    latency = (onset / RATE * 1000 + offset_ms - SEG[0][0]) if onset else None

    rows = []
    base_rms = None
    for (t, f, a), (t2, _, _) in zip(SEG, SEG[1:] + [(MS, 0, 0)]):
        x = seg(t + 700, t2 - 100)  # steady part of the segment
        rms, peak, dc = stats(x)
        x = [v - dc for v in x]  # AC part: shape/frequency, DC reported apart
        rms, peak, _ = stats(x)
        if base_rms is None:
            base_rms = rms or 1.0
        rows.append((f, a, rms, peak, dc, zc_freq(x, RATE),
                     goertzel(x, f, RATE) if x else 0.0))
    f440 = rows[0]
    if name not in KNOWN:
        if f440[2] < 20:  # Onyx is quiet (rms ~41); silence is 0
            errs.append(f"440 segment near-silent (rms {f440[2]:.0f})")
        if not (300 < f440[5] < 650):
            errs.append(f"440 segment dominant {f440[5]:.0f} Hz (zc)")
        if abs(f440[4]) > 0.25 * max(1.0, f440[2]):
            errs.append(f"DC offset {f440[4]:.0f} vs rms {f440[2]:.0f}")

    print(f"{'FAIL' if errs else 'PASS'} {name}: header {rate} Hz "
          f"(modeled {RATE:.1f}), wav {wav_ms:.0f} ms offset {offset_ms:.0f} ms, "
          f"silence rms {s_rms:.0f} peak {s_peak}, "
          f"latency DI->TX ~{latency:.1f} ms" if latency is not None else
          f"{'FAIL' if errs else 'PASS'} {name}: no onset found")
    for f, a, rms, peak, dc, zc, g in rows:
        crest = peak / rms if rms else 0
        print(f"  {f:5d} Hz x{a:4d}: rms {rms:7.0f} ({rms / base_rms:5.2f} rel) "
              f"peak {peak:5.0f} crest {crest:4.2f} dc {dc:6.0f} "
              f"zc {zc:7.1f} Hz fundamental {g:7.0f}")
    if name in KNOWN:
        print(f"  known: {KNOWN[name]}")
    for e in errs:
        print(f"  ERR {e}")
    return not errs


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
    for fw in FIRMWARES:
        if args.only and fw[0] not in args.only.split(","):
            continue
        ok &= measure(*fw, emu, args.require)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
