/*
 * flip_tools.c — Tuner (autocorrelation) + metronome click
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N)
 *
 * Original fixed-point implementation. Tuner range 65..1200 Hz
 * (low C2-ish to above high E string harmonics' fundamental),
 * 2048-sample capture at 44118 Hz (~46 ms), hop 1024. Analysis is
 * main-loop only (flip_tools_poll); the ISR only copies samples.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_tools.h"
#include "flip_hal.h"
#include <string.h>

#define CAP_LEN 2048u
#define CAP_HOP 1024u
#define LAG_MIN (FLIP_SAMPLE_RATE / 1200u)        /* 36 */
#define LAG_MAX (FLIP_SAMPLE_RATE / 65u)          /* 678 */
#define LEVEL_GATE 400u   /* capture peak below this = no signal */
#define CONF_MIN_Q15 24576 /* normalized autocorr >= 0.75 */

#ifdef FLIP_CHIP_JIELI
#define FLIP_POOL __attribute__((section(".pool"), aligned(32)))
#else
#define FLIP_POOL
#endif
/* Ring buffer: ISR writes one sample at a time (never copies);
 * the main loop snapshots the newest CAP_LEN samples in order.
 * A snapshot racing the ISR may mix in a few newer samples at the
 * wrap -- harmless for a periodic signal, and impossible in the
 * deterministic host/emulator runs. */
static FLIP_POOL int16_t cap[CAP_LEN];
static volatile uint32_t cap_pos;
static volatile uint32_t cap_since; /* samples since last analysis */
static volatile bool cap_ready;
static bool tuner_was_on;
static flip_tuner_result_t result;

/* Metronome state (ISR-owned). */
static bool metro_was_on;
static uint32_t metro_pos;      /* samples into current beat */
static uint8_t metro_beat;
static uint32_t click_pos;      /* samples into click, UINT32_MAX idle */
static int32_t click_env;       /* Q15 envelope */
static uint32_t click_phase;    /* Q32 phase, accent 1568 / beat 1046 Hz */

void flip_tools_init(void)
{
    memset(cap, 0, sizeof(cap));
    cap_pos = 0;
    cap_since = 0;
    cap_ready = false;
    tuner_was_on = false;
    memset(&result, 0, sizeof(result));
    metro_was_on = false;
    metro_pos = 0;
    metro_beat = 0;
    click_pos = UINT32_MAX;
    click_env = 0;
    click_phase = 0;
}

static int16_t sat16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

void flip_tools_audio(const int16_t *in_l, const int16_t *in_r,
                      int16_t *out_l, int16_t *out_r, uint32_t nframes,
                      bool tuner_on, bool metro_on,
                      uint16_t bpm, uint8_t sig)
{
    if (tuner_on && !tuner_was_on) {
        cap_pos = 0;
        cap_since = 0;
        cap_ready = false;
        result.valid = false;
    }
    tuner_was_on = tuner_on;
    if (metro_on && !metro_was_on) {
        metro_pos = 0;
        metro_beat = 0;
        click_pos = UINT32_MAX; /* first sample triggers beat 0 */
    }
    metro_was_on = metro_on;
    if (!out_l || !out_r) return;
    if (bpm < 40u) bpm = 40u;
    if (bpm > 240u) bpm = 240u;
    if (sig < 1u) sig = 1u;
    if (sig > 12u) sig = 12u;
    uint32_t beat_len = (FLIP_SAMPLE_RATE * 60u) / bpm;

    for (uint32_t i = 0; i < nframes; i++) {
        if (tuner_on) {
            int32_t mono = 0;
            if (in_l) mono += in_l[i];
            if (in_r) mono += in_r[i];
            cap[cap_pos] = (int16_t)(mono / 2);
            cap_pos = (cap_pos + 1u) & (CAP_LEN - 1u);
            if (++cap_since >= CAP_LEN) cap_ready = true;
        }
        if (metro_on) {
            if (metro_pos == 0) {
                click_pos = 0;
                click_env = metro_beat == 0 ? 20000 : 12000;
                click_phase = 0;
            }
            if (click_pos < FLIP_SAMPLE_RATE / 20u) { /* 50 ms */
                /* Triangle wave via phase top bits; envelope
                 * decays ~x0.9993/sample (exp-ish, integer). */
                uint32_t ph = click_phase >> 16;
                int32_t tri = ph < 32768u ? (int32_t)ph * 2 - 32768
                                          : 98304 - (int32_t)ph * 2;
                int32_t click = (tri * click_env) >> 15;
                out_l[i] = sat16((int32_t)out_l[i] + click);
                out_r[i] = sat16((int32_t)out_r[i] + click);
                uint32_t hz = metro_beat == 0 ? 1568u : 1046u;
                click_phase += (uint32_t)(((uint64_t)hz << 32) /
                                          FLIP_SAMPLE_RATE);
                click_env -= (click_env >> 10) + 1;
                if (click_env < 0) click_env = 0;
                click_pos++;
            }
            metro_pos++;
            if (metro_pos >= beat_len) {
                metro_pos = 0;
                metro_beat = (uint8_t)((metro_beat + 1u) % sig);
            }
        }
    }
}

uint8_t flip_tools_metro_beat(void) { return metro_beat; }

/* Equal-temperament reference, MIDI 36..84, milli-Hz. */
static const uint32_t note_mhz[49] = {
    65406, 69296, 73416, 77782, 82407, 87307,
    92499, 97999, 103826, 110000, 116541, 123471,
    130813, 138591, 146832, 155563, 164814, 174614,
    184997, 195998, 207652, 220000, 233082, 246942,
    261626, 277183, 293665, 311127, 329628, 349228,
    369994, 391995, 415305, 440000, 466164, 493883,
    523251, 554365, 587330, 622254, 659255, 698456,
    739989, 783991, 830609, 880000, 932328, 987767,
    1046502
};

