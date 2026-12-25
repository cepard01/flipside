#!/usr/bin/env python3
"""FLIPSIDE rapid preset/scene switching stress on the chip path.

The existing checks switch once (realtime-check: one tap per preset,
morph-check: one slow encoder sweep, panel-scenarios: a handful of
taps). A player stomping through presets/scenes is the untested
regime: every switch loads a preset/scene, re-voices the DSP,
crossfades, redraws the panel and (USB) services bulk MIDI, all
while 64-frame audio halves come due every ~1.45 ms. This script
hammers that regime and asserts the three things that can break:

  halves  audio halves keep the modeled pace (64-frame halves at
          44117.6 Hz = 0.689/ms after the ~320 ms boot offset)
          AND none are starved (fm1-emu report `N starved`, the
          refill detector: a half replayed unchanged, or flat/
          sounding halves alternating -- the DMA count alone
          stays at pace even when the firmware misses refills).
          A WAV-side recount of repeated 64-frame halves is
          printed as a cross-check and asserted when the
          emulator binary predates the starved report.
  UI      LCD frames keep flowing, snapshots taken during the
          hammering are non-blank and change, and a recovery
          action after the hammering (one last switch in a quiet
          tail) visibly lands -- the panel did not freeze.
  audio   the WAV stays audible (peak, tail RMS) with no long
          silent hole while DI 440 Hz is playing.

Scenarios (DI 440 Hz throughout, --ms emulated each):
  baseline      no switching (control)
  panel-preset  RIGHT (PA3) 60 ms taps every 180 ms on HOME
  panel-scene   HOME x5 to SCENE, then PUSH (PH6, next scene)
                every 180 ms with encoder morph spins between
  usb-pc        USB-MIDI program change every 100 ms cycling
                heavy presets + CC24 morph sweeps between
  combined      panel RIGHT every 300 ms against USB PC every
                150 ms plus CC20/CC21 preset -/+ presses
  usb-pc-nocc / usb-pc-slow / usb-morph-heavy
                isolation variants (not in the default set):
                PC hammer without CC24, PC every 250 ms, and
                CC24 morph sweep on a static heavy preset

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/switch-stress-check.py
    ... --only usb-pc,panel-scene --ms 9000 --require
"""
import argparse, functools, hashlib, math, os, re, struct
import subprocess, sys, tempfile, wave, io

print = functools.partial(print, flush=True)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HALVES_PER_MS = 2067 / 3000          # 64-frame halves at 44117.6 Hz
BOOT_MS = 320                        # measured boot offset (realtime-check)
HEAVY = [3, 5, 28, 41, 66, 80, 2, 4, 17, 55]   # 1-based preset slots


def taps(pin, start, stop, period, hold=60):
    return [f"{t}-{t + hold}:{pin}" for t in range(start, stop, period)]


