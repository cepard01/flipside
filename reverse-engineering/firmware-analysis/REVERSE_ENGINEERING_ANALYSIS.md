# M-VAVE / Donner Pocket AMP Firmware Reverse Engineering Analysis

**Target:** Pocket AMP.fwsc (M-VAVE / Donner Pocket AMP, JieLi AC791N / WL82, pi32v2)
**Date:** 2026-12-22
**Status:** Complete package structure analysis, flash layout documented, app.bin extracted

---

## Package Overview

### File Information
- **File:** `Pocket AMP.fwsc`
- **Size:** 767,028 bytes (749 KB)
- **Format:** JieLi UFW container wrapped in M-VAVE `.fwsc` format
- **Product Identity:** `Pocket AMP_105` (Onyx firmware)
- **Chip:** AC791N (JieLi WL82, pi32v2 32-bit CPU)
- **Chip Key:** `0x980F`

### Container Structure
```
.fwsc (767,028 bytes)
└── .ufw (767,008 bytes, after removing 20-byte product marker)
    ├── Header (64 bytes, XOR-encoded with 0xFFFF)
    ├── File Table (8 entries × 80 bytes, XOR-encoded)
    ├── Entry 0: flash.bin (741,376 bytes, plain)
    ├── Entry 1: info.log (0 bytes)
    ├── Entry 2: isd_config_packa (4,305 bytes, encrypted)
    ├── Entry 3: ota.bin (19,969 bytes, plain)
    ├── Entry 4: script.ver (27 bytes, encrypted)
    ├── Entry 5: farg.cfg (5 bytes, encrypted)
    ├── Entry 6: blimit.bin (144 bytes, encrypted)
    └── Entry 7: tail.bin (64 bytes, plain)
```

---

## UFW Container Analysis

### Header (Decoded)
| Field | Value |
|-------|-------|
| Header CRC | 0xAC5C |
| Table CRC | 0x4C3E |
| File Length | 767,008 bytes |
| Entry Count | 8 |
| Chip ID | AC791N |
| Reserved | 04 00 00 02 00 00 |

### File Table Entries
| # | Type | CRC | Offset | Size | Encrypted | Name |
|---|------|-----|--------|------|-----------|------|
| 0 | 0 | 0xD3B5 | 0x400 | 0xB5000 | No | flash.bin |
| 1 | 2 | 0x0000 | 0xB5400 | 0x0 | No | info.log |
| 2 | 52 | 0x5098 | 0xB5400 | 0x10D1 | Yes (0x10E0) | isd_config_packa |
| 3 | 100 | 0xA1C9 | 0xB64E0 | 0x4E01 | No | ota.bin |
| 4 | 251 | 0xAAB7 | 0xBB300 | 0x1B | Yes (0x20) | script.ver |
| 5 | 251 | 0x5EE0 | 0xBB320 | 0x5 | Yes (0x20) | farg.cfg |
| 6 | 161 | 0xA729 | 0xBB340 | 0x90 | Yes (0xA0) | blimit.bin |
| 7 | 255 | 0x8936 | 0xBB3E0 | 0x40 | No | tail.bin |

**Encryption Notes:**
- Type 0, 2, 100, 255 = plaintext entries
- Types 52, 251, 161 = encrypted with JieLi ENC stream cipher
- Encryption key varies per entry (stored in entry header at offset 24)

---

## Flash.bin Analysis (Entry 0)

### Flash Header (0x0000-0x001F, XOR 0xFFFF encoded)
```
CRC16: 0xDCA1
Data:  20022f104cc900f00f001010a4ff4e5d0b41e0cd781dc856417fb367cf9f
```

**Decoded Flash Header Fields (JieLi SDK defaults):**
- Burner size: 544
- VID: "0.01"
- Flash size: 0xFF000 (1 MiB - 64 KB)
- FS version: 0x10
- PID: "AC791N_STORY"

### JLFS File Table Entries (0x0020 onwards, XOR 0xFFFF encoded)

