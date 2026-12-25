#!/usr/bin/env python3
"""Long-soak determinism + resource caps for the Pocket AMP board.

Each available firmware runs a long combined scenario (default 60 s of
emulated time: panel taps/holds/chords, encoder spins both ways, DI
tone changes, pot moves, and where the firmware has the stack, USB
data and BLE peer connect/MIDI/GATT/disconnect cycles) twice with
identical inputs. Asserts byte-identical report/WAV/flash/snapshots,
display on at the end, no unknown MMIO beyond the firmware's known
floor, WAV length tracking emulated time (the audio buffer is the one
structure that grows with run length, ~176 KB/s), flash-out exactly
1 MiB, and peak child RSS under a cap (polled from /proc).

Firmware binaries are validation-only and never committed; unset env
vars SKIP their scenario unless --require.

    STOCK_FWSC=... ONYX_FWSC=... PENDEL_BIN=... FLIPSIDE_BIN=... \
        python3 tools/soak-check.py [--require] [--ms 60000] [--reps 2]
"""
import argparse, functools, hashlib, os, re, subprocess, sys, tempfile, threading, time

print = functools.partial(print, flush=True)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def sha(data):
    return hashlib.sha256(data).hexdigest()[:16]


def combined_script(ms, ble):
    """Panel/DI/pot actions spread over the whole run; BLE cycles too."""
    keys, peer = [], []
    pins = ["PA3", "PH6", "PA1", "PH8", "PA0", "PH9"]
    t, i = 1500, 0
    while t < ms - 2000:
        # Explicit 60 ms tap: a bare --keys tap is 150 ms, which
        # PH8 (HOME) reads as a long-press in CHAIN (save dialog,
        # navigation stalls; measured 2026-12-25).
        keys.append(f"{t}-{t + 60}:{pins[i % len(pins)]}")
        if i % 3 == 0:
            keys.append(f"{t + 400}:enc0:{'+12' if i % 6 == 0 else '-12'}")
        if i % 4 == 0:
            keys.append(f"{t + 800}:di:{[110, 220, 440, 880][(i // 4) % 4]}")
        if i % 5 == 0:
            keys.append(f"{t + 1000}:pot:{(i * 137) % 1024}")
        if i % 6 == 5:  # a held chord, released together
            keys.append(f"{t + 1200}-{t + 1800}:PA1")
            keys.append(f"{t + 1200}-{t + 1800}:PA3")
        t += 4000
        i += 1
    if ble:
        t = 3000
        while t < ms - 6000:
            peer += [f"{t}:connect", f"{t + 700}:midi:903c64",
                     f"{t + 1400}:gatt:" + "ab" * 30,
                     f"{t + 2100}:midi:803c00", f"{t + 2800}:disconnect"]
            t += 12000
    return ",".join(keys), ",".join(peer)


# name, env var, kind, usb-data, ble peer, unknown-MMIO ceiling
FIRMWARES = [
    ("stock", "STOCK_FWSC", "fwsc", True, True, 2),
    ("onyx", "ONYX_FWSC", "fwsc", True, False, 0),
    ("pendel", "PENDEL_BIN", "bin", True, False, 0),
    ("flipside", "FLIPSIDE_BIN", "bin", False, False, 0),
]


