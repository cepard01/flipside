#ifndef FLIP_PITCH_H
#define FLIP_PITCH_H
/*
 * flip_pitch.h — Monophonic pitch / harmonizer (original DSP).
 *
 * Time-domain dual-tap pitch shifter: the mono input is written
 * into a 2048-sample ring and read back through two fractional
 * delay taps half a window apart, crossfaded with a smoothstep
 * (raised-cosine-shaped) law whose weights always sum to 1.
 * The tap delay slews at (1 - ratio) samples per sample, so the
 * harmony is a true resampled copy of the input at the chosen
 * interval, not a synth voice. Window 1280 samples + 64 sample
 * base delay: mean harmony latency ~704 samples (~16 ms at
 * 44,118 Hz); the dry path is not delayed, so playing feel is
 * unchanged and only the harmony trails, like classic
 * harmonizer pedals. Fixed point only, O(1) per sample, no
 * division or libm in the audio path (ratio/glide targets are
 * precomputed when parameters or the detected note change).
 *
 * Intervals: octave down/up, fifth up/down (perfect fifth,
 * +-7 semitones) and third up/down. Thirds are diatonic when a
 * key/scale is selected: the app feeds the tuner detector's
 * confident MIDI note (main-loop autocorrelation, flip_tools.h)
 * via flip_pitch_set_note(), and the interval becomes the
 * major or minor third that lands inside the scale. Without a
 * confident note (or in CHROMATIC scale) thirds fall back to a
 * major third (+-4) and the last confident interval is held
 * while the note is lost, so the harmony never jumps on a
 * dropout. Non-scale input notes pick the third (3 or 4
 * semitones) that lands in the scale, preferring the minor
 * third when both do. Detection latency is the tuner's
 * (2048-sample capture, 1024 hop): the harmony pitch itself is
 * sample-accurate, but a third may take up to ~70 ms after a
 * note change to flip between major/minor. Octave/fifth modes
 * need no detection and track instantly.
 *
 * The block is mono and pre-chain (flip_fx.c adds the wet
 * signal to both channels before the reorderable slots, so the
 * harmony goes through gate/drive/amp like a second guitar).
 * Chords are not separated: polyphonic input shifts as one
 * waveform and diatonic thirds follow the strongest detected
 * fundamental, which may be wrong for chords. That is the
 * honest monophonic limit; see docs/pitch.md.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Interval modes (stable IDs, append-only; stored in presets). */
enum {
    FLIP_PITCH_OCT_DOWN = 0, FLIP_PITCH_OCT_UP,
    FLIP_PITCH_FIFTH_UP, FLIP_PITCH_FIFTH_DOWN,
    FLIP_PITCH_THIRD_UP, FLIP_PITCH_THIRD_DOWN,
    FLIP_PITCH_WHAMMY, /* appended: continuous bend 0..+12 st,
                          expression/footswitch driven, dry
                          replaced by mix (see below) */
    FLIP_PITCH_RETUNE, /* appended: constant retune -12..+12 st,
                          dry replaced by mix */
    FLIP_PITCH_MODE_COUNT
};
/* Scales for diatonic thirds (stable IDs, append-only). */
enum {
    FLIP_PITCH_SCALE_MAJOR = 0, FLIP_PITCH_SCALE_MINOR,
    FLIP_PITCH_SCALE_CHROMATIC, FLIP_PITCH_SCALE_COUNT
};

/* Preset parameters (PIDs 26..30, flip_param.h). Defaults:
 * off, OCT UP, mix 50, key C, MAJOR. */
typedef struct {
    uint8_t on;    /* 0/1 */
    uint8_t mode;  /* FLIP_PITCH_* */
    uint8_t mix;   /* wet level 0..100 (dry is never attenuated) */
    uint8_t key;   /* 0..11 = C..B */
    uint8_t scale; /* FLIP_PITCH_SCALE_* */
    uint8_t bend;  /* WHAMMY position 0..100 -> 0..+12 semitones
                      (continuous, fractional); preset state,
                      expression-assignable (PID 43, CC29) */
    int8_t retune; /* RETUNE interval -12..+12 semitones (PID 44) */
} flip_pitch_params_t;

