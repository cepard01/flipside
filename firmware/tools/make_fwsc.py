#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
make_fwsc.py -- Build, verify, and simulate installing a FLIPSIDE .fwsc package.

WARNING: packages are plaintext by default (encrypted=false). With
--encrypt the app area is SFC-encoded with the algorithm documented in
reverse-engineering/notes/03-onyx-platform.md (32-byte blocks, per-block
key 0x980F ^ (((addr-0x4000)>>2) & 0xFFFF), LFSR poly 0x1021; the RE
notes report decoding a real package with all CRCs matching, but no
captured plaintext/ciphertext vector is committed in this repo, so the
encoding is NOT verified against hardware). Either way this container is
not the vendor UFW format, has not been verified installable on real
hardware, and must NOT be flashed to a real unit. Verify/simulate only
check this tool's own format and a NOR model.

Package layout (all integers little-endian):

    [0x000000, 0x004000)  head area, exactly 0x4000 bytes:
                            [0x0000, 0x0020)  flash header (32 bytes)
                            [0x0020, ...)     JLFS entries (32 bytes each)
                            [0x3F00, 0x3F8C)  FLIPSIDE manifest (see below)
                            everything else   0xFF padding
    [0x004000, ...)       app area: the raw app binary, padded with 0xFF
                          to a multiple of the 4096-byte sector size.
                          The app must end by 0xA5000, so the unpadded app
                          is at most 0xA5000 - 0x4000 = 0xA1000 bytes.

JLFS entries are 32 bytes: a CRC16-CCITT (polynomial 0x1021, init 0)
followed by struct "<HIIBBH" (dcrc, offset, length, flags, reserved,
index) and a 16-byte NUL-padded ASCII name.

Manifest layout at head offset 0x3F00, struct "<8sHHHHIIIIII32s32s32sI",
140 bytes total, ending at 0x3F8C so it cannot collide with the JLFS
entries at the start of the head or overflow the head area:

    offset  size  field
    0       8     magic, b"FLIPFWSC"
    8       2     format version (1)
    10      2     flags; bit 0 = SFC-encrypted app area
    12      2     chip key (0x980F)
    14      2     reserved (0)
    16      4     app base address (0x4000)
    20      4     OTA staging address (0xB8000)
    24      4     app size, unpadded
    28      4     app size, padded to a sector multiple
    32      4     package size (head + padded app)
    36      4     CRC32 (zlib) of the unpadded app
    40      32    SHA-256 of the unpadded app
    72      32    version string, ASCII, NUL-padded
    104     32    product string, ASCII, NUL-padded
    136     4     CRC32 (zlib) of manifest bytes [0, 136)

Install simulation choice: simulate_install() models a sector-at-a-time
install. Each package sector is first written to the first OTA staging
sector (0xB8000) and read back, then the destination sector is erased and
the staged bytes are written there and read back. App sectors are
installed before head sectors, so the head (with the manifest) is only
committed once the app is in place. The staging sector is reused as a
bounce buffer because a whole package can be larger than the staging area
[0xB8000, 0x100000); this is a simulation model, not a claim about how a
real loader behaves.

OTA staging simulation (--simulate-ota, simulate_ota below):
models the two-stage update flow traced in
reverse-engineering/notes/01-pendel-platform.md section 8 on the
NOR model only -- stage a caller-supplied loader image into
[0xB8000, 0xBD000) with its JLFS head written last, program the
112-byte UPDATA_PARM record at 0xBCF00, decide the next boot
(app / loader / recovery) from the record + loader CRCs, then
run the loader stage: install app sectors only (boot head,
preset bank, BTIF/OTP/USR/key_mac preserved; bank overlap
refused), skip already-equal sectors, invalidate the record
and erase staging. Power cuts can be injected after any
mutating operation; the matrix test proves every cut either
boots the old app intact, resumes in the loader, or boots the
completed new app -- never a torn app, never recovery. This
is a simulation of traced behaviour with synthetic loader
bytes: it builds no vendor package, writes no hardware, and
proves nothing about vendor-loader acceptance.

Usage:
    python3 tools/make_fwsc.py app.bin out.fwsc [--version X] [--product Y]
    python3 tools/make_fwsc.py --verify out.fwsc
    python3 tools/make_fwsc.py --simulate-install out.fwsc
    python3 tools/make_fwsc.py --dry-run out.fwsc
    python3 tools/make_fwsc.py --vendor-dry-run any.fwsc
    python3 tools/make_fwsc.py --simulate-ota out.fwsc --loader loader.bin

--dry-run validates the package, runs the NOR install simulation in
memory, and prints the sector plan plus every reason the package is
still NOT flashable (container is not vendor UFW, the package head is
not a boot head with SPL/isd_config, SFC is unproven or the app is
plaintext, preset-bank overlap, staging-sector reuse) and the
vendor-shape gap list. It writes nothing. Exit 0 means "plan
computed", never "permission to flash" (see docs/flash-safety.md).

