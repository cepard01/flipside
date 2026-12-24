# UI foundation — faithful mockup plan, stage 0 + HOME

Pedro approved the HTML mockup (`flipside-ui-mockup`, 16 screens) and,
after rejecting the first L1 interpretation (2026-12-23), approved the
faithful plan: reproduce the mockup at 240×240 with its own measures
(1cqw = 2.4px), stage by stage, each with side-by-side frames and his
visual OK before the next stage pushes. (A 17th screen, NAM
dedicated mode, was appended after SYSTEM on 2026-12-24,
beyond the approved mockup; docs/nam-a2lite.md.)

## Stage 0 — foundation (this block)

- **Fonts**: Archivo 400/500/600 + IBM Plex Mono 400/500 rendered
  offline to **2bpp alpha bitmaps** (decision: 2bpp AA over 1bpp —
  faithful anti-aliasing; ~64 KB for the full set, unused sizes are
  dropped by the compiler until their stage uses them). Sizes are the
  mockup scale: 8/9/10/11/12/14/16/20/28, plus 48/56 digit/note
  subsets. Generator: `tools/gen_fonts.py` (offline only, Pillow);
  output `app/flip_fonts.h`. No heap, no runtime parsing.
  Font software is **SIL OFL 1.1**: Archivo © 2020 The Archivo Project
  Authors (Omnibus-Type); IBM Plex Mono © 2017 IBM Corp., Reserved
  Font Name "Plex". Notices live in the generated header.
- **Tokens**: exact mockup CSS values in `app/flip_ui.h`
  (`--lcd #0a0d0f`, panel `#141a1f`, line `#232b32`, ink/dim/faint,
  cyan = selection, teal = active, amber = warning; no red/orange/
  green — color only means state).
- **Primitives** (`app/flip_app.c`): 2bpp text with letter-spacing and
  UTF-8 extras (`· → ← › ‹ × − – — ° • ↑ ↓`), rounded rect fill/
  outline (r2–4), hairline, thin bar (4px, track `#1d262e`), chip,
  ON/OFF state dot, BT/USB status icons from the mockup SVG paths.
- **Status bar + topbar + hint pill** on every screen, mockup
  geometry: status 16px + hairline, topbar chip `P##` + preset name
  16px + scene tag / UNSAVED (other screens: title 14 + sub 8 +
  meta), hint pill inset 12, r4, `#171e24`, 9px, left/right groups
  with semibold keys, shown 2.6 s after input.
  Honest states: no BT stack yet → BT icon OFF (grey, slashed);
  USB icon follows the real device state (teal only when a host
  configured the endpoints);
  battery `--%` (divider unknown, never an invented percent)
  with the shell filled on the measured stock ch9 scale
  (amber/no fill in the stock red zone, teal fill above;
  gauge logic + LOW/CRITICAL/FULL percent states are real and
  simulated-ADC tested, lighting up with a verified
  calibration). Alerts: REC / MUTE / CLIP from real state.

## Stage 1 — HOME faithful (frames gated by Pedro)

Serpentine chain of tall panel blocks (label 10 semibold + model 8
mono, left edge teal = on, cyan outline+inset = selected), IN/OUT
tags, `›`/`‹` arrows, param-card between hairlines (block · param,
thin bar, value mono 14), meters (3px teal, dB, CLIP label+LED),
info-strip (BPM / scene / EXP / VOL).

Known, deliberate divergences until their stage/decision lands:

- Block labels are the **real DSP chain** GATE COMP DRIVE TONE /
  EQ CAB DLY REV. The mockup's AMP/MOD do not exist in the DSP yet;
  renaming TONE/EQ to AMP/MOD would fake models that aren't there.
  Product decision pending (Pedro): DSP grows AMP/MOD, or mockup
  labels change.
- Model shorts are honest descriptors (THRESH/LEVEL/drive model/
  B·M·T/3-BAND/FIR/DIGITAL/STEREO), not mockup model names.
- Semantics unchanged for now: encoder edits the selected parameter,
  push opens PARAM (hint says so). Mockup semantics (enc = block,
  push = model list, hold = move/EXP) land with the MODEL screen and
  long-press stage.
