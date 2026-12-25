#!/usr/bin/env python3
"""Mechanical base-invariant gate for FLIPSIDE portable code.

Enforces docs/architecture.md rules that a compiler cannot:
  1. No heap / alloca / unsafe string functions in app/, dsp/, include/.
  2. No libm transcendentals outside dsp/flip_fx.c, where they are used
     only at init / parameter-change time to precompute coefficients
     (never in the per-sample audio path).
  3. Per-function stack usage in app/ + dsp/ stays within budget and no
     function has unbounded dynamic stack (VLA / alloca).
  4. Reproducible build: portable objects compiled twice from two
     different directory trees (with debug info) are byte-identical,
     and no __DATE__/__TIME__/__TIMESTAMP__ macros appear in portable
     code (build time must never leak into the firmware; the version
     stamp is the git hash, see Makefile).
  5. Portable (app/ + dsp/) text/data/BSS totals stay within the budgets
     in docs/architecture.md, so a new large static buffer cannot sneak
     in unreviewed. Host -O2 sizes are a proxy; the pi32v2 cross-build
     remains authoritative once the JieLi toolchain is available.

Exit 0 = gate passed, 1 = violation (each printed with file:line).
License: GPL-3.0-only (see ../LICENSE)
"""

import hashlib
import os
import shutil
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORTABLE_DIRS = ["app", "dsp", "include"]
STACK_BUDGET_BYTES = 512  # measured max 2026-12-25: flip_fx_process
# exactly 512 B at host -O0 (zero headroom; nested under
# flip_app_process_block 432 B dynamic,bounded -- per-function
# budget, call-chain depth is not gated), then
# flip_ble_radio_link_advertise 496 B dynamic,bounded.
# Portable size budgets (host -O2 proxy, docs/memory-map.md).
# Real SRAM: RAM 72 KiB + POOL 368,384 B (app.ld LENGTH 0x59F00;
# "368 KiB"/376,832 B in older notes was an arithmetic error --
# QA audit 2026-12-25) for .data/.bss/.pool,
# stacks and the reserved boot area excluded; app.ld ASSERTs enforce
# the hard per-region limits at cross-link time. This gate is the
# early warning: portable BSS (framebuffer 115200 + flip_fx_chain_t
# ~94.8 KiB + misc, measured 2026-12-22) may grow to 320 KiB, leaving
# >= 120 KiB of POOL/RAM for HAL state, IR/looper buffers and morph
# state. Growing past it requires a conscious budget bump with the
# new state documented, not silence.
# Text budget bumped 32 -> 36 KiB for the UI parity block
# (PLAY/CHAIN screens, SELECT/EDIT modes, chain list, pot overlay;
# measured 35,398 B with the pot overlay). Justification: the
# app flash area is 659,456 B and the pi32v2 cross binary is
# ~40 KiB against the 397,312 B load-image gate before the preset
# bank region, so 36 KiB of portable text keeps >90% flash
# headroom while still catching unreviewed growth. Data/BSS
# budgets are unchanged.
TEXT_BUDGET_BYTES = 400 * 1024  # 384 -> 400 KiB 2026-12-25 (QA
# audit): backup/restore v3 (124 records), curated preset sets
# v2/v3 + install choice, SFX MOD set (ring/bitcrusher/slicer/
# lo-fi) and version stamping landed after the 384 KiB bump
# without one; measured portable text 399,337 B at cbc602d
# (gate was failing), data/BSS inside budget. Cross bin
# 296,056 B vs the 397,312 B load gate (~25% flash headroom)
# stays authoritative. 352 -> 384 KiB 2026-12-24, single
# integrated bump for the four parallel blocks merged onto 2f045b9
# (baseline already measured 375,468 B: gap equivalents + KEYS
# dedicated mode landed without a bump): IR85 long-IR module
# +3,912 B, BT-music coexistence scheduler/mixer +3,605 B,
# split16 duplicate blocks +4,819 B, NAM 6-capture library
# +2,668 B; measured integrated text 390,472 B (docs/ir85.md,
# docs/bt-music-coexistence.md,
# docs/split16.md, docs/nam-a2lite.md). Cross bin vs the
# 397,312 B load gate remains authoritative; no cross toolchain
# in those worktrees, cross size not re-measured at integration.
# 336 -> 352 KiB 2026-12-24 (automation):
# assignable LFO/envelope engine (dsp/flip_auto.c), AUTO screen,
# AU record extension and editor/footswitch wiring; measured
# 350,727 B host. Cross bin measured this block in README test
# evidence vs the 397,312 B load gate, which remains
# authoritative.
# 320 -> 336 KiB 2026-12-24 (pitch):
# pitch/harmonizer (dual-tap shifter dsp/flip_pitch.c, PITCH
# screen, PH record extension, editor/footswitch/CC wiring;
# measured 331,941 B host).
# 288 -> 320 KiB 2026-12-24 (NAM):
# NAM A2-Lite dedicated mode (fixed-point inference + binary
# validation + synthetic model in dsp/flip_nam.c, NAM screen,
# editor upload protocol, A/B bank persistence in flip_app.c;
# measured 303,416 B host). Cross bin measured this block:
# 231,688 B vs the 397,312 B load gate (58%), flash headroom
# stays >40%; the load gate remains authoritative.
# 256 -> 288 KiB 2026-12-24 (block J):
# blocks G/H/I (BLE app wiring, power/OTA-sim/USB-host model,
# DSP quality MOD7/DLY9/REV7) had already pushed portable text
# past 256 KiB without a bump; block J telemetry adds ~5.5 KiB
# (measured 279,524 B host). Cross bin measured this block:
# 213,852 B vs the 397,312 B load gate (54%), so flash headroom
# stays >45%; the load gate remains authoritative.
# 224 -> 256 KiB 2026-12-24:
# BLE bonding persistence (journal slot 124) + LL control
# procedures (feature/version/ping/conn-update/channel-map/
# terminate) + LE Secure Connections (original P-256 ECDH,
# AES-CMAC, f4/f5/f6) (measured 247,051 B host; cross bin
# not measured this block -- no JieLi toolchain on the VM --
# host proxy only, the 397,312 B load gate stays
# authoritative when cross runs).
# 208 -> 224 KiB 2026-12-24:
# BLE radio HAL + connection-event scheduler + AES-128/CCM/c1/s1
# crypto (measured 219,155 B host; cross bin not measured this
# block -- no JieLi toolchain on the VM -- host proxy only, the
# 397,312 B load gate stays authoritative when cross runs).
# 192 -> 208 KiB 2026-12-23:
# portable BLE LL/L2CAP/SMP stack + SBC unpack stage
# (measured 205,189 B host; cross bin 172,188 B vs 397,312 B gate).
# 176 -> 192 KiB earlier:
# BLE ATT/GATT server + A2DP/RTP SBC unpacking + battery EST model
# (measured 190,645 B host; cross bin vs 397,312 B gate authoritative).
# 168 -> 176 KiB earlier:
# 20 amp + 20 cab voicings / 80 factory presets (9370db0) +
# UAC1 audio rings/descriptors + battery gauge (measured
# 178,311 B host; cross bin 159,476 B vs the 397,312 B gate).
# 164 -> 168 KiB earlier:
# KEYS FM synth (dsp/flip_keys.c: 16 voices, phase/sine tables,
# BLE/USB note dispatch; measured 167,722 B, cross bin 150,620 B
# vs the 397,312 B load gate). 152 -> 164 KiB earlier:
# BLE-MIDI decoder + Chocolate Plus footswitch assignment +
# editor backup/restore + CONNECT/SYSTEM screens (measured
# 164,170 B; cross bin vs the 397,312 B load gate is the
# authoritative flash check). 148 -> 152 KiB earlier:
# setlist screen/navigation/persistence/editor (measured 152,930 B).
# 144 -> 148 KiB earlier:
# USB-MIDI dispatch/descriptors + global 5-band EQ DSP/screen/editor
# (measured 148,180 B; cross bin ~137 KiB vs 397,312 B load gate).
# 128 -> 144 KiB earlier: AMP/MOD
# DSP + model tables/descriptions + schema v2 (measured 136,524 B).
# 112 -> 128 KiB earlier: stage C
# 56/28px subsets + ARCH20 (measured 121,722 B; legacy 5x7 removed).
# 96 -> 112 KiB earlier: stage B
# PARAM 48px subset + stage A lists (the documented second bump).
# 50 -> 96 KiB earlier: faithful
# UI stage 0+1 (2bpp Archivo/Plex bitmap fonts + HOME; measured
# 85,482 B; unused font sizes are compiler-dropped until their
# stage, full set ~+28 KiB more - one more documented bump then).
# 48 -> 50 KiB earlier: L1 UI
# (signal-chain HOME, dynamic hint bar, drive model switching;
# measured 49,198 B). 46 -> 48 KiB earlier: looper
# DSP (dsp/flip_tools.c, measured portable text 47,637 B);
# flash gate remains 397312 B, >88% headroom.
DATA_BUDGET_BYTES = 11264  # 9216 -> 11264 2026-12-24, same single
# integrated bump as TEXT above: baseline at 2f045b9 already
# measured 9,868 B (gap equivalents + KEYS dedicated tables,
# unbumped), split16 param rows add 440 B (measured integrated
# total 10,308 B), IR85/BT-coexist/NAM-library add 0 data.
# 8192 -> 9216 2026-12-24: automation
# (LFO shape/sync name tables, AUTO screen rows, 12 param rows;
# measured 8,756 B host; rodata on chip). 7680 -> 8192 earlier:
# KEYS expanded (9-timbre table + mode/arp/div name tables +
# KEYS screen rows; measured 7,980 B host; rodata on chip).
# 7168 -> 7680 earlier: pitch mode/
# key/scale name tables + param rows (measured 7,436 B host;
# rodata on chip). 6912 -> 7168 earlier: drum pattern
# velocity tables (8x3x16 B) + pattern/row name tables (measured
# 6,964 B host; rodata on chip). 6656 -> 6912 earlier: morph
# action/mode name tables (measured 6,660 B host).
# 4608 -> 6656 2026-12-23:
# amp/cab/preset tables (9370db0) + UAC1 descriptor growth
# (measured 6,128 B host; rodata on chip). 4096 -> 4608 earlier:
# CONNECT/SYSTEM row tables + footswitch action names (measured
# 4,408 B host; rodata on chip). 3584 -> 4096 earlier: AMP/MOD tables
# (measured 3,836 B host; rodata on chip). 3072 -> 3584 earlier:
# dialog/rename/
# long-press state + DLY/REV model tables (measured 3,356 B host).
# 2560 -> 3072 earlier: stage A lists
# (more font tables + block table pointers, measured 2,800 B host;
# rodata on chip). 1536 -> 2560 earlier: font table pointers.
# 320 -> 352 KiB 2026-12-23: looper mu-law buffer 132,354 B in POOL
# (measured portable BSS 355,630 B... budget is the host proxy cap;
# real cross .pool 214 KiB + 129 KiB loop = ~343 KiB of 368 KiB,
# leaving ~22 KiB POOL headroom -- IR/morph state must trade
# against that or shrink the loop, documented in architecture.md).
BSS_BUDGET_BYTES = 390 * 1024  # 374 -> 390 KiB 2026-12-24 (NAM):
# NAM resident weights 3,742 B int16 in POOL + status/staging
# state (measured 385,525 B host proxy). The 37.2 KiB
# activation history adds NO BSS: it overlays the looper
# buffer in dedicated mode (flip_looper_arena_claim). Cross
# .pool 361,024 B of 376,832 B, ~15.8 KiB headroom; .bss
# 28,528 B of 72 KiB; app.ld ASSERTs stay authoritative.
# 372 -> 374 KiB 2026-12-24 (block J):
# telemetry log ring/counters/fault ~1.7 KiB host BSS, measured
# 381,047 B total. On chip it lands in the 72 KiB RAM window
# (cross .bss 27,888 B), not POOL (cross .pool 357,444 B of
# 376,832 B, ~19 KiB headroom unchanged); app.ld ASSERTs stay
# authoritative. Was 372 KiB:  # 364 -> 372 KiB 2026-12-24:
# block G app BLE endpoint + bond store + GATT server wired
# into the app/chip path (~3.8 KiB host BSS; endpoint+bonds
# are .pool on chip: cross .pool 357,572 B of 376,832 B,
# ~19 KiB headroom, .bss 23,920 B; measured portable BSS
# 376,555 B host proxy; linker ASSERTs authoritative).
# 358 -> 364 KiB 2026-12-23:
# UAC1 capture+playback rings (2x512 stereo frames, ~4.2 KiB)
# + battery gauge state (measured portable BSS 369,998 B host
# proxy; real cross .pool 352,452 B of 368 KiB, ~24 KiB
# headroom, .bss 21,520 B; linker ASSERTs are authoritative).
# 355 -> 358 KiB earlier:
# BLE SysEx/editor scratch (~0.75 KiB) + restore staging record
# 768 B + session + larger USB editor reply scratch for backup
# chunks (measured portable BSS 364,888 B, POOL headroom ~19 KiB).
# 354 -> 355 KiB earlier:
# USB SysEx/editor scratch + global EQ biquads (2ch x 5, ~288 B in
# chain/POOL; measured portable BSS 362,584 B, POOL headroom ~21 KiB).
# 352 -> 354 KiB earlier: user IR
# (cab_hist 48->128 taps/ch + ir_taps/stage ~1.2 KiB; measured
# portable BSS 361,112 B; POOL headroom ~21 KiB remains)

