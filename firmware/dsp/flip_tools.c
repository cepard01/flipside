/*
 * flip_tools.c — Tuner (autocorrelation) + metronome click +
 * looper + drum/backing machine (shared grid, see flip_tools.h)
 * Open-source firmware for M-VAVE / Donner Pocket AMP (JieLi AC791N)
 *
 * Original fixed-point implementation. Tuner range 65..1200 Hz
 * (low C2-ish to above high E string harmonics' fundamental),
 * 2048-sample capture ring at 44118 Hz, newest 1536 samples
 * (~35 ms, over two periods at the 65 Hz floor) analyzed per
 * 1024-sample hop. Analysis is
 * main-loop only (flip_tools_poll); the ISR only copies samples.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_tools.h"
#include "flip_hal.h"
#include <string.h>

#define CAP_LEN 2048u   /* capture ring (power of two) */
#define WIN_LEN 1536u   /* analysis window: newest samples.
                         * 2048 made the autocorrelation starve
                         * the TUNER render (28 LCD frames/6 s
                         * on the chip emulator, floor 30);
                         * 1536 cuts ~30% of its MACs and still
                         * spans >2 periods at 65 Hz. */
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
 * the main loop snapshots the newest WIN_LEN samples in order.
 * A snapshot racing the ISR may mix in a few newer samples at the
 * wrap -- harmless for a periodic signal, and impossible in the
 * deterministic host/emulator runs. Plain .bss (72 KiB RAM
 * window, the interrupt-touched region), not POOL: POOL has
 * only ~320 B free at HEAD (QA audit 2026-12-25,
 * docs/memory-map.md); loop_buf below stays in POOL. */
static int16_t cap[CAP_LEN];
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

/* Looper state (buffer + implementation at the end of this file).
 * loop_len/phase are in stored (mu-law, decimated) samples;
 * loop_active_off is the ping-pong half that plays (0 or
 * FLIP_LOOP_HALF_SAMPLES). The quantize grid (grid_*) is shared
 * with the metronome click: flip_looper_audio advances it while
 * quantize is on and snapshots the block-start phase for
 * flip_tools_audio, which runs after it in the app block. */
static volatile flip_looper_state_t loop_state;
static volatile flip_looper_pending_t loop_pending;
static volatile uint32_t loop_len;
static volatile uint32_t loop_phase;      /* Q16 stored samples */
static volatile uint32_t loop_active_off;
static flip_looper_mode_t loop_mode;
static flip_looper_quant_t loop_quant;
static uint8_t loop_speed_pct;
static uint32_t loop_step = 65536u;       /* Q16 stored/output */
static bool loop_reverse;
static bool loop_undo_avail, loop_redo_avail;
static bool loop_importing;
static volatile bool loop_arena_claimed; /* NAM dedicated mode */
static uint16_t loop_bpm;
static uint8_t loop_sig;
static uint32_t grid_beat_len, grid_bar_len, grid_pos;
static uint32_t grid_beat_pos, grid_unit_pos;
static uint8_t grid_beat;
static uint32_t grid_block_beat_pos;
static uint8_t grid_block_beat;
static uint32_t grid_block_pos; /* block-start grid_pos snapshot */
static bool grid_block_fresh; /* grid advanced this block; the
                               * snapshot above is its start phase
                               * (consumed/cleared by the last grid
                               * consumer in the block: flip_drum_audio,
                               * or flip_tools_audio when drums off) */
/* Drum machine state (flip_tools.h). playing/armed/step/bar are
 * ISR-owned once running; transport/config setters run in the
 * main loop and only flip these words. */
static volatile bool drum_playing, drum_armed;
static uint8_t drum_pattern, drum_level, drum_swing;
static bool drum_fill;
static volatile uint8_t drum_step;
static volatile uint32_t drum_bar;
static bool drum_just_started; /* step 0 not yet triggered */
static bool drum_active(void) { return drum_playing || drum_armed; }
static void drum_voices_reset(void); /* drum synth, end of file */
static uint32_t rec_out;      /* output samples recorded so far */
static uint32_t od_last_idx;  /* last overdub-written stored idx */
static int16_t fir1_hist[7], fir2_hist[7], fir2_hold;
static uint32_t decim_count;
static uint32_t loop_crc_cache;
static bool loop_crc_dirty;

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
    loop_state = FLIP_LOOP_STOP;
    loop_pending = FLIP_LOOP_PEND_NONE;
    loop_len = 0;
    loop_phase = 0;
    loop_active_off = 0;
    loop_mode = FLIP_LOOP_MODE_HI;
    loop_quant = FLIP_LOOP_QUANT_OFF;
    loop_speed_pct = 100;
    loop_step = 65536u;
    loop_reverse = false;
    loop_undo_avail = loop_redo_avail = false;
    loop_importing = false;
    loop_arena_claimed = false;
    loop_bpm = 120;
    loop_sig = 4;
    grid_beat_len = (FLIP_SAMPLE_RATE * 60u) / 120u;
    grid_bar_len = grid_beat_len * 4u;
    grid_pos = grid_beat_pos = grid_unit_pos = 0;
    grid_beat = 0;
    grid_block_beat_pos = 0;
    grid_block_beat = 0;
    grid_block_pos = 0;
    grid_block_fresh = false;
    drum_playing = drum_armed = false;
    drum_pattern = 0;
    drum_level = 70;
    drum_swing = 0;
    drum_fill = true;
    drum_step = 0;
    drum_bar = 0;
    drum_just_started = false;
    drum_voices_reset();
    rec_out = 0;
    od_last_idx = UINT32_MAX;
    memset(fir1_hist, 0, sizeof(fir1_hist));
    memset(fir2_hist, 0, sizeof(fir2_hist));
    decim_count = 0;
    loop_crc_cache = 0;
    loop_crc_dirty = true;
}

static int16_t sat16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