--vendor-dry-run is read-only validation of a *vendor-shaped*
container (inspect_vendor_fwsc / classify_fwsc below), built only
from traced facts (emulator loader behaviour and the stock
directory in docs/sfc-research-notes.md): marker header blocks,
masked UFW directory, type-0 flash image, boot JLFS heads
(isd_config.ini chip key, app_dir_head), SFC-scrambled app area
with its directory (app.bin required). It never builds a vendor
package and has no write/flash mode: "vendor-shaped" means the
emulator-loader model accepts the shape, vendor-loader acceptance
stays UNVERIFIED, and known integrity gaps (identity markers and
app-area bytes are not CRC-checked by the traced unpack) are
reported as warnings, never hidden.
"""

import argparse
import hashlib
import os
import struct
import sys
import zlib
from dataclasses import dataclass

# --- Flash map (known facts for the target) ---------------------------------
FLASH_SIZE = 1 * 1024 * 1024        # 1 MiB
HEAD_SIZE = 0x4000                  # head/JLFS area is [0, 0x4000)
APP_BASE = 0x4000
APP_MAX_END = 0xA5000               # app area is [0x4000, 0xA5000)
OTA_STAGING = 0xB8000
CHIP_KEY = 0x980F
SECTOR = 4096
# FLIPSIDE preset journal carved from the app-area tail
# (docs/flash-safety.md): a package whose padded app reaches it would
# erase presets on install; bank preservation is not implemented.
PRESET_BANK = (0x65000, APP_MAX_END)
DEFAULT_PRODUCT = "Pocket AMP_900"

APP_MAX_SIZE = APP_MAX_END - APP_BASE
FLASH_HEADER_SIZE = 32
JLFS_ENTRY_SIZE = 32

# --- Manifest ----------------------------------------------------------------
MANIFEST_MAGIC = b"FLIPFWSC"
MANIFEST_FORMAT_VERSION = 1
MANIFEST_OFFSET = 0x3F00            # inside the head, clear of the entries
MANIFEST_STRUCT = struct.Struct("<8sHHHHIIIIII32s32s32sI")
MANIFEST_SIZE = MANIFEST_STRUCT.size            # 140 bytes, ends at 0x3F8C
MANIFEST_CRC_OFFSET = MANIFEST_SIZE - 4         # CRC32 covers [0, 136)
FLAG_ENCRYPTED = 0x0001

assert MANIFEST_OFFSET + MANIFEST_SIZE <= HEAD_SIZE

WARNING = (
    "WARNING: this container is not the vendor UFW format and is not "
    "verified installable on real hardware. Do not flash it."
)


def crc16_ccitt(data: bytes, crc: int = 0) -> int:
    """CRC16-CCITT, polynomial 0x1021, init 0 (as used by JLFS entries)."""
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def sfc_crypt(data: bytes, base_addr: int = APP_BASE,
              chip_key: int = CHIP_KEY) -> bytes:
    """SFC app-area encoding (self-inverse XOR stream, original code).

    Documented in reverse-engineering/notes/03-onyx-platform.md: the app
    area is processed in 32-byte blocks; a block at flash address A starts
    with key k0 = chip_key ^ (((A - APP_BASE) >> 2) & 0xFFFF); each byte
    is XORed with k & 0xFF, then k advances as an LFSR:
    k = ((k << 1) ^ (0x1021 if k & 0x8000 else 0)) & 0xFFFF.
    Encrypt and decrypt are the same operation. NOT verified against a
    captured vector in this repo (see module WARNING).

    base_addr must be a 32-byte block boundary at or after APP_BASE
    inside the 1 MiB flash: the documented formula reseeds per block
    from its flash address, so a mid-block start has no defined
    keystream offset and is refused instead of guessed."""
    if not 0 <= chip_key <= 0xFFFF:
        raise ValueError(f"chip key out of 16-bit range: {chip_key!r}")
    if base_addr < APP_BASE or (base_addr - APP_BASE) % 32 != 0:
        raise ValueError(
            f"SFC base address 0x{base_addr:X} is not a 32-byte block "
            f"boundary at or after the app base 0x{APP_BASE:X}")
    if base_addr + len(data) > FLASH_SIZE:
        raise ValueError(
            f"SFC range [0x{base_addr:X}, 0x{base_addr + len(data):X}) "
            f"exceeds the 1 MiB flash")
    out = bytearray(len(data))
    for block_start in range(0, len(data), 32):
        addr = base_addr + block_start
        k = chip_key ^ (((addr - APP_BASE) >> 2) & 0xFFFF)
        for i in range(block_start, min(block_start + 32, len(data))):
            out[i] = data[i] ^ (k & 0xFF)
            k = ((k << 1) ^ (0x1021 if k & 0x8000 else 0)) & 0xFFFF
    return bytes(out)


def jlfs_entry(offset: int, length: int, flags: int, index: int, name: str) -> bytes:
    """One 32-byte JLFS entry: CRC16 + struct <HIIBBH + 16-byte name."""
    name_b = name.encode("ascii")[:16].ljust(16, b"\x00")
    body = struct.pack("<HIIBBH", 0, offset, length, flags, 0, index) + name_b
    entry = struct.pack("<H", crc16_ccitt(body)) + body
    assert len(entry) == JLFS_ENTRY_SIZE
    return entry


def _fixed_ascii(value: str, field: str, size: int = 32) -> bytes:
    try:
        raw = value.encode("ascii")
    except UnicodeEncodeError as exc:
        raise ValueError(f"{field} must be ASCII: {value!r}") from exc
    if len(raw) > size:
        raise ValueError(f"{field} too long: {len(raw)} bytes, max {size}")
    if any(not 0x20 <= b <= 0x7E for b in raw):
        raise ValueError(
            f"{field} must be printable ASCII without NUL/control "
            f"characters: {value!r}")
    return raw.ljust(size, b"\x00")


def _decode_fixed_ascii(raw: bytes, field: str) -> str:
    # Canonical form only: printable ASCII, then NUL padding to the
    # end of the field. Garbage after the first NUL (or control bytes
    # before it) is a corrupted/non-canonical manifest, not a string
    # to silently truncate.
    text, sep, pad = raw.partition(b"\x00")
    if sep and pad != b"\x00" * len(pad):
        raise ValueError(
            f"manifest {field} has non-NUL bytes after its terminator")
    if any(not 0x20 <= b <= 0x7E for b in text):
        raise ValueError(
            f"manifest {field} is not printable ASCII: {text!r}")
    return text.decode("ascii")


def _padded_size(size: int) -> int:
    return size + ((SECTOR - (size % SECTOR)) % SECTOR)


def _build_manifest(app_bin: bytes, app_padded_size: int, package_size: int,
                    version: str, product: str,
                    encrypted: bool = False) -> bytes:
    fields = MANIFEST_STRUCT.pack(
        MANIFEST_MAGIC,
        MANIFEST_FORMAT_VERSION,
        FLAG_ENCRYPTED if encrypted else 0,
        CHIP_KEY,
        0,                                  # reserved
        APP_BASE,
        OTA_STAGING,
        len(app_bin),
        app_padded_size,
        package_size,
        zlib.crc32(app_bin) & 0xFFFFFFFF,
        hashlib.sha256(app_bin).digest(),
        _fixed_ascii(version, "version"),
        _fixed_ascii(product, "product"),
        0,                                  # manifest CRC32, filled in below
    )
    manifest_crc = zlib.crc32(fields[:MANIFEST_CRC_OFFSET]) & 0xFFFFFFFF
    return fields[:MANIFEST_CRC_OFFSET] + struct.pack("<I", manifest_crc)


def build_fwsc(app_bin: bytes, version: str = "1.0.0",
               product: str = DEFAULT_PRODUCT,
               encrypt: bool = False) -> bytes:
    """Wrap a raw app binary in a .fwsc package (see WARNING)."""
    if not app_bin:
        raise ValueError("app binary is empty")
    if len(app_bin) > APP_MAX_SIZE:
        raise ValueError(
            f"app binary too large: {len(app_bin)} bytes, max {APP_MAX_SIZE} "
            f"(app area [0x{APP_BASE:X}, 0x{APP_MAX_END:X}))"
        )

    app_padded_size = _padded_size(len(app_bin))
    app_padded = app_bin + b"\xFF" * (app_padded_size - len(app_bin))
    package_size = HEAD_SIZE + app_padded_size

    # Flash header (32 bytes), first two bytes replaced by its CRC16.
    flash_header = struct.pack(
        "<IIIIIIII",
        0x10,           # fs_ver
        0x0101,         # VID "0.01"
        FLASH_SIZE,     # flash_size
        0, 0, 0, 0, 0,  # reserved
    )
    flash_header = struct.pack("<H", crc16_ccitt(flash_header)) + flash_header[2:]
    assert len(flash_header) == FLASH_HEADER_SIZE

    entries = (
        jlfs_entry(APP_BASE, app_padded_size, 0x92, 0, "APP")
        + jlfs_entry(0xFF000, 32, 0x02, 0xFF, "key_mac")
    )

    # Head is exactly HEAD_SIZE: header + entries at the start, manifest at
    # MANIFEST_OFFSET, 0xFF everywhere else. Nothing may overflow into the
    # app area at APP_BASE.
    head = bytearray(b"\xFF" * HEAD_SIZE)
    head[0:FLASH_HEADER_SIZE] = flash_header
    entries_end = FLASH_HEADER_SIZE + len(entries)
    if entries_end > MANIFEST_OFFSET:
        raise ValueError("JLFS entries would collide with the manifest")
    head[FLASH_HEADER_SIZE:entries_end] = entries
    manifest = _build_manifest(app_bin, app_padded_size, package_size,
                               version, product, encrypted=encrypt)
    head[MANIFEST_OFFSET:MANIFEST_OFFSET + MANIFEST_SIZE] = manifest

    stored_app = sfc_crypt(app_padded) if encrypt else app_padded
    package = bytes(head) + stored_app
    assert len(package) == package_size
    if not encrypt:
        assert package[APP_BASE:APP_BASE + len(app_bin)] == app_bin
    return package


@dataclass(frozen=True)
class PackageInfo:
    """Validated manifest contents plus the extracted app bytes."""

    format_version: int
    encrypted: bool
    chip_key: int
    app_base: int
    ota_staging: int
    app_size: int
    app_padded_size: int
    package_size: int
    app_crc32: int
    app_sha256: bytes
    version: str
    product: str
    app: bytes

    @property
    def app_sha256_hex(self) -> str:
        return self.app_sha256.hex()


def parse_fwsc(package: bytes) -> PackageInfo:
    """Parse and fully validate a package; raise ValueError on any problem.

    Checks the manifest magic, manifest CRC32, format version, chip key,
    addresses, all recorded sizes against the actual package length, the
    0xFF app padding, and the app CRC32/SHA-256 round-trip.
    """
    if len(package) < HEAD_SIZE:
        raise ValueError(
            f"package truncated: {len(package)} bytes, "
            f"head alone is {HEAD_SIZE} bytes"
        )

    manifest = package[MANIFEST_OFFSET:MANIFEST_OFFSET + MANIFEST_SIZE]
    (magic, format_version, flags, chip_key, reserved, app_base,
     ota_staging, app_size, app_padded_size, package_size, app_crc32,
     app_sha256, version_raw, product_raw,
     manifest_crc32) = MANIFEST_STRUCT.unpack(manifest)

    if magic != MANIFEST_MAGIC:
        raise ValueError(
            f"bad manifest magic at 0x{MANIFEST_OFFSET:X}: {magic!r}, "
            f"expected {MANIFEST_MAGIC!r}"
        )
    actual_manifest_crc = zlib.crc32(manifest[:MANIFEST_CRC_OFFSET]) & 0xFFFFFFFF
    if manifest_crc32 != actual_manifest_crc:
        raise ValueError(
            f"manifest CRC32 mismatch: recorded 0x{manifest_crc32:08X}, "
            f"computed 0x{actual_manifest_crc:08X} (manifest corrupted)"
        )
    if format_version != MANIFEST_FORMAT_VERSION:
        raise ValueError(
            f"unsupported manifest format version {format_version}, "
            f"expected {MANIFEST_FORMAT_VERSION}"
        )
    if chip_key != CHIP_KEY:
        raise ValueError(
            f"wrong chip key: package is for 0x{chip_key:04X}, "
            f"this target needs 0x{CHIP_KEY:04X}"
        )
    if flags & ~FLAG_ENCRYPTED:
        raise ValueError(f"unknown manifest flags: 0x{flags:04X}")
    if reserved != 0:
        raise ValueError(
            f"manifest reserved field is 0x{reserved:04X}, expected 0")
    encrypted = bool(flags & FLAG_ENCRYPTED)
    if app_base != APP_BASE:
        raise ValueError(
            f"wrong app base: 0x{app_base:X}, expected 0x{APP_BASE:X}"
        )
    if ota_staging != OTA_STAGING:
        raise ValueError(
            f"wrong OTA staging address: 0x{ota_staging:X}, "
            f"expected 0x{OTA_STAGING:X}"
        )
    if app_size == 0:
        raise ValueError("manifest records an empty app")
    if app_size > APP_MAX_SIZE:
        raise ValueError(
            f"app too large: {app_size} bytes, max {APP_MAX_SIZE} "
            f"(app area [0x{APP_BASE:X}, 0x{APP_MAX_END:X}))"
        )
    if app_padded_size != _padded_size(app_size):
        raise ValueError(
            f"app padded size {app_padded_size} is not {app_size} rounded "
            f"up to a {SECTOR}-byte sector multiple"
        )
    if package_size != HEAD_SIZE + app_padded_size:
        raise ValueError(
            f"package size field {package_size} != head {HEAD_SIZE} + "
            f"padded app {app_padded_size}"
        )
    if len(package) < package_size:
        raise ValueError(
            f"package truncated: {len(package)} bytes present, "
            f"manifest records {package_size}"
        )
    if len(package) > package_size:
        raise ValueError(
            f"package has {len(package) - package_size} trailing bytes "
            f"beyond the recorded size {package_size}"
        )

    # --- Head validation: flash header, JLFS entries, 0xFF padding ---
    # (Fuzzing showed mutations in the head were previously accepted:
    # the parser must validate every byte it claims to verify.)
    header = package[:FLASH_HEADER_SIZE]
    stored_hcrc = struct.unpack_from("<H", header, 0)[0]
    # Builder CRCs the header before replacing its first two bytes.
    expected_header = struct.pack(
        "<IIIIIIII", 0x10, 0x0101, FLASH_SIZE, 0, 0, 0, 0, 0)
    if header[2:] != expected_header[2:]:
        raise ValueError("flash header fields do not match this target")
    if stored_hcrc != crc16_ccitt(expected_header):
        raise ValueError("flash header CRC16 mismatch")
    entries = (
        jlfs_entry(APP_BASE, app_padded_size, 0x92, 0, "APP")
        + jlfs_entry(0xFF000, 32, 0x02, 0xFF, "key_mac")
    )
    entries_end = FLASH_HEADER_SIZE + len(entries)
    if package[FLASH_HEADER_SIZE:entries_end] != entries:
        raise ValueError("JLFS entries do not match manifest/app layout")
    pad1 = package[entries_end:MANIFEST_OFFSET]
    pad2 = package[MANIFEST_OFFSET + MANIFEST_SIZE:HEAD_SIZE]
    if pad1 != b"\xFF" * len(pad1) or pad2 != b"\xFF" * len(pad2):
        raise ValueError("head padding is not all 0xFF")

    stored = package[APP_BASE:APP_BASE + app_padded_size]
    plain = sfc_crypt(stored) if encrypted else stored
    app = plain[:app_size]
    padding = plain[app_size:]
    if padding != b"\xFF" * len(padding):
        raise ValueError("app padding after the app binary is not all 0xFF")

    actual_crc32 = zlib.crc32(app) & 0xFFFFFFFF
    if actual_crc32 != app_crc32:
        raise ValueError(
            f"app CRC32 mismatch: recorded 0x{app_crc32:08X}, "
            f"computed 0x{actual_crc32:08X} (app corrupted)"
        )
    actual_sha256 = hashlib.sha256(app).digest()
    if actual_sha256 != app_sha256:
        raise ValueError(
            f"app SHA-256 mismatch: recorded {app_sha256.hex()}, "
            f"computed {actual_sha256.hex()} (app corrupted)"
        )

    return PackageInfo(
        format_version=format_version,
        encrypted=encrypted,
        chip_key=chip_key,
        app_base=app_base,
        ota_staging=ota_staging,
        app_size=app_size,
        app_padded_size=app_padded_size,
        package_size=package_size,
        app_crc32=app_crc32,
        app_sha256=app_sha256,
        version=_decode_fixed_ascii(version_raw, "version"),
        product=_decode_fixed_ascii(product_raw, "product"),
        app=app,
    )


def verify_fwsc(package: bytes) -> PackageInfo:
    """Validate a package and return its PackageInfo (see parse_fwsc)."""
    return parse_fwsc(package)


class NorFlash:
    """Software model of NOR flash.

    Erased state is 0xFF. Writing can only clear bits (mem &= data): a bit
    that is 0 stays 0 until its whole sector is erased back to 0xFF. So
    writing 0xF0 over 0x0F without erasing yields 0x00, not 0xF0.
    """

    def __init__(self, size: int = FLASH_SIZE):
        if size <= 0 or size % SECTOR != 0:
            raise ValueError(
                f"flash size must be a positive multiple of {SECTOR}: {size}"
            )
        self.size = size
        self._mem = bytearray(b"\xFF" * size)

    def __len__(self) -> int:
        return self.size

    def _check_bounds(self, address: int, length: int) -> None:
        if address < 0 or length < 0 or address + length > self.size:
            raise ValueError(
                f"flash access out of bounds: address 0x{address:X}, "
                f"length {length}, flash size 0x{self.size:X}"
            )

    def read(self, address: int, length: int) -> bytes:
        self._check_bounds(address, length)
        return bytes(self._mem[address:address + length])

    def write(self, address: int, data: bytes) -> None:
        """Program bytes; only clears bits (1 -> 0), never sets them."""
        self._check_bounds(address, len(data))
        for i, byte in enumerate(data):
            self._mem[address + i] &= byte

    def erase_sector(self, sector_index: int) -> None:
        """Erase one 4096-byte sector (by index) back to all 0xFF."""
        if not 0 <= sector_index < self.size // SECTOR:
            raise ValueError(
                f"sector index out of bounds: {sector_index}, "
                f"flash has {self.size // SECTOR} sectors"
            )
        start = sector_index * SECTOR
        self._mem[start:start + SECTOR] = b"\xFF" * SECTOR


def simulate_install(package: bytes, flash: NorFlash | None = None) -> NorFlash:
    """Simulate installing a package into a NorFlash and verify readback.

    Sector-at-a-time through the first OTA staging sector (see module
    docstring): stage + read back, erase destination, write + read back.
    App sectors go first, head sectors last. Destination sectors are
    erased before writing, so installing over dirty (non-0xFF) flash works;
    without that erase, NOR writes could not set bits back to 1.

    Returns the flash, whose [0, len(package)) then equals the package.
    Raises ValueError for an invalid package or a too-small flash, and
    RuntimeError if a readback does not match what was written.
    """
    info = parse_fwsc(package)
    if flash is None:
        flash = NorFlash()
    if flash.size < len(package) or flash.size < OTA_STAGING + SECTOR:
        raise ValueError(
            f"flash too small for simulation: 0x{flash.size:X} bytes, need "
            f"room for the {len(package)}-byte package and the staging "
            f"sector at 0x{OTA_STAGING:X}"
        )
    assert len(package) % SECTOR == 0  # head + sector-padded app

    app_offsets = range(APP_BASE, len(package), SECTOR)
    head_offsets = range(0, HEAD_SIZE, SECTOR)
    for offset in list(app_offsets) + list(head_offsets):
        chunk = package[offset:offset + SECTOR]

        flash.erase_sector(OTA_STAGING // SECTOR)
        flash.write(OTA_STAGING, chunk)
        staged = flash.read(OTA_STAGING, SECTOR)
        if staged != chunk:
            raise RuntimeError(
                f"staging readback mismatch for package offset 0x{offset:X}"
            )

        flash.erase_sector(offset // SECTOR)
        flash.write(offset, staged)
        if flash.read(offset, SECTOR) != chunk:
            raise RuntimeError(
                f"install readback mismatch at flash address 0x{offset:X}"
            )

    if flash.read(0, len(package)) != package:
        raise RuntimeError("installed head+app does not match the package")
    installed = flash.read(APP_BASE, info.app_padded_size)
    if info.encrypted:
        installed = sfc_crypt(installed)
    if installed[:info.app_size] != info.app:
        raise RuntimeError("installed app does not match the packaged app")
    return flash


# --- OTA staging simulation (two-stage, NOR model only) ---------------------
# Traced facts modelled (reverse-engineering/notes/01-pendel-platform.md
# section 8; behaviour facts only, no vendor/Pendel code): the running
# firmware stages the loader into [0xB8000, 0xBD000) -- erase the five
# sectors, program the body, read back and CRC16 it, and only then write
# the 32-byte JLFS head ("LOADER.BIN", attr 0x41, size body+32) at the
# staging base. After the host confirms, it programs the 112-byte
# UPDATA_PARM record at OTA_RES=0xBCF00 (inside the last staging sector,
# past the largest loader body): CRC16 at +0 over bytes [2, 80),
# 0x5A0D at +2, 0x5A01 at +4, "AT" at +6, loader identity at +8
# (<=63 bytes), OTA area address at +72. The SPL recognises a record by
# "AT" plus a nonzero, valid CRC16; a valid record re-enters the loader
# on the next boot, which is what makes a power cut mid-install
# resumable. The loader installs only the app area, skips sectors that
# already match, and at the end invalidates update records and erases
# staging; it never writes the boot head, BTIF, OTP or USR. FLIPSIDE
# adds one refusal of its own: a padded app reaching the preset bank
# [0x65000, 0xA5000) is refused, because bank preservation across an
# update is not implemented (see PRESET_BANK).
#
# The loader bytes are caller-supplied model input (synthetic in tests):
# this simulation proves the staging/record/resume logic against the
# NOR model, never that a real loader or the vendor SPL accepts
# anything. Nothing here writes hardware.

OTA_STAGING_END = 0xBD000
OTA_RECORD = 0xBCF00
OTA_RECORD_SIZE = 112
OTA_RECORD_CRC_SPAN = (2, 80)  # CRC16 covers record[2:80]
LOADER_HEAD_SIZE = 32
LOADER_NAME = "LOADER.BIN"
LOADER_ATTR = 0x41
# Body must end before the record inside the last staging sector.
LOADER_MAX_BODY = OTA_RECORD - (OTA_STAGING + LOADER_HEAD_SIZE)
# Regions an update must preserve byte-for-byte.
OTA_PRESERVED = ((0, HEAD_SIZE), PRESET_BANK, (OTA_STAGING_END, FLASH_SIZE))


class PowerCut(Exception):
    """Simulated power loss after a counted number of mutating ops."""


class _CutFlash:
    """NorFlash proxy counting erase/write ops, cutting power after
    `cut_after` completed ops (None = never). Reads always work:
    the cut is the moment between operations, which is where the
    resume invariants have to hold."""

    def __init__(self, flash: NorFlash, cut_after: int | None):
        self._flash = flash
        self.cut_after = cut_after
        self.ops = 0

    @property
    def size(self) -> int:
        return self._flash.size

    def read(self, address: int, length: int) -> bytes:
        return self._flash.read(address, length)

    def _mutate(self, fn, *args) -> None:
        if self.cut_after is not None and self.ops >= self.cut_after:
            raise PowerCut(f"power cut after {self.ops} ops")
        fn(*args)
        self.ops += 1

    def write(self, address: int, data: bytes) -> None:
        self._mutate(self._flash.write, address, data)

    def erase_sector(self, sector_index: int) -> None:
        self._mutate(self._flash.erase_sector, sector_index)


def _write_pages(flash, address: int, data: bytes) -> None:
    """Program in 256-byte pages (the HAL flash contract)."""
    for off in range(0, len(data), 256):
        flash.write(address + off, data[off:off + 256])


def _loader_head(body: bytes) -> bytes:
    """32-byte JLFS head for the staged loader, data CRC16 in the
    entry's dcrc field, entry CRC16 recomputed over the result."""
    entry = bytearray(jlfs_entry(OTA_STAGING + LOADER_HEAD_SIZE,
                                 LOADER_HEAD_SIZE + len(body),
                                 LOADER_ATTR, 0, LOADER_NAME))
    struct.pack_into("<H", entry, 2, crc16_ccitt(body))
    struct.pack_into("<H", entry, 0, crc16_ccitt(bytes(entry[2:])))
    return bytes(entry)


