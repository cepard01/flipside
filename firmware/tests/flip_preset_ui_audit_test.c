/*
 * flip_preset_ui_audit_test.c — Block F quality audit (host, offline).
 *
 * Two audits the older suites only sampled:
 *
 * 1. All 80 factory presets, quality not just presence: a hot
 *    chord DI (harder than flip_test's single-note riff) through
 *    the real app chain must stay out of hard clipping, keep a
 *    usable RMS window, keep preset-to-preset level jumps sane
 *    (no preset 4x louder than the quietest), and no two presets
 *    may be duplicates — checked both as parameter distance and
 *    as rendered-audio fingerprint distance, so a table edit that
 *    copies a voicing fails here even if the name differs.
 *
 * 2. All 22 UI screens: every ui_mode_t must be reachable through
 *    the real input path (HOME cycle + PUSH sub-screens + long
 *    PUSH rename), render a non-blank frame, and render a frame
 *    distinct from every other screen (a screen that silently
 *    draws another screen's body is a completeness gap).
 *
 * HAL is stubbed (blank NOR flash, captured LCD); app/DSP real.
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_app.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

/* ---------------- HAL stubs ---------------- */
static flip_color_t captured[FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT];
void flip_log(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vfprintf(stdout, fmt, ap); va_end(ap);
}
void flip_log_hex(const uint8_t *d, uint32_t n) { (void)d; (void)n; }
int flip_lcd_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       const flip_color_t *pixels)
{
    for (uint16_t r = 0; r < h && y + r < FLIP_LCD_HEIGHT; r++)
        for (uint16_t c = 0; c < w && x + c < FLIP_LCD_WIDTH; c++)
            captured[(y + r) * FLIP_LCD_WIDTH + (x + c)] = pixels[r * w + c];
    return 0;
}
int flip_lcd_clear(flip_color_t color)
{
    for (uint32_t i = 0; i < FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT; i++)
        captured[i] = color;
    return 0;
}
int flip_lcd_backlight(uint32_t pct) { (void)pct; return 0; }
uint32_t flip_hal_read_buttons(void) { return 0; }
int32_t flip_hal_read_encoder_delta(void) { return 0; }
uint32_t flip_hal_read_adc(uint32_t ch) { (void)ch; return 2048; }
uint32_t flip_hal_read_volume_pct(void) { return 1000; }
static uint32_t stub_ms;
uint32_t flip_hal_ms(void) { return stub_ms; }
uint32_t flip_hal_us(void) { return 0; }
void flip_hal_wdt_feed(void) {}
void flip_hal_wdt_stop(void) {}
int flip_hal_init(void) { return 0; }
void flip_hal_deinit(void) {}
int flip_hal_run(void) { return 0; }
int flip_audio_setup(flip_audio_cb_t cb, void *u, uint32_t sr, uint32_t bs)
{ (void)cb; (void)u; (void)sr; (void)bs; return 0; }
int flip_audio_start(void) { return 0; }
void flip_audio_stop(void) {}
flip_usb_state_t flip_hal_usb_state(void) { return FLIP_USB_OFF; }
bool flip_hal_last_crash(flip_crash_info_t *out)
{ (void)out; return false; }
void flip_hal_usb_poll(void) {}
bool flip_hal_usb_needs_service(void) { return false; }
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

/* ---------------- helpers ---------------- */
static int failures;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

/* Hot chord DI: E2+A2+E3+G#3 strum, decaying, peak ~0.85 FS.
 * Deliberately harder than a single-note riff: factory presets
 * must survive a hard strum without hard clipping. */
typedef struct {
    double rms, dc;
    int peak;
    uint32_t clip;      /* samples at/near full scale, both ch */
    uint64_t hash;      /* FNV-1a over output samples */
    double band[12];     /* crude spectral fingerprint (Goertzel-ish) */
} audit_t;

