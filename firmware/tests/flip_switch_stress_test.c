/*
 * flip_switch_stress_test.c — Rapid preset/scene/morph switching
 * stress (host QA): thousands of switches at block rate (one
 * switch per 32-frame audio block, far faster than any encoder
 * or footswitch) through the real app + DSP chain, checking
 * for audio gaps (output collapsing toward the frozen
 * crossfade sample), clicks (sample-to-sample steps), DC
 * sticking, tail blow-up on silence, per-block / per-switch
 * CPU time against the 32-frame budget, and host memory
 * growth. HAL is stubbed here; app/DSP sources are the real
 * ones (same link set as flip_test.c minus its main).
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#define _POSIX_C_SOURCE 199309L
#include "flip_app.h"
#include "flip_morph.h"
#include "flip_param.h"
#include "flip_proto.h"
#include "flip_ui.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <time.h>
#include <unistd.h>

/* ---------------- HAL stubs (silent log, RAM NOR flash) ------- */
void flip_log(const char *fmt, ...) { (void)fmt; }
void flip_log_hex(const uint8_t *data, uint32_t len)
{ (void)data; (void)len; }
int flip_lcd_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       const flip_color_t *pixels)
{ (void)x; (void)y; (void)w; (void)h; (void)pixels; return 0; }
int flip_lcd_clear(flip_color_t color) { (void)color; return 0; }
int flip_lcd_backlight(uint32_t pct) { (void)pct; return 0; }
uint32_t flip_hal_read_buttons(void) { return 0; }
int32_t flip_hal_read_encoder_delta(void) { return 0; }
uint32_t flip_hal_read_adc(uint32_t channel)
{ (void)channel; return 2048; }
uint32_t flip_hal_read_volume_pct(void) { return 800; }
uint32_t flip_hal_ms(void) { return 0; }
uint32_t flip_hal_us(void) { return 0; }
void flip_hal_wdt_feed(void) {}
void flip_hal_wdt_stop(void) {}
int flip_hal_init(void) { return 0; }
void flip_hal_deinit(void) {}
int flip_hal_run(void) { return 0; }
int flip_audio_setup(flip_audio_cb_t cb, void *user_data,
                     uint32_t sample_rate, uint32_t block_size)
{ (void)cb; (void)user_data; (void)sample_rate; (void)block_size;
  return 0; }
int flip_audio_start(void) { return 0; }
flip_usb_state_t flip_hal_usb_state(void) { return FLIP_USB_OFF; }
bool flip_hal_last_crash(flip_crash_info_t *out)
{ (void)out; return false; }
void flip_hal_usb_poll(void) {}
bool flip_hal_usb_needs_service(void) { return false; }
void flip_audio_stop(void) {}
static uint8_t stub_flash[FLIP_FLASH_SIZE];
static bool stub_flash_ready;
static void stub_flash_ensure(void)
{
    if (!stub_flash_ready) {
        memset(stub_flash, 0xFF, sizeof(stub_flash));
        stub_flash_ready = true;
    }
}
int flip_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    stub_flash_ensure();
    if (!buf || addr > FLIP_FLASH_SIZE || len > FLIP_FLASH_SIZE - addr)
        return -1;
    memcpy(buf, stub_flash + addr, len);
    return 0;
}
int flip_flash_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    stub_flash_ensure();
    if (!buf || addr > FLIP_FLASH_SIZE || len > FLIP_FLASH_SIZE - addr)
        return -1;
    for (uint32_t i = 0; i < len; i++) stub_flash[addr + i] &= buf[i];
    return 0;
}
int flip_flash_erase_sector(uint32_t addr)
{
    stub_flash_ensure();
    if (addr % FLIP_FLASH_SECTOR != 0 ||
        addr > FLIP_FLASH_SIZE - FLIP_FLASH_SECTOR)
        return -1;
    memset(stub_flash + addr, 0xFF, FLIP_FLASH_SECTOR);
    return 0;
}

/* ---------------- helpers ------------------------------------- */
static int failures;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

