/*
 * flip_drum_test.c — Drum/backing machine: patterns, original
 * kick/snare/hat synthesis, shared metronome/looper grid sync,
 * swing, 4th-bar fill, quantize-armed start.
 * Standalone against dsp/flip_tools.c (same source as chip).
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flip_hal.h"
#include "flip_tools.h"

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failures++; } \
    else printf("  ok: %s\n", msg); \
} while (0)

#define BLK 512u
#define CAP (9u * 44118u) /* > 4 bars at 120 BPM */
static int16_t cap_l[CAP], cap_r[CAP];
static int16_t blk_l[BLK], blk_r[BLK];

/* Render n samples of silence through the app block order
 * (looper -> tools click -> drums) into cap_l/cap_r. */
static void render(uint32_t n, bool metro_on)
{
    uint32_t done = 0;
    while (done < n) {
        uint32_t m = n - done > BLK ? BLK : n - done;
        memset(blk_l, 0, sizeof(blk_l));
        memset(blk_r, 0, sizeof(blk_r));
        flip_looper_audio(blk_l, blk_r, m);
        flip_tools_audio(NULL, NULL, blk_l, blk_r, m,
                         false, metro_on, 120, 4);
        flip_drum_audio(blk_l, blk_r, m);
        memcpy(cap_l + done, blk_l, m * sizeof(int16_t));
        memcpy(cap_r + done, blk_r, m * sizeof(int16_t));
        done += m;
    }
}
static int peak_range(uint32_t from, uint32_t to)
{
    int peak = 0;
    for (uint32_t i = from; i < to; i++)
        if (abs(cap_l[i]) > peak) peak = abs(cap_l[i]);
    return peak;
}
static void reset_all(void)
{
    flip_tools_init();
    flip_looper_set_tempo(120, 4);
}

