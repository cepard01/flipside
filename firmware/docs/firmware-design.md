# FLIPSIDE — Firmware Design (End-to-End)

> Design document only. No implementation yet. Target hardware: M-VAVE / Donner Pocket AMP
> (JieLi AC791N / WL82, pi32v2, 240×240 ST7789-class LCD, 6 buttons, encoder,
> volume pot, battery, 1 MiB flash). Open-source (GPL-3.0-only), built on our own HAL.

## 1. Vision

FLIPSIDE is a **stage-ready, practice-ready multi-effects pedal** for guitar/bass that
surpasses the stock Pocket AMP firmware in playability, safety, and openness, while
staying honest about the SoC limits (no Quad-Cortex modeling depth).

Three pillars:
1. **Stage** — instant preset changes with tails, scenes, morph, footswitch, expression.
2. **Study / practice** — tuner, metronome, looper, backing-track playback, slow-down,
   pitch shift, DI monitoring, recording to USB.
3. **Openness** — editable presets, SysEx/BLE editor, backup/restore, firmware updates.

## 2. Hardware constraints (design inputs)

- Display: 240×240 RGB565, ST7789-class, MADCTL 0x60 (quarter turn). ~60 fps practical.
- Input: 6 front buttons (HOME, LEFT, RIGHT, VOL+, VOL-, encoder push), encoder (PC0/PC1),
  volume pot (SARADC ch2), battery (ch9 unconfirmed).
- Audio: ALNK0 full duplex, 44118 Hz, 64-frame halves, 24-bit right-aligned, not sign-extended.
- Flash 1 MiB: head 16 KiB, app ≤ 0x61000, preset bank [0x65000,0xA5000) (128 slots × 256 B),
  VM/OTA [0xB5000,…], BTIF, OTP, USR, key_mac. IR region TBD (VM too small).
- RAM: delay 900 ms int16 ≈ 79 KiB largest single buffer; preset bank ≤ 32 KiB if resident.
- Audio block: 32 frames (0.725 ms). Chip CPU per block unmeasured (no hardware yet).

## 3. Design system (UI)

Source: ui-ux-pro-max search for "music audio pedal stage performance".

- **Mode**: Dark (OLED). Light mode not recommended (stage lighting, battery).
- **Palette** (semantic tokens, not hardcoded per screen):
  - Background `#0F0F23`, Foreground `#F8FAFC`
  - Card `#1B1B30`, Muted `#27273B`, Muted FG `#94A3B8`
  - Primary `#1E1B4B`, Secondary `#4338CA`, Border `#312E81`
  - Accent/CTA `#22C55E` (play/active/confirmed), On-accent `#0F172A`
  - Destructive `#EF4444`
  - Warning `#F59E0B`, Info `#38BDF8`
- **Typography**: bitmap 5×7 base (now standard Adafruit), scaled 1×/2×/3×.
  Display/title uses a bold condensed bitmap variant (to be authored) for preset names.
  No web fonts on-device; the "Righteous/Poppins" mood is approximated by a custom
  8×12 bold bitmap for headers.
- **Spacing rhythm**: 4/8 px base (scaled). Section gaps 8/16/24.
- **Effects**: minimal glow on active element (text-shadow approximated by 1 px outline),
  dark-to-light transitions 150 ms, high readability, visible focus (inverted bar).
- **Anti-patterns to avoid**: cluttered layout, poor audio-player UX, emoji as icons,
  color-only indicators, touch targets < 44 pt (adapted: buttons are physical, but on-screen
  hit areas for encoder-scroll lists must be ≥ 3 rows).

## 4. Information architecture (screens)

Top-level modes (HOME cycles):

```
HOME (preset view) ──► CHAIN (slot list) ──► TUNER ──► METRONOME ──► LOOPER
   │                      │                     │           │            │
   └── SETTINGS ◄─────────┴─────────────────────┴───────────┴────────────┘
```

Sub-screens (overlays, not top-level): PARAM EDIT, SCENE SELECT, MORPH, PRESET SAVE,
BACKUP/RESTORE, CALIBRATION, ABOUT.

