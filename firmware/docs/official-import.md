# Official-stock preset import + backup v3 (editor)

Status: editor-side only (`editor/flipside-editor.html`), clean-room
original code. Nothing here flashes firmware; converted presets enter
the editor library and reach a pedal only through the normal
`SET_PRESET` write when the user applies an entry.

## Attribution

Format facts — the `pocket-amp-upgrader/presets@1|@2|@3` format ids,
the six stock blocks (FX/AMP/MOD/DLY/REV/CAB), model names as input
keys, knob/EQ ranges — come from the public Pocket AMP Tools
documentation/repository (GPL-3.0). No code was copied, and no stock
assets or stock preset names are used as FLIPSIDE voicings: model
names appear only to parse the input file, and every mapping below is
an original FLIPSIDE approximation. Conversion is **not** an exact
clone and the UI/warnings say so.

## Accepted inputs (library import)

- `@3` / `@2` backup JSON: 80 plain-field presets
  `{volume, chain, blocks|fx/amp/mod/dly/rev/cab, eq, details?}`.
  A block is `{on, model, knobs}` with knobs as a positional array of
  6 or a named object (aliases like `fb`, `thresh`, `low_cut` are
  accepted); `model` is an index or a name. Per-preset `eq` is
  `{on, position, bands[5]}` with bands in −6..6.
- `@1` backup JSON: presets as base64 raw 92 B records, plus a global
  EQ entry. The raw layout the decoder assumes is documented in the
  editor source (`stockRawPreset`): volume, 6 chain codes, six
  `[on, model, knob0..5]` blocks, EQ `[on, position, 5 signed
  bands]`, reserved/optional name. This layout is **best-effort and
  unverified against a real @1 file** (no sample was available); the
  import warns about it and converted presets should be checked by
  ear. If a real file decodes wrong, only that one function changes.
- A single-preset JSON object with the same plain fields, optionally
  with `details {name, tags, rating}`.

Each converted preset becomes a FLIPSIDE preset record
(`buildPresetRecord`) and a library entry: name from `details.name`
else `Pxx STOCK`, tags `stock` + `imported` + details tags,
favorite when `rating >= 4`, and `meta.stock` provenance
(format/index/rating/approximate). Invalid presets are skipped with
a logged reason; unknown model indices clamp to a generic voicing
with a warning. The stock **global EQ is never overwritten** and is
not imported — a warning says to set FLIPSIDE global EQ separately.

## Mapping (approximate, by design)

| Stock | FLIPSIDE |
|---|---|
| FX NoiseGate / AI gate | GATE enable, threshold knob → gate |
| FX Compress | COMP enable, sustain → comp |
| FX Boost / MW-808 / drives | DRIVE enable, model BOOST/OD/DIST/FUZZ/TAPE BST/TREBLE/PREAMP by name, gain → drive, tone blended into treble |
| AMP index category clean/od/ds/bass (or name keywords) | amp model from that family; gain folded into input gain (no amp-gain PID), bass/mid/treble direct, level blended with preset volume into master, presence blended into EQ high. Bass amps get a warm guitar voicing + warning |
| MOD Chorus/Phaser/Tremolo/Flanger/Vibrato | same-name models, rate/depth/mix direct |
| MOD Univibe / Autofilter | ROTARY / AUTO-WAH approximations + warning |
| DLY Analog/Duck/Dtape/Dual/Lofi | ANALOG/DUCKING/TAPE/DUAL/MODULATED; time knob 0–100 → 30–900 ms **log scale** (`30·30^(k/100)`), feedback clamped to 95, mix direct |
| REV Room/Hall/Swell/Spring/Shimmer/Cloud | same-name models, decay/mix direct |
| CAB index category guitar/bass | cab model from that family; low/high-cut knobs → EQ low/high approximation, blended with preset EQ |
| Per-preset EQ bands −6..6 | `eq_low/mid/high` around centre 50 (`50 + band·6`, outer bands averaged); EQ position has no equivalent + warning |
| Chain order | FX expands to GATE,COMP,DRIVE in place; other blocks keep stock order; DLY/REV tails stay fixed last (warning when stock puts them mid-chain) |

## Backup v3 (editor client)

124 records: kinds 0–79 presets, 80 global EQ, 81 setlist,
82 footswitch, 83 user IR, 84 looper config, 85 drums, 86 keys,
87 NAM library meta, 88–123 NAM capture parts (6 captures × 6 parts,
labelled `NAM CAP c PART p`). `serializeBackup` writes version 3
(version 2 on request); `parseBackup` accepts v2 (kinds capped at 83)
and v3. `backupAll` requests a v3 manifest `[0,3]` and falls back to
an explicit v2 manifest `[0,2]`/84 when the device replies v2;
info/chunk requests carry the session version as a trailing byte, and
restore uses begin/append subops 6/7 for v3, 4/5 for v2. The mock
device implements v3 manifest/info/chunk/restore storing all 124 raw
records (config kinds present by default, NAM meta/parts present only
for stored captures; `MockDevice({backupVersion:2})` simulates an older
device for the fallback test).

Honest exclusions, stated in the UI and file note: **loop audio**
(download it as `.flloop`) and **BLE bonds** (re-pair after restore)
are not in the backup. Firmware-side v3 handling is separate work;
until it lands, a real pedal answering v2 simply gets the v2 path.
