#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Tests for make_fwsc.py. Run: python3 firmware/tools/test_make_fwsc.py"""

import hashlib
import struct
import random
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import make_fwsc as fw


def fake_app(size: int) -> bytes:
    """Deterministic non-trivial app bytes (not all 0x00/0xFF)."""
    return bytes((i * 37 + 11) % 256 for i in range(size))


def fix_manifest_crc(package: bytearray) -> bytearray:
    """Recompute the manifest CRC32 after tampering with a manifest field,
    so a test can isolate the specific validation it targets."""
    start = fw.MANIFEST_OFFSET
    crc_at = start + fw.MANIFEST_CRC_OFFSET
    crc = zlib.crc32(bytes(package[start:crc_at])) & 0xFFFFFFFF
    package[crc_at:crc_at + 4] = struct.pack("<I", crc)
    return package


class RoundTripTest(unittest.TestCase):
    def test_round_trip_extracts_identical_app(self):
        for size in (1, 100, fw.SECTOR - 1, fw.SECTOR, fw.SECTOR + 1, 100_000):
            with self.subTest(size=size):
                app = fake_app(size)
                package = fw.build_fwsc(app, version="2.3.4", product="Pocket AMP_900")
                info = fw.verify_fwsc(package)
                self.assertEqual(info.app, app)
                self.assertEqual(info.app_size, size)
                self.assertEqual(info.version, "2.3.4")
                self.assertEqual(info.product, "Pocket AMP_900")
                self.assertFalse(info.encrypted)

    def test_head_is_exactly_0x4000_and_app_starts_at_app_base(self):
        app = fake_app(5000)
        package = fw.build_fwsc(app)
        padded = 2 * fw.SECTOR
        self.assertEqual(len(package), fw.HEAD_SIZE + padded)
        self.assertEqual(package[fw.APP_BASE:fw.APP_BASE + len(app)], app)
        # App padding is 0xFF up to the sector multiple.
        self.assertEqual(package[fw.APP_BASE + len(app):],
                         b"\xFF" * (padded - len(app)))
        # Head padding around the entries/manifest is 0xFF, manifest sits
        # at 0x3F00 and does not overflow the head.
        self.assertEqual(package[fw.MANIFEST_OFFSET:fw.MANIFEST_OFFSET + 8],
                         b"FLIPFWSC")
        self.assertLessEqual(fw.MANIFEST_OFFSET + fw.MANIFEST_SIZE, fw.HEAD_SIZE)
        self.assertEqual(
            package[fw.MANIFEST_OFFSET + fw.MANIFEST_SIZE:fw.HEAD_SIZE],
            b"\xFF" * (fw.HEAD_SIZE - fw.MANIFEST_OFFSET - fw.MANIFEST_SIZE))

    def test_manifest_fields(self):
        app = fake_app(1234)
        package = fw.build_fwsc(app, version="0.9", product="Pocket AMP_900")
        info = fw.parse_fwsc(package)
        self.assertEqual(info.chip_key, 0x980F)
        self.assertEqual(info.app_base, 0x4000)
        self.assertEqual(info.ota_staging, 0xB8000)
        self.assertEqual(info.package_size, len(package))
        self.assertEqual(info.app_crc32, zlib.crc32(app) & 0xFFFFFFFF)
        self.assertEqual(info.app_sha256, hashlib.sha256(app).digest())

    def test_max_size_app_accepted(self):
        app = fake_app(fw.APP_MAX_SIZE)
        package = fw.build_fwsc(app)
        self.assertEqual(len(package), fw.APP_MAX_END)
        self.assertEqual(fw.verify_fwsc(package).app, app)


class RejectionTest(unittest.TestCase):
    def setUp(self):
        self.app = fake_app(5000)
        self.package = fw.build_fwsc(self.app)

    def test_oversize_app_rejected(self):
        with self.assertRaisesRegex(ValueError, "too large"):
            fw.build_fwsc(fake_app(fw.APP_MAX_SIZE + 1))

    def test_empty_app_rejected(self):
        with self.assertRaisesRegex(ValueError, "empty"):
            fw.build_fwsc(b"")

    def test_corrupted_app_detected(self):
        package = bytearray(self.package)
        package[fw.APP_BASE + 10] ^= 0x01
        with self.assertRaisesRegex(ValueError, "CRC32 mismatch|SHA-256 mismatch"):
            fw.verify_fwsc(bytes(package))

    def test_corrupted_manifest_detected(self):
        package = bytearray(self.package)
        package[fw.MANIFEST_OFFSET + 24] ^= 0x01  # app_size field
        with self.assertRaisesRegex(ValueError, "manifest CRC32 mismatch"):
            fw.verify_fwsc(bytes(package))

    def test_bad_magic_rejected(self):
        package = bytearray(self.package)
        package[fw.MANIFEST_OFFSET] = ord("X")
        with self.assertRaisesRegex(ValueError, "bad manifest magic"):
            fw.verify_fwsc(bytes(package))

    def test_wrong_chip_key_rejected(self):
        package = bytearray(self.package)
        chip_key_at = fw.MANIFEST_OFFSET + 12
        package[chip_key_at:chip_key_at + 2] = struct.pack("<H", 0x1234)
        fix_manifest_crc(package)
        with self.assertRaisesRegex(ValueError, "wrong chip key"):
            fw.verify_fwsc(bytes(package))

    def test_truncated_package_rejected(self):
        with self.assertRaisesRegex(ValueError, "truncated"):
            fw.verify_fwsc(self.package[:-1])
        with self.assertRaisesRegex(ValueError, "truncated"):
            fw.verify_fwsc(self.package[:100])

    def test_trailing_bytes_rejected(self):
        with self.assertRaisesRegex(ValueError, "trailing bytes"):
            fw.verify_fwsc(self.package + b"\x00")

    def test_oversize_recorded_app_rejected(self):
        package = bytearray(self.package)
        app_size_at = fw.MANIFEST_OFFSET + 24
        package[app_size_at:app_size_at + 4] = struct.pack(
            "<I", fw.APP_MAX_SIZE + fw.SECTOR)
        fix_manifest_crc(package)
        with self.assertRaisesRegex(ValueError, "too large"):
            fw.verify_fwsc(bytes(package))