#define BLOCK FLIP_BLOCK_SIZE
#define BUDGET_US (1000000.0 * BLOCK / FLIP_SAMPLE_RATE) /* ~725 us */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Timing histogram, 1 us buckets to 4095 us + overflow. */
typedef struct {
    uint32_t hist[4096];
    uint64_t count, sum_us, max_us, over_budget;
} stress_timer_t;
static void timer_add(stress_timer_t *t, uint64_t ns)
{
    uint64_t us = ns / 1000u;
    t->count++;
    t->sum_us += us;
    if (us > t->max_us) t->max_us = us;
    if ((double)us > BUDGET_US) t->over_budget++;
    t->hist[us < 4096u ? (uint32_t)us : 4095u]++;
}
static uint32_t timer_pct(const stress_timer_t *t, double pct)
{
    uint64_t want = (uint64_t)((double)t->count * pct) + 1;
    uint64_t acc = 0;
    for (uint32_t i = 0; i < 4096u; i++) {
        acc += t->hist[i];
        if (acc >= want) return i;
    }
    return 4095u;
}
static void timer_report(const char *name, const stress_timer_t *t)
{
    printf("  %s: n=%llu mean=%.1f us p50=%u p99=%u max=%llu "
           "over-budget(%.0f us)=%llu\n", name,
           (unsigned long long)t->count,
           t->count ? (double)t->sum_us / (double)t->count : 0.0,
           timer_pct(t, 0.50), timer_pct(t, 0.99),
           (unsigned long long)t->max_us, BUDGET_US,
           (unsigned long long)t->over_budget);
}

/* Output statistics over a phase (left channel). */
typedef struct {
    uint64_t samples;
    double sum, sum_sq;
    int peak;
    int max_delta;          /* worst |s[n]-s[n-1]| */
    uint64_t big_deltas;    /* |delta| > 12000: click candidates */
    uint64_t near_zero;     /* |s| < 8 while input is hot */
    uint32_t zero_run, zero_run_max;
    int prev;
    bool have_prev;
} stats_t;
static void stats_add(stats_t *st, const int16_t *out, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        int s = out[i];
        st->samples++;
        st->sum += s;
        st->sum_sq += (double)s * s;
        if (abs(s) > st->peak) st->peak = abs(s);
        if (st->have_prev) {
            int d = abs(s - st->prev);
            if (d > st->max_delta) st->max_delta = d;
            if (d > 12000) st->big_deltas++;
        }
        st->prev = s;
        st->have_prev = true;
        if (abs(s) < 8) {
            st->near_zero++;
            if (++st->zero_run > st->zero_run_max)
                st->zero_run_max = st->zero_run;
        } else st->zero_run = 0;
    }
}
static double stats_rms(const stats_t *st)
{
    return st->samples ? sqrt(st->sum_sq / (double)st->samples) : 0.0;
}
static void stats_report(const char *name, const stats_t *st)
{
    printf("  %s: rms=%.0f dc=%.0f peak=%d max_delta=%d "
           "big_deltas=%llu near_zero=%.2f%% zero_run_max=%u\n",
           name, stats_rms(st),
           st->samples ? st->sum / (double)st->samples : 0.0,
           st->peak, st->max_delta,
           (unsigned long long)st->big_deltas,
           st->samples ? 100.0 * (double)st->near_zero /
                             (double)st->samples : 0.0,
           st->zero_run_max);
}

/* Continuous DI: 110 Hz + harmonics, phase never resets, so any
 * output discontinuity is the switching, not the source. */
static uint64_t di_pos;
static bool di_silent;
static void di_fill(int16_t *l, int16_t *r, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        double t = (double)(di_pos + i) / FLIP_SAMPLE_RATE;
        double v = sin(2.0 * 3.141592653589793 * 110.0 * t) * 0.62 +
                   sin(2.0 * 3.141592653589793 * 220.0 * t) * 0.24 +
                   sin(2.0 * 3.141592653589793 * 330.0 * t) * 0.12;
        int16_t s = di_silent ? 0 : (int16_t)(v * 14000.0);
        l[i] = s;
        r[i] = s;
    }
    di_pos += n;
}

