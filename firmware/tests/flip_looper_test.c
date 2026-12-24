/*
 * flip_looper_test.c — Looper expansion (block 2): HI/LONG/XL
 * decimation modes, quantize-to-grid transport, ping-pong
 * undo/redo, editor import/export, NAM arena respect.
 * Standalone against dsp/flip_tools.c (same source as chip).
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "flip_hal.h"
#include "flip_tools.h"

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failures++; } \
    else printf("  ok: %s\n", msg); \
} while (0)

#define BLK 512u
static int16_t out_l[BLK], out_r[BLK];

/* Feed n output samples of a sine (freq Hz, amp) as the live
 * post-chain signal through flip_looper_audio. Phase is
 * continuous across calls via a static counter. */
static uint32_t feed_phase;
static void feed(uint32_t n, double freq, double amp)
{
    while (n) {
        uint32_t m = n > BLK ? BLK : n;
        for (uint32_t i = 0; i < m; i++) {
            int16_t v = (int16_t)(amp * sin(6.283185307 * freq *
                          (double)(feed_phase + i) / 44118.0));
            out_l[i] = v;
            out_r[i] = v;
        }
        feed_phase += m;
        flip_looper_audio(out_l, out_r, m);
        n -= m;
    }
}
/* Playback peak over n samples of silent input. */
static int play_peak(uint32_t n)
{
    int peak = 0;
    while (n) {
        uint32_t m = n > BLK ? BLK : n;
        memset(out_l, 0, sizeof(out_l));
        memset(out_r, 0, sizeof(out_r));
        flip_looper_audio(out_l, out_r, m);
        for (uint32_t i = 0; i < m; i++)
            if (abs(out_l[i]) > peak) peak = abs(out_l[i]);
        n -= m;
    }
    return peak;
}
static void reset_all(void)
{
    flip_tools_init();
    feed_phase = 0;
}

