# Flash safety — read this before touching real hardware

FLIPSIDE targets the M-VAVE / Donner Pocket AMP (JieLi AC791N / WL82) with a
1 MiB SPI NOR flash. A bad write can leave the unit unbootable. These rules
are not optional, and they apply to every future flash, not just the first
one.

Background and where the numbers below come from:
`reverse-engineering/nota_final_firmware_proprio.md` (§3.2, §3.5, §6).

---

## ⚠️ Current status: do NOT flash the packager output yet

The current `.fwsc` packager (`firmware/tools/make_fwsc.py`) produces a
package that is **NOT yet verified installable on real hardware**. In
particular, the **SFC codec is implemented opt-in (`--encrypt`,
documented formula) but unproven**: no captured vector proves it
byte-for-byte and the container is not vendor UFW
(`sfc-research-notes.md`). The app area on a real unit is
SFC-encrypted with chip key `0x980F` (see layout below), and until
the packager's output has been proven to match what the boot ROM /
loader expects, its `.fwsc` files are for inspection and
emulator/host testing only.

**Do not flash `make_fwsc.py` output to a real Pocket AMP yet.** This
warning stays until the SFC codec is proven against a captured
vector and the resulting package is verified installable — and
even then, only with the full backup and checklist below.

---

## Rule 1 — Full 1 MiB backup, twice, byte-compared, before any flash

**Never flash real hardware without a full 1 MiB backup of that exact unit,
taken twice and byte-compared, with the hashes recorded.**

- Dump the entire 1 MiB flash (all `0x100000` bytes, not just the app area)
  via the mask-ROM download mode (see Recovery below) **before** the first
  write of any kind.
- Take the dump **twice**, as two independent reads, and **byte-compare**
  them (e.g. `cmp backup1.bin backup2.bin`). If they differ, the read path
  is unreliable — stop, fix that first, and do not write anything.
- Record the SHA-256 hash of the verified backup (and keep the hash with
  the backup files, e.g. in a `SHA256SUMS` next to them), along with which
  unit it came from and when it was taken.
- Keep the backup somewhere that survives the experiment: not only on the
  machine doing the flashing, and never overwritten by a later dump.
- A backup from a different unit is not a substitute: protected regions
  such as `key_mac` and OTP are per-unit (see layout below).
- Re-take and re-verify the backup before any later flash if the unit's
  flash contents have changed since the last verified backup and you might
  want to return to that state.

No backup, no flash. "It's just one sector" is not an exception.

---

## Flash layout (1 MiB, Pocket AMP)

```
[0x000000,0x004000)  head: JLFS head + SPL (0xA0) + isd_config.ini
[0x004000,0x0A5000)  app (SFC-encrypted, chip key 0x980F)
[0x0A5000,0x0BD000)  VM + OTA staging [0xB8000,0x0BD000)
0x0BCF00             update record (OTA_RES)
0x0BD000             BTIF          (protected)
0x0BE000             OTP           (protected)
[0x0BF000,0x0FF000)  USR (40000 B) (protected)
0x0FF000             key_mac       (protected)
```

- **Head `[0,0x4000)`** — JLFS head, SPL and `isd_config.ini`. The chip key
  `0x980F` is derived from `isd_config.ini`; a package built for another
  chip key is rejected before any erase. Do not rewrite the head casually:
  corrupting it can break the boot path itself.
- **App at `0x4000`** — `[0x4000,0xA5000)`, SFC-encrypted with chip key
  `0x980F`, executed in place (XIP) from `0x02000120`. Maximum app area
  seen in the reference firmwares: Pendel `0xA0000`, Onyx `0x81CD9`
  (~531 KiB); both end before `0xA5000`.
- **Preset bank `[0x65000,0xA5000)`** — FLIPSIDE carves the tail of
  the app area for its 128-slot preset journal (the 96 KiB VM region
  cannot hold it). UNVERIFIED on hardware: the firmware load image
  must end before `0x65000` (linker/Makefile gates enforce this),
  and any loader/packager that rewrites the whole app area would
  erase presets — preservation of this region must be implemented
  and verified before a real flash. A blank region is formatted by
  the app; a non-blank region with invalid bank headers is left
  untouched (factory presets, saves disabled).
