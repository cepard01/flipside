#ifndef FLIP_TOOLS_H
#define FLIP_TOOLS_H

/*
 * flip_tools.h — Tuner + metronome + looper (fixed-point)
 * Open-source firmware for M-VAVE / Donner Pocket AMP
 *
 * Timing model: flip_tools_audio() runs in the audio ISR and only
 * copies mono input into a capture buffer / adds the click sample
 * (O(1) per sample, no division, no libm). The autocorrelation
 * analysis runs in flip_tools_poll() from the main loop, never in
 * the ISR, so the real-time half-period budget is untouched.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include <stdint.h>
#include <stdbool.h>

typedef struct {
    bool valid;          /* a confident pitch is present */
    uint32_t freq_mhz;   /* detected fundamental, milli-Hz */
    uint8_t midi;        /* nearest MIDI note (69 = A4) */
    int16_t cents;       /* -50..+50 vs nearest note */
    uint16_t level;      /* capture peak, 0..32768 */
} flip_tuner_result_t;

void flip_tools_init(void);

/* ISR side. tuner_on captures input for analysis; metro_on mixes
 * the click (bpm 40..240, sig beats/bar, beat 0 accented) over
 * out_l/out_r in place. Entering either mode restarts it. */
void flip_tools_audio(const int16_t *in_l, const int16_t *in_r,
                      int16_t *out_l, int16_t *out_r, uint32_t nframes,
                      bool tuner_on, bool metro_on,
                      uint16_t bpm, uint8_t sig);

/* Main-loop side: run pending tuner analysis, return latest result. */
const flip_tuner_result_t *flip_tools_poll(void);

/* Current metronome beat (0..sig-1), for the beat indicator. */
uint8_t flip_tools_metro_beat(void);

/* ------------------------------------------------------------------ */
/* Looper: mono, up to 3 s at FLIP_SAMPLE_RATE, mu-law (G.711) 8-bit
 * storage in the chip POOL (132354 B; int16 would need 264 KiB and
 * only ~154 KiB of POOL is free). Records the post-chain output
 * (what you hear), plays back mixed over both channels, and keeps
 * playing on other screens once started. Overdub adds the live
 * signal over the loop with the old layer decaying x7/8 per pass.
 * Speed 50..150% is varispeed (pitch follows), reverse flips the
 * phase direction; both apply to play and overdub.
 *
 * Transport (main loop): flip_looper_transport() cycles
 * STOP(empty)->REC->PLAY->OVERDUB->PLAY... and STOP(loop)->PLAY.
 * flip_looper_stop_clear() stops; pressed again while stopped it
 * clears the loop. Closing a recording shorter than 100 ms
 * discards it. Recording auto-closes into PLAY at the 3 s cap. */
typedef enum {
    FLIP_LOOP_STOP = 0, FLIP_LOOP_REC, FLIP_LOOP_PLAY, FLIP_LOOP_OVERDUB
} flip_looper_state_t;

#define FLIP_LOOP_MAX_SAMPLES (3u * 44118u)

void flip_looper_transport(void);
void flip_looper_stop_clear(void);
void flip_looper_set_speed(uint8_t pct);   /* 50..150, clamped */
void flip_looper_set_reverse(bool reverse);
flip_looper_state_t flip_looper_state(void);
uint32_t flip_looper_length_ms(void);      /* 0 = no loop */
uint32_t flip_looper_pos_pct(void);        /* playhead 0..100 */

/* ISR side: record/mix in place over out_l/out_r. O(1) per sample,
 * no division (phase step precomputed by set_speed). */
void flip_looper_audio(int16_t *out_l, int16_t *out_r, uint32_t nframes);

#endif /* FLIP_TOOLS_H */
