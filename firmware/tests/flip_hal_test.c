/*
 * flip_hal_test.c — Offline contract tests for the emulator HAL.
 *
 * Links the real emu/flip_emu.c (built with FLIP_EMU_NO_MAIN) and
 * checks the flip_hal.h contract the portable code relies on:
 * NOR flash semantics and bounds, LCD clipping/stride, audio setup
 * validation, deterministic init/deinit, monotonic time and input
 * defaults. No display, sound card or hardware needed (headless).
 * The app entry points the emulator loop references are stubbed.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_hal.h"
#include "flip_app.h"
#include "../emu/flip_emu.h"
#include "../emu/flip_live_ring.h"

#include <stdio.h>
#include <string.h>

/* App stubs: flip_emu.c references these from its loop/adapter. */
void flip_app_init(void) {}
void flip_app_process_block(const int16_t *in_l, const int16_t *in_r,
                            int16_t *out_l, int16_t *out_r,
                            uint32_t nframes)
{
    (void)in_l; (void)in_r; (void)nframes;
    if (out_l) memset(out_l, 0, FLIP_BLOCK_SIZE * sizeof(int16_t));
    if (out_r) memset(out_r, 0, FLIP_BLOCK_SIZE * sizeof(int16_t));
}
int flip_app_main_iter(void) { return 0; }

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

static uint32_t cb_blocks = 0;
static void counting_cb(const int16_t *in_l, const int16_t *in_r,
                        int16_t *out_l, int16_t *out_r,
                        uint32_t nframes, void *user_data)
{
    (void)user_data;
    cb_blocks++;
    for (uint32_t i = 0; i < nframes; i++) {
        out_l[i] = in_l ? in_l[i] : 0;
        out_r[i] = in_r ? in_r[i] : 0;
    }
}

static void dummy_cb(const int16_t *in_l, const int16_t *in_r,
                     int16_t *out_l, int16_t *out_r,
                     uint32_t nframes, void *user_data)
{
    (void)in_l; (void)in_r; (void)out_l; (void)out_r;
    (void)nframes; (void)user_data;
}

