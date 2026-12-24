#!/usr/bin/env python3
"""FLIPSIDE USB Audio (UAC1) check in the Pocket AMP emulator.

Boots the cross-built FLIPSIDE binary with a cable attached and
the host class-data probe (`fm1-emu --usb-data`): the host must
enumerate the composite device (audio control, capture and
playback streaming, MIDI streaming), select both streaming alt
settings, stream a 440 Hz sine into the playback endpoint and
record the capture endpoint. Capture taps the processed output
and playback mixes into it, so the recorded peak proves the
host sine travelled EP3 -> mix -> EP2, not just that packets
moved.

Frame honesty: isochronous packets have a 1 ms deadline.
Measured in the emulator: ~86% delivered with once-per-half
ISR service + continuous main-loop polling (the poll held the
SIE busy flag against the ISR service), 100% (0 empty capture,
7419/7419 playback acked) with per-DSP-block ISR service and
a 1 ms main-poll cadence. Thresholds below guard that with
margin, not a claim of glitch-free hardware streaming; exact
counts are printed either way. Hardware (VBUS, pull-up, clock
domain, SIE timing in ISR context) remains UNVERIFIED.

    FLIPSIDE_BIN=/path/flipside.bin \\
        python3 tools/flipside-usb-audio-check.py

The binary is validation-only and never committed.
"""
import os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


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
        r = subprocess.run(
            [emu, "--fast", "--usb-data", "--ms", "8000",
             "--bin", xip, "--board", "pocketamp",
             "--entry", "02000120"],
            capture_output=True, text=True, timeout=600)
    finally:
        os.remove(xip)
    log = r.stdout + r.stderr
    errs = []
    if r.returncode != 0:
        errs.append(f"emulator exit {r.returncode}")
    for want in (
        "usb interface 0 alt 0 class 0x01/0x01/0x00 audio-control",
        "usb interface 1 alt 1 class 0x01/0x02/0x00 "
        "audio-streaming endpoints=[ep0x82 isochronous in "
        "max192 int1]",
        "usb interface 2 alt 1 class 0x01/0x02/0x00 "
        "audio-streaming endpoints=[ep0x03 isochronous out "
        "max192 int1]",
        "midi-streaming endpoints=[ep0x01 bulk out max64 int0, "
        "ep0x81 bulk in max64 int0]",
    ):
        if want not in log:
            errs.append(f"missing interface line: {want}")
    m = re.search(
        r"audio_in_packets=(\d+) audio_in_empty=(\d+) .*?"
        r"audio_rate=(\d+) audio_samples=(\d+) audio_peak=(\d+) "
        r"audio_clipped=(\d+) audio_out_packets=(\d+) "
        r"audio_out_ack=(\d+) .*?probe_errors=\[([^\]]*)\]", log)
    if not m:
        errs.append("no usb data probe report")
        print(log[-3000:])
        print("FAIL flipside-usb-audio: " + "; ".join(errs))
        return 1
    (in_pkts, in_empty, rate, samples, peak, clipped,
     out_pkts, out_ack, probe_errors) = m.groups()
    in_pkts, in_empty, rate, samples, peak, clipped, \
        out_pkts, out_ack = map(int, (in_pkts, in_empty, rate,
                                      samples, peak, clipped,
                                      out_pkts, out_ack))
    if rate != 44100:
        errs.append(f"audio_rate {rate} != 44100")
    if in_pkts < 1000 or samples < 100000:
        errs.append(f"capture too thin: {in_pkts} packets, "
                    f"{samples} samples")
    if peak < 1000:
        errs.append(f"capture peak {peak}: playback sine did not "
                    "reach the capture tap")
    if clipped:
        errs.append(f"capture clipped {clipped} samples")
    if in_pkts and in_empty / in_pkts > 0.05:
        errs.append(f"capture empty {in_empty}/{in_pkts} > 5%")
    if out_pkts and out_ack / out_pkts < 0.95:
        errs.append(f"playback ack {out_ack}/{out_pkts} < 95%")
    if probe_errors:
        errs.append(f"probe_errors=[{probe_errors}]")
    if errs:
        print("FAIL flipside-usb-audio: " + "; ".join(errs))
        return 1
    print(f"PASS flipside-usb-audio: UAC1 capture EP2 + playback "
          f"EP3 44.1kHz stereo, capture {in_pkts} packets "
          f"({in_empty} empty, {samples} samples, peak {peak}), "
          f"playback {out_ack}/{out_pkts} acked, MIDI EP1 intact")
    return 0


if __name__ == "__main__":
    sys.exit(main())