class NorFlashTest(unittest.TestCase):
    def test_erased_state_is_ff(self):
        flash = fw.NorFlash()
        self.assertEqual(len(flash), 1024 * 1024)
        self.assertEqual(flash.read(0, 16), b"\xFF" * 16)
        self.assertEqual(flash.read(fw.OTA_STAGING, 16), b"\xFF" * 16)

    def test_write_only_clears_bits_without_erase(self):
        flash = fw.NorFlash()
        flash.write(0, b"\x0F")
        self.assertEqual(flash.read(0, 1), b"\x0F")
        # Writing 0xF0 over 0x0F without erasing cannot set bits back to 1:
        # 0x0F & 0xF0 == 0x00, not 0xF0.
        flash.write(0, b"\xF0")
        self.assertEqual(flash.read(0, 1), b"\x00")
        # Only a sector erase restores 0xFF, after which 0xF0 sticks.
        flash.erase_sector(0)
        self.assertEqual(flash.read(0, 1), b"\xFF")
        flash.write(0, b"\xF0")
        self.assertEqual(flash.read(0, 1), b"\xF0")

    def test_erase_sector_leaves_neighbours_alone(self):
        flash = fw.NorFlash()
        flash.write(0, b"\x00" * fw.SECTOR)
        flash.write(fw.SECTOR, b"\x00" * fw.SECTOR)
        flash.erase_sector(0)
        self.assertEqual(flash.read(0, fw.SECTOR), b"\xFF" * fw.SECTOR)
        self.assertEqual(flash.read(fw.SECTOR, fw.SECTOR), b"\x00" * fw.SECTOR)

    def test_bounds_checked(self):
        flash = fw.NorFlash(size=2 * fw.SECTOR)
        with self.assertRaises(ValueError):
            flash.read(-1, 1)
        with self.assertRaises(ValueError):
            flash.read(2 * fw.SECTOR - 1, 2)
        with self.assertRaises(ValueError):
            flash.write(2 * fw.SECTOR, b"\x00")
        with self.assertRaises(ValueError):
            flash.erase_sector(2)
        with self.assertRaises(ValueError):
            fw.NorFlash(size=1000)  # not a sector multiple


class SimulateInstallTest(unittest.TestCase):
    def test_install_readback_equals_package(self):
        app = fake_app(20_000)
        package = fw.build_fwsc(app, version="1.2.3")
        flash = fw.simulate_install(package)
        self.assertEqual(flash.read(0, len(package)), package)
        self.assertEqual(flash.read(fw.APP_BASE, len(app)), app)
        # Head is installed last, so the staging sector ends up holding the
        # final head sector that was staged.
        self.assertEqual(
            flash.read(fw.OTA_STAGING, fw.SECTOR),
            package[fw.HEAD_SIZE - fw.SECTOR:fw.HEAD_SIZE])

    def test_install_over_dirty_flash(self):
        # Pre-program head/app/staging with 0x00: install must erase before
        # writing, since NOR writes alone cannot set those bits back to 1.
        app = fake_app(9000)
        package = fw.build_fwsc(app)
        flash = fw.NorFlash()
        flash.write(0, b"\x00" * len(package))
        flash.write(fw.OTA_STAGING, b"\x00" * fw.SECTOR)
        fw.simulate_install(package, flash)
        self.assertEqual(flash.read(0, len(package)), package)

    def test_install_rejects_corrupt_package(self):
        package = bytearray(fw.build_fwsc(fake_app(100)))
        package[fw.APP_BASE] ^= 0xFF
        with self.assertRaises(ValueError):
            fw.simulate_install(bytes(package))


class CliTest(unittest.TestCase):
    def run_cli(self, *args):
        return subprocess.run(
            [sys.executable, str(Path(__file__).with_name("make_fwsc.py")), *args],
            capture_output=True, text=True, timeout=60)

    def test_build_verify_simulate_cli(self):
        with tempfile.TemporaryDirectory() as tmp:
            app_path = Path(tmp) / "app.bin"
            pkg_path = Path(tmp) / "out.fwsc"
            app_path.write_bytes(fake_app(3000))

            built = self.run_cli(str(app_path), str(pkg_path),
                                 "--version", "3.0.0", "--product", "Pocket AMP_900")
            self.assertEqual(built.returncode, 0, built.stderr)
            self.assertIn("Do not flash", built.stdout)
            self.assertIn("Do not flash", built.stdout)

            verified = self.run_cli("--verify", str(pkg_path))
            self.assertEqual(verified.returncode, 0, verified.stderr)
            self.assertIn("version=3.0.0", verified.stdout)
            self.assertIn("encrypted=false", verified.stdout)

            simulated = self.run_cli("--simulate-install", str(pkg_path))
            self.assertEqual(simulated.returncode, 0, simulated.stderr)
            self.assertIn("simulated install", simulated.stdout)

            corrupted = bytearray(pkg_path.read_bytes())
            corrupted[fw.APP_BASE] ^= 0x01
            pkg_path.write_bytes(bytes(corrupted))
            rejected = self.run_cli("--verify", str(pkg_path))
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn("error:", rejected.stderr)