- **OTA staging at `0xB8000`** — `[0xB8000,0x0BD000)`, inside the VM region
  `[0xA5000,0x0BD000)`, with the update record (OTA_RES) at `0x0BCF00`.
  The OTA loader stages the new image here before applying it.
- **Protected regions — never write these:** `BTIF` at `0x0BD000`, `OTP`
  at `0x0BE000`, `USR` at `[0x0BF000,0x0FF000)`, and `key_mac` at
  `0x0FF000`. The reference loader only ever writes `[0x4000,0xA5000)`
  (app) or `[0xA5000,0xBD000)` (VM records) — never head/BTIF/OTP/USR.
  FLIPSIDE tooling must enforce the same boundary, and any write plan that
  touches a protected region is a stop-and-rethink, not a prompt to
  override.
- Returning to the stock firmware is done with the official package,
  recognized only by its SHA-256; the stock firmware is proprietary and is
  never redistributed (see the legal stack in the RE dossier, §2).

---

## Recovery (anti-brick)

Know the recovery path **before** you need it, and have the tools on hand
before the first write:

- **Mask-ROM download mode:** `jl-uboot-tool` (kagaimiq) talks to the
  chip's mask-ROM UBOOT download mode, USB `4C4A:8057`. This is the path
  for taking the 1 MiB backup and for restoring it. From a running
  reference firmware it can also be triggered via SysEx soft key
  (`pa_dev.py uboot`); the stock firmware enumerates as `3654:7756`.
- **RP2040 transporter dongle:** if the bootcode is corrupted and the unit
  will not enter download mode on its own, an XIAO RP2040 dongle
  (Transporter) forces download mode via D+/D−. Have one built and tested
  before flashing anything risky — after a brick is the wrong time to
  discover you need it.
- **Safe-flashing model:** `jl_safe_flash.py`
  (IDENTITY/PROTECTED/ledger/journal/dry-run) is the reference model for
  how FLIPSIDE flashing tooling should behave: verify identity, refuse
  protected regions, keep a journal, and support a dry-run that writes
  nothing.
- Boot-guard/self-rescue behaviour in the reference firmwares (2 failed
  boots or a 5 s stall → UBOOT) is a safety net, not a substitute for a
  verified backup.

---

## Test flash writes in the emulator, not on the unit

The **emulator's NOR flash model is the only place to test flash writes**
until real-hardware flashing is explicitly cleared:

- The emulator (`firmware/emu/`) models the 1 MiB SPI NOR faithfully where
  it matters: programming can only flip bits **1 → 0** (a write is a
  bitwise AND with the existing contents), and bits return to 1 only by
  **erasing a whole sector** (4 KiB sectors, `FLIP_FLASH_SECTOR`; 256 B
  pages, `FLIP_FLASH_PAGE` — see `firmware/include/flip_hal.h`).
- Code that "works" by overwriting bytes in place, assuming erased state,
  or writing outside the app/VM regions will fail in the emulator the same
  way it would misbehave on hardware — find that out there, where a brick
  costs a process restart.
- Exercise the full write path in the emulator first: erase, program,
  read back, verify, including power-loss/interruption cases (e.g. OTA
  staging at `0xB8000` and the OTA_RES record at `0x0BCF00`) and rejection
  of writes to the head and protected regions.
- Passing in the emulator is necessary, not sufficient: it does not prove
  SFC encryption, the `.fwsc` package format, or installability on real
  hardware (see the warning at the top).

---

## Dry-run planner (exists today, writes nothing)