def scenario(name, ms):
    """(keys, usb_midi_arg or None, recovery description)."""
    start, stop = 1500, ms - 2500     # quiet tail for recovery
    keys = ["700:di:440"]
    midi = []
    if name == "baseline":
        pass
    elif name == "panel-preset":
        keys += taps("PA3", start, stop, 180)
        keys += taps("PA3", ms - 1600, ms - 1500, 100)   # recovery tap
    elif name == "panel-scene":
        # 60 ms HOME taps, 500 ms apart (morph-check timing): a
        # bare 150 ms tap reads as a long-press in CHAIN (save
        # dialog) and navigation stalls there; 400 ms spacing
        # also stalls (measured: ends in TUNER, muted)
        keys += [f"{1000 + 500 * i}-{1060 + 500 * i}:PH8"
                 for i in range(5)]                          # -> SCENE
        keys += taps("PH6", 3600, stop, 180)                 # next scene
        t, sign = 4000, 1
        while t < stop:
            keys.append(f"{t}:enc0:{'+20' if sign > 0 else '-20'}")
            sign, t = -sign, t + 900
        keys += taps("PH6", ms - 1600, ms - 1500, 100)
    elif name == "usb-pc":
        t, i = start, 0
        while t < stop:
            midi.append(f"{t}:c0{HEAVY[i % len(HEAVY)] - 1:02x}")
            if i % 3 == 0:
                midi.append(f"{t + 40}:b018{(i * 37) % 128:02x}")  # CC24
            t, i = t + 100, i + 1
        midi.append(f"{ms - 1600}:c000")                     # recovery PC1
    elif name in ("usb-pc-nocc", "usb-pc-slow"):
        period = 100 if name == "usb-pc-nocc" else 250
        t, i = start, 0
        while t < stop:
            midi.append(f"{t}:c0{HEAVY[i % len(HEAVY)] - 1:02x}")
            t, i = t + period, i + 1
        midi.append(f"{ms - 1600}:c000")
    elif name == "usb-morph-heavy":
        midi.append(f"{start}:c041")                 # P66 THRASH LEAD
        t, i = start + 500, 0
        while t < stop:                              # CC24 sweep only
            midi.append(f"{t}:b018{(i * 37) % 128:02x}")
            t, i = t + 100, i + 1
        midi.append(f"{ms - 1600}:b01800")
        midi.append(f"{ms - 1500}:c000")
    elif name in ("usb-morph-hold", "usb-morph-light"):
        midi.append(f"{start}:c0{'41' if name.endswith('hold') else '00'}")
        if name.endswith("hold"):
            midi.append(f"{start + 500}:b01840")     # one jump to ~50%
        else:
            t, i = start + 500, 0
            while t < stop:
                midi.append(f"{t}:b018{(i * 37) % 128:02x}")
                t, i = t + 100, i + 1
        midi.append(f"{ms - 1600}:b01800")
        midi.append(f"{ms - 1500}:c000")
    elif name == "combined":
        keys += taps("PA3", start, stop, 300)
        t, i = start + 70, 0
        while t < stop:
            midi.append(f"{t}:c0{HEAVY[i % len(HEAVY)] - 1:02x}")
            if i % 4 == 2:                                   # CC21 preset +
                midi.append(f"{t + 50}:b0157f")
                midi.append(f"{t + 90}:b01500")
            t, i = t + 150, i + 1
        midi.append(f"{ms - 1600}:c000")
    else:
        raise ValueError(name)
    return ",".join(keys), (",".join(midi) if midi else None)


def wav_stats(data):
    """Peak, tail RMS, silent windows, repeated-half recount."""
    with wave.open(io.BytesIO(data)) as w:
        sr, n, ch = w.getframerate(), w.getnframes(), w.getnchannels()
        samples = struct.unpack(f"<{n * ch}h", w.readframes(n))
    mono = samples[::ch]
    peak = max((abs(s) for s in mono), default=0)
    tail = mono[int((len(mono) / sr - 1.0) * sr):] if len(mono) > sr else mono
    tail_rms = math.sqrt(sum(s * s for s in tail) / len(tail)) if tail else 0
    # 250 ms windows after 2 s: a hole is RMS under the noise of a gate
    win = sr // 4
    holes = total = 0
    for i in range(2 * sr, len(mono) - win, win):
        seg = mono[i:i + win]
        total += 1
        if math.sqrt(sum(s * s for s in seg) / len(seg)) < 50:
            holes += 1
    # refill recount on the WAV: 64-frame halves replayed unchanged
    # (same DMA buffer = two halves back), non-flat only
    halves = [mono[i:i + 64] for i in range(0, len(mono) - 63, 64)]
    repeated = sum(1 for i in range(2, len(halves))
                   if halves[i] == halves[i - 2]
                   and max(halves[i]) - min(halves[i]) > 16)
    return peak, tail_rms, holes, total, repeated


