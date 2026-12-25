# Pedalboard mode

A stompbox view of the chain, like a real pedalboard / Guitar
Rig rack: 16 pedals on the 240x240 screen, each one a block
that already exists. Implemented 2026-12-25
(`include/flip_pedalboard.h`, app wiring in `app/flip_app.c`).

## What the 16 pedals are

| Slot (default) | Pedal | Stomp flips |
|---|---|---|
| 1-8 | GATE COMP DRIVE AMP MOD CAB DLY REV | main-chain enable bits |
| 9 | PITCH | harmonizer on/off |
| 10 | SPLIT B | parallel path B off <-> MIX |
| 11-15 | GATE B, COMP B, DRIVE2, EQ B, MOD B | split/16 duplicate blocks |
| 16 | AUTO | automation LFO on/off |

This is an assignment/presentation layer, **not new DSP**.
There is exactly one instance of each target (the layout is a
permutation, validated whole): a second delay/reverb/cab-FIR
does not fit POOL twice (docs/split16.md), so the board never
fakes one. PARA cycles the pedal's existing model set (drive
7, amp 20, mod 13, cab 21, delay 9, reverb 8, pitch interval,
split amp, drive2, lite MOD B tremolo/phaser/wah).

Stomping edits the active scene (morph side A) and marks the
preset dirty, exactly like MODEL L/R toggle; preset/scene/
morph recall therefore sets the LEDs. LEDs render the heard
morph-live params: teal = on and audible, amber = armed but
split path B off, dark = off. Turning a split extra on also
opens path B (MIX) when it was off, so a stomp is never a
dead LED. EQ B stomps flat <-> +15 mid; MOD B stomps
off <-> TREMOLO.

## Controls

- CHAIN screen: hold PARA (VOL-/+ chord on the pedal) toggles
  CHAIN <-> PEDALBOARD; HOME returns to CHAIN. The HOME cycle
  order is unchanged.
- Encoder selects a pedal (4x4 serpentine signal flow),
  PUSH stomps, PARA cycles model, L/R swaps the pedal with
  its neighbour, long PUSH assigns it to the next footswitch
  in rotation A->B->C->D, LEFT+RIGHT saves the preset.
- Footswitch actions (append-only IDs 35-39): STOMP A/B/C/D
  stomp the pedal assigned to that switch from any screen;
  BOARD toggles the screen. Default assignments: A=DRIVE,
  B=MOD, C=DLY, D=REV. Assignments follow the pedal when it
  moves slots.

## Persistence and editor

The layout is global player state (a real board does not
rearrange itself per preset): bank slot 122, record
`"FLPB" v1 | slot_target[16] | fs_slot[4] | crc32`, debounced
save like global EQ/setlist, editor SET saves at once.
Absent/corrupt/invalid (duplicate target, bad slot) falls
back to the default board whole, never partially. It is not
in backup v3: the 124-kind count is frozen for shipped
editors and the layout is seconds to recreate.

Editor protocol `GET/SET_PEDALBOARD` (0x6B/0x6C): GET ->
`[slot_target[16], fs_slot[4], on_mask u16, audible_mask u16,
model_id[16]]` (40 B); SET `[subop, a, b]` = layout (20 B
config follows), stomp, assign FS, swap, cycle model, show
board. The web editor has a Pedalboard section (click =
stomp, Shift+click = model, Alt+click = swap left, FS A-D
selectors) with a mock device implementing the same rules.

## RAM / POOL cost

- Config: 20 B static (`flip_pedalboard_t`, static-asserted)
  + 1 B cursor in `ui_stub` + save-debounce state. No POOL,
  no audio state, no new framebuffer (the 240x240 RGB565
  frame already exists), no per-preset storage.
- Text: one render function + pure-logic header inlined into
  the app; measured delta in the commit message / test
  evidence. The portable-text gate (`tools/check_base.py`)
  was already over budget before this block (399,401 B vs
  393,216 B, plus a pre-existing `flip_nam.c` FLIP_POOL
  reproducible-build failure) — not silently bumped here.

## Tests

`tests/flip_bank_app_test.c` pedalboard section: permutation
validation, swap-follows-footswitch, 240x240 geometry, every
target stomps on/off audibly, model cycling wraps, app
stomp/assign/swap persist across reboot (slot 122), editor
GET/SET + invalid-layout rejection, panel entry/stomp/model/
swap/assign, and switching stress (20,000 double-stomps +
footswitch stomps + audio blocks, layout stays valid, double
stomp is its own inverse). Editor mock loopback in
`editor/tests/editor.test.mjs`.