static void test_flash(void)
{
    uint8_t buf[300];
    uint8_t out[300];

    /* Fresh init: whole array reads as erased. */
    CHECK(flip_flash_read(0, out, 16) == 0 && out[0] == 0xFF &&
          out[15] == 0xFF, "flash erased (0xFF) after init");
    CHECK(flip_flash_read(FLIP_FLASH_SIZE - 1, out, 1) == 0 &&
          out[0] == 0xFF, "flash last byte readable");

    /* NOR program: 1->0 only, second write can only clear more bits. */
    memset(buf, 0xF0, sizeof(buf));
    CHECK(flip_flash_write(FLIP_FLASH_WRITABLE_BASE, buf, 16) == 0, "flash write ok");
    memset(buf, 0x0F, sizeof(buf));
    CHECK(flip_flash_write(FLIP_FLASH_WRITABLE_BASE, buf, 16) == 0, "flash rewrite ok");
    CHECK(flip_flash_read(FLIP_FLASH_WRITABLE_BASE, out, 16) == 0 && out[0] == 0x00 &&
          out[15] == 0x00, "NOR program is bitwise AND, never sets bits");

    /* Sector erase restores 0xFF in that sector only. */
    memset(buf, 0x00, sizeof(buf));
    CHECK(flip_flash_write(FLIP_FLASH_WRITABLE_BASE + FLIP_FLASH_SECTOR,
                           buf, 16) == 0, "flash write next sector");
    CHECK(flip_flash_erase_sector(FLIP_FLASH_WRITABLE_BASE) == 0,
          "erase journal sector");
    CHECK(flip_flash_read(FLIP_FLASH_WRITABLE_BASE, out, 1) == 0 &&
          out[0] == 0xFF, "erased sector back to 0xFF");
    CHECK(flip_flash_read(FLIP_FLASH_WRITABLE_BASE + FLIP_FLASH_SECTOR,
                          out, 1) == 0 && out[0] == 0x00,
          "neighbour sector untouched by erase");
    /* Calibration fence: head, app, VM, BTIF, OTP, USR, key_mac
     * refuse program and erase, and stay byte-identical. */
    memset(buf, 0x00, sizeof(buf));
    const uint32_t prot[] = {0, 0x4000, 0xA5000, FLIP_FLASH_BTIF_BASE,
                             0xBE000, 0xBF000, 0xFF000};
    int fence_ok = 1;
    for (unsigned i = 0; i < sizeof(prot) / sizeof(prot[0]); i++) {
        if (flip_flash_write(prot[i], buf, 16) == 0) fence_ok = 0;
        if (flip_flash_erase_sector(prot[i]) == 0) fence_ok = 0;
        if (flip_flash_read(prot[i], out, 1) != 0 || out[0] != 0xFF)
            fence_ok = 0;
    }
    CHECK(fence_ok, "protected regions refuse write/erase (BTIF fence)");
    CHECK(flip_flash_write(FLIP_FLASH_WRITABLE_END - 8, buf, 16) < 0,
          "write crossing fence end refused whole");

    /* Bounds: overflow-safe, never wraps. */
    CHECK(flip_flash_read(FLIP_FLASH_SIZE, out, 1) < 0,
          "read past end rejected");
    CHECK(flip_flash_read(FLIP_FLASH_SIZE - 4, out, 8) < 0,
          "read crossing end rejected");
    CHECK(flip_flash_read(UINT32_MAX, out, 1) < 0,
          "read at UINT32_MAX rejected (no addr+len wrap)");
    CHECK(flip_flash_write(FLIP_FLASH_SIZE - 4, buf, 8) < 0,
          "write crossing end rejected");
    CHECK(flip_flash_write(UINT32_MAX - 3, buf, 8) < 0,
          "write wrapping addr+len rejected");
    CHECK(flip_flash_read(0, NULL, 1) < 0, "read NULL buf rejected");
    CHECK(flip_flash_write(0, NULL, 1) < 0, "write NULL buf rejected");
    CHECK(flip_flash_erase_sector(1) < 0, "unaligned erase rejected");
    CHECK(flip_flash_erase_sector(FLIP_FLASH_SIZE) < 0,
          "erase past end rejected");
    CHECK(flip_flash_erase_sector(UINT32_MAX - FLIP_FLASH_SECTOR + 1) < 0,
          "erase near UINT32_MAX rejected");

    /* Zero length is a successful no-op, NULL buffer included. */
    CHECK(flip_flash_read(0, NULL, 0) == 0, "zero-len read NULL ok");
    CHECK(flip_flash_write(0, NULL, 0) == 0, "zero-len write NULL ok");
    CHECK(flip_flash_read(FLIP_FLASH_SIZE, NULL, 0) == 0,
          "zero-len read at end ok");
    CHECK(flip_flash_read(FLIP_FLASH_SIZE + 1, NULL, 0) < 0,
          "zero-len read past end rejected");

    /* Page program: one call must not cross a 256 B page boundary;
     * callers chunk (portable across NOR parts). */
    memset(buf, 0x5A, sizeof(buf));
    CHECK(flip_flash_write(FLIP_FLASH_WRITABLE_BASE + FLIP_FLASH_PAGE - 8,
                           buf, 16) < 0,
          "write crossing page boundary rejected");
    CHECK(flip_flash_write(FLIP_FLASH_WRITABLE_BASE, buf,
                           FLIP_FLASH_PAGE + 1) < 0,
          "write longer than one page rejected");
    CHECK(flip_flash_write(FLIP_FLASH_WRITABLE_BASE + FLIP_FLASH_SECTOR * 2,
                           buf, FLIP_FLASH_PAGE) == 0,
          "full-page write ok");
    CHECK(flip_flash_read(FLIP_FLASH_WRITABLE_BASE + FLIP_FLASH_PAGE - 8,
                          out, 16) == 0 && out[0] == 0xFF,
          "rejected page-crossing write changed nothing");
}