int main(void)
{
    printf("flip_looper_test\n");
    flip_looper_status_t st;

    /* HI baseline: 0.5 s rec/play/overdub, short take discard. */
    reset_all();
    flip_looper_transport();
    CHECK(flip_looper_state() == FLIP_LOOP_REC, "HI rec starts");
    feed(22059, 440, 8000);
    flip_looper_transport();
    CHECK(flip_looper_state() == FLIP_LOOP_PLAY &&
          flip_looper_length_ms() == 500, "HI loop 500 ms");
    int peak_hi = play_peak(44118);
    CHECK(peak_hi > 6000, "HI playback audible");
    flip_looper_stop_clear();
    flip_looper_stop_clear();
    CHECK(flip_looper_length_ms() == 0, "HI clear");
    flip_looper_transport();
    feed(1000, 440, 8000);
    flip_looper_transport();
    CHECK(flip_looper_state() == FLIP_LOOP_STOP &&
          flip_looper_length_ms() == 0, "short take discarded");

    /* Mode caps: LONG 6 s and XL 12 s auto-close at the cap. */
    reset_all();
    CHECK(flip_looper_set_mode(FLIP_LOOP_MODE_LONG) == 0 &&
          flip_looper_max_ms() == 6000, "LONG mode 6 s cap");
    flip_looper_transport();
    feed(7u * 44118u, 440, 8000);
    CHECK(flip_looper_state() == FLIP_LOOP_PLAY &&
          flip_looper_length_ms() == 6000, "LONG auto-close 6 s");
    CHECK(play_peak(44118) > 4000, "LONG playback audible");
    CHECK(flip_looper_set_mode(FLIP_LOOP_MODE_XL) != 0,
          "mode change rejected with loop recorded");
    flip_looper_clear();
    CHECK(flip_looper_set_mode(FLIP_LOOP_MODE_XL) == 0 &&
          flip_looper_max_ms() == 12000, "XL mode 12 s cap");
    flip_looper_transport();
    feed(13u * 44118u, 440, 8000);
    CHECK(flip_looper_state() == FLIP_LOOP_PLAY &&
          flip_looper_length_ms() == 12000, "XL auto-close 12 s");
    CHECK(play_peak(44118) > 3000, "XL playback audible");

    /* Bandwidth tradeoff is real: LONG kills 15 kHz, XL kills
     * 8 kHz, both keep 440 Hz. */
    reset_all();
    (void)flip_looper_set_mode(FLIP_LOOP_MODE_LONG);
    flip_looper_transport();
    feed(22059, 15000, 10000);
    flip_looper_transport();
    int peak_15k = play_peak(44118);
    flip_looper_clear();
    flip_looper_transport();
    feed(22059, 440, 10000);
    flip_looper_transport();
    int peak_440 = play_peak(44118);
    printf("  LONG peaks 440Hz=%d 15kHz=%d\n", peak_440, peak_15k);
    CHECK(peak_440 > 7000 && peak_15k < peak_440 / 4,
          "LONG bandwidth ~11 kHz");
    reset_all();
    (void)flip_looper_set_mode(FLIP_LOOP_MODE_XL);
    flip_looper_transport();
    feed(44118, 8000, 10000);
    flip_looper_transport();
    int peak_8k = play_peak(44118);
    printf("  XL peak 8kHz=%d\n", peak_8k);
    CHECK(peak_8k < 2500, "XL bandwidth ~5.5 kHz");

    /* Undo/redo: last overdub layer only, ping-pong halves. */
    reset_all();
    flip_looper_transport();
    feed(22059, 440, 8000);
    flip_looper_transport(); /* PLAY */
    int p1 = play_peak(22059);
    flip_looper_transport(); /* OVERDUB (snapshot) */
    CHECK(flip_looper_undo_available(), "undo armed by overdub");
    feed(22059, 880, 8000);
    flip_looper_transport(); /* PLAY */
    int p2 = play_peak(22059);
    CHECK(p2 > p1 + 1000, "overdub layer audible");
    CHECK(flip_looper_undo() == 0 && flip_looper_redo_available(),
          "undo flips to snapshot");
    int p3 = play_peak(22059);
    CHECK(abs(p3 - p1) < p1 / 6, "undo removes the layer");
    CHECK(flip_looper_redo() == 0 && flip_looper_undo_available(),
          "redo flips back");
    int p4 = play_peak(22059);
    CHECK(abs(p4 - p2) < p2 / 6, "redo restores the layer");
    CHECK(flip_looper_undo() == 0, "undo again");
    flip_looper_transport(); /* new OVERDUB replaces snapshot */
    CHECK(!flip_looper_redo_available(),
          "new overdub clears redo");
    feed(22059, 660, 4000);
    flip_looper_transport();
    printf("  undo peaks base=%d od=%d undo=%d redo=%d\n",
           p1, p2, p3, p4);

    /* A loop longer than one half has no undo, honestly. */
    reset_all();
    (void)flip_looper_set_mode(FLIP_LOOP_MODE_LONG);
    flip_looper_transport();
    feed(4u * 44118u, 440, 8000); /* 4 s > 3 s half */
    flip_looper_transport();
    flip_looper_status(&st);
    CHECK(!st.undo_possible, "4 s LONG loop: undo impossible");
    flip_looper_transport(); /* OVERDUB */
    CHECK(!flip_looper_undo_available() &&
          flip_looper_undo() != 0, "long-loop overdub: no undo");
    feed(44118, 880, 4000);
    flip_looper_transport();

    /* Overdub decay applies once per stored sample per pass,
     * even at 50% varispeed (constant-signal probe). */
    reset_all();
    flip_looper_transport();
    for (uint32_t n = 0; n < 22059; n += BLK) {
        uint32_t m = 22059 - n > BLK ? BLK : 22059 - n;
        for (uint32_t i = 0; i < m; i++)
            out_l[i] = out_r[i] = 4000;
        flip_looper_audio(out_l, out_r, m);
    }
    flip_looper_transport(); /* PLAY */
    flip_looper_set_speed(50);
    flip_looper_transport(); /* OVERDUB silence, half speed */
    (void)play_peak(44118);  /* one full pass at 50% */
    flip_looper_transport(); /* PLAY */
    flip_looper_set_speed(100);
    int decayed = play_peak(22059);
    printf("  decay probe peak=%d (expect ~3500)\n", decayed);
    CHECK(decayed > 3200 && decayed < 3800,
          "overdub decay x7/8 once per pass at 50% speed");

    /* Quantize BEAT at 120 BPM: armed start waits for the
     * grid, armed close lands exactly on one beat. */
    reset_all();
    flip_looper_set_tempo(120, 4);
    flip_looper_set_quant(FLIP_LOOP_QUANT_BEAT);
    feed(5000, 0, 0); /* grid advances while stopped */
    flip_looper_transport();
    CHECK(flip_looper_pending() == FLIP_LOOP_PEND_REC &&
          flip_looper_state() == FLIP_LOOP_STOP,
          "quantize arms record");
    feed(17059, 440, 8000);
    CHECK(flip_looper_state() == FLIP_LOOP_STOP,
          "still waiting for the beat");
    feed(1, 440, 8000); /* boundary sample starts the take */
    CHECK(flip_looper_state() == FLIP_LOOP_REC,
          "record starts on the beat");
    feed(22058, 440, 8000);
    flip_looper_transport();
    CHECK(flip_looper_pending() == FLIP_LOOP_PEND_CLOSE,
          "quantize arms close");
    feed(1, 440, 8000); /* boundary closes */
    flip_looper_status(&st);
    CHECK(flip_looper_state() == FLIP_LOOP_PLAY &&
          st.stored_samples == 22059 && st.length_ms == 500 &&
          st.bars_x100 == 25, "one-beat loop exact at 120 BPM");

    /* Quantize BAR in LONG: one bar stored decimated. */
    reset_all();
    (void)flip_looper_set_mode(FLIP_LOOP_MODE_LONG);
    flip_looper_set_tempo(120, 4);
    flip_looper_set_quant(FLIP_LOOP_QUANT_BAR);
    flip_looper_transport(); /* arm rec at grid 0: starts now */
    feed(88236, 440, 8000);
    flip_looper_transport(); /* arm close */
    feed(1, 440, 8000);
    flip_looper_status(&st);
    CHECK(st.stored_samples == 44118 && st.length_ms == 2000 &&
          st.bars_x100 == 100, "one-bar LONG loop exact");
    /* Armed play from stop, armed overdub at loop wrap. */
    flip_looper_stop_clear();
    flip_looper_transport();
    CHECK(flip_looper_pending() == FLIP_LOOP_PEND_PLAY,
          "quantize arms play");
    feed(88236, 0, 0);
    CHECK(flip_looper_state() == FLIP_LOOP_PLAY,
          "play starts on the bar");
    flip_looper_transport(); /* arm overdub */
    CHECK(flip_looper_pending() == FLIP_LOOP_PEND_OVERDUB &&
          !flip_looper_undo_available(),
          "overdub armed, undo waits for wrap");
    feed(44118, 880, 4000);
    CHECK(flip_looper_state() == FLIP_LOOP_PLAY,
          "overdub waits for loop wrap");
    feed(44118, 880, 4000);
    CHECK(flip_looper_state() == FLIP_LOOP_OVERDUB &&
          flip_looper_undo_available(),
          "overdub starts at wrap, undo armed");
    flip_looper_transport(); /* arm exit */
    CHECK(flip_looper_pending() ==
          FLIP_LOOP_PEND_EXIT_OVERDUB, "exit armed");
    feed(88236, 0, 0);
    CHECK(flip_looper_state() == FLIP_LOOP_PLAY,
          "overdub exits at wrap");
    CHECK(flip_looper_undo() == 0, "quantized layer undoable");

    /* Forced close snaps length to the nearest beat, padding
     * silence when the take ran short of the grid. */
    reset_all();
    flip_looper_set_tempo(120, 4);
    flip_looper_set_quant(FLIP_LOOP_QUANT_BEAT);
    flip_looper_transport();
    feed(1, 440, 8000);       /* start on grid */
    feed(39999, 440, 8000);   /* 40000 total: nearest 2 beats */
    flip_looper_transport();  /* arm close */
    flip_looper_transport();  /* force: snap now */
    flip_looper_status(&st);
    CHECK(st.stored_samples == 44118,
          "forced close snaps to 2 beats");
    flip_looper_stop_clear();
    static uint8_t tail[64];
    int got = flip_looper_export_chunk(44118 - 64, tail, 64);
    bool silent_tail = got == 64;
    for (int i = 0; i < got; i++)
        if (tail[i] != 0xFF) silent_tail = false;
    CHECK(silent_tail, "snap pads silence to the grid");

    /* Metronome click follows the quantize grid: entering
     * METRO mid-grid clicks on the next beat, not at once. */
    reset_all();
    flip_looper_set_tempo(120, 4);
    flip_looper_set_quant(FLIP_LOOP_QUANT_BAR);
    feed(10000, 0, 0); /* grid mid-beat, looper stopped */
    int early = 0, onbeat = 0;
    for (uint32_t n = 0; n < 22059; n += BLK) {
        uint32_t m = 22059 - n > BLK ? BLK : 22059 - n;
        memset(out_l, 0, sizeof(out_l));
        memset(out_r, 0, sizeof(out_r));
        flip_looper_audio(out_l, out_r, m); /* grid first */
        flip_tools_audio(NULL, NULL, out_l, out_r, m,
                         false, true, 120, 4);
        for (uint32_t i = 0; i < m; i++) {
            uint32_t at = n + i;
            if (at < 11000 && abs(out_l[i]) > early)
                early = abs(out_l[i]);
            if (at >= 12059 && at < 12059 + 1764 &&
                abs(out_l[i]) > onbeat)
                onbeat = abs(out_l[i]);
        }
    }
    printf("  click peaks early=%d onbeat=%d\n", early, onbeat);
    CHECK(early < 500 && onbeat > 4000,
          "click aligned to quantize grid");

    /* Editor import/export roundtrip + CRC rejection. */
    reset_all();
    flip_looper_transport();
    feed(22059, 440, 8000);
    flip_looper_transport();
    flip_looper_stop_clear();
    static uint8_t bytes[22059];
    uint32_t crc = flip_looper_audio_crc32();
    int total = 0, chunk;
    while ((chunk = flip_looper_export_chunk((uint32_t)total,
                  bytes + total, 240)) > 0)
        total += chunk;
    CHECK(total == 22059 && crc != 0, "export stored bytes");
    flip_looper_clear();
    CHECK(flip_looper_import_begin(FLIP_LOOP_MODE_HI) == 0 &&
          flip_looper_import_chunk(0, bytes, 22059) == 0 &&
          flip_looper_import_commit(22059, crc) == 0 &&
          flip_looper_length_ms() == 500, "import restores loop");
    flip_looper_transport();
    CHECK(play_peak(22059) > 6000, "imported loop plays");
    flip_looper_transport(); /* OVERDUB: export must refuse */
    CHECK(flip_looper_export_chunk(0, tail, 64) == -1,
          "export refused during overdub");
    flip_looper_transport();
    CHECK(flip_looper_import_begin(FLIP_LOOP_MODE_HI) == 0 &&
          flip_looper_import_chunk(0, bytes, 22059) == 0 &&
          flip_looper_import_commit(22059, crc ^ 1u) != 0 &&
          flip_looper_length_ms() == 0,
          "bad CRC import leaves no loop");
    CHECK(flip_looper_import_begin(FLIP_LOOP_MODE_XL) == 0 &&
          flip_looper_import_chunk(FLIP_LOOP_MAX_SAMPLES - 4,
                                   bytes, 8) != 0,
          "import chunk bounds checked");
    flip_looper_clear();

    /* NAM arena claim clears and disables, release restores. */
    reset_all();
    flip_looper_transport();
    feed(22059, 440, 8000);
    flip_looper_transport();
    uint32_t cap = 0;
    uint8_t *arena = flip_looper_arena_claim(&cap);
    CHECK(arena && cap == FLIP_LOOP_MAX_SAMPLES &&
          flip_looper_length_ms() == 0 &&
          flip_looper_state() == FLIP_LOOP_STOP,
          "arena claim clears loop");
    flip_looper_transport();
    CHECK(flip_looper_state() == FLIP_LOOP_STOP,
          "transport no-op while claimed");
    CHECK(play_peak(44118) == 0, "audio no-op while claimed");
    flip_looper_arena_release();
    flip_looper_transport();
    feed(22059, 440, 8000);
    flip_looper_transport();
    CHECK(flip_looper_length_ms() == 500 &&
          play_peak(22059) > 6000, "looper back after release");

    /* Reverse + varispeed still play. */
    flip_looper_set_reverse(true);
    flip_looper_set_speed(150);
    CHECK(play_peak(44118) > 4000, "reverse 150% plays");
    flip_looper_set_reverse(false);
    flip_looper_set_speed(50);
    CHECK(play_peak(44118) > 4000, "forward 50% plays");

    printf("%s (%d failures)\n", failures ? "FAIL" : "PASS",
           failures);
    return failures ? 1 : 0;
}
