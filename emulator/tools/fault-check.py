#!/usr/bin/env python3
"""Fault injection for the Pocket AMP board: corrupted inputs must fail
named, never panic the emulator, and firmware must survive/recover
where recovery is the firmware's own design.

Cases (firmware binaries are validation-only, never committed):
  fwsc-truncated   stock package cut at several lengths -> named error,
                   exit != 101 (a Rust panic), no hang
  fwsc-corrupt     single-byte flips in header / directory / app area
                   -> named error or a bounded run, never a panic
  bank-corrupt     FLIPSIDE preset bank (saved by the real save chord)
                   with payload bit-flips, zeroed header, erased bank
                   -> reboots to display_on with frames
  power-cut        FM1_FLASH_CUT at every flash op of the FLIPSIDE
                   preset save, then reboot from the torn chip image
                   -> every cut point reboots to display_on
  watchdog         synthetic image that arms the watchdog and never
                   feeds it -> chip resets repeat, run stays bounded
                   (model semantics; period-change rule UNVERIFIED)

    STOCK_FWSC=... FLIPSIDE_BIN=... python3 tools/fault-check.py [--require]
"""
import argparse, functools, os, re, subprocess, sys, tempfile

print = functools.partial(print, flush=True)
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def run(emu, argv, cwd, env=None, timeout=180):
    e = dict(os.environ)
    if env:
        e.update(env)
    r = subprocess.run([emu] + argv, cwd=cwd, capture_output=True,
                       timeout=timeout, env=e)
    return r.returncode, (r.stdout + r.stderr).decode(errors="replace")


def flipside_argv(xip, ms=3000, keys=None):
    argv = ["--fast", "--bin", xip, "--board", "pocketamp",
            "--entry", "02000120", "--ms", str(ms), "--snap", str(ms - 100)]
    if keys:
        argv += ["--keys", keys]
    return argv


def booted(report):
    m = re.search(r"lcd frames=(\d+).*display_on=true", report)
    return bool(m) and int(m.group(1)) > 0


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--require", action="store_true")
    ap.add_argument("--emu", default=os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    args = ap.parse_args()
    emu = os.path.abspath(args.emu)
    if not os.path.exists(emu):
        print(f"FAIL: {emu} not built")
        return 1
    ok = True

    stock = os.environ.get("STOCK_FWSC", "")
    flip = os.environ.get("FLIPSIDE_BIN", "")
    with tempfile.TemporaryDirectory(prefix="fault-") as d:
        os.makedirs(os.path.join(d, "work"))

        # ---- truncated / corrupted .fwsc -------------------------------
        if stock and os.path.exists(stock):
            pkg = open(stock, "rb").read()
            for frac in (0, 0.01, 0.1, 0.5, 0.9, 0.99):
                p = os.path.join(d, "cut.fwsc")
                open(p, "wb").write(pkg[:int(len(pkg) * frac)])
                rc, out = run(emu, ["--fast", "--fwsc", p, "--ms", "500"], d)
                good = rc != 101 and "panicked" not in out
                print(f"{'PASS' if good else 'FAIL'} fwsc-truncated "
                      f"{frac:.0%}: exit {rc} "
                      f"{out.strip().splitlines()[-1][:90] if out.strip() else ''}")
                ok &= good
            for at in (0, 100, 0x400, len(pkg) // 2, len(pkg) - 1):
                bad = bytearray(pkg)
                bad[at] ^= 0xff
                p = os.path.join(d, "bad.fwsc")
                open(p, "wb").write(bad)
                rc, out = run(emu, ["--fast", "--fwsc", p, "--ms", "1500"], d)
                good = rc != 101 and "panicked" not in out
                print(f"{'PASS' if good else 'FAIL'} fwsc-corrupt @{at:#x}: "
                      f"exit {rc} booted={booted(out)}")
                ok &= good
        else:
            print("SKIP fwsc cases: $STOCK_FWSC unset/missing")
            ok &= not args.require

        # ---- FLIPSIDE bank corruption + power-cut save -----------------
        if flip and os.path.exists(flip):
            xip = os.path.join(d, "xip.bin")
            open(xip, "wb").write(b"\0" * 0x120 + open(flip, "rb").read())
            # 60 ms HOME tap: bare 150 ms reads as long-press in
            # CHAIN (save dialog) and the chord may not save.
            save_keys = "800-860:PH8,1200-1600:PA1,1200-1600:PA3"
            rc, out = run(emu, flipside_argv(xip, keys=save_keys)
                          + ["--flash-out", "saved.bin"], d)
            saved = open(os.path.join(d, "saved.bin"), "rb").read()
            assert saved[0x65000:0x65004] == b"FLBH", "save chord wrote no bank"
            print(f"PASS preset-save baseline: bank FLBH, "
                  f"{sum(1 for x in saved[0x65000:0xa5000] if x != 0xff)} non-blank bytes")

            def reboot(img, label):
                nonlocal ok
                p = os.path.join(d, "chip.bin")
                open(p, "wb").write(img)
                rc, out = run(emu, flipside_argv(xip) + ["--raw-flash", p], d)
                good = rc != 101 and booted(out)
                print(f"{'PASS' if good else 'FAIL'} {label}: exit {rc} "
                      f"booted={booted(out)}")
                ok &= good
                return out

            bad = bytearray(saved)
            for at in range(0x65040, 0x65400, 37):
                bad[at] ^= 0x5a
            reboot(bytes(bad), "bank-corrupt payload bit-flips")
            bad = bytearray(saved)
            bad[0x65000:0x65040] = b"\0" * 0x40
            reboot(bytes(bad), "bank-corrupt zeroed header")
            bad = bytearray(saved)
            bad[0x65000:0xa5000] = b"\xff" * (0xa5000 - 0x65000)
            reboot(bytes(bad), "bank-corrupt erased bank")
            bad = bytearray(saved)
            bad[0x65000:0xa5000] = bytes((i * 37) & 0xff
                                         for i in range(0xa5000 - 0x65000))
            reboot(bytes(bad), "bank-corrupt garbage bank")

            # power cut at every flash op of the save, then reboot torn
            rc, out = run(emu, flipside_argv(xip, keys=save_keys), d,
                          env={"FM1_FLASH_TRACE": "1"})
            ops = len(re.findall(r"flash cmd (?:02|20|d8|52|60|c7)", out))
            print(f"preset save flash ops (trace): {ops}")
            cut_points = list(range(1, ops + 2)) if ops else [1, 2, 3, 5, 8]
            for cut in cut_points:
                rc, out = run(emu, flipside_argv(xip, keys=save_keys)
                              + ["--flash-out", "torn.bin"], d,
                              env={"FM1_FLASH_CUT": str(cut)})
                torn = open(os.path.join(d, "torn.bin"), "rb").read()
                reboot(torn, f"power-cut at save op {cut}")
        else:
            print("SKIP bank/power-cut cases: $FLIPSIDE_BIN unset/missing")
            ok &= not args.require

        # ---- watchdog: arm and never feed ------------------------------
        # Synthetic check lives in the Rust suite (p33 semantics pinned);
        # here a zeroed image must simply stay bounded under --ms.
        img = os.path.join(d, "zeros.bin")
        open(img, "wb").write(b"\0" * (0x120 + 512 * 1024))
        rc, out = run(emu, ["--fast", "--bin", img, "--board", "pocketamp",
                            "--entry", "02000120", "--ms", "2000"], d)
        good = rc != 101 and "panicked" not in out
        print(f"{'PASS' if good else 'FAIL'} synthetic bounded run: exit {rc}")
        ok &= good

    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
