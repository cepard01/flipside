/*
 * flip_keys_test.c — KEYS expanded module: 14 FM timbres,
 * SINGLE/SPLIT/LAYER routing, tempo-synced arpeggiator.
 * Standalone against dsp/flip_keys.c (same source as chip).
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "flip_keys.h"

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failures++; } \
    else printf("  ok: %s\n", msg); \
} while (0)

#define FS 44118u
static int16_t buf_l[FS * 2], buf_r[FS * 2];

static void render(uint32_t n)
{
    memset(buf_l, 0, n * sizeof(int16_t));
    memset(buf_r, 0, n * sizeof(int16_t));
    flip_keys_audio(buf_l, buf_r, n);
}
static int peak_range(uint32_t from, uint32_t to)
{
    int peak = 0;
    for (uint32_t i = from; i < to; i++)
        if (abs(buf_l[i]) > peak) peak = abs(buf_l[i]);
    return peak;
}
/* Correlation energy at freq over [from,to): spectral probe. */
static double probe(uint32_t from, uint32_t to, double freq)
{
    double re = 0, im = 0;
    for (uint32_t i = from; i < to; i++) {
        double ph = 6.283185307179586 * freq * (double)i / FS;
        re += buf_l[i] * cos(ph);
        im += buf_l[i] * sin(ph);
    }
    return sqrt(re * re + im * im) / (to - from);
}
static void set_cfg(flip_keys_config_t *c)
{
    flip_keys_config_default(c);
}
static void apply(flip_keys_config_t *c) { flip_keys_set_config(c); }