#define FLIP_PITCH_RING 2048u   /* int16 samples, 4 KiB POOL */
#define FLIP_PITCH_WINDOW 1280u /* crossfade window, samples */
#define FLIP_PITCH_LATENCY_SAMPLES 704u /* mean wet delay */

typedef struct {
    flip_pitch_params_t cfg;
    int16_t buf[FLIP_PITCH_RING];
    uint32_t pos;          /* write head */
    uint32_t phase_q24;    /* window phase, turns Q24 */
    int32_t inc_q24;       /* smoothed phase increment/sample */
    int32_t inc_target_q24;
    int32_t gain_q21;      /* smoothed wet gain */
    int32_t gain_target_q21;
    int32_t dc_x, dc_y;    /* feed DC blocker state (Q21) */
    int8_t semitones;      /* current interval, -12..+12 (rounded) */
    int16_t semitones_x100; /* exact interval x100 (whammy bend) */
    int16_t note_midi;     /* last confident note, -1 = none */
    bool note_valid;       /* detector currently confident */
} flip_pitch_t;

void flip_pitch_init(flip_pitch_t *p, const flip_pitch_params_t *cfg);
/* Apply parameters (clamped). Keeps the ring/phase running so
 * live edits and preset loads do not click; wet gain and the
 * ratio glide are smoothed per sample in flip_pitch_process. */
void flip_pitch_set_params(flip_pitch_t *p,
                           const flip_pitch_params_t *cfg);
/* Clear ring/DC state (preset tail reset). Config is kept. */
void flip_pitch_reset(flip_pitch_t *p);
/* Feed the detected fundamental (main loop). valid=false holds
 * the last interval; a confident note recomputes diatonic
 * thirds at once (the ratio glide smooths the change). */
void flip_pitch_set_note(flip_pitch_t *p, uint8_t midi, bool valid);
/* True when the current config needs note detection (thirds in
 * a diatonic scale, block on): the app runs tuner capture then
 * even off the TUNER screen. */
bool flip_pitch_needs_note(const flip_pitch_params_t *cfg);
/* Pure interval choice, semitones. midi is read only for
 * diatonic thirds with valid=true. Inputs are clamped. */
int flip_pitch_interval_semitones(uint8_t mode, uint8_t key,
                                  uint8_t scale, uint8_t midi,
                                  bool valid);
/* One sample: Q21 mono input (input-gain scaled by the caller)
 * in, Q21 wet harmony out (already mix-scaled; 0 when off and
 * faded out). The ring is written every sample even while off,
 * so enabling the block has history ready. */
int32_t flip_pitch_process(flip_pitch_t *p, int32_t x_q21);
/* Idle fast path: while the wet gain is settled at zero the
 * caller only keeps the ring history warm with raw mono
 * samples (no DC blocker / ceiling / gain math), so a pitch-off
 * preset costs one ring store per sample on the chip path.
 * History level ignores input gain; the enable fade covers
 * the difference. */
static inline bool flip_pitch_idle(const flip_pitch_t *p)
{
    return p->gain_q21 == 0 && p->gain_target_q21 == 0;
}
static inline void flip_pitch_feed(flip_pitch_t *p, int16_t mono)
{
    p->buf[p->pos] = mono;
    p->pos = (p->pos + 1u) & (FLIP_PITCH_RING - 1u);
}

/* WHAMMY/RETUNE replace the dry signal instead of harmonizing
 * over it: dry gain = 1 - smoothed wet gain, so MIX=100 is
 * fully shifted, MIX=50 is half/half, off fades back to dry.
 * Harmony modes always return full dry (legacy behaviour). */
int32_t flip_pitch_dry_gain_q21(const flip_pitch_t *p);
bool flip_pitch_replaces_dry(uint8_t mode);
const char *flip_pitch_mode_name(uint8_t mode);   /* "OCT UP" .. */
const char *flip_pitch_key_name(uint8_t key);     /* "C" .. "B" */
const char *flip_pitch_scale_name(uint8_t scale); /* "MAJOR" .. */

#ifdef __cplusplus
}
#endif
#endif
