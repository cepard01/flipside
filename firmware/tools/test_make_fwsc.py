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


if __name__ == "__main__":
    unittest.main(verbosity=2)
