# Stock parity map — what the base must support

Goal (Pedro, 2026-12-22): a base solid enough for FLIPSIDE to become as
complete as the stock Pocket Amp firmware and a robust pedalboard
(Valeton / Quad Cortex class experience), within honest AC791N/WL82
limits. Base first: this map defines interfaces and budgets; features
land later through the gate in `architecture.md`.

Status key: **base-ready** (works in emulator today), **done
(emulator/host)** (feature complete in emulator/tests, hardware
UNVERIFIED), **interface** (data model/protocol defined + tested,
feature not built), **research** (blocked on hardware facts),
**hardware** (needs chip bring-up to prove). Audited 2026-12-23
against local HEAD (KEYS/NAM/flash-plan rows included).

| Stock capability | FLIPSIDE base status | Notes / budget |
|---|---|---|
| 80 presets, banks | done (emulator/host) | Preset schema v3 (v2/v1 load/migrate) + 128-slot journal bank wired into the app (boot/navigation load, explicit LEFT+RIGHT save in CHAIN, factory fallback, power-loss atomic). 80 user slots exposed (P01..P80, wrap both ways, only current preset resident); only 4 factory voicings exist, so an empty/corrupt slot N falls back to voicing N mod 4 and slots past P04 are named `USER NN` until saved — no invented 80-preset factory table. Geometry unchanged: presets 0..79, spare 80..124, reserved globals 125/126/127 in `[0x65000,0xA5000)`; one half holds 160 records, so 83 live records keep 77 appends between GCs. A 40-preset bank opens unchanged (migration = same format/slots, P41..P80 empty). Bank region UNVERIFIED on hardware (loader must preserve it). |
| 8 blocks (GATE/COMP/DRIVE/AMP/MOD/CAB/DLY/REV), reorderable | base-ready (pre-tails) | Slot graph executes preset order; CHAIN long-PUSH move mode swaps pre-tails blocks (encoder), DLY/REV fixed tails bus so ambience never cuts. Order persists in schema v3. Only the six pre-tails blocks reorder; MASTER is a CHAIN row, not a block. |
| 20 amp models | base-ready (6 AMP + 4 DRIVE) | AMP CLEAN/CRUNCH/LEAD/BRIT/TWEED/RECTO + DRIVE BOOST/OD/DIST/FUZZ, original Q21 voicings; 20 stock models not cloned. |
| 20 cab sims + user IR loading | base-ready (3 + IR) | CAB models 2X12/1X12/4X12 original FIR voicings + IR CUSTOM: user short IR <=128 taps int16 Q15, gain-staged, loaded via editor IR chunks over USB-MIDI or BLE-MIDI SysEx, RAM only, not persisted and not part of backup/restore (no flash IR region yet; IR model with none loaded falls back to 2X12). |
| FX (gate/comp/drive), MOD, DLY, REV | base-ready | Gate/comp/drive/amp/mod (chorus/phaser/tremolo/flanger)/cab/delay (digital/analog/tape/ping-pong)/reverb (hall/room/plate/spring) running in Q21. |
| Global 5-band EQ | done (emulator/host) | Output correction post-reverb/pre-master (80/250/800/2.5K/8K, +-12 dB in 0.5 dB steps), GLOBAL EQ screen in HOME cycle, persisted as global record in reserved bank slot 126 (preset schema untouched), editor GET/SET_GLOBAL_EQ. Flat/disabled bypasses bit-identically. UI edits debounce-save 2 s, editor SET saves at once; backup record kind 80 (v1 kind 40). |
| Setlist | done (emulator/host) | Ordered list up to 32 entries, SETLIST screen (reorder/append/remove/play), HOME/STAGE next/prev in list with STAGE NEXT + SET n/N, unsaved-dialog guard on panel/footswitch steps (editor STEP discards unsaved edits), manual preset load clears active, absent/corrupt defaults P01..P04, persisted slot 127, editor GET/SET_SETLIST + STEP, footswitch setlist -/+, backup record 81 (v1 kind 41). Boot inactive. |
| Tuner | base-ready | Autocorrelation pitch 65-1200 Hz on dry input (`dsp/flip_tools.c`), analysis in main loop (ISR only captures), note/cents/Hz on screen, PUSH mute. Host-pinned 82/110/196/440/452 Hz; chip-path realtime via `emulator/tools/tools-check.py`. |
| Metronome | base-ready | Click audio in ISR (accent beat 1, 40-240 BPM, tap tempo), beat indicator from audio counter; same tools-check. |
| Bluetooth audio (backing track) | research | BLE radio stack UNVERIFIED on AC791N; BLE-MIDI packet decoder done (virtual peer), no advertising/pairing faked. Backing-track audio not promised until radio + CPU measured. |
| KEYS synth (FLIPSIDE extra) | done (host/USB/virtual BLE) | 16-voice FM electric piano, sustain/bend, notes via BLE-MIDI decoder + USB-MIDI; radio transport still UNVERIFIED (docs/keys.md). |
| NAM A2-Lite (research) | benchmarked | Fixed-point topology measured: 1,731 MAC/sample, 37.2 KiB activation RAM; dedicated-mode only, not in firmware (docs/nam-a2lite.md). |
| USB editor / BLE app control | USB done (emulator), BLE-MIDI decoder done (host/emulator), radio UNVERIFIED | Protocol + handler: PING, GET/SET_PARAM, GET_PRESET, SELECT_PRESET, IR chunk/commit, GLOBAL_EQ, SETLIST+STEP, FOOTSWITCH, BACKUP/RESTORE (SET_PRESET enum has no handler, returns ERROR). USB-MIDI real on chip path (bulk EP1, SysEx packed; enumeration+round-trip in emulator, hardware UNVERIFIED, VID/PID provisional). BLE-MIDI decoder dispatches CC/PC/notes/editor SysEx, TX <=20 B, virtual peer; no chip BLE stack, CONNECT says BLE RADIO UNVERIFIED. |
| USB audio / OTG recording | interface | HAL audio contract covers block IO. USB device stack is MIDI/editor only; no UAC streaming endpoints implemented. |
| Chocolate Plus footswitch | done (virtual peer) | CC20-23 assignable actions + expression CC11, persisted slot 125, CONNECT screen + editor; arrives via BLE-MIDI decoder/USB, radio UNVERIFIED. |
| Expression pedal | done (MIDI transport) | CC11 default (configurable, not 20-23), assignment any PID persisted with footswitch config; calibration curve in flip_control. Physical pedal not owned yet. |
| A<->B morph (FLIPSIDE differentiator) | interface | Morphability flag per parameter; morph engine parked until base gate is green (Pedro's order). |
| Scenes/snapshots | interface | Scene = parameter snapshot set inside preset schema; tails preserved by graph design. |
| Backup/restore | done (editor) | Chunked editor BACKUP/RESTORE over USB/BLE-MIDI SysEx, per-record CRC + format validation before write, journal-atomic per record (docs/connect-backup.md). |
| CONNECT / SYSTEM screens | done (emulator/host) | After SETLIST in HOME cycle. CONNECT: BLE RADIO UNVERIFIED, footswitch/expression assignment, USB state, BLE stats. SYSTEM: build hash, bank journal, battery --%, flash LOCKED. |
| Battery / power states | research | SYSTEM shows battery --% (SARADC ch9 unverified) and flash LOCKED; no fuel-gauge reading is faked. |
| Firmware update (.fwsc) | research | Packager + verifier + NOR simulation + dry-run flash planner (`tools/flash_plan.py`, writes nothing, refuses unsafe plans); SFC unproven, container not vendor UFW, flashing blocked (flash-safety.md). |

## Panel behavior vs the stock trace

Observed stock behavior (study-only facts from the emulation spike,
`stock-emulation-feasibility.md`): RIGHT P01->P02, LEFT back,
VOL+/- PresetVol steps of 5, HOME opens the chain list, encoder
moves module selection (FX->DLY in 3 detents), knob push enters
edit mode, volume pot shows a master overlay. FLIPSIDE does not
clone the stock UI; `tests/flip_panel_parity_test.c` (in
`make test`/`test-sanitize`/`analyze`) asserts equivalent semantics
where the design matches and pins current behavior where it
differs, so changing a pin requires updating this table in the
same commit.

| Behavior | Stock (observed) | FLIPSIDE today | Status |
|---|---|---|---|
| Preset next/prev | RIGHT/LEFT, one preset per tap | RIGHT/LEFT one preset per tap (setlist-aware in HOME/STAGE); PARA emulator-only alias, opens MODEL in CHAIN | match; PARA diverge (pinned) |
| HOME | toggles chain list | cycles 13 top modes HOME->CHAIN->TUNER->METRO->LOOPER->SCENE->SETTINGS->STAGE->PRESETS->GLOBAL EQ->SETLIST->CONNECT->SYSTEM (16 screens with PARAM/MODEL/RENAME sub-screens); CHAIN is a 6-row window over 9 rows (8 blocks + MASTER) | first press match; cycle diverge (pinned) |
| Encoder | moves module selection, one step per detent | HOME/STAGE/CHAIN selects block row; PARAM edits; long-PUSH in CHAIN reorders pre-tails | match (selection); diverge pinned |
| Knob push | enters edit mode | PUSH: HOME/STAGE opens MODEL (long = RENAME), CHAIN opens PARAM (CAB: MODEL), long-PUSH CHAIN toggles reorder, HOME long opens save menu | match (semantics), long-press FLIPSIDE |
| VOL+/- | PresetVol overlay, steps of exactly 5 | MASTER steps of exactly 5 on all screens, VOL overlay 1200 ms except RENAME/dialog | match (step+overlay); dirty preset edit diverge |
| Volume pot | SARADC ch2, master overlay (900/1023 -> 88) | Runtime trim separate from preset MASTER: first sample after init is the baseline (adopted, no overlay; emulator 1000 = unity), moves >12 permille from the accepted gain update the integer output trim and show VOL overlay (pot/10 percent) for 1200 ms, smaller moves stored silently and accumulate | match (overlay); diverge: runtime trim vs preset master (pinned) |
| Unsaved edits | not observed | UNSAVED marker; navigation opens Save-and-switch/Discard/Cancel dialog; LEFT+RIGHT save chord in CHAIN/PARAM | FLIPSIDE design, tested |
| Wrap/clamp at rails | not observed | preset/selection wrap, volume/params clamp | FLIPSIDE design, tested — not a stock claim |

Remaining divergences (13-mode HOME cycle, PARA alias, encoder
selects block + PUSH opens MODEL, unsaved dialog, save chord,
VOL as preset edit, pot as runtime trim) are pinned in the parity
suite, in FLIPSIDE's own UI language — not a stock-UI clone.

## Budgets (measured 2026-12-23, local HEAD)

- Audio: 64-frame half-period budget; chip path realtime in the
  Pocket AMP emulator (3915 halves/6000 ms, all factory presets).
  Hardware CPU still unmeasured.
- Portable host proxy (check_base gate): text 167,893 / 172,032 B,
  data 4,408 / 4,608 B, BSS 365,368 / 366,592 B. Cross bin
  150,668 B vs 397,312 B load-image gate (must end before preset
  bank [0x65000,0xA5000)). POOL headroom ~19 KiB (looper 132 KiB
  dominates); NAM activation RAM alone would need 37.2 KiB.
- Flash 1 MiB: head 16 KiB, app [0x4000,0xA5000), OTA staging
  0xB8000, protected BTIF/OTP/USR/key_mac. No IR flash region.
- Latency: ~4.7 ms measured in emulator (DI to TX).

## Honest limits

Quad Cortex-class *experience* (scenes, morph, editor, instant preset
changes with tails) is an architecture target. Quad Cortex-class
*modeling depth* (long NAM captures, 2048+ tap IRs, many simultaneous
blocks) does not fit this SoC and will not be promised. The base wins
on playability, safety and openness within the silicon.
