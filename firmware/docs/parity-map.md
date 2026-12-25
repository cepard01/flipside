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
**hardware** (needs chip bring-up to prove). Audited 2026-12-24
against local HEAD (duplicate merge rows removed; the
kept row is the newer/more complete one).

| Stock capability | FLIPSIDE base status | Notes / budget |
|---|---|---|
| 80 presets, banks | done (emulator/host) | Preset schema v3 (v2/v1 load/migrate) + 128-slot journal bank wired into the app (boot/navigation load, explicit LEFT+RIGHT save in CHAIN, factory fallback, power-loss atomic). 80 user slots exposed (P01..P80, wrap both ways, only current preset resident); all 80 slots have original factory presets (P01..P04 the original CLEAN/CRUNCH/HIGH GAIN/LEAD, P05..P80 generated varied, unique names, covering all 20 amp and 20 built-in cab models, never the user IR), so an empty/corrupt slot falls back to its factory preset and a saved record always wins. Geometry unchanged: presets 0..79, spare 80..122, user IR 123, BLE bonds 124, footswitch 125, global EQ 126, setlist 127 in `[0x65000,0xA5000)`; one half holds 160 records, so 84 live records keep 76 appends between GCs. A 40-preset bank opens unchanged (migration = same format/slots, P41..P80 empty). Bank region UNVERIFIED on hardware (loader must preserve it). |
| 8 blocks (GATE/COMP/DRIVE/AMP/MOD/CAB/DLY/REV), reorderable | base-ready (pre-tails) | Slot graph executes preset order; CHAIN long-PUSH move mode swaps pre-tails blocks (encoder), DLY/REV fixed tails bus so ambience never cuts. Order persists in schema v3. Only the six pre-tails blocks reorder; MASTER is a CHAIN row, not a block. |
| 20 amp models | done (emulator/host) | 20 original AMP voicings (CLEAN/CRUNCH/LEAD/BRIT/TWEED/RECTO legacy IDs 0..5 unchanged + CHIME/WARM/JAZZ/SURF/EDGE/BLUES/STACK/GRIT/SLUDGE/THRASH/TIGHT/DOOM/SOLO/ACOUSTIC appended 6..19) + DRIVE BOOST/OD/DIST/FUZZ; table-driven gain/bias/post-LP/level + tone-stack centres/offsets in Q21 chain, generic names, stock models not cloned. MODEL list scrolls (5-row window + n/20). Schema v3 unchanged (same u8 field, wider range; old firmware clamps). |
| 20 cab sims + user IR loading | done (emulator/host) | 20 original built-in CAB FIR voicings (2X12/1X12/4X12 legacy IDs 0..2 + 1X10/2X10/4X10/1X15/2X15/OPEN/CLOSED/VINTAGE/MODERN/BRIGHT/DARK/SCOOP/MID/SMALL 1X8/SUB/AIR appended 4..20; IR CUSTOM stays ID 3, 21 selectable) with per-model high-pass, body-resonance peak (bypassed/bit-identical for legacy rows), presence peak and FIR cutoff; + IR CUSTOM: user short IR <=256 taps int16 Q15, gain-staged, loaded via editor IR chunks over USB-MIDI or BLE-MIDI SysEx, persisted in spare bank slot 123 (CRC record, power-cut atomic, boot reload, backup kind 83; IR model with none loaded uses a neutral guard voicing, not a 2X12 clone; pairwise amp/cab distinctness is host-tested: min gain-normalized difference 8.8% over a 1 s probe, legacy amp 0..5 / cab 0..2 bit-unchanged). |
| FX (gate/comp/drive), MOD, DLY, REV | done (emulator/host) | Gate/comp/drive/amp/mod 13 (chorus/phaser/tremolo/flanger/vibrato/rotary/auto-wah/doubler/obi wah + appended SFX ring mod/bitcrusher/slicer/lo-fi radio, IDs 9..12, docs/openpocket-gap-map.md)/cab 64-tap FIR/delay 9 (digital/analog/tape/ping-pong/ducking/dotted/dual/reverse/modulated, 30..900 ms — 2 s investigated, +97,060 B does not fit POOL headroom)/reverb 8 (hall/room/plate/spring/swell/shimmer/cloud/drip) in Q21; drive/amp saturation 2x-oversampled (alias -6..-14 dB vs 1x, docs/dsp-quality.md). Legacy model IDs unchanged, schema v3. |
| Global 5-band EQ | done (emulator/host) | Output correction post-reverb/pre-master (80/250/800/2.5K/8K, +-12 dB in 0.5 dB steps), GLOBAL EQ screen in HOME cycle, persisted as global record in reserved bank slot 126 (preset schema untouched), editor GET/SET_GLOBAL_EQ. Flat/disabled bypasses bit-identically. UI edits debounce-save 2 s, editor SET saves at once; backup record kind 80 (v1 kind 40). |
| Setlist | done (emulator/host) | Ordered list up to 32 entries, SETLIST screen (reorder/append/remove/play), HOME/STAGE next/prev in list with STAGE NEXT + SET n/N, unsaved-dialog guard on panel/footswitch steps (editor STEP discards unsaved edits), manual preset load clears active, absent/corrupt defaults P01..P04, persisted slot 127, editor GET/SET_SETLIST + STEP, footswitch setlist -/+, backup record 81 (v1 kind 41). Boot inactive. |
| Tap tempo / MIDI clock | done (host) | Tap (METRO PUSH, footswitch TAP TEMPO, flip_app_tap_tempo) sets delay_ms + metronome BPM together; MIDI clock 0xF8 (24 PPQN, USB CIN 0x0F + BLE realtime incl. inside SysEx) syncs both after a full measured beat (250-1500 ms), start/continue/stop handled, >2 s silence or a tap unlocks (tempo kept). Delay is quarter-note, clamped 30-900 ms. |
| Preset spillover / gapless | done (host, measured) | flip_fx_preset_switch (preset load + scene select): old delay/reverb tails spill 3 s on silence input at old mix/feedback/time when the new preset disables them (final 0.25 s fade); still-enabled tails keep running under smoothed mix. Master/delay-mix/reverb-mix one-pole smoothed (~128 samples); 512-sample output crossfade from the frozen pre-switch sample. Measured in flip_test: tail peak after switch-to-off 35 -> 4151, switch sample-delta 1661 -> 131 (steady 93). Single delay line: a delay-time change still retimes repeats. |
| Tuner | base-ready | Autocorrelation pitch 65-1200 Hz on dry input (`dsp/flip_tools.c`), analysis in main loop (ISR only captures), note/cents/Hz on screen, PUSH mute. Host-pinned 82/110/196/440/452 Hz; chip-path realtime via `emulator/tools/tools-check.py`. |
| Looper | done (host/emulator), beyond stock | Block 2 (docs/looper.md): HI 3 s / LONG 6 s / XL 12 s mono mu-law decimation modes in the 132,354 B POOL arena (NAM claims it in dedicated mode, loop lost), quantize OFF/BEAT/BAR to the shared metronome grid (armed rec/play/close/overdub, snap on forced close, click never recorded), ping-pong undo/redo of the last overdub layer up to half-arena loops (longer loops honestly no-undo), varispeed/reverse, config+metadata persisted slot 92, loop audio as editor .flloop file via LOOP_CHUNK (flash journal cannot hold it), LOOP UNDO/REDO/STOP footswitch actions. Host sample-exact tests + chip-path realtime looper-check.py; hardware UNVERIFIED. |
| Drum/backing machine | done (host/emulator), beyond stock | 8 authored 16-step patterns (ROCK/POP/FUNK/METAL/BALLAD/REGGAE/BOSSA/SHUFFLE), original fixed-point kick/snare/hat synth, shared metronome/looper-quantize grid (armed start on the bar with quantize, click follows grid while drums run, tap/MIDI-clock tempo), swing, 4th-bar fill, METRO screen rows + step grid, DRUMS/DRUM PAT footswitch actions, editor GET/SET_DRUM, config persisted slot 93 (boot stopped). Host sample-exact tests (tests/flip_drum_test.c) + chip-path drum check; hardware UNVERIFIED (docs/drums.md). |
| Pitch/harmonizer | done (host/emulator), beyond stock | Monophonic dual-tap fractional-delay shifter (original fixed-point DSP, 4 KiB ring, ~16 ms wet latency, dry undelayed, off = bit-identical), pre-chain parallel mix, OCT/FIFTH/THIRD intervals, diatonic thirds in key/scale via the tuner detector (off-screen capture, ~70 ms worst-case third switch, dropout holds interval, chords not separated), PITCH screen in HOME cycle, PIDs 26..30 + editor section, CC25 mix / CC26 on-off, PITCH/PITCH MODE footswitch actions, morph follows MOD block, persisted per preset/scene/side-B in record "PH" extension (schema v3 frozen, pre-pitch records load defaults). Host spectral tests (tests/flip_pitch_test.c) + app/editor/chip checks; hardware UNVERIFIED (docs/pitch.md). |
| Metronome | base-ready | Click audio in ISR (accent beat 1, 40-240 BPM, tap tempo), beat indicator from audio counter; same tools-check. |
| Bluetooth audio (backing track) | research | BLE radio stack UNVERIFIED on AC791N; BLE-MIDI packet decoder done (virtual peer), no advertising/pairing faked. SBC frame layer + unpack stage done (`flip_bt_audio`: header/length/CRC-8 pinned on real encoder vectors, join bits/scale factors/audio bit range extracted; docs/sbc-decoder-research.md); experimental SBC-shaped PCM pipeline (`flip_sbc_synth`/`flip_sbc_decode`: derived-prototype polyphase filterbank + own allocation/dequant/joint conventions, own-encoder roundtrip + A2DP->PCM sink proven in tests) -- NOT spec-exact, real SBC audio UNVERIFIED, no transport; stock trace shows no classic-BT/audio register activity past the BLE ISR ack words, so the stock BT-audio path itself is UNVERIFIED. Backing-track audio not promised until radio + CPU measured. |
| KEYS synth (FLIPSIDE extra) | done (host/USB/virtual BLE), beyond stock | Expanded 2026-12-24: 16-voice FM synth, 14 timbres (EP tine/soft, DX bell, organ, pad, strings, bass, pluck, lead, GRAND, UPRIGHT, MARIMBA, FLUTE, CHOIR), SINGLE/SPLIT/LAYER routing with split note + balance, tempo-synced arpeggiator (UP/DOWN/UP-DN/RAND/PLAYED, 1/4-1/32, gate, 1-3 octaves; free-running grid, not phase-locked to drums), KEYS screen, dedicated auto-enter mode on MIDI controller detection (guitar chain off), editor GET/SET_KEYS, CC27/CC28, KEYS ARP/TIMBRE footswitch actions, config persisted slot 94; sustain/bend, notes via BLE-MIDI decoder + USB-MIDI; radio transport still UNVERIFIED (docs/keys.md). |
| Automation LFO/envelope (FLIPSIDE extra) | done (host/emulator), beyond stock | Per-preset assignable modulation: LFO (sine/tri/square/saw/random S&H, free 0.05-12 Hz or FREE/2BAR/1BAR/1/2/1/4/1/8/1/16 sync at app tempo, bipolar depth) + input peak-envelope follower (attack/release/sens, signed depth incl. ducking), each targeting any continuous/morphable PID <31; offsets apply live to the morph-live set at audio-block control rate, stored A/B/scenes never overwritten, same-target offsets sum, disabling restores base. AUTO screen (21st), PIDs 31..42 + editor section, AUTO LFO/ENV footswitch actions, persisted per preset/scene/side-B in record "AU" extension (schema v3 frozen, pre-AU records load defaults). Hardware UNVERIFIED (docs/automation.md). |
| NAM A2-Lite dedicated mode | done (host/emulator), beyond stock | Released 2026-12-24 (docs/nam-a2lite.md): original fixed-point inference (1,731 MAC/sample, Q11 activations, per-group exponent weights), .nam A2-Lite subset loader in editor + tools/nam_convert.py (plain WaveNet leaf or SlimmableContainer Lite leaf; A2-Full/LSTM/Sequential rejected), FNM1 binary upload via NAM_CHUNK/COMMIT to a 6-capture library (slots 80..91 + 96..119, meta 120, 1 active in RAM, select/clear/next via SET_NAM subops 8-10 + GET_NAM_LIB + editor list + NAM-screen PARA; legacy A/B sets migrate as captures 0/1, cleared model stays cleared; replace is in-place, power loss can lose that capture, detected by CRC), NAM screen, synthetic test model. Dedicated/in-chain-lite modes; history overlays the looper arena. 15 captures/native 48 kHz proven infeasible (storage/RAM/CPU, docs/nam-a2lite.md). 48 kHz model at 44,118 Hz device rate (no resampler, ~8% time-constant shift). Hardware UNVERIFIED (not flashed); real-capture quality unmeasured. |
| USB editor / BLE app control | USB done (emulator), BLE stack+crypto+scheduler done (loopback), RF UNVERIFIED | Protocol + handler: PING, GET/SET_PARAM, GET_PRESET, SET_PRESET (chunked whole-record write to a user slot, CRC+schema validated before the journal append), SELECT_PRESET, IR chunk/commit (persisted to spare bank slot 123, CRC record, power-cut atomic, boot reload, clear tombstone), GLOBAL_EQ, SETLIST+STEP, FOOTSWITCH, BACKUP/RESTORE (v3, 124 records incl. NAM library; v1/v2 readable). USB-MIDI real on chip path (bulk EP1, SysEx packed; enumeration+round-trip in emulator, hardware UNVERIFIED, VID/PID provisional). BLE-MIDI decoder dispatches CC/PC/notes/editor SysEx, TX <=20 B; portable LL/L2CAP/SMP + ATT/GATT + original AES-128/CCM/c1/s1 crypto + radio HAL/connection-event scheduler loopback-proven central<->peripheral (advertise/connect/pair/encrypt/CC/PC/editor notify, fault injection; docs/ble-radio-hal.md), AC791N RF still UNVERIFIED (HAL stub refuses TX), bonding slot 124, LL control incl. DLE/PHY(1M)/CSA#2, LE Secure Connections Just Works offered by default in the app (f4/f5/f6 pinned to Core Spec Part H Appendix D D.2/D.3/D.4 on 2026-12-24, fixing f5 salt/counters/address order; legacy fallback for peers without the SC bit; no real peer paired yet); endpoint+GATT+bond journal wired into app/chip path (flip_ble_app, block G SC pairing + bonded reconnect), CONNECT shows real state (RF UNVERIF on chip, no RNG wired yet). |
| Chocolate Plus footswitch | done (loopback peer) | CC20-23 assignable actions + expression CC11, persisted slot 125, CONNECT screen + editor; encrypted CC20/CC21 over the app BLE endpoint proven via host loopback (block G), RF UNVERIFIED on chip. Block L: per-switch hold actions (600 ms, tap deferred to short release only when a hold is assigned; no-hold keeps press-fire) + TAP TEMPO action, CONNECT HOLD A-D rows. |
| USB audio / OTG recording | done (emulator), hardware UNVERIFIED | Composite UAC1: capture IF1 alt1 iso IN EP2 (processed stereo tap), playback IF2 alt1 iso OUT EP3 (mixes pre-mute/pot), fixed 44.1 kHz 16-bit, no rate control; rings + drift over/underrun counters, EP service from audio ISR + main poll + LCD rows, render 5 fps while streaming. Emulator data probe: 100% frames delivered (7420 capture packets, 0 empty; playback 7419/7419 acked) after per-DSP-block ISR iso service + 1 ms main-poll cadence (continuous polling held the SIE against the ISR: ~86% before), host sine peak in capture. OTG/host: research + portable model done, enablement GATED (block H, docs/usb-host.md): facts gate (ID pin/VBUS drive+budget/host SIE register map all UNVERIFIED; JieLi window remaps classic MUSB map so host regs cannot be assumed; Pendel BSP host is beta/opt-in/loader-forced-off per RE notes), descriptor parser (truncation-proof), virtual-bus enumeration with VBUS budget refusal, MIDI bulk poll/send; CONNECT USB HOST row reads GATED. No chip host code until emulator register trace + board facts. |
| Expression pedal | done (MIDI transport) | CC11 default (configurable, not 20-23), assignment any PID persisted with footswitch config (slot 125 record v2, v1 loads). Calibration UI (block L): CONNECT EXP CAL captures heel/toe raw CC (span >= 8 or rejected), EXP CURVE LINEAR/SOFT/EXP, mapping clamps outside the span; editor GET/SET_FOOTSWITCH 19 B (legacy 7/15 B SET keeps morph/cal/hold); expression target may be morph (sentinel, not a PID). Physical pedal not owned yet. |
| A<->B morph (FLIPSIDE differentiator) | done (host/emulator), beyond stock | Released 2026-12-24 (docs/morph.md): side A = active scene, side B = preset fx_b (factory B distinct per preset, capture B), permille interpolation of morphable params with discrete models/enabled switching at midpoint, smoothed live DSP set (stored A/B untouched), encoder/expression-assign/CC24/footswitch ramp+hold+auto (tempo-synced), editor GET/SET_MORPH, settings in footswitch record v3. Hardware UNVERIFIED (not flashed). |
| Scenes/snapshots | done (host/emulator) | A-D parameter snapshots inside the preset record: A is the base (schema fx), first select of an empty scene clones the live sound, edits belong to the active scene and persist on save, switching preserves delay/reverb tails, active scene is runtime only (load starts on A). Panel SCENE screen (L/R/PUSH apply, PARA snapshot into next), footswitch SCENE_A-D actions (C/D appended IDs), side B is the morph target (docs/morph.md); scene/preset load resets morph to A. |
| Backup/restore | done (editor+firmware, emulator/host) | Backup v3: 124 records — 80 presets, global EQ, setlist, footswitch/morph, user IR, looper/drums/KEYS config, NAM meta + all 6 captures (36 part records) — chunked over USB/BLE-MIDI SysEx, per-record CRC + format validation before write, journal-atomic per record, v1/v2 backups still readable/restorable, editor falls back to v2 on old firmware. Excluded honestly: loop audio (editor .flloop), BLE bonds, boot/safe-mode record. Absence never erases (no tombstone); NAM clear travels as stored tombstone/meta. Per-record atomicity only: a partial NAM restore can leave a torn capture set that fails load safely (docs/connect-backup.md). |
| Official preset import | done (editor, approximate) | Editor imports Pocket AMP Tools backup JSON (@1 raw, @2/@3 plain fields, single-preset) — the readable backup a stock user can make before flashing — converting all 80 presets into the FLIPSIDE library with documented approximate model/knob/EQ/chain mapping and per-preset warnings (docs/official-import.md). Not a clone: stock amp/cab voicings, AMX captures and 20 replaceable AMP/CAB slots do not transfer; user .nam/IR source files import through their own paths. M-EFCS share-file format itself is undocumented, so that file is not parsed. |
| CONNECT / SYSTEM screens | done (emulator/host) | After SETLIST in HOME cycle. CONNECT: real BLE endpoint state (RF UNVERIF/ADVERTISE/CONNECTED/ENCRYPTED, bonds/CSA/PHY/DLE), footswitch/expression assignment, USB state, BLE stats. SYSTEM: build hash, bank journal, battery --%, flash LOCKED. |
| Battery / power states | logic done, channel + stock scale traced, divider UNVERIFIED | Gauge (EMA, percent, LOW/CRITICAL/FULL hysteresis, invalid-sample drop) + UI states proven with simulated ADC/calibration in host tests; stock ch9 scale measured black-box (1690 vs pot 1688/4 s, ch15=114; icon red <550, fill 4/18 at 550, 13/18 at 600, full >=625, ch15-invariant; battery-scale-check.py), so shipped UI fills the shell on that scale with --% + raw ch9 count, never a faked percent. Power model (block H, docs/power.md): charging inferred from USB presence + ch9 trend (EXT POWER/CHARGING/CHARGED/DISCHARGING, dumb-charger inferred flag, never claimed from host alone), idle dim 90 s / sleep 10 min (firmware state: mute+blank+wake-poll, no chip sleep register claimed; activity/streaming/editor inhibit, wake press consumed), low-battery (RED zone or verified LOW/CRITICAL, 10 s confirm) dirty-preset save once per episode + 1/min re-save, verified CRITICAL without ext power saves then sleeps, pre-sleep save handshake with retry budget. SYSTEM POWER row, status-bar LOW/CHG alerts. Flash LOCKED. |
| Firmware update (.fwsc) | research + OTA staging simulation | Packager + verifier + NOR simulation + dry-run flash planner (`tools/flash_plan.py`, writes nothing, refuses unsafe plans) + vendor-shape dry-run; two-stage OTA staging simulation end to end on the NOR model (block H: loader staged to [0xB8000,0xBD000) head-last, UPDATA_PARM record at 0xBCF00, boot decision app/loader/recovery, loader installs app sectors only with equal-sector skip + resume, head/bank/BTIF/OTP/USR/key_mac preserved, bank overlap refused, power-cut matrix at every mutating op: old app intact / loader resume / completed new app, never torn). Loader bytes are synthetic model input, container not vendor UFW, chip emulator has no SPL/OTA model, SFC unproven, flashing blocked (flash-safety.md). |

