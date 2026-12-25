#!/usr/bin/env python3
"""FLIPSIDE SCENE-encoder morph sweep on the chip path.

Script syntax (fm1-emu --keys, Pocket AMP board): panel pins by
name (PH8 = HOME; explicit 60 ms taps -- a bare 150 ms tap is
perceived as a HOME long-press in CHAIN since the save-dialog
long-press landed, measured 2026-12-25: 100 ms taps cycle,
120/150 ms taps open the Preset dialog and navigation stalls
in CHAIN, so this check silently swept the CHAIN selection
instead of morph) and `enc0:+N` for
the knob encoder -- enc0 is the PC0/PC1 quadrature pair, paced
one state every 2 ms, four states per detent, + = clockwise.
There is no raw PC0/PC1 item; enc0 is how the contacts move.

One run: DI 440 Hz in, HOME x5 (HOME -> CHAIN -> TUNER -> METRO
-> LOOPER -> SCENE), then enc0 +50 / +50 / -100 detents with
long settles (the main loop consumes encoder delta between
renders, so a snapshot taken right after a spin can catch a
torn frame mid-sweep). Expected SCENE readout: MORPH 0% ->
50% -> 100% -> 0% (one detent = one percent on that screen).

Evidence asserted, not eyeballed:
  frame  the 0/50/100% snapshots are pairwise distinct, the
         MORPH label region (bottom strip of the snapshot)
         changes at every step, and the return leg lands back
         on the exact 0% label (the full frame also carries
         hint-bar/transfer phase, so it is not byte-compared);
  WAV    every phase is audible and the B-side (100%) RMS
         differs from the A-side (0%) RMS by >3% -- the sweep
         is heard, not just drawn (factory B of preset 1);
  log    display on, audio halves at real-time pace, zero
         starved halves (fm1-emu report; the DMA count alone
         stays at pace while refills are missed -- measured
         1150 starved on this sweep 2026-12-25, firmware bug),
         LCD frames flowing, no unknown MMIO;
  x2     the whole run repeats byte-identical (snapshots+WAV).

This is the regression check for the panel-scan fix: sampling
the encoder only between renders (or in the audio ISR, whose
entry gaps measured 5-9 ms while a DSP half overran) lost
whole detents and morph never moved / moved ~half the spin.
The firmware now scans the panel from TIMER1 at 1 ms, above
the audio ISR's priority (hal/hal_jieli.c panel_sample).

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/morph-check.py [--require]
"""
import argparse, functools, hashlib, io, math, os, re, struct
import subprocess, sys, tempfile, wave

print = functools.partial(print, flush=True)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MS = 10800
KEYS = ("700:di:440,"
        "1000-1060:PH8,1500-1560:PH8,2000-2060:PH8,"
        "2500-2560:PH8,3000-3060:PH8,"  # -> SCENE (60 ms taps, above)
        "4000:enc0:+50,6000:enc0:+50,8000:enc0:-100")
# 0% snap at 3850, not 3600: 600 ms after the last HOME tap the
# SCENE entry redraw can still be mid-transfer (torn title row,
# label already correct) when firmware timing shifts by a frame,
# which broke the byte-identical return leg without morph moving
# wrong. 3850 is settled and still before the 4000 spin.
# back-0 at 10400, not 10200: after the block-3 morph timing
# shift the return leg was still settling / mid-transfer at
# 10200 (torn band rows 72-79, label already 0%); from 10300
# the frame is byte-identical to the 0% frame again.
SNAPS = [(3850, "0%"), (5600, "50%"), (7600, "100%"), (10400, "back-0%")]
# WAV windows (s) inside each settled phase
WINDOWS = [(3.2, 3.9), (5.0, 5.7), (7.0, 7.7), (9.6, 10.3)]
HALVES_FLOOR = 6500  # 10800 ms at 64-frame halves, minus boot