- Info-strip shows SCENE A (at that stage morph was parked) and
  EXP — (no expression pedal yet).
- Presets were 40 slots at this stage (chip `P01`); later expanded
  to 80 (P01-P80) in the same bank geometry.
- Other 8 screens still render body content with the legacy 5×7 font
  under the new status/topbar/hint, until their faithful stage.

## Size

Portable text measured 85,482 B with stage 0+1 (budget bumped
50 → 96 KiB in `tools/check_base.py` + `docs/architecture.md`; the
full font set adds ~28 KB more as later stages reference the big
sizes — expect one more documented bump, still far under the
397,312 B load-image gate). Data 2,124 B (font table pointers on
host; rodata on chip), budget 1,536 → 2,560 B.

## Stage A — lists (2026-12-23)

CHAIN is now the mockup block list (idx, name + model, value,
ON/OFF pill; 8 real blocks + MASTER row; DSP% omitted — per-block
load is not measured on device, never invented). PRESETS is a
6-row window over the preset slots with CURRENT/UNSAVED tags and
saved/factory/empty subs read from the bank without loading.
MODEL lists the real DRIVE models (CLEAN/CRUNCH/HIGH GAIN);
every other block honestly lists its single model. SETTINGS
grew to 13 rows: OUTPUT/DITHER/BRIGHTNESS(stub*)/MASTER plus
real INPUT, EQ LOW/MID/HIGH, DELAY FB, REVERB DECAY, and honest
non-editable BLUETOOTH OFF / USB OFF-WAIT-MIDI-AUDIO (live
state) / BATTERY --% (stock zone + raw ch9 in the sub-line) rows.
Semantics (mockup, parity tests updated intentionally): CHAIN
encoder moves the block row, L/R moves the parameter, PARA in
CHAIN opens MODEL (L/R there toggles block on/off, PARA cycles
block), PUSH on EQ/CAB opens MODEL (no editable param yet).
PRESETS joined the HOME cycle after STAGE (CHAIN->TUNER order
untouched); encoder scrolls, L/R pages, PUSH loads to HOME.
SYSTEM/CONNECT/MIDI/IR/FOOTSWITCH screens do not exist yet —
their honest states live in SETTINGS until those features land.

## Stage B — PARAM (2026-12-23)

Tabs of the block's editable parameters (cyan underline), big
48px Plex value + unit (/100 or ms), UNSAVED amber, thin bar,
range row (lo / name + curve / hi), related prev/next params in
two columns, EXP shown unassigned (no pedal yet). Header sub is
block · model. L/R moves parameter across blocks, tabs follow.
EXP/EQ screens do not exist yet: EQ bands are real settings rows
(stage A), EXP has no hardware to show.

## Stage C — TUNER/METRO/LOOPER/SCENE/STAGE (2026-12-23)

TUNER: 56px note + cyan octave, Hz, nearest string, cents scale
with needle, IN TUNE/FLAT/SHARP + MUTE + A440 chips (NO SIGNAL
honest). METRO: 56px BPM, tempo name, beat dots, TAP/4/4/CLICK
chips. LOOPER: integer-trig progress ring (amber REC, teal
play), state/time/speed center, chips. SCENE: 2x2 cards, ACTIVE
tag, morph bar (then labeled PARKED; live A/B bar with heard
% + mode since 2026-12-24, docs/morph.md). STAGE: P## 28px cyan, name 20px, NEXT preset, block
dots, VOL/BPM/SCENE/EXP meta-strip, meters. VOL overlay restyled
to the mockup panel. The legacy 5x7 font is gone: every screen
now renders in the foundation system. Dialogs/rename/long-press
(stage 5) remain.

## Next stages (each gated by Pedro's visual OK)
4. TUNER/METRO/LOOPER/SCENE/STAGE (56px note/BPM, looper ring,
   scene cards; morph bar live since 2026-12-24).
5. Dialogs: rename, save/unsaved/overwrite, overlay, toast;
   long-press wired in the app.

## Variant C — font visibility (Pedro, 2026-12-23)

Pedro rejected the first foundation frames as unreadable at native
240px (2bpp small glyphs were mostly level-1 grey: Plex 8px had 2%
full-ink pixels) and chose variant C over 1bpp: keep 2bpp AA, make
it visible. Applied locally, gated by his visual OK before push:

