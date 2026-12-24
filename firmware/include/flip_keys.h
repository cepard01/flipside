#ifndef FLIP_KEYS_H
#define FLIP_KEYS_H
/* KEYS: polyphonic FM synth module for BLE/USB MIDI notes.
 * Original fixed-point design; no samples. 16 voices, velocity,
 * sustain pedal (CC64), pitch bend. Radio transport is separate:
 * notes arrive through flip_app_midi_note from BLE/USB decoders.
 *
 * Expanded module (docs/keys.md): 14 timbres (two-operator FM +
 * harmonic/detune layers, per-timbre attack/decay/sustain/
 * release), SINGLE / SPLIT (below split_note = timbre B, at or
 * above = timbre A) / LAYER (A + B at balance level) routing,
 * and a tempo-synced arpeggiator over the held notes (UP /
 * DOWN / UP-DOWN / RANDOM / AS-PLAYED, 1/4..1/32 divisions,
 * gate %, 1..3 octaves). Config is global state (not preset):
 * the app persists it in bank slot 94 and edits it on the KEYS
 * screen / editor GET/SET_KEYS. Arp tempo follows the app
 * tempo (MIDI clock when locked, else metronome BPM) through
 * flip_keys_set_tempo; the arp grid is free-running from the
 * first held note (it does not phase-lock to the drum/looper
 * bar grid -- documented, not hidden).
 * License: GPL-3.0-only. */
#include <stdint.h>
#include <stdbool.h>
#define FLIP_KEYS_VOICES 16

enum {
    FLIP_KEYS_EP_TINE = 0, FLIP_KEYS_EP_SOFT, FLIP_KEYS_DX_BELL,
    FLIP_KEYS_ORGAN, FLIP_KEYS_PAD, FLIP_KEYS_STRINGS,
    FLIP_KEYS_BASS, FLIP_KEYS_PLUCK, FLIP_KEYS_LEAD,
    /* Appended dedicated-mode stage timbres (persisted indices
     * above never renumber): acoustic-piano approximations are
     * FM/harmonic models, not samples (1 MiB flash). */
    FLIP_KEYS_GRAND, FLIP_KEYS_UPRIGHT, FLIP_KEYS_MARIMBA,
    FLIP_KEYS_FLUTE, FLIP_KEYS_CHOIR,
    FLIP_KEYS_TIMBRE_COUNT
};
enum {
    FLIP_KEYS_SINGLE = 0, FLIP_KEYS_SPLIT, FLIP_KEYS_LAYER,
    FLIP_KEYS_MODE_COUNT
};
enum {
    FLIP_KEYS_ARP_UP = 0, FLIP_KEYS_ARP_DOWN, FLIP_KEYS_ARP_UPDOWN,
    FLIP_KEYS_ARP_RANDOM, FLIP_KEYS_ARP_PLAYED,
    FLIP_KEYS_ARP_MODE_COUNT
};
enum { /* divisions, steps per beat x100 in flip_keys.c */
    FLIP_KEYS_DIV_1_4 = 0, FLIP_KEYS_DIV_1_8, FLIP_KEYS_DIV_1_8T,
    FLIP_KEYS_DIV_1_16, FLIP_KEYS_DIV_1_16T, FLIP_KEYS_DIV_1_32,
    FLIP_KEYS_DIV_COUNT
};

typedef struct {
    uint8_t timbre_a;   /* FLIP_KEYS_* timbre */
    uint8_t timbre_b;
    uint8_t mode;       /* SINGLE / SPLIT / LAYER */
    uint8_t split_note; /* 0..127, default 60 (middle C) */
    uint8_t balance;    /* timbre B level % (split low / layer) */
    uint8_t level;      /* module output level % */
    uint8_t arp_on;
    uint8_t arp_mode;   /* FLIP_KEYS_ARP_* */
    uint8_t arp_div;    /* FLIP_KEYS_DIV_* */
    uint8_t arp_gate;   /* gate length % of step, 5..100 */
    uint8_t arp_oct;    /* 1..3 */
    uint8_t auto_enter; /* app: auto-enter dedicated KEYS mode
                           when a MIDI keyboard is detected
                           (default on; slot-94 record v2) */
} flip_keys_config_t;

typedef struct {
    uint8_t active;     /* sounding voices */
    uint8_t held;       /* physically held notes */
    int16_t arp_note;   /* last arp-triggered note, -1 none */
    uint8_t arp_step;   /* sequence index of last trigger */
    uint8_t arp_steps;  /* sequence length (held x octaves) */
    uint16_t bpm;       /* tempo the arp grid runs at */
    uint32_t step_samples; /* current arp step length */
} flip_keys_status_t;

void flip_keys_init(void); /* defaults: EP TINE single, arp off */
void flip_keys_config_default(flip_keys_config_t *cfg);
/* Validate + apply (clamps every field). Switching arp on
 * releases directly-sounding held voices into the arp pool;
 * switching it off sounds the still-held notes directly.
 * Timbre/mode changes apply to new notes; held voices keep
 * the timbre they started with. */
void flip_keys_set_config(const flip_keys_config_t *cfg);
const flip_keys_config_t *flip_keys_config(void);
const char *flip_keys_timbre_name(uint8_t timbre);
const char *flip_keys_mode_name(uint8_t mode);
const char *flip_keys_arp_mode_name(uint8_t mode);
const char *flip_keys_div_name(uint8_t div);
/* App tempo feed (40..240 clamped); rescales the arp step. */
void flip_keys_set_tempo(uint16_t bpm);
void flip_keys_status(flip_keys_status_t *out);

void flip_keys_note_on(uint8_t note, uint8_t velocity);
void flip_keys_note_off(uint8_t note);
void flip_keys_sustain(bool down);
void flip_keys_pitch_bend(int16_t bend); /* -8192..8191, +-2 st */
void flip_keys_all_off(void);
/* Dedicated KEYS mode rendering: keyboard-panned voices
 * (low notes left, high notes right) instead of the mono mix
 * used when KEYS layers over the guitar chain. The app owns
 * mode entry/exit; this only selects the render. */
void flip_keys_set_dedicated(bool on);
bool flip_keys_dedicated(void);
uint8_t flip_keys_active(void);
/* Mix into stereo output in place (ISR: O(voices) per sample,
 * integer only, no division/libm/heap; arp trigger work is
 * O(held) once per step). */
void flip_keys_audio(int16_t *out_l, int16_t *out_r, uint32_t nframes);
#endif
