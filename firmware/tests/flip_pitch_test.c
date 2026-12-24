/*
 * flip_pitch_test.c — Pitch/harmonizer verification (host).
 * Interval table for every mode/key/scale degree, wet-only
 * spectra (Goertzel) for octave/fifth/third both ways, mix and
 * on/off fade behaviour, silence/bounds, note-hold semantics,
 * and integration into the fx chain (dry + harmony pre-chain).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_pitch.h"
#include "flip_fx.h"
#include <stdio.h>
#include <string.h>
#include <math.h>

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

#define FS 44118.0
#define SEG 22059 /* 0.5 s analysis segment */

/* Goertzel power at freq over buf[0..n). */
static double power_at(const double *buf, int n, double freq)
{
    double w = 2.0 * 3.141592653589793 * freq / FS;
    double cw = cos(w), coeff = 2.0 * cw;
    double s0 = 0, s1 = 0, s2 = 0;
    for (int i = 0; i < n; i++) {
        s0 = buf[i] + coeff * s1 - s2;
        s2 = s1; s1 = s0;
    }
    return s1 * s1 + s2 * s2 - coeff * s1 * s2;
}

/* Segment-averaged Goertzel power (1024-sample segments):
 * the dual-tap crossfade is not pitch-synchronous, so a
 * sustained pure tone's harmony phase warbles window to
 * window and a single long Goertzel cancels it even though
 * the wet RMS is correct. Averaging short-segment power
 * measures the band energy honestly. */
static double power_at_avg_seg(const double *buf, int n, double freq,
                               int seg)
{
    double sum = 0;
    int segs = 0;
    for (int off = 0; off + seg <= n; off += seg) {
        sum += power_at(buf + off, seg, freq);
        segs++;
    }
    return segs ? sum / segs : 0;
}
static double power_at_avg(const double *buf, int n, double freq)
{
    return power_at_avg_seg(buf, n, freq, 1024);
}

/* Render wet-only sine through the shifter; returns segment
 * RMS and fills seg[] with the settled second half (Q21 -> 1.0
 * scale). note_midi < 0 = no note fed. */
static double seg_buf[SEG];
static double render_wet(uint8_t mode, uint8_t mix, double freq,
                         int note_midi, uint8_t key, uint8_t scale)
{
    static flip_pitch_t p;
    flip_pitch_params_t cfg = { 1, mode, mix, key, scale, 0, -2 };
    flip_pitch_init(&p, &cfg);
    if (note_midi >= 0) flip_pitch_set_note(&p, (uint8_t)note_midi, true);
    double sum = 0;
    for (int i = 0; i < 2 * SEG; i++) {
        double v = 0.5 * sin(2.0 * 3.141592653589793 * freq * i / FS);
        int32_t wet = flip_pitch_process(
            &p, (int32_t)(v * (double)FLIP_Q21_ONE));
        if (i >= SEG) {
            double o = (double)wet / (double)FLIP_Q21_ONE;
            seg_buf[i - SEG] = o;
            sum += o * o;
        }
    }
    return sqrt(sum / SEG);
}