/* cents = 1200*log2(num/den), ratio near 1 (within a semitone).
 * Fixed-point log2 by repeated squaring, Q16. */
static int16_t cents_of(uint32_t num, uint32_t den)
{
    if (!num || !den) return 0;
    int32_t sign = 1;
    uint64_t r;
    if (num >= den) {
        r = ((uint64_t)num << 16) / den;
    } else {
        r = ((uint64_t)den << 16) / num;
        sign = -1;
    }
    /* r in Q16, [65536, ~73728). log2(r) fractional bits. */
    uint32_t frac = 0;
    for (int bit = 15; bit >= 0; bit--) {
        r = (r * r) >> 16;
        if (r >= (2u << 16)) {
            r >>= 1;
            frac |= 1u << bit;
        }
    }
    /* cents = 1200 * frac/65536 */
    return (int16_t)(sign * (int32_t)((frac * 1200u) >> 16));
}

static void analyze(const int16_t *buf)
{
    int32_t mean = 0;
    uint32_t peak = 0;
    for (uint32_t i = 0; i < CAP_LEN; i++) {
        mean += buf[i];
        uint32_t a = buf[i] < 0 ? (uint32_t)-buf[i] : (uint32_t)buf[i];
        if (a > peak) peak = a;
    }
    mean /= (int32_t)CAP_LEN;
    result.level = (uint16_t)(peak > 32768u ? 32768u : peak);
    if (peak < LEVEL_GATE) {
        result.valid = false;
        return;
    }
    /* Normalized autocorrelation per lag, Q15 confidence.
     * score = corr / sqrt(e_head * e_tail), computed as
     * sqrt((corr/e_head) * (corr/e_tail)) in Q15 fixed-point. */
    static int32_t conf[LAG_MAX + 2];
    int32_t best = 0;
    for (uint32_t lag = LAG_MIN; lag <= LAG_MAX; lag++) {
        int64_t corr = 0, e_head = 0, e_tail = 0;
        uint32_t n = CAP_LEN - lag;
        for (uint32_t i = 0; i < n; i++) {
            int32_t a = (int32_t)buf[i] - mean;
            int32_t b = (int32_t)buf[i + lag] - mean;
            corr += (int64_t)a * b;
            e_head += (int64_t)a * a;
            e_tail += (int64_t)b * b;
        }
        int32_t c = 0;
        if (corr > 0 && e_head > 0 && e_tail > 0) {
            int64_t r1 = (corr << 15) / e_head; /* <= ~32768 */
            int64_t r2 = (corr << 15) / e_tail;
            int64_t conf2 = (r1 * r2) >> 15;    /* Q15 of conf^2 */
            if (conf2 > 32768) conf2 = 32768;
            /* Integer sqrt back to Q15 conf: parabolic peak
             * interpolation on conf^2 is biased toward longer
             * lags (measured -14 cents at 452 Hz). */
            uint32_t v = (uint32_t)conf2 << 15, root = 0;
            for (uint32_t bit = 1u << 15; bit; bit >>= 1) {
                uint32_t trial = root + bit;
                if ((uint64_t)trial * trial <= v) root = trial;
            }
            c = (int32_t)root;
        }
        conf[lag] = c;
        if (c > best) best = c;
    }
    /* First strong local peak wins over a later octave-down peak. */
    uint32_t pick = 0;
    int32_t thresh = (best * 24) / 25; /* 0.96 of best */
    for (uint32_t lag = LAG_MIN + 1; lag < LAG_MAX; lag++) {
        if (conf[lag] >= thresh && conf[lag] >= conf[lag - 1] &&
            conf[lag] >= conf[lag + 1]) {
            pick = lag;
            break;
        }
    }
    if (!pick || conf[pick] < CONF_MIN_Q15) {
        result.valid = false;
        return;
    }
    /* Parabolic interpolation around the peak, Q10 lag. */
    int32_t y0 = conf[pick - 1], y1 = conf[pick], y2 = conf[pick + 1];
    int32_t denom = y0 - 2 * y1 + y2;
    int32_t shift_q10 = 0;
    if (denom < 0) {
        shift_q10 = (int32_t)(((int64_t)(y0 - y2) * 512) / denom);
        if (shift_q10 > 512) shift_q10 = 512;
        if (shift_q10 < -512) shift_q10 = -512;
    }
    uint32_t lag_q10 = (pick << 10) + (uint32_t)shift_q10;
    result.freq_mhz = (uint32_t)(((uint64_t)FLIP_SAMPLE_RATE * 1000u << 10) /
                                 lag_q10);
    /* Nearest note by table, cents vs that note. */
    uint8_t idx = 0;
    while (idx < 48u &&
           result.freq_mhz * 2u > note_mhz[idx] + note_mhz[idx + 1])
        idx++;
    /* Geometric midpoint is the true boundary; the arithmetic one
     * differs by <1 cent, inside the display resolution. */
    result.midi = (uint8_t)(36u + idx);
    result.cents = cents_of(result.freq_mhz, note_mhz[idx]);
    if (result.cents > 50) result.cents = 50;
    if (result.cents < -50) result.cents = -50;
    result.valid = true;
}

const flip_tuner_result_t *flip_tools_poll(void)
{
    if (cap_ready) {
        static int16_t snap[CAP_LEN];
        uint32_t start = cap_pos; /* oldest sample */
        for (uint32_t i = 0; i < CAP_LEN; i++)
            snap[i] = cap[(start + i) & (CAP_LEN - 1u)];
        cap_since = CAP_LEN - CAP_HOP;
        cap_ready = false;
        analyze(snap);
    }
    return &result;
}