/* Quantize grid advance (shared with the looper, below). */
static uint32_t grid_unit_len(void)
{
    return loop_quant == FLIP_LOOP_QUANT_BAR ? grid_bar_len
                                             : grid_beat_len;
}
static void grid_advance_one(void)
{
    grid_pos++;
    if (grid_pos >= grid_bar_len) grid_pos = 0;
    grid_beat_pos++;
    if (grid_beat_pos >= grid_beat_len) {
        grid_beat_pos = 0;
        grid_beat = (uint8_t)((grid_beat + 1u) % loop_sig);
    }
    grid_unit_pos++;
    if (grid_unit_pos >= grid_unit_len()) grid_unit_pos = 0;
}
static void grid_advance_n(uint32_t n)
{
    /* Block sizes are small (FLIP_BLOCK_SIZE); the loop is
     * bounded by n / bar_len + 1 iterations of the subtract. */
    grid_pos += n;
    while (grid_pos >= grid_bar_len) grid_pos -= grid_bar_len;
    uint32_t beat = grid_beat_pos + n;
    uint32_t beats = 0;
    while (beat >= grid_beat_len) { beat -= grid_beat_len; beats++; }
    grid_beat_pos = beat;
    if (beats)
        grid_beat = (uint8_t)((grid_beat + beats) % loop_sig);
    uint32_t unit = grid_unit_pos + n;
    uint32_t ulen = grid_unit_len();
    while (unit >= ulen) unit -= ulen;
    grid_unit_pos = unit;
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
    /* With looper quantize on -- or the drum machine running --
     * the click follows the shared grid (advanced by
     * flip_looper_audio earlier in the block, or here when the
     * looper did not run) instead of resetting on screen entry,
     * so click, loop and drums stay aligned. The app mirrors
     * bpm/sig into flip_looper_set_tempo, so the grid tempo is
     * the click tempo (MIDI clock included). */
    bool grid_click = metro_on &&
        (loop_quant != FLIP_LOOP_QUANT_OFF || drum_active());
    bool grid_self_advance = false;
    uint32_t q_beat_pos = 0;
    uint8_t q_beat = 0;
    if (metro_on && !metro_was_on) {
        if (loop_quant != FLIP_LOOP_QUANT_OFF || drum_active()) {
            metro_beat = grid_beat;
            click_pos = UINT32_MAX; /* next grid beat triggers */
        } else {
            metro_pos = 0;
            metro_beat = 0;
            click_pos = UINT32_MAX; /* first sample: beat 0 */
        }
    }
    metro_was_on = metro_on;
    if (!out_l || !out_r) return;
    if (bpm < 40u) bpm = 40u;
    if (bpm > 240u) bpm = 240u;
    if (sig < 1u) sig = 1u;
    if (sig > 12u) sig = 12u;
    uint32_t beat_len = (FLIP_SAMPLE_RATE * 60u) / bpm;
    if (grid_click) {
        if (grid_block_fresh) {
            /* Looper already advanced: snapshot is block start.
             * Leave fresh set for flip_drum_audio (last grid
             * consumer) unless the drums are off. */
            q_beat_pos = grid_block_beat_pos;
            q_beat = grid_block_beat;
            if (!drum_active()) grid_block_fresh = false;
        } else {
            q_beat_pos = grid_beat_pos;
            q_beat = grid_beat;
            grid_block_pos = grid_pos;
            grid_block_beat_pos = grid_beat_pos;
            grid_block_beat = grid_beat;
            grid_block_fresh = true;
            grid_self_advance = true;
        }
        beat_len = grid_beat_len;
        sig = loop_sig;
    }

    for (uint32_t i = 0; i < nframes; i++) {
        if (tuner_on) {
            int32_t mono = 0;
            if (in_l) mono += in_l[i];
            if (in_r) mono += in_r[i];
            cap[cap_pos] = (int16_t)(mono / 2);
            cap_pos = (cap_pos + 1u) & (CAP_LEN - 1u);
            if (++cap_since >= WIN_LEN) cap_ready = true;
        }
        if (metro_on) {
            uint8_t beat_now = grid_click ? q_beat : metro_beat;
            if (grid_click ? q_beat_pos == 0 : metro_pos == 0) {
                click_pos = 0;
                click_env = beat_now == 0 ? 20000 : 12000;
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
                uint32_t hz = beat_now == 0 ? 1568u : 1046u;
                click_phase += (uint32_t)(((uint64_t)hz << 32) /
                                          FLIP_SAMPLE_RATE);
                click_env -= (click_env >> 10) + 1;
                if (click_env < 0) click_env = 0;
                click_pos++;
            }
            if (grid_click) {
                metro_beat = q_beat;
                q_beat_pos++;
                if (q_beat_pos >= beat_len) {
                    q_beat_pos = 0;
                    q_beat = (uint8_t)((q_beat + 1u) % sig);
                }
            } else {
                metro_pos++;
                if (metro_pos >= beat_len) {
                    metro_pos = 0;
                    metro_beat = (uint8_t)((metro_beat + 1u) % sig);
                }
            }
        }
    }
    if (grid_self_advance) grid_advance_n(nframes);
}

uint8_t flip_tools_metro_beat(void)
{
    return (loop_quant != FLIP_LOOP_QUANT_OFF || drum_active())
               ? grid_beat : metro_beat;
}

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

/* buf is the poll snapshot; analyze scales it in place (below),
 * so it is not const and must not be the live capture ring. */
static void analyze(int16_t *buf)
{
    int32_t mean = 0;
    uint32_t peak = 0;
    for (uint32_t i = 0; i < WIN_LEN; i++) {
        mean += buf[i];
        uint32_t a = buf[i] < 0 ? (uint32_t)-buf[i] : (uint32_t)buf[i];
        if (a > peak) peak = a;
    }
    mean /= (int32_t)WIN_LEN;
    result.level = (uint16_t)(peak > 32768u ? 32768u : peak);
    if (peak < LEVEL_GATE) {
        result.valid = false;
        return;
    }
    /* Normalized autocorrelation per lag, Q15 confidence.
     * score = corr / sqrt(e_head * e_tail), computed as
     * sqrt((corr/e_head) * (corr/e_tail)) in Q15 fixed-point. */
    /* conf2[lag] = Q15 of conf^2. Peak picking runs on conf2
     * (monotonic in conf, same local maxima; the 0.96 threshold
     * squares to 576/625) and only the three values around the
     * pick get the integer sqrt back to conf for parabolic
     * interpolation -- a sqrt per lag was measurable main-loop
     * time on the TUNER screen. */
    static int32_t conf2[LAG_MAX + 2];
    int32_t best2 = 0;
    /* Mean-subtract and scale in place so the correlation sums
     * fit int32: scaled peak <= 384, so |sample| <= 768 (the
     * mean is bounded by the peak) and every corr/energy sum is
     * <= 1500 * 768^2 < 2^31. That turns the ~1.1M-iteration
     * inner loop from int64 MACs (plus two mean subtractions per
     * iteration) into plain int32 MACs. The normalized conf is
     * scale-invariant; the only loss is amplitude quantization
     * to ~9 bits, far inside the host suite's cents tolerance.
     * Without this the analysis starved the TUNER screen to
     * 28 LCD frames/6 s on the chip emulator (tools-check floor
     * 30, other screens 61); e_head/e_tail also slide by one
     * sample per lag instead of re-summing inside the loop. */
    uint32_t scale_shift = 0;
    while ((peak >> scale_shift) > 384u) scale_shift++;
    int32_t round = scale_shift ? (1 << (scale_shift - 1u)) : 0;
    for (uint32_t i = 0; i < WIN_LEN; i++) {
        int32_t d = (int32_t)buf[i] - mean;
        buf[i] = (int16_t)(d >= 0 ? (d + round) >> scale_shift
                                  : -((-d + round) >> scale_shift));
    }
    int32_t e_head = 0, e_tail = 0;
    for (uint32_t i = 0; i < WIN_LEN - LAG_MIN; i++)
        e_head += (int32_t)buf[i] * buf[i];
    for (uint32_t i = LAG_MIN; i < WIN_LEN; i++)
        e_tail += (int32_t)buf[i] * buf[i];
    for (uint32_t lag = LAG_MIN; lag <= LAG_MAX; lag++) {
        int32_t corr = 0;
        uint32_t n = WIN_LEN - lag;
        const int16_t *a = buf, *b = buf + lag;
        uint32_t i = 0;
        for (; i + 4u <= n; i += 4u, a += 4, b += 4)
            corr += (int32_t)a[0] * b[0] + (int32_t)a[1] * b[1] +
                    (int32_t)a[2] * b[2] + (int32_t)a[3] * b[3];
        for (; i < n; i++)
            corr += (int32_t)*a++ * *b++;
        int32_t c2 = 0;
        if (corr > 0 && e_head > 0 && e_tail > 0) {
            int64_t r1 = ((int64_t)corr << 15) / e_head;
            int64_t r2 = ((int64_t)corr << 15) / e_tail;
            int64_t v = (r1 * r2) >> 15;        /* Q15 of conf^2 */
            c2 = v > 32768 ? 32768 : (int32_t)v;
        }
        conf2[lag] = c2;
        if (c2 > best2) best2 = c2;
        if (lag < LAG_MAX) { /* slide both energies to lag + 1 */
            e_head -= (int32_t)buf[n - 1] * buf[n - 1];
            e_tail -= (int32_t)buf[lag] * buf[lag];
        }
    }
    /* First strong local peak wins over a later octave-down peak. */
    uint32_t pick = 0;
    int32_t thresh = (best2 * 576) / 625; /* 0.96^2 of best2 */
    for (uint32_t lag = LAG_MIN + 1; lag < LAG_MAX; lag++) {
        if (conf2[lag] >= thresh && conf2[lag] >= conf2[lag - 1] &&
            conf2[lag] >= conf2[lag + 1]) {
            pick = lag;
            break;
        }
    }
    /* CONF_MIN_Q15 squared, in conf2 units. */
    if (!pick || conf2[pick] <
                     (CONF_MIN_Q15 * CONF_MIN_Q15) / 32768) {
        result.valid = false;
        return;
    }
    /* Parabolic interpolation around the peak, Q10 lag, on conf
     * (not conf2: interpolation on conf^2 is biased toward
     * longer lags, measured -14 cents at 452 Hz). Integer sqrt
     * of the three conf2 values around the pick. */
    int32_t yv[3];
    for (int k = 0; k < 3; k++) {
        uint32_t v = (uint32_t)conf2[pick - 1u + (uint32_t)k] << 15;
        uint32_t root = 0;
        for (uint32_t bit = 1u << 15; bit; bit >>= 1) {
            uint32_t trial = root + bit;
            if ((uint64_t)trial * trial <= v) root = trial;
        }
        yv[k] = (int32_t)root;
    }
    int32_t y0 = yv[0], y1 = yv[1], y2 = yv[2];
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
        static int16_t snap[WIN_LEN];
        /* Newest WIN_LEN samples, oldest first. */
        uint32_t start = (cap_pos + CAP_LEN - WIN_LEN) &
                         (CAP_LEN - 1u);
        for (uint32_t i = 0; i < WIN_LEN; i++)
            snap[i] = cap[(start + i) & (CAP_LEN - 1u)];
        cap_since = WIN_LEN - CAP_HOP;
        cap_ready = false;
        analyze(snap);
    }
    return &result;
}