int main(void)
{
    printf("pitch/harmonizer test\n");

    /* ---- interval table ---- */
    CHECK(flip_pitch_interval_semitones(FLIP_PITCH_OCT_DOWN, 0, 0, 60, true) == -12 &&
          flip_pitch_interval_semitones(FLIP_PITCH_OCT_UP, 0, 0, 60, true) == 12 &&
          flip_pitch_interval_semitones(FLIP_PITCH_FIFTH_UP, 0, 0, 60, true) == 7 &&
          flip_pitch_interval_semitones(FLIP_PITCH_FIFTH_DOWN, 0, 0, 60, true) == -7,
          "octave/fifth intervals fixed");
    /* C major thirds up: C D E F G A B -> 4 3 3 4 4 3 3 */
    {
        static const uint8_t pcs[7] = { 0, 2, 4, 5, 7, 9, 11 };
        static const int up[7] = { 4, 3, 3, 4, 4, 3, 3 };
        static const int down[7] = { -3, -3, -4, -3, -3, -4, -4 };
        bool ok = true;
        for (int i = 0; i < 7; i++) {
            if (flip_pitch_interval_semitones(FLIP_PITCH_THIRD_UP, 0,
                    FLIP_PITCH_SCALE_MAJOR, (uint8_t)(60 + pcs[i]),
                    true) != up[i]) ok = false;
            if (flip_pitch_interval_semitones(FLIP_PITCH_THIRD_DOWN, 0,
                    FLIP_PITCH_SCALE_MAJOR, (uint8_t)(60 + pcs[i]),
                    true) != down[i]) ok = false;
        }
        CHECK(ok, "C major diatonic thirds up/down per degree");
    }
    /* A minor thirds up: A B C D E F G -> 3 3 4 3 3 4 4 */
    {
        static const uint8_t pcs[7] = { 9, 11, 0, 2, 4, 5, 7 };
        static const int up[7] = { 3, 3, 4, 3, 3, 4, 4 };
        bool ok = true;
        for (int i = 0; i < 7; i++)
            if (flip_pitch_interval_semitones(FLIP_PITCH_THIRD_UP, 9,
                    FLIP_PITCH_SCALE_MINOR, (uint8_t)(60 + pcs[i]),
                    true) != up[i]) ok = false;
        CHECK(ok, "A minor diatonic thirds up per degree");
    }
    /* Every key: a scale note's third lands in the scale. */
    {
        bool ok = true;
        for (int key = 0; key < 12; key++)
            for (int scale = 0; scale < 2; scale++) {
                static const uint8_t maj[7] = {0,2,4,5,7,9,11};
                static const uint8_t min[7] = {0,2,3,5,7,8,10};
                const uint8_t *set = scale ? min : maj;
                for (int d = 0; d < 7; d++) {
                    uint8_t midi = (uint8_t)(60 + ((key + set[d]) % 12));
                    int semi = flip_pitch_interval_semitones(
                        FLIP_PITCH_THIRD_UP, (uint8_t)key,
                        (uint8_t)scale, midi, true);
                    int rel = ((midi % 12) + semi - key) % 12;
                    if (rel < 0) rel += 12;
                    bool in = false;
                    for (int i = 0; i < 7; i++) in |= set[i] == rel;
                    if (!in || (semi != 3 && semi != 4)) ok = false;
                }
            }
        CHECK(ok, "thirds land in scale for all 12 keys x major/minor");
    }
    CHECK(flip_pitch_interval_semitones(FLIP_PITCH_THIRD_UP, 0,
              FLIP_PITCH_SCALE_CHROMATIC, 60, true) == 4 &&
          flip_pitch_interval_semitones(FLIP_PITCH_THIRD_DOWN, 0,
              FLIP_PITCH_SCALE_CHROMATIC, 60, true) == -4 &&
          flip_pitch_interval_semitones(FLIP_PITCH_THIRD_UP, 0,
              FLIP_PITCH_SCALE_MAJOR, 60, false) == 4,
          "chromatic/no-note third falls back to major third");
    {
        flip_pitch_params_t third = { 1, FLIP_PITCH_THIRD_UP, 50, 0,
                                      FLIP_PITCH_SCALE_MAJOR, 0, -2 };
        flip_pitch_params_t oct = third; oct.mode = FLIP_PITCH_OCT_UP;
        flip_pitch_params_t off = third; off.on = 0;
        flip_pitch_params_t chrom = third;
        chrom.scale = FLIP_PITCH_SCALE_CHROMATIC;
        CHECK(flip_pitch_needs_note(&third) &&
              !flip_pitch_needs_note(&oct) &&
              !flip_pitch_needs_note(&off) &&
              !flip_pitch_needs_note(&chrom),
              "needs_note only for diatonic thirds while on");
    }

    /* ---- wet spectra: 220 Hz in ---- */
    struct { uint8_t mode; double want; const char *name; } cases[] = {
        { FLIP_PITCH_OCT_UP, 440.0, "octave up 220->440" },
        { FLIP_PITCH_OCT_DOWN, 110.0, "octave down 220->110" },
        { FLIP_PITCH_FIFTH_UP, 329.63, "fifth up 220->329.6" },
        { FLIP_PITCH_FIFTH_DOWN, 146.83, "fifth down 220->146.8" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        double rms = render_wet(cases[i].mode, 100, 220.0, -1, 0,
                                FLIP_PITCH_SCALE_MAJOR);
        double pw = power_at_avg(seg_buf, SEG, cases[i].want);
        double pd = power_at_avg(seg_buf, SEG, 220.0);
        printf("  %s: rms %.3f P(want)/P(dry) %.1f\n",
               cases[i].name, rms, pw / (pd + 1e-12));
        CHECK(rms > 0.15 && pw > 8.0 * pd, cases[i].name);
    }
    /* Diatonic third: A3 (220 Hz, midi 57) in C major -> C4
     * (+3, 261.63 Hz); third down -> F3 (-4, 174.61 Hz). */
    {
        double rms = render_wet(FLIP_PITCH_THIRD_UP, 100, 220.0, 57, 0,
                                FLIP_PITCH_SCALE_MAJOR);
        double pw = power_at_avg_seg(seg_buf, SEG, 261.63, 4096);
        double p4 = power_at_avg_seg(seg_buf, SEG, 277.18, 4096);
        printf("  third up A->C: rms %.3f P(C)/P(C#) %.1f\n",
               rms, pw / (p4 + 1e-12));
        CHECK(rms > 0.15 && pw > 8.0 * p4,
              "diatonic third up picks minor third in C major");
        rms = render_wet(FLIP_PITCH_THIRD_DOWN, 100, 220.0, 57, 0,
                         FLIP_PITCH_SCALE_MAJOR);
        pw = power_at_avg(seg_buf, SEG, 174.61);
        double pd = power_at_avg(seg_buf, SEG, 220.0);
        CHECK(rms > 0.15 && pw > 8.0 * pd,
              "diatonic third down A->F");
    }

    /* ---- mix / on-off / silence / bounds ---- */
    {
        double full = render_wet(FLIP_PITCH_OCT_UP, 100, 220.0, -1, 0, 0);
        double half = render_wet(FLIP_PITCH_OCT_UP, 50, 220.0, -1, 0, 0);
        double zero = render_wet(FLIP_PITCH_OCT_UP, 0, 220.0, -1, 0, 0);
        printf("  mix rms 100/50/0: %.3f %.3f %.4f\n", full, half, zero);
        CHECK(half > full * 0.4 && half < full * 0.6 && zero < 0.001,
              "mix scales wet linearly, mix 0 is silent");
    }
    {
        static flip_pitch_t p;
        flip_pitch_params_t cfg = { 1, FLIP_PITCH_OCT_UP, 100, 0, 0, 0, -2 };
        flip_pitch_init(&p, &cfg);
        int32_t peak = 0;
        for (int i = 0; i < 44118; i++) {
            /* Deterministic full-scale-ish square + sweep. */
            int32_t x = (i % 200 < 100) ? (FLIP_Q21_ONE - 1)
                                        : -(FLIP_Q21_ONE - 1);
            int32_t wet = flip_pitch_process(&p, x);
            int32_t a = wet < 0 ? -wet : wet;
            if (a > peak) peak = a;
        }
        CHECK(peak <= FLIP_Q21_ONE + FLIP_Q21_ONE / 16,
              "wet bounded at full-scale input");
        /* Silence in -> exact silence out (flush-to-zero). */
        int32_t last = 1;
        for (int i = 0; i < 44118; i++)
            last = flip_pitch_process(&p, 0);
        CHECK(last == 0, "silence in, silence out");
        /* Off fades to exact zero. */
        cfg.on = 0;
        flip_pitch_set_params(&p, &cfg);
        for (int i = 0; i < 44118; i++) {
            double v = 0.5 * sin(2.0 * 3.141592653589793 * 220.0 * i / FS);
            last = flip_pitch_process(
                &p, (int32_t)(v * (double)FLIP_Q21_ONE));
        }
        CHECK(last == 0 && p.gain_q21 == 0, "off fades wet to zero");
    }
    /* Note hold: dropout keeps interval, new note retargets. */
    {
        static flip_pitch_t p;
        flip_pitch_params_t cfg = { 1, FLIP_PITCH_THIRD_UP, 50, 0,
                                    FLIP_PITCH_SCALE_MAJOR, 0, -2 };
        flip_pitch_init(&p, &cfg);
        flip_pitch_set_note(&p, 64, true); /* E -> G, +3 */
        bool ok = p.semitones == 3 && p.note_valid;
        flip_pitch_set_note(&p, 0, false);
        ok &= p.semitones == 3 && !p.note_valid && p.note_midi == 64;
        flip_pitch_set_note(&p, 60, true); /* C -> E, +4 */
        ok &= p.semitones == 4;
        CHECK(ok, "note dropout holds interval, new note retargets");
    }
    /* Names never NULL, clamp garbage config. */
    {
        static flip_pitch_t p;
        flip_pitch_params_t bad = { 7, 99, 250, 99, 99, 250, 99 };
        flip_pitch_init(&p, &bad);
        CHECK(p.cfg.on == 1 && p.cfg.mode == FLIP_PITCH_OCT_UP &&
              p.cfg.mix == 100 && p.cfg.key == 0 &&
              p.cfg.scale == FLIP_PITCH_SCALE_MAJOR &&
              flip_pitch_mode_name(99)[0] == '?' &&
              flip_pitch_key_name(0)[0] == 'C',
              "garbage config clamped, names safe");
    }

    /* ---- fx chain integration: dry + octave harmony ---- */
    {
        static flip_fx_chain_t fx;
        flip_fx_params_t p;
        memset(&p, 0, sizeof(p));
        p.enabled = 0; p.input_gain = 50; p.master = 100;
        p.bass = p.mid = p.treble = 50;
        p.eq_low = p.eq_mid = p.eq_high = 50;
        p.delay_ms = 380;
        for (int i = 0; i < 8; i++) p.order[i] = (uint8_t)i;
        p.pitch.on = 1; p.pitch.mode = FLIP_PITCH_OCT_UP;
        p.pitch.mix = 100;
        flip_fx_init(&fx, &p);
        static double out[SEG];
        for (int i = 0; i < 2 * SEG; i++) {
            int16_t in = (int16_t)(8000.0 *
                sin(2.0 * 3.141592653589793 * 220.0 * i / FS));
            int16_t ol, orr;
            flip_fx_process(&fx, &in, &in, &ol, &orr, 1);
            if (i >= SEG) out[i - SEG] = ol / 32768.0;
        }
        double p440 = power_at_avg(out, SEG, 440.0);
        double p220 = power_at_avg(out, SEG, 220.0);
        printf("  fx chain P(440)/P(220) %.2f\n", p440 / (p220 + 1e-12));
        CHECK(p440 > 0.25 * p220 && flip_fx_pitch_semitones(&fx) == 12,
              "fx chain carries dry + octave harmony");
        /* Pitch off: no 440 component beyond chain harmonics
         * (all blocks off, so near-zero). */
        p.pitch.on = 0;
        flip_fx_init(&fx, &p);
        for (int i = 0; i < 2 * SEG; i++) {
            int16_t in = (int16_t)(8000.0 *
                sin(2.0 * 3.141592653589793 * 220.0 * i / FS));
            int16_t ol, orr;
            flip_fx_process(&fx, &in, &in, &ol, &orr, 1);
            if (i >= SEG) out[i - SEG] = ol / 32768.0;
        }
        p440 = power_at_avg(out, SEG, 440.0);
        p220 = power_at_avg(out, SEG, 220.0);
        CHECK(p440 < 0.01 * p220, "pitch off adds no harmony");
    }

    printf(failures ? "PITCH FAIL (%d)\n" : "PITCH PASS\n", failures);
    return failures ? 1 : 0;
}