def bmp_rows(data):
    """Top-down RGB rows of a 24/32bpp BMP snapshot."""
    if data[:2] != b"BM":
        raise ValueError("not a BMP")
    off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    if bpp not in (24, 32) or w <= 0 or h == 0:
        raise ValueError(f"unsupported BMP {w}x{h} {bpp}bpp")
    stride = ((w * bpp + 31) // 32) * 4
    rows = []
    for y in range(abs(h)):
        src = off + (abs(h) - 1 - y if h > 0 else y) * stride
        row = bytearray()
        for x in range(w):
            b, g, r = data[src + x * (bpp // 8):src + x * (bpp // 8) + 3]
            row += bytes((r, g, b))
        rows.append(bytes(row))
    return w, rows


def morph_label_hash(data):
    """Hash of the MORPH nn% label strip (snapshot bottom rows;
    the bar itself falls below the snapshot's RASET window)."""
    w, rows = bmp_rows(data)
    strip = b"".join(row[60 * 3:190 * 3] for row in rows[220:240])
    return hashlib.sha256(strip).hexdigest()[:12]


def run_once(emu, xip):
    with tempfile.TemporaryDirectory(prefix="morph-") as d:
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
            snaps[label] = open(p, "rb").read() if os.path.exists(p) else b""
        wav_bytes = open(wav, "rb").read() if os.path.exists(wav) else b""
    return r.returncode, report, snaps, wav_bytes


def wav_rms(wav_bytes):
    with wave.open(io.BytesIO(wav_bytes)) as w:
        sr, n = w.getframerate(), w.getnframes()
        samples = struct.unpack(f"<{n * w.getnchannels()}h",
                                w.readframes(n))
    mono = samples[::2]
    out = []
    for a, b in WINDOWS:
        seg = mono[int(a * sr):int(b * sr)]
        out.append(math.sqrt(sum(x * x for x in seg) / len(seg))
                   if seg else 0.0)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--require", action="store_true")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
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
        runs = [run_once(emu, xip) for _ in range(2)]
    finally:
        os.remove(xip)
    (rc, report, snaps, wav_bytes), (rc2, _, snaps2, wav2) = runs
    errs = []
    if rc != 0 or rc2 != 0:
        errs.append(f"exit {rc}/{rc2}")
    if snaps != snaps2 or wav_bytes != wav2:
        errs.append("nondeterministic x2")
    if "display_on=true" not in report:
        errs.append("display off")
    halves = re.search(r"(\d+) audio halves", report)
    frames = re.search(r"lcd frames=(\d+)", report)
    if not halves or int(halves.group(1)) < HALVES_FLOOR:
        errs.append(f"audio halves {halves.group(1) if halves else '?'}")
    if not frames or int(frames.group(1)) < 40:
        errs.append(f"lcd frames {frames.group(1) if frames else '?'}")
    mmio = re.search(r"(\d+) unknown MMIO", report)
    if mmio and int(mmio.group(1)) > 0:
        errs.append(f"unknown MMIO {mmio.group(1)}")
    labels = [label for _, label in SNAPS]
    hashes = {label: hashlib.sha256(snaps[label]).hexdigest()[:12]
              for label in labels}
    seq_hashes = [hashes[label] for label in labels]
    if len(set(seq_hashes[:3])) != 3:
        errs.append(f"snapshots do not sweep {hashes}")
    starved = re.search(r"(\d+) starved", report)
    if not starved or int(starved.group(1)) > 0:
        errs.append(f"starved halves {starved.group(1) if starved else '?'}")
    try:
        label_hashes = {label: morph_label_hash(snaps[label])
                        for label in labels}
    except ValueError as e:
        label_hashes = {}
        errs.append(f"snapshot parse: {e}")
    if label_hashes:
        seq = [label_hashes[label] for label in labels]
        if len(set(seq[:3])) != 3 or seq[3] != seq[0]:
            errs.append(f"MORPH label did not sweep/return {label_hashes}")
    rms = wav_rms(wav_bytes) if wav_bytes else [0.0] * 4
    if min(rms) < 500:
        errs.append(f"a phase is inaudible rms={[round(r) for r in rms]}")
    if rms[0] and abs(rms[2] - rms[0]) < 0.03 * rms[0]:
        errs.append(f"B-side RMS {rms[2]:.0f} within 3% of A {rms[0]:.0f}")
    print(f"{'FAIL' if errs else 'PASS'} morph-encoder: "
          f"halves={halves.group(1) if halves else '?'} "
          f"starved={starved.group(1) if starved else '?'} "
          f"frames={frames.group(1) if frames else '?'} "
          f"snaps={hashes} label={label_hashes} "
          f"rms={[round(r) for r in rms]}"
          + (f" ERR {'; '.join(errs)}" if errs else ""))
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main())
