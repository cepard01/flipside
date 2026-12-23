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

    b1 = open(args.backup1, "rb").read()
    b2 = open(args.backup2, "rb").read()
    img = open(args.image, "rb").read()

    for name, data in (("backup1", b1), ("backup2", b2)):
        if len(data) != FLASH_SIZE:
            return fail(f"{name} is {len(data)} B, not a full 1 MiB dump")
    if b1 != b2:
        diff = next(i for i in range(FLASH_SIZE) if b1[i] != b2[i])
        return fail(f"backups differ at 0x{diff:06X}; read path unreliable")
    sha = hashlib.sha256(b1).hexdigest()
    print(f"backup: 1 MiB x2 identical, sha256 {sha}")

    if not img:
        return fail("image is empty")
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
