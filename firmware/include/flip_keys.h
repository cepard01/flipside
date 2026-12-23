#ifndef FLIP_KEYS_H
#define FLIP_KEYS_H
/* KEYS: polyphonic FM electric-piano synth for BLE/USB MIDI notes.
 * Original fixed-point design; no samples. 16 voices, velocity,
 * sustain pedal (CC64), pitch bend. Radio transport is separate:
 * notes arrive through flip_app_midi_note from BLE/USB decoders.
 * License: GPL-3.0-only. */
#include <stdint.h>
#include <stdbool.h>
#define FLIP_KEYS_VOICES 16
void flip_keys_init(void);
void flip_keys_note_on(uint8_t note, uint8_t velocity);
void flip_keys_note_off(uint8_t note);
void flip_keys_sustain(bool down);
void flip_keys_pitch_bend(int16_t bend); /* -8192..8191, +-2 st */
void flip_keys_all_off(void);
uint8_t flip_keys_active(void);
/* Mix into stereo output in place (ISR: O(voices) per sample,
 * integer only, no division/libm/heap). */
void flip_keys_audio(int16_t *out_l, int16_t *out_r, uint32_t nframes);
#endif