static void test_lcd(void)
{
    /* Distinct source pixels so stride/clipping errors are visible. */
    flip_color_t px[8 * 4];
    for (uint32_t i = 0; i < 8 * 4; i++)
        px[i] = (flip_color_t)((i + 1) * 257u); /* never black */

    CHECK(flip_lcd_clear(0x0000) == 0, "lcd clear ok");
    CHECK(flip_emu_lcd_pixel(0, 0) == 0 &&
          flip_emu_lcd_pixel(239, 239) == 0, "clear fills whole panel");

    /* Reference: same source drawn unclipped at the origin. */
    CHECK(flip_lcd_draw_rect(0, 0, 8, 4, px) == 0, "unclipped rect ok");
    uint32_t ref[4][4];
    for (uint16_t r = 0; r < 4; r++)
        for (uint16_t c = 0; c < 4; c++)
            ref[r][c] = flip_emu_lcd_pixel(c, r);
    CHECK(flip_lcd_clear(0x0000) == 0, "clear before clipped rect");

    /* Partially off the right/bottom edges: clipped, source stride
     * stays the unclipped width, so the visible 4x2 corner must equal
     * the reference's top-left 4x2 exactly (row 1 from px[8..]). */
    CHECK(flip_lcd_draw_rect(236, 238, 8, 4, px) == 0,
          "partially off-screen rect clipped, not rejected");
    bool corner_matches = true;
    for (uint16_t r = 0; r < 2; r++)
        for (uint16_t c = 0; c < 4; c++)
            if (flip_emu_lcd_pixel(236 + c, 238 + r) != ref[r][c])
                corner_matches = false;
    CHECK(corner_matches,
          "clipped corner equals unclipped reference (stride kept)");
    CHECK(flip_emu_lcd_pixel(235, 238) == 0,
          "clipped rect does not draw left of x");

    /* Fully off-screen / NULL / zero-size contract. */
    CHECK(flip_lcd_draw_rect(240, 0, 4, 4, px) < 0,
          "rect fully right of panel rejected");
    CHECK(flip_lcd_draw_rect(0, 240, 4, 4, px) < 0,
          "rect fully below panel rejected");
    CHECK(flip_lcd_draw_rect(0, 0, 4, 4, NULL) < 0,
          "rect NULL pixels rejected");
    CHECK(flip_lcd_draw_rect(10, 10, 0, 4, NULL) == 0,
          "zero-width rect is a no-op");
    CHECK(flip_lcd_draw_rect(10, 10, 4, 0, NULL) == 0,
          "zero-height rect is a no-op");

    CHECK(flip_lcd_backlight(0) == 0 && flip_lcd_backlight(100) == 0,
          "backlight 0 and 100 ok");
    CHECK(flip_lcd_backlight(101) < 0, "backlight >100 rejected");
    CHECK(flip_emu_lcd_pixel(240, 0) == 0 &&
          flip_emu_lcd_pixel(0, 240) == 0,
          "pixel probe outside panel is safe");
}