`tools/flash_plan.py --backup1 A --backup2 B --image app.bin`
machine-checks the plan before any future write: three different
input files, both backups exactly 1 MiB, byte-identical (SHA-256
printed) and not uniformly blank, image a raw app binary at the app
base `0x4000` (a `.fwsc` package or a relocated/partial write is
refused) ending before the preset bank (bank preservation is not
implemented, so overlap is refused), no head/protected region
touched, sector erase list printed. It has no write mode and no
device access; a passing dry run is not permission to flash.
Tests: `tools/test_flash_plan.py` (in `make test`).

For packages, `tools/make_fwsc.py --dry-run out.fwsc` validates the
package, simulates the install in model NOR flash, and prints the
sector plan with the blockers that keep it unflashable today
(non-vendor container; the package head is a FLIPSIDE manifest
head, not a boot head with SPL/isd_config, so installing it would
overwrite the boot head; SFC unproven or plaintext app;
preset-bank overlap; staging-sector reuse). Writes nothing.

## OTA staging simulation (exists today, model flash only)

`tools/make_fwsc.py --simulate-ota out.fwsc --loader loader.bin`
runs the traced two-stage update flow end to end on the NOR
model (`simulate_ota`, block H): stage the loader image into
`[0xB8000,0xBD000)` (erase five sectors, program body, verify,
JLFS head `LOADER.BIN` written last), program the 112-byte
UPDATA_PARM record at `0xBCF00` (CRC16 over `[2,80)`, `0x5A0D`/
`0x5A01`, `"AT"`, identity, OTA address), decide the next boot
from the record + loader CRCs (`app` / `loader` / `recovery`),
then run the loader stage: app sectors only, already-equal
sectors skipped, record invalidated, staging erased. Boot
head, preset bank and `[0xBD000,0x100000)` (BTIF/OTP/USR/
key_mac) are verified byte-identical afterwards; a padded app
reaching the preset bank is refused. The power-cut matrix in
`tools/test_make_fwsc.py` cuts after every mutating operation
and proves each cut boots the old app intact, resumes in the
loader, or boots the completed new app -- never a torn app,
never recovery.

Limits, stated plainly: the loader bytes are caller-supplied
model input (synthetic in tests), the package is still the
non-vendor FLIPSIDE container, and the chip emulator
(`emulator/`) has no SPL/OTA-record model, so this proves the
staging/record/resume logic against the NOR model only. It
does not prove a real loader, the vendor SPL, or SFC accepts
anything, and it writes no hardware. Flashing stays blocked
by the checklist below.

## Checklist before any future real flash

Every box, every time. If any item cannot be checked, do not flash.

- [ ] The image/package to be written is verified installable on real
      hardware — including SFC encryption with chip key `0x980F`. (Not
      true for current `make_fwsc.py` output; see top of this file.)
- [ ] Full 1 MiB backup of **this** unit taken **twice**, byte-compared
      identical, SHA-256 hashes recorded, stored in two places.
- [ ] Backup restore path rehearsed or at least dry-run verified:
      `jl-uboot-tool` reaches mask-ROM download mode (`4C4A:8057`) on
      this unit.
- [ ] RP2040 transporter dongle on hand (forced download via D+/D− if the
      bootcode is corrupted).
- [ ] Write plan reviewed against the layout: only `[0x4000,0xA5000)`
      (app) and/or `[0xA5000,0xBD000)` (VM/OTA staging) are written; head
      `[0,0x4000)`, BTIF `0x0BD000`, OTP `0x0BE000`, USR
      `[0x0BF000,0x0FF000)` and `key_mac` `0x0FF000` are untouched.
- [ ] The exact bytes to be written were produced by a known build and
      their hash recorded; the same code path was exercised in the
      emulator NOR model first.
- [ ] Dry-run mode (where available) run and its output read, not just
      its exit code.
- [ ] Stable power for the unit and the host for the whole write; no
      flashing on a dying battery or a flaky USB cable/hub.
- [ ] A way back is ready: verified backup and/or the official stock
      package (recognized by SHA-256) available offline.
- [ ] Time set aside to recover if it goes wrong — never flash right
      before you need the unit working.
