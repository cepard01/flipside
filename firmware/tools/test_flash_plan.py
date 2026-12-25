#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Tests for flash_plan.py (dry-run only; nothing is written)."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).resolve().parent / "flash_plan.py"


def fake_backup():
    """Synthetic 1 MiB dump: erased except head/key_mac markers, so
    it is not uniformly blank like a non-dump would be."""
    data = bytearray(b"\xFF" * 0x100000)
    data[0:4] = b"\x01\x02\x03\x04"          # head marker (synthetic)
    data[0xBD000:0xBD004] = b"\x09\x0A\x0B\x0C"  # BTIF marker
    data[0xFF000:0xFF004] = b"\x05\x06\x07\x08"  # key_mac marker
    return bytes(data)


class FlashPlanTest(unittest.TestCase):
    def run_plan(self, b1, b2, img, base=None):
        with tempfile.TemporaryDirectory() as d:
            paths = []
            for name, data in (("b1", b1), ("b2", b2), ("img", img)):
                p = Path(d) / name
                p.write_bytes(data)
                paths.append(str(p))
            cmd = [sys.executable, str(TOOL), "--backup1", paths[0],
                   "--backup2", paths[1], "--image", paths[2]]
            if base:
                cmd += ["--base", base]
            return subprocess.run(cmd, capture_output=True, text=True)

    def test_ok_plan(self):
        r = self.run_plan(fake_backup(), fake_backup(),
                          b"\x00" * 100_000)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn("DRY RUN OK", r.stdout)
        self.assertIn("not permission to flash", r.stdout)
        self.assertIn("protected BTIF", r.stdout)

    def test_refusals(self):
        full = fake_backup()
        cases = [
            (full, full[:-1] + b"\x00", b"\x00" * 1000, None),   # differ
            (b"\xFF" * 1000, full, b"\x00" * 1000, None),        # short
            (full, full, b"\x00" * 400_000, None),               # bank
            (full, full, b"\x00" * 1000, "0xBD000"),             # BTIF
            (full, full, b"", None),                             # empty
            (b"\xFF" * 0x100000, b"\xFF" * 0x100000,
             b"\x00" * 1000, None),                             # blank backup
            (full, full, b"\xFF" * 1000, None),                 # blank image
            (full, full, b"\x00" * 1000, "0x5000"),             # wrong base
            (full, full, b"\x00" * 0x3F00 + b"FLIPFWSC" +
             b"\x00" * 100, None),                              # .fwsc package
        ]
        for b1, b2, img, base in cases:
            with self.subTest(base=base, img=len(img)):
                r = self.run_plan(b1, b2, img, base)
                self.assertEqual(r.returncode, 2, r.stdout)
                self.assertIn("REFUSED", r.stdout)


    def test_blank_btif_refused(self):
        data = bytearray(fake_backup())
        data[0xBD000:0xBE000] = b"\xFF" * 0x1000
        r = self.run_plan(bytes(data), bytes(data), b"\x00" * 1000)
        self.assertEqual(r.returncode, 2, r.stdout)
        self.assertIn("BTIF region is blank", r.stdout)

    def test_same_file_for_both_backups_refused(self):
        with tempfile.TemporaryDirectory() as d:
            backup = Path(d) / "b.bin"
            backup.write_bytes(fake_backup())
            image = Path(d) / "img.bin"
            image.write_bytes(b"\x00" * 1000)
            r = subprocess.run(
                [sys.executable, str(TOOL), "--backup1", str(backup),
                 "--backup2", str(backup), "--image", str(image)],
                capture_output=True, text=True)
            self.assertEqual(r.returncode, 2, r.stdout)
            self.assertIn("three different files", r.stdout)

    def test_missing_input_refused_cleanly(self):
        r = subprocess.run(
            [sys.executable, str(TOOL), "--backup1", "/nonexistent/a",
             "--backup2", "/nonexistent/b", "--image", "/nonexistent/c"],
            capture_output=True, text=True)
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertIn("REFUSED", r.stdout)
        self.assertNotIn("Traceback", r.stderr)


if __name__ == "__main__":
    unittest.main()