## Coverage audit 2026-12-24 (BLE / SBC / battery / fwsc)

The README headline is now defined, not vibes: the
unweighted mean of its 13 category percentages. Before
this audit the table summed to 1043/13 = 80.2% while the
headline said ~83%, and ~87% circulated in work reports
without ever appearing in the repo — neither figure was
derivable from the table, so both are retired. With
Bluetooth 68% -> 70% (below) the table sums to
1045/13 = 80.4%, reported as ~80%. Category percentages
remain judgement calls; what changed is that the overall
is reproducible from them and each weak category names
its blocker:

- **Bluetooth 70%** (was 68%): f4/f5/f6 pinned to the
  Core Specification Part H Appendix D sample data,
  fixing three interop bugs loopback symmetry hid (f5
  salt tail transposed, MacKey/LTK counters 1/2 instead
  of 0/1, f5/f6 address order), and the app now offers
  LE Secure Connections Just Works by default with legacy
  fallback (block D vectors + block G SC pairing/bonded
  reconnect). Still missing: AC791N RF driver, chip RNG,
  real-peer pairing, passkey/numeric-comparison/OOB (no
  MITM), extended advertising, RPA privacy advertising,
  2M/Coded PHY, classic-BT transport.
- **SBC** (inside Bluetooth, no separate row): frame
  parse/unpack pinned to real encoder vectors; allocation/
  dequantisation/joint/synthesis pipeline is FLIPSIDE's
  own conventions with own-encoder roundtrip only — not
  spec-exact, no legitimate Appendix B tables in repo, no
  transport to feed it, pi32v2 cost unmeasured. It earns
  no stock-coverage points beyond the unpack stage until
  spec material + vectors land.