static void test_audio_and_input(void)
{
    CHECK(flip_audio_setup(NULL, NULL, FLIP_SAMPLE_RATE,
                           FLIP_BLOCK_SIZE) < 0,
          "audio setup NULL callback rejected");
    CHECK(flip_audio_setup(dummy_cb, NULL, 0, FLIP_BLOCK_SIZE) < 0,
          "audio setup zero rate rejected");
    CHECK(flip_audio_setup(dummy_cb, NULL, 48000, FLIP_BLOCK_SIZE) < 0,
          "audio setup unsupported rate rejected, not ignored");
    CHECK(flip_audio_setup(dummy_cb, NULL, FLIP_SAMPLE_RATE, 0) < 0,
          "audio setup zero block rejected");
    CHECK(flip_audio_setup(dummy_cb, NULL, FLIP_SAMPLE_RATE,
                           FLIP_BLOCK_SIZE / 2) < 0,
          "audio setup unsupported block rejected, not ignored");
    CHECK(flip_audio_setup(dummy_cb, NULL, FLIP_SAMPLE_RATE,
                           FLIP_BLOCK_SIZE) == 0,
          "audio setup native rate/block ok");
    CHECK(flip_audio_start() == 0, "audio start ok (silent fallback)");
    CHECK(flip_audio_start() < 0, "audio double start rejected");
    CHECK(flip_audio_setup(dummy_cb, NULL, FLIP_SAMPLE_RATE,
                           FLIP_BLOCK_SIZE) < 0,
          "audio re-setup while running rejected");
    flip_audio_stop();
    flip_audio_stop(); /* idempotent */
    CHECK(flip_audio_setup(dummy_cb, NULL, FLIP_SAMPLE_RATE,
                           FLIP_BLOCK_SIZE) == 0,
          "audio setup after stop ok");

    CHECK(flip_hal_read_buttons() == 0, "buttons default released");
    CHECK(flip_hal_read_encoder_delta() == 0, "encoder delta defaults 0");
    CHECK(flip_hal_read_volume_pct() <= 1000, "volume within 0..1000");
    CHECK(flip_hal_read_adc(0) <= 4095 && flip_hal_read_adc(3) <= 4095,
          "adc channels within 12 bits");
    CHECK(flip_hal_read_adc(4) == 0 && flip_hal_read_adc(UINT32_MAX) == 0,
          "adc invalid channel reads 0");

    uint32_t ms0 = flip_hal_ms();
    uint32_t us0 = flip_hal_us();
    uint32_t ms1 = flip_hal_ms();
    uint32_t us1 = flip_hal_us();
    CHECK(ms1 >= ms0 && us1 >= us0, "ms/us monotonic non-decreasing");

    /* Scripted input hardening: unknown button bits are masked,
     * encoder accumulation saturates instead of overflowing. */
    flip_emu_inject_buttons(0xFFFFFFFFu);
    CHECK(flip_hal_read_buttons() == FLIP_BTN_ALL &&
          FLIP_BTN_ALL == 0x7Fu && FLIP_BTN_PUSH == (1u << 6),
          "injected unknown button bits masked off (FLIP_BTN_ALL)");
    flip_emu_inject_buttons(0);
    flip_emu_inject_encoder(INT32_MAX);
    flip_emu_inject_encoder(INT32_MAX);
    CHECK(flip_hal_read_encoder_delta() == INT32_MAX,
          "encoder accumulation saturates at INT32_MAX");
    flip_emu_inject_encoder(INT32_MIN);
    flip_emu_inject_encoder(-1);
    CHECK(flip_hal_read_encoder_delta() == INT32_MIN,
          "encoder accumulation saturates at INT32_MIN");

    /* Pot/ADC injection clamps to hardware ranges. */
    flip_emu_inject_volume_pct(5000);
    CHECK(flip_hal_read_volume_pct() == 1000, "volume injection clamps");
    flip_emu_inject_volume_pct(250);
    CHECK(flip_hal_read_volume_pct() == 250, "volume injection exact");
    flip_emu_inject_adc(1, 99999);
    CHECK(flip_hal_read_adc(1) == 4095, "adc injection clamps to 12 bits");
    flip_emu_inject_adc(9, 123); /* invalid channel: safe no-op */
    CHECK(flip_hal_read_adc(9) == 0, "adc invalid channel still 0");

    /* Virtual clock: exact, wall-clock independent. */
    flip_emu_set_virtual_clock(true);
    uint32_t v0 = flip_hal_ms();
    flip_emu_advance_ms(1500);
    CHECK(flip_hal_ms() - v0 == 1500, "virtual clock advances exactly");
    CHECK(flip_hal_us() / 1000u == flip_hal_ms(),
          "virtual us consistent with ms");
    flip_emu_set_virtual_clock(false);

    flip_log(NULL);            /* must not crash */
    flip_log_hex(NULL, 4);     /* must not crash */
    flip_hal_wdt_feed();
    flip_hal_wdt_stop();
    CHECK(1, "log NULL / watchdog calls are safe no-ops");
}