BANNED_EVERYWHERE = [
    "malloc", "calloc", "realloc", "free", "alloca",
    "strcpy", "strcat", "sprintf", "vsprintf", "gets",
]
LIBM_TRANSCENDENTALS = [
    "pow", "exp", "exp2", "log", "log2", "log10",
    "sin", "cos", "tan", "asin", "acos", "atan", "atan2",
    "sinh", "cosh", "tanh", "sqrt", "cbrt",
]
# Only file allowed libm transcendentals (coefficient design at
# parameter-change time; see architecture.md timing model).
LIBM_ALLOWED_FILE = os.path.join("dsp", "flip_fx.c")


def strip_comments_and_strings(text):
    """Blank out comments and string/char literals, keeping line numbers."""
    out = []
    i, n = 0, len(text)
    state = None  # None, 'line', 'block', 'str', 'chr'
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state is None:
            if c == "/" and nxt == "/":
                state = "line"
                out.append("  ")
                i += 2
            elif c == "/" and nxt == "*":
                state = "block"
                out.append("  ")
                i += 2
            elif c == '"':
                state = "str"
                out.append(" ")
                i += 1
            elif c == "'":
                state = "chr"
                out.append(" ")
                i += 1
            else:
                out.append(c)
                i += 1
        elif state == "line":
            out.append("\n" if c == "\n" else " ")
            if c == "\n":
                state = None
            i += 1
        elif state == "block":
            if c == "*" and nxt == "/":
                out.append("  ")
                i += 2
                state = None
            else:
                out.append("\n" if c == "\n" else " ")
                i += 1
        else:  # str / chr
            quote = '"' if state == "str" else "'"
            if c == "\\":
                out.append("  " if nxt else " ")
                i += 2 if nxt else 1
            elif c == quote or c == "\n":
                out.append("\n" if c == "\n" else " ")
                state = None
                i += 1
            else:
                out.append(" ")
                i += 1
    return "".join(out)


