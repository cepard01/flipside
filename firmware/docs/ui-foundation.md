# UI foundation — faithful mockup plan, stage 0 + HOME

Pedro approved the HTML mockup (`flipside-ui-mockup`, 16 screens) and,
after rejecting the first L1 interpretation (2026-12-23), approved the
faithful plan: reproduce the mockup at 240×240 with its own measures
(1cqw = 2.4px), stage by stage, each with side-by-side frames and his
visual OK before the next stage pushes.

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
  Honest states: no BT/USB stack yet → both icons OFF (grey, slashed);
  battery channel ch9 UNVERIFIED → empty shell + `--%`, never an
  invented percent. Alerts: REC / MUTE / CLIP from real state.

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
- Info-strip shows SCENE A (morph parked, not faked as A→B %) and
  EXP — (no expression pedal yet).
- Presets stay 40 slots (chip `P01`); mockup bank is 16 — decision
  pending, topbar is identical either way.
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
6-row window over the 40 slots with CURRENT/UNSAVED tags and
saved/factory/empty subs read from the bank without loading.
MODEL lists the real DRIVE models (CLEAN/CRUNCH/HIGH GAIN);
every other block honestly lists its single model. SETTINGS
grew to 13 rows: OUTPUT/DITHER/BRIGHTNESS(stub*)/MASTER plus
real INPUT, EQ LOW/MID/HIGH, DELAY FB, REVERB DECAY, and honest
non-editable BLUETOOTH OFF / USB OFF / BATTERY --% status rows.
Semantics (mockup, parity tests updated intentionally): CHAIN
encoder moves the block row, L/R moves the parameter, PARA in
CHAIN opens MODEL (L/R there toggles block on/off, PARA cycles
block), PUSH on EQ/CAB opens MODEL (no editable param yet).
PRESETS joined the HOME cycle after STAGE (CHAIN->TUNER order
untouched); encoder scrolls, L/R pages, PUSH loads to HOME.
SYSTEM/CONNECT/MIDI/IR/FOOTSWITCH screens do not exist yet —
their honest states live in SETTINGS until those features land.

## Next stages (each gated by Pedro's visual OK)

3. PARAM/EXP/EQ (tabs, 48px value).
4. TUNER/METRO/LOOPER/SCENE/STAGE (56px note/BPM, looper ring,
   scene cards; morph labeled parked).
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