- Minimum 9px: every 8px call site moved to 9px; 8px tables dropped
  from `tools/gen_fonts.py`.
- Weight +100: small Archivo 500 call sites now use the 600 tables;
  block models are Archivo 600 9px (was Plex 400 8px), `HIGH GAIN`
  abbreviated `HI GAIN` to fit the 41px block. The generator now
  renders each role one weight heavier (Archivo 500/600/700,
  Plex SemiBold) on next regeneration.
- Gamma: generator thresholds lowered (level 3 from alpha 144, was
  ~213); existing bitmaps <=16px remapped 1->2, 2->3 in place.
- `faint` (#5c686f, 3.06:1) no longer used for small text — `dim`
  instead. Hairline one tone up: #232b32 -> #2e3942; status icon
  off #454f57 -> #55616b.
- No letter-spacing at <=10px (fractional tracking read as dirt).

## Alignment + weight pass (Pedro, 2026-12-23, after variant C)

Pedro: variant C reads, but "coisas nao alinhadas e fonte muito
grossa". Audit found real bugs, all fixed locally, frames re-gated:

- **Measured width != drawn width**: block labels, param-card and
  VOL were measured with tracking 0 but drawn with tracking
  10-14/16px, shifting centered text right and breaking advances.
  Tracking is now 0 at <=10px everywhere (the variant-C rule the
  code claimed but violated).
- **Meters sat ~4px high**: baseline used em-box centering with
  h=0, pushing IN/OUT into the param-card hairline. Rows are now
  12px boxes with cap-height-centered baselines; track and CLIP
  LED share the cap center. Fixed columns: label 12, track
  40..175, dB right at 183, CLIP 195, LED 223..228.
- **Cap-height baselines** (`ui_cap_baseline`) for status bar,
  topbar, blocks, param-card, meters, info-strip and hint pill:
  em-box centering put Plex ~1px low and Archivo ~1px high
  against chips, battery shell and LEDs. IN/OUT right-align to
  x=28; serpentine turn is a down chevron centered on the last
  column; teal block edge inset inside the outline.
- **Fixed grid columns**: param-card label 12..84 / bar 92..196 /
  value right 228 (bar was 106..208, asymmetric gaps); info-strip
  BPM 12 / SCENE 78 / EXP 150 / VOL right 228 (SCENE was centered
  with a -22 fudge); beat dot bottom on the baseline.
- **Weight one step down, gamma kept**: block label Archivo
  600->500 10px, model/param/info labels 600->500 9px, hint pill
  keys 600->500 and regular text 600->400 9px (regular was 600 -
  the thickest text on screen). Preset name 600->500 at the same
  16px (new ARCH500_16 table rendered from the Archivo variable
  font at wght 500, same gamma); Plex values stay 500 (number
  role). Block model text centers clear of the teal edge and
  THRESH abbreviates to THR (38px in a 41px block). Generator
  reverted to role weights so regeneration matches; visibility
  comes from the gamma levels, not +100 weight.

## AMP/MOD blocks (2026-12-23, local)

Chain now matches the approved mockup: GATE COMP DRIVE AMP /
MOD CAB DLY REV. DRIVE is a pedal (BOOST/OD/DIST/FUZZ), AMP
carries 6 models (CLEAN/CRUNCH/LEAD/BRIT/TWEED/RECTO: gain
structure + tone-stack voicing, EQ inside AMP), MOD is real
stereo DSP (CHORUS/PHASER/TREMOLO/FLANGER, rate/depth/mix in
PARAM). Factory CLEAN ships chorus on; other voicings MOD off.
Preset schema v2 (compact, same 768 B record); v1 records load
with AMP=CLEAN and MOD off (v1 EQ-enable bit not reinterpreted
as chorus). Frames: `flipside-amp-mod-frames.png` (workspace).

## CAB models, reorder, editor/MIDI (2026-12-23, local)

CAB joins MODEL with 2X12 (default, original voicing) / 1X12 /
4X12 / IR CUSTOM; HOME/CHAIN show the model name. User IR
(<=128 taps) loads via editor protocol chunks (RAM only, falls
back to 2X12 when empty). Preset schema v3; v2/v1 migrate.
CHAIN long-PUSH toggles reorder mode (MOVE tag, encoder swaps
pre-tails blocks, DLY/REV tails fixed, short PUSH done).
Editor handler (PING/GET/SET_PARAM/GET/SELECT_PRESET/IR) is
transport-agnostic; no USB/BLE stack yet. MIDI CC 7/21/22/23
and PC select are real at app layer; expression assignment
(default master) shows in PARAM, HOME EXP % after first event.
Goldens regen: CAB label, CHAIN footer, PARAM EXP name.

## USB-MIDI editor transport + UAC1 audio (2026-12-23, local)

Original chip USB device stack (composite UAC1 capture/playback
iso EP2/EP3 + MIDI-streaming bulk EP1, 1209:4653 provisional)
enumerates in the Pocket AMP emulator as "FLIPSIDE Pocket AMP";
editor SysEx (flip_proto, 7-bit packed), CC and PC reach the
app handlers and replies return over bulk IN
(`emulator/tools/flipside-usb-check.py`); UAC streaming is
proven by `flipside-usb-audio-check.py` (100% of iso frames in
the emulator model: 0 empty capture, playback fully acked). Status icon and the
SETTINGS/CONNECT/SYSTEM USB rows show the live state
(OFF/WAIT/MIDI/AUDIO); the host emulator has no cable model and
honestly stays OFF. Render throttles to 5 fps while audio
streams. Hardware UNVERIFIED (VBUS/pull-up/clock domain, PID
registration, SIE timing in ISR context).

## Global EQ screen (2026-12-23, local)

GLOBAL EQ joins the HOME cycle after PRESETS (append-only, panel
parity order untouched). Five band columns (80/250/800/2.5K/8K),
0 dB centre line, +-6 dB gridlines, dB value per band, ON/OFF
pill and a "POST-CHAIN · PRE-MASTER" placement line: this is
output/room correction, not preset state. Encoder edits gain
(0.5 dB steps, +-12 dB), L/R selects band, PUSH toggles, PARA
resets flat. DSP sits after stereo reverb, before master/soft
ceiling; flat or disabled bypasses bit-identically. Persisted
as a global record in reserved bank slot 126 (own magic/CRC;
preset schema v3 untouched, no migration); UI edits
debounce-save after 2 s, editor GET/SET_GLOBAL_EQ (0x50/0x51)
saves at once. No preset PIDs: PIDs are per-preset and
appending them would shift the v3 compact record layout.

## Setlist screen (2026-12-23, local)

SETLIST joins the HOME cycle after GLOBAL EQ. Ordered list of
up to 32 preset entries (default P01..P04), 6-row window like
PRESETS, ACTIVE marks the live position, CURRENT the loaded
preset when the list is not driving. Encoder scrolls, L/R
reorders, PARA appends the current preset, long PUSH removes,
PUSH plays the entry and lands on STAGE. While active,
HOME/STAGE L/R and PARA step through the list (wrapping);
STAGE NEXT and the HOME/STAGE meta show the setlist next entry
and SET n/N. Manual preset loads (numeric nav, PRESETS, MIDI
PC, editor SELECT) clear active; the unsaved-edit dialog
guards setlist steps and Cancel keeps the position. Persisted
in reserved bank slot 127 (own magic/CRC; preset schema
untouched); active is runtime only, boot inactive. Editor
GET/SET_SETLIST (0x52/0x53) and SETLIST_STEP (0x54).

## 20 amps / 20 cabs + 80 factory presets (2026-12-23, local)

AMP MODEL lists 20 original voicings and CAB MODEL 20 built-in
voicings + IR CUSTOM (21); both scroll in a 5-row window that
follows the encoder selection, with an `n/20` (amp) / `n/21`
(cab) position readout in the summary line. Legacy model IDs
never renumber (amp 0..5, cab 0..3 with IR at 3), so stored
presets and editor values keep their meaning; schema stays v3.
PRESETS shows a factory name for every empty slot: P01..P04
keep CLEAN/CRUNCH/HIGH GAIN/LEAD, P05..P80 are generated
varied original factory presets (unique names, all amp/cab
models covered). Goldens regen: preset4-glasslake, presets.
