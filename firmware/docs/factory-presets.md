# Factory presets + install choice

Preset set **v2** (`FLIP_FACTORY_PRESET_SET_VERSION`): 80 curated
original stock presets, in 9 categories by slot:

| Slots | Category | Intent |
|---|---|---|
| P01–P04 | ESSENTIALS | CLEAN / CRUNCH / HIGH GAIN / LEAD |
| P05–P12 | CLEAN | glass, jazz, surf, acoustic air |
| P13–P20 | BLUES | edge-of-breakup, tweed, brit bite |
| P21–P30 | ROCK | arena, lead, power chord |
| P31–P40 | METAL | thrash, tight, recto, doom, sludge |
| P41–P50 | AMBIENT | chorus/phaser/tremolo, echo, shimmer |
| P51–P60 | BASS/JAZZ/FUNK | deep pocket, funk chop, jazz box |
| P61–P70 | EXPERIMENTAL | fuzz, lo-fi, heavy leads |
| P71–P80 | FINALE | stage-ready best-of, ends on FLIPSIDE |

Voicing is intentional per category (`factory_profiles` in
`flip_app.c`): EQ, gate/comp, delay time/feedback, mod character
and wet level follow the musical job, with small position-in-block
offsets so neighbours differ. Amp/cab/drive/mod/delay/reverb models
are pinned per preset in `factory_table`; all 20 amp and all 20
built-in cab models appear. Loudness is compensated per amp/cab
family and measured by `tests/flip_preset_ui_audit_test.c` on a hot
chord: no hard clipping, peak ≤ 31000, RMS spread < 2.65×
(measured ~2.16×), no near-duplicate voicings by parameter or
spectrum distance.

Every stock preset ships **scenes A–D**: A = the preset,
B = rhythm (less drive/space), C = lead (more drive/delay, mid
push), D = contrast (cleaner + wetter, chorus). Models stay A's.
Morph side B is a distinct derived timbre per preset.

## Install choice

At install the user decides where the 80 slots come from:

- **FLIPSIDE stock** — the curated set is written to all 80 bank
  slots (scenes/morph included), overwriting stored presets.
- **My backup** — nothing is written but the choice record; the
  user restores a FLIPSIDE backup (v3, presets + NAM + IR + …) or
  imports official-stock presets via the editor library
  (`docs/official-import.md`).

The choice is asked on first boot (dialog on HOME: encoder
chooses, PUSH confirms, any nav button dismisses for the session
without eating the press) and in the editor's *Install / preset
source* section (`GET_INSTALL` 0x69 / `SET_INSTALL` 0x6A, payload
`[choice, pending, preset_set_version, stored_preset_count]`).
It persists in reserved bank slot 121 (`FLIN` record). A device
with stored presets but no record (upgrade) is pending too and is
never auto-overwritten; a failed stock seed does not record the
choice, so the next boot asks again. Safe mode and a closed bank
never ask.

Until a choice is made, empty slots fall back to the factory
voicing as before, so the pedal is playable either way.