class ParserFuzzTest(unittest.TestCase):
    """Deterministic fuzz: parser must reject cleanly, never crash/hang."""

    def test_random_mutations_never_crash(self):
        pkg = fw.build_fwsc(fake_app(5000), version="1.0.0")
        rng = random.Random(0xF1151DE)
        accepted = 0
        for _ in range(2000):
            mutated = bytearray(pkg)
            for _ in range(rng.randint(1, 16)):
                mutated[rng.randrange(len(mutated))] = rng.randrange(256)
            try:
                fw.parse_fwsc(bytes(mutated))
                accepted += 1
            except ValueError:
                pass
            # Any other exception type fails the test: clean rejection only.
        # Mutations in padding/app payload may rarely still parse only if
        # checksums were untouched; bound it tightly.
        self.assertLess(accepted, 50)

    def test_every_single_byte_corruption_rejected(self):
        # Exhaustive, not sampled: flipping any one byte of a
        # minimal package (head, manifest, padding, app) must
        # fail verification, plain and encrypted. Measured
        # 0/20480 accepted in both forms at introduction; a
        # future format change that leaves a byte uncovered by
        # any CRC/hash fails here by offset.
        for encrypt in (False, True):
            pkg = fw.build_fwsc(fake_app(64), encrypt=encrypt)
            for off in range(len(pkg)):
                mutated = bytearray(pkg)
                mutated[off] ^= 0xFF
                with self.assertRaises(
                        ValueError,
                        msg=f"encrypt={encrypt} off={off}"):
                    fw.verify_fwsc(bytes(mutated))

    def test_all_truncations_rejected(self):
        pkg = fw.build_fwsc(fake_app(3000))
        for cut in list(range(0, 512)) + [1000, 4096, fw.APP_BASE,
                                          len(pkg) - 1]:
            with self.assertRaises(ValueError, msg=f"cut={cut}"):
                fw.parse_fwsc(pkg[:cut])

    def test_random_garbage_rejected(self):
        rng = random.Random(1234)
        for size in (0, 1, 16, 256, 4096, 65536):
            garbage = bytes(rng.randrange(256) for _ in range(size))
            with self.assertRaises(ValueError):
                fw.parse_fwsc(garbage)

    def test_oversize_and_huge_length_fields_rejected(self):
        pkg = bytearray(fw.build_fwsc(fake_app(3000)))
        # Stamp absurd sizes into manifest region; parser must not try to
        # allocate/read gigabytes.
        for off in range(fw.APP_BASE - 256, fw.APP_BASE - 8, 8):
            mutated = bytearray(pkg)
            mutated[off:off + 8] = (2**63 - 1).to_bytes(8, "little")
            with self.assertRaises(ValueError):
                fw.parse_fwsc(bytes(mutated))


class SfcTest(unittest.TestCase):
    """SFC encoding: documented algorithm, no captured vector in repo.
    These tests pin the documented formula and round-trip only."""

    def test_first_block_keystream_vector(self):
        # Hand-computed from the documented formula: block at 0x4000,
        # k0 = 0x980F; byte0 ^= 0x0F, k -> ((0x980F<<1) ^ 0x1021)
        # & 0xFFFF = 0x203F; byte1 ^= 0x3F, k -> 0x407E;
        # byte2 ^= 0x7E, k -> 0x80FC; byte3 ^= 0xFC.
        enc = fw.sfc_crypt(bytes(4))
        self.assertEqual(enc, bytes([0x0F, 0x3F, 0x7E, 0xFC]))

    def test_second_block_key_depends_on_address(self):
        # Block at 0x4020: k0 = 0x980F ^ ((0x20 >> 2) & 0xFFFF) = 0x9807.
        data = bytes(64)
        enc = fw.sfc_crypt(data)
        self.assertEqual(enc[32], 0x07)
        self.assertNotEqual(enc[:32], enc[32:])

    def test_self_inverse_round_trip(self):
        for size in (1, 31, 32, 33, 4096, 100_000):
            with self.subTest(size=size):
                data = fake_app(size)
                self.assertEqual(fw.sfc_crypt(fw.sfc_crypt(data)), data)

    def test_encrypted_package_round_trip(self):
        app = fake_app(5000)
        package = fw.build_fwsc(app, encrypt=True)
        self.assertNotEqual(package[fw.APP_BASE:fw.APP_BASE + 64], app[:64])
        info = fw.parse_fwsc(package)
        self.assertTrue(info.encrypted)
        self.assertEqual(info.app, app)
        flash = fw.simulate_install(package)
        self.assertEqual(flash.read(0, len(package)), package)

    def test_encrypted_package_tamper_rejected(self):
        package = bytearray(fw.build_fwsc(fake_app(3000), encrypt=True))
        package[fw.APP_BASE + 10] ^= 0x01
        with self.assertRaises(ValueError):
            fw.parse_fwsc(bytes(package))


class CanonicalManifestTest(unittest.TestCase):
    def setUp(self):
        self.package = bytearray(fw.build_fwsc(fake_app(3000)))

    def test_reserved_field_must_be_zero(self):
        pkg = bytearray(self.package)
        pkg[fw.MANIFEST_OFFSET + 14:fw.MANIFEST_OFFSET + 16] = \
            struct.pack("<H", 1)
        fix_manifest_crc(pkg)
        with self.assertRaisesRegex(ValueError, "reserved"):
            fw.parse_fwsc(bytes(pkg))

    def test_garbage_after_string_terminator_rejected(self):
        pkg = bytearray(self.package)
        # version field at manifest+72: "1.0.0\0..." -> plant junk in pad
        pkg[fw.MANIFEST_OFFSET + 72 + 10] = ord("X")
        fix_manifest_crc(pkg)
        with self.assertRaisesRegex(ValueError, "after its terminator"):
            fw.parse_fwsc(bytes(pkg))

    def test_control_bytes_in_string_rejected(self):
        pkg = bytearray(self.package)
        pkg[fw.MANIFEST_OFFSET + 72] = 0x01
        fix_manifest_crc(pkg)
        with self.assertRaisesRegex(ValueError, "printable ASCII"):
            fw.parse_fwsc(bytes(pkg))

    def test_builder_rejects_control_and_nul_strings(self):
        for bad in ("1.0\x00", "a\nb", "\x7f"):
            with self.subTest(bad=bad):
                with self.assertRaisesRegex(ValueError, "printable"):
                    fw.build_fwsc(fake_app(10), version=bad)