| # | Name | Offset | Length | Flags | Reserved | Index | Data CRC |
|---|------|--------|--------|-------|----------|-------|----------|
| 0 | uboot.boot | 0xA0 | 0x3898 | 0x00 | 0x00 | 0 | 0xDCC8 |
| 1 | isd_config.ini | 0x3938 | 0x2F3 | 0x02 | 0x80 | 0 | 0xEDE3 |
| 2 | app_dir_head | 0x4000 | 0xFFFFFFFF | 0x81 | 0xFF | 0 | 0xFFFF |
| 3 | key_mac | 0xFF000 | 0x1000 | 0x12 | 0x01 | 65535 | 0xFFFF |

**Flash Layout Summary:**
- `[0x000000, 0x0000A0)` - Flash header (32 bytes) + padding
- `[0x0000A0, 0x003938)` - SPL (uboot.boot) - 14.5 KB
- `[0x003938, 0x003C2B)` - isd_config.ini - 755 bytes (contains chip key derivation)
- `[0x004000, 0x0B5000)` - App area (SFC-encrypted with chip key 0x980F)
- `[0x0B5000, 0x0BD000)` - VM + OTA staging
- `[0x0BD000, 0x0BE000)` - BTIF
- `[0x0BE000, 0x0BF000)` - OTP
- `[0x0BF000, 0x0FF000)` - USR
- `[0x0FF000, 0x100000)` - key_mac

---

## App Area Deep Analysis (0x4000-0xB4FFF)

### Structure (SFC-encrypted with chip key 0x980F)
The app area uses JieLi SFC block encoding:
- **Block size:** 32 bytes
- **Key per block:** `CHIP_KEY ^ (((address - 0x4000) >> 2) & 0xFFFF)`
- **Algorithm:** ENC stream cipher (CRC16-CCITT polynomial 0x1021)

### Decoded App Area Layout
```
+0x000  app_area_head entry  (covers entire used area)
+0x020  app.bin entry        (offset 0x120, size 0xB0874 = 723,060 bytes)
+0x040  cfg_tool.bin entry   (offset 0xB0994, size 0x17F = 383 bytes)
+0x060  VM entry             (absolute flash 0xB5000, size 0x8000)
+0x080  PRCT entry           (absolute flash 0x00000, size 0xB5000)
+0x0A0  BTIF entry           (absolute flash 0xBD000, size 0x1000)
+0x0C0  Padding to 0x120
+0x120  app.bin raw data     (723,060 bytes)
+0xB0994  cfg_tool.bin       (383 bytes)
+0xB0B13  EXT_RESERVED table (0x80 bytes)
```

### App Area Statistics
- **Total app area size:** 0xB1000 bytes (724,992 bytes)
- **Used area:** 0xB0B93 bytes
- **App.bin size:** 723,060 bytes (0xB0874)
- **cfg_tool.bin size:** 383 bytes
- **EXT_RESERVED table:** 128 bytes
- **Max custom app size:** 724,185 bytes
- **Entropy (encrypted):** 7.95 bits/byte (confirms encryption)

### CRC Verification
✅ All CRCs consistent:
- app_area_head head CRC: OK
- app_area_head data CRC: OK
- app.bin data CRC: OK
- cfg_tool.bin data CRC: OK
- EXT_RESERVED head/data CRCs: OK

---

## Extracted Components

### 1. app.bin (723,060 bytes)
- **Architecture:** pi32v2 (32-bit JieLi CPU)
- **Entry point:** Likely at offset 0x2000120 (XIP address)
- **Format:** Raw binary, position-independent code
- **Notable:** Contains Onyx firmware (product identity "Pocket AMP_105")
- **Strings found:** Onyx-related identifiers, JieLi SDK symbols

### 2. ota.bin (19,969 bytes)
- **Purpose:** Update loader (USB HID based)
- **Filename in container:** `usb_hid_ota.bin`
- **Entry type:** 100 (loader)
- **Plaintext:** Yes (not encrypted)

### 3. isd_config_packa (4,305 bytes)
- **Purpose:** Chip key derivation blob
- **Encrypted:** Yes (type 52)
- **Contains:** 32-byte isd_config blob that decodes to chip key 0x980F

### 4. Small Config Entries
| File | Size | Encrypted | Notes |
|------|------|-----------|-------|
| script.ver | 27 bytes | Yes | Version script |
| farg.cfg | 5 bytes | Yes | Flash arguments |
| blimit.bin | 144 bytes | Yes | Boot limits |
| tail.bin | 64 bytes | No | Trailer (ends with "JLUFW") |

---

## Encryption Schemes Documented

