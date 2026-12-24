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

Usage:
    python3 tools/make_fwsc.py app.bin out.fwsc [--version X] [--product Y]
    python3 tools/make_fwsc.py --verify out.fwsc
    python3 tools/make_fwsc.py --simulate-install out.fwsc
    python3 tools/make_fwsc.py --dry-run out.fwsc

--dry-run validates the package, runs the NOR install simulation in
memory, and prints the sector plan plus every reason the package is
still NOT flashable (container is not vendor UFW, the package head is
not a boot head with SPL/isd_config, SFC is unproven or the app is
plaintext, preset-bank overlap, staging-sector reuse). It writes
nothing. Exit 0 means "plan computed", never "permission to flash"
(see docs/flash-safety.md).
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
    )


def _print_info(info: PackageInfo) -> None:
    print(f"  version={info.version} product={info.product}")
    print(f"  chip key=0x{info.chip_key:04X} encrypted={str(info.encrypted).lower()}")
    print(f"  app: {info.app_size} bytes at 0x{info.app_base:X} "
          f"(padded {info.app_padded_size}), package {info.package_size} bytes")
    print(f"  app CRC32=0x{info.app_crc32:08X} SHA-256={info.app_sha256_hex}")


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
    args = ap.parse_args(argv)

    read_mode = args.verify or args.simulate_install or args.dry_run
    modes = [bool(args.verify), bool(args.simulate_install),
             bool(args.dry_run), bool(args.app_bin or args.output)]
    if sum(modes) != 1:
        ap.error("give exactly one mode: APP_BIN OUTPUT, --verify PACKAGE, "
                 "--simulate-install PACKAGE, or --dry-run PACKAGE")
    if read_mode and (args.version is not None
                      or args.product is not None or args.encrypt):
        ap.error("--version/--product/--encrypt only apply to build mode")
    if not read_mode and not (args.app_bin and args.output):
        ap.error("build mode needs both APP_BIN and OUTPUT")

    try:
        if read_mode:
            path = read_mode
            with open(path, "rb") as f:
                package = f.read()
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