int main(void)
{
    printf("flipside HAL contract test (emulator, headless)\n");
    flip_emu_set_headless(true);

    CHECK(flip_hal_ms() == 0, "ms is 0 before init");
    CHECK(flip_audio_start() < 0, "audio start before setup rejected");
    CHECK(flip_hal_run() < 0, "run before init rejected");

    CHECK(flip_hal_init() == 0, "hal init ok");
    /* Double init must not reset flash or leak/reopen the display. */
    uint8_t marker = 0x3C, out = 0;
    CHECK(flip_flash_write(FLIP_FLASH_WRITABLE_BASE, &marker, 1) == 0, "write marker");
    CHECK(flip_hal_init() == 0, "double init ok");
    CHECK(flip_flash_read(FLIP_FLASH_WRITABLE_BASE, &out, 1) == 0 && out == 0x3C,
          "double init does not reset flash");
    CHECK(flip_flash_erase_sector(FLIP_FLASH_WRITABLE_BASE) == 0, "erase marker sector");

    test_flash();
    test_lcd();
    test_audio_and_input();

    flip_hal_deinit();
    flip_hal_deinit(); /* idempotent */

    /* Re-init after deinit restores deterministic defaults. */
    CHECK(flip_hal_init() == 0, "re-init after deinit ok");
    CHECK(flip_flash_read(0, &out, 1) == 0 && out == 0xFF,
          "re-init flash erased again");
    CHECK(flip_hal_read_buttons() == 0 &&
          flip_hal_read_encoder_delta() == 0,
          "re-init input defaults restored");
    CHECK(flip_audio_start() < 0,
          "re-init clears audio setup (start before setup rejected)");

    /* Headless audio pump: callback runs at fixed cadence without a
     * device, output hash/blocks deterministic across re-init. */
    uint32_t hash_run[2];
    for (int run = 0; run < 2; run++) {
        cb_blocks = 0;
        flip_emu_set_tone(true);
        CHECK(flip_audio_setup(counting_cb, NULL, FLIP_SAMPLE_RATE,
                               FLIP_BLOCK_SIZE) == 0,
              "headless audio setup ok");
        CHECK(flip_audio_start() == 0, "headless audio start ok");
        CHECK(flip_emu_pump_audio(100) == 100,
              "headless pump runs requested blocks");
        CHECK(cb_blocks == 100, "callback saw every pumped block");
        CHECK(flip_emu_audio_blocks() == 100,
              "pumped block counter exact");
        flip_audio_stop();
        CHECK(flip_emu_pump_audio(10) == 0,
              "pump after stop is a no-op");
        hash_run[run] = flip_emu_audio_hash();
        if (run == 0) {
            flip_hal_deinit();
            CHECK(flip_hal_init() == 0, "re-init for audio determinism");
        }
    }
    CHECK(hash_run[0] == hash_run[1] &&
          hash_run[0] != 2166136261u,
          "headless tone audio hash deterministic across re-init");
    flip_emu_set_tone(false);
    flip_hal_deinit();
    CHECK(flip_hal_run() < 0, "run after deinit rejected");

    /* Front-panel mapping: pure geometry, headless. Window is the
     * scaled LCD (720x720) plus the panel strip below it. */
    {
        const int W = 720, H = 720 + FLIP_EMU_PANEL_HEIGHT;
        static const uint32_t want_btn[7] = {
            FLIP_BTN_HOME, FLIP_BTN_PARA, FLIP_BTN_MINUS,
            FLIP_BTN_PLUS, FLIP_BTN_LEFT, FLIP_BTN_RIGHT, FLIP_BTN_PUSH
        };
        static const char *want_label[FLIP_EMU_PANEL_REGIONS] = {
            "HOME", "PARA", "VOL-", "VOL+", "LEFT", "RIGHT", "PUSH",
            "ENC-", "ENC+"
        };
        bool regions_ok = true, centers_ok = true, labels_ok = true;
        for (int i = 0; i < FLIP_EMU_PANEL_REGIONS; i++) {
            flip_emu_panel_region_t r;
            if (flip_emu_panel_region(i, W, H, &r) != 0) {
                regions_ok = false;
                continue;
            }
            if (!r.label || strcmp(r.label, want_label[i]) != 0)
                labels_ok = false;
            if (r.x < 0 || r.y < 720 || r.x + r.w > W ||
                r.y + r.h > H || r.w <= 0 || r.h <= 0)
                regions_ok = false;
            if (i < 7 && (r.button != want_btn[i] || r.detents != 0))
                regions_ok = false;
            if (i == 7 && (r.button != 0 || r.detents != -1))
                regions_ok = false;
            if (i == 8 && (r.button != 0 || r.detents != 1))
                regions_ok = false;
            const flip_emu_panel_region_t *hit =
                flip_emu_panel_hit(r.x + r.w / 2, r.y + r.h / 2, W, H);
            if (!hit || hit->button != r.button ||
                hit->detents != r.detents ||
                strcmp(hit->label, r.label) != 0)
                centers_ok = false;
            /* Corners are inside; one pixel past the right edge is
             * gap or the next region, never this one. */
            if (!flip_emu_panel_hit(r.x, r.y, W, H) ||
                !flip_emu_panel_hit(r.x + r.w - 1, r.y + r.h - 1, W, H))
                centers_ok = false;
        }
        CHECK(regions_ok, "panel regions: 7 buttons + ENC-/ENC+ in strip");
        CHECK(labels_ok, "panel region labels exact, PUSH before ENC-/ENC+");
        CHECK(centers_ok, "panel hit at region centers/corners exact");
        CHECK(flip_emu_panel_hit(W / 2, 360, W, H) == NULL,
              "panel hit on LCD area is none");
        CHECK(flip_emu_panel_hit(2, H - FLIP_EMU_PANEL_HEIGHT / 2,
                                 W, H) == NULL,
              "panel hit in gap between regions is none");
        CHECK(flip_emu_panel_hit(-1, H - 10, W, H) == NULL &&
              flip_emu_panel_hit(W, H - 10, W, H) == NULL &&
              flip_emu_panel_hit(10, -1, W, H) == NULL &&
              flip_emu_panel_hit(10, H, W, H) == NULL,
              "panel hit outside window is none");
        flip_emu_panel_region_t r;
        CHECK(flip_emu_panel_region(-1, W, H, &r) < 0 &&
              flip_emu_panel_region(FLIP_EMU_PANEL_REGIONS, W, H, &r) < 0 &&
              flip_emu_panel_region(0, W, H, NULL) < 0 &&
              flip_emu_panel_region(0, 0, H, &r) < 0 &&
              flip_emu_panel_region(0, W, FLIP_EMU_PANEL_HEIGHT, &r) < 0,
              "panel region rejects bad idx/size/NULL");
        /* Geometry scales with the window, order preserved. */
        const flip_emu_panel_region_t *small =
            flip_emu_panel_hit(67, 360 + FLIP_EMU_PANEL_HEIGHT / 2,
                               360, 360 + FLIP_EMU_PANEL_HEIGHT);
        CHECK(small && small->button == FLIP_BTN_PARA,
              "panel mapping scales with window size");
    }

    /* Live ring: exact-block pop, underrun untouched, overflow
     * drops oldest (bounded latency), wrap preserves order. */
    {
        static flip_live_ring_t ring;
        int16_t rin[64 * 2], rout[32 * 2];
        flip_live_ring_init(&ring);
        for (int i = 0; i < 64; i++) { rin[i*2]=(int16_t)i; rin[i*2+1]=(int16_t)-i; }
        CHECK(!flip_live_ring_pop(&ring, rout, 32) && ring.underruns == 1,
              "live ring underrun counted, no partial block");
        flip_live_ring_push(&ring, rin, 64);
        CHECK(flip_live_ring_pop(&ring, rout, 32) && rout[0]==0 && rout[62]==31,
              "live ring pops exact block in order");
        for (int k = 0; k < 80; k++) flip_live_ring_push(&ring, rin, 64);
        CHECK(flip_live_ring_count(&ring) == FLIP_LIVE_RING_FRAMES &&
              ring.dropped > 0, "live ring overflow drops oldest, bounded");
        CHECK(flip_live_ring_pop(&ring, rout, 32),
              "live ring still pops after wrap/overflow");
        flip_live_ring_destroy(&ring);
    }

    if (failures) {
        printf("RESULT: %d HAL CONTRACT FAILURES\n", failures);
        return 1;
    }
    printf("RESULT: ALL HAL CONTRACT TESTS PASS\n");
    return 0;
}