int main(void)
{
    printf("flip_drum_test\n");
    flip_drum_status_t st;
    const uint32_t beat = 22059;      /* 120 BPM at 44118 Hz */
    const uint32_t bar = beat * 4;    /* 88236 */
    const uint32_t step = beat / 4;   /* 5514 (boundary floor) */

    /* Defaults + pattern table sanity. */
    reset_all();
    flip_drum_status(&st);
    CHECK(!st.playing && !st.armed && st.pattern == 0 &&
          st.level == 70 && st.swing == 0 && st.fill &&
          st.bpm == 120 && st.sig == 4,
          "defaults: ROCK, level 70, swing 0, fill on, stopped");
    bool table_ok = true;
    for (uint8_t p = 0; p < FLIP_DRUM_PATTERN_COUNT; p++) {
        int hits[FLIP_DRUM_VOICES] = { 0, 0, 0 };
        for (uint8_t v = 0; v < FLIP_DRUM_VOICES; v++)
            for (uint8_t s2 = 0; s2 < FLIP_DRUM_STEPS; s2++) {
                uint8_t vel = flip_drum_pattern_step(p, v, s2);
                if (vel > (v == FLIP_DRUM_HAT ? 4 : 3))
                    table_ok = false;
                if (vel) hits[v]++;
            }
        if (!hits[0] || !hits[1] || !hits[2]) table_ok = false;
        if (!flip_drum_pattern_name(p)[0]) table_ok = false;
    }
    CHECK(table_ok, "every pattern has kick+snare+hat, sane vels");
    CHECK(flip_drum_set_pattern(FLIP_DRUM_PATTERN_COUNT) == -1 &&
          flip_drum_pattern() == 0, "invalid pattern rejected");
    flip_drum_set_level(200);
    flip_drum_set_swing(200);
    CHECK(flip_drum_level() == 100 && flip_drum_swing() == 50,
          "level/swing clamp");
    flip_drum_set_level(70);
    flip_drum_set_swing(0);

    /* Silence when stopped; ROCK onsets land on the grid. */
    render(bar, false);
    CHECK(peak_range(0, bar) == 0, "stopped drums are silent");
    flip_drum_toggle();
    CHECK(flip_drum_playing() && !flip_drum_armed(),
          "quantize off: starts at once on step 0");
    render(bar, false);
    printf("  rock peaks step0=%d snare4=%d kick8=%d gap=%d\n",
           peak_range(0, step), peak_range(beat, beat + step),
           peak_range(2 * beat, 2 * beat + step),
           peak_range(3 * step + 2000, beat));
    CHECK(peak_range(0, 2000) > 12000, "kick audible at sample 0");
    CHECK(peak_range(beat, beat + 2000) > 9000,
          "snare on beat 2 boundary (sample 22059)");
    CHECK(peak_range(2 * beat, 2 * beat + 2000) > 12000,
          "kick on beat 3 boundary");
    CHECK(peak_range(3 * step + 2000, beat) < 1500,
          "gap before snare is quiet (no early trigger)");
    flip_drum_status(&st);
    CHECK(st.bar == 0 && st.step == 15,
          "last step of first bar after one bar rendered");

    /* Determinism: identical render from a fresh init. */
    static int16_t first[CAP];
    memcpy(first, cap_l, bar * sizeof(int16_t));
    render(512, false); /* first samples of bar 2 */
    flip_drum_status(&st);
    CHECK(st.bar == 1 && st.step == 0,
          "bar counter wraps on the next bar boundary");
    reset_all();
    flip_drum_toggle();
    render(bar, false);
    CHECK(memcmp(first, cap_l, bar * sizeof(int16_t)) == 0,
          "render is deterministic (fixed noise seed)");

    /* Every pattern is audible over one bar, none rails stuck. */
    bool all_audible = true, no_rail = true;
    for (uint8_t p = 0; p < FLIP_DRUM_PATTERN_COUNT; p++) {
        reset_all();
        (void)flip_drum_set_pattern(p);
        flip_drum_toggle();
        render(bar, false);
        if (peak_range(0, bar) < 6000) all_audible = false;
        int rails = 0;
        for (uint32_t i = 0; i < bar; i++)
            if (cap_l[i] == 32767 || cap_l[i] == -32768) rails++;
        if (rails > 64) no_rail = false;
        printf("  pattern %-7s peak %d rails %d\n",
               flip_drum_pattern_name(p), peak_range(0, bar), rails);
    }
    CHECK(all_audible, "all 8 patterns audible");
    CHECK(no_rail, "no pattern rails the output");

    /* Level 0 is silent but playing; level scales the peak. */
    reset_all();
    flip_drum_set_level(0);
    flip_drum_toggle();
    render(beat, false);
    CHECK(flip_drum_playing() && peak_range(0, beat) == 0,
          "level 0: playing but silent");
    reset_all();
    flip_drum_set_level(35);
    flip_drum_toggle();
    render(beat, false);
    int peak35 = peak_range(0, beat);
    reset_all();
    flip_drum_set_level(70);
    flip_drum_toggle();
    render(beat, false);
    int peak70 = peak_range(0, beat);
    CHECK(peak35 > 4000 && peak70 > peak35 * 3 / 2,
          "level scales output");

    /* Stop: tails decay to silence, no new triggers. */
    flip_drum_toggle();
    CHECK(!flip_drum_playing(), "toggle stops");
    render(44118, false);
    CHECK(peak_range(22059, 44118) == 0,
          "tails decay to silence after stop");

    /* Swing delays odd 16ths: SHUFFLE ghost hat on step 3. */
    reset_all();
    (void)flip_drum_set_pattern(7); /* SHUFFLE */
    flip_drum_toggle();
    render(beat, false);
    int straight = peak_range(3 * step, 3 * step + 700);
    reset_all();
    (void)flip_drum_set_pattern(7);
    flip_drum_set_swing(50);
    flip_drum_toggle();
    render(beat, false);
    int swung_early = peak_range(3 * step, 3 * step + 700);
    int swung_late = peak_range(3 * step + step / 2,
                                3 * step + step / 2 + 700);
    printf("  swing ghost straight=%d swung-early=%d swung-late=%d\n",
           straight, swung_early, swung_late);
    CHECK(straight > 800 && swung_early < straight / 2 &&
          swung_late > 800,
          "swing 50 delays odd 16th by half a step");

    /* Fill: 4th bar last step is a snare hit only with fill on. */
    reset_all();
    flip_drum_set_fill(false);
    flip_drum_toggle();
    render(4 * bar, false);
    int nofill = peak_range(4 * bar - step, 4 * bar);
    reset_all();
    flip_drum_set_fill(true);
    flip_drum_toggle();
    render(4 * bar, false);
    int fill = peak_range(4 * bar - step, 4 * bar);
    printf("  fill last-step peak off=%d on=%d\n", nofill, fill);
    CHECK(fill > 9000 && fill > nofill * 2,
          "4th-bar fill snare crescendo lands on last step");

    /* Quantize on: start arms to the next bar boundary. */
    reset_all();
    flip_looper_set_quant(FLIP_LOOP_QUANT_BAR);
    render(beat, false); /* grid runs 1 beat into the bar */
    flip_drum_toggle();
    CHECK(flip_drum_armed() && !flip_drum_playing(),
          "quantize on: drum start arms to next bar");
    render(bar - beat - 512, false);
    CHECK(flip_drum_armed() && peak_range(0, bar - beat - 512) == 0,
          "armed drums stay silent until the bar");
    render(1024, false);
    CHECK(flip_drum_playing() && peak_range(512, 1024) > 8000,
          "drums start exactly on the bar boundary");
    flip_drum_toggle();
    CHECK(!flip_drum_playing() && !flip_drum_armed(),
          "toggle stops quantize-armed drums");

    /* Armed cancel: toggling while armed disarms. */
    reset_all();
    flip_looper_set_quant(FLIP_LOOP_QUANT_BEAT);
    render(1000, false);
    flip_drum_toggle();
    flip_drum_toggle();
    render(bar, false);
    CHECK(!flip_drum_playing() && peak_range(2000, bar) == 0,
          "toggle while armed cancels the start");

    /* Click + drums share the grid: with drum level 0 the click
     * accents land on the same boundaries the kick would. */
    reset_all();
    flip_drum_set_level(0);
    flip_drum_toggle();
    render(bar, true);
    CHECK(peak_range(0, 2000) > 6000 &&
          peak_range(beat, beat + 2000) > 3000 &&
          peak_range(2 * beat, 2 * beat + 2000) > 3000,
          "metronome click synced to drum grid");
    CHECK(flip_tools_metro_beat() == 0,
          "beat indicator back to 0 after one bar");

    /* Looper + drums armed together start on the same bar. */
    reset_all();
    flip_looper_set_quant(FLIP_LOOP_QUANT_BAR);
    render(beat, false);
    flip_looper_transport(); /* arm REC */
    flip_drum_toggle();      /* arm drums */
    CHECK(flip_looper_pending() == FLIP_LOOP_PEND_REC &&
          flip_drum_armed(), "looper and drums both armed");
    render(bar - beat + 1024, false);
    CHECK(flip_looper_state() == FLIP_LOOP_REC &&
          flip_drum_playing(),
          "loop record and drums start on the same bar");

    /* Drum audio alone advances the grid (NAM path: looper
     * skipped, click off). */
    reset_all();
    flip_drum_toggle();
    uint32_t done = 0;
    while (done < bar + 512) {
        memset(blk_l, 0, sizeof(blk_l));
        memset(blk_r, 0, sizeof(blk_r));
        flip_drum_audio(blk_l, blk_r, BLK);
        done += BLK;
    }
    flip_drum_status(&st);
    CHECK(st.playing && st.bar == 1,
          "drum_audio alone keeps the grid running");

    /* Tempo change mid-play re-grids and keeps playing. */
    reset_all();
    flip_drum_toggle();
    render(beat, false);
    flip_looper_set_tempo(60, 4);
    render(44118, false);
    flip_drum_status(&st);
    CHECK(st.playing && st.bpm == 60 && peak_range(0, 44118) > 6000,
          "tempo change to 60 BPM keeps drums playing");

    /* 3/4: bar is 12 steps, wraps after 3 beats. */
    reset_all();
    flip_looper_set_tempo(120, 3);
    flip_drum_toggle();
    render(3 * beat + 512, false);
    flip_drum_status(&st);
    CHECK(st.sig == 3 && st.bar == 1,
          "3/4 bar wraps after 3 beats");

    printf(failures ? "flip_drum_test: %d FAILURES\n"
                    : "flip_drum_test: PASS\n", failures);
    return failures ? 1 : 0;
}