class SfcVectorTest(unittest.TestCase):
    """Full keystream vectors from the documented formula alone,
    cross-pinned with the emulator's independent implementation
    (emulator/crates/fm1-soc/src/fwsc.rs
    sfc_keystream_matches_documented_formula_unverified).
    UNVERIFIED: no captured vendor vector exists in this repo."""

    VECTORS = {
        # app area first block, k0 = 0x980F
        0x4000: "0f3f7efcd9b264c8b162c48810012346"
                "ad5a950b162c79d3a66dfbf6ecf9d3a6",
        # second block reseeds from its address, k0 = 0x9807
        0x4020: "072f5ebc59b264c8b162c488102061c2"
                "a56bf7cf9e1d1b170f1e1d3a74c9b366",
        # last block below the stock plain window (0xB5000)
        0xB4FE0: "f7eefdfad58b374f9e3c78f0c1a367c"
                 "ebd7ad5aa5489122469d2a469d2a469f3",
        # seed wraps at 16 bits: repeats the first block's keystream
        0x44000: "0f3f7efcd9b264c8b162c48810012346"
                 "ad5a950b162c79d3a66dfbf6ecf9d3a6",
    }

    def test_keystream_vectors(self):
        for addr, hexstream in self.VECTORS.items():
            with self.subTest(addr=hex(addr)):
                enc = fw.sfc_crypt(bytes(32), base_addr=addr)
                self.assertEqual(enc.hex(), hexstream)
                self.assertEqual(
                    fw.sfc_crypt(enc, base_addr=addr), bytes(32))

    def test_known_plaintext_at_0x5000(self):
        plain = bytes((0x03 + 7 * i) % 256 for i in range(32))
        cipher = bytes.fromhex(
            "0c356fe4c69468be0e28bcba83d77748"
            "1a8967655522d417cd7e21f0866db212")
        # (ciphertext computed from the documented formula; the
        # emulator pins the same pair, see class docstring)
        self.assertEqual(fw.sfc_crypt(plain, base_addr=0x5000), cipher)
        self.assertEqual(fw.sfc_crypt(cipher, base_addr=0x5000), plain)
        # partial final block decrypts as the block's head
        self.assertEqual(
            fw.sfc_crypt(cipher[:4], base_addr=0x5000), plain[:4])

    def test_undefined_bases_refused_not_guessed(self):
        for base in (0x0, 0x3FE0, 0x4001, 0x4010, 0xFFFF0):
            with self.subTest(base=hex(base)):
                with self.assertRaises(ValueError):
                    fw.sfc_crypt(bytes(32), base_addr=base)
        with self.assertRaises(ValueError):
            fw.sfc_crypt(bytes(32), chip_key=0x10000)
        with self.assertRaises(ValueError):
            fw.sfc_crypt(bytes(64), base_addr=fw.FLASH_SIZE - 32)


class DryRunTest(unittest.TestCase):
    def test_plan_sectors_and_blockers(self):
        package = fw.build_fwsc(fake_app(9000))
        plan = fw.dry_run_plan(package)
        self.assertEqual(plan.app_sectors,
                         (0x4000, 0x5000, 0x6000))
        self.assertEqual(plan.head_sectors,
                         (0x0, 0x1000, 0x2000, 0x3000))
        self.assertEqual(plan.staging_sector, fw.OTA_STAGING)
        joined = " ".join(plan.blockers)
        self.assertIn("not the vendor UFW", joined)
        self.assertIn("not a boot head", joined)
        self.assertIn("plaintext", joined)
        self.assertNotIn("preset bank", joined)
        self.assertEqual(plan.warnings, ())

    def test_encrypted_and_bank_overlap_blockers(self):
        # padded app reaching past 0x65000 overlaps the preset bank
        package = fw.build_fwsc(fake_app(0x62000), encrypt=True,
                                product="Other_1", version="")
        plan = fw.dry_run_plan(package)
        joined = " ".join(plan.blockers)
        self.assertIn("no captured vendor vector", joined)
        self.assertIn("preset bank", joined)
        self.assertEqual(len(plan.warnings), 2)

    def test_dry_run_rejects_corrupt_package(self):
        package = bytearray(fw.build_fwsc(fake_app(100)))
        package[fw.APP_BASE] ^= 1
        with self.assertRaises(ValueError):
            fw.dry_run_plan(bytes(package))

    def test_cli_dry_run_writes_nothing_and_same_path_refused(self):
        run_cli = CliTest("test_build_verify_simulate_cli").run_cli
        with tempfile.TemporaryDirectory() as tmp:
            app_path = Path(tmp) / "app.bin"
            pkg_path = Path(tmp) / "out.fwsc"
            app_path.write_bytes(fake_app(3000))
            self.assertEqual(
                run_cli(str(app_path), str(pkg_path)).returncode, 0)
            before = sorted(p.name for p in Path(tmp).iterdir())
            dry = run_cli("--dry-run", str(pkg_path))
            self.assertEqual(dry.returncode, 0, dry.stderr)
            self.assertIn("DRY RUN", dry.stdout)
            self.assertIn("BLOCKED, not flashable", dry.stdout)
            self.assertIn("not permission to flash", dry.stdout)
            self.assertEqual(
                sorted(p.name for p in Path(tmp).iterdir()), before)
            # build output over the input binary is refused, input kept
            same = run_cli(str(app_path), str(app_path))
            self.assertNotEqual(same.returncode, 0)
            self.assertEqual(app_path.read_bytes(), fake_app(3000))