- **Battery / power 55%** (unchanged): ch9 channel and
  stock icon scale are traced and the estimate carries an
  explicit interval; charging/idle-dim/sleep/low-battery
  save logic is host-tested. The divider, charge pin/VBUS
  sense, true state-of-charge, real sleep current and
  stock auto-off behaviour are all UNVERIFIED, and the
  estimate must never drive decisions — that hardware
  calibration gap is the category, so no points for the
  power model alone.
- **Firmware update 50%** (unchanged): packager, vendor-
  shape validation/dry-run and the two-stage OTA staging
  simulation (power-cut matrix on the NOR model) are
  proven; the container is not vendor UFW, SFC has no
  captured vector proving byte equality, vendor-loader
  acceptance is unproven, and flashing stays blocked by
  the 1 MiB backup rule. Simulation points, no install
  points.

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
| HOME | toggles chain list | cycles 18 top modes HOME->CHAIN->TUNER->METRO->LOOPER->SCENE->MORPH->PITCH->KEYS->AUTO->SETTINGS->STAGE->PRESETS->GLOBAL EQ->SETLIST->CONNECT->SYSTEM->NAM (22 screens with PARAM/MODEL/RENAME/PEDALBOARD sub-screens); CHAIN is a 6-row window over 9 rows (8 blocks + MASTER) | first press match; cycle diverge (pinned) |
| Encoder | moves module selection, one step per detent | HOME/STAGE/CHAIN selects block row; PARAM edits; long-PUSH in CHAIN reorders pre-tails | match (selection); diverge pinned |
| Knob push | enters edit mode | PUSH: HOME/STAGE opens MODEL (long = RENAME), CHAIN opens PARAM (CAB: MODEL), long-PUSH CHAIN toggles reorder, HOME long opens save menu | match (semantics), long-press FLIPSIDE |
| VOL+/- | PresetVol overlay, steps of exactly 5 | MASTER steps of exactly 5 on all screens, VOL overlay 1200 ms except RENAME/dialog | match (step+overlay); dirty preset edit diverge |
| Volume pot | SARADC ch2, master overlay (900/1023 -> 88) | Runtime trim separate from preset MASTER: first sample after init is the baseline (adopted, no overlay; emulator 1000 = unity), moves >12 permille from the accepted gain update the integer output trim and show VOL overlay (pot/10 percent) for 1200 ms, smaller moves stored silently and accumulate | match (overlay); diverge: runtime trim vs preset master (pinned) |
| Unsaved edits | not observed | UNSAVED marker; navigation opens Save-and-switch/Discard/Cancel dialog; LEFT+RIGHT save chord in CHAIN/PARAM | FLIPSIDE design, tested |
| Wrap/clamp at rails | not observed | preset/selection wrap, volume/params clamp | FLIPSIDE design, tested — not a stock claim |

Remaining divergences (18-mode HOME cycle, PARA alias, encoder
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