### 4.1 HOME — preset view (default)
- Top bar (40 px): "FLIP SIDE" brand, preset index `01/04`, battery/link icons.
- Large preset name (scale 3), dirty marker `*`.
- FX on/off grid (2×4): GATE COMP DRV TONE / EQ CAB DLY REV.
- Selected param + value bar, IN/OUT peak meters.
- Footer hint line (scale 1): `H/P PRESET  L+R SAVE  ENC EDIT`.

### 4.2 CHAIN — slot list
- 6 reorderable slots: FX, AMP, CAB, MOD, DLY, REV.
- Each row: slot name, model name, on/off, (selected) edit caret.
- Encoder scrolls; push enters PARAM EDIT for that slot's active param.
- Reorder via hold + encoder (or HOME+encoder).

### 4.3 PARAM EDIT
- Param name + value (large), bar.
- Encoder changes value (curve per param metadata: linear/log/step).
- Short list of related params below (scale 1) for quick access.
- EXIT via HOME.

### 4.4 TUNER
- Note name large, cents deviation bar (±50), needle.
- Input tap pre-gate (dry). Auto-detect. Mute output option.
- Reference pitch setting (432/440/442).

### 4.5 METRONOME
- BPM large, time signature, beat LED (visual + audio click).
- Tap tempo via encoder push or button.
- Subdivision, accent.

### 4.6 LOOPER
- Record/Play/Overdub/Stop/Undo/Clear.
- Length, tempo sync, half-speed, reverse.
- Visual waveform progress bar.

### 4.7 SETTINGS
- Audio: input gain, output level, noise gate threshold, cab IR load.
- Control: footswitch mode, expression calibration, MIDI channel, CC map.
- System: brightness, auto-off, battery, factory reset, firmware version, backup/restore.
- About: licenses, git hash.

### 4.8 SCENE SELECT / MORPH
- Scene = param snapshot inside a preset. 4 scenes (A/B/C/D) per preset.
- Morph = A↔B crossfade (differentiator). Parked until base gate green.

## 5. Navigation model

- **HOME** button: back / cycle top-level modes.
- **LEFT/RIGHT**: preset −/+ (wrap).
- **VOL+/VOL-**: master volume.
- **Encoder**: scroll/select within current screen; push = confirm/edit.
- **Long press HOME**: tuner toggle (quick access).
- **Long press encoder**: scene select.
- **LEFT+RIGHT**: save preset (explicit, atomic).
- Footswitch (external, via BLE-MIDI/USB-MIDI): maps to LEFT/RIGHT/PARA or scene.

Debounce: 3 polls (PA_DEB_TICKS). Encoder deltas accumulate until read.

## 6. Feature set (roadmap)

### Base (done in emulator)
- DSP chain gate→comp→drive→tone→EQ→cab→delay→reverb→limiter (Q21, 4 presets).
- Preset journal (append-only, dual-half, CRC32, GC).
- Atomic NOR store (dual-slot).
- SysEx protocol (framing + parser).
- Control plane (debounce, encoder, MIDI CC/PC).

### Next (interface defined, not built)
- Reorderable slot graph (6 slots), tails bus, crossfade.
- MOD slot, tuner, metronome, looper.
- Scenes/snapshots, morph engine.
- Expression pedal + calibration curves.
- Chocolate Plus footswitch events.
- IR loading (512 taps max).

### Research / hardware-gated
- Bluetooth audio (backing track), BLE app control.
- USB audio / OTG recording.
- Battery/power states, sleep.
- .fwsc packager with SFC encryption (flashing blocked until verified).

## 7. Stage mode

- **Stage view** (optional full-screen): huge preset name, current scene, BPM,
  input/output meters, tuner needle if enabled. Minimal text, high contrast.
- **Instant switching**: preset change crossfades tails ≤ 5 ms; no audio gap.
- **Footswitch**: hands-free preset/scene change.
- **Mute/tuner**: one-button access.
- **Battery warning**: low-battery icon + dim; auto-save.

## 8. Study / practice mode

- Tuner (visual + audio).
- Metronome with tap tempo.
- Looper with overdub.
- Backing track playback (BT audio / USB) mixed post-cab.
- Slow-down / pitch shift (stretch) for practice.
- DI monitoring (clean input to output) for re-amping.
- Recording dry+wet to USB (interface defined).

## 9. Storage & safety