def run_once(emu, xip, name, ms):
    keys, midi = scenario(name, ms)
    snaps = [ms // 3, 2 * ms // 3, ms - 2000, ms - 700]
    with tempfile.TemporaryDirectory(prefix="switch-stress-") as d:
        os.makedirs(os.path.join(d, "work"))
        wav = os.path.join(d, "out.wav")
        cmd = [emu, "--fast", "--bin", xip, "--board", "pocketamp",
               "--entry", "02000120", "--ms", str(ms), "--keys", keys,
               "--snap", ",".join(str(s) for s in snaps), "--wav", wav]
        if midi:
            cmd += ["--usb-midi", midi]
        r = subprocess.run(cmd, cwd=d, capture_output=True, timeout=1200)
        report = (r.stdout + r.stderr).decode(errors="replace")
        frames = {}
        for s in snaps:
            p = os.path.join(d, "work", f"lcd_{s}.bmp")
            frames[s] = open(p, "rb").read() if os.path.exists(p) else b""
        wav_bytes = open(wav, "rb").read() if os.path.exists(wav) else b""
    return r.returncode, report, snaps, frames, wav_bytes


def check(name, ms, rc, report, snaps, frames, wav_bytes):
    errs = []
    if rc != 0:
        errs.append(f"exit {rc}")
    if "display_on=true" not in report:
        errs.append("display off")
    m = re.search(r"(\d+) audio halves", report)
    halves = int(m.group(1)) if m else 0
    floor = int((ms - BOOT_MS) * HALVES_PER_MS * 0.98)
    if halves < floor:
        errs.append(f"halves {halves} < floor {floor}")
    m = re.search(r"(\d+) starved", report)
    starved = int(m.group(1)) if m else None
    m = re.search(r"lcd frames=(\d+)", report)
    lcd = int(m.group(1)) if m else 0
    if lcd < ms // 300:                    # realtime-check: 30 per 6000 ms
        errs.append(f"lcd frames {lcd} < {ms // 300}")
    mmio = re.search(r"(\d+) unknown MMIO", report)
    if mmio and int(mmio.group(1)) > 0:
        errs.append(f"unknown MMIO {mmio.group(1)}")
    hashes = {s: hashlib.sha256(frames[s]).hexdigest()[:12] for s in snaps}
    for s in snaps:
        if not frames[s] or not any(frames[s][54:]):
            errs.append(f"blank/missing snapshot @{s}")
    during = [hashes[snaps[0]], hashes[snaps[1]]]
    # usb-morph-hold sends one CC jump then nothing: a static
    # panel during the window is correct there, not a freeze
    # (the recovery switch below still has to land).
    if len(set(during)) < 2 and name not in ("baseline",
                                             "usb-morph-hold"):
        errs.append(f"UI frozen during stress {hashes}")
    if hashes[snaps[2]] == hashes[snaps[3]] and name != "baseline":
        errs.append(f"recovery switch did not land {hashes}")
    peak, tail_rms, holes, total, repeated = wav_stats(wav_bytes)
    if peak < 500:
        errs.append(f"wav peak {peak}")
    if tail_rms < 200:
        errs.append(f"tail rms {tail_rms:.0f} (silent after stress?)")
    if total and holes > max(1, total // 8):
        errs.append(f"{holes}/{total} silent 250ms windows")
    if starved is None:
        if repeated > 0:
            errs.append(f"repeated halves in WAV {repeated} "
                        f"(emu reports no starved count)")
    elif starved > 0:
        errs.append(f"starved halves {starved}")
    print(f"{'FAIL' if errs else 'PASS'} {name}: halves={halves}/{ms}ms "
          f"(floor {floor}) starved={starved} wav-repeated={repeated} "
          f"lcd={lcd} snaps={list(hashes.values())} peak={peak} "
          f"tail-rms={tail_rms:.0f} holes={holes}/{total}"
          + (f" ERR {'; '.join(errs)}" if errs else ""))
    return not errs


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--require", action="store_true")
    ap.add_argument("--ms", type=int, default=12000)
    ap.add_argument("--only", default="baseline,panel-preset,panel-scene,"
                                      "usb-pc,combined")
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
    ok = True
    try:
        for name in args.only.split(","):
            ok &= check(name, args.ms, *run_once(emu, xip, name, args.ms))
    finally:
        os.remove(xip)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
