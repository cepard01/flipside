# Bluetooth: how it will work, and the calibration risk

Pedro's question (2026-12-24): in Pocket Onyx you must compile
Bluetooth yourself, and there is a risk Bluetooth stops working
forever if calibration is not saved. He is right on both counts.
This is the FLIPSIDE plan, with facts separated from unknowns.

## What Onyx does (public facts, studied not copied)

- Onyx is GPL-3.0-only. Its official release containers ship with
  the radio completely disabled and unpowered (`PA_BLE=0`,
  USB-only) for regulatory compliance and hardware safety.
  BLE-MIDI requires building from source yourself
  (`Build-Onyx-BLE.bat`, or `build.ps1 -Ble`), which compiles in
  their BLE stack and activates the on-chip 2.4 GHz radio. The
  built firmware is for your own unit; do not redistribute it.
- Their only vendor-derived data is an Apache-2.0 RF start-up
  table (per their README/LICENSING). FLIPSIDE has not taken that
  table or any Onyx code: our BLE stack is original, from the
  Bluetooth Core specification (docs/ble-radio-hal.md). If we
  ever need an RF start-up sequence, it must come from a
  legitimately licensed source with attribution, or from our own
  traced facts -- never copied silently.
- Onyx v1.18 added live BLE radio calibration trim mirroring to
  maintain RF performance across power cycles in `-Ble` builds.
  That confirms trims exist and matter; it does not tell us their
  format, and we do not guess it.

## Where calibration/identity lives (Pocket AMP layout)

From the stock container directory traced in the emulator and
public Pocket AMP maps (flash-safety.md):

| Range | Role | Rule |
|---|---|---|
| `[0xBD000,0xBE000)` | BTIF: Bluetooth identity/calibration/pairing | never write |
| `[0xBE000,0xBF000)` | OTP / USER factory region | never write |
| `[0xBF000,0xFF000)` | USR factory bundle | never write |
| `[0xFF000,0x100000)` | key_mac | never write |

These are per-unit. A backup from another unit does not restore
them, a preset export does not contain them, and the official
update package does not recreate them. If BTIF is erased without
a verified full-chip backup of that exact unit, Bluetooth may
never work correctly again -- that part of Pedro's warning is
exactly right. (Sibling boards differ: SMK-37 has USRTRIM key/pad
calibration at 0xC1000 and BTIF at 0xC0000; FM-1 BTIF at
0xE9000. Never transfer offsets between boards.)

## FLIPSIDE safeguards (implemented)

1. **Runtime fence.** Running firmware may program/erase only
   the preset journal `[0x65000,0xA5000)`
   (`FLIP_FLASH_WRITABLE_*` in flip_hal.h). Both HALs -- emulator
   and JieLi chip -- refuse any write/erase touching head, app,
   VM, BTIF, OTP, USR or key_mac, whole-range, before touching
   flash. Pinned in tests/flip_hal_test.c (protected regions
   refuse and stay byte-identical). There is no runtime path
   that can erase calibration, even by bug in app code.
2. **Installer/OTA model preservation.** make_fwsc.py OTA
   simulation verifies head, bank and `[0xBD000,0x100000)`
   byte-identical after install and after every power cut.
3. **Backup gate.** tools/flash_plan.py requires two independent
   1 MiB dumps byte-identical, prints SHA-256 of the whole dump
   and of each protected region (BTIF/OTP/USR/key_mac) to record
   with the backup, and refuses to plan if BTIF is blank
   (calibration already missing). It has no write mode.
4. **Flash stays blocked** until: full backup twice + hashes,
   recovery rehearsed (mask-ROM UBOOT / RP2040 transporter),
   SFC/container proven, Pedro's explicit go
   (docs/flash-safety.md checklist).

## How Bluetooth will work in FLIPSIDE

- **Builds:** like Onyx, a public release should ship radio-off
  (USB-only) until RF is proven and regulatory/distribution
  questions are answered; BLE is a user build flag. Today the
  chip HAL refuses every transmission
  (`FLIP_BLE_RADIO_ERR_UNVERIFIED`) -- nothing transmits.
- **Stack (done, emulator-proven):** original LL/L2CAP/SMP/GATT,
  AES-CCM, LESC Just Works pinned to spec vectors, bonding
  journal, BLE-MIDI (Chocolate Plus, keyboard -> KEYS), editor
  over BLE, A2DP/SBC-shaped audio path not spec-exact.
- **Missing for real RF:** AC791N baseband/RF start-up sequence
  from a legitimate source, trim handling that reads (never
  writes) BTIF, entropy source, identity address provisioning
  from key_mac/BTIF read-only, on-air interop with phone and
  Chocolate, coexistence with audio DSP, current draw.
- **First hardware BT test order:** backup -> verify BTIF hash
  -> radio-off build boots -> BLE build advertises -> pair
  Chocolate -> re-dump and prove BTIF hash unchanged -> only
  then audio. Any step changing BTIF hash stops everything.

## Honest unknowns

Exact BTIF record format, whether trims also live in OTP/USR,
whether stock firmware rewrites BTIF on pairing (pairing data
may legitimately change bytes -- identity/calibration must not),
and RF start-up register sequence. All UNVERIFIED until a real
dump + trace on Pedro's unit, read-only first.