def _staged_loader_ok(flash) -> bool:
    """Head entry CRC, name/attr/size and body CRC16 all check out."""
    head = flash.read(OTA_STAGING, LOADER_HEAD_SIZE)
    entry_crc, dcrc, offset, length, flags = struct.unpack_from(
        "<HHIIB", head, 0)
    name = head[16:32].split(b"\x00")[0]
    if crc16_ccitt(head[2:]) != entry_crc:
        return False
    if name != LOADER_NAME.encode() or flags != LOADER_ATTR:
        return False
    if offset != OTA_STAGING + LOADER_HEAD_SIZE:
        return False
    if not LOADER_HEAD_SIZE < length <= LOADER_HEAD_SIZE + LOADER_MAX_BODY:
        return False
    body = flash.read(offset, length - LOADER_HEAD_SIZE)
    return crc16_ccitt(body) == dcrc


def build_updata_parm(identity: str) -> bytes:
    """The 112-byte UPDATA_PARM record (layout in the block comment).
    Bytes outside the traced fields are zero in this model; the CRC
    span [2, 80) covers every traced field."""
    raw = identity.encode("ascii")  # raises on non-ASCII
    if not raw or len(raw) > 63:
        raise ValueError(
            f"loader identity must be 1..63 ASCII bytes: {identity!r}")
    rec = bytearray(OTA_RECORD_SIZE)
    struct.pack_into("<HH", rec, 2, 0x5A0D, 0x5A01)
    rec[6:8] = b"AT"
    rec[8:8 + len(raw)] = raw
    struct.pack_into("<I", rec, 72, OTA_STAGING)
    struct.pack_into("<H", rec, 0,
                     crc16_ccitt(bytes(rec[OTA_RECORD_CRC_SPAN[0]:
                                           OTA_RECORD_CRC_SPAN[1]])))
    return bytes(rec)