/* ------------------------------------------------------------------ */
/* Looper (see flip_tools.h). Mu-law encode/decode are the standard
 * G.711 companding formulas in integer form, written from the
 * algorithm definition. State/length/phase are ISR-owned once
 * playing; transport calls from the main loop only flip state
 * words, snapshot the undo half, and (on close) crossfade the
 * head, which races at most a few playback samples on hardware
 * and is exact on host/emulator. */
static FLIP_POOL __attribute__((aligned(32)))
    uint8_t loop_buf[FLIP_LOOP_MAX_SAMPLES];

static uint8_t mulaw_encode(int16_t s)
{
    int32_t v = s;
    uint32_t sign = 0;
    if (v < 0) { sign = 0x80u; v = -v; }
    if (v > 32635) v = 32635;
    v += 132; /* bias */
    uint32_t exp = 7;
    for (uint32_t m = 0x4000u; !(v & m) && exp > 0; m >>= 1) exp--;
    uint32_t mant = ((uint32_t)v >> (exp + 3u)) & 0xFu;
    return (uint8_t)~(sign | (exp << 4) | mant);
}

static int16_t mulaw_decode(uint8_t u)
{
    u = (uint8_t)~u;
    int32_t v = (((int32_t)(u & 0xFu) << 3) + 132) << ((u >> 4) & 7u);
    v -= 132;
    return (int16_t)((u & 0x80u) ? -v : v);
}

static uint32_t loop_decim(void) { return 1u << (uint32_t)loop_mode; }
static uint8_t *loop_active(void)
{
    return loop_buf + loop_active_off;
}
static void loop_recompute_step(void)
{
    loop_step = ((uint32_t)loop_speed_pct << 16) /
                (100u * loop_decim());
}
static void fir_reset(void)
{
    memset(fir1_hist, 0, sizeof(fir1_hist));
    memset(fir2_hist, 0, sizeof(fir2_hist));
    fir2_hold = 0;
    decim_count = 0;
}
/* Binomial [1 6 15 20 15 6 1]/64 low-pass, one decimation
 * stage. Group delay 3 samples; cascaded for XL. */
static int16_t fir_push(int16_t *hist, int16_t x)
{
    hist[6] = hist[5]; hist[5] = hist[4]; hist[4] = hist[3];
    hist[3] = hist[2]; hist[2] = hist[1]; hist[1] = hist[0];
    hist[0] = x;
    int32_t sum = hist[0] + 6 * hist[1] + 15 * hist[2] +
                  20 * hist[3] + 15 * hist[4] + 6 * hist[5] +
                  hist[6];
    return (int16_t)((sum + 32) >> 6);
}
/* Filter the live sample for storage; returns the decimated
 * value and sets *store when this output sample lands on a
 * stored sample (record path). Overdub ignores *store and
 * uses the latest filtered value when the playhead index
 * changes. decim_count counts output samples since entry. */
static int16_t loop_filter_live(int16_t live, bool *store)
{
    uint32_t decim = loop_decim();
    *store = true;
    if (decim == 1u) return live;
    int16_t f1 = fir_push(fir1_hist, live);
    if (decim == 2u) {
        *store = (decim_count & 1u) == 0;
        return f1;
    }
    /* XL: second stage at half rate. */
    if ((decim_count & 1u) == 0)
        fir2_hold = fir_push(fir2_hist, f1);
    *store = (decim_count & 3u) == 0;
    return fir2_hold;
}

