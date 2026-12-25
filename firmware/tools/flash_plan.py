#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""flash_plan.py — dry-run flash planner/verifier. Writes NOTHING.

FLIPSIDE flashing is blocked (docs/flash-safety.md): SFC/container
unproven, no 1 MiB backup of Pedro's unit yet. This tool exists so
the day those clear, the write plan is machine-checked first:
two independent 1 MiB backups byte-identical + SHA-256 recorded,
image fits the app area and ends before the preset bank, write
ranges never touch head/protected regions, sector erase list and
NOR 1->0-only programming feasibility vs the backup contents.

There is deliberately no --write flag and no device access.
Exit 0 = plan is internally consistent (still NOT permission to
flash); exit 2 = a hard rule failed.
"""
import argparse
import hashlib
import os
import sys

FLASH_SIZE = 0x100000
HEAD = (0x000000, 0x004000)
APP = (0x004000, 0x0A5000)
BANK = (0x065000, 0x0A5000)  # preset journal inside app tail
VM = (0x0A5000, 0x0BD000)
PROTECTED = [(0x0BD000, 0x0BE000, "BTIF"), (0x0BE000, 0x0BF000, "OTP"),
             (0x0BF000, 0x0FF000, "USR"), (0x0FF000, 0x100000, "key_mac")]
SECTOR = 0x1000


def fail(msg):
    print(f"flash_plan: REFUSED: {msg}")
    return 2


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--backup1", required=True)
    ap.add_argument("--backup2", required=True)
    ap.add_argument("--image", required=True, help="raw app binary")
    ap.add_argument("--base", type=lambda x: int(x, 0), default=APP[0])
    args = ap.parse_args(argv)

    # Two reads of the same file prove nothing about the read path,
    # and the image must not be one of the backups.
    paths = [os.path.realpath(p) for p in
             (args.backup1, args.backup2, args.image)]
    if len(set(paths)) != 3:
        return fail("backup1, backup2 and image must be three "
                    "different files")
    try:
        with open(args.backup1, "rb") as f:
            b1 = f.read()
        with open(args.backup2, "rb") as f:
            b2 = f.read()
        with open(args.image, "rb") as f:
            img = f.read()
    except OSError as exc:
        return fail(f"cannot read input: {exc}")

    for name, data in (("backup1", b1), ("backup2", b2)):
        if len(data) != FLASH_SIZE:
            return fail(f"{name} is {len(data)} B, not a full 1 MiB dump")
    if b1 != b2:
        diff = next(i for i in range(FLASH_SIZE) if b1[i] != b2[i])
        return fail(f"backups differ at 0x{diff:06X}; read path unreliable")
    if b1 in (b"\xFF" * FLASH_SIZE, b"\x00" * FLASH_SIZE):
        return fail("backup is uniformly blank; that is not a dump "
                    "of a real unit (head/key_mac would be present)")
    sha = hashlib.sha256(b1).hexdigest()
    print(f"backup: 1 MiB x2 identical, sha256 {sha}")
    # Per-unit calibration/identity fingerprint: record these with
    # the backup so any later dump can prove BTIF & co. survived.
    # A blank BTIF means calibration is already gone (or this is
    # not a Pocket AMP dump) -- refuse to plan around it.
    for lo, hi, name in PROTECTED:
        region = b1[lo:hi]
        print(f"protected {name} [0x{lo:06X},0x{hi:06X}) "
              f"sha256 {hashlib.sha256(region).hexdigest()}")
        if name == "BTIF" and region in (b"\xFF" * len(region),
                                         b"\x00" * len(region)):
            return fail("BTIF region is blank: Bluetooth calibration/"
                        "identity missing in this backup; do not flash "
                        "until a dump with intact BTIF exists "
                        "(docs/bluetooth-calibration.md)")

    if not img:
        return fail("image is empty")
    if img == b"\xFF" * len(img):
        return fail("image is all 0xFF (erased state, not an app)")
    # A FLIPSIDE .fwsc package is not a raw app binary: its manifest
    # sits at head offset 0x3F00 (tools/make_fwsc.py). Point at the
    # package dry-run instead of planning to write head+app raw.
    if len(img) > 0x3F08 and img[0x3F00:0x3F08] == b"FLIPFWSC":
        return fail("image is a FLIPSIDE .fwsc package, not a raw app "
                    "binary; use make_fwsc.py --dry-run for packages")
    if args.base != APP[0]:
        return fail(f"base 0x{args.base:X} is not the app base "
                    f"0x{APP[0]:X}; partial/relocated app writes are "
                    "not supported (the app executes from 0x4000)")
    start, end = args.base, args.base + len(img)
    if start < APP[0] or end > APP[1]:
        return fail(f"image [0x{start:06X},0x{end:06X}) outside app "
                    f"[0x{APP[0]:06X},0x{APP[1]:06X})")
    if end > BANK[0]:
        return fail(f"image ends 0x{end:06X}, overlaps preset bank "
                    f"[0x{BANK[0]:06X},0x{BANK[1]:06X}); bank preservation "
                    "is not implemented, so this plan is refused")
    for lo, hi, name in PROTECTED + [(HEAD[0], HEAD[1], "head")]:
        if start < hi and end > lo:
            return fail(f"image touches protected {name} "
                        f"[0x{lo:06X},0x{hi:06X})")
    print(f"image: {len(img)} B at 0x{start:06X}, "
          f"sha256 {hashlib.sha256(img).hexdigest()}")

    first = start & ~(SECTOR - 1)
    last = (end - 1) & ~(SECTOR - 1)
    sectors = list(range(first, last + 1, SECTOR))
    # NOR feasibility after erase is trivial; the interesting check
    # is which sectors differ from backup at all (wear/plan size).
    changed = [s for s in sectors
               if b1[s:s + SECTOR] != img[s - start:s - start + SECTOR]
               .ljust(SECTOR, b"\xFF")]
    print(f"plan: erase+program {len(sectors)} sectors "
          f"[0x{first:06X},0x{last + SECTOR:06X}), "
          f"{len(changed)} differ from backup; bank/VM/protected "
          "untouched")
    print("flash_plan: DRY RUN OK — internally consistent. This is "
          "not permission to flash: SFC/container proof, recovery "
          "rehearsal and Pedro's explicit go are still required "
          "(docs/flash-safety.md).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