- Preset bank: 128 slots (40 factory + 88 user), schema v1 ≤ 256 B each.
- Append-only journal, dual-half, CRC32, GC, rollback on corruption.
- Atomic NOR store (dual-slot) for settings.
- 1 MiB backup + rehearsed recovery before any flash (see flash-safety.md).
- Loader must preserve preset bank region (stock app extends past 0x65000).

## 10. Audio I/O & routing

- Input: guitar/bass → ADC (codec) → ALNK RX (ch1).
- Chain: gate → comp → drive → tone → EQ → cab → (MOD) → delay → reverb → limiter.
- Tails bus outside slots (delay/reverb tails survive preset change).
- Dry tap pre-gate for tuner/USB recording.
- Output: ALNK TX (ch0) → codec → headphone/amp.
- DI audition: RX sine → TX within ~1–2 halves (verified in emulation).

## 11. MIDI / USB / BLE

- MIDI CC/PC mapping (control plane).
- SysEx protocol for editor (framing + CRC + bounds-checked parser, fuzzed).
- USB device: MIDI EP1, CDC EP2/3, UAC EP4 (via pendel-bsp chip/usb.c, MPL-2.0, PA-MOD).
- BLE app control / editor (transport below protocol).
- Bluetooth audio (research, not promised until measured).

## 12. Color & contrast (embedded adaptation)

Embedded LCD is not web, but principles apply:
- Body text contrast ≥ 4.5:1 against bg in both "themes" (we ship dark only; a high-contrast
  "stage" variant with brighter text is planned).
- Color is never the only indicator (icons + text + position).
- Active element: accent green + inverted bar + 1 px glow.
- Disabled: muted color + no tap action.
- No emojis as icons; use vector/SVG converted to bitmap, or simple geometric glyphs.

## 13. Accessibility / usability on device

- Reduced motion: respect (no auto-scrolling animations on stage).
- Large text: scale 3 for preset names.
- Clear focus: inverted bar on selected item.
- Error clarity: inline messages on save failure, bank closed, etc.
- Form/input: param edit shows name + value + bar; no hidden state.

## 14. Roadmap phases

1. **Phase 0 (done)**: emulator, DSP, preset journal, NOR store, SysEx, control plane.
2. **Phase 1**: slot graph, MOD, scenes. (next base step)
3. **Phase 2**: tuner, metronome.
4. **Phase 3**: looper, backing track, recording.
5. **Phase 4**: morph, expression, footswitch.
6. **Phase 5**: chip HAL completion, USB/BLE, flashing.
7. **Phase 6**: hardware validation, release.

## 16. Screen wireframes (240×240, scale 1 = 5×7 px font)

Legend: `[ ]` button hint, `>` selected row, `*` dirty, `#` bar fill.

### 16.1 HOME — preset view
```
+--------------------------------------+
| FLIP  SIDE        01/04       [BAT]  |  <- top bar 40px, panel
| POCKET AMP                           |
+--------------------------------------+
|                                      |
|   CLEAN   *                          |  <- preset name scale3
|                                      |
|  +--------+ +--------+ +--------+ +--+ |
|  | GATE   | | COMP   | | DRV    | |TN| |  <- 2x4 FX grid
|  +--------+ +--------+ +--------+ +--+ |
|  | EQ     | | CAB    | | DLY    | |RV| |
|  +--------+ +--------+ +--------+ +--+ |
|                                      |
|  BASS  42  [====================]    |  <- param + bar
|  IN  [========          ]            |
|  OUT [==========        ]            |
| H/P PRESET  L+R SAVE  ENC EDIT       |
+--------------------------------------+
```

### 16.2 CHAIN — slot list
```
+--------------------------------------+
| CHAIN                      01 CLEAN  |
+--------------------------------------+
| > FX   Noise Gate        [ON]        |
|   AMP  Clean             [ON]        |
|   CAB  1x12 Open         [ON]        |
|   MOD  (empty)           [OFF]       |
|   DLY  Analog            [ON]        |
|   REV  Room              [ON]        |
+--------------------------------------+
| ENC scroll  PUSH edit  HOLD reorder  |
+--------------------------------------+
```