def _mask(data: bytes, key: int = 0xFFFF) -> bytes:
    """Fixture masking: continuous LFSR stream (self-inverse)."""
    out = bytearray(len(data))
    k = key
    for i, b in enumerate(data):
        out[i] = b ^ (k & 0xFF)
        k = ((k << 1) ^ (0x1021 if k & 0x8000 else 0)) & 0xFFFF
    return bytes(out)


def _head(name: str, offset: int, size: int, flags: int = 0,
          last: bool = False) -> bytes:
    head = bytearray(32)
    struct.pack_into("<I", head, 4, offset)
    struct.pack_into("<I", head, 8, size)
    head[12] = flags
    struct.pack_into("<H", head, 14, 1 if last else 0)
    raw = name.encode("ascii")[:16]
    head[16:16 + len(raw)] = raw
    return bytes(head)


def vendor_fixture(identity="FM-1_015", chip_key=0x980F,
                   isd_crc_ok=True, app_name="app.bin",
                   app_size=0x100, area_size=0x4000,
                   image_size=0xA000, entry_count=None,
                   app_dir_extra=()):
    """Synthetic vendor-shaped package from the traced facts only.

    Test fixture, not a packager: it exists so the validator's
    acceptance matrix can be pinned without committing a vendor
    package. Layout: 20 marker blocks, masked directory with a
    type-0 flash image at stream 0x400, boot heads naming
    isd_config.ini + app_dir_head, SFC area at 0x4000 whose
    directory is app.bin/cfg_tool.bin/VM/PRCT/BTIF."""
    # isd_config blob deriving chip_key: first half zero makes
    # the clamped sum 0x55, so bit i is set iff blob[16+i] == 0.
    blob = bytearray(32)
    for i in range(16):
        blob[16 + i] = 0 if (chip_key >> i) & 1 else 0xFF
    crc = fw.crc16_ccitt(bytes(blob))
    if not isd_crc_ok:
        crc ^= 0xFFFF
    isd = bytes(blob) + struct.pack("<H", crc)

    flash = bytearray(b"\xFF" * image_size)
    flash[0x200:0x200 + len(isd)] = isd
    boot = (_mask(_head("isd_config.ini", 0x200, len(isd)))
            + _mask(_head("app_dir_head", fw.APP_BASE, 0,
                          flags=0x81, last=True)))
    flash[32:32 + len(boot)] = boot

    area = bytearray(b"\xFF" * area_size)
    area[0:32] = _head("app_area_head", 0, area_size)
    directory = b"".join([
        _head(app_name, 0x120, app_size),
        _head("cfg_tool.bin", 0x220, 0x17F),
        _head("VM", 0x8000, 0x1000),
        _head("PRCT", 0, 0x8000),
        _head("BTIF", 0x9000, 0x1000),
        _head("OTP", 0xA000, 0x1000, last=not app_dir_extra),
    ] + [_head(name, off, size, last=(j == len(app_dir_extra) - 1))
         for j, (name, off, size) in enumerate(app_dir_extra)])
    area[32:32 + len(directory)] = directory
    area[0x120:0x120 + 64] = fake_app(64)
    scrambled = fw.sfc_crypt(bytes(area), chip_key=chip_key)
    place = min(len(scrambled), image_size - fw.APP_BASE)
    if place > 0:
        flash[fw.APP_BASE:fw.APP_BASE + place] = scrambled[:place]

    blocks = 20
    hdr = bytearray(blocks * 0x2F)
    count = 1 if entry_count is None else entry_count
    struct.pack_into("<H", hdr, 8, count)
    struct.pack_into("<H", hdr, 0, fw.crc16_ccitt(bytes(hdr[2:0x40])))
    hdr[0:0x40] = _mask(bytes(hdr[0:0x40]))
    entry = bytearray(0x50)
    struct.pack_into("<H", entry, 0, 0)          # type 0: flash
    struct.pack_into("<I", entry, 8, 0x400)      # stream offset
    struct.pack_into("<I", entry, 12, image_size)
    hdr[0x40:0x40 + 0x50] = _mask(bytes(entry))
    stream = bytes(hdr) + b"\xFF" * (0x400 - len(hdr)) + bytes(flash)

    out = bytearray()
    for i in range(blocks):
        out += stream[i * 0x2F:(i + 1) * 0x2F]
        out.append((ord(identity[i]) + i + 1) & 0xFF
                   if i < len(identity) else 0x7D)
    out += stream[blocks * 0x2F:]
    return bytes(out)