static void render_chord(audit_t *a)
{
    static const double freqs[4] = { 82.4, 110.0, 164.8, 207.7 };
    const uint32_t total = FLIP_SAMPLE_RATE * 2u;
    double sum_sq = 0, sum = 0;
    double re[12] = {0}, im[12] = {0};
    static const double probe[12] = { 80,120,180,270,400,600,900,1350,2000,3000,4500,6750 };
    memset(a, 0, sizeof(*a));
    a->hash = 1469598103934665603ull;
    for (uint32_t base = 0; base < total; base += FLIP_BLOCK_SIZE) {
        int16_t in[FLIP_BLOCK_SIZE], ol[FLIP_BLOCK_SIZE], orr[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            uint32_t n = base + i;
            double t = (double)n / FLIP_SAMPLE_RATE;
            double note_t = fmod(t, 0.5);
            double env = exp(-note_t * 5.0);
            double v = 0;
            for (int k = 0; k < 4; k++)
                v += sin(2.0 * 3.141592653589793 * freqs[k] * t) * 0.22 +
                     sin(4.0 * 3.141592653589793 * freqs[k] * t) * 0.07;
            double s = v * env * 26000.0;
            if (s > 28000.0) s = 28000.0;
            if (s < -28000.0) s = -28000.0;
            in[i] = (int16_t)s;
        }
        flip_app_process_block(in, in, ol, orr, FLIP_BLOCK_SIZE);
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            uint32_t n = base + i;
            sum_sq += (double)ol[i] * ol[i];
            sum += ol[i];
            int al = abs((int)ol[i]), ar = abs((int)orr[i]);
            if (al > a->peak) a->peak = al;
            if (ar > a->peak) a->peak = ar;
            if (al >= 32760) a->clip++;
            if (ar >= 32760) a->clip++;
            a->hash ^= (uint64_t)(uint16_t)ol[i] +
                       ((uint64_t)(uint16_t)orr[i] << 16);
            a->hash *= 1099511628211ull;
            if (n >= FLIP_SAMPLE_RATE / 2u) { /* settled half */
                double t = (double)n / FLIP_SAMPLE_RATE;
                for (int b = 0; b < 12; b++) {
                    double ph = 2.0 * 3.141592653589793 * probe[b] * t;
                    re[b] += ol[i] * cos(ph);
                    im[b] += ol[i] * sin(ph);
                }
            }
        }
    }
    a->rms = sqrt(sum_sq / total);
    a->dc = sum / total;
    double mean = 0;
    for (int b = 0; b < 12; b++) {
        a->band[b] = log(sqrt(re[b] * re[b] + im[b] * im[b]) / total + 1.0);
        mean += a->band[b] / 12.0;
    }
    for (int b = 0; b < 12; b++) a->band[b] -= mean;
}

/* Parameter distance: weighted count of differing voicing fields.
 * Zero means the same voicing under another name. */
static int param_distance(const flip_fx_params_t *x,
                          const flip_fx_params_t *y)
{
    int d = 0;
    d += x->enabled != y->enabled;
    d += 3 * (x->amp_model != y->amp_model);
    d += 3 * (x->cab_model != y->cab_model);
    d += 2 * (x->drive_model != y->drive_model);
    d += abs((int)x->drive - (int)y->drive) / 8;
    d += 2 * (x->mod_model != y->mod_model);
    d += x->delay_model != y->delay_model;
    d += x->reverb_model != y->reverb_model;
    d += abs((int)x->bass - (int)y->bass) / 8;
    d += abs((int)x->mid - (int)y->mid) / 8;
    d += abs((int)x->treble - (int)y->treble) / 8;
    d += abs((int)x->delay_mix - (int)y->delay_mix) / 8;
    d += abs((int)x->reverb_mix - (int)y->reverb_mix) / 8;
    return d;
}

static void tap(uint32_t btn)
{
    flip_app_handle_input(btn, 0);
    flip_app_handle_input(0, 0);
    stub_ms += 50;
}

static uint64_t frame_hash(uint32_t *nonblank)
{
    memset(captured, 0, sizeof(captured));
    flip_app_render_ui();
    uint64_t h = 1469598103934665603ull;
    uint32_t nz = 0;
    flip_color_t bg = captured[0];
    for (uint32_t i = 0; i < FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT; i++) {
        h ^= captured[i];
        h *= 1099511628211ull;
        if (captured[i] != bg) nz++;
    }
    *nonblank = nz;
    return h;
}