static stress_timer_t t_block, t_preset, t_scene, t_morph;
static void run_block(stats_t *st)
{
    int16_t in_l[BLOCK], in_r[BLOCK], out_l[BLOCK], out_r[BLOCK];
    di_fill(in_l, in_r, BLOCK);
    uint64_t t0 = now_ns();
    flip_app_process_block(in_l, in_r, out_l, out_r, BLOCK);
    timer_add(&t_block, now_ns() - t0);
    if (st) stats_add(st, out_l, BLOCK);
}
static void run_blocks(stats_t *st, uint32_t blocks)
{
    for (uint32_t i = 0; i < blocks; i++) run_block(st);
}

/* Deterministic LCG so the storm is reproducible. */
static uint32_t rng_state = 0x5EED1234u;
static uint32_t rnd(void)
{
    rng_state = rng_state * 1664525u + 1013904223u;
    return rng_state >> 8;
}

static long rss_kib(void)
{
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    long total = 0, resident = 0;
    int got = fscanf(f, "%ld %ld", &total, &resident);
    fclose(f);
    if (got != 2) return -1;
    return resident * (long)(sysconf(_SC_PAGESIZE) / 1024);
}

int main(void)
{
    printf("flip_switch_stress_test\n");
    printf("  chain=%zu B params=%zu B block=%u budget=%.0f us\n",
           sizeof(flip_fx_chain_t), sizeof(flip_fx_params_t),
           BLOCK, BUDGET_US);
    flip_app_init();

    /* Warm-up + steady baseline across a spread of presets:
     * the RMS a listener hears when NOT switching. */
    stats_t steady = {0};
    static const uint8_t spread[] = {0, 3, 7, 12, 20, 31, 40, 55, 70, 79};
    for (unsigned i = 0; i < sizeof(spread); i++) {
        flip_app_load_preset(spread[i]);
        run_blocks(NULL, 40);            /* settle past the fade */
        run_blocks(&steady, 200);
    }
    stats_report("steady", &steady);
    double steady_rms = stats_rms(&steady);
    CHECK(steady_rms > 500.0, "steady baseline is audible");
    long rss0 = rss_kib();

    /* Phase 1: preset switch every block, 3000 switches over
     * all 80 slots (encoder-scroll worst case, ~1380/s). */
    stats_t ph_preset = {0};
    for (uint32_t i = 0; i < 3000; i++) {
        uint64_t t0 = now_ns();
        flip_app_load_preset((uint8_t)(rnd() % FLIP_USER_PRESET_COUNT));
        timer_add(&t_preset, now_ns() - t0);
        run_block(&ph_preset);
    }
    stats_report("preset-every-block x3000", &ph_preset);
    CHECK(stats_rms(&ph_preset) > 0.35 * steady_rms,
          "no audio gap under preset storm (rms kept)");
    CHECK(ph_preset.zero_run_max < 256,
          "no long silent gap under preset storm");
    CHECK(fabs(ph_preset.sum / (double)ph_preset.samples) <
              0.35 * stats_rms(&ph_preset),
          "no DC sticking under preset storm");

    /* Phase 2: scene switch every block, 3000 switches. */
    flip_app_load_preset(3);
    run_blocks(NULL, 40);
    stats_t ph_scene = {0};
    for (uint32_t i = 0; i < 3000; i++) {
        uint64_t t0 = now_ns();
        flip_app_scene_select((uint8_t)(rnd() & 3u));
        timer_add(&t_scene, now_ns() - t0);
        run_block(&ph_scene);
    }
    stats_report("scene-every-block x3000", &ph_scene);
    CHECK(stats_rms(&ph_scene) > 0.35 * steady_rms,
          "no audio gap under scene storm (rms kept)");
    CHECK(ph_scene.zero_run_max < 256,
          "no long silent gap under scene storm");

    /* Phase 3: morph slam 0<->1000 every block (discrete
     * midpoint flips included), ramp/auto/hold churn, 4000
     * commands. Position must stay in range throughout. */
    flip_app_load_preset(7);
    run_blocks(NULL, 40);
    stats_t ph_morph = {0};
    bool morph_in_range = true;
    for (uint32_t i = 0; i < 4000; i++) {
        uint64_t t0 = now_ns();
        switch (i % 8u) {
        case 0: flip_app_morph_set_permille(1000); break;
        case 1: flip_app_morph_set_permille(0); break;
        case 2: flip_app_morph_toggle_ramp(); break;
        case 3: flip_app_morph_set_auto(true); break;
        case 4: flip_app_morph_hold(true); break;
        case 5: flip_app_morph_hold(false); break;
        case 6: flip_app_morph_set_auto(false); break;
        default: flip_app_morph_set_permille(rnd() % 1001u); break;
        }
        timer_add(&t_morph, now_ns() - t0);
        run_block(&ph_morph);
        if (flip_app_morph_permille() > 1000u ||
            flip_app_morph_target_permille() > 1000u)
            morph_in_range = false;
    }
    stats_report("morph-slam x4000", &ph_morph);
    CHECK(morph_in_range, "morph position stays 0..1000 permille");
    CHECK(stats_rms(&ph_morph) > 0.35 * steady_rms,
          "no audio gap under morph storm (rms kept)");

    /* Phase 3b: morph with a captured B whose discrete fields
     * (amp/cab/drive models) differ from A, slammed across the
     * midpoint: the discrete flip must not click. Factory B
     * keeps A's models, so capture-then-edit is the only way
     * to reach this path. */
    flip_app_load_preset(0);
    flip_app_morph_capture_b();
    {
        static const struct { uint8_t pid; uint8_t val; } edits[] = {
            { FLIP_PID_DRIVE, 95 }, { FLIP_PID_AMP_MODEL, FLIP_AMP_DOOM },
            { FLIP_PID_CAB_MODEL, FLIP_CAB_4X12 },
            { FLIP_PID_DRIVE_MODEL, FLIP_DRIVE_DIST },
            { FLIP_PID_MASTER, 95 },
        };
        for (unsigned i = 0; i < sizeof(edits) / sizeof(edits[0]); i++) {
            flip_proto_msg_t msg; uint8_t rc, eout[160];
            memset(&msg, 0, sizeof(msg));
            msg.cmd = FLIP_CMD_SET_PARAM; msg.len = 6;
            msg.payload[0] = edits[i].pid;
            msg.payload[2] = edits[i].val;
            (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        }
    }
    run_blocks(NULL, 100);
    stats_t ph_morph_disc = {0};
    for (uint32_t i = 0; i < 60; i++) {
        flip_app_morph_set_permille((i & 1u) ? 0 : 1000);
        run_blocks(&ph_morph_disc, 40); /* smoothing crosses 500 */
    }
    stats_report("morph-discrete-slam x60", &ph_morph_disc);
    CHECK(ph_morph_disc.max_delta < 12000,
          "morph discrete midpoint flip does not click");

    /* Phase 4: mixed storm, random op per block, 6000 blocks. */
    stats_t ph_mixed = {0};
    for (uint32_t i = 0; i < 6000; i++) {
        switch (rnd() % 6u) {
        case 0: {
            uint64_t t0 = now_ns();
            flip_app_load_preset(
                (uint8_t)(rnd() % FLIP_USER_PRESET_COUNT));
            timer_add(&t_preset, now_ns() - t0);
            break;
        }
        case 1: {
            uint64_t t0 = now_ns();
            flip_app_scene_select((uint8_t)(rnd() & 3u));
            timer_add(&t_scene, now_ns() - t0);
            break;
        }
        case 2: flip_app_morph_set_permille(rnd() % 1001u); break;
        case 3: flip_app_morph_toggle_ramp(); break;
        case 4: flip_app_morph_set_auto((rnd() & 1u) != 0); break;
        default: flip_app_morph_hold((rnd() & 1u) != 0); break;
        }
        run_block(&ph_mixed);
    }
    stats_report("mixed-storm x6000", &ph_mixed);
    CHECK(stats_rms(&ph_mixed) > 0.35 * steady_rms,
          "no audio gap under mixed storm (rms kept)");
    CHECK(ph_mixed.zero_run_max < 256,
          "no long silent gap under mixed storm");

    /* Click gate across every storm phase: a full-scale step
     * in one sample is a click no crossfade should allow.
     * Steady high-gain playing sets the legitimate ceiling. */
    int worst_delta = ph_preset.max_delta;
    if (ph_scene.max_delta > worst_delta) worst_delta = ph_scene.max_delta;
    if (ph_morph.max_delta > worst_delta) worst_delta = ph_morph.max_delta;
    if (ph_morph_disc.max_delta > worst_delta)
        worst_delta = ph_morph_disc.max_delta;
    if (ph_mixed.max_delta > worst_delta) worst_delta = ph_mixed.max_delta;
    printf("  clicks: steady max_delta=%d storm worst=%d "
           "big_deltas preset=%llu scene=%llu morph=%llu mixed=%llu\n",
           steady.max_delta, worst_delta,
           (unsigned long long)ph_preset.big_deltas,
           (unsigned long long)ph_scene.big_deltas,
           (unsigned long long)ph_morph.big_deltas,
           (unsigned long long)ph_mixed.big_deltas);
    CHECK(worst_delta < 24000,
          "no full-scale click step in any storm phase");

    /* Phase 5: tails must decay, not blow up or stick, when
     * switching continues on silence input. */
    flip_app_load_preset(3); /* delay/reverb preset */
    run_blocks(NULL, 300);   /* excite tails */
    di_silent = true;
    for (uint32_t i = 0; i < 2000; i++) {
        if ((i % 7u) == 0)
            flip_app_load_preset(
                (uint8_t)(rnd() % FLIP_USER_PRESET_COUNT));
        run_block(NULL);
    }
    stats_t tail = {0};
    run_blocks(&tail, 1400); /* ~1 s of silence-input tail */
    di_silent = false;
    stats_report("silence-tail after storm", &tail);
    CHECK(stats_rms(&tail) < 0.05 * steady_rms,
          "tails decay on silence (no blow-up/stick)");

    /* State integrity after the storm: fresh load of slot 0,
     * scene A, morph at A must render like the baseline. */
    flip_app_load_preset(0);
    run_blocks(NULL, 200);
    stats_t after = {0};
    run_blocks(&after, 400);
    stats_report("post-storm preset 0", &after);
    CHECK(stats_rms(&after) > 0.5 * steady_rms,
          "post-storm render still audible/sane");
    CHECK(flip_app_scene_active() == 0 &&
          flip_app_morph_target_permille() == 0,
          "post-storm scene/morph state sane");

    /* CPU + memory evidence. Host numbers, not chip: the gate
     * is p99 inside the block budget on this host; switch
     * calls run on the main loop, reported for gap risk. */
    timer_report("block process", &t_block);
    timer_report("preset load", &t_preset);
    timer_report("scene select", &t_scene);
    timer_report("morph cmd", &t_morph);
    CHECK(timer_pct(&t_block, 0.99) < (uint32_t)BUDGET_US,
          "p99 block time inside 32-frame budget (host)");
    long rss1 = rss_kib();
    printf("  rss: before=%ld KiB after=%ld KiB growth=%ld KiB\n",
           rss0, rss1, (rss0 >= 0 && rss1 >= 0) ? rss1 - rss0 : -1L);
#if defined(__SANITIZE_ADDRESS__)
    /* ASan quarantine inflates RSS by design; LeakSanitizer
     * at exit is the memory gate in this build. */
    printf("  (rss gate skipped under ASan)\n");
#else
    if (rss0 >= 0 && rss1 >= 0)
        CHECK(rss1 - rss0 < 2048, "no host memory growth in storm");
#endif

    printf("flip_switch_stress_test: %s (%d failures)\n",
           failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
