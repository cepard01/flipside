# Factory presets + install choice

Preset set **v3** (`FLIP_FACTORY_PRESET_SET_VERSION`): 80 named,
live-ready original stock presets. The first twelve are the church/show
core (clean opening, dotted-eighth worship delay at 375 ms = dotted
eighth at 120 BPM, praise drive, celebration, glory lead, ambient pad);
the rest cover blues/rock/metal/ambient/bass-jazz-funk/experimental/show.
Every preset ships scenes A-D (A preset, B rhythm, C lead, D contrast)
and a distinct morph side B. Names show on HOME/STAGE/PRESETS, in the
editor and in backup records. The default setlist is an example live arc:
SUNDAY CLEAN -> DOTTED GRACE -> PRAISE DRIVE -> AMBIENT PAD ->
CELEBRATION -> GLORY LEAD -> ARENA ROCK -> FLIPSIDE LIVE (user-editable).

## LIVE (P01-P04)

- P01 SUNDAY CLEAN
- P02 PRAISE DRIVE
- P03 CELEBRATION
- P04 GLORY LEAD

## WORSHIP (P05-P12)

- P05 DOTTED GRACE
- P06 WARM HYMN
- P07 QUIET PRAYER
- P08 SURF BREAK
- P09 ACOUSTIC LIVE
- P10 PORCH LIGHT
- P11 SHOW CLEAN
- P12 AMBIENT PAD

## BLUES (P13-P20)

- P13 EDGE OF TOWN
- P14 BLUES PORCH
- P15 SWAMP GRIT
- P16 TWEED SMOKE
- P17 CRUNCH TIME
- P18 BRIT BITE
- P19 STACK ATTACK
- P20 GARAGE DOOR

## ROCK (P21-P30)

- P21 ARENA ROCK
- P22 LEAD SINGER
- P23 SOLO FLIGHT
- P24 BRIT LEAD
- P25 CRUNCH LEAD
- P26 POWER CHORD
- P27 HIGHWAY DRIVE
- P28 STADIUM
- P29 FLYING SOLO
- P30 ROCK BOTTOM

## METAL (P31-P40)

- P31 THRASH CAN
- P32 TIGHT ROPE
- P33 RECTO RIOT
- P34 DOOM BELLS
- P35 SLUDGE POND
- P36 CORE BREAKER
- P37 SCOOPED
- P38 SUB DROP
- P39 RIFF MACHINE
- P40 WALL OF FUZZ

## AMBIENT (P41-P50)

- P41 CLOUD CHORUS
- P42 PHASE MOON
- P43 TREMOLO BAY
- P44 FLANGE RIVER
- P45 ECHO CANYON
- P46 TAPE GHOST
- P47 GLASS ECHO
- P48 SLOW SWELL
- P49 SPRING TANK
- P50 DREAM POP

## BASS/JAZZ/FUNK (P51-P60)

- P51 DEEP POCKET
- P52 BASS CAB
- P53 SUB BASS
- P54 FUNK CHOP
- P55 JAZZ BOX
- P56 ACOUSTIC WARM
- P57 NYLON TOUCH
- P58 PICKIN PORCH
- P59 CHICKEN PICK
- P60 LOW RIDER

## EXPERIMENTAL (P61-P70)

- P61 FUZZ BOX
- P62 BROKEN RADIO
- P63 LO FI LOOP
- P64 DOOM ROOM
- P65 SLUDGE HAMMER
- P66 THRASH LEAD
- P67 TIGHT SOLO
- P68 RECTO LEAD
- P69 SOLO BURN
- P70 STACK BURN

## SHOW (P71-P80)

- P71 FIRST LIGHT
- P72 LAST TRAIN
- P73 BLUE HOUR
- P74 GOLDEN HOUR
- P75 MIDNIGHT RIFF
- P76 HEAVY WEATHER
- P77 CLEAR SKY
- P78 ROUGH EDGE
- P79 FINAL SOLO
- P80 FLIPSIDE LIVE

Voicing is intentional per category (`factory_profiles` in
`flip_app.c`); all 20 amp and 20 built-in cab models appear. Loudness is
compensated per amp/cab family and measured by
`tests/flip_preset_ui_audit_test.c`: no hard clipping on a hot chord,
no near-duplicate voicings.

## Install choice

At install the user decides: **FLIPSIDE stock** writes this set to all
80 slots, or **My backup** leaves slots untouched for a backup restore /
official-stock import via the editor (`docs/official-import.md`). The
choice is asked on first boot and in the editor, persists in bank slot
121, and never auto-overwrites stored presets on upgrade.