int main(void)
{
    printf("flip_keys_test\n");
    flip_keys_config_t c;
    flip_keys_status_t st;

    /* Every timbre sounds, releases to silence, and the
     * envelope classes behave (sustain vs decay vs slow
     * attack). */
    for (int t = 0; t < FLIP_KEYS_TIMBRE_COUNT; t++) {
        flip_keys_init();
        set_cfg(&c); c.timbre_a = (uint8_t)t; apply(&c);
        flip_keys_note_on(69, 110);
        render(FS);
        int p1 = peak_range(0, FS / 2);
        int p2 = peak_range(FS / 2, FS);
        char msg[96];
        snprintf(msg, sizeof(msg), "%s audible (peak %d/%d)",
                 flip_keys_timbre_name((uint8_t)t), p1, p2);
        CHECK(p1 > 1500 && p2 > 400, msg);
        flip_keys_note_off(69);
        render(FS * 2);
        snprintf(msg, sizeof(msg), "%s release ends voice",
                 flip_keys_timbre_name((uint8_t)t));
        CHECK(flip_keys_active() == 0, msg);
    }
    /* Organ sustains, pluck decays, pad attacks slowly. */
    flip_keys_init(); set_cfg(&c); c.timbre_a = FLIP_KEYS_ORGAN;
    apply(&c); flip_keys_note_on(69, 110); render(FS);
    CHECK(peak_range(FS / 2, FS) > peak_range(0, FS / 2) / 2,
          "organ sustains while held");
    flip_keys_init(); set_cfg(&c); c.timbre_a = FLIP_KEYS_PLUCK;
    apply(&c); flip_keys_note_on(69, 110); render(FS);
    CHECK(peak_range(FS / 2, FS) < peak_range(0, FS / 2) / 3,
          "pluck decays while held");
    flip_keys_init(); set_cfg(&c); c.timbre_a = FLIP_KEYS_PAD;
    apply(&c); flip_keys_note_on(69, 110); render(FS);
    CHECK(peak_range(0, 2048) < peak_range(FS / 2, FS) / 2,
          "pad slow attack");
    /* Spectral identity: organ has strong 2nd harmonic,
     * EP tine is fundamental-dominant after the attack. */
    flip_keys_init(); set_cfg(&c); c.timbre_a = FLIP_KEYS_ORGAN;
    apply(&c); flip_keys_note_on(69, 110); render(FS);
    double org_h2 = probe(FS / 2, FS, 880.0) /
                    probe(FS / 2, FS, 440.0);
    flip_keys_init(); set_cfg(&c); c.timbre_a = FLIP_KEYS_EP_TINE;
    apply(&c); flip_keys_note_on(69, 110); render(FS);
    double ep_h2 = probe(FS / 2, FS, 880.0) /
                   probe(FS / 2, FS, 440.0);
    printf("  organ h2/f %.3f ep h2/f %.3f\n", org_h2, ep_h2);
    CHECK(org_h2 > 0.25 && ep_h2 < org_h2,
          "organ 2nd harmonic stronger than EP tine");

    /* Routing: split by note, layer stacks, balance 0 = A only,
     * level 0 = silence. */
    flip_keys_init(); set_cfg(&c);
    c.mode = FLIP_KEYS_SPLIT; c.split_note = 60;
    c.timbre_b = FLIP_KEYS_BASS; apply(&c);
    flip_keys_note_on(48, 100);
    CHECK(flip_keys_active() == 1, "split low note one voice (B)");
    flip_keys_note_on(72, 100);
    CHECK(flip_keys_active() == 2, "split high note adds voice (A)");
    flip_keys_init(); set_cfg(&c); c.mode = FLIP_KEYS_LAYER;
    c.balance = 80; apply(&c);
    flip_keys_note_on(60, 100);
    CHECK(flip_keys_active() == 2, "layer stacks A+B");
    flip_keys_init(); set_cfg(&c); c.mode = FLIP_KEYS_LAYER;
    c.balance = 0; apply(&c);
    flip_keys_note_on(60, 100);
    CHECK(flip_keys_active() == 1, "layer balance 0 is A only");
    flip_keys_init(); set_cfg(&c); c.level = 0; apply(&c);
    flip_keys_note_on(60, 127); render(8192);
    CHECK(peak_range(0, 8192) == 0, "level 0 silences module");

    /* Voice stealing caps at 16. */
    flip_keys_init();
    for (int n = 36; n < 60; n++) flip_keys_note_on((uint8_t)n, 100);
    CHECK(flip_keys_active() <= FLIP_KEYS_VOICES,
          "polyphony capped at 16 voices");

    /* Pitch bend +2 st raises zero-crossing rate ~12%. */
    flip_keys_init(); flip_keys_note_on(69, 110); render(FS / 2);
    int zc0 = 0;
    for (uint32_t i = 1; i < FS / 2; i++)
        if ((buf_l[i - 1] < 0) != (buf_l[i] < 0)) zc0++;
    flip_keys_init(); flip_keys_pitch_bend(8191);
    flip_keys_note_on(69, 110); render(FS / 2);
    int zc1 = 0;
    for (uint32_t i = 1; i < FS / 2; i++)
        if ((buf_l[i - 1] < 0) != (buf_l[i] < 0)) zc1++;
    printf("  zc bend0=%d bend+2st=%d\n", zc0, zc1);
    CHECK(zc1 > zc0 * 108 / 100 && zc1 < zc0 * 117 / 100,
          "pitch bend +2 semitones");

    /* Arpeggiator: exact UP sequence on the 1/16 grid at
     * 120 BPM (step = 44118*60/(120*4) = 5514 samples). */
    flip_keys_init(); set_cfg(&c); c.arp_on = 1; apply(&c);
    flip_keys_set_tempo(120);
    flip_keys_note_on(67, 100);
    flip_keys_note_on(60, 100);
    flip_keys_note_on(64, 100);
    flip_keys_status(&st);
    CHECK(st.step_samples == 5514 && st.arp_steps == 3 &&
          st.held == 3, "arp step length/sequence at 120 BPM 1/16");
    static const int up_seq[7] = { 60, 64, 67, 60, 64, 67, 60 };
    bool seq_ok = true;
    for (int k = 0; k < 7; k++) {
        render(5514);
        flip_keys_status(&st);
        if (st.arp_note != up_seq[k]) seq_ok = false;
        if (peak_range(0, 5514) < 500) seq_ok = false;
    }
    CHECK(seq_ok, "arp UP sequence sorted, audible each step");
    /* DOWN + octaves. */
    flip_keys_init(); set_cfg(&c); c.arp_on = 1;
    c.arp_mode = FLIP_KEYS_ARP_DOWN; c.arp_oct = 2; apply(&c);
    flip_keys_set_tempo(120);
    flip_keys_note_on(60, 100); flip_keys_note_on(64, 100);
    static const int down_seq[5] = { 76, 72, 64, 60, 76 };
    seq_ok = true;
    for (int k = 0; k < 5; k++) {
        render(5514);
        flip_keys_status(&st);
        if (st.arp_note != down_seq[k]) seq_ok = false;
    }
    CHECK(seq_ok, "arp DOWN over 2 octaves");
    /* UP-DOWN ping-pong without repeated ends. */
    flip_keys_init(); set_cfg(&c); c.arp_on = 1;
    c.arp_mode = FLIP_KEYS_ARP_UPDOWN; apply(&c);
    flip_keys_set_tempo(120);
    flip_keys_note_on(60, 100); flip_keys_note_on(64, 100);
    flip_keys_note_on(67, 100); flip_keys_note_on(71, 100);
    static const int ud_seq[8] = { 60, 64, 67, 71, 67, 64, 60, 64 };
    seq_ok = true;
    for (int k = 0; k < 8; k++) {
        render(5514);
        flip_keys_status(&st);
        if (st.arp_note != ud_seq[k]) seq_ok = false;
    }
    CHECK(seq_ok, "arp UP-DOWN ping-pong");
    /* AS-PLAYED keeps press order. */
    flip_keys_init(); set_cfg(&c); c.arp_on = 1;
    c.arp_mode = FLIP_KEYS_ARP_PLAYED; apply(&c);
    flip_keys_set_tempo(120);
    flip_keys_note_on(67, 100); flip_keys_note_on(60, 100);
    flip_keys_note_on(64, 100);
    static const int pl_seq[4] = { 67, 60, 64, 67 };
    seq_ok = true;
    for (int k = 0; k < 4; k++) {
        render(5514);
        flip_keys_status(&st);
        if (st.arp_note != pl_seq[k]) seq_ok = false;
    }
    CHECK(seq_ok, "arp AS-PLAYED order");
    /* RANDOM is deterministic from init (same seed). */
    int rand_a[8], rand_b[8];
    for (int run = 0; run < 2; run++) {
        flip_keys_init(); set_cfg(&c); c.arp_on = 1;
        c.arp_mode = FLIP_KEYS_ARP_RANDOM; apply(&c);
        flip_keys_set_tempo(120);
        flip_keys_note_on(60, 100); flip_keys_note_on(64, 100);
        flip_keys_note_on(67, 100); flip_keys_note_on(71, 100);
        for (int k = 0; k < 8; k++) {
            render(5514);
            flip_keys_status(&st);
            (run ? rand_b : rand_a)[k] = st.arp_note;
        }
    }
    CHECK(memcmp(rand_a, rand_b, sizeof(rand_a)) == 0,
          "arp RANDOM deterministic");
    /* Divisions + tempo rescale the step. */
    flip_keys_init(); set_cfg(&c); c.arp_on = 1;
    c.arp_div = FLIP_KEYS_DIV_1_8; apply(&c);
    flip_keys_set_tempo(120);
    flip_keys_status(&st);
    CHECK(st.step_samples == 11029, "arp 1/8 step at 120 BPM");
    flip_keys_set_tempo(60);
    flip_keys_status(&st);
    CHECK(st.step_samples == 22059 && st.bpm == 60,
          "arp tempo change rescales step");
    /* Gate: short gate releases before the next step ends. */
    flip_keys_init(); set_cfg(&c); c.arp_on = 1;
    c.arp_gate = 10; c.timbre_a = FLIP_KEYS_ORGAN; apply(&c);
    flip_keys_set_tempo(120);
    flip_keys_note_on(60, 110);
    render(5514);
    int gate_peak = peak_range(0, 5514);
    flip_keys_note_off(60);
    render(FS);
    CHECK(gate_peak > 500 && flip_keys_active() == 0,
          "arp short gate releases voice");
    /* Sustain pedal holds the arp pool; pedal up empties it. */
    flip_keys_init(); set_cfg(&c); c.arp_on = 1; apply(&c);
    flip_keys_set_tempo(120);
    flip_keys_note_on(60, 100); flip_keys_note_on(64, 100);
    render(5514);
    flip_keys_sustain(true);
    flip_keys_note_off(60); flip_keys_note_off(64);
    flip_keys_status(&st);
    CHECK(st.held == 2, "sustain holds arp pool");
    render(5514 * 2);
    flip_keys_status(&st);
    CHECK(st.arp_note == 60 || st.arp_note == 64,
          "arp keeps cycling under sustain");
    flip_keys_sustain(false);
    flip_keys_status(&st);
    CHECK(st.held == 0 && st.arp_note == -1,
          "pedal up empties arp pool");
    /* Arp on/off transitions with notes held. */
    flip_keys_init(); set_cfg(&c); apply(&c);
    flip_keys_note_on(60, 100); flip_keys_note_on(64, 100);
    CHECK(flip_keys_active() == 2, "direct notes before arp");
    c.arp_on = 1; apply(&c);
    render(5514);
    flip_keys_status(&st);
    CHECK(st.arp_note == 60, "arp takes over held notes");
    c.arp_on = 0; apply(&c);
    render(1024);
    CHECK(flip_keys_active() >= 2,
          "arp off sounds held notes directly");
    /* Config sanitize clamps garbage. */
    flip_keys_init(); set_cfg(&c);
    c.timbre_a = 200; c.mode = 99; c.split_note = 255;
    c.balance = 250; c.arp_gate = 0; c.arp_oct = 9;
    c.arp_div = 77; apply(&c);
    const flip_keys_config_t *g = flip_keys_config();
    CHECK(g->timbre_a == FLIP_KEYS_TIMBRE_COUNT - 1 &&
          g->mode == FLIP_KEYS_MODE_COUNT - 1 &&
          g->split_note == 127 && g->balance == 100 &&
          g->arp_gate == 5 && g->arp_oct == 3 &&
          g->arp_div == FLIP_KEYS_DIV_COUNT - 1,
          "config sanitize clamps all fields");

    /* Dedicated render: keyboard pan (low left, high right);
     * mono mix otherwise. GRAND decays slower than UPRIGHT. */
    flip_keys_init(); set_cfg(&c); c.timbre_a = FLIP_KEYS_GRAND;
    apply(&c); flip_keys_set_dedicated(true);
    flip_keys_note_on(36, 110); render(8192);
    int lo_l = peak_range(0, 8192), lo_r = 0;
    for (int i = 0; i < 8192; i++)
        if (abs(buf_r[i]) > lo_r) lo_r = abs(buf_r[i]);
    flip_keys_init(); set_cfg(&c); c.timbre_a = FLIP_KEYS_GRAND;
    apply(&c); flip_keys_set_dedicated(true);
    flip_keys_note_on(96, 110); render(8192);
    int hi_l = peak_range(0, 8192), hi_r = 0;
    for (int i = 0; i < 8192; i++)
        if (abs(buf_r[i]) > hi_r) hi_r = abs(buf_r[i]);
    CHECK(lo_l > lo_r && hi_r > hi_l,
          "dedicated keyboard pan low-left high-right");
    flip_keys_init(); set_cfg(&c); c.timbre_a = FLIP_KEYS_GRAND;
    apply(&c); flip_keys_note_on(69, 110); render(FS);
    int grand_tail = peak_range(FS / 2, FS);
    flip_keys_init(); set_cfg(&c); c.timbre_a = FLIP_KEYS_UPRIGHT;
    apply(&c); flip_keys_note_on(69, 110); render(FS);
    CHECK(grand_tail > peak_range(FS / 2, FS),
          "grand tail longer than upright");
    CHECK(flip_keys_config()->auto_enter == 1,
          "auto-enter defaults on");

    printf(failures ? "KEYS FAIL (%d)\n" : "KEYS PASS\n", failures);
    return failures ? 1 : 0;
}
