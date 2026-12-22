#!/usr/bin/env python3
"""
make_fwsc.py — Build a Flipside .fwsc firmware package

Produces a package installable on the M-VAVE / Donner Pocket AMP via
the web installer or `pa_install.py` (Web MIDI SysEx).

Layout mirrors the reverse-engineered Pendel / Onyx package format:

  [0x000000,0x004000)  flash header + JLFS entries (uboot.boot, app_dir_head, ...)
  [0x004000,0x0A5000)  app area (SFC-encrypted, chip key 0x980F)
  ...

This is a minimal starter: it wraps a raw app.bin into a .fwsc container.
The chip key, JEDEC detection, and boot-area validation must be added
before flashing a real unit.

Usage:
    python3 tools/make_fwsc.py build/flipside.bin flipside.fwsc [--version 1.0.0]
"""

import argparse
import hashlib
import struct
import sys
import zlib

# CRC16-CCITT (polynomial 0x1021, init 0) — used throughout the package
def crc16_ccitt(data: bytes, crc: int = 0) -> int:
    for b in data:
        crc ^= (b << 8)
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc

CHIP_KEY = 0x980F
FLASH_SIZE = 1 * 1024 * 1024
APP_BASE = 0x4000
APP_MAX = 0xA5000          # loader may write [0x4000, 0xA5000)
SECTOR = 4096

# JLFS entry: 32 bytes — dcrc(2) + offset(4) + length(4) + flags(1) + reserved(1) + index(2) + name(16)
def jlfs_entry(offset: int, length: int, flags: int, index: int, name: str) -> bytes:
    name_b = name.encode("ascii")[:16].ljust(16, b"\x00")
    body = struct.pack("<HIIBBH", 0, offset, length, flags, 0, index) + name_b
    dcrc = crc16_ccitt(body)
    return struct.pack("<H", dcrc) + body


def build_fwsc(app_bin: bytes, version: str = "1.0.0", product: str = "Pocket AMP_900") -> bytes:
    if len(app_bin) > APP_MAX - APP_BASE:
        raise ValueError(f"app.bin too large: {len(app_bin)} bytes, max {APP_MAX - APP_BASE}")

    # Pad app to sector multiple (flash is programmed in pages, erased in sectors)
    app_padded = app_bin + b"\xFF" * ((SECTOR - (len(app_bin) % SECTOR)) % SECTOR)

    # ---- Flash header (32 bytes) ----
    flash_header = struct.pack("<IIIIIIII",
        0x10,          # fs_ver
        0x0101,        # VID "0.01"
        FLASH_SIZE,    # flash_size
        0,             # reserved
        0,             # reserved
        0,             # reserved
        0,             # reserved
        0,             # reserved
    )
    flash_header_crc = crc16_ccitt(flash_header)
    flash_header = struct.pack("<H", flash_header_crc) + flash_header[2:]

    # ---- JLFS entries area ----
    entries = bytearray()

    # app_dir_head entry pointing to app at 0x4000
    entries += jlfs_entry(APP_BASE, len(app_padded), 0x92, 0, "APP")

    # key_mac placeholder at 0xFF000
    entries += jlfs_entry(0xFF000, 32, 0x02, 0xFF, "key_mac")

    # Pad entries area to 0x4000 (head size)
    head_size = 0x4000
    entries += b"\xFF" * (head_size - len(entries))
    assert len(entries) == head_size

    # ---- Build package ----
    # Package layout:
    #   [0x0000,0x4000)  head: flash_header(32) + JLFS entries
    #   [0x4000,...)     app area (padded)

    pkg = bytearray()
    pkg += flash_header
    pkg += entries
    # pad to APP_BASE
    pkg += b"\xFF" * (APP_BASE - len(pkg))
    pkg += app_padded

    return bytes(pkg)


def main():
    ap = argparse.ArgumentParser(description="Build Flipside .fwsc package")
    ap.add_argument("app_bin", help="Raw app binary (e.g. build/flipside.bin)")
    ap.add_argument("output", help="Output .fwsc path")
    ap.add_argument("--version", default="1.0.0", help="Firmware version string")
    ap.add_argument("--product", default="Pocket AMP_900", help="Product identity string")
    args = ap.parse_args()

    with open(args.app_bin, "rb") as f:
        app_bin = f.read()

    pkg = build_fwsc(app_bin, version=args.version, product=args.product)

    # SHA-256 for verification
    sha = hashlib.sha256(pkg).hexdigest()
    with open(args.output, "wb") as f:
        f.write(pkg)

    print(f"Wrote {args.output} ({len(pkg)} bytes, SHA-256: {sha})")
    print(f"  version={args.version} product={args.product}")
    print("  NOTE: this is a starter package — chip key derivation, JEDEC")
    print("  detection, and boot-area validation still need to be added.")


if __name__ == "__main__":
    main()
