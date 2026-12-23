# KEYS — BLE/USB MIDI synth module

Pedro's keyboard has Bluetooth MIDI, so the Pocket AMP can act as a
pocket sound module: keyboard -> BLE-MIDI -> KEYS -> headphones/amp.
A sampled acoustic piano does not fit 1 MiB flash; KEYS is an
original fixed-point two-operator FM electric piano
(`dsp/flip_keys.c`, no samples, no libm/heap in the ISR).

- 16 voices, velocity-squared amplitude, tine attack (modulator
  14x fundamental, fast-decaying index), ~3 s held decay,
  ~46 ms release, voice stealing (quietest first).
- Sustain pedal CC64, all-notes-off CC120/123, pitch bend +-2 st.
- Notes enter through the existing BLE-MIDI packet decoder and
  USB-MIDI dispatch (`flip_app_midi_note`); KEYS mixes after guitar
  bypass (bypassing the chain never silences the keyboard), before
  master mute and pot trim.
- Honest scope: the BLE **radio** stack is still UNVERIFIED (see
  connect-backup.md) — today notes arrive from the virtual peer /
  USB. Whether the AC791N must be BLE central or peripheral for
  Pedro's keyboard is a hardware test, not a guess.
- Verified: offline tests (polyphony, audible peak, sustain hold,
  release, BLE + USB note dispatch, all-notes-off), cross pi32v2
  bin 150,620 B vs 397,312 B gate. Chip-path realtime with 16
  voices active is NOT yet measured in the emulator — next check.