def run_once(emu, argv, workdir, timeout):
    os.makedirs(os.path.join(workdir, "work"), exist_ok=True)
    peak = [0]

    def poll(pid):
        while True:
            try:
                with open(f"/proc/{pid}/status") as f:
                    for line in f:
                        if line.startswith("VmRSS:"):
                            peak[0] = max(peak[0], int(line.split()[1]))
            except (FileNotFoundError, ProcessLookupError):
                return
            time.sleep(0.05)

    t0 = time.monotonic()
    p = subprocess.Popen([emu] + argv, cwd=workdir,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    th = threading.Thread(target=poll, args=(p.pid,), daemon=True)
    th.start()
    try:
        out, _ = p.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        p.kill()
        raise
    wall = time.monotonic() - t0
    hashes = {"report": sha(out)}
    sizes = {}
    for name in ("out.wav", "flash.bin"):
        path = os.path.join(workdir, name)
        if os.path.exists(path):
            data = open(path, "rb").read()
            hashes[name] = sha(data)
            sizes[name] = len(data)
        else:
            hashes[name] = None
            sizes[name] = 0
    snaps = sorted(os.listdir(os.path.join(workdir, "work")))
    hashes["snaps"] = {s: sha(open(os.path.join(workdir, "work", s), "rb").read())
                       for s in snaps}
    return p.returncode, out.decode(errors="replace"), hashes, sizes, wall, peak[0]


def scenario(emu, fw, args):
    name, env, kind, usb, ble, mmio_max = fw
    path = os.environ.get(env, "")
    if not path or not os.path.exists(path):
        print(f"SKIP {name}: ${env} unset/missing")
        return not args.require
    keys, peer = combined_script(args.ms, ble)
    argv = ["--fast", "--ms", str(args.ms),
            "--snap", f"{args.ms // 2},{args.ms - 500}",
            "--wav", "out.wav", "--flash-out", "flash.bin",
            "--keys", keys]
    if usb:
        argv.append("--usb-data")
    if peer:
        argv += ["--ble-peer", peer]
    tmp = None
    if kind == "fwsc":
        argv += ["--fwsc", os.path.abspath(path)]
    else:
        fd, tmp = tempfile.mkstemp(suffix="-xip.bin")
        with os.fdopen(fd, "wb") as f:
            f.write(b"\0" * 0x120 + open(path, "rb").read())
        argv += ["--bin", tmp, "--board", "pocketamp", "--entry", "02000120"]
    results = []
    try:
        for _ in range(args.reps):
            with tempfile.TemporaryDirectory(prefix=f"soak-{name}-") as d:
                results.append(run_once(emu, argv, d, args.timeout))
    finally:
        if tmp:
            os.remove(tmp)
    errs = []
    rc, report, hashes, sizes, wall, rss_kb = results[0]
    if rc != 0:
        errs.append(f"exit {rc}")
    if "display_on=true" not in report:
        errs.append("display not on at end of soak")
    m = re.search(r"(\d+) unknown MMIO", report)
    unknown = int(m.group(1)) if m else 0
    if unknown > mmio_max:
        errs.append(f"unknown MMIO {unknown} > floor {mmio_max}")
    if sizes["flash.bin"] != 1 << 20:
        errs.append(f"flash-out {sizes['flash.bin']} bytes, want 1 MiB")
    # WAV: stereo s16 at the modeled 44117.6 Hz, from DMA start; allow
    # boot silence + tail slack, but it must track emulated time.
    wav_s = max(0, sizes["out.wav"] - 44) / 4 / 44117.6
    if not (args.ms / 1000 - 3 < wav_s < args.ms / 1000 + 1):
        errs.append(f"wav {wav_s:.2f}s for {args.ms} ms emulated")
    if rss_kb > args.rss_cap_mib * 1024:
        errs.append(f"peak RSS {rss_kb // 1024} MiB > cap {args.rss_cap_mib} MiB")
    for other in results[1:]:
        if other[0] != rc or other[2] != hashes:
            errs.append(f"run differs: rc {other[0]} vs {rc}, "
                        f"hashes {other[2]} vs {hashes}")
    frames = re.search(r"lcd frames=(\d+)", report)
    if errs:
        print(f"FAIL {name}: " + "; ".join(errs))
        return False
    print(f"PASS {name}: {args.ms} ms emulated x{args.reps} identical "
          f"(report={hashes['report']} wav={hashes['out.wav']} "
          f"flash={hashes['flash.bin']}), frames={frames.group(1) if frames else '?'}, "
          f"unknown MMIO={unknown}, wav={wav_s:.2f}s, "
          f"peak RSS={rss_kb // 1024} MiB, wall "
          + "/".join(f"{r[4]:.1f}s" for r in results))
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--require", action="store_true")
    ap.add_argument("--ms", type=int, default=60000)
    ap.add_argument("--reps", type=int, default=2)
    ap.add_argument("--rss-cap-mib", type=int, default=1024)
    ap.add_argument("--timeout", type=int, default=900)
    ap.add_argument("--only", default="")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    args = ap.parse_args()
    emu = os.path.abspath(args.emu)
    if not os.path.exists(emu):
        print(f"FAIL: {emu} not built (cargo build --release -p fm1-emu)")
        return 1
    ok = True
    for fw in FIRMWARES:
        if args.only and fw[0] not in args.only.split(","):
            continue
        ok &= scenario(emu, fw, args)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
