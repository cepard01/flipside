# Telemetry / USB debug protocol (block J)

Read-only observability for bring-up and field diagnosis, over
the existing editor transport: `flip_proto` frames 7-bit packed
inside USB-MIDI SysEx (`F0 'F' 'S' ... F7`, see `flip_usb.h`).
The same frames work over any transport that carries the editor
protocol. Host tool: `tools/flip_telemetry.py`.

> **Not hardware-proven.** Like the rest of FLIPSIDE this is
> proven in host tests (including a full USB-MIDI SysEx round
> trip through the real transport) and, for the chip paths, by
> cross-compile. Nothing has run on a real Pocket AMP; register
> read side effects in particular are UNVERIFIED on hardware.

## Safety model

- **No write command exists.** No memory write, no register
  write, no flash access, no reset/reboot, no parameter change.
  The command range `0x60..0x67` is reads only, and
  `app/flip_telemetry.c` contains no store to a device address.
- **Memory reads are allowlisted** to regions (below). A read
  must lie entirely inside one region; crossing a region end is
  refused, never clipped. The reserved boot area
  (`0x01C7FD50..`, boot info / mailbox / vector table) is not in
  any region.
- **Register reads are curated**: exact-address match against a
  table of registers whose read has no known side effect, read
  at their exact width (a 16-bit register is never read as 32
  bits). Excluded on purpose: `SPI1_BUF`/`SPI0_BUF` (FIFO pop),
  `FM1_ILAT_CLR` (clear-on-write latch), `SARADC_RES`
  (conversion result), the P33 mailbox (`0x13E00..`), the DBG
  block (`0x1EEE240..`), and USB endpoint ADR/CNT registers
  (DMA state, read-latching UNVERIFIED).
- **Bounded work**: every handler is O(payload); chunks are
  capped at 128 B so a reply fits the 144 B USB editor reply
  cap. Malformed requests return an error payload and move the
  `tlm_rejected` counter; nothing blocks or allocates.
- **Privacy**: a RAM dump can contain sensitive state (BLE bond
  keys, preset data). It is only reachable over a local USB
  cable, but treat dump files as private and never share raw
  dumps publicly. The host tool prints this warning on `dump`.

## What is exposed

- **Log ring**: 64 structured entries `{seq, ms, level, code,
  arg}` — no strings in firmware. `seq` is monotonic from 1;
  when the ring wraps, overwritten entries are counted
  (`log_dropped`) and the gap is visible in `seq`. Events wired
  today: `BOOT` (arg = bank open), `BANK_UNAVAILABLE`,
  `PRESET_LOAD` (arg = slot), `FAULT_IMPORTED` (arg = crash
  count), `EDITOR_ERROR` (arg = rejected cmd). `USB_STATE` /
  `POWER_STATE` codes are reserved, not yet emitted.
  `flip_tlm_log()` is main-loop only (single writer).
- **Counters**: 16 fixed ids (boots, audio blocks/frames,
  preset loads, editor cmds/errors, telemetry requests/rejected,
  log dropped, faults, uptime) plus values merged live from the
  USB-MIDI and UAC stats (rx/tx packets, bad SysEx, capture
  underrun / playback overrun frames). Counter adds are
  single-word, ISR-safe; the audio path only increments.
- **Regions (chip defaults)**: SRAM `0x01C00000+0x8000`
  (RAMTEXT+gap+STATUS), RAM `0x01C08000+72 KiB`, POOL
  `0x01C1A000+0x59F00`, TRACE+stacks `0x01C73F00..0x01C7C000`,
  NOINIT `0x01C7C000+0x3D50`, XIP `0x02000120+0xA0000`
  (docs/memory-map.md). On host, no regions exist until a test
  registers a backing buffer — the host emulator honestly
  reports none.
- **Registers**: ~28 curated entries (SYS/CLK, TIMER4, USB CON,
  WLA, SPI1_CON, ALNK, SARADC_CON, SFC_CON, GPIO PA/PB/PC/PH
  OUT/IN, IOMAP, CACHE_CON), enumerated with names by
  `REG_LIST` so the host tool needs no table of its own. On
  host they read `UNAVAILABLE` unless a test registers backing.
