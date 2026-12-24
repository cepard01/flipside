#!/usr/bin/env python3
"""Tests for tools/flip_telemetry.py: framing vectors, pack7,
mock end-to-end for every command, chunked mem reassembly and
error surfacing. Run: python3 tools/test_flip_telemetry.py
License: GPL-3.0-only (see ../LICENSE)
"""
import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import flip_telemetry as ft

failures = 0


def check(cond, name):
    global failures
    if not cond:
        print(f"FAIL {name}")
        failures += 1


def main():
    # CRC16-CCITT known vector ("123456789" -> 0x29B1).
    check(ft.crc16(b"123456789") == 0x29B1, "crc16 vector")

    # pack7/unpack7 round trip incl. MSB bytes and ragged tail.
    for data in (b"", b"\x80", bytes(range(256)), b"\xff" * 13):
        if data:
            check(ft.unpack7(ft.pack7(data)) == data,
                  f"pack7 roundtrip {len(data)}")
            check(all(b < 0x80 for b in ft.pack7(data)),
                  "pack7 output 7-bit")
    try:
        ft.unpack7(b"\x80\x00")
        check(False, "unpack7 rejects MSB header")
    except ft.TlmError:
        pass

    # Frame encode/decode + corruption rejection.
    wire = ft.encode_sysex(ft.CMD_TLM_MEM_READ,
                           struct.pack("<IH", 0x01C08000, 16))
    check(wire[0] == 0xF0 and wire[1:3] == b"FS" and wire[-1] == 0xF7,
          "sysex framing")
    check(all(b < 0x80 for b in wire[3:-1]), "sysex body 7-bit")
    cmd, payload = ft.decode_sysex(wire)
    check(cmd == ft.CMD_TLM_MEM_READ and
          struct.unpack_from("<IH", payload) == (0x01C08000, 16),
          "frame roundtrip")
    bad = bytearray(wire)
    bad[5] ^= 0x01
    try:
        ft.decode_sysex(bytes(bad))
        check(False, "corrupt frame rejected")
    except ft.TlmError:
        pass

    # Mock end to end: every command through the client.
    c = ft.Client(ft.MockTransport())
    info = c.info()
    check(info["version"] == 1 and info["log_cap"] == 64 and
          info["fault_valid"], "mock info")
    rows, dropped = c.log()
    check(len(rows) == 3 and rows[0]["code"] == 1 and dropped == 0,
          "mock log")
    rows, _ = c.log(since=3)
    check(len(rows) == 1 and rows[0]["seq"] == 3, "mock log since")
    ctr = c.counters()
    check(len(ctr) == len(ft.COUNTER_NAMES) and ctr[0] == 1,
          "mock counters")
    regions = c.regions()
    check(len(regions) == 1 and regions[0]["base"] == 0x01C08000,
          "mock regions")
    regs = c.regs()
    check(any(r["name"] == "T4_CNT" for r in regs), "mock reg list")
    _a, w, v = c.reg(0x10804)
    check(w == 4 and v == 123456, "mock reg read")
    # Side-effect register (SPI1_BUF) is refused by the device.
    try:
        c.reg(0x11D08)
        check(False, "unlisted reg refused")
    except ft.TlmError as e:
        check("NOT_ALLOWED" in str(e), "unlisted reg error name")
    # Chunked mem: 1000 bytes = 7 full chunks + tail, reassembled.
    data = c.mem(0x01C08000, 1000)
    check(data == ft.MockTransport.RAM[:1000], "mock mem chunked")
    try:
        c.mem(0x01C7FD50, 16)
        check(False, "reserved area refused")
    except ft.TlmError:
        pass
    f = c.fault()
    check(f["valid"] and f["count"] == 1 and f["regs"][15] == 0xA00F
          and f["preset_slot"] == 7, "mock fault")

    # CLI smoke against the mock, incl. dump to a temp dir.
    check(ft.main(["--mock", "info"]) == 0, "cli info")
    check(ft.main(["--mock", "log"]) == 0, "cli log")
    check(ft.main(["--mock", "counters"]) == 0, "cli counters")
    check(ft.main(["--mock", "regs"]) == 0, "cli regs")
    check(ft.main(["--mock", "fault"]) == 0, "cli fault")
    check(ft.main(["--mock", "mem", "0x01C08000", "64"]) == 0,
          "cli mem")
    check(ft.main(["--mock", "reg", "0x11D08"]) == 1,
          "cli reg refused exits 1")
    with tempfile.TemporaryDirectory() as td:
        out = os.path.join(td, "dump")
        check(ft.main(["--mock", "dump", out]) == 0, "cli dump")
        for name in ("info.txt", "log.txt", "counters.txt",
                     "fault.txt", "regs.txt",
                     "mem_01C08000_1000.bin"):
            check(os.path.exists(os.path.join(out, name)),
                  f"dump has {name}")
        with open(os.path.join(out, "mem_01C08000_1000.bin"),
                  "rb") as fh:
            check(fh.read() == ft.MockTransport.RAM, "dump mem bytes")

    if failures:
        print(f"test_flip_telemetry: {failures} FAILURES")
        return 1
    print("test_flip_telemetry: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
