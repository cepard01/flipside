#!/usr/bin/env python3
"""FLIPSIDE telemetry/debug host tool (block J).

Talks the read-only telemetry protocol (docs/telemetry.md) over
the editor transport: flip_proto frames 7-bit packed inside
USB-MIDI SysEx (F0 'F' 'S' ... F7). There is no write command
in the protocol and none in this tool.

Transports:
  --device PATH   raw MIDI char device (e.g. /dev/snd/midiC1D0)
                  or any byte-stream device carrying SysEx
  --mock          in-process simulated device (demo + tests;
                  canned data, NOT firmware behaviour proof)

Commands: info, log, counters, regions, regs, reg ADDR,
mem ADDR LEN [-o FILE], fault, dump DIR.

WARNING: a RAM dump can contain sensitive state (BLE bond keys,
preset data). Treat dump files as private; never share raw
dumps publicly.
License: GPL-3.0-only (see ../LICENSE)
"""

import argparse
import os
import select
import struct
import sys
import time

PROTO_VERSION = 1
CMD_TLM_INFO = 0x60
CMD_TLM_LOG = 0x61
CMD_TLM_COUNTERS = 0x62
CMD_TLM_MEM_READ = 0x63
CMD_TLM_REG_LIST = 0x64
CMD_TLM_REG_READ = 0x65
CMD_TLM_FAULT = 0x66
CMD_TLM_REGION_LIST = 0x67
CMD_RESPONSE = 0x7E
CMD_ERROR = 0x7F
MEM_CHUNK_MAX = 128

LEVEL_NAMES = ["DEBUG", "INFO", "WARN", "ERROR", "FAULT"]
EVENT_NAMES = {
    1: "BOOT", 2: "PRESET_LOAD", 3: "BANK_UNAVAILABLE",
    4: "FAULT_IMPORTED", 5: "USB_STATE", 6: "POWER_STATE",
    7: "EDITOR_ERROR", 0x4000: "USER",
}
COUNTER_NAMES = [
    "boots", "audio_blocks", "audio_frames", "preset_loads",
    "editor_cmds", "editor_errors", "tlm_requests",
    "tlm_rejected", "log_dropped", "faults", "usb_midi_rx",
    "usb_midi_tx", "usb_sysex_bad", "uac_cap_underrun",
    "uac_play_overrun", "uptime_ms",
]
REGION_KINDS = {1: "RAM", 2: "XIP", 3: "NOINIT", 4: "STACK"}
ERROR_NAMES = {
    1: "BAD_LEN", 2: "BAD_ARG", 3: "NOT_ALLOWED",
    4: "UNAVAILABLE", 5: "UNKNOWN_CMD",
}


class TlmError(Exception):
    pass