### 16.3 PARAM EDIT (overlay)
```
+--------------------------------------+
| PARAM EDIT: DRIVE GAIN               |
+--------------------------------------+
|                                      |
|            62                        |  <- value scale3
|   [==========================]       |
|                                      |
|  related: DRIVE TONE, DRV LEVEL      |
|  curve: log   range 0..100           |
|                                      |
| ENC change   HOME exit   L+R save     |
+--------------------------------------+
```

### 16.4 TUNER
```
+--------------------------------------+
| TUNER                  ref 440 Hz    |
+--------------------------------------+
|                                      |
|            E2                        |  <- note scale4
|   -50  [====|====]  +50             |  <- cents bar
|            ^ needle                  |
|                                      |
|  input: DI (pre-gate)   mute: ON     |
|  ENC push: tap ref   HOME exit       |
+--------------------------------------+
```

### 16.5 METRONOME
```
+--------------------------------------+
| METRONOME        4/4   accent ON     |
+--------------------------------------+
|                                      |
|            120                       |  <- BPM scale4
|            BPM                       |
|   (O) ( ) ( ) ( )   beat 1          |  <- beat LEDs
|                                      |
|  tap: ENC push   +/- : BPM           |
|  HOME exit                           |
+--------------------------------------+
```

### 16.6 LOOPER
```
+--------------------------------------+
| LOOPER            len 0:08.2  sync   |
+--------------------------------------+
|  [====waveform progress====]         |
|                                      |
|  state: RECORDING (red)              |
|  REC  PLAY  OVERDUB  STOP  UNDO CLR  |
|                                      |
|  1/2 speed: OFF   reverse: OFF       |
|  HOME exit                           |
+--------------------------------------+
```

### 16.7 SCENE SELECT
```
+--------------------------------------+
| SCENES — preset 01 CLEAN             |
+--------------------------------------+
| > A  Clean (default)                 |
|   B  Lead burst                      |
|   C  Ambient                         |
|   D  (empty)                         |
+--------------------------------------+
| ENC scroll  PUSH load  HOLD save     |
| L+R morph A<->B                      |
+--------------------------------------+
```

### 16.8 SETTINGS (scrollable list)
```
+--------------------------------------+
| SETTINGS                             |
+--------------------------------------+
| > Audio: input gain  +6 dB           |
|   Audio: output level  80%           |
|   Audio: noise gate  -40 dB          |
|   Audio: load IR...                  |
|   Control: footswitch mode           |
|   Control: expression calib          |
|   Control: MIDI channel  1           |
|   System: brightness  80%            |
|   System: auto-off  10 min           |
|   System: battery  78%               |
|   System: factory reset              |
|   System: firmware  63c1730          |
|   System: backup / restore           |
+--------------------------------------+
| ENC scroll  PUSH edit  HOME back      |
+--------------------------------------+
```

### 16.9 STAGE view (full screen, high contrast)
```
+--------------------------------------+
|                                      |
|                                      |
|            LEAD                      |  <- preset name scale4
|            SCENE B                   |
|                                      |
|   [IN ======]   [OUT ========]       |
|                                      |
|   BPM 120   TUNER: E2 +3c            |
|                                      |
|   battery 78%   (no hints)           |
+--------------------------------------+
```

## 17. Menu tree (navigation)

```
HOME
 ├─ LEFT/RIGHT → preset +/-
 ├─ HOME (long) → TUNER
 ├─ ENC push → CHAIN
 │   └─ PUSH → PARAM EDIT
 │       └─ HOME → CHAIN
 │   └─ HOLD+ENC → reorder slot
 ├─ HOME (short) → next top mode: CHAIN → TUNER → METRONOME → LOOPER → HOME
 ├─ ENC (long) → SCENE SELECT
 │   └─ PUSH → load scene
 │   └─ HOLD → save scene
 │   └─ L+R → MORPH toggle
 ├─ LEFT+RIGHT → PRESET SAVE (confirm)
 └─ (from any) SETTINGS via HOME long? (or dedicated combo)
```

Top-mode cycle: HOME → CHAIN → TUNER → METRONOME → LOOPER → HOME.
SETTINGS reachable from HOME via HOLD HOME (2 s) or from CHAIN footer.

## 18. Interaction flows