def portable_sources():
    for d in PORTABLE_DIRS:
        full = os.path.join(ROOT, d)
        for name in sorted(os.listdir(full)):
            if name.endswith((".c", ".h")):
                yield os.path.join(d, name)


def check_banned_calls():
    problems = []
    banned_re = re.compile(
        r"\b(" + "|".join(BANNED_EVERYWHERE) + r")\s*\(")
    libm_re = re.compile(
        r"\b(" + "|".join(LIBM_TRANSCENDENTALS) + r")\s*\(")
    for rel in portable_sources():
        with open(os.path.join(ROOT, rel), encoding="utf-8") as fh:
            code = strip_comments_and_strings(fh.read())
        for lineno, line in enumerate(code.splitlines(), 1):
            for m in banned_re.finditer(line):
                problems.append(
                    f"{rel}:{lineno}: banned call {m.group(1)}() "
                    f"(no heap/unsafe strings in portable code)")
            for macro in ("__DATE__", "__TIME__", "__TIMESTAMP__"):
                if macro in code.splitlines()[lineno - 1]:
                    problems.append(
                        f"{rel}:{lineno}: {macro} leaks build time into "
                        f"the firmware (reproducible-build rule)")
            if rel != LIBM_ALLOWED_FILE:
                for m in libm_re.finditer(line):
                    problems.append(
                        f"{rel}:{lineno}: libm {m.group(1)}() outside "
                        f"{LIBM_ALLOWED_FILE} (audio path is fixed-point)")
    return problems