typedef enum { CLOSE_SNAP, CLOSE_BOUNDARY, CLOSE_CAP } close_kind_t;
static void loop_close(close_kind_t kind)
{
    uint32_t decim = loop_decim();
    if (kind == CLOSE_SNAP &&
        loop_quant == FLIP_LOOP_QUANT_OFF &&
        rec_out < FLIP_SAMPLE_RATE / 10u) {
        /* <100 ms free take: discard, as before. */
        loop_len = 0;
        loop_state = FLIP_LOOP_STOP;
        loop_pending = FLIP_LOOP_PEND_NONE;
        loop_crc_dirty = true;
        return;
    }
    if (loop_quant != FLIP_LOOP_QUANT_OFF) {
        uint32_t unit = grid_unit_len();
        uint32_t units;
        if (kind == CLOSE_CAP)
            units = rec_out / unit;         /* floor: fits cap */
        else if (kind == CLOSE_BOUNDARY)
            units = rec_out / unit;         /* exact by arming */
        else
            units = (rec_out + unit / 2u) / unit; /* nearest */
        if (units == 0 && kind != CLOSE_CAP) units = 1;
        if (units > 0) {
            uint32_t target = (units * unit + decim / 2u) / decim;
            if (target > FLIP_LOOP_MAX_SAMPLES)
                target = FLIP_LOOP_MAX_SAMPLES;
            if (target > loop_len) /* silence-pad (mu-law 0) */
                memset(loop_active() + loop_len, 0xFF,
                       target - loop_len);
            loop_len = target;
        }
    }
    if (loop_len < (FLIP_SAMPLE_RATE / 10u) / decim) {
        loop_len = 0;
        loop_state = FLIP_LOOP_STOP;
        loop_pending = FLIP_LOOP_PEND_NONE;
        loop_crc_dirty = true;
        return;
    }
    /* Crossfade tail into head (128 stored samples) so the wrap
     * does not click when the recording was not cut on a zero
     * crossing. */
    uint8_t *buf = loop_active();
    uint32_t n = loop_len < 256u ? loop_len / 2u : 128u;
    for (uint32_t i = 0; i < n; i++) {
        int32_t head = mulaw_decode(buf[i]);
        int32_t tail = mulaw_decode(buf[loop_len - n + i]);
        int32_t mix = (head * (int32_t)i + tail * (int32_t)(n - i)) /
                      (int32_t)n;
        buf[i] = mulaw_encode((int16_t)mix);
    }
    loop_phase = 0;
    loop_state = FLIP_LOOP_PLAY;
    loop_pending = FLIP_LOOP_PEND_NONE;
    loop_undo_avail = loop_redo_avail = false;
    loop_crc_dirty = true;
}

static void loop_start_rec(void)
{
    loop_active_off = 0;
    loop_len = 0;
    loop_phase = 0;
    rec_out = 0;
    loop_undo_avail = loop_redo_avail = false;
    fir_reset();
    loop_state = FLIP_LOOP_REC;
    loop_pending = FLIP_LOOP_PEND_NONE;
    loop_crc_dirty = true;
}
static void loop_start_play(void)
{
    loop_phase = 0;
    loop_state = FLIP_LOOP_PLAY;
    loop_pending = FLIP_LOOP_PEND_NONE;
}
/* Snapshot the active half for undo (main loop, while PLAY:
 * the ISR only reads the active half, so the copy cannot
 * tear). A loop longer than a half gets no snapshot. */
static void loop_snapshot(void)
{
    /* Arming overdub already replaces the previous undo
     * snapshot (the copy cannot wait for the ISR wrap), but
     * undo only becomes available once overdub actually
     * starts -- cancelling the arm leaves no undo. */
    loop_redo_avail = false;
    loop_undo_avail = false;
    if (loop_len <= FLIP_LOOP_HALF_SAMPLES)
        memcpy(loop_buf + (loop_active_off ^ FLIP_LOOP_HALF_SAMPLES),
               loop_active(), loop_len);
}
static void loop_enter_overdub(void)
{
    loop_undo_avail = loop_len <= FLIP_LOOP_HALF_SAMPLES;
    fir_reset();
    od_last_idx = UINT32_MAX;
    loop_state = FLIP_LOOP_OVERDUB;
    loop_pending = FLIP_LOOP_PEND_NONE;
    loop_crc_dirty = true;
}

uint8_t *flip_looper_arena_claim(uint32_t *cap_out)
{
    if (!loop_arena_claimed) {
        loop_state = FLIP_LOOP_STOP;
        loop_pending = FLIP_LOOP_PEND_NONE;
        loop_len = 0;
        loop_phase = 0;
        loop_active_off = 0;
        loop_undo_avail = loop_redo_avail = false;
        loop_importing = false;
        loop_crc_dirty = true;
        loop_arena_claimed = true;
    }
    if (cap_out) *cap_out = FLIP_LOOP_MAX_SAMPLES;
    return loop_buf;
}
void flip_looper_arena_release(void)
{
    loop_arena_claimed = false;
    loop_state = FLIP_LOOP_STOP;
    loop_pending = FLIP_LOOP_PEND_NONE;
    loop_len = 0;
    loop_phase = 0;
    loop_active_off = 0;
    loop_undo_avail = loop_redo_avail = false;
    loop_importing = false;
    loop_crc_dirty = true;
}
bool flip_looper_arena_claimed(void) { return loop_arena_claimed; }

void flip_looper_transport(void)
{
    if (loop_arena_claimed || loop_importing) return;
    bool quant = loop_quant != FLIP_LOOP_QUANT_OFF;
    switch (loop_pending) {
    case FLIP_LOOP_PEND_REC: loop_start_rec(); return;
    case FLIP_LOOP_PEND_PLAY: loop_start_play(); return;
    case FLIP_LOOP_PEND_CLOSE: loop_close(CLOSE_SNAP); return;
    case FLIP_LOOP_PEND_OVERDUB: loop_enter_overdub(); return;
    case FLIP_LOOP_PEND_EXIT_OVERDUB:
        loop_state = FLIP_LOOP_PLAY;
        loop_pending = FLIP_LOOP_PEND_NONE;
        return;
    case FLIP_LOOP_PEND_NONE: break;
    }
    switch (loop_state) {
    case FLIP_LOOP_STOP:
        if (loop_len) {
            if (quant) loop_pending = FLIP_LOOP_PEND_PLAY;
            else loop_start_play();
        } else {
            if (quant) loop_pending = FLIP_LOOP_PEND_REC;
            else loop_start_rec();
        }
        break;
    case FLIP_LOOP_REC:
        if (quant) loop_pending = FLIP_LOOP_PEND_CLOSE;
        else loop_close(CLOSE_SNAP);
        break;
    case FLIP_LOOP_PLAY:
        loop_snapshot();
        if (quant) loop_pending = FLIP_LOOP_PEND_OVERDUB;
        else loop_enter_overdub();
        break;
    case FLIP_LOOP_OVERDUB:
        if (quant) loop_pending = FLIP_LOOP_PEND_EXIT_OVERDUB;
        else loop_state = FLIP_LOOP_PLAY;
        break;
    }
}

void flip_looper_clear(void)
{
    if (loop_arena_claimed) return;
    loop_state = FLIP_LOOP_STOP;
    loop_pending = FLIP_LOOP_PEND_NONE;
    loop_len = 0;
    loop_phase = 0;
    loop_active_off = 0;
    loop_undo_avail = loop_redo_avail = false;
    loop_importing = false;
    loop_crc_dirty = true;
}

void flip_looper_stop_clear(void)
{
    if (loop_arena_claimed || loop_importing) return;
    if (loop_pending != FLIP_LOOP_PEND_NONE) {
        /* First press cancels the armed action (and stops
         * playback); the loop itself survives. */
        loop_pending = FLIP_LOOP_PEND_NONE;
        if (loop_state == FLIP_LOOP_PLAY ||
            loop_state == FLIP_LOOP_OVERDUB)
            loop_state = FLIP_LOOP_STOP;
        loop_phase = 0;
        return;
    }
    if (loop_state == FLIP_LOOP_STOP) {
        flip_looper_clear(); /* second press while stopped */
    } else if (loop_state == FLIP_LOOP_REC) {
        loop_close(CLOSE_SNAP);
        if (loop_state == FLIP_LOOP_PLAY)
            loop_state = FLIP_LOOP_STOP;
        loop_phase = 0;
    } else {
        loop_state = FLIP_LOOP_STOP;
        loop_phase = 0;
    }
}