def _record_valid(flash) -> bool:
    """SPL recognition as traced: "AT" at +6, CRC16 at +0 nonzero
    and valid over [2, 80). The OTA address is checked too: a record
    pointing elsewhere is not one this model staged."""
    rec = flash.read(OTA_RECORD, OTA_RECORD_SIZE)
    crc = struct.unpack_from("<H", rec, 0)[0]
    if rec[6:8] != b"AT" or crc == 0:
        return False
    if crc16_ccitt(rec[OTA_RECORD_CRC_SPAN[0]:
                       OTA_RECORD_CRC_SPAN[1]]) != crc:
        return False
    return struct.unpack_from("<I", rec, 72)[0] == OTA_STAGING


def ota_boot_decision(flash) -> str:
    """What the next boot does, per the traced record logic:
    "app" (no valid record: normal boot, staging ignored),
    "loader" (valid record + intact staged loader: resume the
    update), "recovery" (valid record but the staged loader is
    damaged: the SPL would hand over to a broken loader, so the
    only honest model outcome is recovery/UBOOT, never the app
    with a possibly torn install)."""
    if not _record_valid(flash):
        return "app"
    return "loader" if _staged_loader_ok(flash) else "recovery"


def ota_stage_loader(flash, loader_body: bytes) -> None:
    """Stage 1a: erase staging, program the loader body, verify it,
    write the JLFS head last. A cut anywhere here leaves no valid
    record, so the old app boots and staging is ignored."""
    if not loader_body:
        raise ValueError("loader body is empty")
    if len(loader_body) > LOADER_MAX_BODY:
        raise ValueError(
            f"loader body {len(loader_body)} bytes exceeds staging "
            f"room {LOADER_MAX_BODY} (record at 0x{OTA_RECORD:X})")
    for addr in range(OTA_STAGING, OTA_STAGING_END, SECTOR):
        flash.erase_sector(addr // SECTOR)
    _write_pages(flash, OTA_STAGING + LOADER_HEAD_SIZE, loader_body)
    back = flash.read(OTA_STAGING + LOADER_HEAD_SIZE, len(loader_body))
    if back != loader_body or crc16_ccitt(back) != crc16_ccitt(loader_body):
        raise RuntimeError("staged loader readback mismatch")
    flash.write(OTA_STAGING, _loader_head(loader_body))
    if not _staged_loader_ok(flash):
        raise RuntimeError("staged loader head does not verify")


def ota_write_record(flash, identity: str) -> None:
    """Stage 1b: program UPDATA_PARM. The record area must still be
    erased (it shares the last staging sector with the loader tail);
    programming over non-erased bytes could only clear bits and
    would silently corrupt the record, so it is refused."""
    if flash.read(OTA_RECORD, OTA_RECORD_SIZE) != \
            b"\xFF" * OTA_RECORD_SIZE:
        raise ValueError(
            "update record area is not erased; refusing to program "
            "over it (restage the loader first)")
    flash.write(OTA_RECORD, build_updata_parm(identity))
    if not _record_valid(flash):
        raise RuntimeError("update record does not verify after write")


@dataclass(frozen=True)
class OtaResult:
    ops: int                 # mutating flash ops performed
    sectors_written: int     # app sectors erased+programmed
    sectors_skipped: int     # app sectors already matching
    boot_after: str          # ota_boot_decision at the end
    identity: str


def ota_run_loader(flash, package: bytes,
                   identity: str = "") -> OtaResult:
    """Stage 2: the loader installs the package's app area.

    Refuses to run unless the boot decision is "loader" (a valid
    record and intact staged loader), refuses a padded app that
    reaches the preset bank, writes only app sectors that differ,
    then invalidates the record (zero its CRC) and erases staging.
    A cut before the invalidation re-enters the loader on the next
    boot and resumes by skipping equal sectors; a cut after it
    boots the completed app."""
    decision = ota_boot_decision(flash)
    if decision != "loader":
        raise ValueError(
            f"loader stage refused: boot decision is {decision!r}, "
            "not 'loader' (no valid record / staged loader)")
    info = parse_fwsc(package)
    app_end = APP_BASE + info.app_padded_size
    if app_end > PRESET_BANK[0]:
        raise ValueError(
            f"padded app ends at 0x{app_end:X}, overlapping the "
            f"preset bank [0x{PRESET_BANK[0]:X}, "
            f"0x{PRESET_BANK[1]:X}); bank preservation across an "
            "update is not implemented, refusing to install")
    stored = package[APP_BASE:app_end]  # stored form (SFC if flagged)
    written = skipped = 0
    for off in range(0, info.app_padded_size, SECTOR):
        want = stored[off:off + SECTOR]
        if flash.read(APP_BASE + off, SECTOR) == want:
            skipped += 1
            continue
        flash.erase_sector((APP_BASE + off) // SECTOR)
        _write_pages(flash, APP_BASE + off, want)
        if flash.read(APP_BASE + off, SECTOR) != want:
            raise RuntimeError(
                f"app sector 0x{APP_BASE + off:X} readback mismatch")
        written += 1
    # Finish: invalidate the record first (zero CRC can never be a
    # valid record), then erase staging. Either cut point is safe:
    # before, the loader resumes and skips every sector; after, the
    # completed app boots.
    flash.write(OTA_RECORD, b"\x00\x00")
    for addr in range(OTA_STAGING, OTA_STAGING_END, SECTOR):
        flash.erase_sector(addr // SECTOR)
    return OtaResult(ops=0, sectors_written=written,
                     sectors_skipped=skipped,
                     boot_after=ota_boot_decision(flash),
                     identity=identity)


def _seeded_flash() -> NorFlash:
    """Model unit before an update: patterned boot head, old app,
    preset bank and BTIF/OTP/USR/key_mac tail, so preservation is
    checkable byte-for-byte. Staging starts dirty, as VM would."""
    flash = NorFlash()
    def pattern(seed: int, n: int) -> bytes:
        block = bytes((seed + i * 13) % 251 + 1 for i in range(4096))
        return (block * (n // len(block) + 1))[:n]
    flash.write(0, pattern(3, HEAD_SIZE))
    flash.write(APP_BASE, pattern(7, 8 * SECTOR))
    flash.write(PRESET_BANK[0], pattern(11, PRESET_BANK[1] - PRESET_BANK[0]))
    flash.write(OTA_STAGING, pattern(17, OTA_STAGING_END - OTA_STAGING))
    flash.write(OTA_STAGING_END, pattern(19, FLASH_SIZE - OTA_STAGING_END))
    return flash


def simulate_ota(package: bytes, loader_body: bytes,
                 identity: str | None = None,
                 flash: NorFlash | None = None,
                 cut_after: int | None = None) -> OtaResult:
    """End-to-end OTA staging simulation on the NOR model.

    Stage the loader, program the record, reboot (decision must be
    "loader"), run the loader stage, and verify the installed app
    plus byte-identical preserved regions. With cut_after set, a
    PowerCut is raised after that many mutating ops and propagates;
    the caller inspects ota_boot_decision(flash) and resumes.
    Identity defaults to "ota-<product>" as traced for the loader.
    Writes nothing outside the model flash."""
    info = parse_fwsc(package)
    if identity is None:
        identity = f"ota-{info.product}"
    build_updata_parm(identity)  # validate before touching flash
    if flash is None:
        flash = _seeded_flash()
    preserved = {r: flash.read(r[0], r[1] - r[0]) for r in OTA_PRESERVED}
    cut = _CutFlash(flash, cut_after)
    ota_stage_loader(cut, loader_body)
    ota_write_record(cut, identity)
    decision = ota_boot_decision(flash)
    if decision != "loader":
        raise RuntimeError(
            f"boot after staging decided {decision!r}, expected 'loader'")
    result = ota_run_loader(cut, package, identity)
    if flash.read(APP_BASE, info.app_padded_size) != \
            package[APP_BASE:APP_BASE + info.app_padded_size]:
        raise RuntimeError("installed app does not match the package")
    for region, before in preserved.items():
        if flash.read(region[0], region[1] - region[0]) != before:
            raise RuntimeError(
                f"preserved region [0x{region[0]:X}, 0x{region[1]:X}) "
                "changed during the update")
    if result.boot_after != "app":
        raise RuntimeError(
            f"boot after update decided {result.boot_after!r}, "
            "expected 'app'")
    return OtaResult(ops=cut.ops,
                     sectors_written=result.sectors_written,
                     sectors_skipped=result.sectors_skipped,
                     boot_after=result.boot_after,
                     identity=identity)


# --- Vendor-shaped container validation (read-only, traced facts) -----------
# Facts used, and only these: header blocks of 0x30 bytes whose last
# byte is a marker (identity[i] + i + 1 while the identity lasts,
# 0x7D after it; FM-1 packages 20 blocks, counted while i < 20 or
# the marker is 0x7D, capped at 1024 against crafted files); the
# stream is the header blocks without their markers followed by the
# rest of the file; the first 0x40 stream bytes and each 0x50-byte
# directory entry are masked with the 0xFFFF-seeded LFSR stream
# (poly 0x1021); the header CRC16 covers stream[2:0x40], the entry
# count is at +8, entries start at 0x40 (type +0, offset +8,
# length +12, word +0x14, all stream-relative); the type-0 entry is
# the flash image; inside it, 32-byte JLFS heads from offset 32
# (masked the same way; offset +4, size +8, flags +12, last +14,
# name +16) name isd_config.ini (32-byte chip-key blob + CRC16)
# and app_dir_head (flags 0x81, offset = app area); the app area
# is SFC-scrambled in 32-byte blocks seeded from its own start,
# its first head carries the area size, and the following heads
# are its directory (app.bin required; stock also traced
# cfg_tool.bin area-relative, VM/BTIF at flash offsets, PRCT with
# offset 0 and size = protected-image end). Acceptance mirrors
# the emulator loader matrix in docs/sfc-research-notes.md,
# including its holes: identity markers are not CRC-covered and
# app-area bytes are not CRC-checked, so flips there are accepted
# with warnings. Nothing here writes, extracts or flashes.

VENDOR_BLOCK = 0x30
VENDOR_BLOCK_DATA = 0x2F
VENDOR_MIN_BLOCKS = 20
VENDOR_MAX_BLOCKS = 1024
VENDOR_ENTRY_SIZE = 0x50
VENDOR_FLASH_ENTRY_TYPE = 0
# Stock app area ends at 0xB5000 (traced); FLIPSIDE's own app/bank
# limit is APP_MAX_END. A vendor image reaching past the latter
# would collide with the preset bank / VM if written whole.
STOCK_APP_END = 0xB5000


def _unmask(data: bytes, key: int = 0xFFFF) -> bytes:
    """Continuous LFSR mask stream (self-inverse), seeded `key`.

    Unlike sfc_crypt this does not reseed every 32 bytes: header,
    directory-entry and JLFS-head masking runs continuously over
    each masked buffer from its 0xFFFF seed."""
    out = bytearray(len(data))
    k = key
    for i, b in enumerate(data):
        out[i] = b ^ (k & 0xFF)
        k = ((k << 1) ^ (0x1021 if k & 0x8000 else 0)) & 0xFFFF
    return bytes(out)


def _unscramble_area(data: bytes, area: int, key: int) -> bytes:
    """SFC descramble of app-area bytes starting at flash `area`.

    Same documented formula as sfc_crypt (32-byte blocks, seed
    key ^ ((pos - area) >> 2)) without sfc_crypt's APP_BASE
    restriction, so a traced area at another offset still reads."""
    out = bytearray(len(data))
    for start in range(0, len(data), 32):
        k = key ^ ((start >> 2) & 0xFFFF)
        for i in range(start, min(start + 32, len(data))):
            out[i] = data[i] ^ (k & 0xFF)
            k = ((k << 1) ^ (0x1021 if k & 0x8000 else 0)) & 0xFFFF
    return bytes(out)


def is_flipside_package(package: bytes) -> bool:
    """True for a well-formed FLIPSIDE package (manifest magic,
    format version and manifest CRC32 all check), so it can be
    refused by name instead of as vendor corruption."""
    m = package[MANIFEST_OFFSET:MANIFEST_OFFSET + MANIFEST_SIZE]
    if len(m) < MANIFEST_SIZE:
        return False
    return (m[:8] == MANIFEST_MAGIC
            and struct.unpack_from("<H", m, 8)[0]
            == MANIFEST_FORMAT_VERSION
            and struct.unpack_from("<I", m, MANIFEST_CRC_OFFSET)[0]
            == zlib.crc32(m[:MANIFEST_CRC_OFFSET]) & 0xFFFFFFFF)


def container_blocks_identity(package: bytes) -> tuple[int, str]:
    """(header block count, identity) from the marker bytes."""
    def marker(i: int):
        at = i * VENDOR_BLOCK + VENDOR_BLOCK_DATA
        return package[at] if at < len(package) else None

    blocks = 0
    while blocks < VENDOR_MAX_BLOCKS:
        m = marker(blocks)
        if m is None or (blocks >= VENDOR_MIN_BLOCKS and m != 0x7D):
            break
        blocks += 1
    end = blocks
    while end > 0 and marker(end - 1) == 0x7D:
        end -= 1
    identity = "".join(
        chr((marker(i) - (i + 1)) & 0xFF) for i in range(end))
    return blocks, identity


@dataclass(frozen=True)
class VendorEntry:
    """One UFW directory entry (stream-relative offset/length)."""
    type: int
    offset: int
    length: int
    word14: int


@dataclass(frozen=True)
class VendorHead:
    """One 32-byte JLFS head (boot directory or app directory)."""
    name: str
    offset: int
    size: int
    flags: int
    last: bool


@dataclass(frozen=True)
class VendorInfo:
    """A vendor-shaped package, validated read-only.

    `warnings` are traced integrity/acceptance holes that do not
    stop the emulator-loader model accepting the shape;
    `blockers` are why it still must not be flashed/written by
    us (vendor acceptance UNVERIFIED is always among them)."""
    identity: str
    blocks: int
    blocks_fallback: bool   # counted header failed, 20 assumed
    entries: tuple[VendorEntry, ...]
    flash_image_size: int
    trailing_bytes: int     # stream bytes past the flash image
    chip_key: int
    chip_key_crc_checked: bool
    app_area_offset: int
    app_area_size: int
    boot_directory: tuple[VendorHead, ...]
    app_directory: tuple[VendorHead, ...]
    warnings: tuple[str, ...]
    blockers: tuple[str, ...]

    @property
    def app_area_end(self) -> int:
        return self.app_area_offset + self.app_area_size

    def app_entry(self, name: str) -> VendorHead | None:
        return next((h for h in self.app_directory
                     if h.name == name), None)


def _parse_head(raw: bytes) -> VendorHead:
    name = raw[16:32].split(b"\x00", 1)[0]
    return VendorHead(
        name=name.decode("ascii", errors="replace"),
        offset=struct.unpack_from("<I", raw, 4)[0],
        size=struct.unpack_from("<I", raw, 8)[0],
        flags=raw[12],
        last=struct.unpack_from("<H", raw, 14)[0] != 0,
    )


def _chip_key_from_isd(blob: bytes) -> tuple[int, bool]:
    """(chip key, CRC checked) from isd_config.ini's 34 bytes:
    32-byte blob + CRC16. Derivation as traced in the emulator
    loader; an unchecked CRC is still used there (some stock
    packages store wrong CRCs), so it is reported, not refused."""
    total = sum(blob[:16]) & 0xFF
    if total >= 0xE0:
        total = 0xAA
    elif total <= 0x10:
        total = 0x55
    key = 0
    for i in range(16):
        if (blob[16 + i] ^ blob[15 - i]) < total:
            key |= 1 << i
    checked = crc16_ccitt(blob[:32]) == struct.unpack_from(
        "<H", blob, 32)[0]
    return key, checked


def _inspect_vendor_n(package: bytes, blocks: int,
                      identity: str,
                      expected_identity: str | None) -> VendorInfo:
    if blocks < VENDOR_MIN_BLOCKS or \
            len(package) < blocks * VENDOR_BLOCK:
        raise ValueError("too short for an FM-1 update package (.fwsc)")
    hdr = b"".join(
        package[i * VENDOR_BLOCK:i * VENDOR_BLOCK + VENDOR_BLOCK_DATA]
        for i in range(blocks))
    stream = hdr + package[blocks * VENDOR_BLOCK:]
    header = _unmask(stream[:0x40])
    if crc16_ccitt(header[2:0x40]) != struct.unpack_from(
            "<H", header, 0)[0]:
        raise ValueError("not an FM-1 update package (.fwsc) "
                         "(header CRC16 mismatch)")
    count = struct.unpack_from("<H", header, 8)[0]
    if 0x40 + count * VENDOR_ENTRY_SIZE > len(hdr):
        raise ValueError(
            f"directory entry count {count} does not fit the "
            f"{blocks}-block container header")
    entries = []
    for k in range(count):
        at = 0x40 + k * VENDOR_ENTRY_SIZE
        e = _unmask(stream[at:at + VENDOR_ENTRY_SIZE])
        entries.append(VendorEntry(
            type=struct.unpack_from("<H", e, 0)[0],
            offset=struct.unpack_from("<I", e, 8)[0],
            length=struct.unpack_from("<I", e, 12)[0],
            word14=struct.unpack_from("<I", e, 0x14)[0]))
    warnings: list[str] = [
        "identity markers are not CRC-covered: a flipped marker "
        "changes the identity and is still accepted",
        "app-area bytes are not CRC-checked by the traced unpack: "
        "a flipped app byte is accepted; shape is not integrity",
    ]
    if expected_identity is not None and identity != expected_identity:
        warnings.append(
            f"identity {identity!r} != expected "
            f"{expected_identity!r} (markers are not CRC-covered, "
            "so this is a warning, not a refusal)")
    if identity and any(not 0x20 <= ord(c) <= 0x7E
                        for c in identity):
        warnings.append(f"identity {identity!r} is not printable ASCII")
    flash_entries = [e for e in entries
                     if e.type == VENDOR_FLASH_ENTRY_TYPE]
    if not flash_entries:
        raise ValueError("no flash image in the package "
                         "(no type-0 directory entry)")
    if len(flash_entries) > 1:
        raise ValueError("multiple type-0 flash-image entries")
    fe = flash_entries[0]
    if fe.offset + fe.length > len(stream) or fe.length == 0:
        raise ValueError("truncated package (flash image entry "
                         "runs past the file)")
    for e in entries:
        if e.type != VENDOR_FLASH_ENTRY_TYPE and \
                e.offset + e.length > len(stream):
            warnings.append(
                f"directory entry type {e.type} runs past the "
                "file; the traced unpack ignores such entries")
    flash = stream[fe.offset:fe.offset + fe.length]
    trailing = len(stream) - (fe.offset + fe.length)

    # Boot JLFS directory: masked 32-byte heads from offset 32.
    boot: list[VendorHead] = []
    chip_key = None
    key_checked = False
    area = None
    at = 32
    while at + 32 <= len(flash):
        head = _parse_head(_unmask(flash[at:at + 32]))
        if any(not 0x20 <= ord(c) <= 0x7E for c in head.name):
            raise ValueError(
                f"boot directory head at 0x{at:X} has a "
                "non-printable name (malformed package)")
        boot.append(head)
        if head.name == "isd_config.ini" and chip_key is None:
            blob = flash[head.offset:head.offset + 34]
            if len(blob) < 34:
                raise ValueError(
                    "truncated package (isd_config.ini blob runs "
                    "past the flash image)")
            chip_key, key_checked = _chip_key_from_isd(blob)
        if head.name == "app_dir_head" and head.flags == 0x81 \
                and area is None:
            area = head.offset
        if head.last:
            break
        at += 32
    else:
        warnings.append("boot directory has no last head before "
                        "the end of the flash image")
    if chip_key is None or area is None:
        raise ValueError("no chip key or app area in the flash "
                         "image (isd_config.ini / app_dir_head "
                         "not found)")
    if not key_checked:
        warnings.append("isd_config.ini CRC16 does not check; "
                        "chip key taken unchecked, as the traced "
                        "loader does")

    # App area: descramble its head for the size, then its
    # directory heads. Bounds are checked before any read.
    if area + 32 > len(flash):
        raise ValueError("app area runs past the flash image")
    area_head = _parse_head(
        _unscramble_area(flash[area:area + 32], area, chip_key))
    size = area_head.size
    if size < 64 or area + size > len(flash):
        raise ValueError("app area runs past the flash image")
    # Directory heads descramble as part of the whole area (the
    # SFC block seeding counts from the area start), so read the
    # area once, bounded by the checked size above.
    plain_area = _unscramble_area(flash[area:area + size], area,
                                  chip_key)
    app_dir: list[VendorHead] = []
    at = 32
    while at + 32 <= size:
        head = _parse_head(plain_area[at:at + 32])
        app_dir.append(head)
        if head.last:
            break
        at += 32
    names = [h.name for h in app_dir]
    if "app.bin" not in names:
        raise ValueError("no app.bin in the app area")
    if names.count("app.bin") > 1:
        raise ValueError("multiple app.bin entries in the app area")
    for head in app_dir:
        if head.name in ("app.bin", "cfg_tool.bin"):
            # Area-relative offsets (traced stock layout).
            if head.size == 0 or head.offset + head.size > size:
                raise ValueError(
                    f"{head.name} runs past the app area")
        elif head.name in ("VM", "BTIF", "OTP", "USR"):
            # Flash offsets (traced stock layout), past the area.
            if head.offset + head.size > FLASH_SIZE:
                raise ValueError(
                    f"{head.name} reserved area runs past the "
                    "1 MiB flash")
            if head.offset + head.size > len(flash):
                warnings.append(
                    f"{head.name} reserved area "
                    f"[0x{head.offset:X}, "
                    f"0x{head.offset + head.size:X}) extends past "
                    "the package flash image")
        elif head.name == "PRCT" and head.offset == 0:
            if head.size > len(flash):
                warnings.append(
                    "PRCT protected-image end runs past the flash "
                    "image; the traced unpack ignores it")

    blockers = [
        "vendor-loader acceptance is UNVERIFIED; vendor-shaped "
        "only means the emulator-loader model accepts the shape",
        "no write/flash mode exists for vendor packages here; "
        "this inspection wrote nothing",
    ]
    if chip_key != CHIP_KEY:
        blockers.append(
            f"chip key 0x{chip_key:04X} != Pocket AMP key "
            f"0x{CHIP_KEY:04X}; not this unit's package")
    if len(flash) > FLASH_SIZE:
        blockers.append(
            f"flash image is {len(flash)} bytes, larger than "
            "the 1 MiB flash")
    if area + size > APP_MAX_END:
        blockers.append(
            f"app area ends at 0x{area + size:X}, past the "
            f"FLIPSIDE app/bank limit 0x{APP_MAX_END:X} "
            f"(stock traced end 0x{STOCK_APP_END:X}); writing "
            "it whole would collide with the preset bank / VM")
    return VendorInfo(
        identity=identity, blocks=blocks, blocks_fallback=False,
        entries=tuple(entries), flash_image_size=len(flash),
        trailing_bytes=trailing, chip_key=chip_key,
        chip_key_crc_checked=key_checked, app_area_offset=area,
        app_area_size=size, boot_directory=tuple(boot),
        app_directory=tuple(app_dir), warnings=tuple(warnings),
        blockers=tuple(blockers))


def inspect_vendor_fwsc(
        package: bytes,
        expected_identity: str | None = None) -> VendorInfo:
    """Validate a vendor-shaped container read-only.

    Raises ValueError with a named reason for anything the traced
    loader model refuses (too short, header CRC, truncated, no
    flash image / chip key / app area / app.bin, malformed
    directory). A counted header that fails is retried as the
    20-block FM-1 header, as installers do when a data byte past
    the header reads as a 0x7D marker. Acceptance here is shape
    only; see VendorInfo warnings/blockers."""
    blocks, identity = container_blocks_identity(package)
    try:
        return _inspect_vendor_n(package, blocks, identity,
                                 expected_identity)
    except ValueError:
        if blocks == VENDOR_MIN_BLOCKS:
            raise
        info = _inspect_vendor_n(package, VENDOR_MIN_BLOCKS,
                                 identity, expected_identity)
        return VendorInfo(
            **{**info.__dict__, "blocks_fallback": True,
               "warnings": info.warnings + (
                   f"counted {blocks}-block header failed; "
                   "20-block header assumed",)})


def vendor_shape_gaps(package: bytes) -> tuple[str, ...]:
    """What a FLIPSIDE package lacks to be vendor-shaped.

    The packaging dry-run gap list: every item is a traced piece
    of the vendor container this tool does not produce. Returns
    () for a vendor-shaped package."""
    try:
        inspect_vendor_fwsc(package)
        return ()
    except ValueError:
        pass
    if not is_flipside_package(package):
        return ("package is neither vendor-shaped nor a "
                "well-formed FLIPSIDE package",)
    return (
        "no marker header blocks (0x30-byte blocks, identity "
        "markers + 0x7D padding) wrapping the container",
        "no masked UFW directory (entry count, 0x50-byte masked "
        "entries) naming a type-0 flash image",
        "head is a FLIPSIDE manifest head, not a boot head: no "
        "SPL/uboot.boot, no isd_config.ini chip-key blob, no "
        "app_dir_head (flags 0x81) naming the app area",
        "no OTA loader entry (ota.bin) or app_area_head / "
        "cfg_tool.bin directory as in the vendor container",
        "app area is a raw binary at 0x4000, not an "
        "SFC-scrambled area with its own directory (app.bin, "
        "cfg_tool.bin, VM, PRCT, BTIF); SFC itself has no "
        "captured vendor vector proving it byte-for-byte",
        "product identity is a manifest string, not the "
        "container identity markers a loader checks",
    )


@dataclass(frozen=True)
class VendorVerdict:
    """Acceptance-matrix row for one package, read-only."""
    kind: str               # vendor-shaped | flipside | refused
    accepted_by_emulator_model: bool
    reason: str
    info: VendorInfo | None
    gaps: tuple[str, ...]   # vendor-shape gaps (flipside only)


def classify_fwsc(package: bytes,
                  expected_identity: str | None = None
                  ) -> VendorVerdict:
    """Classify a package against the traced acceptance matrix.

    Vendor-shaped packages are accepted by the emulator-loader
    model (shape only, warnings/blockers in the VendorInfo);
    FLIPSIDE packages are refused by name with their gap list;
    everything else is refused with the validator's reason.
    Writes nothing; there is no flash/write path from here."""
    try:
        info = inspect_vendor_fwsc(package, expected_identity)
    except ValueError as exc:
        if is_flipside_package(package):
            return VendorVerdict(
                kind="flipside",
                accepted_by_emulator_model=False,
                reason="FLIPSIDE package (non-vendor container): "
                       "this loader does not accept it; "
                       "vendor-loader acceptance is UNVERIFIED, "
                       "do not flash",
                info=None, gaps=vendor_shape_gaps(package))
        return VendorVerdict(
            kind="refused", accepted_by_emulator_model=False,
            reason=str(exc), info=None, gaps=())
    return VendorVerdict(
        kind="vendor-shaped", accepted_by_emulator_model=True,
        reason="vendor-shaped container accepted by the "
               "emulator-loader model (shape only; vendor-loader "
               "acceptance UNVERIFIED, do not flash)",
        info=info, gaps=())


@dataclass(frozen=True)
class VendorDryRun:
    """Read-only vendor dry-run: verdict plus descriptive sector
    counts. No sector is written; counts describe the image, they
    are not an install plan for a real unit."""
    verdict: VendorVerdict
    image_sectors: int
    app_area_sectors: int
    blockers: tuple[str, ...]
    warnings: tuple[str, ...]


def vendor_dry_run(package: bytes,
                   expected_identity: str | None = None
                   ) -> VendorDryRun:
    """Classify + describe a package without writing anything."""
    verdict = classify_fwsc(package, expected_identity)
    info = verdict.info
    if info is None:
        return VendorDryRun(
            verdict=verdict, image_sectors=0, app_area_sectors=0,
            blockers=(verdict.reason,), warnings=())
    return VendorDryRun(
        verdict=verdict,
        image_sectors=(info.flash_image_size + SECTOR - 1) // SECTOR,
        app_area_sectors=(info.app_area_size + SECTOR - 1) // SECTOR,
        blockers=info.blockers, warnings=info.warnings)


@dataclass(frozen=True)
class DryRunPlan:
    """Sector plan for a package, plus why it is not flashable.

    Computed without writing anything: the package is validated and
    the NOR install is simulated in memory. `blockers` is never
    empty today (the container is not vendor UFW and its head is not
    a boot head); a computed plan is not permission to flash."""

    info: PackageInfo
    app_sectors: tuple[int, ...]     # flash offsets, installed first
    head_sectors: tuple[int, ...]    # flash offsets, installed last
    staging_sector: int              # bounce sector, erased per sector
    blockers: tuple[str, ...]
    warnings: tuple[str, ...]
    vendor_gaps: tuple[str, ...]  # vendor-shape gaps, see
                                  # vendor_shape_gaps()


def dry_run_plan(package: bytes) -> DryRunPlan:
    """Validate + simulate in memory; return the plan. Writes nothing."""
    info = parse_fwsc(package)
    simulate_install(package)  # in-memory NOR model only
    app_end = APP_BASE + info.app_padded_size
    blockers = [
        "container is not the vendor UFW format; no real loader is "
        "known to accept it",
        "package head [0x0, 0x4000) is a FLIPSIDE manifest head, not "
        "a boot head (no SPL/isd_config); installing it would "
        "overwrite the unit's boot head",
    ]
    if info.encrypted:
        blockers.append(
            "SFC encoding follows the documented formula but has no "
            "captured vendor vector proving it byte-for-byte")
    else:
        blockers.append(
            "app area is plaintext; the real app area is "
            "SFC-encrypted (chip key 0x980F)")
    if app_end > PRESET_BANK[0]:
        blockers.append(
            f"padded app ends at 0x{app_end:X}, overlapping the "
            f"preset bank [0x{PRESET_BANK[0]:X}, 0x{PRESET_BANK[1]:X}); "
            "bank preservation is not implemented")
    blockers.append(
        f"install model reuses the staging sector at "
        f"0x{OTA_STAGING:X} as a bounce buffer, erasing that VM "
        "sector; real loader staging behaviour is unverified")
    warnings = []
    if info.product != DEFAULT_PRODUCT:
        warnings.append(
            f"product {info.product!r} != {DEFAULT_PRODUCT!r}")
    if not info.version:
        warnings.append("version string is empty")
    return DryRunPlan(
        info=info,
        app_sectors=tuple(range(APP_BASE, len(package), SECTOR)),
        head_sectors=tuple(range(0, HEAD_SIZE, SECTOR)),
        staging_sector=OTA_STAGING,
        blockers=tuple(blockers),
        warnings=tuple(warnings),
        vendor_gaps=vendor_shape_gaps(package),
    )


def _print_info(info: PackageInfo) -> None:
    print(f"  version={info.version} product={info.product}")
    print(f"  chip key=0x{info.chip_key:04X} encrypted={str(info.encrypted).lower()}")
    print(f"  app: {info.app_size} bytes at 0x{info.app_base:X} "
          f"(padded {info.app_padded_size}), package {info.package_size} bytes")
    print(f"  app CRC32=0x{info.app_crc32:08X} SHA-256={info.app_sha256_hex}")


def _vendor_dry_run_cli(path: str, package: bytes) -> int:
    """Print the acceptance verdict; 0 only if vendor-shaped.

    Read-only: nothing is written or extracted, and a
    vendor-shaped verdict is never permission to flash."""
    dry = vendor_dry_run(package)
    verdict = dry.verdict
    print(f"VENDOR DRY RUN: {path}: {verdict.kind}; nothing written")
    print(f"  {verdict.reason}")
    info = verdict.info
    if info is not None:
        print(f"  identity={info.identity!r} blocks={info.blocks}"
              f"{' (20-block fallback)' if info.blocks_fallback else ''} "
              f"entries={len(info.entries)} "
              f"flash image={info.flash_image_size} bytes "
              f"({dry.image_sectors} sectors), "
              f"trailing={info.trailing_bytes} bytes")
        print(f"  chip key=0x{info.chip_key:04X} "
              f"(isd_config CRC "
              f"{'checked' if info.chip_key_crc_checked else 'UNCHECKED'}) "
              f"app area [0x{info.app_area_offset:X}, "
              f"0x{info.app_area_end:X}) "
              f"({dry.app_area_sectors} sectors)")
        print("  app directory: " + ", ".join(
            f"{h.name}@0x{h.offset:X}+0x{h.size:X}"
            for h in info.app_directory))
        for warning in dry.warnings:
            print(f"  warning: {warning}")
        print("  BLOCKED, not flashable:")
        for blocker in dry.blockers:
            print(f"    - {blocker}")
    for gap in verdict.gaps:
        print(f"  vendor-shape gap: {gap}")
    print("  A vendor-shaped verdict is not permission to flash "
          "(docs/flash-safety.md).")
    print(WARNING)
    return 0 if verdict.accepted_by_emulator_model else 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Build, verify, or simulate installing a FLIPSIDE .fwsc "
                    "package (not vendor format; do not flash)."
    )
    ap.add_argument("app_bin", nargs="?",
                    help="Raw app binary (build mode)")
    ap.add_argument("output", nargs="?",
                    help="Output .fwsc path (build mode)")
    ap.add_argument("--version", default=None,
                    help="Firmware version string (build mode, default 1.0.0)")
    ap.add_argument("--encrypt", action="store_true",
                    help="SFC-encode the app area (documented algorithm, "
                         "not verified against hardware; build mode)")
    ap.add_argument("--product", default=None,
                    help="Product identity string (build mode, "
                         "default 'Pocket AMP_900')")
    ap.add_argument("--verify", metavar="PACKAGE",
                    help="Verify a .fwsc package and exit")
    ap.add_argument("--simulate-install", metavar="PACKAGE",
                    help="Simulate installing a .fwsc package into model "
                         "NOR flash and exit")
    ap.add_argument("--dry-run", metavar="PACKAGE",
                    help="Validate, simulate in memory, print the sector "
                         "plan and flash blockers; writes nothing")
    ap.add_argument("--simulate-ota", metavar="PACKAGE",
                    help="Simulate the two-stage OTA staging flow "
                         "(stage loader, UPDATA_PARM record, boot "
                         "decision, loader install) on model NOR "
                         "flash; needs --loader, writes nothing "
                         "outside the model")
    ap.add_argument("--loader", metavar="LOADER_BIN",
                    help="Loader image bytes to stage in the OTA "
                         "simulation (model input only, never "
                         "written to hardware)")
    ap.add_argument("--vendor-dry-run", metavar="PACKAGE",
                    help="Read-only vendor-shaped container validation "
                         "and acceptance verdict; writes nothing, "
                         "never flashes")
    args = ap.parse_args(argv)

    read_mode = (args.verify or args.simulate_install or args.dry_run
                 or args.vendor_dry_run or args.simulate_ota)
    modes = [bool(args.verify), bool(args.simulate_install),
             bool(args.dry_run), bool(args.vendor_dry_run),
             bool(args.simulate_ota),
             bool(args.app_bin or args.output)]
    if sum(modes) != 1:
        ap.error("give exactly one mode: APP_BIN OUTPUT, --verify PACKAGE, "
                 "--simulate-install PACKAGE, --dry-run PACKAGE, "
                 "--simulate-ota PACKAGE --loader LOADER_BIN, or "
                 "--vendor-dry-run PACKAGE")
    if read_mode and (args.version is not None
                      or args.product is not None or args.encrypt):
        ap.error("--version/--product/--encrypt only apply to build mode")
    if args.loader and not args.simulate_ota:
        ap.error("--loader only applies to --simulate-ota")
    if args.simulate_ota and not args.loader:
        ap.error("--simulate-ota needs --loader LOADER_BIN (the "
                 "loader bytes are model input; there is no "
                 "built-in vendor loader)")
    if not read_mode and not (args.app_bin and args.output):
        ap.error("build mode needs both APP_BIN and OUTPUT")

    try:
        if read_mode:
            path = read_mode
            with open(path, "rb") as f:
                package = f.read()
            if args.vendor_dry_run:
                return _vendor_dry_run_cli(path, package)
            if args.simulate_ota:
                with open(args.loader, "rb") as f:
                    loader_body = f.read()
                result = simulate_ota(package, loader_body)
                info = verify_fwsc(package)
                print(f"OK: simulated OTA staging of {path} on "
                      f"model NOR flash; nothing written to "
                      f"hardware")
                print(f"  staged {len(loader_body)}-byte loader at "
                      f"0x{OTA_STAGING:X}, record at "
                      f"0x{OTA_RECORD:X} identity "
                      f"{result.identity!r}, boot decided "
                      f"'loader', installed "
                      f"{result.sectors_written} app sectors "
                      f"({result.sectors_skipped} already equal), "
                      f"record invalidated, boot now "
                      f"{result.boot_after!r}")
                print(f"  boot head, preset bank and "
                      f"[0x{OTA_STAGING_END:X}, 0x{FLASH_SIZE:X}) "
                      f"preserved byte-for-byte; "
                      f"{result.ops} mutating flash ops")
                _print_info(info)
                print(WARNING)
                return 0
            info = verify_fwsc(package)
            if args.dry_run:
                plan = dry_run_plan(package)
                print(f"DRY RUN: {path} is a valid FLIPSIDE package "
                      f"(this tool's format only); nothing written")
                _print_info(info)
                print(f"  plan: {len(plan.app_sectors)} app sectors "
                      f"[0x{APP_BASE:X}, 0x{len(package):X}) first, then "
                      f"{len(plan.head_sectors)} head sectors "
                      f"[0x0, 0x{HEAD_SIZE:X}), staged sector by sector "
                      f"through 0x{plan.staging_sector:X} (model NOR only)")
                for warning in plan.warnings:
                    print(f"  warning: {warning}")
                print("  BLOCKED, not flashable:")
                for blocker in plan.blockers:
                    print(f"    - {blocker}")
                print("  Vendor-shape gaps (packaging dry-run):")
                for gap in plan.vendor_gaps:
                    print(f"    - {gap}")
                print("  A computed dry-run plan is not permission to "
                      "flash (docs/flash-safety.md).")
            elif args.verify:
                print(f"OK: {path} is a valid FLIPSIDE package "
                      f"(this tool's format only)")
                _print_info(info)
            else:
                flash = simulate_install(package)
                print(f"OK: simulated install of {path} into "
                      f"{flash.size // 1024} KiB model NOR flash")
                print(f"  head [0x0, 0x{HEAD_SIZE:X}) and app "
                      f"[0x{APP_BASE:X}, 0x{len(package):X}) read back "
                      f"identical to the package, staged sector by sector "
                      f"through 0x{OTA_STAGING:X}")
                _print_info(info)
            print(WARNING)
            return 0

        # Never destroy the input binary by writing the package over it.
        if os.path.realpath(args.app_bin) == os.path.realpath(args.output):
            raise ValueError("output path is the input app binary; "
                             "refusing to overwrite it")
        with open(args.app_bin, "rb") as f:
            app_bin = f.read()
        package = build_fwsc(
            app_bin,
            version=args.version if args.version is not None else "1.0.0",
            product=args.product if args.product is not None else DEFAULT_PRODUCT,
            encrypt=args.encrypt,
        )
        with open(args.output, "wb") as f:
            f.write(package)
        info = verify_fwsc(package)
        print(f"Wrote {args.output} ({len(package)} bytes, "
              f"SHA-256: {hashlib.sha256(package).hexdigest()})")
        _print_info(info)
        print(WARNING)
        return 0
    except (OSError, ValueError, RuntimeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        print(WARNING, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
