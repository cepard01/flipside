#!/usr/bin/env python3
"""FLIPSIDE USB-MIDI editor check in the Pocket AMP emulator.

Boots the cross-built FLIPSIDE binary with a cable attached
(`fm1-emu --usb`) and scripted host MIDI (`--usb-midi`): the
device must enumerate as FLIPSIDE Pocket AMP (1209:4653,
provisional pid.codes PID), answer the universal identity
request, and carry flip_proto editor frames over bulk MIDI
SysEx (7-bit packed, see firmware/include/flip_usb.h):
PING, SET_PARAM/GET_PARAM, program change + GET_PRESET, and a
CC that moves the same parameter back. Replies are parsed from
the report's midi_received list and CRC-checked here, so this
proves the whole path host -> SIE -> bulk OUT -> app handler ->
bulk IN -> host, not just enumeration.

    FLIPSIDE_BIN=/path/flipside.bin python3 tools/flipside-usb-check.py

The binary is validation-only and never committed. Hardware
(VBUS, pull-up, clock domain) remains UNVERIFIED.
"""
import os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def crc16(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 \
                else (crc << 1) & 0xFFFF
    return crc


def pack7(src):
    out = bytearray()
    for i in range(0, len(src), 7):
        chunk = src[i:i + 7]
        out.append(sum((1 << j) for j, b in enumerate(chunk) if b & 0x80))
        out += bytes(b & 0x7F for b in chunk)
    return bytes(out)


def unpack7(src):
    out = bytearray()
    i = 0
    while i < len(src):
        hdr = src[i]
        i += 1
        chunk = src[i:i + 7]
        i += len(chunk)
        out += bytes(b | (0x80 if hdr & (1 << j) else 0)
                     for j, b in enumerate(chunk))
    return bytes(out)


def editor_frame(cmd, payload=b""):
    body = bytes([1, cmd, len(payload) & 0xFF, len(payload) >> 8]) + payload
    crc = crc16(body)
    body += bytes([crc & 0xFF, crc >> 8])
    return b"\xf0FS" + pack7(body) + b"\xf7"


def parse_editor(msg):
    """(cmd, payload) of a packed editor SysEx reply, or None."""
    if len(msg) < 5 or msg[:3] != b"\xf0FS" or msg[-1] != 0xF7:
        return None
    body = unpack7(msg[3:-1])
    if len(body) < 6 or body[0] != 1:
        return None
    cmd, ln = body[1], body[2] | (body[3] << 8)
    if len(body) != 4 + ln + 2:
        return None
    if crc16(body[:-2]) != (body[-2] | (body[-1] << 8)):
        return None
    return cmd, body[4:4 + ln]


def main():
    emu = os.path.abspath(os.environ.get(
        "FM1_EMU", os.path.join(ROOT, "target", "release", "fm1-emu")))
    fw = os.environ.get("FLIPSIDE_BIN", "")
    if not os.path.exists(emu) or not os.path.exists(fw):
        print("FAIL: emulator or $FLIPSIDE_BIN missing")
        return 1
    # (time ms, MIDI message, label)
    script = [
        (1500, bytes.fromhex("f07e7f0601f7"), "identity"),
        (2000, editor_frame(0x01), "ping"),
        (2500, editor_frame(0x11, (16).to_bytes(2, "little") +
                            (33).to_bytes(4, "little", signed=True)),
         "set master=33"),
        (3000, editor_frame(0x10, (16).to_bytes(2, "little")),
         "get master"),
        (3500, bytes.fromhex("c002"), "program change 2"),
        (4000, editor_frame(0x20), "get preset"),
        (4500, bytes.fromhex("b00700"), "CC7=0"),
        (5000, editor_frame(0x10, (16).to_bytes(2, "little")),
         "get master after CC"),
    ]
    midi_arg = ",".join(f"{t}:{m.hex()}" for t, m, _ in script)
    fd, xip = tempfile.mkstemp(suffix="-xip.bin")
    with os.fdopen(fd, "wb") as fh:
        fh.write(b"\0" * 0x120 + open(fw, "rb").read())
    try:
        r = subprocess.run(
            [emu, "--fast", "--usb", "--usb-midi", midi_arg,
             "--ms", "7500", "--bin", xip, "--board", "pocketamp",
             "--entry", "02000120"],
            capture_output=True, text=True, timeout=600)
    finally:
        os.remove(xip)
    log = r.stdout + r.stderr
    errs = []
    if r.returncode != 0:
        errs.append(f"emulator exit {r.returncode}")
    head = re.search(r'usb: cable=true configured=true address=(\d+) '
                     r'vid=([0-9a-f]{4}) pid=([0-9a-f]{4}) '
                     r'product="([^"]*)"', log)
    if not head:
        errs.append("not enumerated/configured as expected")
        print(log[-3000:])
    else:
        addr, vid, pid, product = head.groups()
        if (vid, pid, product) != ("1209", "4653", "FLIPSIDE Pocket AMP"):
            errs.append(f"identity {vid}:{pid} {product!r}")
    if "midi-streaming endpoints=[ep0x01 bulk out max64 int0, " \
       "ep0x81 bulk in max64 int0]" not in log:
        errs.append("MIDI bulk endpoints not as advertised")
    m = re.search(r"midi_received=\[([^\]]*)\]", log)
    received = [bytes.fromhex(h) for h in m.group(1).split(",") if h] \
        if m else []
    identity = [x for x in received
                if x[:5] == bytes.fromhex("f07e000602")]
    if not identity:
        errs.append(f"no identity reply in {[x.hex() for x in received]}")
    replies = [parse_editor(x) for x in received]
    replies = [x for x in replies if x]
    # Expected editor replies in order: PING, SET, GET, GET_PRESET, GET
    def payload_i32(p, off=2):
        return int.from_bytes(p[off:off + 4], "little", signed=True)
    checks = []
    if len(replies) >= 5:
        checks = [
            ("ping proto v1", replies[0][0] == 0x7E and
             replies[0][1][0] == 1),
            ("set master reply 33", payload_i32(replies[1][1]) == 33),
            ("get master 33", payload_i32(replies[2][1]) == 33),
            ("preset slot 2 after PC", replies[3][1][0] == 2),
            ("master 0 after CC7=0", payload_i32(replies[4][1]) == 0),
        ]
    else:
        errs.append(f"only {len(replies)} editor replies: "
                    f"{[x.hex() for x in received]}")
    for label, ok in checks:
        if not ok:
            errs.append(label)
    if errs:
        print("FAIL flipside-usb: " + "; ".join(errs))
        return 1
    print(f"PASS flipside-usb: enumerated 1209:4653 "
          f"\"FLIPSIDE Pocket AMP\" addr {addr}, identity reply, "
          f"{len(replies)} editor replies CRC-ok "
          f"(PING, master 33 set/get, PC2->slot2, CC7->master 0)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
