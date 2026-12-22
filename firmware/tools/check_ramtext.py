#!/usr/bin/env python3
"""RAMTEXT gate for the cross ELF.

The SPI NOR driver runs with XIP switched off, so everything it
executes or reads must live in SRAM. This gate fails the cross build
unless, in the linked ELF:

  * .ram_text is non-empty and fits the 24 KiB RAMTEXT region,
  * the four fl_*_ram entry points sit inside .ram_text,
  * no instruction in .ram_text references the XIP window
    [0x02000000, 0x02100000) -- branch/call target or loaded
    constant (that would be XIP code or .rodata read while the
    flash is busy / XIP is off).

Usage: check_ramtext.py <elf> <toolchain-bin-dir>
Exit 0 = pass, 1 = violation, 2 = could not check (also a failure:
this gate never skips silently).
"""
import re
import subprocess
import sys

RAMTEXT_BASE = 0x01C00000
RAMTEXT_SIZE = 0x6000
XIP_BASE = 0x02000000
XIP_END = 0x02100000
ENTRY_POINTS = ("fl_jedec_ram", "fl_erase4k_ram", "fl_prog_ram", "fl_read_ram")


def run(cmd):
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as exc:
        print(f"check_ramtext: cannot run {cmd[0]}: {exc}", file=sys.stderr)
        sys.exit(2)
    if out.returncode != 0:
        print(f"check_ramtext: {cmd[0]} failed:\n{out.stderr}", file=sys.stderr)
        sys.exit(2)
    return out.stdout


def main():
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    elf, bindir = sys.argv[1], sys.argv[2].rstrip("/")
    errors = []

    nm = run([f"{bindir}/nm", elf])
    syms = {}
    for line in nm.splitlines():
        m = re.match(r"^([0-9a-fA-F]+)\s+\S\s+(\S+)$", line.strip())
        if m:
            syms[m.group(2)] = int(m.group(1), 16)
    for name in ("_rt_start", "_rt_end", *ENTRY_POINTS):
        if name not in syms:
            errors.append(f"missing symbol {name}")
    if errors:
        for e in errors:
            print(f"check_ramtext: FAIL {e}", file=sys.stderr)
        return 1
    rt_start, rt_end = syms["_rt_start"], syms["_rt_end"]
    size = rt_end - rt_start
    if rt_start != RAMTEXT_BASE:
        errors.append(f"_rt_start {rt_start:#x} != RAMTEXT base {RAMTEXT_BASE:#x}")
    if size == 0:
        errors.append(".ram_text is empty (flash driver not in RAM)")
    if size > RAMTEXT_SIZE:
        errors.append(f".ram_text {size} B overflows RAMTEXT ({RAMTEXT_SIZE} B)")
    for name in ENTRY_POINTS:
        if not (rt_start <= syms[name] < rt_end):
            errors.append(f"{name} at {syms[name]:#x} outside .ram_text")

    dis = run([f"{bindir}/objdump", "-d", elf])
    in_ram = False
    checked = 0
    for line in dis.splitlines():
        if line.startswith("Disassembly of section "):
            in_ram = line.strip() == "Disassembly of section .ram_text:"
            continue
        if not in_ram:
            continue
        checked += 1
        # Annotated targets/constants: <symbol : hexaddr>
        for addr_s in re.findall(r"<[^>]*:\s*([0-9a-fA-F]+)\s*>", line):
            addr = int(addr_s, 16)
            if XIP_BASE <= addr < XIP_END:
                errors.append(f".ram_text references XIP {addr:#x}: {line.strip()}")
    if checked == 0:
        errors.append("no .ram_text disassembly found")

    if errors:
        for e in errors:
            print(f"check_ramtext: FAIL {e}", file=sys.stderr)
        return 1
    print(f"check_ramtext: OK .ram_text {size} B at {rt_start:#x}, "
          f"{len(ENTRY_POINTS)} entry points inside, no XIP references")
    return 0


if __name__ == "__main__":
    sys.exit(main())
