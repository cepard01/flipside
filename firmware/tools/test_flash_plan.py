#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Tests for flash_plan.py (dry-run only; nothing is written)."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOL = Path(__file__).resolve().parent / "flash_plan.py"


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
        r = self.run_plan(b"\xFF" * 0x100000, b"\xFF" * 0x100000,
                          b"\x00" * 100_000)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn("DRY RUN OK", r.stdout)
        self.assertIn("not permission to flash", r.stdout)

    def test_refusals(self):
        full = b"\xFF" * 0x100000
        cases = [
            (full, full[:-1] + b"\x00", b"\x00" * 1000, None),   # differ
            (b"\xFF" * 1000, full, b"\x00" * 1000, None),        # short
            (full, full, b"\x00" * 400_000, None),               # bank
            (full, full, b"\x00" * 1000, "0xBD000"),             # BTIF
            (full, full, b"", None),                             # empty
        ]
        for b1, b2, img, base in cases:
            with self.subTest(base=base, img=len(img)):
                r = self.run_plan(b1, b2, img, base)
                self.assertEqual(r.returncode, 2, r.stdout)
                self.assertIn("REFUSED", r.stdout)


if __name__ == "__main__":
    unittest.main()