int main(void)
{
    printf("flipside preset/UI audit\n");
    flip_app_init();

    /* ---- 80 factory presets ---- */
    static audit_t audits[FLIP_FACTORY_PRESET_COUNT];
    static flip_fx_params_t params[FLIP_FACTORY_PRESET_COUNT];
    static char names[FLIP_FACTORY_PRESET_COUNT][FLIP_PRESET_NAME_LEN];
    double rms_min = 1e18, rms_max = 0;
    int peak_max = 0;
    uint32_t clip_total = 0;
    for (uint8_t s = 0; s < FLIP_FACTORY_PRESET_COUNT; s++) {
        flip_app_load_preset(s);
        params[s] = flip_app_current_preset()->fx;
        memcpy(names[s], flip_app_current_preset()->name,
               FLIP_PRESET_NAME_LEN);
        flip_fx_reset_tails(&flip_fx);
        render_chord(&audits[s]);
        if (audits[s].rms < rms_min) rms_min = audits[s].rms;
        if (audits[s].rms > rms_max) rms_max = audits[s].rms;
        if (audits[s].peak > peak_max) peak_max = audits[s].peak;
        clip_total += audits[s].clip;
        printf("P%02u %-14s rms=%6.0f peak=%5d clip=%u dc=%6.1f "
               "master=%u drive=%u\n",
               s + 1, names[s], audits[s].rms, audits[s].peak,
               audits[s].clip, audits[s].dc, params[s].master,
               params[s].drive);
    }
    printf("audit: rms %.0f..%.0f (ratio %.2f) peak_max=%d clip=%u\n",
           rms_min, rms_max, rms_max / rms_min, peak_max, clip_total);

    /* Quality gates. Peak ceiling leaves ~1 dB headroom under a
     * hard strum; clip counts true full-scale samples. */
    CHECK(clip_total == 0, "no factory preset hard-clips on hot chord");
    CHECK(peak_max <= 31000, "factory peak <= 31000 (headroom)");
    CHECK(rms_min > 300.0, "quietest factory preset still audible");
    CHECK(rms_max / rms_min < 2.65,
          "preset level spread < 2.65x (set v3 loudness)");

    int min_pd = 1000, min_pair_a = -1, min_pair_b = -1;
    bool audio_dup = false, name_dup = false;
    double min_band_dist = 1e18; /* among param-close pairs */
    for (int i = 0; i < FLIP_FACTORY_PRESET_COUNT; i++)
        for (int j = i + 1; j < FLIP_FACTORY_PRESET_COUNT; j++) {
            int pd = param_distance(&params[i], &params[j]);
            if (pd < min_pd) { min_pd = pd; min_pair_a = i; min_pair_b = j; }
            if (audits[i].hash == audits[j].hash) audio_dup = true;
            if (strcmp(names[i], names[j]) == 0) name_dup = true;
            double bd = 0;
            for (int b = 0; b < 12; b++) {
                double d = audits[i].band[b] - audits[j].band[b];
                bd += d * d;
            }
            double norm = sqrt(bd / 12.0); /* RMS log-band distance */
            if (pd < 8 && norm < min_band_dist) min_band_dist = norm;
            if (pd < 6 || norm < 0.10)
                printf("near-dup P%02d/P%02d pd=%d band=%.4f\n",
                       i + 1, j + 1, pd, norm);
        }
    printf("audit: min param distance %d (P%02d/P%02d) "
           "min band distance (param-close) %.4f\n",
           min_pd, min_pair_a + 1, min_pair_b + 1, min_band_dist);
    CHECK(!name_dup, "factory names unique");
    /* Live-ready naming (set v3): no generic placeholders, the
     * church/show core is named for its job. */
    bool generic = false;
    for (int i = 0; i < FLIP_FACTORY_PRESET_COUNT; i++)
        if (!names[i][0] || strcmp(names[i], "CLEAN") == 0 ||
            strcmp(names[i], "CRUNCH") == 0 ||
            strcmp(names[i], "HIGH GAIN") == 0 ||
            strcmp(names[i], "LEAD") == 0)
            generic = true;
    CHECK(!generic, "all 80 factory presets meaningfully named");
    CHECK(strcmp(names[0], "SUNDAY CLEAN") == 0 &&
          strcmp(names[4], "DOTTED GRACE") == 0 &&
          strcmp(names[79], "FLIPSIDE LIVE") == 0,
          "live/worship core names pinned");
    CHECK(strcmp(flip_app_factory_category_name(0), "LIVE") == 0 &&
          strcmp(flip_app_factory_category_name(4), "WORSHIP") == 0 &&
          strcmp(flip_app_factory_category_name(79), "SHOW") == 0,
          "LIVE/WORSHIP/SHOW categories pinned");
    CHECK(!audio_dup, "no two factory presets render identically");
    CHECK(min_pd >= 4, "no near-duplicate factory voicings (params)");
    CHECK(min_band_dist > 0.10,
          "no near-duplicate factory voicings (spectrum)");

    /* ---- categories, factory scenes, install choice ---- */
    {
        bool cat_seen[FLIP_FACTORY_CAT_COUNT] = { false };
        bool scenes_ok = true, scene_distinct = true;
        for (uint8_t s2 = 0; s2 < FLIP_FACTORY_PRESET_COUNT; s2++) {
            cat_seen[flip_app_factory_category(s2)] = true;
            if (!flip_app_factory_category_name(s2)) scenes_ok = false;
            flip_app_load_preset(s2);
            for (int sc = 0; sc < 4; sc++)
                if (!flip_app_scene_enabled((uint8_t)sc))
                    scenes_ok = false;
            const flip_fx_params_t *a = flip_app_scene_params(0);
            for (int sc = 1; sc < 4; sc++) {
                const flip_fx_params_t *x =
                    flip_app_scene_params((uint8_t)sc);
                if (x->drive == a->drive &&
                    x->delay_mix == a->delay_mix &&
                    x->reverb_mix == a->reverb_mix)
                    scene_distinct = false;
                if (x->amp_model != a->amp_model ||
                    x->cab_model != a->cab_model)
                    scene_distinct = false; /* models stay A's */
            }
            /* B rhythm = less drive, C lead = more drive. */
            if (flip_app_scene_params(1)->drive >= a->drive &&
                a->drive > 18)
                scene_distinct = false;
            if (flip_app_scene_params(2)->drive <= a->drive &&
                a->drive < 84)
                scene_distinct = false;
        }
        bool all_cat = true;
        for (int c = 0; c < FLIP_FACTORY_CAT_COUNT; c++)
            if (!cat_seen[c]) all_cat = false;
        CHECK(all_cat, "all 9 stock categories populated");
        CHECK(scenes_ok, "factory scenes A-D enabled on all 80");
        CHECK(scene_distinct,
              "factory scenes B/C/D distinct, models stay A");
        CHECK(flip_app_factory_category_name(80) == NULL,
              "category name NULL out of range");
    }
    /* Install choice on this blank bank: pending at boot,
     * BACKUP records without writing presets, STOCK seeds
     * all 80 and persists across reboot. */
    CHECK(flip_app_install_pending(),
          "install choice pending on blank bank");
    CHECK(flip_app_install_choose(9) == -1 &&
          flip_app_install_pending(),
          "invalid install choice rejected, still pending");
    CHECK(flip_app_install_choose(FLIP_INSTALL_BACKUP) == 0 &&
          !flip_app_install_pending() &&
          flip_app_stored_preset_count() == 0,
          "BACKUP choice records, writes no presets");
    flip_app_init();
    CHECK(flip_app_install_choice() == FLIP_INSTALL_BACKUP,
          "BACKUP choice persists across reboot");
    CHECK(flip_app_install_choose(FLIP_INSTALL_STOCK) == 0 &&
          flip_app_stored_preset_count() == 80,
          "STOCK choice seeds all 80 presets");
    flip_app_init();
    CHECK(flip_app_install_choice() == FLIP_INSTALL_STOCK &&
          flip_app_stored_preset_count() == 80,
          "STOCK set + choice persist across reboot");
    flip_app_load_preset(79);
    CHECK(strcmp(flip_app_current_preset()->name, "FLIPSIDE LIVE") == 0 &&
          flip_app_scene_enabled(3),
          "seeded P80 loads from bank with scenes");

    /* ---- 22 UI screens ---- */
    flip_app_load_preset(0);
    /* HOME cycle visits 18 top screens; collect in visit order. */
    bool seen[UI_MODE_COUNT] = { false };
    uint64_t hashes[UI_MODE_COUNT] = { 0 };
    uint32_t nonblank[UI_MODE_COUNT] = { 0 };
    for (int i = 0; i < 20 && flip_app_ui_mode() != UI_HOME; i++)
        tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_HOME, "UI starts/cycles back to HOME");
    for (int step = 0; step < 20; step++) {
        ui_mode_t m = flip_app_ui_mode();
        if (!seen[m]) {
            seen[m] = true;
            hashes[m] = frame_hash(&nonblank[m]);
            static const char *screen_names[UI_MODE_COUNT] = {
                "HOME","CHAIN","PARAM","TUNER","METRO","LOOPER",
                "SCENE","SETTINGS","STAGE","PRESETS","MODEL",
                "RENAME","GLOBAL_EQ","SETLIST","CONNECT","SYSTEM",
                "NAM","MORPH","PITCH","KEYS","AUTO","PEDALBOARD"
            };
            printf("screen %-10s nonblank=%u hash=%016llx\n",
                   screen_names[m], nonblank[m],
                   (unsigned long long)hashes[m]);
        }
        tap(FLIP_BTN_HOME);
        if (flip_app_ui_mode() == UI_HOME && step > 0) break;
    }
    /* Sub-screens: MODEL from HOME PUSH, PARAM from CHAIN PUSH,
     * RENAME from long PUSH on HOME. */
    for (int i = 0; i < 20 && flip_app_ui_mode() != UI_HOME; i++)
        tap(FLIP_BTN_HOME);
    tap(FLIP_BTN_PUSH); /* HOME short PUSH -> MODEL (on release) */
    if (flip_app_ui_mode() == UI_MODEL && !seen[UI_MODEL]) {
        seen[UI_MODEL] = true;
        hashes[UI_MODEL] = frame_hash(&nonblank[UI_MODEL]);
    }
    tap(FLIP_BTN_HOME); /* MODEL -> CHAIN */
    tap(FLIP_BTN_PUSH); /* CHAIN PUSH -> PARAM (or MODEL on CAB) */
    if (flip_app_ui_mode() == UI_MODEL) { /* CAB row: back, move, retry */
        tap(FLIP_BTN_HOME);
        flip_app_handle_input(0, 1);
        tap(FLIP_BTN_PUSH);
    }
    if (flip_app_ui_mode() == UI_PARAM && !seen[UI_PARAM]) {
        seen[UI_PARAM] = true;
        hashes[UI_PARAM] = frame_hash(&nonblank[UI_PARAM]);
    }
    for (int i = 0; i < 20 && flip_app_ui_mode() != UI_HOME; i++)
        tap(FLIP_BTN_HOME);
    /* Long PUSH on HOME (>=600 ms held) opens RENAME. */
    flip_app_handle_input(FLIP_BTN_PUSH, 0);
    stub_ms += 700;
    flip_app_handle_input(FLIP_BTN_PUSH, 0);
    flip_app_handle_input(0, 0);
    if (flip_app_ui_mode() == UI_RENAME && !seen[UI_RENAME]) {
        seen[UI_RENAME] = true;
        hashes[UI_RENAME] = frame_hash(&nonblank[UI_RENAME]);
    }
    /* PEDALBOARD sub-screen: CHAIN + long PARA. */
    for (int i = 0; i < 20 && flip_app_ui_mode() != UI_HOME; i++)
        tap(FLIP_BTN_HOME);
    tap(FLIP_BTN_HOME); /* CHAIN */
    flip_app_handle_input(FLIP_BTN_PARA, 0);
    stub_ms += 700;
    flip_app_handle_input(FLIP_BTN_PARA, 0);
    flip_app_handle_input(0, 0);
    if (flip_app_ui_mode() == UI_PEDALBOARD &&
        !seen[UI_PEDALBOARD]) {
        seen[UI_PEDALBOARD] = true;
        hashes[UI_PEDALBOARD] =
            frame_hash(&nonblank[UI_PEDALBOARD]);
    }
    printf("audit: rename reached=%d mode=%d\n",
           seen[UI_RENAME] ? 1 : 0, (int)flip_app_ui_mode());

    int seen_count = 0;
    bool all_nonblank = true, frames_distinct = true;
    for (int m = 0; m < UI_MODE_COUNT; m++) {
        if (seen[m]) {
            seen_count++;
            if (nonblank[m] < 500) all_nonblank = false;
        }
        for (int n = m + 1; n < UI_MODE_COUNT; n++)
            if (seen[m] && seen[n] && hashes[m] == hashes[n])
                frames_distinct = false;
    }
    printf("audit: screens seen %d/%d\n", seen_count, (int)UI_MODE_COUNT);
    CHECK(UI_MODE_COUNT == 22, "22 UI screens declared");
    CHECK(seen_count == UI_MODE_COUNT,
          "all 22 screens reachable via real input");
    CHECK(all_nonblank, "every screen renders non-blank");
    CHECK(frames_distinct, "every screen renders a distinct frame");

    /* Input pass: encoder + L/R on every top screen must keep a
     * valid mode and a renderable frame (no dead/crashing screen). */
    flip_app_init();
    bool input_ok = true;
    for (int step = 0; step < 18; step++) {
        flip_app_handle_input(0, 1);
        tap(FLIP_BTN_RIGHT);
        tap(FLIP_BTN_LEFT);
        uint32_t nb = 0;
        (void)frame_hash(&nb);
        if (flip_app_ui_mode() >= UI_MODE_COUNT || nb < 500)
            input_ok = false;
        tap(FLIP_BTN_HOME);
    }
    CHECK(input_ok, "encoder+L/R safe on every top screen");

    printf(failures ? "AUDIT FAIL (%d)\n" : "AUDIT PASS\n", failures);
    return failures ? 1 : 0;
}
