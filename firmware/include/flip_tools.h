#ifndef FLIP_TOOLS_H
#define FLIP_TOOLS_H

/*
 * flip_tools.h — Tuner pitch detection + metronome click (fixed-point)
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

#endif /* FLIP_TOOLS_H */