static int loop_flip_half(bool undo)
{
    if (loop_arena_claimed || loop_importing ||
        loop_state == FLIP_LOOP_REC ||
        loop_pending != FLIP_LOOP_PEND_NONE)
        return -1;
    if (undo ? !loop_undo_avail : !loop_redo_avail) return -1;
    loop_active_off ^= FLIP_LOOP_HALF_SAMPLES;
    loop_undo_avail = !undo;
    loop_redo_avail = undo;
    if (loop_state == FLIP_LOOP_OVERDUB)
        loop_state = FLIP_LOOP_PLAY;
    if ((loop_phase >> 16) >= loop_len) loop_phase = 0;
    od_last_idx = UINT32_MAX;
    loop_crc_dirty = true;
    return 0;
}
int flip_looper_undo(void) { return loop_flip_half(true); }
int flip_looper_redo(void) { return loop_flip_half(false); }

int flip_looper_set_mode(flip_looper_mode_t mode)
{
    if (mode >= FLIP_LOOP_MODE_COUNT || loop_arena_claimed ||
        loop_importing || loop_len != 0 ||
        loop_state != FLIP_LOOP_STOP ||
        loop_pending != FLIP_LOOP_PEND_NONE)
        return -1;
    loop_mode = mode;
    loop_recompute_step();
    fir_reset();
    return 0;
}
void flip_looper_set_quant(flip_looper_quant_t quant)
{
    if (quant >= FLIP_LOOP_QUANT_COUNT) return;
    if (quant == loop_quant) return;
    bool was_off = loop_quant == FLIP_LOOP_QUANT_OFF;
    loop_quant = quant;
    if (was_off && quant != FLIP_LOOP_QUANT_OFF) {
        /* Enabling quantize starts a fresh, predictable grid;
         * from here the click and the loop share it. */
        grid_pos = grid_beat_pos = grid_unit_pos = 0;
        grid_beat = 0;
    } else {
        grid_unit_pos = grid_pos % grid_unit_len();
    }
    if (quant == FLIP_LOOP_QUANT_OFF)
        loop_pending = FLIP_LOOP_PEND_NONE; /* disarm, keep state */
}
void flip_looper_set_tempo(uint16_t bpm, uint8_t sig)
{
    if (bpm < 40u) bpm = 40u;
    if (bpm > 240u) bpm = 240u;
    if (sig < 1u) sig = 1u;
    if (sig > 12u) sig = 12u;
    if (bpm == loop_bpm && sig == loop_sig) return;
    loop_bpm = bpm;
    loop_sig = sig;
    grid_beat_len = (FLIP_SAMPLE_RATE * 60u) / bpm;
    grid_bar_len = grid_beat_len * sig;
    /* Tempo change re-grids the phase (documented). */
    grid_pos %= grid_bar_len;
    grid_beat = (uint8_t)(grid_pos / grid_beat_len);
    grid_beat_pos = grid_pos % grid_beat_len;
    grid_unit_pos = grid_pos % grid_unit_len();
}
void flip_looper_set_speed(uint8_t pct)
{
    if (pct < 50u) pct = 50u;
    if (pct > 150u) pct = 150u;
    loop_speed_pct = pct;
    loop_recompute_step();
}
void flip_looper_set_reverse(bool reverse) { loop_reverse = reverse; }
flip_looper_state_t flip_looper_state(void) { return loop_state; }
flip_looper_mode_t flip_looper_mode(void) { return loop_mode; }
flip_looper_quant_t flip_looper_quant(void) { return loop_quant; }
flip_looper_pending_t flip_looper_pending(void)
{
    return loop_pending;
}
uint8_t flip_looper_speed(void) { return loop_speed_pct; }
bool flip_looper_reverse(void) { return loop_reverse; }
bool flip_looper_undo_available(void) { return loop_undo_avail; }
bool flip_looper_redo_available(void) { return loop_redo_avail; }

uint32_t flip_looper_length_ms(void)
{
    return (loop_len * loop_decim() * 1000u) / FLIP_SAMPLE_RATE;
}
uint32_t flip_looper_max_ms(void)
{
    return (FLIP_LOOP_MAX_SAMPLES * loop_decim() * 1000u) /
           FLIP_SAMPLE_RATE;
}
uint32_t flip_looper_pos_pct(void)
{
    if (!loop_len) return 0;
    return ((loop_phase >> 16) * 100u) / loop_len;
}
void flip_looper_status(flip_looper_status_t *out)
{
    if (!out) return;
    out->state = loop_state;
    out->mode = loop_mode;
    out->quant = loop_quant;
    out->pending = loop_pending;
    out->speed_pct = loop_speed_pct;
    out->reverse = loop_reverse;
    out->undo_available = loop_undo_avail;
    out->redo_available = loop_redo_avail;
    out->undo_possible = loop_len <= FLIP_LOOP_HALF_SAMPLES;
    out->bpm = loop_bpm;
    out->sig = loop_sig;
    out->stored_samples = loop_len;
    out->length_ms = flip_looper_length_ms();
    out->max_ms = flip_looper_max_ms();
    out->bars_x100 = loop_len
        ? (loop_len * loop_decim() * 100u) / grid_bar_len : 0;
    out->pos_pct = flip_looper_pos_pct();
}