### Save preset
1. Edit param → dirty flag `*`.
2. LEFT+RIGHT → confirm dialog "SAVE PRESET 01?".
3. Confirm → atomic journal append + GC if needed; clear dirty.
4. Cancel (HOME) → keep dirty.

### Preset change with tails
1. LEFT/RIGHT → crossfade 5 ms, tails bus preserved, param state loaded.
2. If dirty, warn (optional setting).

### Scene load
1. ENC long → SCENE SELECT.
2. Select A-D → PUSH → apply snapshot, keep tails.

### Morph
1. In scene A, L+R → morph to B over encoder-controlled duration.
2. Encoder sets morph time (0.1–4 s).

## 19. Button / control map (physical)

| Control | Short | Long |
|---|---|---|
| HOME | cycle top mode | tuner toggle / settings |
| LEFT | preset - | (hold) reorder in chain |
| RIGHT | preset + | (hold) reorder in chain |
| VOL+ | master vol + | — |
| VOL- | master vol - | — |
| ENC push | confirm / edit | scene select |
| ENC rotate | scroll / value | (with hold) reorder |
| VOL pot | master (alt) | — |

## 20. Color & state tokens (embedded)

| Token | Hex | Use |
|---|---|---|
| bg | #0F0F23 | background |
| panel | #1B1B30 | top bar, cards |
| fg | #F8FAFC | primary text |
| muted | #94A3B8 | secondary text |
| primary | #1E1B4B | headers |
| secondary | #4338CA | section accents |
| accent | #22C55E | active/on/confirmed |
| warn | #F59E0B | dirty/unsaved |
| destructive | #EF4444 | errors/clipping |
| cyan | #07FF | FLIP brand / input meter |
| orange | #FC60 | SIDE brand / output meter |

State rules: active = accent + inverted bar; disabled = muted + no action;
dirty = warn asterisk; clipping = destructive flash.

## 21. Typography scale

- Scale 1: 5×7 px (labels, hints, meters).
- Scale 2: 10×14 px (param names, values).
- Scale 3: 15×21 px (preset names).
- Scale 4: 20×28 px (tuner note, BPM, stage name) — custom bold bitmap to be authored.

## 22. Storage map (flash)

| Region | Range | Content |
|---|---|---|
| Head | 0x00000–0x04000 | SPL, isd_config, JLFS |
| App | 0x04000–0x65000 | firmware image |
| Preset bank | 0x65000–0xA5000 | 128 slots × 256 B (journal) |
| VM/OTA | 0xB5000–0xBD000 | staging |
| BTIF | 0xBD000–0xBE000 | Bluetooth info |
| OTP | 0xBE000–0xBF000 | one-time |
| USR | 0xBF000–0xFF000 | user data (IRs, recordings) |
| key_mac | 0xFF000–0x100000 | keys |

## 23. Audio routing diagram

```
Guitar/Bass → Codec ADC → ALNK RX (ch1, 24-bit)
   → [input gain] → Gate → Comp → Drive → Tone → EQ → Cab → (MOD)
   → Delay (tails) → Reverb (tails) → Limiter → ALNK TX (ch0) → Codec DAC → Out
Dry tap (pre-gate) → Tuner / USB record / DI monitor
Backing track (BT/USB) → mix post-cab (research)
```

## 24. Safety & recovery

- Atomic preset save (journal append + CRC).
- Dual-slot NOR for settings.
- Flashing blocked until SFC vector verified + 1 MiB backup + rehearsed recovery.
- Watchdog 5 s, self-rescue after 2 boots.
- Power-loss during save: journal rollback, keep previous.

## 25. Open questions

- Battery on SARADC ch9: unconfirmed (leave provisional).
- PC5/PC9 enables: stock keeps low; we follow stock.
- IR max taps: measure on chip (512 target).
- CPU budget per block: unmeasured.
- Bluetooth audio feasibility: research.

## 15. Out of scope / honest limits

- Quad-Cortex-class modeling depth (long NAM, 2048+ tap IRs) will not fit.
- Bluetooth audio not promised until measured.
- Flashing blocked until SFC encryption verified against captured vector.

---

This document is the single source of truth for product direction. Implementation follows
the gate in `architecture.md`. No code changes are implied by this document alone.