def portable_c_sources():
    return [os.path.join(d, n)
            for d in ("app", "dsp")
            for n in sorted(os.listdir(os.path.join(ROOT, d)))
            if n.endswith(".c")]


def check_stack_budget():
    problems = []
    sources = portable_c_sources()
    cc = os.environ.get("CC", "cc")
    with tempfile.TemporaryDirectory(prefix="flip-stack-") as tmp:
        for rel in sources:
            obj = os.path.join(
                tmp, os.path.basename(rel)[:-2] + ".o")
            # -O0 on purpose: the optimizer can delete a dead VLA at -O2
            # and hide unbounded stack; -O0 reports it as "dynamic".
            cmd = [cc, "-std=c11", "-O0", "-DFLIP_HOST_SIM",
                   "-D_POSIX_C_SOURCE=199309L",
                   "-Iinclude", "-Iapp", "-Idsp",
                   "-fstack-usage", "-c", rel, "-o", obj]
            proc = subprocess.run(cmd, cwd=ROOT, capture_output=True,
                                  text=True)
            if proc.returncode != 0:
                problems.append(
                    f"{rel}: stack-usage compile failed:\n{proc.stderr}")
                continue
            su_path = obj[:-2] + ".su"
            if not os.path.exists(su_path):
                problems.append(f"{rel}: no .su file produced")
                continue
            with open(su_path, encoding="utf-8") as fh:
                for line in fh:
                    parts = line.rstrip("\n").split("\t")
                    if len(parts) < 3:
                        continue
                    where, size_s, kind = parts[0], parts[1], parts[2]
                    try:
                        size = int(size_s)
                    except ValueError:
                        problems.append(f"{where}: unparsable stack {line!r}")
                        continue
                    if kind == "dynamic":
                        problems.append(
                            f"{where}: unbounded dynamic stack "
                            f"(VLA/alloca) not allowed")
                    elif size > STACK_BUDGET_BYTES:
                        problems.append(
                            f"{where}: stack {size} B exceeds budget "
                            f"{STACK_BUDGET_BYTES} B")
    return problems