/* CRC32 (IEEE, bitwise; main-loop transfer/metadata only). */
static uint32_t loop_crc32_bytes(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^
                  (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return crc ^ 0xFFFFFFFFu;
}
uint32_t flip_looper_audio_crc32(void)
{
    if (loop_crc_dirty) {
        loop_crc_cache = loop_len
            ? loop_crc32_bytes(loop_active(), loop_len) : 0;
        loop_crc_dirty = false;
    }
    return loop_crc_cache;
}
int flip_looper_export_chunk(uint32_t offset, uint8_t *out,
                             uint32_t out_cap)
{
    if (!out || loop_arena_claimed || loop_importing ||
        loop_state == FLIP_LOOP_REC ||
        loop_state == FLIP_LOOP_OVERDUB ||
        loop_pending != FLIP_LOOP_PEND_NONE)
        return -1;
    if (offset >= loop_len) return 0;
    uint32_t n = loop_len - offset;
    if (n > out_cap) n = out_cap;
    memcpy(out, loop_active() + offset, n);
    return (int)n;
}
int flip_looper_import_begin(flip_looper_mode_t mode)
{
    if (mode >= FLIP_LOOP_MODE_COUNT || loop_arena_claimed)
        return -1;
    flip_looper_clear();
    loop_mode = mode;
    loop_recompute_step();
    loop_importing = true;
    return 0;
}
int flip_looper_import_chunk(uint32_t offset, const uint8_t *data,
                             uint32_t len)
{
    if (!loop_importing || !data ||
        offset > FLIP_LOOP_MAX_SAMPLES ||
        len > FLIP_LOOP_MAX_SAMPLES - offset)
        return -1;
    memcpy(loop_buf + offset, data, len);
    return 0;
}
int flip_looper_import_commit(uint32_t stored_samples,
                              uint32_t crc32)
{
    if (!loop_importing) return -1;
    loop_importing = false;
    uint32_t min_len = (FLIP_SAMPLE_RATE / 10u) / loop_decim();
    if (stored_samples < min_len ||
        stored_samples > FLIP_LOOP_MAX_SAMPLES ||
        loop_crc32_bytes(loop_buf, stored_samples) != crc32) {
        loop_len = 0;
        loop_state = FLIP_LOOP_STOP;
        loop_crc_dirty = true;
        return -1; /* no loop: a bad upload never half-loads */
    }
    loop_active_off = 0;
    loop_len = stored_samples;
    loop_phase = 0;
    loop_state = FLIP_LOOP_STOP;
    loop_pending = FLIP_LOOP_PEND_NONE;
    loop_undo_avail = loop_redo_avail = false;
    loop_crc_cache = crc32;
    loop_crc_dirty = false;
    return 0;
}

void flip_looper_audio(int16_t *out_l, int16_t *out_r, uint32_t nframes)
{
    if (!out_l || !out_r || loop_arena_claimed) {
        grid_block_fresh = false;
        return;
    }
    bool quant = loop_quant != FLIP_LOOP_QUANT_OFF;
    /* The shared grid runs while quantize is on OR the drum
     * machine is playing/armed; armed looper actions below
     * still land only under quantize. */
    bool grid_run = quant || drum_active();
    if (grid_run) {
        grid_block_pos = grid_pos;
        grid_block_beat_pos = grid_beat_pos;
        grid_block_beat = grid_beat;
        grid_block_fresh = true;
    } else {
        grid_block_fresh = false;
    }
    if (loop_state == FLIP_LOOP_STOP &&
        loop_pending == FLIP_LOOP_PEND_NONE) {
        if (grid_run) grid_advance_n(nframes); /* grid continuity */
        return;
    }
    for (uint32_t i = 0; i < nframes; i++) {
        /* Armed actions land on the grid boundary sample. */
        if (quant && grid_unit_pos == 0) {
            if (loop_pending == FLIP_LOOP_PEND_REC)
                loop_start_rec();
            else if (loop_pending == FLIP_LOOP_PEND_PLAY)
                loop_start_play();
            else if (loop_pending == FLIP_LOOP_PEND_CLOSE &&
                     rec_out >= grid_unit_len())
                loop_close(CLOSE_BOUNDARY);
        }
        int32_t live = ((int32_t)out_l[i] + (int32_t)out_r[i]) / 2;
        if (loop_state == FLIP_LOOP_REC) {
            bool store;
            int16_t v = loop_filter_live((int16_t)live, &store);
            decim_count++;
            rec_out++;
            if (store && loop_len < FLIP_LOOP_MAX_SAMPLES)
                loop_buf[loop_len++] = mulaw_encode(v);
            if (loop_len >= FLIP_LOOP_MAX_SAMPLES)
                loop_close(CLOSE_CAP);
        } else if (loop_len &&
                   (loop_state == FLIP_LOOP_PLAY ||
                    loop_state == FLIP_LOOP_OVERDUB)) {
            uint8_t *buf = loop_active();
            uint32_t idx = loop_phase >> 16;
            if (idx >= loop_len) idx = loop_len - 1u;
            uint32_t nxt = idx + 1u < loop_len ? idx + 1u : 0;
            int32_t a = mulaw_decode(buf[idx]);
            int32_t b = mulaw_decode(buf[nxt]);
            int32_t frac = (int32_t)(loop_phase & 0xFFFFu);
            int32_t play = a + (((b - a) * frac) >> 16);
            if (loop_state == FLIP_LOOP_OVERDUB) {
                bool store;
                int16_t v = loop_filter_live((int16_t)live,
                                             &store);
                decim_count++;
                /* Write once per stored sample per pass: at
                 * varispeed < 100% (or decimated modes) the
                 * playhead dwells on an index for several
                 * output samples, and decaying/adding on every
                 * one would compound. Skipped indices at high
                 * speed keep the old layer (documented). */
                if (idx != od_last_idx) {
                    int32_t old = mulaw_decode(buf[idx]);
                    buf[idx] = mulaw_encode(
                        sat16((old * 7) / 8 + v));
                    od_last_idx = idx;
                }
            }
            out_l[i] = sat16((int32_t)out_l[i] + play);
            out_r[i] = sat16((int32_t)out_r[i] + play);
            uint32_t span = loop_len << 16;
            bool wrapped = false;
            if (loop_reverse) {
                if (loop_phase >= loop_step) {
                    loop_phase -= loop_step;
                } else {
                    loop_phase += span - loop_step;
                    wrapped = true;
                }
            } else {
                loop_phase += loop_step;
                if (loop_phase >= span) {
                    loop_phase -= span;
                    wrapped = true;
                }
            }
            if (wrapped) {
                od_last_idx = UINT32_MAX;
                if (loop_pending == FLIP_LOOP_PEND_OVERDUB)
                    loop_enter_overdub();
                else if (loop_pending ==
                         FLIP_LOOP_PEND_EXIT_OVERDUB) {
                    loop_state = FLIP_LOOP_PLAY;
                    loop_pending = FLIP_LOOP_PEND_NONE;
                }
            }
        }
        if (grid_run) grid_advance_one();
    }
}

/* ------------------------------------------------------------------ */
/* Drum / backing machine (see flip_tools.h). Original fixed-point
 * synthesis, no samples: kick = pitch-enveloped shaped sine +
 * click, snare = high-passed noise + body tone, hat = high-passed
 * noise + metallic squares. Noise is a free-running xorshift32
 * (fixed seed at init, so host/emulator renders are deterministic;
 * hits differ because the generator never reseeds per trigger). */
static const char *const drum_names[FLIP_DRUM_PATTERN_COUNT] = {
    "ROCK", "POP", "FUNK", "METAL",
    "BALLAD", "REGGAE", "BOSSA", "SHUFFLE"
};
/* Velocity grids [pattern][voice][step], steps grouped in beats.
 * 0 = rest, 1 ghost, 2 normal, 3 accent; hat 4 = open hat. */
static const uint8_t drum_patterns[FLIP_DRUM_PATTERN_COUNT]
                                  [FLIP_DRUM_VOICES]
                                  [FLIP_DRUM_STEPS] = {
    { /* ROCK */
        { 3,0,0,0, 0,0,0,0, 3,0,2,0, 0,0,0,0 },
        { 0,0,0,0, 3,0,0,0, 0,0,0,0, 3,0,0,0 },
        { 3,0,2,0, 3,0,2,0, 3,0,2,0, 3,0,4,0 } },
    { /* POP */
        { 3,0,0,0, 0,0,2,0, 3,0,0,0, 0,0,2,0 },
        { 0,0,0,0, 3,0,0,0, 0,0,0,0, 3,0,0,1 },
        { 2,1,2,1, 2,1,2,1, 2,1,2,1, 2,1,2,1 } },
    { /* FUNK */
        { 3,0,0,2, 0,0,3,0, 0,0,2,0, 0,0,0,0 },
        { 0,0,0,0, 3,0,0,1, 0,0,1,0, 3,0,0,1 },
        { 3,1,2,1, 3,1,2,1, 3,1,2,1, 3,1,4,1 } },
    { /* METAL */
        { 3,0,2,0, 3,0,2,0, 3,0,2,0, 3,0,2,2 },
        { 0,0,0,0, 3,0,0,0, 0,0,0,0, 3,0,0,0 },
        { 4,0,0,0, 2,0,0,0, 4,0,0,0, 2,0,2,0 } },
    { /* BALLAD */
        { 2,0,0,0, 0,0,0,0, 2,0,0,0, 0,0,0,0 },
        { 0,0,0,0, 2,0,0,0, 0,0,0,0, 2,0,0,0 },
        { 1,0,0,0, 1,0,0,0, 1,0,0,0, 1,0,4,0 } },
    { /* REGGAE (one drop: kick+snare on beat 3) */
        { 0,0,0,0, 0,0,0,0, 3,0,0,0, 0,0,0,0 },
        { 0,0,0,0, 0,0,0,0, 3,0,0,0, 0,0,0,0 },
        { 1,0,2,0, 1,0,2,0, 1,0,2,0, 1,0,2,0 } },
    { /* BOSSA (surdo kick, clave-ish rim, soft 16th hat) */
        { 3,0,0,0, 0,0,2,0, 3,0,0,0, 0,0,2,0 },
        { 1,0,0,1, 0,0,1,0, 0,0,1,0, 1,0,0,0 },
        { 2,1,2,1, 2,1,2,1, 2,1,2,1, 2,1,2,1 } },
    { /* SHUFFLE (hat on the triplet-ish 16ths) */
        { 3,0,0,0, 0,0,0,0, 3,0,0,0, 0,0,0,0 },
        { 0,0,0,0, 3,0,0,0, 0,0,0,0, 3,0,0,0 },
        { 3,0,0,1, 3,0,0,1, 3,0,0,1, 3,0,0,1 } },
};

static uint32_t drum_noise_state;
static struct {
    uint32_t phase, inc, inc_target;
    int32_t env, click_env;
} drum_kick;
static struct {
    int32_t env, body_env, lp;
    uint32_t body_phase;
} drum_snare;
static struct {
    int32_t env, lp;
    uint32_t phase1, phase2;
    uint8_t decay_shift; /* closed 9, open 12 */
} drum_hat;
static int32_t drum_gain_q15; /* level percent as Q15 */

static void drum_voices_reset(void)
{
    drum_noise_state = 0x2545F491u;
    memset(&drum_kick, 0, sizeof(drum_kick));
    memset(&drum_snare, 0, sizeof(drum_snare));
    memset(&drum_hat, 0, sizeof(drum_hat));
    drum_hat.decay_shift = 9;
    drum_gain_q15 = (70 * 32768) / 100;
}
static int32_t drum_noise(void)
{
    uint32_t x = drum_noise_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    drum_noise_state = x;
    return (int32_t)(x >> 16) - 32768;
}
static const int32_t drum_vel_q15[4] = { 0, 15000, 24576, 32767 };
static void drum_trigger(uint8_t voice, uint8_t vel)
{
    if (!vel) return;
    if (voice == FLIP_DRUM_KICK) {
        drum_kick.phase = 0x40000000u; /* sine zero crossing */
        drum_kick.inc = (uint32_t)(((uint64_t)150u << 32) /
                                   FLIP_SAMPLE_RATE);
        drum_kick.inc_target = (uint32_t)(((uint64_t)48u << 32) /
                                          FLIP_SAMPLE_RATE);
        drum_kick.env = (23000 * drum_vel_q15[vel > 3 ? 3 : vel]) >> 15;
        drum_kick.click_env = drum_kick.env / 3;
    } else if (voice == FLIP_DRUM_SNARE) {
        drum_snare.env = (17000 * drum_vel_q15[vel > 3 ? 3 : vel]) >> 15;
        drum_snare.body_env = drum_snare.env / 2;
        drum_snare.body_phase = 0x40000000u;
    } else {
        bool open = vel >= 4;
        drum_hat.env = (10000 * drum_vel_q15[open ? 2 : vel]) >> 15;
        drum_hat.decay_shift = open ? 12 : 9;
    }
}
/* One sample of all voices; *hat_out is the hat alone (panned). */
static int32_t drum_render_sample(int32_t *hat_out)
{
    int32_t mix = 0;
    *hat_out = 0;
    if (drum_kick.env > 0) {
        uint32_t ph = drum_kick.phase >> 16;
        int32_t tri = ph < 32768u ? (int32_t)ph * 2 - 32768
                                  : 98304 - (int32_t)ph * 2;
        /* Sine-ish shaping: tri - tri^3/3 (Q15), rescaled. */
        int32_t shaped = tri - (int32_t)(((int64_t)tri * tri * tri
                                          >> 30) / 3);
        mix += (shaped * 3 / 2) * drum_kick.env >> 15;
        drum_kick.phase += drum_kick.inc;
        uint32_t diff = drum_kick.inc - drum_kick.inc_target;
        drum_kick.inc = drum_kick.inc_target + diff - (diff >> 10);
        drum_kick.env -= (drum_kick.env >> 11) + 1;
        if (drum_kick.env < 8) drum_kick.env = 0;
    }
    if (drum_kick.click_env > 0) {
        mix += drum_noise() * drum_kick.click_env >> 15;
        drum_kick.click_env -= (drum_kick.click_env >> 6) + 1;
        if (drum_kick.click_env < 8) drum_kick.click_env = 0;
    }
    if (drum_snare.env > 0) {
        int32_t n = drum_noise();
        drum_snare.lp += (n - drum_snare.lp) >> 3;
        mix += (n - drum_snare.lp) * drum_snare.env >> 15;
        uint32_t ph = drum_snare.body_phase >> 16;
        int32_t tri = ph < 32768u ? (int32_t)ph * 2 - 32768
                                  : 98304 - (int32_t)ph * 2;
        mix += tri * drum_snare.body_env >> 15;
        drum_snare.body_phase +=
            (uint32_t)(((uint64_t)185u << 32) / FLIP_SAMPLE_RATE);
        drum_snare.env -= (drum_snare.env >> 10) + 1;
        if (drum_snare.env < 8) drum_snare.env = 0;
        drum_snare.body_env -= (drum_snare.body_env >> 9) + 1;
        if (drum_snare.body_env < 8) drum_snare.body_env = 0;
    }
    if (drum_hat.env > 0) {
        int32_t n = drum_noise();
        drum_hat.lp += (n - drum_hat.lp) >> 2;
        int32_t metal = ((drum_hat.phase1 >> 31) ? 9000 : -9000) +
                        ((drum_hat.phase2 >> 31) ? 9000 : -9000);
        *hat_out = ((n - drum_hat.lp) / 2 + metal) *
                   drum_hat.env >> 15;
        drum_hat.phase1 +=
            (uint32_t)(((uint64_t)6200u << 32) / FLIP_SAMPLE_RATE);
        drum_hat.phase2 +=
            (uint32_t)(((uint64_t)8400u << 32) / FLIP_SAMPLE_RATE);
        drum_hat.env -= (drum_hat.env >> drum_hat.decay_shift) + 1;
        if (drum_hat.env < 8) drum_hat.env = 0;
    }
    return mix;
}
static bool drum_voices_active(void)
{
    return drum_kick.env > 0 || drum_kick.click_env > 0 ||
           drum_snare.env > 0 || drum_hat.env > 0;
}
static void drum_trigger_step(uint32_t k, uint32_t steps_per_bar)
{
    uint8_t step = (uint8_t)(k % FLIP_DRUM_STEPS);
    drum_step = step;
    uint8_t vel[FLIP_DRUM_VOICES];
    for (uint8_t v = 0; v < FLIP_DRUM_VOICES; v++)
        vel[v] = drum_patterns[drum_pattern][v][step];
    if (drum_fill && steps_per_bar >= 8u &&
        (drum_bar % 4u) == 3u && k >= steps_per_bar - 4u) {
        /* 4th-bar fill: snare crescendo over the last beat. */
        uint32_t f = k - (steps_per_bar - 4u); /* 0..3 */
        vel[FLIP_DRUM_SNARE] = (uint8_t)(f + 1u > 3u ? 3u : f + 1u);
        vel[FLIP_DRUM_HAT] = 0;
    }
    for (uint8_t v = 0; v < FLIP_DRUM_VOICES; v++)
        drum_trigger(v, vel[v]);
}

void flip_drum_set_playing(bool on)
{
    if (on) {
        if (drum_active()) return;
        drum_bar = 0;
        drum_step = 0;
        if (loop_quant != FLIP_LOOP_QUANT_OFF) {
            /* Shared grid already runs for the looper: arm to
             * the next bar instead of jumping its phase. */
            drum_armed = true;
            drum_playing = false;
        } else {
            grid_pos = grid_beat_pos = grid_unit_pos = 0;
            grid_beat = 0;
            drum_playing = true;
            drum_armed = false;
            drum_just_started = true;
        }
    } else {
        drum_playing = false;
        drum_armed = false;
        drum_just_started = false;
        /* Soft cut: tails decay out instead of clicking off. */
        drum_kick.env >>= 1;
        drum_snare.env >>= 1;
        drum_hat.env >>= 1;
    }
}
void flip_drum_toggle(void) { flip_drum_set_playing(!drum_active()); }
bool flip_drum_playing(void) { return drum_playing; }
bool flip_drum_armed(void) { return drum_armed; }
int flip_drum_set_pattern(uint8_t pattern)
{
    if (pattern >= FLIP_DRUM_PATTERN_COUNT) return -1;
    drum_pattern = pattern;
    return 0;
}
uint8_t flip_drum_pattern(void) { return drum_pattern; }
const char *flip_drum_pattern_name(uint8_t pattern)
{
    return pattern < FLIP_DRUM_PATTERN_COUNT ? drum_names[pattern]
                                             : "?";
}
uint8_t flip_drum_pattern_step(uint8_t pattern, uint8_t voice,
                               uint8_t step)
{
    if (pattern >= FLIP_DRUM_PATTERN_COUNT ||
        voice >= FLIP_DRUM_VOICES || step >= FLIP_DRUM_STEPS)
        return 0;
    return drum_patterns[pattern][voice][step];
}
void flip_drum_set_level(uint8_t pct)
{
    if (pct > 100u) pct = 100u;
    drum_level = pct;
    drum_gain_q15 = ((int32_t)pct * 32768) / 100;
}
uint8_t flip_drum_level(void) { return drum_level; }
void flip_drum_set_swing(uint8_t pct)
{
    if (pct > 50u) pct = 50u;
    drum_swing = pct;
}
uint8_t flip_drum_swing(void) { return drum_swing; }
void flip_drum_set_fill(bool on) { drum_fill = on; }
bool flip_drum_fill(void) { return drum_fill; }
uint8_t flip_drum_step(void) { return drum_step; }
void flip_drum_status(flip_drum_status_t *out)
{
    if (!out) return;
    out->playing = drum_playing;
    out->armed = drum_armed;
    out->pattern = drum_pattern;
    out->level = drum_level;
    out->swing = drum_swing;
    out->fill = drum_fill;
    out->step = drum_step;
    out->bpm = loop_bpm;
    out->sig = loop_sig;
    out->bar = drum_bar;
}

void flip_drum_audio(int16_t *out_l, int16_t *out_r, uint32_t nframes)
{
    bool active = drum_active();
    uint32_t start_pos = grid_pos;
    bool self_advance = false;
    if (active) {
        if (grid_block_fresh) {
            start_pos = grid_block_pos; /* looper/tools advanced */
        } else {
            self_advance = true; /* nobody advanced: we own it */
        }
    }
    grid_block_fresh = false; /* last grid consumer in the block */
    if (!out_l || !out_r) return;
    if (!active && !drum_voices_active()) return;

    uint32_t steps_per_bar = (uint32_t)loop_sig * 4u;
    uint32_t swing_samples =
        ((grid_beat_len / 4u) * drum_swing) / 100u;
    /* First step boundary at or after the block start (found
     * once per block; the sample loop only compares). Boundary
     * of step k: (k/4)*beat + ((k%4)*beat)/4 (+ swing on odd
     * 16ths), so 4 steps sum to the beat exactly. */
    uint32_t next_k = steps_per_bar;
    if (drum_playing) {
        for (uint32_t k = 0; k < steps_per_bar; k++) {
            uint32_t b = (k / 4u) * grid_beat_len +
                         ((k % 4u) * grid_beat_len) / 4u +
                         ((k & 1u) ? swing_samples : 0u);
            if (b >= start_pos) { next_k = k; break; }
        }
    }
    uint32_t pos = start_pos;
    for (uint32_t i = 0; i < nframes; i++) {
        if (drum_armed && pos == 0) {
            drum_armed = false;
            drum_playing = true;
            drum_bar = 0;
            drum_just_started = true;
            next_k = 0;
        }
        if (drum_playing) {
            if (pos == 0 && (i > 0 || next_k == 0)) {
                if (!drum_just_started) drum_bar++;
                drum_just_started = false;
                drum_trigger_step(0, steps_per_bar);
                next_k = 1;
            } else if (next_k < steps_per_bar) {
                uint32_t b = (next_k / 4u) * grid_beat_len +
                             ((next_k % 4u) * grid_beat_len) / 4u +
                             ((next_k & 1u) ? swing_samples : 0u);
                if (pos == b) {
                    drum_trigger_step(next_k, steps_per_bar);
                    next_k++;
                }
            }
        }
        int32_t hat = 0;
        int32_t mix = drum_render_sample(&hat);
        if (mix || hat) {
            int32_t l = ((mix + hat * 7 / 8) * drum_gain_q15) >> 15;
            int32_t r = ((mix + hat) * drum_gain_q15) >> 15;
            out_l[i] = sat16((int32_t)out_l[i] + l);
            out_r[i] = sat16((int32_t)out_r[i] + r);
        }
        pos++;
        if (pos >= grid_bar_len) pos = 0;
    }
    if (self_advance) grid_advance_n(nframes);
}
