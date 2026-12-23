# Stock parity map — what the base must support

Goal (Pedro, 2026-12-22): a base solid enough for FLIPSIDE to become as
complete as the stock Pocket Amp firmware and a robust pedalboard
(Valeton / Quad Cortex class experience), within honest AC791N/WL82
limits. Base first: this map defines interfaces and budgets; features
land later through the gate in `architecture.md`.

Status key: **base-ready** (works in emulator today), **interface**
(data model/protocol defined + tested, feature not built),
**research** (blocked on hardware facts), **hardware** (needs chip
bring-up to prove).

| Stock capability | FLIPSIDE base status | Notes / budget |
|---|---|---|
| 80 presets (40 factory + 40 user), banks | base-ready (40 user) | Preset schema v1 + 128-slot journal bank wired into the app (boot/navigation load, explicit LEFT+RIGHT save in CHAIN, factory fallback, power-loss atomic). 40 user slots exposed (P01..P40, wrap both ways, only current preset resident); only 4 factory voicings exist, so an empty/corrupt slot N falls back to voicing N mod 4 and slots past P04 are named `USER NN` until saved — no invented 40-preset factory table. Bank region `[0x65000,0xA5000)` UNVERIFIED on hardware (loader must preserve it). |
| 6 module slots (FX/AMP/CAB/MOD/DLY/REV), reorderable | interface | Slot graph base: reorderable module IDs, tails bus outside slots, crossfade points defined. Current chain is fixed-order; graph execution is the next base step. |
| 20 amp models | base-ready (3) | Drive models clean/crunch/high-gain in Q21; model = parameter set, adding models is data + voicing, not architecture. |
| 20 cab sims + user IR loading | interface | FIR cab today (48 taps). IR region in flash layout; IR length budget: 512 taps @44.1kHz max by CPU (measure on chip), stored int16. |
| FX (gate/comp/drive), MOD, DLY, REV | base-ready (no MOD yet) | Gate/comp/drive/tone/EQ/cab/delay/reverb running; MOD slot reserved in graph + parameter system. |
| Tuner | base-ready | Autocorrelation pitch 65-1200 Hz on dry input (`dsp/flip_tools.c`), analysis in main loop (ISR only captures), note/cents/Hz on screen, PUSH mute. Host-pinned 82/110/196/440/452 Hz; chip-path realtime via `emulator/tools/tools-check.py`. |
| Metronome | base-ready | Click audio in ISR (accent beat 1, 40-240 BPM, tap tempo), beat indicator from audio counter; same tools-check. |
| Bluetooth audio (backing track) | research | Radio/BLE stack on AC791N via pendel-bsp study; CPU budget must reserve mixing + resampling. Not promised until measured. |
| BLE app control / editor | interface | Versioned protocol spec (framing, CRC, bounds-checked parser, fuzzed). Transport (BLE vs USB) is below the protocol. |
| USB audio / OTG recording | interface | Dry+wet path defined in graph; HAL audio contract covers block IO. Chip USB device bring-up is hardware work. |
| Chocolate Plus footswitch | interface | Control-plane event model: footswitch events, long-press, debounce, bounded queue. BLE-MIDI/USB-MIDI are transports into the same events. |
| Expression pedal | interface | Continuous control event with calibration curve in parameter metadata (range/curve/smoothing/morphable). |
| A<->B morph (FLIPSIDE differentiator) | interface | Morphability flag per parameter; morph engine parked until base gate is green (Pedro's order). |
| Scenes/snapshots | interface | Scene = parameter snapshot set inside preset schema; tails preserved by graph design. |
| Backup/restore | interface | Storage base: CRC + version + atomic update + rollback on simulated NOR, corruption-tested. |
| Battery / power states | research | HAL hooks reserved; real fuel-gauge/sleep behavior needs hardware facts. |
| Firmware update (.fwsc) | research | Packager + verifier + NOR simulation base-ready; SFC codec implemented opt-in (`--encrypt`, documented formula) but unproven — no captured vector, container is not vendor UFW, flashing blocked, see flash-safety.md / sfc-research-notes.md. |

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
| Preset next/prev | RIGHT/LEFT, one preset per tap | RIGHT/LEFT in PLAY, one preset per tap, rising-edge only, wraps both ways; PARA is a legacy emulator-only next alias (no chip pin, ignored in CHAIN) | match; PARA alias diverge (pinned) |
| HOME | toggles chain list | cycles 8 top modes HOME -> CHAIN -> TUNER -> METRO -> LOOPER -> SCENE -> SETTINGS -> STAGE (9-screen UI, docs/firmware-design.md); first press opens the chain list (6-row scrolling window over 10 params); PARAM is a sub-screen | first press match; cycle diverge (pinned) |
| Encoder | moves module selection, one step per detent | CHAIN: moves parameter selection, one entry per detent, wraps, extreme deltas clamped then wrapped; PARAM: edits; HOME/STAGE: quick-edits; shell screens: BPM/speed/morph/settings | match in CHAIN; HOME quick-edit diverge (pinned) |
| Knob push | enters edit mode | PUSH (PH6 / Enter): HOME/STAGE/CHAIN opens PARAM editor, PARAM returns to CHAIN, shell screens context action (mute/tap/transport/scene/settings-edit), held push fires once; same-frame PUSH+encoder applies the transition first | match (semantics) |
| VOL+/- | PresetVol overlay, steps of exactly 5 | MASTER parameter steps of exactly 5 (0..100, mirror x10) on both screens, clamps at rails, no auto-repeat, VOL overlay (preset percent) for 1200 ms over both screens | match (step + overlay); diverge: it is a dirty preset edit |
| Volume pot | SARADC ch2, master overlay (900/1023 -> 88) | Runtime trim separate from preset MASTER: first sample after init is the baseline (adopted, no overlay; emulator 1000 = unity), moves >12 permille from the accepted gain update the integer output trim and show VOL overlay (pot/10 percent) for 1200 ms, smaller moves stored silently and accumulate | match (overlay); diverge: runtime trim vs preset master (pinned) |
| Unsaved edits | not observed | dirty `*` marker, explicit LEFT+RIGHT save chord inside CHAIN/PARAM (latched once, selection/nav suppressed while held; in HOME the chord is just navigation), navigation discards | FLIPSIDE design, tested |
| Wrap/clamp at rails | not observed | preset/selection wrap, volume/params clamp | FLIPSIDE design, tested — not a stock claim |

Remaining divergences (HOME mode cycle, PARA alias, HOME
quick-edit, save chord, VOL as preset edit, pot as runtime
trim) are pinned in the parity
suite, in FLIPSIDE's own UI language — not a stock-UI clone.

## Budgets (measured or explicitly estimated)

- Audio block: 32 frames @ 44118 Hz = 0.725 ms. Host emulator runs the
  full chain + 60 s long-run test in ~1 s wall (host CPU, not chip).
  Chip CPU per block is **unmeasured** until pi32v2 cross-build +
  hardware; no feature may assume it.
- RAM (cross ELF measured 2026-12-22, main 0400eb3): SRAM 512 KiB
  partitioned (docs/memory-map.md). `.pool` 210,048 B of 368 KiB
  (framebuffer 115,200 + DSP chain, delay 900 ms int16 = 79,412 B
  largest single buffer), 166,784 B pool free; `.data` 24 B +
  `.bss` 5,020 B in the 72 KiB RAM window; `.ram_text` 2,412 B of
  24 KiB. Presets are load-on-demand: only the current preset is
  resident, serialized schema v1 record 768 B, bank index ~1 KiB.
  Portable host proxy (check_base gate): text 35,552 / 36,864 B,
  data 968 / 1,536 B, BSS 212,270 / 327,680 B.
- Flash 1 MiB: head 16 KiB, app area `[0x4000,0xA5000)` =
  659,456 B, load image gate 397,312 B (must end before the preset
  bank at `[0x65000,0xA5000)`), cross binary measured 40,344 B
  (`.text` 37,908 B), OTA staging 0xB8000. No IR region yet: the
  VM area is too small for the bank, let alone IRs.
- Latency: ~1.45 ms block in/out + codec; graph crossfades <= 5 ms.

## Honest limits

Quad Cortex-class *experience* (scenes, morph, editor, instant preset
changes with tails) is an architecture target. Quad Cortex-class
*modeling depth* (long NAM captures, 2048+ tap IRs, many simultaneous
blocks) does not fit this SoC and will not be promised. The base wins
on playability, safety and openness within the silicon.