def check_size_budget():
    """Sum text/data/BSS of portable objects compiled at -O2.

    Returns (problems, totals) where totals is a (text, data, bss)
    tuple, or None when the sizes could not be measured (that is a
    gate failure, never a silent skip)."""
    problems = []
    cc = os.environ.get("CC", "cc")
    with tempfile.TemporaryDirectory(prefix="flip-size-") as tmp:
        objects = []
        for rel in portable_c_sources():
            obj = os.path.join(
                tmp, os.path.basename(rel)[:-2] + ".o")
            cmd = [cc, "-std=c11", "-O2", "-DFLIP_HOST_SIM",
                   "-D_POSIX_C_SOURCE=199309L",
                   "-Iinclude", "-Iapp", "-Idsp",
                   "-c", rel, "-o", obj]
            proc = subprocess.run(cmd, cwd=ROOT, capture_output=True,
                                  text=True)
            if proc.returncode != 0:
                problems.append(
                    f"{rel}: size-budget compile failed:\n{proc.stderr}")
            else:
                objects.append(obj)
        if problems:
            return problems, None
        try:
            proc = subprocess.run(["size"] + objects, cwd=ROOT,
                                  capture_output=True, text=True)
        except OSError as exc:
            return [f"size budget unverifiable: cannot run `size` "
                    f"({exc}); install binutils"], None
        if proc.returncode != 0:
            return [f"size budget unverifiable: `size` failed:\n"
                    f"{proc.stderr}"], None
        totals = [0, 0, 0]
        measured = 0
        for line in proc.stdout.splitlines()[1:]:  # skip header
            fields = line.split()
            if len(fields) < 4:
                continue
            try:
                for i in range(3):
                    totals[i] += int(fields[i])
            except ValueError:
                return [f"size budget unverifiable: unparsable "
                        f"`size` line {line!r}"], None
            measured += 1
        if measured != len(objects):
            return [f"size budget unverifiable: `size` reported "
                    f"{measured} of {len(objects)} objects"], None
    budgets = (("text", TEXT_BUDGET_BYTES),
               ("data", DATA_BUDGET_BYTES),
               ("BSS", BSS_BUDGET_BYTES))
    for (name, budget), total in zip(budgets, totals):
        if total > budget:
            problems.append(
                f"portable {name} {total} B exceeds budget {budget} B "
                f"(document the new state and bump the budget in "
                f"tools/check_base.py + docs/architecture.md together)")
    return problems, tuple(totals)