# ---- framing (mirrors flip_proto.c) ---------------------------
def crc16(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 \
                else (crc << 1) & 0xFFFF
    return crc


def pack7(src: bytes) -> bytes:
    out = bytearray()
    for i in range(0, len(src), 7):
        chunk = src[i:i + 7]
        hdr = 0
        for j, b in enumerate(chunk):
            if b & 0x80:
                hdr |= 1 << j
        out.append(hdr)
        out.extend(b & 0x7F for b in chunk)
    return bytes(out)


def unpack7(src: bytes) -> bytes:
    out = bytearray()
    i = 0
    while i < len(src):
        hdr = src[i]
        i += 1
        if hdr & 0x80:
            raise TlmError("pack7 header has MSB set")
        chunk = src[i:i + 7]
        for j, b in enumerate(chunk):
            if b & 0x80:
                raise TlmError("pack7 data has MSB set")
            out.append(b | (0x80 if hdr & (1 << j) else 0))
        i += len(chunk)
    return bytes(out)


def encode_sysex(cmd: int, payload: bytes) -> bytes:
    body = bytes([PROTO_VERSION, cmd]) + struct.pack("<H", len(payload)) \
        + payload
    frame_body = body + struct.pack("<H", crc16(body))
    return b"\xF0FS" + pack7(frame_body) + b"\xF7"


def decode_sysex(data: bytes):
    """Return (cmd, payload); raise TlmError on any mismatch."""
    if len(data) < 5 or data[0] != 0xF0 or data[1:3] != b"FS" \
            or data[-1] != 0xF7:
        raise TlmError("not a FLIPSIDE SysEx frame")
    body = unpack7(data[3:-1])
    if len(body) < 6:
        raise TlmError("frame too short")
    ver, cmd, length = body[0], body[1], struct.unpack_from("<H", body, 2)[0]
    if ver != PROTO_VERSION:
        raise TlmError(f"proto version {ver}, expected {PROTO_VERSION}")
    if len(body) != 4 + length + 2:
        raise TlmError("frame length mismatch")
    want = struct.unpack_from("<H", body, 4 + length)[0]
    if crc16(body[:4 + length]) != want:
        raise TlmError("CRC mismatch")
    return cmd, body[4:4 + length]


# ---- transports ------------------------------------------------
class FileTransport:
    """Byte-stream device (ALSA rawmidi / serial) carrying SysEx."""

    def __init__(self, path, timeout=2.0):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        self.timeout = timeout

    def exchange(self, sysex: bytes) -> bytes:
        os.write(self.fd, sysex)
        buf = bytearray()
        deadline = time.monotonic() + self.timeout
        started = False
        while time.monotonic() < deadline:
            r, _, _ = select.select([self.fd], [], [], 0.1)
            if not r:
                continue
            chunk = os.read(self.fd, 512)
            for b in chunk:
                if b == 0xF0:
                    started = True
                    buf = bytearray([b])
                elif started:
                    buf.append(b)
                    if b == 0xF7:
                        return bytes(buf)
        raise TlmError("timeout waiting for telemetry reply")

    def close(self):
        os.close(self.fd)


class MockTransport:
    """Simulated device with canned data (demo/tests only)."""

    RAM_BASE = 0x01C08000
    RAM = bytes((i * 7 + 1) & 0xFF for i in range(4096))
    REGS = [(0x10000, 4, "SYS_CON", 0x10), (0x10804, 4, "T4_CNT", 123456),
            (0x11804, 4, "USB_CON1", 0x8000), (0x12E00, 2, "ALNK_CON0", 3)]

    def __init__(self):
        self.log = [(1, 120, 1, 1, 1), (2, 130, 1, 2, 0),
                    (3, 900, 2, 7, 0x60)]
        self.counters = [1, 5000, 160000, 3, 9, 1, 0, 0, 0, 1,
                         40, 38, 0, 2, 0, 950]

    def exchange(self, sysex: bytes) -> bytes:
        cmd, p = decode_sysex(sysex)
        self.counters[6] += 1
        try:
            payload = self._handle(cmd, p)
            return encode_sysex(CMD_RESPONSE, payload)
        except TlmError as e:
            code = int(str(e)) if str(e).isdigit() else 2
            self.counters[7] += 1
            return encode_sysex(CMD_ERROR, bytes([cmd, code]))

    def _handle(self, cmd, p):
        if cmd == CMD_TLM_INFO:
            return (bytes([1]) + struct.pack("<HHII", 64, len(self.log),
                    4, 0) + bytes([len(self.counters), 1, len(self.REGS), 1])
                    + struct.pack("<I", 950))
        if cmd == CMD_TLM_LOG:
            since, want = struct.unpack_from("<I", p)[0], p[4]
            rows = [e for e in self.log if e[0] >= since][:want]
            out = struct.pack("<IIB", 4, 0, len(rows))
            for seq, ms, level, code, arg in rows:
                out += struct.pack("<IIBHiB", seq, ms, level, code, arg, 0)
            return out
        if cmd == CMD_TLM_COUNTERS:
            start = p[0]
            if start >= len(self.counters):
                raise TlmError("2")
            rows = self.counters[start:]
            out = bytes([len(self.counters), start, len(rows)])
            for i, v in enumerate(rows):
                out += bytes([start + i]) + struct.pack("<I", v)
            return out
        if cmd == CMD_TLM_MEM_READ:
            addr, length = struct.unpack_from("<IH", p)
            off = addr - self.RAM_BASE
            if off < 0 or length == 0 or length > MEM_CHUNK_MAX \
                    or off + length > len(self.RAM):
                raise TlmError("3")
            return struct.pack("<IH", addr, length) + self.RAM[off:off + length]
        if cmd == CMD_TLM_REG_LIST:
            start = p[0]
            rows = self.REGS[start:]
            out = bytes([len(self.REGS), start, len(rows)])
            for addr, width, name, _v in rows:
                out += struct.pack("<IB", addr, width) \
                    + name.encode().ljust(12, b"\0")[:12]
            return out
        if cmd == CMD_TLM_REG_READ:
            addr = struct.unpack_from("<I", p)[0]
            for a, width, _n, v in self.REGS:
                if a == addr:
                    return struct.pack("<IBI", addr, width, v)
            raise TlmError("3")
        if cmd == CMD_TLM_FAULT:
            return (bytes([1]) + struct.pack(
                "<8I", 1, 1, 0x02001234, 0x55, 0, 0x01C7A000,
                0x01C7C000, 0x01C79F00)
                + b"".join(struct.pack("<I", 0xA000 + i) for i in range(16))
                + struct.pack("<IB", 800, 7))
        if cmd == CMD_TLM_REGION_LIST:
            return bytes([1, 0, 1]) + struct.pack(
                "<IIB", self.RAM_BASE, len(self.RAM), 1)
        raise TlmError("5")

    def close(self):
        pass


# ---- client ----------------------------------------------------
class Client:
    def __init__(self, transport):
        self.t = transport

    def request(self, cmd, payload=b""):
        rcmd, rpayload = decode_sysex(self.t.exchange(
            encode_sysex(cmd, payload)))
        if rcmd == CMD_ERROR:
            code = rpayload[1] if len(rpayload) > 1 else 0
            raise TlmError(
                f"device rejected cmd 0x{cmd:02X}: "
                f"{ERROR_NAMES.get(code, code)}")
        if rcmd != CMD_RESPONSE:
            raise TlmError(f"unexpected reply cmd 0x{rcmd:02X}")
        return rpayload

    def info(self):
        p = self.request(CMD_TLM_INFO)
        cap, count, nxt, dropped = struct.unpack_from("<HHII", p, 1)
        return {"version": p[0], "log_cap": cap, "log_count": count,
                "log_next_seq": nxt, "log_dropped": dropped,
                "counters": p[13], "regions": p[14], "regs": p[15],
                "fault_valid": bool(p[16]),
                "uptime_ms": struct.unpack_from("<I", p, 17)[0]}

    def log(self, since=0):
        rows, seq = [], since
        while True:
            p = self.request(CMD_TLM_LOG, struct.pack("<IB", seq, 15))
            nxt, dropped, n = struct.unpack_from("<IIB", p)
            for i in range(n):
                e = p[9 + 16 * i:9 + 16 * (i + 1)]
                s, ms, level, code, arg = struct.unpack_from("<IIBHi", e)
                rows.append({"seq": s, "ms": ms, "level": level,
                             "code": code, "arg": arg})
            if n == 0 or rows[-1]["seq"] + 1 >= nxt:
                return rows, dropped
            seq = rows[-1]["seq"] + 1

    def counters(self):
        out, start = {}, 0
        while True:
            p = self.request(CMD_TLM_COUNTERS, bytes([start]))
            total, _s, n = p[0], p[1], p[2]
            for i in range(n):
                cid = p[3 + 5 * i]
                out[cid] = struct.unpack_from("<I", p, 4 + 5 * i)[0]
            if start + n >= total or n == 0:
                return out
            start += n

    def regions(self):
        out, start = [], 0
        while True:
            p = self.request(CMD_TLM_REGION_LIST, bytes([start]))
            total, _s, n = p[0], p[1], p[2]
            for i in range(n):
                base, size = struct.unpack_from("<II", p, 3 + 9 * i)
                out.append({"base": base, "size": size,
                            "kind": p[3 + 9 * i + 8]})
            if start + n >= total or n == 0:
                return out
            start += n

    def regs(self):
        out, start = [], 0
        while True:
            p = self.request(CMD_TLM_REG_LIST, bytes([start]))
            total, _s, n = p[0], p[1], p[2]
            for i in range(n):
                e = p[3 + 17 * i:3 + 17 * (i + 1)]
                addr, width = struct.unpack_from("<IB", e)
                name = e[5:17].split(b"\0")[0].decode("ascii", "replace")
                out.append({"addr": addr, "width": width, "name": name})
            if start + n >= total or n == 0:
                return out
            start += n

    def reg(self, addr):
        p = self.request(CMD_TLM_REG_READ, struct.pack("<I", addr))
        a, width, value = struct.unpack_from("<IBI", p)
        return a, width, value

    def mem(self, addr, length):
        out = bytearray()
        while length > 0:
            chunk = min(length, MEM_CHUNK_MAX)
            p = self.request(CMD_TLM_MEM_READ,
                             struct.pack("<IH", addr, chunk))
            a, n = struct.unpack_from("<IH", p)
            if a != addr or n != chunk or len(p) != 6 + chunk:
                raise TlmError("mem reply mismatch")
            out.extend(p[6:])
            addr += chunk
            length -= chunk
        return bytes(out)

    def fault(self):
        p = self.request(CMD_TLM_FAULT)
        vals = struct.unpack_from("<8I", p, 1)
        regs = [struct.unpack_from("<I", p, 33 + 4 * i)[0]
                for i in range(16)]
        return {"valid": bool(p[0]), "count": vals[0], "vec": vals[1],
                "rets": vals[2], "psr": vals[3], "icfg": vals[4],
                "usp": vals[5], "ssp": vals[6], "sp": vals[7],
                "regs": regs,
                "uptime_ms": struct.unpack_from("<I", p, 97)[0],
                "preset_slot": p[101]}


def hexdump(data, base):
    lines = []
    for i in range(0, len(data), 16):
        chunk = data[i:i + 16]
        hexs = " ".join(f"{b:02X}" for b in chunk)
        text = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        lines.append(f"{base + i:08X}  {hexs:<47}  {text}")
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--device", help="raw MIDI / serial device path")
    ap.add_argument("--mock", action="store_true",
                    help="simulated device (demo/tests)")
    ap.add_argument("--timeout", type=float, default=2.0)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("info")
    lg = sub.add_parser("log")
    lg.add_argument("--since", type=int, default=0)
    sub.add_parser("counters")
    sub.add_parser("regions")
    sub.add_parser("regs")
    rg = sub.add_parser("reg")
    rg.add_argument("addr", type=lambda s: int(s, 0))
    mm = sub.add_parser("mem")
    mm.add_argument("addr", type=lambda s: int(s, 0))
    mm.add_argument("length", type=lambda s: int(s, 0))
    mm.add_argument("-o", "--out", help="write raw bytes to file")
    sub.add_parser("fault")
    dp = sub.add_parser("dump")
    dp.add_argument("dir")
    args = ap.parse_args(argv)

    if args.mock:
        transport = MockTransport()
    elif args.device:
        transport = FileTransport(args.device, args.timeout)
    else:
        ap.error("pass --device PATH or --mock")
    c = Client(transport)
    try:
        if args.cmd == "info":
            for k, v in c.info().items():
                print(f"{k}: {v}")
        elif args.cmd == "log":
            rows, dropped = c.log(args.since)
            for r in rows:
                level = LEVEL_NAMES[r["level"]] \
                    if r["level"] < len(LEVEL_NAMES) else r["level"]
                event = EVENT_NAMES.get(r["code"], f"0x{r['code']:04X}")
                print(f"#{r['seq']} {r['ms']:>10} ms {level:<5} "
                      f"{event} arg={r['arg']}")
            if dropped:
                print(f"({dropped} older entries overwritten)")
        elif args.cmd == "counters":
            for cid, v in sorted(c.counters().items()):
                name = COUNTER_NAMES[cid] if cid < len(COUNTER_NAMES) \
                    else f"ctr{cid}"
                print(f"{name}: {v}")
        elif args.cmd == "regions":
            for r in c.regions():
                print(f"0x{r['base']:08X} size 0x{r['size']:X} "
                      f"{REGION_KINDS.get(r['kind'], r['kind'])}")
        elif args.cmd == "regs":
            for r in c.regs():
                try:
                    _a, _w, v = c.reg(r["addr"])
                    val = f"0x{v:0{r['width'] * 2}X}"
                except TlmError as e:
                    val = f"({e})"
                print(f"0x{r['addr']:08X} {r['name']:<12} "
                      f"w{r['width']} = {val}")
        elif args.cmd == "reg":
            a, w, v = c.reg(args.addr)
            print(f"0x{a:08X} w{w} = 0x{v:0{w * 2}X} ({v})")
        elif args.cmd == "mem":
            data = c.mem(args.addr, args.length)
            if args.out:
                with open(args.out, "wb") as fh:
                    fh.write(data)
                print(f"wrote {len(data)} bytes to {args.out}")
            else:
                print(hexdump(data, args.addr))
        elif args.cmd == "fault":
            f = c.fault()
            if not f["valid"]:
                print("no fault recorded")
            else:
                for k in ("count", "vec", "rets", "psr", "icfg",
                          "usp", "ssp", "sp", "uptime_ms",
                          "preset_slot"):
                    print(f"{k}: {f[k]}" if k in
                          ("count", "vec", "uptime_ms", "preset_slot")
                          else f"{k}: 0x{f[k]:08X}")
                for i, v in enumerate(f["regs"]):
                    print(f"r{i}: 0x{v:08X}")
        elif args.cmd == "dump":
            os.makedirs(args.dir, exist_ok=True)
            with open(os.path.join(args.dir, "info.txt"), "w") as fh:
                for k, v in c.info().items():
                    fh.write(f"{k}: {v}\n")
            rows, dropped = c.log()
            with open(os.path.join(args.dir, "log.txt"), "w") as fh:
                fh.write(f"dropped: {dropped}\n")
                for r in rows:
                    fh.write(f"#{r['seq']} {r['ms']} ms level="
                             f"{r['level']} code={r['code']} "
                             f"arg={r['arg']}\n")
            with open(os.path.join(args.dir, "counters.txt"), "w") as fh:
                for cid, v in sorted(c.counters().items()):
                    name = COUNTER_NAMES[cid] \
                        if cid < len(COUNTER_NAMES) else f"ctr{cid}"
                    fh.write(f"{name}: {v}\n")
            with open(os.path.join(args.dir, "fault.txt"), "w") as fh:
                fh.write(repr(c.fault()) + "\n")
            with open(os.path.join(args.dir, "regs.txt"), "w") as fh:
                for r in c.regs():
                    try:
                        _a, _w, v = c.reg(r["addr"])
                        fh.write(f"0x{r['addr']:08X} {r['name']} "
                                 f"= 0x{v:X}\n")
                    except TlmError as e:
                        fh.write(f"0x{r['addr']:08X} {r['name']} "
                                 f"({e})\n")
            for r in c.regions():
                path = os.path.join(
                    args.dir,
                    f"mem_{r['base']:08X}_{r['size']:X}.bin")
                with open(path, "wb") as fh:
                    fh.write(c.mem(r["base"], r["size"]))
                print(f"{path}: {r['size']} bytes")
            print(f"dump written to {args.dir} "
                  "(treat as private: RAM may hold bond keys)")
    except TlmError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    finally:
        transport.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