### 1. XOR/ENC Stream Cipher (Header, JLFS, UFW Table)
```python
key = 0xFFFF  # or entry-specific key
for each byte:
    byte ^= key & 0xFF
    key = ((key << 1) ^ (0x1021 if key & 0x8000 else 0)) & 0xFFFF
```
- Used for: Flash header, JLFS entries, UFW header, UFW file table
- Self-inverse (same function encrypts and decrypts)

### 2. SFC Block Cipher (App Area)
```python
for each 32-byte block at flash address A:
    block_key = CHIP_KEY ^ (((A - 0x4000) >> 2) & 0xFFFF)
    keystream = ENC_stream(block_key)
    block ^= keystream
```
- **CHIP_KEY:** 0x980F (derived from isd_config.ini)
- Used for: App area (0x4000-0xB4FFF)
- Self-inverse

### 3. .fwsc Product Marker Encoding
```python
# 20-byte marker interleaved every 47 bytes (48 bytes with marker)
for i in range(20):
    marker[i] = (product_name[i] + i + 1) & 0xFF
# Padding: 0x7D ('}')
```
- Product: "Pocket AMP_105"
- Only first 940 bytes of .fwsc affected

---

## CRC Algorithms

### CRC16-CCITT (XMODEM) - init 0
- **Polynomial:** 0x1021
- **Init:** 0x0000
- **Used for:** JLFS entries, UFW entries, app_area_head, file table entries

### CRC32 (zlib) - Manifest only
- **Used for:** FLIPSIDE manifest (not present in this vendor package)

---

## Key Findings for Custom Firmware Development

### Flash Constraints
1. **App slot:** 0x4000-0xA5000 (660 KB) for Pendel, 0x4000-0xB5000 (724 KB) for Onyx
2. **Head area (0x0-0x4000):** Never written by loader - must be preserved
3. **OTA staging:** 0xB8000 (sector 184)
4. **Recovery:** Requires valid SPL (uboot.boot) and isd_config.ini in head

### Package Requirements
1. **Must use vendor container format** (UFW + .fwsc wrapper)
2. **Chip key 0x980F** must match (derived from isd_config.ini)
3. **Product marker** "Pocket AMP_105" for Onyx compatibility
4. **SFC encryption** of app area with correct per-block keys
5. **All CRCs** must be correct at every level

### Safe Flashing Protocol
1. **Backup full 1 MiB flash first** (jl-uboot-tool or RP2040 Transporter)
2. **Stage to OTA area** (0xB8000) sector by sector
3. **Verify readback** before committing
4. **Write head last** (manifest/FLIPSIDE header commits the update)
5. **Self-rescue:** App must reach main loop in 5s, else falls back to UBOOT

---

## Files Generated

```
firmware_analysis/
├── flash.bin          (741,376 bytes) - Full flash image from package
├── app.bin            (723,060 bytes) - Extracted application binary
├── ota.bin            (19,969 bytes)  - USB HID OTA loader
├── isd_config_packa   (4,305 bytes)   - Chip key derivation blob
├── script.ver         (27 bytes)      - Version script
├── farg.cfg           (5 bytes)       - Flash arguments
├── blimit.bin         (144 bytes)     - Boot limits
└── tail.bin           (64 bytes)      - Trailer
```

---

## Next Steps for flipside Project

1. **Set up JieLi pi32v2 toolchain** at `/opt/jieli/common`
2. **Complete hal_jieli.c** with:
   - SARADC (volume pot PA10, battery PC10)
   - Hardware SPI1 DMA for LCD framebuffer
   - USB MIDI/CDC/UAC device stack
   - Clock/PLL verification (360 MHz)
3. **Cross-compile flipside firmware** for pi32v2
4. **Package as .fwsc** using verified container format
5. **Validate on hardware** (LCD init sequence marked UNVERIFIED)
6. **Implement recovery/OTA** using documented protocols

---

## References

- Pendel firmware: `reverse-engineering/_repos/Pendel/` (MPL-2.0 bsp, GPL-3.0 app)
- Onyx firmware: `reverse-engineering/_repos/pocketonyx/` (GPL-3.0)
- flipside firmware base: `firmware/` (GPL-3.0-only)
- Legal: flipside app/DSP must be original; pendel-bsp (MPL-2.0) reusable with attribution