def check_reproducible_build():
    """Compile portable sources twice from two different trees.

    Debug info is on (-g) so embedded paths would show up; each tree
    is prefix-mapped to "." exactly like the Makefile maps CURDIR.
    Any byte difference, or a failed compile, fails the gate.
    Returns (problems, object_count)."""
    problems = []
    cc = os.environ.get("CC", "cc")
    env = dict(os.environ, SOURCE_DATE_EPOCH="0", ZERO_AR_DATE="1")
    sources = portable_c_sources()
    with tempfile.TemporaryDirectory(prefix="flip-repro-") as tmp:
        hashes = []
        for tag in ("a", "b"):
            tree = os.path.join(tmp, tag)
            for d in PORTABLE_DIRS:
                shutil.copytree(os.path.join(ROOT, d),
                                os.path.join(tree, d))
            tree_hashes = {}
            for rel in sources:
                obj = os.path.join(tree, os.path.basename(rel)[:-2] + ".o")
                cmd = [cc, "-std=c11", "-O2", "-g", "-Wdate-time",
                       "-fno-ident", "-DFLIP_HOST_SIM",
                       "-D_POSIX_C_SOURCE=199309L",
                       "-ffile-prefix-map=" + tree + "=.",
                       "-Iinclude", "-Iapp", "-Idsp",
                       "-c", rel, "-o", obj]
                proc = subprocess.run(cmd, cwd=tree, env=env,
                                      capture_output=True, text=True)
                if proc.returncode != 0:
                    problems.append(
                        f"{rel}: reproducible-build compile failed:\n"
                        f"{proc.stderr}")
                    continue
                with open(obj, "rb") as fh:
                    tree_hashes[rel] = hashlib.sha256(fh.read()).hexdigest()
            hashes.append(tree_hashes)
        if problems:
            return problems, 0
        for rel in sources:
            if hashes[0].get(rel) != hashes[1].get(rel):
                problems.append(
                    f"{rel}: object differs between two builds from "
                    f"different trees (non-reproducible: embedded path, "
                    f"timestamp or unordered output)")
    return problems, len(sources)



def main():
    size_problems, totals = check_size_budget()
    repro_problems, repro_count = check_reproducible_build()
    problems = (check_banned_calls() + check_stack_budget()
                + size_problems + repro_problems)
    if problems:
        print("check_base: BASE INVARIANT VIOLATIONS")
        for p in problems:
            print("  " + p)
        return 1
    print(f"check_base: invariants ok "
          f"(no heap/libm-in-audio-path, stack <= {STACK_BUDGET_BYTES} B, "
          f"portable text/data/BSS {totals[0]}/{totals[1]}/{totals[2]} B "
          f"within {TEXT_BUDGET_BYTES}/{DATA_BUDGET_BYTES}/"
          f"{BSS_BUDGET_BYTES} B, {repro_count} objects reproducible)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
