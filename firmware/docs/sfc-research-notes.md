# SFC encryption — research notes (what blocks flashing)

Status (2026-12-22): **algorithm documented and implemented in the
packager (`--encrypt`), but NOT verified against a captured vector and
NOT a vendor-format package. Flashing remains blocked.**

## What is documented

From `reverse-engineering/notes/03-onyx-platform.md` and
`reverse-engineering/firmware-analysis/REVERSE_ENGINEERING_ANALYSIS.md`:
SFC is a self-inverse XOR stream over the app area in 32-byte blocks.
A block at flash address `A` starts with key
`k0 = 0x980F ^ (((A - 0x4000) >> 2) & 0xFFFF)`; each byte is XORed with
`k & 0xFF`, then `k = ((k << 1) ^ (0x1021 if k & 0x8000 else 0)) & 0xFFFF`
(same 0x1021 LFSR family as the JLFS/UFW ENC headers). No nonce/IV; the
address seeds each block. Chip key `0x980F` is both the XOR seed base
and the chip identity (from `isd_config.ini`); how the `isd_config`
blob derives `0x980F` is not specified in the notes. The RE analysis
reports decoding a real Onyx package with all app-area CRCs matching —
strong evidence for decoding, but no plaintext/ciphertext vector is
committed in this repo, so it is not reproducible from the repo alone.

`tools/make_fwsc.py` implements this as original code (`sfc_crypt`,
opt-in `--encrypt`, manifest `encrypted=true`, parser decrypts and
validates CRC/SHA/padding, canonical manifest strings and reserved
field). Tests pin the documented formula with full 32-byte keystream
vectors (first/second block, last block below the stock plain
window `0xB5000`, 16-bit seed wrap at `0x44000`, a known
plaintext/ciphertext pair at `0x5000`, partial final block),
cross-pinned with the emulator's independent implementation
(`emulator/crates/fm1-soc/src/fwsc.rs`). These vectors are computed
from the documented formula alone — still **not** a captured vendor
vector. `sfc_crypt` refuses undefined bases (mid-block, before the
app base, past the 1 MiB flash) instead of guessing a keystream
offset.

`tools/make_fwsc.py --dry-run PACKAGE` validates a package, runs
the NOR install simulation in memory, and prints the sector plan
plus every flash blocker (non-vendor container, package head is not
a boot head, SFC unproven or plaintext app, preset-bank overlap,
staging-sector reuse). It writes nothing; exit 0 means the plan was
computed, never permission to flash.

## What still blocks flashing

1. **Container is not the vendor format.** A real `.fwsc` is a product
   marker wrapper over a JieLi UFW container (`flash.bin` + `ota.bin`
   loader, SPL `uboot.boot`, `isd_config.ini`, `app_area_head`,
   `cfg_tool.bin`). Our package is head+app with a FLIPSIDE manifest;
   no real loader is known to accept it.
2. **No captured vector** proving SFC encode matches a stock/Onyx
   package byte-for-byte.
3. Unknowns: chip-key derivation from `isd_config`, signature checks
   beyond CRCs, product-marker acceptance, and divergent app-area
   limits (0xA5000 FLIPSIDE/Pendel, 0xB5000 stock, 0x86000 Onyx pkg).
4. Safety: full 1 MiB backup twice byte-compared, protected regions
   (BTIF/OTP/USR/key_mac) untouched, rehearsed recovery
   (jl-uboot-tool / RP2040 transporter) — see `flash-safety.md`.

Until all of that closes, the packager's job is container correctness
plus a documented-algorithm SFC codec. Do not flash its output.

## Stock container directory (traced 2026-12-23, emulator)

`FM1_FWSC_DIR=1 fm1-emu --fwsc <stock package>` unpacks the
official package (study only; nothing extracted is committed):
app area at `0x4000`, 724,992 B visible through XIP, directory
`app.bin` offset `0x120` size `0xb0874`, `cfg_tool.bin` at
`0xb0994` size `0x17f`, `VM` at `0xb5000` size `0x8000`, `PRCT`
size `0xb5000`, `BTIF` at `0xbd000` size `0x1000`. So the stock
app area ends at `0xb5000` (not FLIPSIDE's `0xa5000` bank end),
and VM/BTIF sit past it -- a FLIPSIDE package must not claim
that space. This proves container *reading*; vendor-loader
acceptance of a FLIPSIDE-built package remains unproven.

## Loader acceptance matrix (2026-12-23, emulator loader)

What the emulator's own `.fwsc` loader (`fm1-soc/src/fwsc.rs`,
`fm1-emu --fwsc`) does with each package class -- this is
emulator-loader evidence only; vendor-loader acceptance of
anything FLIPSIDE-built stays UNVERIFIED and flashing stays
blocked:

| Package | Result |
|---|---|
| Stock official package | accepted, directory as traced above, boots |
| FLIPSIDE `make_fwsc.py` package (plain or `--encrypt`) | refused, now by name: "FLIPSIDE package (non-vendor container)..." (manifest magic/version/CRC recognised; previously indistinguishable from corruption) |
| Stock truncated (half, 1000 B) | refused: "truncated package" |
| Stock empty | refused: "too short..." |
| Stock header byte flipped | refused: "not an FM-1 update package" (header CRC) |
| Stock identity marker flipped | accepted (identity string changes; markers are not CRC-covered) |
| Stock app-area byte flipped / last byte flipped | accepted and boots -- the unpack path has no app CRC to check; integrity past the header is NOT verified by this loader |

Pinned in `flipside_package_is_refused_by_name_not_as_corruption`
plus the existing malformed-package fuzz tests. The app-byte row
is the honest warning: "the emulator loads it" proves container
shape, never integrity or vendor acceptance.
