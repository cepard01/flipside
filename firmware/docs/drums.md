# Drum / backing machine

Original kick/snare/hat synthesis (no samples) playing 16-step
patterns on the **same grid** as the metronome click and the
looper quantize (`dsp/flip_tools.c`, API in `include/flip_tools.h`).
Beyond stock: the official firmware has no drums. Everything here
is emulator-proven; nothing is flashed or hardware-proven.

## Sync model

One grid, three consumers — click, looper quantize and drums can
never drift apart:

- Tempo/signature come from `flip_looper_set_tempo`, which the app
  mirrors every audio block from tap tempo / panel BPM, or MIDI
  clock when locked. Changing BPM re-grids the phase (same rule
  as the looper): a step may retrigger or skip once on the change.
- Step boundaries are `(k * beat_len) / 4` inside the bar, so four
  16ths sum to the beat exactly (no truncation drift). Swing
  delays odd 16ths by 0–50% of a step.
- Starting with looper quantize **on** arms the drums to the next
  bar boundary — the grid is already running and must not jump
  under an armed loop, so an armed loop record/play and the drums
  begin on the same sample.
- Starting with quantize **off** resets the grid phase and starts
  on step 0 immediately. If the METRO screen is up, the click
  follows the grid from then on (instead of its free-running
  phase), so click and drums agree.
- Once started, drums keep playing on every screen (like the
  looper), including NAM dedicated mode — the synth needs no
  arena, and the grid keeps running for the drums while NAM owns
  the looper buffer.
- Audio order in the app block: looper → click → guitar bypass →
  **drums** → KEYS → USB playback → master mute / pot trim. So
  bypassing the guitar chain never silences the backing, the
  looper never records the drums into a loop, and master mute
  and the volume pot govern them like everything else. Tuner
  mute silences guitar+click but not the drums.

## Patterns

8 authored velocity grids (0 rest, 1 ghost, 2 normal, 3 accent;
hat 4 = open hat), 16 steps = one 4/4 bar:

| # | Name | Feel |
|---|---|---|
| 0 | ROCK | kick 1/3(+ghost), snare 2/4, 8th hat, open hat into the bar |
| 1 | POP | syncopated kick, 16th hat |
| 2 | FUNK | ghost snares, busy kick, 16th hat |
| 3 | METAL | 8th-note kick, open hat on 1/3 |
| 4 | BALLAD | soft kick/snare, quarter hat |
| 5 | REGGAE | one drop (kick+snare on 3), offbeat hat |
| 6 | BOSSA | surdo kick, clave-ish rim, soft 16th hat |
| 7 | SHUFFLE | hat on triplet-ish 16ths (pairs with swing) |

With a signature other than 4/4 the bar holds `sig * 4` steps
and the 16-step pattern truncates (sig < 4) or cycles (sig > 4).

**Fill** (default on): the last 4 steps of every 4th bar become
a snare crescendo (hat suppressed, kick as written).

Pattern/level/swing/fill edits apply from the next step.
Stopping cuts new triggers; voice tails decay out (no click).

## Synthesis (fixed-point, no samples, no libm in the ISR)

- **Kick**: sine-shaped triangle, pitch envelope 150 → 48 Hz,
  ~200 ms amp decay, short noise click.
- **Snare**: high-passed noise + 185 Hz body tone.
- **Hat**: high-passed noise + metallic squares (6.2/8.4 kHz),
  closed ~40 ms / open ~300 ms decay, panned slightly right.
- Noise is a free-running xorshift32 with a fixed init seed, so
  host/emulator renders are deterministic and hits still differ.

Defaults: ROCK, level 70%, swing 0%, fill on, stopped.

## Controls

Panel (METRO screen): L/R selects the row — BPM / DRUMS /
LEVEL / SWING / FILL (BPM is the default, so encoder-BPM on
entry is unchanged) — encoder edits the row, PUSH taps tempo on
the BPM row and starts/stops the drums on any drum row. The
screen shows the pattern/state line and a 16-step K/S/H grid
with playhead. PARA (emulator alias only) toggles drums.

Footswitch (Chocolate Plus, assignable on CONNECT / editor):
`DRUMS` start/stop, `DRUM PAT` next pattern (appended action
IDs 21/22; old assignments are untouched).

Editor protocol: `GET_DRUM` (0x5C) / `SET_DRUM` (0x5D).
Status reply is 16 B: `[playing, armed, pattern, level, swing,
fill, step, sig, bpm u16, bar u32, pattern_count, rsvd]`.
SET payload `[subop, value u16]`: 0 toggle, 1 playing on/off,
2 pattern, 3 level, 4 swing, 5 fill, 6 bpm, 7 sig. Invalid
values return ERROR with no state change. The web editor has a
Drums section (mock mirrors the same semantics; the mock has no
grid timing, so armed starts immediately there).

## Persistence

Pattern/level/swing/fill persist in spare bank slot 93
(`"FLDR"` record, CRC32, journal-atomic like the other globals;
panel edits debounce-save 2 s, editor SETs save at once).
Playing state is runtime only — boot is always stopped, a
backing track must never start by itself. Drum config is
backup v3 kind 85 (same as looper config kind 84; absent
from the bank it backs up as the live state).

## Limits (honest)

- No count-in, no per-voice level/pan editing, no user patterns,
  no MIDI-note drum triggering, no bass/chord backing — drums
  only, 8 fixed patterns.
- MIDI clock syncs tempo only; clock start/stop does not
  start/stop the drums.
- Voice tails are cut short on stop (soft cut), and a tempo
  change re-grids the phase once (see sync model).
- Real-hardware output level/timing is UNVERIFIED (never
  flashed); levels are tuned against the emulator renders and
  the existing click/KEYS gain staging.