- **Fault record**: the crt0 fatal frame (`r0..r15`, `reti`
  path via `rets`, `psr`, `icfg`, `usp`, `ssp`, `sp`, vector,
  count) is stored in `.noinit` by `flip_fault_c` and imported
  at boot (`flip_hal_last_crash` → telemetry), so after the
  watchdog reset the host can read exactly where it died.
  The host emulator has no fatal vectors and reports no fault.

## Wire format

All integers little-endian. Requests are `flip_proto` payloads;
replies are `FLIP_CMD_RESPONSE` payloads, or `FLIP_CMD_ERROR`
with payload `[cmd, error_code]` (1 BAD_LEN, 2 BAD_ARG,
3 NOT_ALLOWED, 4 UNAVAILABLE, 5 UNKNOWN_CMD).

| Cmd | Name | Request | Response |
|---|---|---|---|
| `0x60` | INFO | — | `[ver, log_cap u16, log_count u16, next_seq u32, dropped u32, ctr_count, region_count, reg_count, fault_valid, uptime_ms u32]` (21 B) |
| `0x61` | LOG | `[since_seq u32, max u8]` | `[next_seq u32, dropped u32, count, entries ×16 B: seq u32, ms u32, level, code u16, arg i32, pad]` |
| `0x62` | COUNTERS | `[start u8]` | `[total, start, count, (id, value u32)×n]` |
| `0x63` | MEM_READ | `[addr u32, len u16 ≤128]` | `[addr u32, len u16, bytes]` |
| `0x64` | REG_LIST | `[start u8]` | `[total, start, count, (addr u32, width, name[12])×n]` |
| `0x65` | REG_READ | `[addr u32]` | `[addr u32, width, value u32]` |
| `0x66` | FAULT | — | `[valid, count, vec, rets, psr, icfg, usp, ssp, sp (u32×8), r0..r15 u32×16, uptime_ms u32, preset_slot]` (102 B) |
| `0x67` | REGION_LIST | `[start u8]` | `[total, start, count, (base u32, size u32, kind)×n]` |

List replies are paged by the transport reply cap; the host
tool walks `start` until it has `total` entries. Region kinds:
1 RAM, 2 XIP, 3 NOINIT, 4 STACK. Log levels: 0 DEBUG, 1 INFO,
2 WARN, 3 ERROR, 4 FAULT. Event/counter ids are append-only
enums in `include/flip_telemetry.h`; the host tool mirrors the
names.

## Host tool

```bash
# Simulated device (demo/tests, canned data):
python3 tools/flip_telemetry.py --mock info
python3 tools/flip_telemetry.py --mock log
python3 tools/flip_telemetry.py --mock dump /tmp/flipside-dump

# Real device over ALSA raw MIDI (find the port with amidi -l):
python3 tools/flip_telemetry.py --device /dev/snd/midiC1D0 info
python3 tools/flip_telemetry.py --device /dev/snd/midiC1D0 regs
python3 tools/flip_telemetry.py --device /dev/snd/midiC1D0 \
    mem 0x01C08000 256
python3 tools/flip_telemetry.py --device /dev/snd/midiC1D0 fault
```

`dump DIR` writes `info.txt`, `log.txt`, `counters.txt`,
`fault.txt`, `regs.txt` and one `mem_<base>_<size>.bin` per
region (chunked at 128 B/request; a full SRAM+POOL dump is
~4k requests, so expect it to take a while over USB-MIDI).

## Tests

- `tests/flip_telemetry_test.c` (`make test` /
  `make test-sanitize`): ring wrap + dropped accounting,
  counters incl. merged USB stats, region boundary/crossing/
  overlap/wrap rejection, side-effect registers refused, fault
  wire format, error paths, and a full SysEx round trip through
  the real `flip_usb_midi` transport.
- `tools/test_flip_telemetry.py` (in `make test`): CRC/pack7
  vectors, frame corruption rejection, mock end-to-end for
  every command, chunked-mem reassembly, CLI + dump smoke.
