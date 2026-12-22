# SFC encryption — research notes (what blocks flashing)

Status: **not implemented, not understood well enough to fake.**
Packages from `tools/make_fwsc.py` are plaintext (`encrypted=false`)
and must not be flashed to a real unit.

Known from the reverse-engineering notes in this repo
(`reverse-engineering/notes/`): the JLFS head + app layout, chip key
0x980F, OTA staging at 0xB8000, and that stock/Onyx/Pendel installers
deal with an encrypted app area (SFC). Unknown: the exact cipher,
key derivation, nonce/IV placement, and whether the loader verifies
a signature beyond CRCs.

What would unblock it, in order:
1. Capture a stock `.fwsc` and a known-plaintext app, diff structure.
2. Confirm cipher/mode from loader behavior or BSP sources (study
   only; original implementation).
3. Implement encrypt+decrypt in the packager with round-trip tests
   against captured vectors.
4. Verify on a sacrificial unit with full backup + rehearsed recovery
   before any user-facing install path exists.

Until then the packager's job is container correctness only: layout,
manifest, CRC/SHA, NOR install simulation, parser fuzzing.