class VendorAcceptanceMatrixTest(unittest.TestCase):
    """Traced loader matrix (docs/sfc-research-notes.md), pinned
    on synthetic vendor-shaped fixtures: shape acceptance is
    never integrity and never vendor acceptance."""

    def test_vendor_shaped_accepted_with_holes_reported(self):
        pkg = vendor_fixture()
        verdict = fw.classify_fwsc(pkg)
        self.assertEqual(verdict.kind, "vendor-shaped")
        self.assertTrue(verdict.accepted_by_emulator_model)
        info = verdict.info
        self.assertEqual(info.identity, "FM-1_015")
        self.assertEqual(info.blocks, 20)
        self.assertFalse(info.blocks_fallback)
        self.assertEqual(info.chip_key, 0x980F)
        self.assertTrue(info.chip_key_crc_checked)
        self.assertEqual(info.app_area_offset, 0x4000)
        self.assertEqual(info.app_area_size, 0x4000)
        self.assertEqual(
            [h.name for h in info.app_directory],
            ["app.bin", "cfg_tool.bin", "VM", "PRCT", "BTIF", "OTP"])
        self.assertEqual(info.app_entry("app.bin").offset, 0x120)
        joined_w = " ".join(info.warnings)
        self.assertIn("markers are not CRC-covered", joined_w)
        self.assertIn("not CRC-checked", joined_w)
        joined_b = " ".join(info.blockers)
        self.assertIn("UNVERIFIED", joined_b)
        self.assertIn("no write/flash mode", joined_b)
        self.assertEqual(fw.vendor_shape_gaps(pkg), ())
        dry = fw.vendor_dry_run(pkg)
        self.assertEqual(dry.image_sectors, 0xA000 // fw.SECTOR)
        self.assertEqual(dry.app_area_sectors, 4)

    def test_flipside_refused_by_name_with_gaps(self):
        for encrypt in (False, True):
            with self.subTest(encrypt=encrypt):
                pkg = fw.build_fwsc(fake_app(3000), encrypt=encrypt)
                self.assertTrue(fw.is_flipside_package(pkg))
                verdict = fw.classify_fwsc(pkg)
                self.assertEqual(verdict.kind, "flipside")
                self.assertFalse(verdict.accepted_by_emulator_model)
                self.assertIn("FLIPSIDE package (non-vendor "
                              "container)", verdict.reason)
                gaps = " ".join(verdict.gaps)
                for needle in ("marker header", "UFW directory",
                               "isd_config.ini", "app_dir_head",
                               "ota.bin", "captured vendor vector"):
                    self.assertIn(needle, gaps)
                with self.assertRaises(ValueError):
                    fw.inspect_vendor_fwsc(pkg)
        # The packaging dry-run carries the same gap list.
        plan = fw.dry_run_plan(fw.build_fwsc(fake_app(3000)))
        self.assertTrue(plan.vendor_gaps)

    def test_refused_rows(self):
        pkg = vendor_fixture()
        cases = {
            "empty": (b"", "too short"),
            "truncated-half": (pkg[:len(pkg) // 2], "truncated"),
            "truncated-1000": (pkg[:1000], "truncated"),
            "garbage": (bytes(4096), "too short|not an FM-1"),
            "no-app-bin": (vendor_fixture(app_name="nope.bin"),
                           "no app.bin"),
            "area-past-image": (vendor_fixture(area_size=0x8000),
                                "app area runs past"),
            "app-bin-past-area": (
                vendor_fixture(app_size=0x8000),
                "app.bin runs past"),
            "entry-count-overflow": (
                vendor_fixture(entry_count=100),
                "does not fit"),
            "duplicate-app-bin": (
                vendor_fixture(app_dir_extra=(("app.bin", 0x120,
                                               0x10),)),
                "multiple app.bin"),
        }
        for name, (data, needle) in cases.items():
            with self.subTest(case=name):
                verdict = fw.classify_fwsc(data)
                self.assertEqual(verdict.kind, "refused")
                self.assertFalse(verdict.accepted_by_emulator_model)
                self.assertRegex(verdict.reason, needle)
        # Header byte flip: header CRC refusal.
        bad = bytearray(pkg)
        bad[10] ^= 0xFF
        verdict = fw.classify_fwsc(bytes(bad))
        self.assertEqual(verdict.kind, "refused")
        self.assertIn("header CRC16", verdict.reason)

    def test_accepted_despite_flips_rows(self):
        pkg = vendor_fixture()
        # Identity marker flip: accepted, identity changes.
        bad = bytearray(pkg)
        bad[2 * 0x30 + 0x2F] ^= 0x01
        verdict = fw.classify_fwsc(bytes(bad))
        self.assertEqual(verdict.kind, "vendor-shaped")
        self.assertNotEqual(verdict.info.identity, "FM-1_015")
        # App-area byte flip and last-byte flip: accepted; the
        # integrity hole is a warning, not a silent pass.
        app_at = 0x400 + fw.APP_BASE + 0x120 + 20  # +20 markers
        for at in (app_at, len(pkg) - 1):
            with self.subTest(at=at):
                bad = bytearray(pkg)
                bad[at] ^= 0xFF
                verdict = fw.classify_fwsc(bytes(bad))
                self.assertEqual(verdict.kind, "vendor-shaped")
                self.assertIn("not CRC-checked",
                              " ".join(verdict.info.warnings))

    def test_unchecked_isd_crc_and_wrong_key(self):
        verdict = fw.classify_fwsc(vendor_fixture(isd_crc_ok=False))
        self.assertEqual(verdict.kind, "vendor-shaped")
        self.assertFalse(verdict.info.chip_key_crc_checked)
        self.assertIn("taken unchecked",
                      " ".join(verdict.info.warnings))
        verdict = fw.classify_fwsc(vendor_fixture(chip_key=0x1234))
        self.assertEqual(verdict.kind, "vendor-shaped")
        self.assertEqual(verdict.info.chip_key, 0x1234)
        self.assertIn("not this unit's package",
                      " ".join(verdict.info.blockers))

    def test_identity_expectation_is_warning_not_refusal(self):
        info = fw.inspect_vendor_fwsc(
            vendor_fixture(), expected_identity="FM-1_999")
        self.assertIn("identity 'FM-1_015' != expected",
                      " ".join(info.warnings))

    def test_container_counting_and_cap(self):
        blocks, identity = fw.container_blocks_identity(
            vendor_fixture(identity="SMK-37 Pro_016"))
        self.assertEqual((blocks, identity), (20, "SMK-37 Pro_016"))
        crafted = (b"\x00" * 0x2F + b"\x7D") * 5000
        blocks, _ = fw.container_blocks_identity(crafted)
        self.assertLessEqual(blocks, fw.VENDOR_MAX_BLOCKS)

    def test_unscramble_matches_sfc_crypt_at_app_base(self):
        data = fake_app(5000)
        self.assertEqual(
            fw._unscramble_area(fw.sfc_crypt(data), fw.APP_BASE,
                                fw.CHIP_KEY),
            data)

    def test_cli_vendor_dry_run_writes_nothing(self):
        run_cli = CliTest("test_build_verify_simulate_cli").run_cli
        with tempfile.TemporaryDirectory() as tmp:
            vendor_path = Path(tmp) / "vendor.fwsc"
            flip_path = Path(tmp) / "flip.fwsc"
            vendor_path.write_bytes(vendor_fixture())
            flip_path.write_bytes(fw.build_fwsc(fake_app(3000)))
            before = sorted(p.name for p in Path(tmp).iterdir())
            ok = run_cli("--vendor-dry-run", str(vendor_path))
            self.assertEqual(ok.returncode, 0, ok.stderr)
            self.assertIn("vendor-shaped", ok.stdout)
            self.assertIn("UNVERIFIED", ok.stdout)
            self.assertIn("not permission to flash", ok.stdout)
            self.assertIn("app.bin@0x120", ok.stdout)
            refused = run_cli("--vendor-dry-run", str(flip_path))
            self.assertNotEqual(refused.returncode, 0)
            self.assertIn("flipside", refused.stdout)
            self.assertIn("vendor-shape gap:", refused.stdout)
            dry = run_cli("--dry-run", str(flip_path))
            self.assertEqual(dry.returncode, 0, dry.stderr)
            self.assertIn("Vendor-shape gaps", dry.stdout)
            self.assertEqual(
                sorted(p.name for p in Path(tmp).iterdir()), before)
            # No flash/write mode exists on the CLI surface.
            help_out = run_cli("--help")
            self.assertNotIn("--flash", help_out.stdout)
            self.assertNotIn("--write", help_out.stdout)

class OtaStagingTest(unittest.TestCase):
    """Two-stage OTA staging simulation (block H): stage loader,
    UPDATA_PARM record, boot decision, loader install, resume.
    Loader bytes are synthetic model input; nothing here claims
    vendor-loader acceptance or writes hardware."""

    def setUp(self):
        self.app = fake_app(9000)          # 3 padded sectors
        self.package = fw.build_fwsc(self.app)
        self.loader = bytes((i * 17 + 5) % 256 for i in range(600))

    def test_end_to_end_preserves_regions(self):
        flash = fw._seeded_flash()
        before = {r: flash.read(r[0], r[1] - r[0])
                  for r in fw.OTA_PRESERVED}
        old_app = flash.read(fw.APP_BASE, 12288)
        result = fw.simulate_ota(self.package, self.loader,
                                 flash=flash)
        self.assertEqual(result.boot_after, "app")
        self.assertEqual(result.identity, "ota-Pocket AMP_900")
        self.assertEqual(result.sectors_written, 3)
        self.assertEqual(result.sectors_skipped, 0)
        self.assertNotEqual(old_app,
                            flash.read(fw.APP_BASE, 12288))
        self.assertEqual(
            flash.read(fw.APP_BASE, 12288),
            self.package[fw.APP_BASE:fw.APP_BASE + 12288])
        for region, data in before.items():
            self.assertEqual(flash.read(region[0],
                                        region[1] - region[0]),
                             data, f"region {region} preserved")
        # Staging erased, record invalidated.
        self.assertEqual(
            flash.read(fw.OTA_STAGING,
                       fw.OTA_STAGING_END - fw.OTA_STAGING),
            b"\xFF" * (fw.OTA_STAGING_END - fw.OTA_STAGING))
        self.assertEqual(fw.ota_boot_decision(flash), "app")

    def test_encrypted_package_installs_stored_form(self):
        package = fw.build_fwsc(self.app, encrypt=True)
        flash = fw._seeded_flash()
        fw.simulate_ota(package, self.loader, flash=flash)
        self.assertEqual(
            flash.read(fw.APP_BASE, 12288),
            package[fw.APP_BASE:fw.APP_BASE + 12288])
        self.assertEqual(fw.sfc_crypt(
            flash.read(fw.APP_BASE, len(self.app))), self.app)

    def test_boot_decision_matrix(self):
        flash = fw._seeded_flash()
        self.assertEqual(fw.ota_boot_decision(flash), "app",
                         "dirty staging, no record: app")
        fw.ota_stage_loader(flash, self.loader)
        self.assertEqual(fw.ota_boot_decision(flash), "app",
                         "staged loader, no record: app")
        fw.ota_write_record(flash, "ota-Pocket AMP_900")
        self.assertEqual(fw.ota_boot_decision(flash), "loader")
        # Corrupt the staged loader body (NOR: clear a bit).
        addr = fw.OTA_STAGING + fw.LOADER_HEAD_SIZE + 10
        flash.write(addr, bytes([flash.read(addr, 1)[0] & 0xFE]))
        self.assertEqual(fw.ota_boot_decision(flash), "recovery",
                         "valid record + damaged loader: recovery")
        # Corrupt the record: back to app (staging ignored).
        flash.write(fw.OTA_RECORD + 6, b"\x00")
        self.assertEqual(fw.ota_boot_decision(flash), "app")

    def test_record_layout(self):
        rec = fw.build_updata_parm("ota-Pocket AMP_900")
        self.assertEqual(len(rec), 112)
        self.assertEqual(struct.unpack_from("<HH", rec, 2),
                         (0x5A0D, 0x5A01))
        self.assertEqual(rec[6:8], b"AT")
        self.assertEqual(rec[8:26], b"ota-Pocket AMP_900")
        self.assertEqual(struct.unpack_from("<I", rec, 72)[0],
                         fw.OTA_STAGING)
        crc = struct.unpack_from("<H", rec, 0)[0]
        self.assertNotEqual(crc, 0)
        self.assertEqual(crc, fw.crc16_ccitt(rec[2:80]))
        with self.assertRaises(ValueError):
            fw.build_updata_parm("")
        with self.assertRaises(ValueError):
            fw.build_updata_parm("x" * 64)
        with self.assertRaises(UnicodeEncodeError):
            fw.build_updata_parm("ota-Pocket AMP_9é0")

    def test_refusals(self):
        flash = fw._seeded_flash()
        with self.assertRaises(ValueError):
            fw.ota_stage_loader(flash, b"")
        with self.assertRaises(ValueError):
            fw.ota_stage_loader(flash,
                                b"\x00" * (fw.LOADER_MAX_BODY + 1))
        # Loader stage without a record refuses to install.
        fw.ota_stage_loader(flash, self.loader)
        with self.assertRaises(ValueError):
            fw.ota_run_loader(flash, self.package)
        # Record area not erased (second write) refused.
        fw.ota_write_record(flash, "ota-Pocket AMP_900")
        with self.assertRaises(ValueError):
            fw.ota_write_record(flash, "ota-Pocket AMP_900")
        # App reaching the preset bank refused before any write.
        big = fw.build_fwsc(fake_app(fw.PRESET_BANK[0] - fw.APP_BASE
                                     + 1))
        app_before = flash.read(fw.APP_BASE, 4096)
        with self.assertRaises(ValueError):
            fw.ota_run_loader(flash, big)
        self.assertEqual(flash.read(fw.APP_BASE, 4096), app_before)

    def test_resume_skips_equal_sectors(self):
        flash = fw._seeded_flash()
        fw.ota_stage_loader(flash, self.loader)
        fw.ota_write_record(flash, "ota-Pocket AMP_900")
        # Pre-install the first sector, as a cut mid-install would.
        sector = self.package[fw.APP_BASE:fw.APP_BASE + 4096]
        flash.erase_sector(fw.APP_BASE // 4096)
        flash.write(fw.APP_BASE, sector)
        result = fw.ota_run_loader(flash, self.package)
        self.assertEqual(result.sectors_skipped, 1)
        self.assertEqual(result.sectors_written, 2)
        self.assertEqual(result.boot_after, "app")

    def test_power_cut_matrix(self):
        """Every cut point: old app intact, loader resume, or the
        completed new app. Never torn, never recovery."""
        total = fw.simulate_ota(self.package, self.loader).ops
        self.assertGreater(total, 20)
        new_app = self.package[fw.APP_BASE:fw.APP_BASE + 12288]
        for cut in range(total + 1):
            flash = fw._seeded_flash()
            old_app = flash.read(fw.APP_BASE, 12288)
            preserved = {r: flash.read(r[0], r[1] - r[0])
                         for r in fw.OTA_PRESERVED}
            try:
                fw.simulate_ota(self.package, self.loader,
                                flash=flash, cut_after=cut)
                decision = "done"
            except fw.PowerCut:
                decision = fw.ota_boot_decision(flash)
            app_now = flash.read(fw.APP_BASE, 12288)
            self.assertIn(decision, ("app", "loader", "done"),
                          f"cut {cut}: decision {decision}")
            if decision == "app":
                self.assertIn(app_now, (old_app, new_app),
                              f"cut {cut}: app torn")
                # Redo the whole flow: must succeed from here.
                fw.simulate_ota(self.package, self.loader,
                                flash=flash)
            elif decision == "loader":
                result = fw.ota_run_loader(flash, self.package)
                self.assertEqual(result.boot_after, "app")
            self.assertEqual(flash.read(fw.APP_BASE, 12288),
                             new_app, f"cut {cut}: final app")
            for region, data in preserved.items():
                self.assertEqual(
                    flash.read(region[0], region[1] - region[0]),
                    data, f"cut {cut}: region {region} preserved")

    def test_cli_simulate_ota(self):
        with tempfile.TemporaryDirectory() as tmp:
            pkg = Path(tmp) / "out.fwsc"
            loader = Path(tmp) / "loader.bin"
            pkg.write_bytes(self.package)
            loader.write_bytes(self.loader)
            before = sorted(p.name for p in Path(tmp).iterdir())
            r = subprocess.run(
                [sys.executable,
                 str(Path(__file__).with_name("make_fwsc.py")),
                 "--simulate-ota", str(pkg),
                 "--loader", str(loader)],
                capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("simulated OTA staging", r.stdout)
            self.assertIn("nothing written to hardware", r.stdout)
            self.assertIn("not verified installable", r.stdout)
            self.assertEqual(
                sorted(p.name for p in Path(tmp).iterdir()), before,
                "CLI writes no files")
            # --loader is required and scoped to this mode.
            r = subprocess.run(
                [sys.executable,
                 str(Path(__file__).with_name("make_fwsc.py")),
                 "--simulate-ota", str(pkg)],
                capture_output=True, text=True)
            self.assertNotEqual(r.returncode, 0)

if __name__ == "__main__":
    unittest.main(verbosity=2)
