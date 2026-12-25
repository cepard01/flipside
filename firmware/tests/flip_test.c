/*
 * flip_test.c — Offline verification for FLIPSIDE (no sound card, no X11)
 *
 * Feeds a synthetic DI signal through the real app + DSP chain and checks:
 * output is non-silent and bounded for every factory preset, drive models
 * behave differently, delay produces a tail, preset/parameter input
 * navigation works, tap tempo sets delay time, and the rendered UI frame
 * is non-blank. HAL is stubbed here; app/DSP sources are the real ones.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include "flip_app.h"
#include "flip_param.h"
#include "flip_morph.h"
#include "flip_store.h"
#include "flip_bank.h"
#include "flip_control.h"
#include "flip_proto.h"
#include "flip_usb.h"
#include "flip_battery.h"
#include "flip_ui.h"
#include "flip_ble_midi.h"
#include "flip_bt_audio.h"
#include "../hal/flip_lcd_init.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

/* ---------------- HAL stubs ---------------- */

static flip_color_t captured[FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT];

void flip_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
}
void flip_log_hex(const uint8_t *data, uint32_t len) { (void)data; (void)len; }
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
static uint32_t stub_buttons;
static int32_t stub_encoder;
uint32_t flip_hal_read_buttons(void) { return stub_buttons; }
int32_t flip_hal_read_encoder_delta(void)
{
    int32_t d = stub_encoder;
    stub_encoder = 0;
    return d;
}
static uint32_t stub_adc[4] = {2048, 2048, 2048, 2048};
uint32_t flip_hal_read_adc(uint32_t channel)
{
    return channel < 4 ? stub_adc[channel] : 0;
}
static uint32_t stub_volume = 800;
static uint32_t stub_ms = 0;
uint32_t flip_hal_read_volume_pct(void) { return stub_volume; }
uint32_t flip_hal_ms(void) { return stub_ms; }
uint32_t flip_hal_us(void) { return 0; }
void flip_hal_wdt_feed(void) {}
void flip_hal_wdt_stop(void) {}
int flip_hal_init(void) { return 0; }
void flip_hal_deinit(void) {}
int flip_hal_run(void) { return 0; }
int flip_audio_setup(flip_audio_cb_t cb, void *user_data,
                     uint32_t sample_rate, uint32_t block_size)
{ (void)cb; (void)user_data; (void)sample_rate; (void)block_size; return 0; }
int flip_audio_start(void) { return 0; }
flip_usb_state_t flip_hal_usb_state(void) { return FLIP_USB_OFF; }
bool flip_hal_last_crash(flip_crash_info_t *out)
{ (void)out; return false; }
void flip_hal_usb_poll(void) {}
bool flip_hal_usb_needs_service(void) { return false; }
void flip_audio_stop(void) {}
/* NOR flash stub with real 1->0 programming semantics, so the
 * preset bank save/load paths run for real in this suite too. */
static uint8_t stub_flash[FLIP_FLASH_SIZE];
static bool stub_flash_ready;
static bool stub_flash_fail_writes; /* fault injection */
static void stub_flash_ensure(void)
{
    if (!stub_flash_ready) {
        memset(stub_flash, 0xFF, sizeof(stub_flash));
        stub_flash_ready = true;
    }
}
static void stub_flash_reset(void)
{
    memset(stub_flash, 0xFF, sizeof(stub_flash));
    stub_flash_ready = true;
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
    if (stub_flash_fail_writes) return -1;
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

/* ---------------- test helpers ---------------- */

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

/* Fault-injecting backend wrapper over a RAM NOR backend: lets the
 * store/bank error paths (backend read/program/erase failure, which
 * on hardware means a dead or wedged flash part) be exercised
 * deterministically. fail_read_from is a 1-based read-call index;
 * 0 disables it. */
typedef struct {
    flip_store_backend_t base;
    uint32_t read_calls;
    uint32_t fail_read_from;
    bool fail_reads;
    bool fail_program;
    bool fail_erase;
} fault_ctx_t;
static int fault_read(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    fault_ctx_t *f = ctx;
    f->read_calls++;
    if (f->fail_reads ||
        (f->fail_read_from && f->read_calls >= f->fail_read_from))
        return -1;
    return f->base.read(f->base.ctx, addr, buf, len);
}
static int fault_program(void *ctx, uint32_t addr, const uint8_t *buf,
                         uint32_t len)
{
    fault_ctx_t *f = ctx;
    if (f->fail_program) return -1;
    return f->base.program(f->base.ctx, addr, buf, len);
}
static int fault_erase(void *ctx, uint32_t addr)
{
    fault_ctx_t *f = ctx;
    if (f->fail_erase) return -1;
    return f->base.erase_sector(f->base.ctx, addr);
}
static flip_store_backend_t fault_backend(fault_ctx_t *f,
                                          const flip_store_backend_t *base)
{
    memset(f, 0, sizeof(*f));
    f->base = *base;
    flip_store_backend_t b = { fault_read, fault_program, fault_erase, f };
    return b;
}

/* Synthetic DI: plucked low E / A riff, 32-frame blocks. */
static void render_di(double seconds, double *rms_out, int *peak_out,
                      double *dc_out)
{
    uint32_t total = (uint32_t)(seconds * FLIP_SAMPLE_RATE);
    double sum_sq = 0.0, sum = 0.0;
    int peak = 0;
    for (uint32_t base = 0; base < total; base += FLIP_BLOCK_SIZE) {
        int16_t in_l[FLIP_BLOCK_SIZE], in_r[FLIP_BLOCK_SIZE];
        int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            uint32_t n = base + i;
            double t = (double)n / FLIP_SAMPLE_RATE;
            double note_t = fmod(t, 0.25);
            double freq = ((n / (FLIP_SAMPLE_RATE / 4)) % 2) ? 110.0 : 82.4;
            double env = exp(-note_t * 9.0);
            double v = sin(2.0 * 3.141592653589793 * freq * t) * 0.7 +
                       sin(4.0 * 3.141592653589793 * freq * t) * 0.25;
            in_l[i] = in_r[i] = (int16_t)(v * env * 16000.0);
        }
        flip_app_process_block(in_l, in_r, out_l, out_r, FLIP_BLOCK_SIZE);
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            sum_sq += (double)out_l[i] * out_l[i];
            sum += out_l[i];
            int a = abs(out_l[i]);
            if (a > peak) peak = a;
        }
    }
    *rms_out = sqrt(sum_sq / total);
    *peak_out = peak;
    *dc_out = sum / total;
}

/* One button tap through the app input path (press + release). */
static void tap_btn(uint32_t button)
{
    flip_app_handle_input(button, 0);
    flip_app_handle_input(0, 0);
}
/* HOME cycles top modes; cycle back to the HOME screen. */
static void go_home(void)
{
    for (int i = 0; i < 20 && flip_app_ui_mode() != UI_HOME; i++)
        tap_btn(FLIP_BTN_HOME);
}


/* Editor looper call: SET_LOOP/GET_LOOP with [subop, value u32]. */
static int editor_loop_call(uint8_t cmd, uint8_t subop,
                            uint32_t value, uint8_t *out,
                            uint8_t *rc)
{
    flip_proto_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.cmd = cmd;
    msg.len = 5;
    msg.payload[0] = subop;
    msg.payload[1] = (uint8_t)value;
    msg.payload[2] = (uint8_t)(value >> 8);
    msg.payload[3] = (uint8_t)(value >> 16);
    msg.payload[4] = (uint8_t)(value >> 24);
    return flip_app_editor_handle(&msg, rc, out, 300);
}

/* Editor drum call: SET_DRUM/GET_DRUM with [subop, value u16]. */
static int editor_drum_call(uint8_t cmd, uint8_t subop,
                            uint16_t value, uint8_t *out,
                            uint8_t *rc)
{
    flip_proto_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.cmd = cmd;
    msg.len = 3;
    msg.payload[0] = subop;
    msg.payload[1] = (uint8_t)value;
    msg.payload[2] = (uint8_t)(value >> 8);
    return flip_app_editor_handle(&msg, rc, out, 300);
}

/* USB-MIDI TX capture sink for the dispatch tests. */
static uint8_t test_txpkts[64][4];
static int test_txcount;
static void test_usb_tx(void *ctx, const uint8_t pkt[4])
{
    (void)ctx;
    if (test_txcount < 64) memcpy(test_txpkts[test_txcount++], pkt, 4);
}
/* BLE-MIDI TX capture sink (virtual peer replies). */
static uint8_t test_ble_txbuf[512];
static int test_ble_txlen;
static void test_ble_tx(void *ctx, const uint8_t *pkt, uint16_t len)
{
    (void)ctx;
    if (test_ble_txlen + len <= (int)sizeof(test_ble_txbuf)) {
        memcpy(test_ble_txbuf + test_ble_txlen, pkt, len);
        test_ble_txlen += len;
    }
}

/* Global-EQ sine render on an isolated chain (all blocks off):
 * returns RMS of the second half (filter settled). */
static double geq_sine_rms(double freq, const flip_global_eq_t *eq,
                           int16_t *keep, uint32_t keep_n)
{
    static flip_fx_chain_t chain;
    flip_fx_params_t p;
    memset(&p, 0, sizeof(p));
    p.enabled = 0; p.input_gain = 50; p.master = 80;
    p.bass = p.mid = p.treble = 50;
    p.eq_low = p.eq_mid = p.eq_high = 50;
    p.delay_ms = 380;
    for (int i = 0; i < 8; i++) p.order[i] = (uint8_t)i;
    flip_fx_init(&chain, &p);
    flip_fx_set_global_eq(&chain, eq);
    double sum = 0; uint32_t count = 0;
    for (uint32_t i = 0; i < 22059; i++) {
        int16_t in = (int16_t)(4000.0 *
            sin(2.0 * 3.141592653589793 * freq * i / 44118.0));
        int16_t ol, orr;
        flip_fx_process(&chain, &in, &in, &ol, &orr, 1);
        if (keep && i < keep_n) keep[i] = ol;
        if (i >= 11029) { sum += (double)ol * ol; count++; }
    }
    return sqrt(sum / count);
}

/* Coefficient equality for the set_params dirty-check: a chain
 * that reached params P through incremental applies must hold
 * exactly the coefficients of a fresh init with P (state fields
 * excluded -- they legitimately differ). */
static bool biquad_coefs_equal(const flip_biquad_t *a,
                               const flip_biquad_t *b)
{
    return a->b0 == b->b0 && a->b1 == b->b1 && a->b2 == b->b2 &&
           a->a1 == b->a1 && a->a2 == b->a2;
}
static bool fx_coefs_equal(const flip_fx_chain_t *a,
                           const flip_fx_chain_t *b)
{
    if (memcmp(a->cab_taps, b->cab_taps, sizeof(a->cab_taps)) != 0)
        return false;
    if (a->cab_body_active != b->cab_body_active) return false;
    for (int c = 0; c < 2; c++) {
        for (int i = 0; i < 3; i++)
            if (!biquad_coefs_equal(&a->ch[c].tone[i],
                                    &b->ch[c].tone[i]) ||
                !biquad_coefs_equal(&a->ch[c].eq[i],
                                    &b->ch[c].eq[i]))
                return false;
        if (!biquad_coefs_equal(&a->ch[c].cab_hp, &b->ch[c].cab_hp) ||
            !biquad_coefs_equal(&a->ch[c].cab_body,
                                &b->ch[c].cab_body) ||
            !biquad_coefs_equal(&a->ch[c].cab_pres,
                                &b->ch[c].cab_pres))
            return false;
    }
    for (int i = 0; i < 2; i++)
        if (!biquad_coefs_equal(&a->split_tone[i], &b->split_tone[i]))
            return false;
    if (!biquad_coefs_equal(&a->split_cab_hp, &b->split_cab_hp) ||
        !biquad_coefs_equal(&a->split_cab_pres, &b->split_cab_pres) ||
        !biquad_coefs_equal(&a->split_eq, &b->split_eq))
        return false;
    return a->coef_in_gain == b->coef_in_gain &&
           a->coef_master == b->coef_master &&
           a->coef_dly_mix == b->coef_dly_mix &&
           a->coef_dly_fb == b->coef_dly_fb &&
           a->coef_rev_mix == b->coef_rev_mix &&
           a->coef_gate_thr == b->coef_gate_thr &&
           a->coef_comp_thr == b->coef_comp_thr &&
           a->coef_comp_makeup == b->coef_comp_makeup &&
           a->coef_drive_gain == b->coef_drive_gain &&
           a->coef_drive_bias == b->coef_drive_bias &&
           a->coef_drive_lp == b->coef_drive_lp &&
           a->coef_drive_level == b->coef_drive_level &&
           a->coef_drive_hp == b->coef_drive_hp &&
           a->coef_rev_fb == b->coef_rev_fb &&
           a->coef_rev_damp == b->coef_rev_damp &&
           a->coef_mod_inc == b->coef_mod_inc &&
           a->coef_mod_depth == b->coef_mod_depth &&
           a->coef_mod_mix == b->coef_mod_mix &&
           a->coef_split_gain == b->coef_split_gain &&
           a->coef_split_bias == b->coef_split_bias &&
           a->coef_split_post_lp == b->coef_split_post_lp &&
           a->coef_split_level == b->coef_split_level &&
           a->coef_split_mix == b->coef_split_mix &&
           a->coef_split_cab_lp == b->coef_split_cab_lp &&
           a->coef_split_gate_thr == b->coef_split_gate_thr &&
           a->coef_split_comp_thr == b->coef_split_comp_thr &&
           a->coef_split_comp_makeup == b->coef_split_comp_makeup &&
           a->coef_split_drive2_gain == b->coef_split_drive2_gain &&
           a->coef_split_drive2_bias == b->coef_split_drive2_bias &&
           a->coef_split_drive2_lp == b->coef_split_drive2_lp &&
           a->coef_split_drive2_level == b->coef_split_drive2_level &&
           a->coef_split_mod_inc == b->coef_split_mod_inc &&
           a->coef_split_mod_depth == b->coef_split_mod_depth &&
           a->delay_len == b->delay_len;
}

/* NAM library test helpers: build a silent-but-valid FNM1 with
 * the given name and upload it to a library slot through the
 * editor protocol. Returns the NAM_COMMIT reply length. */
static int nam_test_upload(const char *name, int index,
                           uint8_t *out, uint32_t out_cap)
{
    static uint8_t bin[FLIP_NAM_BINARY_SIZE];
    memset(bin, 0, sizeof(bin));
    memcpy(bin, "FNM1", 4);
    bin[4] = 1;
    bin[6] = 0x80; bin[7] = 0xBB; /* 48000 LE */
    bin[10] = 0x4F; bin[11] = 0x07; /* 1871 LE */
    bin[12] = 100; bin[14] = 100;
    memcpy(bin + 16, name, strlen(name));
    bin[FLIP_NAM_BINARY_HEADER + 2 * (1821 + 49) + 1] = 0x08;
    static uint8_t joined[132 + 2 * FLIP_NAM_WEIGHTS];
    memcpy(joined, bin, 132);
    memcpy(joined + 132, bin + FLIP_NAM_BINARY_HEADER,
           2 * FLIP_NAM_WEIGHTS);
    uint32_t crc = flip_nam_crc32(joined, sizeof(joined));
    for (int i = 0; i < 4; i++)
        bin[132 + i] = (uint8_t)(crc >> (8 * i));
    flip_proto_msg_t msg;
    uint8_t rc = 0;
    for (uint32_t off = 0; off < sizeof(bin); off += 200) {
        uint32_t n = (uint32_t)sizeof(bin) - off > 200
                         ? 200 : (uint32_t)sizeof(bin) - off;
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_NAM_CHUNK;
        msg.len = (uint16_t)(3 + n);
        msg.payload[0] = (uint8_t)off;
        msg.payload[1] = (uint8_t)(off >> 8);
        msg.payload[2] = (uint8_t)n;
        memcpy(msg.payload + 3, bin + off, n);
        if (flip_app_editor_handle(&msg, &rc, out, out_cap) != 2)
            return -1;
    }
    uint32_t whole = flip_nam_crc32(bin, sizeof(bin));
    memset(&msg, 0, sizeof(msg));
    msg.cmd = FLIP_CMD_NAM_COMMIT;
    msg.len = index >= 0 ? 7 : 6;
    msg.payload[0] = (uint8_t)sizeof(bin);
    msg.payload[1] = (uint8_t)(sizeof(bin) >> 8);
    for (int i = 0; i < 4; i++)
        msg.payload[2 + i] = (uint8_t)(whole >> (8 * i));
    if (index >= 0) msg.payload[6] = (uint8_t)index;
    return flip_app_editor_handle(&msg, &rc, out, out_cap);
}
static int nam_test_set(uint8_t subop, uint16_t value,
                        uint8_t *out, uint32_t out_cap)
{
    flip_proto_msg_t msg;
    uint8_t rc = 0;
    memset(&msg, 0, sizeof(msg));
    msg.cmd = FLIP_CMD_SET_NAM;
    msg.len = 3;
    msg.payload[0] = subop;
    msg.payload[1] = (uint8_t)value;
    msg.payload[2] = (uint8_t)(value >> 8);
    return flip_app_editor_handle(&msg, &rc, out, out_cap);
}

int main(void)
{
    printf("flipside offline test\n");

    /* ALNK wire conversion: 24-bit right-aligned, RX not
     * sign-extended (bit 23 = sign, bits 31..24 zero). Negative
     * samples must stay negative, not wrap to large positives. */
    CHECK(flip_alnk_rx_to_q15(0x000000u) == 0, "alnk rx zero");
    CHECK(flip_alnk_rx_to_q15(0x7FFFFFu) == 32767, "alnk rx +full scale");
    CHECK(flip_alnk_rx_to_q15(0x800000u) == -32768, "alnk rx -full scale");
    CHECK(flip_alnk_rx_to_q15(0xFFFFFFu) == -1, "alnk rx -1 LSB24 -> -1");
    CHECK(flip_alnk_rx_to_q15(0xC00000u) == -16384, "alnk rx -half scale");
    CHECK(flip_alnk_rx_to_q15(0x400000u) == 16384, "alnk rx +half scale");
    CHECK(flip_alnk_rx_to_q15(0x000100u) == 1, "alnk rx small positive");
    CHECK(flip_alnk_rx_to_q15(0xFFFF00u) == -1, "alnk rx small negative");
    /* TX: Q15 << 7 (-6 dBFS headroom in the 24-bit range). */
    CHECK(flip_alnk_q15_to_tx(0) == 0, "alnk tx zero");
    CHECK(flip_alnk_q15_to_tx(32767) == 0x3FFF80, "alnk tx +full scale");
    CHECK(flip_alnk_q15_to_tx(-32768) == -0x400000, "alnk tx -full scale");
    CHECK(flip_alnk_q15_to_tx(-1) == -128, "alnk tx -1");
    /* Round trip Q15 -> TX word -> RX conversion halves amplitude
     * (the -6 dBFS headroom), sign preserved both ways. */
    CHECK(flip_alnk_rx_to_q15((uint32_t)flip_alnk_q15_to_tx(16384) & 0xFFFFFFu)
              == 8192, "alnk round trip positive");
    CHECK(flip_alnk_rx_to_q15((uint32_t)flip_alnk_q15_to_tx(-16384) & 0xFFFFFFu)
              == -8192, "alnk round trip negative");

    /* LCD init vs stock trace (docs/stock-emulation-feasibility.md):
     * pin exactly the observed values -- CASET 0..239, RASET
     * 40..279, MADCTL 0x60, COLMOD 0x55, INVON present after
     * COLMOD -- plus the window encoder's 16-bit row encoding
     * (row end 279 must not truncate to a byte). Gamma/porch/
     * power entries are UNVERIFIED and deliberately not pinned
     * as stock facts. */
    {
        const flip_lcd_init_entry_t *caset = NULL, *raset = NULL;
        const flip_lcd_init_entry_t *madctl = NULL, *colmod = NULL;
        int invon_at = -1, colmod_at = -1;
        bool lens_ok = true;
        for (size_t i = 0; i < FLIP_LCD_INIT_COUNT; i++) {
            const flip_lcd_init_entry_t *e = &flip_lcd_init_seq[i];
            if (e->cmd != FLIP_LCD_DELAY_CMD && e->len > 14)
                lens_ok = false;
            if (e->cmd == 0x2A) caset = e;
            if (e->cmd == 0x2B) raset = e;
            if (e->cmd == 0x36) madctl = e;
            if (e->cmd == 0x3A) { colmod = e; colmod_at = (int)i; }
            if (e->cmd == 0x21) invon_at = (int)i;
        }
        CHECK(lens_ok, "lcd init table entry lengths bounded");
        CHECK(caset && caset->len == 4 && caset->data[0] == 0x00 &&
              caset->data[1] == 0x00 && caset->data[2] == 0x00 &&
              caset->data[3] == 0xEF,
              "lcd CASET 0..239 matches stock trace");
        CHECK(raset && raset->len == 4 && raset->data[0] == 0x00 &&
              raset->data[1] == 40 && raset->data[2] == 0x01 &&
              raset->data[3] == 0x17,
              "lcd RASET 40..279 matches stock trace");
        CHECK(madctl && madctl->len == 1 && madctl->data[0] == 0x60,
              "lcd MADCTL 0x60 matches stock trace");
        CHECK(colmod && colmod->len == 1 && colmod->data[0] == 0x55,
              "lcd COLMOD 0x55 RGB565 matches stock trace");
        CHECK(invon_at > colmod_at && colmod_at >= 0,
              "lcd INVON present after COLMOD (stock)");
        uint8_t cb[4], rb[4];
        flip_lcd_window_bytes(0, 0, 240, 240, cb, rb);
        CHECK(cb[0] == 0 && cb[1] == 0 && cb[2] == 0 && cb[3] == 239 &&
              rb[0] == 0 && rb[1] == 40 && rb[2] == 0x01 &&
              rb[3] == 0x17,
              "lcd full-frame window = CASET 0..239 RASET 40..279");
        flip_lcd_window_bytes(10, 230, 20, 10, cb, rb);
        CHECK(cb[1] == 10 && cb[3] == 29 && rb[0] == 0x01 &&
              rb[1] == 0x0E && rb[2] == 0x01 && rb[3] == 0x17,
              "lcd bottom window rows 270..279 encode 16-bit");
        flip_lcd_window_bytes(239, 239, 1, 1, cb, rb);
        CHECK(cb[3] == 239 && rb[2] == 0x01 && rb[3] == 0x17,
              "lcd last pixel window encodes exactly");
    }

    flip_app_init();
    CHECK(flip_app_preset_count() == FLIP_USER_PRESET_COUNT,
          "80 user preset slots exposed");

    double rms_by_preset[FLIP_FACTORY_PRESET_COUNT];
    bool amp_seen[FLIP_AMP_MODEL_COUNT] = { false };
    bool cab_seen[FLIP_CAB_MODEL_COUNT] = { false };
    char factory_names[FLIP_FACTORY_PRESET_COUNT][FLIP_PRESET_NAME_LEN];
    for (uint8_t s = 0; s < FLIP_FACTORY_PRESET_COUNT; s++) {
        flip_app_load_preset(s);
        memcpy(factory_names[s], flip_app_current_preset()->name,
               FLIP_PRESET_NAME_LEN);
        amp_seen[flip_app_current_preset()->fx.amp_model] = true;
        cab_seen[flip_app_current_preset()->fx.cab_model] = true;
        flip_fx_reset_tails(&flip_fx);
        double rms, dc;
        int peak;
        render_di(2.0, &rms, &peak, &dc);
        rms_by_preset[s] = rms;
        printf("preset %u %-10s rms=%.0f peak=%d dc=%.1f\n",
               s + 1, flip_app_current_preset()->name, rms, peak, dc);
        char msg[80];
        snprintf(msg, sizeof(msg), "preset %u non-silent (rms>200)", s + 1);
        CHECK(rms > 200.0, msg);
        snprintf(msg, sizeof(msg), "preset %u bounded (peak<=32767)", s + 1);
        CHECK(peak <= 32767, msg);
        snprintf(msg, sizeof(msg), "preset %u low DC offset (|dc|<300)", s + 1);
        CHECK(fabs(dc) < 300.0, msg);
    }
    CHECK(rms_by_preset[2] != rms_by_preset[0],
          "high-gain preset differs from clean preset");
    {
        bool names_unique = true, amps_covered = true,
             cabs_covered = true;
        for (int a = 0; a < FLIP_FACTORY_PRESET_COUNT; a++)
            for (int b = a + 1; b < FLIP_FACTORY_PRESET_COUNT; b++)
                if (strcmp(factory_names[a], factory_names[b]) == 0)
                    names_unique = false;
        for (int m = 0; m < FLIP_AMP_MODEL_COUNT; m++)
            if (!amp_seen[m]) amps_covered = false;
        for (int m = 0; m < FLIP_CAB_MODEL_COUNT; m++)
            if (m != FLIP_CAB_IR && !cab_seen[m]) cabs_covered = false;
        CHECK(names_unique, "80 factory preset names unique");
        CHECK(amps_covered, "factory presets cover all 20 amp models");
        CHECK(cabs_covered && !cab_seen[FLIP_CAB_IR],
              "factory presets cover 20 built-in cabs, never user IR");
        CHECK(FLIP_AMP_MODEL_COUNT == 20 &&
              FLIP_CAB_BUILTIN_COUNT == 20 &&
              FLIP_CAB_MODEL_COUNT == FLIP_CAB_BUILTIN_COUNT + 1,
              "20 amp models, 20 built-in cabs + user IR");
    }

    /* Silence in -> (near) silence out once tails decay. */
    flip_app_load_preset(0);
    flip_fx_reset_tails(&flip_fx);
    {
        int16_t silence[FLIP_BLOCK_SIZE] = {0};
        int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
        int peak = 0;
        /* 3 s of silence; measure only the last second (tails decayed). */
        for (int b = 0; b < 4200; b++) {
            flip_app_process_block(silence, silence, out_l, out_r,
                                   FLIP_BLOCK_SIZE);
            if (b >= 2800)
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                    if (abs(out_l[i]) > peak) peak = abs(out_l[i]);
        }
        printf("silence tail peak=%d\n", peak);
        CHECK(peak < 64, "silence in stays near-silent out");
    }

    /* Delay tail: impulse, then measure energy around the delay time. */
    flip_app_load_preset(3);   /* LEAD: 460 ms delay, mix 32 */
    flip_fx_reset_tails(&flip_fx);
    {
        double tail_energy = 0.0;
        for (uint32_t base = 0; base < FLIP_SAMPLE_RATE; base += FLIP_BLOCK_SIZE) {
            int16_t in_l[FLIP_BLOCK_SIZE] = {0}, in_r[FLIP_BLOCK_SIZE] = {0};
            int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
            if (base == 0) in_l[0] = in_r[0] = 24000;
            flip_app_process_block(in_l, in_r, out_l, out_r, FLIP_BLOCK_SIZE);
            if (base > FLIP_SAMPLE_RATE * 35 / 100 &&
                base < FLIP_SAMPLE_RATE * 60 / 100)
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                    tail_energy += (double)out_l[i] * out_l[i];
        }
        printf("delay tail energy=%.0f\n", tail_energy);
        CHECK(tail_energy > 1000.0, "delay produces an audible tail");
    }

    /* Input navigation: PLAY LEFT/RIGHT/PARA presets, HOME chain,
     * encoder selection in SELECT, edit in EDIT / PLAY quick-edit. */
    flip_app_init();
    flip_app_load_preset(0);
    CHECK(flip_app_screen() == FLIP_SCREEN_PLAY &&
          flip_app_edit_mode() == FLIP_MODE_SELECT,
          "boot screen is PLAY/SELECT");
    flip_app_handle_input(FLIP_BTN_PARA, 0);
    CHECK(flip_preset_slot == 1, "PARA advances to next preset");
    flip_app_handle_input(FLIP_BTN_PARA, 0);   /* held: no retrigger */
    CHECK(flip_preset_slot == 1, "held PARA does not retrigger");
    flip_app_handle_input(0, 0);
    tap_btn(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == 0, "LEFT goes to previous preset");
    tap_btn(FLIP_BTN_HOME);
    CHECK(flip_app_screen() == FLIP_SCREEN_CHAIN &&
          flip_app_edit_mode() == FLIP_MODE_SELECT &&
          flip_preset_slot == 0,
          "HOME opens CHAIN SELECT, no navigation");
    tap_btn(FLIP_BTN_RIGHT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_BASS &&
          flip_preset_slot == 0,
          "RIGHT in CHAIN selects next parameter");
    /* Stage A (mockup semantics): CHAIN encoder moves the
     * BLOCK row; L/R moves the parameter. BASS lives in AMP,
     * +1 block is MOD (primary = MOD MIX). */
    flip_app_handle_input(0, +1);
    CHECK(flip_app_selected_param() == FLIP_PARAM_MOD_MIX &&
          flip_app_ui_stub()->chain_sel == 4,
          "encoder in CHAIN moves block row (AMP -> MOD)");
    flip_app_handle_input(0, -1);
    CHECK(flip_app_ui_stub()->chain_sel == 3,
          "encoder back to AMP block");
    tap_btn(FLIP_BTN_RIGHT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_MID,
          "RIGHT in CHAIN selects next parameter");
    tap_btn(FLIP_BTN_LEFT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_BASS,
          "LEFT in CHAIN selects previous parameter");
    tap_btn(FLIP_BTN_PUSH);
    CHECK(flip_app_edit_mode() == FLIP_MODE_EDIT,
          "PUSH toggles SELECT to EDIT");
    int before = flip_app_param_value(FLIP_PARAM_BASS);
    flip_app_handle_input(0, +7);
    CHECK(flip_app_param_value(FLIP_PARAM_BASS) == before + 7,
          "encoder in EDIT edits selected parameter");
    flip_app_handle_input(0, -1000);
    CHECK(flip_app_param_value(FLIP_PARAM_BASS) == 0,
          "parameter clamps at minimum");
    tap_btn(FLIP_BTN_HOME); /* PARAM -> CHAIN */
    CHECK(flip_app_ui_mode() == UI_CHAIN,
          "HOME in PARAM returns to CHAIN");
    go_home();
    CHECK(flip_app_screen() == FLIP_SCREEN_PLAY &&
          flip_app_edit_mode() == FLIP_MODE_SELECT,
          "HOME cycle returns to HOME screen");
    tap_btn(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_mode() == UI_MODEL &&
          flip_app_selected_param() == FLIP_PARAM_BASS,
          "PUSH in HOME opens MODEL of selected block");
    tap_btn(FLIP_BTN_HOME); /* MODEL -> CHAIN */

    /* Tap tempo: two taps 500 ms apart -> 500 ms delay. */
    flip_app_tap_tempo(10000);
    flip_app_tap_tempo(10500);
    CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == 500,
          "tap tempo sets delay time");

    /* Every parameter is named and readable; invalid ids are safe. */
    {
        bool params_ok = true;
        for (uint8_t p = 0; p < FLIP_PARAM_COUNT; p++) {
            const char *name = flip_app_param_name(p);
            int v = flip_app_param_value(p);
            if (!name || name[0] == '\0' || v < 0 ||
                v > (p == FLIP_PARAM_DELAY_MS ? 900 : 100))
                params_ok = false;
        }
        CHECK(params_ok, "all params named, values in range");
        CHECK(strcmp(flip_app_param_name(FLIP_PARAM_COUNT), "?") == 0 &&
              flip_app_param_value(FLIP_PARAM_COUNT) == 0,
              "invalid param id is safe");
    }

    /* DELAY_MS editing: 10 ms per detent, clamped 30..900. */
    flip_app_load_preset(0);
    go_home();
    tap_btn(FLIP_BTN_HOME); /* HOME -> CHAIN SELECT */
    while (flip_app_selected_param() != FLIP_PARAM_DELAY_MS)
        flip_app_handle_input(0, 1);
    tap_btn(FLIP_BTN_PUSH); /* EDIT */
    {
        int ms0 = flip_app_param_value(FLIP_PARAM_DELAY_MS);
        flip_app_handle_input(0, 2);
        CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == ms0 + 20,
              "delay ms edits 10 ms per detent");
        flip_app_handle_input(0, -1000);
        CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == 30,
              "delay ms clamps at 30");
        flip_app_handle_input(0, 1000);
        CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == 900,
              "delay ms clamps at 900");
        flip_app_render_ui(); /* chain EDIT render, dirty header */
    }

    /* PLUS/MINUS edit master without moving the selection
     * (still in CHAIN EDIT from the delay section). */
    {
        uint8_t sel = flip_app_selected_param();
        uint32_t vol0 = flip_master_volume;
        flip_app_handle_input(FLIP_BTN_PLUS, 0);
        flip_app_handle_input(0, 0);
        CHECK(flip_master_volume == vol0 + 50 &&
              flip_app_selected_param() == sel,
              "PLUS raises master, selection kept");
        flip_app_handle_input(FLIP_BTN_MINUS, 0);
        flip_app_handle_input(0, 0);
        CHECK(flip_master_volume == vol0, "MINUS lowers master back");
        flip_app_handle_input(FLIP_BTN_LEFT, 0);
        flip_app_handle_input(0, 0);
        CHECK(flip_app_selected_param() ==
                  (uint8_t)((sel + FLIP_PARAM_COUNT - 1) %
                            FLIP_PARAM_COUNT),
              "LEFT in EDIT selects previous, mode kept");
    }

    /* Save chord + bank load: edit, chord-save, navigate away and
     * back, reboot; the stored value must survive all three. */
    stub_flash_reset();
    flip_app_init(); /* PLAY, DRIVE selected */
    flip_app_load_preset(0);
    flip_app_edit_param(11); /* drive 25 -> 36 */
    CHECK(flip_app_preset_dirty() &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == 36,
          "edit before chord save");
    tap_btn(FLIP_BTN_HOME); /* CHAIN: chord saves only here */
    flip_app_handle_input(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    flip_app_handle_input(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    flip_app_handle_input(0, 0);
    CHECK(!flip_app_preset_dirty(), "LEFT+RIGHT chord saves once");
    go_home(); /* CHAIN -> ... -> HOME */
    tap_btn(FLIP_BTN_PARA);
    tap_btn(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == 0 &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == 36,
          "navigation reloads stored preset from bank");
    flip_app_edit_param(4); /* drive 40 */
    stub_flash_fail_writes = true;
    CHECK(flip_app_save_preset() < 0 && flip_app_preset_dirty(),
          "flash write failure: save fails, edit kept dirty");
    stub_flash_fail_writes = false;
    CHECK(flip_app_save_preset() == 0, "direct save succeeds");
    flip_app_init(); /* simulated reboot, flash persists */
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == 40,
          "stored preset survives reboot");

    /* Corrupt bank region: closed, factory only, saves fail and
     * nothing is erased. */
    memset(stub_flash + FLIP_BANK_REGION_BASE, 0x00,
           2u * FLIP_BANK_HALF_SECTORS * FLIP_FLASH_SECTOR);
    flip_app_init();
    CHECK(flip_app_bank() == NULL, "corrupt bank stays closed");
    flip_app_edit_param(3);
    CHECK(flip_app_save_preset() < 0 && flip_app_preset_dirty(),
          "save with closed bank fails, edit kept dirty");
    tap_btn(FLIP_BTN_HOME); /* CHAIN */
    flip_app_handle_input(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    flip_app_handle_input(0, 0);
    CHECK(flip_preset_slot == 0, "chord with closed bank is safe");
    stub_flash_reset();
    flip_app_init();
    CHECK(flip_app_bank() != NULL &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == 25,
          "blank flash formats bank, factory preset back");

    /* Main iteration through the HAL stubs: buttons + encoder. */
    stub_buttons = FLIP_BTN_PARA;
    stub_encoder = 0;
    CHECK(flip_app_main_iter() == 0 && flip_preset_slot == 1,
          "main_iter navigates from HAL buttons");
    stub_buttons = 0;
    (void)flip_app_main_iter();
    stub_encoder = 1;
    (void)flip_app_main_iter();
    CHECK(flip_app_ui_stub()->chain_sel == 3,
          "main_iter encoder selects block on HOME");
    flip_app_load_preset(0);

    /* Volume pot runtime trim + overlay: baseline adoption,
     * deadband, expiry, exact integer trim, preset untouched. */
    {
        int16_t in[FLIP_BLOCK_SIZE], out_full[FLIP_BLOCK_SIZE];
        int16_t out_half[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) in[i] = 10000;
        stub_buttons = 0;
        stub_encoder = 0;
        stub_ms = 0;
        stub_volume = 1000;
        flip_app_init();
        CHECK(flip_app_pot_permille() == 1000 &&
              !flip_app_overlay_visible(),
              "pot trim unity before first sample");
        (void)flip_app_main_iter(); /* baseline 1000 */
        CHECK(flip_app_pot_permille() == 1000 &&
              !flip_app_overlay_visible(),
              "baseline sample adopted, no overlay");
        flip_app_load_preset(0);
        flip_fx_reset_tails(&flip_fx);
        flip_app_process_block(in, in, out_full, out_r, FLIP_BLOCK_SIZE);
        stub_volume = 500;
        flip_app_init();
        (void)flip_app_main_iter(); /* baseline 500, no overlay */
        CHECK(flip_app_pot_permille() == 500 &&
              !flip_app_overlay_visible(),
              "chip-style baseline adopts real pot position");
        flip_app_load_preset(0);
        flip_fx_reset_tails(&flip_fx);
        flip_app_process_block(in, in, out_half, out_r, FLIP_BLOCK_SIZE);
        bool half_ok = true, nonzero = false;
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
            if (out_half[i] != out_full[i] / 2) half_ok = false;
            if (out_full[i] != 0) nonzero = true;
        }
        CHECK(nonzero && half_ok,
              "pot trim scales output by exactly pot/1000");
        CHECK(!flip_app_preset_dirty() &&
              flip_master_volume ==
                  (uint32_t)flip_app_current_preset()->fx.master * 10u,
              "pot trim leaves preset MASTER untouched");
        /* Deadband + expiry on the stub clock. */
        stub_volume = 512; /* +12 from accepted 500 */
        (void)flip_app_main_iter();
        CHECK(flip_app_pot_permille() == 500 &&
              !flip_app_overlay_visible(),
              "deadband: +12 permille silent");
        stub_volume = 513; /* +13 */
        (void)flip_app_main_iter();
        CHECK(flip_app_pot_permille() == 513 &&
              flip_app_overlay_visible(),
              "deadband: +13 permille updates gain + overlay");
        stub_ms += 1199;
        (void)flip_app_main_iter();
        CHECK(flip_app_overlay_visible(), "overlay visible at +1199 ms");
        stub_ms += 1;
        (void)flip_app_main_iter();
        CHECK(!flip_app_overlay_visible(), "overlay hidden at +1200 ms");
        /* VOL+/- overlay shows preset master percent. */
        uint32_t master_before = flip_master_volume;
        tap_btn(FLIP_BTN_PLUS);
        CHECK(flip_app_overlay_visible() &&
              flip_master_volume == master_before + 50,
              "VOL+ shows overlay, master +5");
        stub_ms += 1200;
        (void)flip_app_main_iter();
        CHECK(!flip_app_overlay_visible(), "VOL overlay expires");
        /* Restore stub defaults + clean app state. */
        stub_volume = 800;
        stub_ms = 0;
        flip_app_init();
        flip_app_load_preset(0);
    }

    /* ---- Base hardening: extremes must saturate, never UB ---- */
    {
        CHECK(flip_q21_to_q15(INT32_MAX) == 32767, "q21->q15 saturates high");
        CHECK(flip_q21_to_q15(INT32_MIN) == -32768, "q21->q15 saturates low");
        CHECK(flip_q21_neg_sat(INT32_MIN) == INT32_MAX, "neg_sat(INT32_MIN)");
        CHECK(flip_q21_mul(INT32_MAX, INT32_MAX) == FLIP_Q21_ONE,
              "q21_mul saturates");
        CHECK(flip_soft_ceiling(INT32_MIN, 1000, FLIP_Q21_ONE - 1) < 0,
              "soft_ceiling(INT32_MIN) bounded negative");
        /* q21_sub saturates both rails, exact inside range. */
        CHECK(flip_q21_sub(FLIP_Q21_ONE, -FLIP_Q21_ONE) == FLIP_Q21_ONE,
              "q21_sub saturates high");
        CHECK(flip_q21_sub(-FLIP_Q21_ONE, FLIP_Q21_ONE) == -FLIP_Q21_ONE,
              "q21_sub saturates low");
        CHECK(flip_q21_sub(INT32_MAX, INT32_MIN) == FLIP_Q21_ONE,
              "q21_sub extreme inputs saturate, no overflow");
        CHECK(flip_q21_sub(1000, 250) == 750, "q21_sub exact in range");
        /* soft_ceiling: linear below knee, bounded/monotonic above,
         * degenerate knee>=ceil clamps to ceil. */
        {
            int32_t knee = FLIP_Q21_ONE * 85 / 100;
            int32_t ceil = FLIP_Q21_ONE - 1;
            CHECK(flip_soft_ceiling(knee, knee, ceil) == knee,
                  "soft_ceiling linear at knee");
            CHECK(flip_soft_ceiling(-knee / 2, knee, ceil) == -knee / 2,
                  "soft_ceiling linear below knee");
            int32_t prev = knee;
            bool mono = true, bounded = true;
            for (int32_t x = knee; x < FLIP_Q21_ONE * 2; x += 65536) {
                int32_t y = flip_soft_ceiling(x, knee, ceil);
                if (y < prev) mono = false;
                if (y > ceil) bounded = false;
                prev = y;
            }
            CHECK(mono, "soft_ceiling monotonic above knee");
            CHECK(bounded, "soft_ceiling never exceeds ceil");
            CHECK(flip_soft_ceiling(FLIP_Q21_ONE, ceil, ceil) == ceil,
                  "soft_ceiling degenerate range clamps to ceil");
            CHECK(flip_soft_ceiling(-FLIP_Q21_ONE, ceil, ceil) == -ceil,
                  "soft_ceiling degenerate range clamps negative");
        }
        flip_dc_blocker_t dc;
        flip_dc_blocker_init(NULL, 0);                 /* must not crash */
        flip_dc_blocker_init(&dc, FLIP_Q21_ONE - 1000);
        CHECK(dc.x_prev == 0 && dc.y_prev == 0 &&
              dc.r == FLIP_Q21_ONE - 1000,
              "dc_blocker_init resets state, keeps r");
        flip_biquad_t bq;
        flip_biquad_init(NULL, 0, 0, 0, 0, 0);          /* must not crash */
        CHECK(flip_biquad_process(NULL, 12345) == 0, "biquad NULL guard");
        flip_biquad_init(&bq, INT32_MAX, INT32_MIN, INT32_MAX,
                         INT32_MIN, INT32_MIN);
        int32_t y = flip_biquad_process(&bq, INT32_MAX);
        CHECK(y >= -FLIP_Q21_ONE && y <= FLIP_Q21_ONE,
              "biquad extreme coefficients stay saturated");
        /* Corrupt/out-of-range params are clamped by set_params. */
        flip_fx_params_t wild;
        memset(&wild, 0xFF, sizeof(wild));
        wild.delay_ms = 0xFFFF;
        flip_fx_set_params(&flip_fx, &wild);
        CHECK(flip_fx.params.drive <= 100 && flip_fx.params.master <= 100 &&
              flip_fx.params.delay_ms <= 900 &&
              flip_fx.params.drive_model < FLIP_DRIVE_MODEL_COUNT,
              "set_params clamps corrupt parameter struct");
        int16_t in[FLIP_BLOCK_SIZE], out_l[FLIP_BLOCK_SIZE],
                out_r[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
            in[i] = (i & 1) ? 32767 : -32768;
        int peak = 0;
        for (int blk = 0; blk < 200; blk++) {
            flip_fx_process(&flip_fx, in, in, out_l, out_r, FLIP_BLOCK_SIZE);
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                if (abs(out_l[i]) > peak) peak = abs(out_l[i]);
        }
        CHECK(peak <= 32767, "full-scale square wave stays bounded");
        flip_fx_process(NULL, in, in, out_l, out_r, FLIP_BLOCK_SIZE);
        flip_fx_process(&flip_fx, NULL, NULL, out_l, out_r, FLIP_BLOCK_SIZE);
        flip_fx_set_params(NULL, &wild);
        flip_fx_set_params(&flip_fx, NULL);
        flip_fx_init(NULL, NULL);
        CHECK(1, "NULL guards in fx entry points do not crash");
        flip_app_load_preset(0);
        flip_app_handle_input(0, INT32_MAX);
        CHECK(flip_app_param_value(flip_app_selected_param()) <= 100,
              "extreme encoder delta clamps, no overflow");
        flip_app_handle_input(0, INT32_MIN);
        CHECK(flip_app_param_value(flip_app_selected_param()) >= 0,
              "extreme negative encoder delta clamps");
    }

    /* ---- Fuzz: random params + random input, deterministic seed ---- */
    {
        uint32_t rng = 0xC0FFEE11u;
        int peak = 0;
        for (int iter = 0; iter < 3000; iter++) {
            flip_fx_params_t rp;
            uint8_t *bytes = (uint8_t *)&rp;
            for (size_t i = 0; i < sizeof(rp); i++) {
                rng = rng * 1664525u + 1013904223u;
                bytes[i] = (uint8_t)(rng >> 24);
            }
            flip_fx_set_params(&flip_fx, &rp);   /* clamped internally */
            for (int blk = 0; blk < 8; blk++) {
                int16_t in_l[FLIP_BLOCK_SIZE], in_r[FLIP_BLOCK_SIZE];
                int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                    rng = rng * 1664525u + 1013904223u;
                    in_l[i] = (int16_t)(rng >> 16);
                    rng = rng * 1664525u + 1013904223u;
                    in_r[i] = (int16_t)(rng >> 16);
                }
                flip_fx_process(&flip_fx, in_l, in_r, out_l, out_r,
                                FLIP_BLOCK_SIZE);
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                    if (abs(out_l[i]) > peak) peak = abs(out_l[i]);
                    if (abs(out_r[i]) > peak) peak = abs(out_r[i]);
                }
            }
        }
        printf("fuzz peak=%d (3000 random param sets x 8 blocks)\n", peak);
        CHECK(peak <= 32768, "fuzz: output always bounded (int16 range)");
        CHECK(flip_fx.peak_out <= (32 << 21), "fuzz: internal state bounded");
        /* After fuzz abuse, silence must still decay (no stuck state). */
        flip_app_load_preset(0);
        int16_t silence[FLIP_BLOCK_SIZE] = {0};
        int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
        int tail = 0;
        for (int blk = 0; blk < 11000; blk++) {
            flip_app_process_block(silence, silence, out_l, out_r,
                                   FLIP_BLOCK_SIZE);
            if (blk >= 9600)
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                    if (abs(out_l[i]) > tail) tail = abs(out_l[i]);
        }
        printf("post-fuzz silence tail peak=%d\n", tail);
        CHECK(tail < 64, "fuzz: state recovers, silence decays after abuse");
    }

    /* ---- Determinism: same seed + same input -> identical output ---- */
    {
        uint32_t sums[2];
        for (int run = 0; run < 2; run++) {
            flip_app_init();
            flip_app_load_preset(2);
            flip_fx_reset_tails(&flip_fx);
            double rms, dc; int peak;
            render_di(1.0, &rms, &peak, &dc);
            sums[run] = (uint32_t)(rms * 1000.0) ^ ((uint32_t)peak << 8);
        }
        CHECK(sums[0] == sums[1], "deterministic: identical render twice");
    }

    /* ---- Long-run stability: 60 s of audio, no drift/blowup ---- */
    {
        flip_app_load_preset(3);
        flip_fx_reset_tails(&flip_fx);
        double rms, dc; int peak;
        render_di(60.0, &rms, &peak, &dc);
        printf("long-run 60s rms=%.0f peak=%d dc=%.1f\n", rms, peak, dc);
        CHECK(rms > 200.0 && peak <= 32767 && fabs(dc) < 300.0,
              "long-run 60s stable");
    }

    /* ---- Parameter system + preset schema (base) ---- */
    {
        CHECK(flip_param_meta(0) != NULL &&
              flip_param_meta(FLIP_PID_COUNT) == NULL,
              "param metadata bounds");
        bool ids_stable = true;
        for (uint16_t id = 0; id < flip_param_count(); id++)
            if (!flip_param_meta(id) || flip_param_meta(id)->id != id ||
                !flip_param_meta(id)->name)
                ids_stable = false;
        CHECK(ids_stable, "param IDs stable and named");
        flip_fx_params_t pp;
        memset(&pp, 0, sizeof(pp));
        CHECK(flip_param_set(&pp, FLIP_PID_DRIVE, 9999) == 0 && pp.drive == 100,
              "param set clamps to metadata max");
        CHECK(flip_param_set(&pp, FLIP_PID_DELAY_MS, 1) == 0 && pp.delay_ms == 30,
              "param set clamps delay_ms min");
        CHECK(flip_param_set(&pp, 9999, 1) == -1, "unknown param ID rejected");
        const flip_param_meta_t *master = flip_param_meta(FLIP_PID_MASTER);
        CHECK(flip_param_from_cc(master, 0) == 0 &&
              flip_param_from_cc(master, 127) == 100 &&
              flip_param_from_cc(master, 64) < 50,
              "CC exp curve endpoints + shape");
        /* Remaining CC curves, with exact values from the integer
         * formulas: LOG (delay_ms 30..900) rises fast early, STEP
         * (drive_model 0..3) rounds to the nearest step, LINEAR
         * (gate 0..100) is proportional. CC above 127 clamps. */
        const flip_param_meta_t *delay = flip_param_meta(FLIP_PID_DELAY_MS);
        CHECK(flip_param_from_cc(delay, 0) == 30 &&
              flip_param_from_cc(delay, 64) == 686 &&
              flip_param_from_cc(delay, 127) == 900 &&
              flip_param_from_cc(delay, 255) == 900,
              "CC log curve endpoints, midpoint, clamp");
        const flip_param_meta_t *model = flip_param_meta(FLIP_PID_DRIVE_MODEL);
        CHECK(flip_param_from_cc(model, 0) == 0 &&
              flip_param_from_cc(model, 10) == 0 &&
              flip_param_from_cc(model, 11) == 1 &&
              flip_param_from_cc(model, 63) == 3 &&
              flip_param_from_cc(model, 64) == 3 &&
              flip_param_from_cc(model, 106) == 5 &&
              flip_param_from_cc(model, 127) == 6,
              "CC step curve rounds at step boundaries");
        const flip_param_meta_t *gate = flip_param_meta(FLIP_PID_GATE);
        CHECK(flip_param_from_cc(gate, 0) == 0 &&
              flip_param_from_cc(gate, 1) == 0 &&
              flip_param_from_cc(gate, 64) == 50 &&
              flip_param_from_cc(gate, 127) == 100,
              "CC linear curve proportional");
        CHECK(flip_param_from_cc(NULL, 64) == 0, "CC NULL meta rejected");
        /* NULL / invalid-ID guards on get/set. */
        int32_t got = -7;
        CHECK(flip_param_get(NULL, FLIP_PID_GATE, &got) == -1 && got == -7 &&
              flip_param_get(&pp, FLIP_PID_GATE, NULL) == -1 &&
              flip_param_get(&pp, FLIP_PID_COUNT, &got) == -1 && got == -7,
              "param get NULL/invalid rejected, out untouched");
        CHECK(flip_param_set(NULL, FLIP_PID_GATE, 10) == -1,
              "param set NULL rejected");
        CHECK(flip_param_set(&pp, FLIP_PID_GATE, -50) == 0 && pp.gate == 0 &&
              flip_param_get(&pp, FLIP_PID_GATE, &got) == 0 && got == 0 &&
              flip_param_get(&pp, FLIP_PID_DELAY_MS, &got) == 0 && got == 30,
              "param set clamps below min, get reads back");
        /* Preset schema round-trip incl scenes. */
        flip_preset_data_t preset, back;
        memset(&preset, 0, sizeof(preset));
        memcpy(preset.name, "TEST", sizeof("TEST"));
        preset.fx = flip_app_current_preset()->fx;
        preset.fx.cab_model = FLIP_CAB_4X12;
        preset.fx_b = preset.fx; preset.fx_b.drive = 77;
        preset.scene_enabled[1] = 1;
        preset.scenes[1] = preset.fx; preset.scenes[1].master = 33;
        uint8_t buf[FLIP_PRESET_SERIAL_SIZE];
        CHECK(flip_preset_serialize(&preset, buf, sizeof(buf)) ==
              FLIP_PRESET_SERIAL_SIZE, "preset serialize size");
        CHECK(flip_preset_deserialize(&back, buf, sizeof(buf)) == 0 &&
              back.fx.drive == preset.fx.drive && back.fx_b.drive == 77 &&
              back.scene_enabled[1] == 1 && back.scenes[1].master == 33 &&
              back.fx.cab_model == FLIP_CAB_4X12 &&
              strcmp(back.name, "TEST") == 0,
              "preset schema round-trip with scenes");
        buf[100] ^= 0xFF;
        CHECK(flip_preset_deserialize(&back, buf, sizeof(buf)) == -1,
              "corrupt preset rejected by CRC");
        CHECK(flip_preset_serialize(&preset, buf, sizeof(buf)) > 0, "re-serialize");
        buf[4] = 99; buf[5] = 0; /* future version */
        uint32_t crc = flip_crc32(buf, FLIP_PRESET_SERIAL_SIZE - 4);
        memcpy(buf + FLIP_PRESET_SERIAL_SIZE - 4, &crc, 4);
        CHECK(flip_preset_deserialize(&back, buf, sizeof(buf)) == -2,
              "future schema version rejected, not guessed");
        CHECK(flip_preset_deserialize(&back, buf, 10) == -1,
              "truncated preset rejected");
        /* NULL / undersized serialize + deserialize guards. */
        CHECK(flip_preset_serialize(NULL, buf, sizeof(buf)) == -1 &&
              flip_preset_serialize(&preset, NULL, sizeof(buf)) == -1 &&
              flip_preset_serialize(&preset, buf,
                                    FLIP_PRESET_SERIAL_SIZE - 1) == -1 &&
              flip_preset_deserialize(NULL, buf, sizeof(buf)) == -1 &&
              flip_preset_deserialize(&back, NULL, sizeof(buf)) == -1,
              "preset NULL/undersized rejected");
        CHECK(flip_preset_serialize(&preset, buf, sizeof(buf)) > 0,
              "re-serialize for magic/version checks");
        buf[0] = 'X'; /* bad magic, CRC now stale too: magic wins */
        CHECK(flip_preset_deserialize(&back, buf, sizeof(buf)) == -1,
              "bad preset magic rejected");
        CHECK(flip_preset_serialize(&preset, buf, sizeof(buf)) > 0,
              "re-serialize for version-zero check");
        buf[4] = 0; buf[5] = 0; /* version zero, with a valid CRC */
        crc = flip_crc32(buf, FLIP_PRESET_SERIAL_SIZE - 4);
        memcpy(buf + FLIP_PRESET_SERIAL_SIZE - 4, &crc, 4);
        CHECK(flip_preset_deserialize(&back, buf, sizeof(buf)) == -1,
              "schema version zero rejected");
        CHECK(flip_crc32(NULL, 9) == 0 && flip_crc32(buf, 0) == 0,
              "CRC32 NULL/empty is zero");
        CHECK(flip_crc32((const uint8_t *)"123456789", 9) == 0xCBF43926u,
              "CRC32 known vector");
    }

    /* ---- CAB models + user IR + schema v2 migration ---- */
    {
        /* Hand-built v2 record (25 PIDs, 36 B/set) migrates:
         * cab_model defaults to 2X12, other fields survive. */
        uint8_t v2[FLIP_PRESET_SERIAL_SIZE];
        memset(v2, 0, sizeof(v2));
        memcpy(v2, "FLPR", 4); v2[4] = 2; v2[6] = 8;
        memcpy(v2 + 8, "V2OLD", 6);
        static const uint8_t pidv[26] = {
            50,20,20,40,0,50,50,50,50,50,50, 0x7C,0x01,
            35,15,25,50,80,0,0,0,0,0,35,50,40
        };
        uint32_t pos = 24;
        for (int set = 0; set < 6; set++) {
            if (set >= 2) v2[pos++] = 0; /* scene_enabled */
            v2[pos++] = 0xFF; v2[pos++] = 1;
            for (int i = 0; i < 8; i++) v2[pos++] = (uint8_t)i;
            memcpy(v2 + pos, pidv, 26); pos += 26;
        }
        uint32_t crc2 = flip_crc32(v2, FLIP_PRESET_SERIAL_SIZE - 4);
        memcpy(v2 + FLIP_PRESET_SERIAL_SIZE - 4, &crc2, 4);
        flip_preset_data_t mig;
        CHECK(flip_preset_deserialize(&mig, v2, sizeof(v2)) == 0 &&
              mig.fx.cab_model == FLIP_CAB_2X12 && mig.fx.drive == 40 &&
              mig.fx.delay_ms == 380 && mig.fx.master == 80,
              "schema v2 record migrates to v3 (cab default)");
        /* CAB voicings differ at HF; IR load/validate/fallback. */
        static flip_fx_chain_t cabfx;
        flip_fx_params_t cp;
        memset(&cp, 0, sizeof(cp));
        cp.enabled = FLIP_FX_CAB; cp.input_gain = 50; cp.master = 100;
        cp.bass = cp.mid = cp.treble = 50;
        cp.eq_low = cp.eq_mid = cp.eq_high = 50; cp.delay_ms = 380;
        for (int i = 0; i < 8; i++) cp.order[i] = (uint8_t)i;
        int16_t in[512], ol[512], orr[512];
        for (int i = 0; i < 512; i++)
            in[i] = (int16_t)(12000.0 * sin(2.0 * 3.14159265 *
                                             8000.0 * i / 44118.0));
        int peaks[FLIP_CAB_MODEL_COUNT];
        for (int m = 0; m < FLIP_CAB_MODEL_COUNT; m++) {
            cp.cab_model = (uint8_t)m;
            flip_fx_init(&cabfx, &cp);
            if (m == FLIP_CAB_IR) {
                static const int16_t ir[4] = {16384, 8192, 4096, 2048};
                CHECK(flip_fx_load_ir(&cabfx, ir, 4) == 0 &&
                      flip_fx_ir_len(&cabfx) == 4, "user IR loads");
                static const int16_t silent[2] = {0, 0};
                CHECK(flip_fx_load_ir(&cabfx, silent, 2) == -1 &&
                      flip_fx_ir_len(&cabfx) == 4,
                      "silent IR rejected, old IR kept");
                CHECK(flip_fx_load_ir(&cabfx, ir, FLIP_IR_MAX_TAPS + 1) == -1 &&
                      flip_fx_load_ir(NULL, ir, 4) == -1 &&
                      flip_fx_load_ir(&cabfx, NULL, 4) == -1,
                      "IR oversize/NULL rejected");
            }
            flip_fx_process(&cabfx, in, in, ol, orr, 512);
            peaks[m] = 0;
            for (int i = 256; i < 512; i++)
                if (abs(ol[i]) > peaks[m]) peaks[m] = abs(ol[i]);
        }
        CHECK(peaks[FLIP_CAB_1X12] > 0 &&
              peaks[FLIP_CAB_1X12] < peaks[FLIP_CAB_4X12],
              "cab 1X12 darker than 4X12 at 8 kHz");
        CHECK(peaks[FLIP_CAB_IR] > 100, "user IR is audible");
        cp.cab_model = FLIP_CAB_IR;
        flip_fx_init(&cabfx, &cp); /* no IR loaded */
        flip_fx_process(&cabfx, in, in, ol, orr, 512);
        int fb_peak = 0;
        for (int i = 256; i < 512; i++)
            if (abs(ol[i]) > fb_peak) fb_peak = abs(ol[i]);
        CHECK(fb_peak > 0, "IR model without IR falls back, not silent");
        /* Broadband energy signature per cab model: all 21
         * (20 built-in + user IR) must sound distinct. */
        int16_t mix_in[FLIP_BLOCK_SIZE], mix_l[FLIP_BLOCK_SIZE],
                mix_r[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
            mix_in[i] = (int16_t)(6000.0 * sin(2.0 * 3.14159265 * 110.0 *
                                               (double)i / 44118.0) +
                                  4000.0 * sin(2.0 * 3.14159265 * 880.0 *
                                               (double)i / 44118.0) +
                                  2500.0 * sin(2.0 * 3.14159265 * 3520.0 *
                                               (double)i / 44118.0));
        int64_t cab_sig[FLIP_CAB_MODEL_COUNT];
        for (int m = 0; m < FLIP_CAB_MODEL_COUNT; m++) {
            cp.cab_model = (uint8_t)m;
            flip_fx_init(&cabfx, &cp);
            if (m == FLIP_CAB_IR) {
                static const int16_t ir[4] = {16384, 8192, 4096, 2048};
                (void)flip_fx_load_ir(&cabfx, ir, 4);
            }
            int64_t e = 0;
            for (int blk = 0; blk < 200; blk++) {
                flip_fx_process(&cabfx, mix_in, mix_in, mix_l, mix_r,
                                FLIP_BLOCK_SIZE);
                if (blk >= 50)
                    for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                        e += (int64_t)mix_l[i] * mix_l[i] + mix_l[i];
            }
            cab_sig[m] = e;
            CHECK(e > 1000000, "cab model audible (broadband)");
        }
        bool cab_distinct = true;
        for (int a = 0; a < FLIP_CAB_MODEL_COUNT; a++)
            for (int b = a + 1; b < FLIP_CAB_MODEL_COUNT; b++)
                if (cab_sig[a] == cab_sig[b]) cab_distinct = false;
        CHECK(cab_distinct, "all cab models sound distinct");
        /* Pairwise distinctness, not just unequal energy: render
         * a 1 s multi-sine probe through every amp model
         * (DRIVE+AMP) and every cab model (CAB only, IR with
         * nothing loaded = its neutral guard voicing) and
         * require the gain-normalized difference between any
         * two models to exceed 7% of RMS. Measured minimum at
         * introduction: 8.8% (amp WARM/JAZZ, cab 4X12/MODERN);
         * before the voicing separation pass it was 6.9% amp /
         * 5.2% cab, and IR-without-IR was an exact duplicate
         * of 2X12. Legacy amp IDs 0..5 and cab IDs 0..2 are
         * bit-unchanged; only appended voicings moved. */
        {
            enum { PROBE_N = 44118, PROBE_SKIP = 2048 };
            static int16_t probe_in[PROBE_N];
            static int16_t probe_out[FLIP_CAB_MODEL_COUNT][PROBE_N];
            static int16_t probe_r[PROBE_N];
            for (int i = 0; i < PROBE_N; i++) {
                double t = (double)i / 44118.0;
                double env = exp(-t * 1.5) * 0.7 + 0.3;
                double v = 0.35 * sin(2.0 * 3.14159265 * 82.4 * t) +
                           0.25 * sin(2.0 * 3.14159265 * 164.8 * t) +
                           0.18 * sin(2.0 * 3.14159265 * 440.0 * t) +
                           0.12 * sin(2.0 * 3.14159265 * 1320.0 * t) +
                           0.08 * sin(2.0 * 3.14159265 * 3520.0 * t) +
                           0.05 * sin(2.0 * 3.14159265 * 6600.0 * t);
                if (i % 11029 < 200) v *= 1.5;
                probe_in[i] = (int16_t)(v * env * 14000.0);
            }
            for (int mode = 0; mode < 2; mode++) {
                int count = mode ? FLIP_CAB_MODEL_COUNT
                                 : FLIP_AMP_MODEL_COUNT;
                for (int m = 0; m < count; m++) {
                    flip_fx_params_t pp;
                    memset(&pp, 0, sizeof(pp));
                    pp.input_gain = 50; pp.drive = 50; pp.master = 80;
                    pp.bass = pp.mid = pp.treble = 50;
                    pp.eq_low = pp.eq_mid = pp.eq_high = 50;
                    pp.delay_ms = 380;
                    for (int i = 0; i < 8; i++) pp.order[i] = (uint8_t)i;
                    if (mode == 0) {
                        pp.enabled = FLIP_FX_DRIVE | FLIP_FX_AMP;
                        pp.drive_model = FLIP_DRIVE_OD;
                        pp.amp_model = (uint8_t)m;
                    } else {
                        pp.enabled = FLIP_FX_CAB;
                        pp.cab_model = (uint8_t)m;
                    }
                    flip_fx_init(&cabfx, &pp);
                    for (int off = 0; off < PROBE_N; off += 1024) {
                        int n = PROBE_N - off > 1024
                                    ? 1024 : PROBE_N - off;
                        flip_fx_process(&cabfx, probe_in + off,
                                        probe_in + off,
                                        probe_out[m] + off,
                                        probe_r + off, (uint32_t)n);
                    }
                }
                double min_norm = 1e9;
                for (int a = 0; a < count; a++)
                    for (int b2 = a + 1; b2 < count; b2++) {
                        double sa = 0, sb = 0, sab = 0;
                        for (int i = PROBE_SKIP; i < PROBE_N; i++) {
                            double x = probe_out[a][i];
                            double y = probe_out[b2][i];
                            sa += x * x; sb += y * y; sab += x * y;
                        }
                        double scale = sab / sb;
                        double sd = 0;
                        for (int i = PROBE_SKIP; i < PROBE_N; i++) {
                            double e = probe_out[a][i] -
                                       scale * probe_out[b2][i];
                            sd += e * e;
                        }
                        double norm = sqrt(sd / sa);
                        if (norm < min_norm) min_norm = norm;
                    }
                printf("distinctness %s: min pairwise gain-normalized "
                       "diff %.3f\n", mode ? "cab" : "amp", min_norm);
                CHECK(min_norm > 0.07,
                      mode ? "cab models pairwise distinct >7%"
                           : "amp models pairwise distinct >7%");
            }
        }
    }

    /* ---- Storage base: atomic NOR records + fault injection ---- */
    {
        static uint8_t flash[FLIP_FLASH_SIZE];
        memset(flash, 0xFF, sizeof(flash));
        flip_store_t store;
        CHECK(flip_store_init(&store, flash, sizeof(flash), 0x80000) == 0,
              "store init in user region");
        CHECK(flip_store_init(&store, flash, sizeof(flash), 0xFFFF0) != 0,
              "store init rejects out-of-range region");
        uint8_t out[128];
        CHECK(flip_store_read(&store, 3, out, sizeof(out)) == -1,
              "empty record reads as none (factory fallback)");
        CHECK(flip_store_write(&store, 3, (const uint8_t *)"hello", 5) == 0,
              "store write v1");
        CHECK(flip_store_read(&store, 3, out, sizeof(out)) == 5 &&
              memcmp(out, "hello", 5) == 0, "store read v1");
        CHECK(flip_store_write(&store, 3, (const uint8_t *)"world!", 6) == 0,
              "store write v2 (other slot)");
        CHECK(flip_store_read(&store, 3, out, sizeof(out)) == 6 &&
              memcmp(out, "world!", 6) == 0, "newest record wins");
        /* Power loss at every byte offset of a v3 write: read must give
         * v2 or v3, never torn data. */
        bool atomic = true;
        for (uint32_t cut = 0; cut < 40; cut++) {
            static uint8_t snap[FLIP_FLASH_SIZE];
            memcpy(snap, flash, sizeof(snap));
            flip_store_t s2;
            flip_store_init(&s2, snap, sizeof(snap), 0x80000);
            flip_store_inject_fault(&s2, cut);
            flip_store_write(&s2, 3, (const uint8_t *)"v3-data", 7);
            flip_store_inject_fault(&s2, UINT32_MAX);
            int n = flip_store_read(&s2, 3, out, sizeof(out));
            bool ok = (n == 6 && memcmp(out, "world!", 6) == 0) ||
                      (n == 7 && memcmp(out, "v3-data", 7) == 0);
            if (!ok) atomic = false;
        }
        CHECK(atomic, "power loss at any byte: old or new, never torn");
        /* Corrupt newest slot: fall back to older valid slot. */
        flash[0x80000 + 3 * 8192 + 4096 + 20] ^= 0x01; /* v2 payload area */
        int n = flip_store_read(&store, 3, out, sizeof(out));
        CHECK(n == 5 && memcmp(out, "hello", 5) == 0,
              "corrupt newest falls back to older record");
    }

    /* ---- Control plane: debounce, long-press, queue bounds ---- */
    {
        flip_control_t ctl;
        flip_control_init(&ctl);
        flip_event_t ev;
        /* Bounce: rapid toggles inside debounce window -> no event. */
        for (uint32_t ms = 0; ms < 100; ms += 5)
            flip_control_button(&ctl, 0, (ms / 5) % 2 == 0, ms);
        flip_control_button(&ctl, 0, false, 200);
        CHECK(!flip_control_poll(&ctl, &ev), "debounce swallows bounce");
        /* Clean press + long press + release. */
        flip_control_button(&ctl, 1, true, 1000);
        flip_control_button(&ctl, 1, true, 1030);
        CHECK(flip_control_poll(&ctl, &ev) && ev.type == FLIP_EV_PRESS,
              "debounced press event");
        flip_control_button(&ctl, 1, true, 1600);
        CHECK(flip_control_poll(&ctl, &ev) && ev.type == FLIP_EV_LONG_PRESS,
              "long-press event at 500ms");
        flip_control_button(&ctl, 1, false, 1700);
        flip_control_button(&ctl, 1, false, 1730);
        CHECK(flip_control_poll(&ctl, &ev) && ev.type == FLIP_EV_RELEASE,
              "release event");
        /* Queue overflow drops, never blocks/corrupts. */
        for (int i = 0; i < 100; i++)
            flip_control_encoder(&ctl, 1, 2000 + (uint32_t)i);
        CHECK(ctl.dropped > 0 && ctl.count == FLIP_CONTROL_QUEUE,
              "event queue bounded with drop counter");
        int drained = 0;
        while (flip_control_poll(&ctl, &ev)) drained++;
        CHECK(drained == FLIP_CONTROL_QUEUE, "queue drains exactly");
        /* Expression calibration + MIDI bounds. */
        ctl.expr_min = 500; ctl.expr_max = 3500;
        for (int i = 0; i < 20; i++)
            flip_control_expression(&ctl, 3500, 3000);
        bool got_expr = false;
        while (flip_control_poll(&ctl, &ev))
            if (ev.type == FLIP_EV_EXPRESSION && ev.value > 950) got_expr = true;
        CHECK(got_expr, "expression calibrates to permille");
        flip_control_midi_cc(&ctl, 200, 200, 3100);
        CHECK(!flip_control_poll(&ctl, &ev), "invalid MIDI CC rejected");
    }

    /* ---- Editor protocol: framing, resync, fuzz ---- */
    {
        flip_proto_parser_t parser;
        flip_proto_init(&parser);
        uint8_t frame[300];
        uint8_t payload[4] = { 3, 0, 80, 0 };
        int flen = flip_proto_encode(FLIP_CMD_SET_PARAM, payload, 4,
                                     frame, sizeof(frame));
        CHECK(flen > 0, "proto encode");
        flip_proto_msg_t msg;
        bool got = false;
        /* Garbage prefix must resync. */
        const uint8_t garbage[5] = { 0x00, 0xF0, 'X', 0x12, 0xF7 };
        for (int i = 0; i < 5; i++) flip_proto_feed(&parser, garbage[i], &msg);
        for (int i = 0; i < flen; i++)
            if (flip_proto_feed(&parser, frame[i], &msg)) got = true;
        CHECK(got && msg.cmd == FLIP_CMD_SET_PARAM && msg.len == 4 &&
              memcmp(msg.payload, payload, 4) == 0,
              "proto round-trip after garbage resync");
        frame[8] ^= 0xFF; /* corrupt payload -> CRC fail */
        got = false;
        for (int i = 0; i < flen; i++)
            if (flip_proto_feed(&parser, frame[i], &msg)) got = true;
        CHECK(!got && parser.frames_bad > 0, "proto bad CRC dropped");
        /* Fuzz: random bytes never crash, counters consistent. */
        uint32_t rng = 42;
        for (int i = 0; i < 200000; i++) {
            rng = rng * 1664525u + 1013904223u;
            flip_proto_feed(&parser, (uint8_t)(rng >> 24), &msg);
        }
        CHECK(parser.frames_ok >= 1, "proto fuzz survives 200k random bytes");
        CHECK(flip_proto_encode(1, payload, 300, frame, sizeof(frame)) == -1,
              "proto oversize payload rejected");
    }

    /* ---- Editor handler + MIDI/expression mapping ---- */
    {
        flip_app_load_preset(0);
        flip_proto_msg_t msg; uint8_t rc = 0, out[32];
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_PING;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 6 &&
              rc == FLIP_CMD_RESPONSE && out[0] == FLIP_PROTO_VERSION,
              "editor PING responds");
        msg.cmd = FLIP_CMD_SET_PARAM; msg.len = 6;
        msg.payload[0] = FLIP_PID_CAB_MODEL; msg.payload[1] = 0;
        msg.payload[2] = FLIP_CAB_1X12;
        msg.payload[3] = msg.payload[4] = msg.payload[5] = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 6 &&
              flip_app_current_preset()->fx.cab_model == FLIP_CAB_1X12 &&
              flip_app_preset_dirty(), "editor SET_PARAM cab_model");
        msg.cmd = FLIP_CMD_GET_PARAM; msg.len = 2;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 6 &&
              out[2] == FLIP_CAB_1X12, "editor GET_PARAM reads back");
        msg.cmd = 0x6D; /* unassigned (0x6B/0x6C = pedalboard) */
        msg.len = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR, "editor unknown cmd -> ERROR");
        /* Telemetry (block J) rides the editor dispatch. */
        msg.cmd = FLIP_CMD_TLM_INFO; msg.len = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 21 &&
              rc == FLIP_CMD_RESPONSE && out[0] == 1,
              "editor telemetry INFO responds");
        /* IR upload in two chunks + commit. */
        static const int16_t irt[6] = {12000, 6000, 3000, 1500, 700, 300};
        for (int chunk = 0; chunk < 2; chunk++) {
            msg.cmd = FLIP_CMD_IR_CHUNK; msg.len = 3 + 6;
            msg.payload[0] = (uint8_t)(chunk * 3); msg.payload[1] = 0;
            msg.payload[2] = 3;
            memcpy(msg.payload + 3, irt + chunk * 3, 6);
            CHECK(flip_app_editor_handle(&msg, &rc, out,
                                         sizeof(out)) == 2 &&
                  rc == FLIP_CMD_RESPONSE, "editor IR chunk staged");
        }
        msg.cmd = FLIP_CMD_IR_COMMIT; msg.len = 2;
        msg.payload[0] = 6; msg.payload[1] = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 3 &&
              out[0] == 6 && out[2] == 1 &&
              flip_fx_ir_len(&flip_fx) == 6,
              "editor IR commit loads + persists (slot 123)");
        msg.cmd = FLIP_CMD_IR_COMMIT;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR, "editor IR commit without stage errors");
        /* NAM dedicated mode via editor: synthetic on, audio
         * bypasses the chain, upload persists across reboot. */
        {
            uint8_t nout[64];
            msg.cmd = FLIP_CMD_SET_NAM; msg.len = 3;
            msg.payload[0] = 2; msg.payload[1] = msg.payload[2] = 0;
            CHECK(flip_app_editor_handle(&msg, &rc, nout,
                                         sizeof(nout)) == 44 &&
                  rc == FLIP_CMD_RESPONSE && nout[0] == 1 &&
                  nout[1] == 1 && nout[2] == 1,
                  "editor SET_NAM synthetic+on");
            CHECK(flip_app_nam_status()->dedicated &&
                  flip_looper_arena_claimed(),
                  "NAM dedicated claims looper arena");
            int16_t inb[64], olb[64], orb[64];
            long energy = 0;
            for (int blk = 0; blk < 200; blk++) {
                for (int i = 0; i < 64; i++)
                    inb[i] = (int16_t)(10000 *
                        sin(6.283185307 * 110.0 *
                            (blk * 64 + i) / 44118.0));
                flip_app_process_block(inb, inb, olb, orb, 64);
                for (int i = 0; i < 64; i++)
                    energy += (long)olb[i] * olb[i];
            }
            CHECK(energy > 0, "NAM dedicated audio audible");
            CHECK(flip_app_nam_status()->samples >= 200u * 64u,
                  "NAM sample counter advances");
            /* Upload a minimal valid FNM1 (silent weights,
             * head_scale 1.0) in chunks; commit persists. */
            static uint8_t bin[FLIP_NAM_BINARY_SIZE];
            memset(bin, 0, sizeof(bin));
            memcpy(bin, "FNM1", 4);
            bin[4] = 1;
            bin[6] = 0x80; bin[7] = 0xBB; /* 48000 LE */
            bin[10] = 0x4F; bin[11] = 0x07; /* 1871 LE */
            bin[12] = 100; bin[14] = 100;
            memcpy(bin + 16, "UPLOAD TEST", 12);
            bin[FLIP_NAM_BINARY_HEADER + 2 * (1821 + 49)] = 0x00;
            bin[FLIP_NAM_BINARY_HEADER + 2 * (1821 + 49) + 1] = 0x08;
            static uint8_t joined[132 + 2 * FLIP_NAM_WEIGHTS];
            memcpy(joined, bin, 132);
            memcpy(joined + 132, bin + FLIP_NAM_BINARY_HEADER,
                   2 * FLIP_NAM_WEIGHTS);
            uint32_t crc = flip_nam_crc32(joined, sizeof(joined));
            for (int i = 0; i < 4; i++)
                bin[132 + i] = (uint8_t)(crc >> (8 * i));
            for (uint32_t off = 0; off < sizeof(bin); off += 200) {
                uint32_t n = (uint32_t)sizeof(bin) - off > 200
                                 ? 200 : (uint32_t)sizeof(bin) - off;
                msg.cmd = FLIP_CMD_NAM_CHUNK;
                msg.len = (uint16_t)(3 + n);
                msg.payload[0] = (uint8_t)off;
                msg.payload[1] = (uint8_t)(off >> 8);
                msg.payload[2] = (uint8_t)n;
                memcpy(msg.payload + 3, bin + off, n);
                CHECK(flip_app_editor_handle(&msg, &rc, nout,
                                             sizeof(nout)) == 2 &&
                      rc == FLIP_CMD_RESPONSE,
                      "editor NAM chunk staged");
            }
            uint32_t whole_crc = flip_nam_crc32(bin, sizeof(bin));
            msg.cmd = FLIP_CMD_NAM_COMMIT; msg.len = 6;
            msg.payload[0] = (uint8_t)sizeof(bin);
            msg.payload[1] = (uint8_t)(sizeof(bin) >> 8);
            for (int i = 0; i < 4; i++)
                msg.payload[2 + i] = (uint8_t)(whole_crc >> (8 * i));
            CHECK(flip_app_editor_handle(&msg, &rc, nout,
                                         sizeof(nout)) == 44 &&
                  nout[0] == 0 && nout[1] == 1 && nout[3] == 1,
                  "editor NAM commit loads+persisted, dedicated off");
            flip_app_init(); /* reboot: model reloads, still off */
            CHECK(flip_app_nam_status()->loaded &&
                  !flip_app_nam_status()->dedicated &&
                  strcmp(flip_app_nam_status()->name,
                         "UPLOAD TEST") == 0,
                  "NAM model persists across reboot");
            msg.cmd = FLIP_CMD_SET_NAM; msg.len = 3;
            msg.payload[0] = 3; msg.payload[1] = msg.payload[2] = 0;
            CHECK(flip_app_editor_handle(&msg, &rc, nout,
                                         sizeof(nout)) == 44 &&
                  nout[1] == 0, "editor SET_NAM clear");
            flip_app_init();
            CHECK(!flip_app_nam_status()->loaded,
                  "NAM tombstone persists across reboot");
            /* Capture library: 6 stored, 1 active. Upload to
             * slots 2 and 5, list, switch while in-chain,
             * next, absent-slot error keeps the sounding
             * capture, reboot loads the active one, clear. */
            CHECK(nam_test_upload("CAP TWO", 2, nout,
                                  sizeof(nout)) == 44 &&
                  nout[42] == 2 && nout[43] == 0x04,
                  "NAM upload to library slot 2");
            CHECK(nam_test_upload("CAP FIVE", 5, nout,
                                  sizeof(nout)) == 44 &&
                  nout[41] == FLIP_NAM_LIB_COUNT &&
                  nout[42] == 5 && nout[43] == 0x24 &&
                  strcmp(flip_app_nam_status()->name,
                         "CAP FIVE") == 0,
                  "NAM upload to library slot 5, mask+active");
            msg.cmd = FLIP_CMD_GET_NAM_LIB; msg.len = 1;
            msg.payload[0] = 2;
            CHECK(flip_app_editor_handle(&msg, &rc, nout,
                                         sizeof(nout)) == 36 &&
                  nout[1] == 1 && nout[2] == 0 &&
                  memcmp(nout + 12, "CAP TWO", 7) == 0,
                  "GET_NAM_LIB lists slot 2 name");
            msg.payload[0] = 0;
            CHECK(flip_app_editor_handle(&msg, &rc, nout,
                                         sizeof(nout)) == 36 &&
                  nout[1] == 0,
                  "GET_NAM_LIB slot 0 absent after clear");
            msg.payload[0] = FLIP_NAM_LIB_COUNT;
            CHECK(flip_app_editor_handle(&msg, &rc, nout,
                                         sizeof(nout)) == 1 &&
                  rc == FLIP_CMD_ERROR,
                  "GET_NAM_LIB out-of-range errors");
            CHECK(nam_test_set(6, 0, nout, sizeof(nout)) == 44 &&
                  flip_app_nam_status()->inchain,
                  "NAM in-chain on before switch");
            CHECK(nam_test_set(8, 2, nout, sizeof(nout)) == 44 &&
                  nout[42] == 2 &&
                  flip_app_nam_status()->inchain &&
                  strcmp(flip_app_nam_status()->name,
                         "CAP TWO") == 0,
                  "select capture 2 restores in-chain mode");
            CHECK(nam_test_set(10, 0, nout, sizeof(nout)) == 44 &&
                  nout[42] == 5 &&
                  strcmp(flip_app_nam_status()->name,
                         "CAP FIVE") == 0,
                  "next capture wraps to slot 5");
            CHECK(nam_test_set(8, 1, nout, sizeof(nout)) == 1 &&
                  flip_app_nam_status()->inchain &&
                  strcmp(flip_app_nam_status()->name,
                         "CAP FIVE") == 0,
                  "select absent capture errors, model kept");
            flip_app_init(); /* reboot: active capture loads */
            CHECK(flip_app_nam_status()->loaded &&
                  !flip_app_nam_status()->dedicated &&
                  !flip_app_nam_status()->inchain &&
                  flip_app_nam_lib_active() == 5 &&
                  strcmp(flip_app_nam_status()->name,
                         "CAP FIVE") == 0,
                  "library active capture persists across reboot");
            CHECK(nam_test_set(9, 2, nout, sizeof(nout)) == 44 &&
                  nout[43] == 0x20,
                  "clear capture 2 leaves slot 5");
            flip_app_init();
            flip_app_nam_lib_refresh();
            CHECK(!flip_app_nam_lib_entry(2)->present &&
                  flip_app_nam_lib_entry(5)->present &&
                  flip_app_nam_lib_select(2) != 0,
                  "cleared capture stays cleared after reboot");
            /* Legacy A/B migration: old set A (slot 80) holds a
             * model at gen 1, set B (slot 86) a newer tombstone
             * at gen 2, meta invalid. The cleared model must
             * not resurrect as capture 1, even after a later
             * upload to another slot writes the meta record. */
            {
                flip_bank_t *bank = flip_app_bank();
                static uint8_t rec[FLIP_PRESET_SERIAL_SIZE];
                CHECK(bank != NULL, "bank open for legacy test");
                for (uint32_t chunk = 0; chunk < 6; chunk++) {
                    memset(rec, 0, sizeof(rec));
                    memcpy(rec, "FLNM", 4);
                    rec[4] = 1;
                    rec[5] = (uint8_t)chunk;
                    rec[6] = 6;
                    rec[8] = (uint8_t)FLIP_NAM_BINARY_SIZE;
                    rec[9] = (uint8_t)(FLIP_NAM_BINARY_SIZE >> 8);
                    rec[10] = 1; /* generation 1 */
                    if (chunk == 0) {
                        memcpy(rec + 32, "FNM1", 4);
                        rec[32 + 4] = 1;
                        memcpy(rec + 32 + 16, "LEGACY A", 8);
                    }
                    (void)flip_bank_write(bank,
                                          (uint8_t)(80 + chunk),
                                          rec, sizeof(rec));
                }
                memset(rec, 0, sizeof(rec));
                memcpy(rec, "FLNM", 4);
                rec[4] = 1; rec[6] = 6; rec[10] = 2; /* tombstone */
                (void)flip_bank_write(bank, 86, rec, sizeof(rec));
                memset(rec, 0, sizeof(rec)); /* invalid meta */
                (void)flip_bank_write(bank, 120, rec, sizeof(rec));
            }
            flip_app_init();
            flip_app_nam_lib_refresh();
            CHECK(!flip_app_nam_lib_entry(0)->present &&
                  !flip_app_nam_lib_entry(1)->present &&
                  strcmp(flip_app_nam_status()->name,
                         "CAP FIVE") == 0,
                  "legacy cleared model does not resurrect");
            CHECK(nam_test_upload("CAP THREE", 3, nout,
                                  sizeof(nout)) == 44,
                  "upload after legacy migration");
            flip_app_init();
            flip_app_nam_lib_refresh();
            CHECK(!flip_app_nam_lib_entry(0)->present &&
                  !flip_app_nam_lib_entry(1)->present &&
                  flip_app_nam_lib_entry(3)->present &&
                  strcmp(flip_app_nam_status()->name,
                         "CAP THREE") == 0,
                  "legacy sets stay cleared after meta write");
        }
        /* MIDI CC7 -> master through exp curve; PC selects. */
        flip_app_midi_cc(7, 127);
        CHECK(flip_app_current_preset()->fx.master == 100,
              "MIDI CC7 max sets master 100");
        flip_app_midi_cc(7, 0);
        CHECK(flip_app_current_preset()->fx.master == 0,
              "MIDI CC7 zero sets master 0");
        flip_app_midi_cc(99, 127); /* unmapped: no crash/change */
        CHECK(flip_app_current_preset()->fx.master == 0,
              "unmapped MIDI CC ignored");
        flip_app_midi_pc(81);
        CHECK(flip_preset_slot == 1, "MIDI PC selects preset % 80");
        /* Expression assignment + drive. */
        CHECK(flip_app_set_expression_assign(FLIP_PID_DRIVE) == 0 &&
              flip_app_expression_assign() == FLIP_PID_DRIVE &&
              flip_app_set_expression_assign(9999) == -1,
              "expression assign validates PID");
        flip_app_expression(1000);
        CHECK(flip_app_current_preset()->fx.drive == 100,
              "expression full drives assigned param");
        flip_app_expression(0);
        CHECK(flip_app_current_preset()->fx.drive == 0,
              "expression heel drives assigned param");
        flip_app_load_preset(0);
    }

    /* ---- USB-MIDI transport: descriptors + packet dispatch ---- */
    {
        uint16_t len = 0;
        const uint8_t *dev = flip_usb_device_descriptor(&len);
        CHECK(len == 18 && dev[1] == 1 && dev[7] == 64 &&
              (dev[8] | (dev[9] << 8)) == (int)FLIP_USB_VID &&
              (dev[10] | (dev[11] << 8)) == (int)FLIP_USB_PID,
              "usb device descriptor VID/PID/EP0");
        const uint8_t *cfg = flip_usb_config_descriptor(&len);
        CHECK(len == 320 && cfg[1] == 2 &&
              (cfg[2] | (cfg[3] << 8)) == len && cfg[4] == 4,
              "usb config descriptor total/interfaces");
        /* Walk the config: every descriptor length must tile it.
         * Composite UAC1+MIDI: IF0 control, IF1 capture alt1 iso
         * IN EP2, IF2 playback alt1 iso OUT EP3 (both 192 B,
         * 44.1 kHz stereo 16-bit format, no rate control), IF3
         * MIDI bulk EP1 both ways; alt 0 of IF1/IF2 endpointless. */
        int pos = 0, midi_eps = 0, cap_ep = 0, play_ep = 0;
        int formats = 0, cs_eps = 0, alt0_eps = 0;
        int cur_if = -1, cur_alt = -1, cur_sub = -1;
        bool tiles = true;
        while (pos < len) {
            int dl = cfg[pos];
            if (dl < 2 || pos + dl > len) { tiles = false; break; }
            const uint8_t *d = cfg + pos;
            if (d[1] == 4 && dl >= 9) {
                cur_if = d[2]; cur_alt = d[3]; cur_sub = d[6];
                CHECK(d[5] == 1, "usb interface class audio");
            } else if (d[1] == 5 && dl >= 9) {
                int maxp = d[4] | (d[5] << 8);
                if (cur_sub == 3 && (d[3] & 3) == 2 &&
                    (d[2] == FLIP_USB_EP_MIDI_OUT ||
                     d[2] == FLIP_USB_EP_MIDI_IN))
                    midi_eps++;
                if (cur_if == 1 && cur_alt == 1 &&
                    d[2] == FLIP_USB_EP_AUDIO_IN &&
                    (d[3] & 3) == 1 && maxp == 192 && d[6] == 1)
                    cap_ep++;
                if (cur_if == 2 && cur_alt == 1 &&
                    d[2] == FLIP_USB_EP_AUDIO_OUT &&
                    (d[3] & 3) == 1 && maxp == 192 && d[6] == 1)
                    play_ep++;
                if ((cur_if == 1 || cur_if == 2) && cur_alt == 2 &&
                    (d[3] & 3) == 1 && maxp == 288 && d[6] == 1)
                    cap_ep += 10; /* alt2 48k/24 both directions */
                if ((cur_if == 1 || cur_if == 2) && cur_alt == 0)
                    alt0_eps++;
            } else if (d[1] == 0x24 && dl >= 11 && d[2] == 2 &&
                       d[3] == 1) {
                /* Type I format: 2ch, 2B subframe, 16-bit, 44100 */
                if (d[4] == 2 && d[5] == 2 && d[6] == 16 &&
                    d[7] == 1 &&
                    (d[8] | (d[9] << 8) | (d[10] << 16)) == 44100)
                    formats++;
                if (d[4] == 2 && d[5] == 3 && d[6] == 24 &&
                    d[7] == 1 &&
                    (d[8] | (d[9] << 8) | (d[10] << 16)) == 48000)
                    formats += 10; /* alt2 48k/24 */
            } else if (d[1] == 0x25 && dl >= 7 && d[2] == 1) {
                if (d[3] == 0) cs_eps++; /* no rate control */
            }
            pos += dl;
        }
        CHECK(tiles && pos == len && midi_eps == 2,
              "usb config tiles, MIDI bulk EP1 both ways");
        CHECK(cap_ep == 21 && play_ep == 1 && alt0_eps == 0 &&
              formats == 22 && cs_eps == 4,
              "usb UAC1 alt1 44.1k/16 + alt2 48k/24 iso EP2/EP3");
        const uint8_t *prod = flip_usb_string_descriptor(2, &len);
        CHECK(prod && prod[1] == 3 && prod[0] == len && len == 40,
              "usb product string descriptor");
        CHECK(flip_usb_string_descriptor(9, &len) == NULL,
              "usb unknown string index NULL");

        /* Packet dispatch with the capturing TX sink above. */
        flip_usb_midi_reset();
        flip_app_load_preset(0);
        /* CC7=127 -> master 100; PC2 -> slot 2; note -> KEYS. */
        const uint8_t cc[4] = {0x0B, 0xB0, 7, 127};
        flip_usb_midi_rx_packet(cc, test_usb_tx, NULL);
        CHECK(flip_app_current_preset()->fx.master == 100,
              "usb-midi CC7 drives master");
        const uint8_t note[4] = {0x09, 0x90, 60, 100};
        flip_usb_midi_rx_packet(note, test_usb_tx, NULL);
        const uint8_t pc[4] = {0x0C, 0xC0, 2, 0};
        flip_usb_midi_rx_packet(pc, test_usb_tx, NULL);
        CHECK(flip_preset_slot == 2, "usb-midi PC selects preset");
        /* Identity request -> reply packets reassemble to F0..F7. */
        test_txcount = 0;
        const uint8_t id1[4] = {0x04, 0xF0, 0x7E, 0x7F};
        const uint8_t id2[4] = {0x07, 0x06, 0x01, 0xF7};
        flip_usb_midi_rx_packet(id1, test_usb_tx, NULL);
        flip_usb_midi_rx_packet(id2, test_usb_tx, NULL);
        int ntx = test_txcount;
        CHECK(ntx == 5 && test_txpkts[0][1] == 0xF0 && test_txpkts[0][2] == 0x7E &&
              test_txpkts[4][3] == 0xF7, "usb-midi identity reply packets");
        /* Editor PING, 7-bit packed by hand here (independent of
         * the implementation's packer): body 01 01 00 00 + CRC. */
        uint8_t body[6] = {1, FLIP_CMD_PING, 0, 0, 0, 0};
        uint16_t crc = flip_proto_crc16(body, 4);
        body[4] = (uint8_t)crc; body[5] = (uint8_t)(crc >> 8);
        uint8_t wire[16]; int wn = 0;
        wire[wn++] = 0xF0; wire[wn++] = 'F'; wire[wn++] = 'S';
        uint8_t hdr = 0;
        for (int i = 0; i < 6; i++)
            if (body[i] & 0x80) hdr |= (uint8_t)(1u << i);
        wire[wn++] = hdr;
        for (int i = 0; i < 6; i++) wire[wn++] = body[i] & 0x7F;
        wire[wn++] = 0xF7;
        test_txcount = 0;
        for (int i = 0; i < wn; i += 3) {
            int rem = wn - i;
            uint8_t pkt[4] = {0, 0, 0, 0};
            pkt[0] = rem > 3 ? 0x04 : (uint8_t)(0x04 + rem);
            for (int j = 0; j < rem && j < 3; j++) pkt[1 + j] = wire[i + j];
            flip_usb_midi_rx_packet(pkt, test_usb_tx, NULL);
        }
        CHECK(test_txcount > 0 &&
              flip_usb_midi_stats()->sysex_ok >= 2,
              "usb-midi editor PING packed round-trip");
        /* Garbage SysEx counted bad, dispatch survives. */
        const uint8_t bad[4] = {0x06, 0xF0, 0x01, 0xF7};
        uint32_t bad_before = flip_usb_midi_stats()->sysex_bad;
        flip_usb_midi_rx_packet(bad, test_usb_tx, NULL);
        CHECK(flip_usb_midi_stats()->sysex_bad == bad_before + 1,
              "usb-midi garbage SysEx dropped");
        flip_app_load_preset(0);
    }

    /* ---- UAC1 audio data path: rings, packets, app tap/mix ---- */
    {
        static int16_t l[600], r[600];
        static uint8_t pkt[FLIP_USB_AUDIO_MAX_PACKET];
        for (int i = 0; i < 600; i++) {
            l[i] = (int16_t)i;
            r[i] = (int16_t)-i;
        }
        flip_usb_audio_reset();
        /* Not streaming (alt 0): everything is a counted no-op. */
        flip_usb_audio_capture_push(l, r, 32);
        CHECK(flip_usb_audio_capture_packet(pkt, sizeof(pkt)) == 0 &&
              flip_usb_audio_stats()->capture_packets == 0,
              "uac capture idle at alt 0");
        /* Capture: 44/44/44/44/45 frame pattern, LE stereo. */
        flip_usb_audio_set_streaming(true, false);
        CHECK(flip_usb_audio_capture_streaming() &&
              !flip_usb_audio_playback_streaming(),
              "uac capture streaming after alt 1");
        flip_usb_audio_capture_push(l, r, 600);
        int total = 0, last = 0;
        for (int i = 0; i < 10; i++) {
            last = flip_usb_audio_capture_packet(pkt, sizeof(pkt));
            total += last;
        }
        /* 44.1 frames/ms: nine 44-frame packets, one 45. */
        CHECK(total == 441 * 4 && last == 180,
              "uac capture packet sizes 44.1 frames/ms pattern");
        /* First packet held frames 0..43; check a fresh stream's
         * sample order/endianness exactly. */
        flip_usb_audio_set_streaming(false, false);
        flip_usb_audio_set_streaming(true, false);
        flip_usb_audio_capture_push(l + 10, r + 10, 50);
        CHECK(flip_usb_audio_capture_packet(pkt, sizeof(pkt)) == 176 &&
              pkt[0] == 10 && pkt[1] == 0 &&
              (int16_t)(pkt[2] | (pkt[3] << 8)) == -10 &&
              pkt[4] == 11,
              "uac capture packet LE stereo sample order");
        /* Short ring: silence-padded, underrun counted (50-44=6
         * left, next packet needs 44: 38 silence frames). */
        uint32_t und = flip_usb_audio_stats()->capture_underrun_frames;
        CHECK(flip_usb_audio_capture_packet(pkt, sizeof(pkt)) == 176 &&
              flip_usb_audio_stats()->capture_underrun_frames ==
                  und + 38 &&
              pkt[6 * 4] == 0 && pkt[100] == 0,
              "uac capture underrun silence-padded + counted");
        /* Overflow drops incoming, counted (512 ring). */
        flip_usb_audio_set_streaming(false, false);
        flip_usb_audio_set_streaming(true, false);
        uint32_t ovr = flip_usb_audio_stats()->capture_overrun_frames;
        flip_usb_audio_capture_push(l, r, 600);
        CHECK(flip_usb_audio_stats()->capture_overrun_frames ==
                  ovr + 88,
              "uac capture overrun drops incoming + counted");
        /* Playback: bad lengths dropped, mix + saturation +
         * underrun silence. */
        flip_usb_audio_set_streaming(false, true);
        uint8_t bad_pkt[6] = {0};
        flip_usb_audio_playback_packet(bad_pkt, sizeof(bad_pkt));
        CHECK(flip_usb_audio_stats()->playback_bad_packets == 1,
              "uac playback partial-frame packet dropped");
        static uint8_t play_pkt[176];
        for (int i = 0; i < 44; i++) {
            play_pkt[i * 4] = 0xE8; play_pkt[i * 4 + 1] = 0x03;
            play_pkt[i * 4 + 2] = 0x18; play_pkt[i * 4 + 3] = 0xFC;
        } /* L=+1000, R=-1000 */
        flip_usb_audio_playback_packet(play_pkt, sizeof(play_pkt));
        int16_t ol[32] = {0}, orr[32] = {0};
        flip_usb_audio_playback_mix(ol, orr, 32);
        CHECK(ol[0] == 1000 && orr[0] == -1000 && ol[31] == 1000,
              "uac playback mixes host samples");
        memset(ol, 0, sizeof(ol)); memset(orr, 0, sizeof(orr));
        uint32_t pund = flip_usb_audio_stats()->playback_underrun_frames;
        flip_usb_audio_playback_mix(ol, orr, 32);
        CHECK(ol[11] == 1000 && ol[12] == 0 &&
              flip_usb_audio_stats()->playback_underrun_frames ==
                  pund + 20,
              "uac playback underrun silence + counted");
        for (int i = 0; i < 44; i++) {
            play_pkt[i * 4] = 0x30; play_pkt[i * 4 + 1] = 0x75;
            play_pkt[i * 4 + 2] = 0x30; play_pkt[i * 4 + 3] = 0x75;
        } /* +30000 both */
        flip_usb_audio_playback_packet(play_pkt, sizeof(play_pkt));
        for (int i = 0; i < 32; i++) ol[i] = orr[i] = 30000;
        flip_usb_audio_playback_mix(ol, orr, 32);
        CHECK(ol[0] == 32767 && orr[0] == 32767,
              "uac playback mix saturates, never wraps");
        /* App integration: playback mixes post-chain, capture
         * taps the final output. Silence in + loud host packet
         * must reach the output and the capture ring. */
        flip_usb_audio_reset();
        flip_usb_audio_set_streaming(true, true);
        flip_app_load_preset(0);
        flip_usb_audio_playback_packet(play_pkt, sizeof(play_pkt));
        int16_t zil[32] = {0}, zol[32], zor[32];
        flip_app_process_block(zil, zil, zol, zor, 32);
        int peak = 0;
        for (int i = 0; i < 32; i++)
            if (abs(zol[i]) > peak) peak = abs(zol[i]);
        CHECK(peak > 1000, "uac playback audible through app block");
        CHECK(flip_usb_audio_capture_packet(pkt, sizeof(pkt)) == 176 &&
              flip_usb_audio_stats()->capture_packets == 1,
              "uac capture taps processed app output");
        flip_usb_audio_reset();
    }

    /* ---- Battery gauge: stock scale + simulated ADC ---- */
    {
        /* Shipped default: no unlabelled percent ever (divider
         * unknown); the raw count, stock-equivalent zone/fill
         * and a low-confidence estimate are tracked. 2048 =
         * 10-bit 512, inside the stock red zone (< 550): zone
         * RED, no fill, estimate censored to an upper bound. */
        flip_battery_reset();
        for (int i = 0; i < 10; i++) flip_battery_feed(2048);
        const flip_battery_status_t *b = flip_battery_status();
        CHECK(b->state == FLIP_BATTERY_UNKNOWN && b->percent == -1 &&
              !b->verified && b->raw_filtered == 2048 &&
              b->samples == 10 &&
              b->zone == FLIP_BATTERY_ZONE_RED &&
              b->fill_permille == 0 && b->est_percent == -1 &&
              b->est_lo == 0 && b->est_hi == 25 &&
              b->confidence == FLIP_BATTERY_CONF_NONE,
              "battery stock red zone: --%, bound only, raw tracked");
        /* Stock anchors (12-bit scale, flip_battery.h): red
         * below 2200 (10-bit 549), fill 222 permille at 2200
         * (550, stock 4/18 px), 740 at 2400 (600, stock 13/18
         * bin), full at 2500 (625) and saturating above. Each
         * point reseeds the EMA via reset for exactness. */
        /* Estimate at the same anchors: floored to 5, capped
         * at 95 (saturated full never claims ~100), interval
         * outward-rounded to 5, percent/state untouched. */
        static const struct {
            int raw, zone, fill, est, lo, hi, conf;
            const char *value;
        } anchors[] = {
            { 400,  FLIP_BATTERY_ZONE_RED,    0,    -1, 0,  25,
              FLIP_BATTERY_CONF_NONE, "--%" },
            { 2196, FLIP_BATTERY_ZONE_RED,    0,    -1, 0,  25,
              FLIP_BATTERY_CONF_NONE, "--%" },
            { 2200, FLIP_BATTERY_ZONE_NORMAL, 222,  20, 15, 30,
              FLIP_BATTERY_CONF_LOW, "~20% EST" },
            { 2400, FLIP_BATTERY_ZONE_NORMAL, 740,  70, 70, 80,
              FLIP_BATTERY_CONF_LOW, "~70% EST" },
            { 2496, FLIP_BATTERY_ZONE_NORMAL, 989,  95, 95, 100,
              FLIP_BATTERY_CONF_LOW, "~95% EST" },
            { 2500, FLIP_BATTERY_ZONE_FULL,   1000, 95, 95, 100,
              FLIP_BATTERY_CONF_LOW, "~95% EST" },
            { 3600, FLIP_BATTERY_ZONE_FULL,   1000, 95, 95, 100,
              FLIP_BATTERY_CONF_LOW, "~95% EST" },
        };
        for (unsigned i = 0; i < sizeof(anchors) / sizeof(anchors[0]); i++) {
            char value[12], sub[32];
            flip_battery_reset();
            flip_battery_feed(anchors[i].raw);
            b = flip_battery_status();
            flip_battery_format_value(b, value, sizeof(value));
            flip_battery_format_sub(b, sub, sizeof(sub));
            CHECK(b->percent == -1 &&
                  b->state == FLIP_BATTERY_UNKNOWN &&
                  b->zone == (flip_battery_zone_t)anchors[i].zone &&
                  b->fill_permille == anchors[i].fill &&
                  b->est_percent == anchors[i].est &&
                  b->est_lo == anchors[i].lo &&
                  b->est_hi == anchors[i].hi &&
                  b->confidence ==
                      (flip_battery_confidence_t)anchors[i].conf &&
                  strcmp(value, anchors[i].value) == 0 &&
                  (anchors[i].est < 0 ||
                   strstr(sub, "low conf") != NULL),
                  "battery anchor zone/fill/EST interval + label");
        }
        /* Estimate sweep: monotone, multiples of 5 only (no
         * fake 1% precision), point inside its interval, and
         * the interval stays narrow (icon-fit ambiguity only;
         * confidence LOW covers everything unmeasured). */
        {
            int prev_est = -1;
            bool sweep_ok = true;
            for (int raw = 2200; raw <= 2500; raw += 4) {
                flip_battery_reset();
                flip_battery_feed(raw);
                b = flip_battery_status();
                sweep_ok = sweep_ok && b->est_percent >= prev_est &&
                    b->est_percent % 5 == 0 && b->est_lo % 5 == 0 &&
                    b->est_hi % 5 == 0 &&
                    b->est_lo <= b->est_percent &&
                    b->est_percent <= b->est_hi &&
                    b->est_hi - b->est_lo <= 15 &&
                    b->confidence == FLIP_BATTERY_CONF_LOW &&
                    b->percent == -1;
                prev_est = b->est_percent;
            }
            CHECK(sweep_ok && prev_est == 95,
                  "battery EST sweep monotone, 5% steps, interval");
        }
        /* No reading at all: --%, no interval, NONE. */
        {
            char value[12], sub[32];
            flip_battery_reset();
            b = flip_battery_status();
            flip_battery_format_value(b, value, sizeof(value));
            flip_battery_format_sub(b, sub, sizeof(sub));
            CHECK(b->est_percent == -1 && b->est_lo == -1 &&
                  b->est_hi == -1 &&
                  b->confidence == FLIP_BATTERY_CONF_NONE &&
                  strcmp(value, "--%") == 0 &&
                  strcmp(sub, "ch9 raw 0 UNKNOWN") == 0,
                  "battery no reading: --% NONE");
            flip_battery_format_value(NULL, value, sizeof(value));
            CHECK(strcmp(value, "--%") == 0 &&
                  strcmp(flip_battery_confidence_name(
                             FLIP_BATTERY_CONF_LOW), "LOW") == 0,
                  "battery NULL status formats as --%");
        }
        flip_battery_reset();
        flip_battery_feed(3600); /* reseeded for the streak below */
        /* Sustained invalid samples clear zone/fill too. */
        flip_battery_feed(0);
        flip_battery_feed(4095);
        flip_battery_feed(-1);
        b = flip_battery_status();
        CHECK(b->zone == FLIP_BATTERY_ZONE_UNKNOWN &&
              b->fill_permille == -1 && b->percent == -1 &&
              b->est_percent == -1 && b->est_lo == -1 &&
              b->confidence == FLIP_BATTERY_CONF_NONE,
              "battery invalid streak clears zone/fill/EST");
        /* Degenerate calibration refused. */
        flip_battery_cal_t bad = {3000, 1000, true};
        flip_battery_set_calibration(&bad);
        flip_battery_feed(2000);
        CHECK(flip_battery_status()->percent == -1,
              "battery degenerate calibration refused");
        /* Simulated verified calibration (empty 1000, full
         * 3000 counts): the logic the UI will use once hardware
         * measures the divider. */
        flip_battery_cal_t sim = {1000, 3000, true};
        flip_battery_set_calibration(&sim);
        flip_battery_feed(2000); /* seeds EMA: exactly 50% */
        b = flip_battery_status();
        {
            char value[12], sub[32];
            flip_battery_format_value(b, value, sizeof(value));
            flip_battery_format_sub(b, sub, sizeof(sub));
            CHECK(b->percent == 50 && b->state == FLIP_BATTERY_NORMAL &&
                  b->est_percent == -1 &&
                  b->confidence == FLIP_BATTERY_CONF_VERIFIED &&
                  strcmp(value, "50%") == 0 &&
                  strcmp(sub, "NORMAL") == 0,
                  "battery simulated 50% NORMAL, plain label");
        }
        for (int i = 0; i < 60; i++) flip_battery_feed(1300);
        b = flip_battery_status();
        CHECK(b->percent >= 14 && b->percent <= 16 &&
              b->state == FLIP_BATTERY_LOW,
              "battery simulated ~15% LOW");
        /* Hysteresis: 22% does not exit LOW, 30% does. */
        for (int i = 0; i < 60; i++) flip_battery_feed(1440);
        CHECK(flip_battery_status()->state == FLIP_BATTERY_LOW,
              "battery LOW hysteresis holds at 22%");
        for (int i = 0; i < 60; i++) flip_battery_feed(1600);
        CHECK(flip_battery_status()->state == FLIP_BATTERY_NORMAL,
              "battery LOW exits at 30%");
        for (int i = 0; i < 60; i++) flip_battery_feed(1100);
        b = flip_battery_status();
        CHECK(b->percent <= 6 && b->state == FLIP_BATTERY_CRITICAL,
              "battery simulated ~5% CRITICAL");
        for (int i = 0; i < 60; i++) flip_battery_feed(2980);
        b = flip_battery_status();
        CHECK(b->percent >= 98 && b->state == FLIP_BATTERY_FULL,
              "battery simulated ~99% FULL");
        /* Clamps at both ends of the calibration span. */
        for (int i = 0; i < 60; i++) flip_battery_feed(3500);
        CHECK(flip_battery_status()->percent == 100,
              "battery percent clamps at 100");
        for (int i = 0; i < 60; i++) flip_battery_feed(500);
        CHECK(flip_battery_status()->percent == 0 &&
              flip_battery_status()->state == FLIP_BATTERY_CRITICAL,
              "battery percent clamps at 0");
        /* Rails/out-of-range are invalid; 3 in a row drops the
         * reading to UNKNOWN, next valid sample reseeds. */
        flip_battery_feed(0);
        flip_battery_feed(4095);
        CHECK(flip_battery_status()->percent == 0,
              "battery two invalid samples keep last reading");
        flip_battery_feed(-1);
        b = flip_battery_status();
        CHECK(b->state == FLIP_BATTERY_UNKNOWN && b->percent == -1 &&
              b->invalid >= 3,
              "battery sustained invalid -> UNKNOWN");
        flip_battery_feed(2000);
        CHECK(flip_battery_status()->percent == 50,
              "battery reseeds on next valid sample");
        /* Exhaustive full-range invariants (every valid raw
         * count, unverified and verified): zone/fill/estimate
         * monotone, estimate inside its interval, formatted
         * value never an unlabelled percent while unverified,
         * percent monotone and in range while verified. */
        {
            bool ok = true;
            int prev_fill = -1, prev_est = -1;
            for (int raw = 1; raw < 4095; raw++) {
                char value[12];
                flip_battery_reset();
                flip_battery_feed(raw);
                b = flip_battery_status();
                flip_battery_format_value(b, value, sizeof(value));
                ok = ok && b->percent == -1 &&
                     b->state == FLIP_BATTERY_UNKNOWN &&
                     b->fill_permille >= prev_fill &&
                     b->fill_permille >= 0 &&
                     b->fill_permille <= 1000 &&
                     (b->est_percent < 0 ||
                      (b->est_percent >= prev_est &&
                       b->est_lo <= b->est_percent &&
                       b->est_percent <= b->est_hi &&
                       value[0] == '~')) &&
                     (b->est_percent >= 0 ||
                      strcmp(value, "--%") == 0);
                if (b->est_percent >= 0) prev_est = b->est_percent;
                prev_fill = b->fill_permille;
            }
            CHECK(ok, "battery exhaustive unverified sweep invariants");
            flip_battery_cal_t vcal = {1000, 3000, true};
            ok = true;
            int prev_pct = -1;
            for (int raw = 1; raw < 4095; raw++) {
                flip_battery_set_calibration(&vcal);
                flip_battery_feed(raw);
                b = flip_battery_status();
                ok = ok && b->percent >= prev_pct &&
                     b->percent >= 0 && b->percent <= 100 &&
                     b->fill_permille == b->percent * 10 &&
                     b->est_percent == -1 &&
                     b->confidence == FLIP_BATTERY_CONF_VERIFIED;
                prev_pct = b->percent;
            }
            CHECK(ok && prev_pct == 100,
                  "battery exhaustive verified sweep invariants");
            flip_battery_reset();
        }
        /* UI state: simulated ADC through the real app path
         * (main_iter samples adc[3]). Shipped default: percent
         * unknown, shell fill on the stock scale — empty/amber
         * in the red zone (2000), teal partial fill at 2400. */
        flip_app_init(); /* resets gauge to stock scale */
        stub_adc[3] = 2000;
        (void)flip_app_main_iter();
        flip_app_render_ui();
        CHECK(flip_battery_status()->percent == -1 &&
              flip_battery_status()->zone == FLIP_BATTERY_ZONE_RED &&
              flip_battery_status()->est_percent == -1 &&
              captured[13 * FLIP_LCD_WIDTH + 202] != UI_COL_TEAL,
              "battery UI red zone: empty shell, --%");
        stub_adc[3] = 2400;
        for (int i = 0; i < 20; i++) {
            stub_ms += 300; /* past the 250 ms sample throttle */
            (void)flip_app_main_iter();
        }
        flip_app_render_ui();
        CHECK(flip_battery_status()->percent == -1 &&
              flip_battery_status()->zone == FLIP_BATTERY_ZONE_NORMAL &&
              flip_battery_status()->est_percent == 70 &&
              captured[13 * FLIP_LCD_WIDTH + 202] == UI_COL_TEAL,
              "battery UI stock fill at raw 2400, ~70% EST");
        stub_adc[3] = 2000;
        for (int i = 0; i < 20; i++) {
            stub_ms += 300;
            (void)flip_app_main_iter();
        }
        flip_battery_set_calibration(&sim);
        stub_ms += 300; /* past the 250 ms sample throttle */
        (void)flip_app_main_iter();
        flip_app_render_ui();
        CHECK(flip_battery_status()->percent == 50 &&
              captured[13 * FLIP_LCD_WIDTH + 202] == UI_COL_TEAL,
              "battery UI fills teal at simulated 50%");
        stub_adc[3] = 2048;
        flip_battery_reset();
    }

    /* ---- Global 5-band EQ: response, persistence, editor, UI ---- */
    {
        flip_global_eq_t flat = { .enabled = true };
        flip_global_eq_t off = { .enabled = false };
        off.gain_x2[2] = 24;
        static int16_t keep_a[4096], keep_b[4096];
        (void)geq_sine_rms(800, &flat, keep_a, 4096);
        (void)geq_sine_rms(800, &off, keep_b, 4096);
        CHECK(memcmp(keep_a, keep_b, sizeof(keep_a)) == 0,
              "global EQ flat/disabled bypass bit-identical");
        double base800 = geq_sine_rms(800, &flat, NULL, 0);
        flip_global_eq_t eq = { .enabled = true };
        eq.gain_x2[2] = 24; /* +12 dB at 800 Hz */
        double r = geq_sine_rms(800, &eq, NULL, 0) / base800;
        CHECK(r > 3.0 && r < 5.0, "global EQ +12dB peak boosts centre");
        eq.gain_x2[2] = -24;
        r = geq_sine_rms(800, &eq, NULL, 0) / base800;
        CHECK(r > 0.12 && r < 0.42, "global EQ -12dB peak cuts centre");
        eq.gain_x2[2] = 24;
        r = geq_sine_rms(80, &eq, NULL, 0) /
            geq_sine_rms(80, &flat, NULL, 0);
        CHECK(r > 0.75 && r < 1.35, "global EQ 800Hz band spares 80Hz");
        memset(eq.gain_x2, 0, sizeof(eq.gain_x2));
        eq.gain_x2[0] = 24; /* low shelf */
        r = geq_sine_rms(80, &eq, NULL, 0) /
            geq_sine_rms(80, &flat, NULL, 0);
        CHECK(r > 1.6, "global EQ low shelf boosts 80Hz");
        memset(eq.gain_x2, 0, sizeof(eq.gain_x2));
        eq.gain_x2[4] = 24; /* high shelf */
        r = geq_sine_rms(8000, &eq, NULL, 0) /
            geq_sine_rms(8000, &flat, NULL, 0);
        CHECK(r > 1.6, "global EQ high shelf boosts 8kHz");

        /* Persistence: editor SET saves at once; reboot restores;
         * corrupt record falls back to flat ON. */
        stub_flash_reset();
        flip_app_init();
        flip_proto_msg_t msg; uint8_t rc, out[64];
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_SET_GLOBAL_EQ; msg.len = 6;
        msg.payload[0] = 1;
        msg.payload[1] = 4; msg.payload[2] = (uint8_t)-6;
        msg.payload[3] = 12; msg.payload[4] = 0;
        msg.payload[5] = (uint8_t)-12;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 6 &&
              rc == FLIP_CMD_RESPONSE && out[3] == 12,
              "editor SET_GLOBAL_EQ applies");
        flip_app_load_preset(1);
        CHECK(flip_app_global_eq()->gain_x2[2] == 12,
              "preset load keeps global EQ");
        flip_app_init(); /* reboot, flash persists */
        CHECK(flip_app_global_eq()->enabled &&
              flip_app_global_eq()->gain_x2[0] == 4 &&
              flip_app_global_eq()->gain_x2[1] == -6 &&
              flip_app_global_eq()->gain_x2[4] == -12,
              "global EQ persists across reboot (slot 126)");
        msg.cmd = FLIP_CMD_GET_GLOBAL_EQ; msg.len = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 6 &&
              out[0] == 1 && (int8_t)out[5] == -12,
              "editor GET_GLOBAL_EQ reads back");
        msg.cmd = FLIP_CMD_SET_GLOBAL_EQ; msg.len = 6;
        msg.payload[0] = 1; msg.payload[1] = 100; /* clamp */
        msg.payload[2] = msg.payload[3] = msg.payload[4] =
            msg.payload[5] = 0;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(flip_app_global_eq()->gain_x2[0] ==
              FLIP_GEQ_GAIN_X2_MAX, "editor SET_GLOBAL_EQ clamps");
        static uint8_t zeros[FLIP_PRESET_SERIAL_SIZE];
        CHECK(flip_bank_write(flip_app_bank(), 126, zeros,
                              sizeof(zeros)) == 0,
              "bank accepts reserved slot 126 write");
        flip_app_init();
        CHECK(flip_app_global_eq()->enabled &&
              flip_app_global_eq()->gain_x2[0] == 0,
              "corrupt global EQ record -> flat ON");

        /* UI: HOME cycle reaches GLOBAL EQ; enc/L/R/PUSH/PARA. */
        go_home();
        for (int i = 0; i < 16 && flip_app_ui_mode() != UI_GLOBAL_EQ; i++)
            tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_GLOBAL_EQ,
              "HOME cycle reaches GLOBAL EQ");
        flip_app_handle_input(0, 4);
        CHECK(flip_app_global_eq()->gain_x2[0] == 4,
              "EQ encoder edits selected band");
        tap_btn(FLIP_BTN_RIGHT);
        flip_app_handle_input(0, -2);
        CHECK(flip_app_ui_stub()->eq_sel == 1 &&
              flip_app_global_eq()->gain_x2[1] == -2,
              "EQ L/R selects band");
        tap_btn(FLIP_BTN_PUSH);
        CHECK(!flip_app_global_eq()->enabled, "EQ PUSH toggles off");
        tap_btn(FLIP_BTN_PUSH);
        tap_btn(FLIP_BTN_PARA);
        CHECK(flip_app_global_eq()->enabled &&
              flip_app_global_eq()->gain_x2[0] == 0 &&
              flip_app_global_eq()->gain_x2[1] == 0,
              "EQ PARA resets flat");
        go_home();
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- Setlist: persistence, editor, UI, STAGE nav, dialog ---- */
    {
        stub_flash_reset();
        flip_app_init();
        const flip_setlist_t *sl = flip_app_setlist();
        CHECK(sl->count == 8 && sl->entries[0] == 0 &&
              sl->entries[1] == 4 && sl->entries[7] == 79 &&
              !sl->active,
              "setlist default live arc inactive");
        flip_proto_msg_t msg; uint8_t rc, out[64];
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_SET_SETLIST; msg.len = 4;
        msg.payload[0] = 3;
        msg.payload[1] = 3; msg.payload[2] = 1; msg.payload[3] = 2;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 6 &&
              rc == FLIP_CMD_RESPONSE && out[0] == 3 && out[3] == 3,
              "editor SET_SETLIST applies");
        msg.payload[1] = 80; /* invalid slot */
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR, "editor SET_SETLIST rejects slot 80");
        flip_app_init(); /* reboot */
        sl = flip_app_setlist();
        CHECK(sl->count == 3 && sl->entries[0] == 3 &&
              sl->entries[2] == 2 && !sl->active,
              "setlist persists across reboot (slot 127), inactive");
        msg.cmd = FLIP_CMD_GET_SETLIST; msg.len = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 6 &&
              out[0] == 3 && out[5] == 2, "editor GET_SETLIST reads back");

        /* UI: reorder, append, remove, play. */
        go_home();
        for (int i = 0; i < 16 && flip_app_ui_mode() != UI_SETLIST; i++)
            tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_SETLIST,
              "HOME cycle reaches SETLIST");
        tap_btn(FLIP_BTN_RIGHT); /* move entry0 down: 1,3,2 */
        sl = flip_app_setlist();
        CHECK(sl->entries[0] == 1 && sl->entries[1] == 3 &&
              flip_app_ui_stub()->setlist_sel == 1,
              "SETLIST L/R reorders entry");
        tap_btn(FLIP_BTN_PARA); /* append current P01: 1,3,2,0 */
        CHECK(flip_app_setlist()->count == 4 &&
              flip_app_setlist()->entries[3] == flip_preset_slot,
              "SETLIST PARA appends current preset");
        stub_ms += 5000;
        flip_app_handle_input(FLIP_BTN_PUSH, 0); /* long: remove */
        stub_ms += 700;
        flip_app_handle_input(FLIP_BTN_PUSH, 0);
        flip_app_handle_input(0, 0);
        CHECK(flip_app_setlist()->count == 3,
              "SETLIST long PUSH removes entry");
        flip_app_handle_input(0, -2); /* cursor to entry 0 (slot1) */
        tap_btn(FLIP_BTN_PUSH); /* play -> STAGE, active pos0 */
        sl = flip_app_setlist();
        CHECK(flip_app_ui_mode() == UI_STAGE && sl->active &&
              sl->pos == 0 && flip_preset_slot == 1,
              "SETLIST PUSH plays entry on STAGE");
        tap_btn(FLIP_BTN_RIGHT); /* next in list: slot3 */
        CHECK(flip_app_setlist()->pos == 1 && flip_preset_slot == 3,
              "STAGE RIGHT steps setlist");
        tap_btn(FLIP_BTN_RIGHT);
        tap_btn(FLIP_BTN_RIGHT); /* wrap to pos0 */
        CHECK(flip_app_setlist()->pos == 0 && flip_preset_slot == 1,
              "setlist navigation wraps");
        tap_btn(FLIP_BTN_LEFT); /* prev wraps to last */
        CHECK(flip_app_setlist()->pos == 2 && flip_preset_slot == 2,
              "setlist prev wraps");

        /* Unsaved dialog: Cancel keeps pos, Discard advances. */
        tap_btn(FLIP_BTN_PLUS); /* dirty master */
        CHECK(flip_app_preset_dirty(), "setlist dialog setup dirty");
        tap_btn(FLIP_BTN_RIGHT);
        CHECK(flip_app_ui_stub()->dialog == 1,
              "setlist step with edits opens dialog");
        tap_btn(FLIP_BTN_HOME); /* cancel */
        CHECK(flip_app_setlist()->pos == 2 && flip_app_setlist()->active,
              "dialog cancel keeps setlist position");
        tap_btn(FLIP_BTN_RIGHT);
        flip_app_handle_input(0, 1); /* Discard */
        tap_btn(FLIP_BTN_PUSH);
        CHECK(flip_app_setlist()->pos == 0 && flip_preset_slot == 1 &&
              flip_app_ui_mode() == UI_STAGE,
              "dialog discard advances setlist, stays STAGE");

        /* Manual load leaves setlist; editor STEP re-enters. */
        flip_app_midi_pc(0);
        CHECK(!flip_app_setlist()->active && flip_preset_slot == 0,
              "MIDI PC clears setlist active");
        msg.cmd = FLIP_CMD_SETLIST_STEP; msg.len = 1;
        msg.payload[0] = 1;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 2 &&
              flip_app_setlist()->active && out[0] == 1,
              "editor SETLIST_STEP activates and loads");

        /* Corrupt record -> default. */
        static uint8_t zeros[FLIP_PRESET_SERIAL_SIZE];
        (void)flip_bank_write(flip_app_bank(), 127, zeros, sizeof(zeros));
        flip_app_init();
        CHECK(flip_app_setlist()->count == 8 &&
              flip_app_setlist()->entries[0] == 0 &&
              flip_app_setlist()->entries[1] == 4 &&
              flip_app_setlist()->entries[7] == 79,
              "corrupt setlist record -> live-arc default");
        go_home();
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- Chocolate Plus footswitch + expression (slot 125) ---- */
    {
        stub_flash_reset();
        flip_app_init();
        const flip_footswitch_t *fs = flip_app_footswitch();
        CHECK(fs->action[0] == FLIP_FS_PRESET_PREV &&
              fs->action[1] == FLIP_FS_PRESET_NEXT &&
              fs->action[2] == FLIP_FS_TUNER &&
              fs->action[3] == FLIP_FS_LOOPER &&
              fs->expr_cc == 11 && fs->expr_pid == FLIP_PID_MASTER,
              "footswitch defaults A/B/C/D + CC11 expression");
        /* Press fires, release does not; CC20-23 shadow param CCs. */
        flip_app_load_preset(1);
        uint8_t delay_mix = flip_app_current_preset()->fx.delay_mix;
        flip_app_midi_cc(21, 127); /* B: preset + */
        CHECK(flip_preset_slot == 2 &&
              flip_app_current_preset()->fx.delay_mix != 0,
              "footswitch B preset next");
        flip_app_midi_cc(21, 0); /* release: nothing */
        CHECK(flip_preset_slot == 2, "footswitch release ignored");
        flip_app_midi_cc(20, 127); /* A: preset - */
        CHECK(flip_preset_slot == 1 &&
              flip_app_current_preset()->fx.delay_mix == delay_mix,
              "footswitch A preset prev, CC21 shadowed not delay");
        /* Expression CC11 drives assigned PID (MASTER). */
        flip_app_midi_cc(11, 127);
        CHECK(flip_app_current_preset()->fx.master == 100,
              "expression CC11 full sets master");
        flip_app_midi_cc(11, 0);
        CHECK(flip_app_current_preset()->fx.master == 0,
              "expression CC11 heel sets master 0");
        flip_app_load_preset(1);
        /* Editor GET/SET + validation + persistence. */
        flip_proto_msg_t msg; uint8_t rc, out[160];
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_GET_FOOTSWITCH;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 51 &&
              out[0] == FLIP_FS_PRESET_PREV && out[4] == 11 &&
              out[11] == 0 && out[12] == 127 && out[15] == 24 &&
              out[19] == FLIP_FS_NONE && out[23] == 20 &&
              out[27] == 0xFF,
              "editor GET_FOOTSWITCH (51 B, double/switch-cc/learn)");
        msg.cmd = FLIP_CMD_SET_FOOTSWITCH; msg.len = 7;
        msg.payload[0] = FLIP_FS_SCENE_A;
        msg.payload[1] = FLIP_FS_SCENE_B;
        msg.payload[2] = FLIP_FS_BYPASS;
        msg.payload[3] = FLIP_FS_MUTE;
        msg.payload[4] = 11;
        msg.payload[5] = FLIP_PID_DRIVE; msg.payload[6] = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 51 &&
              rc == FLIP_CMD_RESPONSE, "editor SET_FOOTSWITCH legacy 7 B");
        msg.payload[0] = 99; /* invalid action */
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR, "editor SET_FOOTSWITCH rejects action");
        msg.payload[0] = FLIP_FS_SCENE_A;
        msg.payload[4] = 21; /* expression on a switch CC */
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR, "editor SET_FOOTSWITCH rejects CC21 expr");
        flip_app_init(); /* reboot: slot 125 persists */
        fs = flip_app_footswitch();
        CHECK(fs->action[2] == FLIP_FS_BYPASS &&
              fs->expr_pid == FLIP_PID_DRIVE &&
              flip_app_expression_assign() == FLIP_PID_DRIVE,
              "footswitch persists across reboot (slot 125)");
        /* Scene A/B: real snapshot apply (B clones live first). */
        flip_app_midi_cc(21, 127);
        CHECK(flip_app_scene_active() == 1 &&
              flip_app_scene_enabled(1),
              "footswitch scene B applies snapshot");
        flip_app_midi_cc(20, 127);
        CHECK(flip_app_scene_active() == 0,
              "footswitch scene A applies snapshot");
        /* Bypass = dry, mute = silence (runtime, preset intact). */
        stub_volume = 1000;
        flip_app_main_iter(); /* adopt unity pot trim */
        int16_t in[FLIP_BLOCK_SIZE], ol[FLIP_BLOCK_SIZE],
                orr[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) in[i] = 1000;
        flip_app_midi_cc(22, 127); /* C: bypass */
        CHECK(flip_app_bypassed(), "footswitch bypass on");
        flip_app_process_block(in, in, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(ol[0] == 1000 && orr[FLIP_BLOCK_SIZE - 1] == 1000,
              "bypass passes dry input");
        flip_app_midi_cc(23, 127); /* D: mute wins */
        flip_app_process_block(in, in, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(flip_app_master_muted() && ol[0] == 0 && orr[0] == 0,
              "footswitch mute silences output");
        flip_app_midi_cc(23, 127);
        flip_app_midi_cc(22, 127);
        CHECK(!flip_app_master_muted() && !flip_app_bypassed(),
              "footswitch mute/bypass toggle off");
        /* Tuner + looper actions via reassignment. */
        flip_footswitch_t cfg = *flip_app_footswitch();
        cfg.action[2] = FLIP_FS_TUNER;
        cfg.action[3] = FLIP_FS_LOOPER;
        CHECK(flip_app_footswitch_set(&cfg, true) == 0,
              "footswitch_set tuner/looper");
        flip_app_midi_cc(22, 127);
        CHECK(flip_app_ui_mode() == UI_TUNER, "footswitch opens tuner");
        flip_app_midi_cc(22, 127);
        CHECK(flip_app_ui_mode() == UI_HOME, "footswitch tuner back home");
        flip_app_midi_cc(23, 127);
        CHECK(flip_looper_state() == FLIP_LOOP_REC,
              "footswitch looper transport rec");
        flip_looper_stop_clear();
        /* Corrupt record -> defaults. */
        static uint8_t zeros[FLIP_PRESET_SERIAL_SIZE];
        (void)flip_bank_write(flip_app_bank(), 125, zeros,
                              sizeof(zeros));
        flip_app_init();
        CHECK(flip_app_footswitch()->action[0] ==
                  FLIP_FS_PRESET_PREV &&
              flip_app_footswitch()->expr_cc == 11,
              "corrupt footswitch record -> defaults");
        go_home();
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- BLE-MIDI decoder: packets, running status, SysEx ---- */
    {
        stub_flash_reset();
        flip_app_init();
        flip_ble_midi_reset();
        flip_app_load_preset(1);
        /* Running status: CC21 press, then CC20 press w/o status. */
        const uint8_t run_pkt[] = { 0x80, 0x80, 0xB0, 21, 127,
                                    0x80, 20, 127 };
        flip_ble_midi_rx_packet(run_pkt, sizeof(run_pkt),
                                test_ble_tx, NULL);
        CHECK(flip_preset_slot == 1 &&
              flip_ble_midi_stats()->cc == 2,
              "ble running status footswitch B then A");
        /* Real-time byte does not break framing; PC selects. */
        const uint8_t rt_pkt[] = { 0x80, 0x80, 0xF8,
                                   0x80, 0xC0, 3 };
        flip_ble_midi_rx_packet(rt_pkt, sizeof(rt_pkt),
                                test_ble_tx, NULL);
        CHECK(flip_preset_slot == 3 && flip_ble_midi_stats()->pc == 1,
              "ble realtime + program change");
        /* Malformed: bad header, data w/o running, truncated. */
        flip_ble_midi_reset();
        const uint8_t bad_hdr[] = { 0x00, 0x80, 0xB0, 20, 127 };
        const uint8_t no_run[] = { 0x80, 0x80, 20, 127 };
        const uint8_t trunc[] = { 0x80, 0x80, 0xB0, 20 };
        flip_ble_midi_rx_packet(bad_hdr, sizeof(bad_hdr),
                                test_ble_tx, NULL);
        flip_ble_midi_rx_packet(no_run, sizeof(no_run),
                                test_ble_tx, NULL);
        flip_ble_midi_rx_packet(trunc, sizeof(trunc),
                                test_ble_tx, NULL);
        CHECK(flip_ble_midi_stats()->malformed == 3 &&
              flip_preset_slot == 3,
              "ble malformed packets counted, no dispatch");
        /* Editor PING SysEx split across two packets. */
        uint8_t body[6] = {1, FLIP_CMD_PING, 0, 0, 0, 0};
        uint16_t crc = flip_proto_crc16(body, 4);
        body[4] = (uint8_t)crc; body[5] = (uint8_t)(crc >> 8);
        uint8_t wire[16]; int wn = 0;
        wire[wn++] = 0xF0; wire[wn++] = 'F'; wire[wn++] = 'S';
        uint8_t hdr = 0;
        for (int i = 0; i < 6; i++)
            if (body[i] & 0x80) hdr |= (uint8_t)(1u << i);
        wire[wn++] = hdr;
        for (int i = 0; i < 6; i++) wire[wn++] = body[i] & 0x7F;
        wire[wn++] = 0xF7;
        test_ble_txlen = 0;
        uint8_t pkt1[8] = { 0x80, 0x80, wire[0], wire[1], wire[2],
                            wire[3], wire[4], wire[5] };
        flip_ble_midi_rx_packet(pkt1, sizeof(pkt1), test_ble_tx, NULL);
        uint8_t pkt2[12]; int pn = 0;
        pkt2[pn++] = 0x80; pkt2[pn++] = 0x80; /* continuation ts */
        for (int i = 6; i < wn - 1; i++) pkt2[pn++] = wire[i];
        pkt2[pn++] = 0x80; pkt2[pn++] = 0xF7; /* ts before F7 */
        flip_ble_midi_rx_packet(pkt2, (uint16_t)pn, test_ble_tx, NULL);
        CHECK(flip_ble_midi_stats()->sysex_ok == 1 &&
              test_ble_txlen > 0 && test_ble_txbuf[2] == 0xF0,
              "ble editor PING split SysEx round-trip");
        /* Identity request + garbage SysEx. */
        const uint8_t ident[] = { 0x80, 0x80, 0xF0, 0x7E, 0x7F,
                                  0x06, 0x01, 0x80, 0xF7 };
        test_ble_txlen = 0;
        flip_ble_midi_rx_packet(ident, sizeof(ident),
                                test_ble_tx, NULL);
        CHECK(flip_ble_midi_stats()->sysex_ok == 2 &&
              test_ble_txlen > 0, "ble identity reply");
        const uint8_t garbage[] = { 0x80, 0x80, 0xF0, 0x01,
                                    0x80, 0xF7 };
        flip_ble_midi_rx_packet(garbage, sizeof(garbage),
                                test_ble_tx, NULL);
        CHECK(flip_ble_midi_stats()->sysex_bad == 1,
              "ble garbage SysEx counted bad");
        /* Encoders for virtual-peer injection. */
        uint8_t enc[8];
        CHECK(flip_ble_midi_encode_cc(20, 127, enc, sizeof(enc)) == 5 &&
              enc[2] == 0xB0 && enc[3] == 20,
              "ble encode CC packet");
        CHECK(flip_ble_midi_encode_pc(200, enc, sizeof(enc)) == -1,
              "ble encode PC rejects >127");
        go_home();
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- Editor backup/restore: round-trip + corrupt reject ---- */
    {
        stub_flash_reset();
        flip_app_init();
        /* Distinct state in every record kind. */
        flip_app_load_preset(0);
        flip_proto_msg_t msg; uint8_t rc, out[160];
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_SET_PARAM; msg.len = 6;
        msg.payload[0] = FLIP_PID_DRIVE;
        msg.payload[2] = 33;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(flip_app_save_preset() == 0, "backup setup preset saved");
        flip_app_load_preset(79); /* P80: new high slot */
        msg.payload[2] = 44;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(flip_app_save_preset() == 0, "backup setup P80 saved");
        flip_global_eq_t eq = { .enabled = true,
                                .gain_x2 = { 4, -6, 12, 0, -12 } };
        flip_app_set_global_eq(&eq, true);
        const uint8_t entries[3] = { 79, 1, 2 };
        (void)flip_app_setlist_set(entries, 3, true);
        flip_footswitch_t cfg = *flip_app_footswitch();
        cfg.action[2] = FLIP_FS_MUTE;
        (void)flip_app_footswitch_set(&cfg, true);
        /* Manifest with no version byte is v3: kinds 0, 79,
         * 80, 81, 82 present, IR 83 absent (none committed),
         * config 84/85/86 present as live state, NAM meta 87
         * and parts 88..123 absent (none stored). */
        msg.cmd = FLIP_CMD_BACKUP; msg.len = 1; msg.payload[0] = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 21 &&
              out[1] == 3 && out[2] == 124 && out[3] == 128 &&
              out[4] == 6 &&
              (out[5] & 1) && !(out[5] & (1u << 5)) &&
              (out[14] & 0x80) && out[15] == 0x77 &&
              out[16] == 0 && out[20] == 0,
              "backup v3 manifest default: 124 records");
        /* Explicit version 2 keeps the 84-record set. */
        msg.len = 2; msg.payload[1] = 2;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 16 &&
              out[1] == 2 && out[2] == 84 &&
              (out[14] & 0x80) && (out[15] & 0x0F) == 0x07,
              "backup v2 manifest on request: 84 records");
        msg.payload[1] = 9; /* unknown version byte */
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR,
              "backup unknown version byte errors");
        static uint8_t backup_buf[5][FLIP_PRESET_SERIAL_SIZE];
        static const uint8_t kinds[5] = { 0, 79, 80, 81, 82 };
        uint32_t crcs[5];
        bool chunks_ok = true;
        for (int k = 0; k < 5; k++) {
            msg.len = 2; msg.payload[0] = 1; msg.payload[1] = kinds[k];
            if (flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) != 9 ||
                out[2] != 1)
                chunks_ok = false;
            memcpy(&crcs[k], out + 3, 4);
            for (int c = 0; c < 6; c++) {
                msg.len = 3; msg.payload[0] = 2;
                msg.payload[1] = kinds[k]; msg.payload[2] = (uint8_t)c;
                if (flip_app_editor_handle(&msg, &rc, out,
                                           sizeof(out)) != 132)
                    chunks_ok = false;
                memcpy(backup_buf[k] + c * 128, out + 4, 128);
            }
            if (flip_crc32(backup_buf[k], FLIP_PRESET_SERIAL_SIZE) !=
                crcs[k])
                chunks_ok = false;
        }
        CHECK(chunks_ok, "backup info+chunks CRC match");
        msg.len = 2; msg.payload[0] = 1; msg.payload[1] = 5;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 9 &&
              out[2] == 0, "backup absent preset present=0");
        /* Wipe and restore everything. */
        stub_flash_reset();
        flip_app_init();
        CHECK(flip_app_global_eq()->gain_x2[2] == 0 &&
              flip_app_footswitch()->action[2] == FLIP_FS_TUNER,
              "restore setup wiped to defaults");
        msg.cmd = FLIP_CMD_RESTORE;
        msg.payload[0] = 4; msg.payload[1] = 5; /* v2 begin */
        for (int k = 0; k < 5; k++) {
            msg.payload[2 + 6 * k] = kinds[k];
            msg.payload[3 + 6 * k] = 1;
            memcpy(msg.payload + 4 + 6 * k, &crcs[k], 4);
        }
        msg.len = 2 + 6 * 5;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 2 &&
              rc == FLIP_CMD_RESPONSE, "restore v2 begin");
        bool restore_ok = true;
        for (int k = 0; k < 5; k++) {
            for (int c = 0; c < 6; c++) {
                msg.payload[0] = 1; msg.payload[1] = kinds[k];
                msg.payload[2] = (uint8_t)c;
                memcpy(msg.payload + 3, backup_buf[k] + c * 128, 128);
                msg.len = 131;
                if (flip_app_editor_handle(&msg, &rc, out,
                                           sizeof(out)) != 4)
                    restore_ok = false;
            }
            msg.payload[0] = 2; msg.payload[1] = kinds[k]; msg.len = 2;
            if (flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) != 3 ||
                out[2] != 0)
                restore_ok = false;
        }
        msg.payload[0] = 3; msg.len = 1;
        CHECK(restore_ok &&
              flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 2 &&
              out[1] == 5, "restore commits 5 records");
        flip_app_load_preset(0);
        bool roundtrip = flip_app_current_preset()->fx.drive == 33 &&
              flip_app_global_eq()->gain_x2[2] == 12 &&
              flip_app_setlist()->count == 3 &&
              flip_app_setlist()->entries[0] == 79 &&
              flip_app_footswitch()->action[2] == FLIP_FS_MUTE;
        flip_app_load_preset(79);
        CHECK(roundtrip &&
              flip_app_current_preset()->fx.drive == 44,
              "restore v2 round-trip incl P80 matches backup");
        /* Legacy v1 backup numbering still maps globals, and a
         * v1 restore of kind 40 lands in EQ, never in P41. */
        msg.cmd = FLIP_CMD_BACKUP; msg.len = 2;
        msg.payload[0] = 0; msg.payload[1] = 1;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 11 &&
              out[1] == 1 && out[2] == 43 && (out[10] & 0x07) == 0x07,
              "backup v1 manifest on request");
        msg.len = 3; msg.payload[0] = 1; msg.payload[1] = 40;
        msg.payload[2] = 1;
        uint32_t legacy_crc = 0;
        if (flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 9)
            memcpy(&legacy_crc, out + 3, 4);
        CHECK(legacy_crc == crcs[2],
              "backup v1 kind 40 is global EQ");
        flip_global_eq_t flat = { .enabled = false,
                                  .gain_x2 = { 0, 0, 0, 0, 0 } };
        flip_app_set_global_eq(&flat, true);
        msg.cmd = FLIP_CMD_RESTORE;
        msg.payload[0] = 0; msg.payload[1] = 1;
        msg.payload[2] = (uint8_t)(40 | (1u << 6));
        memcpy(msg.payload + 3, &crcs[2], 4);
        msg.len = 7;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 40;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, backup_buf[2] + c * 128, 128);
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 40; msg.len = 2;
        bool legacy_ok =
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 3 &&
            out[2] == 0 && flip_app_global_eq()->gain_x2[2] == 12;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        flip_app_load_preset(40);
        CHECK(legacy_ok &&
              strcmp(flip_app_current_preset()->name, "CLOUD CHORUS") == 0,
              "restore v1 kind 40 -> EQ, P41 factory untouched");
        /* Full 84-record v2 manifest in two proto-sized batches. */
        msg.payload[0] = 4; msg.payload[1] = 42;
        for (int k = 0; k < 42; k++) {
            msg.payload[2 + 6 * k] = (uint8_t)k;
            msg.payload[3 + 6 * k] = 0;
            memset(msg.payload + 4 + 6 * k, 0, 4);
        }
        msg.len = 2 + 6 * 42;
        bool batch_ok =
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 2 &&
            out[1] == 42;
        msg.payload[0] = 5; msg.payload[1] = 42;
        for (int k = 0; k < 42; k++) {
            msg.payload[2 + 6 * k] = (uint8_t)(42 + k);
            msg.payload[3 + 6 * k] = 0;
            memset(msg.payload + 4 + 6 * k, 0, 4);
        }
        msg.len = 2 + 6 * 42;
        batch_ok = batch_ok &&
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 2 &&
            out[1] == 84;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(batch_ok, "restore v2 manifest batches to 84 records");
        /* Corrupt chunk: CRC mismatch rejected, nothing written. */
        msg.payload[0] = 0; msg.payload[1] = 1;
        msg.payload[2] = (uint8_t)(0 | (1u << 6));
        memcpy(msg.payload + 3, &crcs[0], 4);
        msg.len = 7;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 0;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, backup_buf[0] + c * 128, 128);
            if (c == 0) msg.payload[10] ^= 0xFF; /* corrupt */
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 0; msg.len = 2;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR, "restore corrupt CRC rejected");
        flip_app_load_preset(0);
        CHECK(flip_app_current_preset()->fx.drive == 33,
              "restore corrupt left preset untouched");
        /* CRC-consistent but invalid record: format rejected. */
        static uint8_t junk[FLIP_PRESET_SERIAL_SIZE];
        memset(junk, 0x5A, sizeof(junk));
        uint32_t junk_crc = flip_crc32(junk, sizeof(junk));
        msg.payload[0] = 0; msg.payload[1] = 1;
        msg.payload[2] = (uint8_t)(0 | (1u << 6));
        memcpy(msg.payload + 3, &junk_crc, 4);
        msg.len = 7;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 0;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, junk + c * 128, 128);
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 0; msg.len = 2;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR, "restore invalid record rejected");
        /* Absent preset restore is a reported skip; chunk with
         * no session errors. */
        msg.payload[0] = 0; msg.payload[1] = 1;
        msg.payload[2] = 5; /* kind 5, present 0 */
        memset(msg.payload + 3, 0, 4);
        msg.len = 7;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.payload[0] = 2; msg.payload[1] = 5; msg.len = 2;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 3 &&
              out[2] == 1, "restore absent preset skipped status 1");
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.payload[0] = 1; msg.payload[1] = 0; msg.payload[2] = 0;
        memset(msg.payload + 3, 0, 128);
        msg.len = 131;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR, "restore chunk without session errors");
        go_home();
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- Backup/restore v3: config + NAM round-trip ---- */
    {
        stub_flash_reset();
        flip_app_init();
        flip_proto_msg_t msg; uint8_t rc, out[160];
        memset(&msg, 0, sizeof(msg));
        /* Distinct looper/drums/KEYS config + NAM capture 2. */
        (void)flip_looper_set_mode(FLIP_LOOP_MODE_LONG);
        flip_looper_set_quant(FLIP_LOOP_QUANT_BAR);
        flip_looper_set_speed(125);
        flip_looper_set_reverse(true);
        CHECK(flip_app_looper_save() == 0, "v3 setup looper saved");
        (void)flip_drum_set_pattern(3);
        flip_drum_set_level(55);
        flip_drum_set_swing(20);
        flip_drum_set_fill(true);
        CHECK(flip_app_drum_save() == 0, "v3 setup drums saved");
        flip_keys_config_t kc;
        flip_keys_config_default(&kc);
        kc.timbre_a = FLIP_KEYS_ORGAN;
        kc.timbre_b = FLIP_KEYS_PAD;
        kc.mode = FLIP_KEYS_SPLIT;
        kc.split_note = 55;
        kc.balance = 33;
        kc.level = 77;
        kc.arp_on = 1;
        kc.arp_mode = FLIP_KEYS_ARP_UPDOWN;
        kc.arp_div = FLIP_KEYS_DIV_1_8;
        kc.arp_gate = 60;
        kc.arp_oct = 2;
        kc.auto_enter = 0;
        flip_app_keys_set_config(&kc);
        CHECK(flip_app_keys_save() == 0, "v3 setup keys saved");
        CHECK(nam_test_upload("V3 CAP", 2, out, sizeof(out)) == 44 &&
              flip_app_nam_lib_active() == 2,
              "v3 setup NAM capture 2 active");
        /* Manifest: config+meta in byte 15 (kinds 80..87:
         * IR 83 absent, rest present), capture-2 parts are
         * kinds 100..105 (bytes 17/18), capture 0 absent. */
        msg.cmd = FLIP_CMD_BACKUP; msg.len = 1; msg.payload[0] = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 21 &&
              out[1] == 3 && out[2] == 124 && out[15] == 0xF7 &&
              out[16] == 0 && out[17] == 0xF0 && out[18] == 0x03,
              "backup v3 manifest: config+meta+NAM parts present");
        static const uint8_t kinds3[10] = {
            84, 85, 86, 87, 100, 101, 102, 103, 104, 105
        };
        static uint8_t backup3[10][FLIP_PRESET_SERIAL_SIZE];
        uint32_t crcs3[10];
        bool fetch_ok = true;
        for (int k = 0; k < 10; k++) {
            msg.len = 2; msg.payload[0] = 1;
            msg.payload[1] = kinds3[k];
            if (flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) != 9 ||
                out[2] != 1)
                fetch_ok = false;
            memcpy(&crcs3[k], out + 3, 4);
            for (int c = 0; c < 6; c++) {
                msg.len = 3; msg.payload[0] = 2;
                msg.payload[1] = kinds3[k];
                msg.payload[2] = (uint8_t)c;
                if (flip_app_editor_handle(&msg, &rc, out,
                                           sizeof(out)) != 132)
                    fetch_ok = false;
                memcpy(backup3[k] + c * 128, out + 4, 128);
            }
            if (flip_crc32(backup3[k], FLIP_PRESET_SERIAL_SIZE) !=
                crcs3[k])
                fetch_ok = false;
        }
        /* Explicit version byte 3 on info agrees. */
        msg.len = 3; msg.payload[0] = 1; msg.payload[1] = 87;
        msg.payload[2] = 3;
        uint32_t meta_crc = 0;
        if (flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 9)
            memcpy(&meta_crc, out + 3, 4);
        CHECK(fetch_ok && meta_crc == crcs3[3],
              "backup v3 info+chunks CRC match (config+NAM)");
        /* Wipe: config backs up as live state, NAM absent. */
        stub_flash_reset();
        flip_app_init();
        bool wiped = flip_looper_mode() != FLIP_LOOP_MODE_LONG &&
                     flip_drum_pattern() != 3 &&
                     flip_keys_config()->timbre_a != FLIP_KEYS_ORGAN &&
                     !flip_app_nam_status()->loaded;
        msg.cmd = FLIP_CMD_BACKUP; msg.len = 2;
        msg.payload[0] = 1; msg.payload[1] = 84;
        wiped = wiped &&
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 9 &&
            out[2] == 1;
        msg.payload[1] = 87;
        wiped = wiped &&
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 9 &&
            out[2] == 0;
        msg.payload[1] = 100;
        wiped = wiped &&
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 9 &&
            out[2] == 0;
        CHECK(wiped,
              "v3 wiped: config live-present, NAM meta/part absent");
        /* Kind 84 does not exist in v2 numbering. */
        msg.len = 3; msg.payload[0] = 1; msg.payload[1] = 84;
        msg.payload[2] = 2;
        CHECK(flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR,
              "backup v2 info kind 84 errors");
        /* Restore v3: begin sub-op 6 + append sub-op 7. */
        msg.cmd = FLIP_CMD_RESTORE;
        msg.payload[0] = 6; msg.payload[1] = 5;
        for (int k = 0; k < 5; k++) {
            msg.payload[2 + 6 * k] = kinds3[k];
            msg.payload[3 + 6 * k] = 1;
            memcpy(msg.payload + 4 + 6 * k, &crcs3[k], 4);
        }
        msg.len = 2 + 6 * 5;
        bool restore3 =
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 2 &&
            out[1] == 5;
        msg.payload[0] = 7; msg.payload[1] = 5;
        for (int k = 0; k < 5; k++) {
            msg.payload[2 + 6 * k] = kinds3[5 + k];
            msg.payload[3 + 6 * k] = 1;
            memcpy(msg.payload + 4 + 6 * k, &crcs3[5 + k], 4);
        }
        msg.len = 2 + 6 * 5;
        restore3 = restore3 &&
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 2 &&
            out[1] == 10;
        for (int k = 0; k < 10; k++) {
            for (int c = 0; c < 6; c++) {
                msg.payload[0] = 1; msg.payload[1] = kinds3[k];
                msg.payload[2] = (uint8_t)c;
                memcpy(msg.payload + 3, backup3[k] + c * 128, 128);
                msg.len = 131;
                if (flip_app_editor_handle(&msg, &rc, out,
                                           sizeof(out)) != 4)
                    restore3 = false;
            }
            msg.payload[0] = 2; msg.payload[1] = kinds3[k];
            msg.len = 2;
            if (flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) != 3 ||
                out[2] != 0)
                restore3 = false;
        }
        msg.payload[0] = 3; msg.len = 1;
        restore3 = restore3 &&
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 2 &&
            out[1] == 10;
        CHECK(restore3, "restore v3 begin/append commits 10 records");
        CHECK(flip_looper_mode() == FLIP_LOOP_MODE_LONG &&
              flip_looper_quant() == FLIP_LOOP_QUANT_BAR &&
              flip_looper_speed() == 125 && flip_looper_reverse() &&
              flip_drum_pattern() == 3 && flip_drum_level() == 55 &&
              flip_drum_swing() == 20 && flip_drum_fill() &&
              flip_keys_config()->timbre_a == FLIP_KEYS_ORGAN &&
              flip_keys_config()->mode == FLIP_KEYS_SPLIT &&
              flip_keys_config()->split_note == 55 &&
              flip_keys_config()->level == 77 &&
              flip_keys_config()->arp_on == 1 &&
              flip_keys_config()->auto_enter == 0,
              "restore v3 reloads looper/drums/keys config");
        CHECK(flip_app_nam_lib_active() == 2 &&
              flip_app_nam_status()->loaded &&
              !flip_app_nam_status()->dedicated &&
              !flip_app_nam_status()->inchain &&
              strcmp(flip_app_nam_status()->name, "V3 CAP") == 0,
              "restore v3 reloads active NAM capture, mode off");
        /* Full 124-record v3 manifest in three batches. */
        bool batch3 = true;
        static const uint8_t batch_n[3] = { 42, 42, 40 };
        uint8_t batch_base = 0;
        for (int b = 0; b < 3; b++) {
            msg.payload[0] = b == 0 ? 6 : 7;
            msg.payload[1] = batch_n[b];
            for (int k = 0; k < batch_n[b]; k++) {
                msg.payload[2 + 6 * k] =
                    (uint8_t)(batch_base + k);
                msg.payload[3 + 6 * k] = 0;
                memset(msg.payload + 4 + 6 * k, 0, 4);
            }
            msg.len = (uint16_t)(2 + 6 * batch_n[b]);
            batch_base = (uint8_t)(batch_base + batch_n[b]);
            batch3 = batch3 &&
                flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) == 2 &&
                out[1] == batch_base;
        }
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(batch3 && batch_base == 124,
              "restore v3 manifest batches to 124 records");
        /* Append must match the session version. */
        msg.payload[0] = 6; msg.payload[1] = 1;
        msg.payload[2] = 0; msg.payload[3] = 0;
        memset(msg.payload + 4, 0, 4);
        msg.len = 8;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.payload[0] = 5; msg.payload[2] = 1;
        bool append_ok =
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
            rc == FLIP_CMD_ERROR;
        msg.payload[0] = 7;
        append_ok = append_ok &&
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 2 &&
            out[1] == 2;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(append_ok, "restore append version must match session");
        /* Absent NAM part/meta restore is a skip, never a
         * clear of the stored capture or active selection. */
        msg.payload[0] = 6; msg.payload[1] = 2;
        msg.payload[2] = 88; msg.payload[3] = 0;
        memset(msg.payload + 4, 0, 4);
        msg.payload[8] = 87; msg.payload[9] = 0;
        memset(msg.payload + 10, 0, 4);
        msg.len = 14;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.payload[0] = 2; msg.payload[1] = 88; msg.len = 2;
        bool skip_ok =
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 3 &&
            out[2] == 1;
        msg.payload[1] = 87;
        skip_ok = skip_ok &&
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 3 &&
            out[2] == 1;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(skip_ok && flip_app_nam_lib_active() == 2 &&
              flip_app_nam_status()->loaded,
              "restore absent NAM part/meta skipped, capture kept");
        /* Sounding mode survives a NAM part re-commit. */
        CHECK(nam_test_set(6, 0, out, sizeof(out)) == 44 &&
              flip_app_nam_status()->inchain,
              "v3 NAM in-chain on before part restore");
        msg.cmd = FLIP_CMD_RESTORE;
        msg.payload[0] = 6; msg.payload[1] = 1;
        msg.payload[2] = 105; msg.payload[3] = 1;
        memcpy(msg.payload + 4, &crcs3[9], 4);
        msg.len = 8;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 105;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, backup3[9] + c * 128, 128);
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 105; msg.len = 2;
        bool mode_ok =
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 3 &&
            out[2] == 0 && flip_app_nam_status()->inchain &&
            strcmp(flip_app_nam_status()->name, "V3 CAP") == 0;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(mode_ok,
              "restore NAM part reloads capture, in-chain kept");
        /* Corrupt NAM part (wrong chunk index, manifest CRC
         * consistent) is rejected before any write. */
        static uint8_t junk3[FLIP_PRESET_SERIAL_SIZE];
        memcpy(junk3, backup3[4], sizeof(junk3));
        junk3[5] ^= 0xFF; /* chunk index byte */
        uint32_t junk3_crc = flip_crc32(junk3, sizeof(junk3));
        msg.payload[0] = 6; msg.payload[1] = 1;
        msg.payload[2] = 100; msg.payload[3] = 1;
        memcpy(msg.payload + 4, &junk3_crc, 4);
        msg.len = 8;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 100;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, junk3 + c * 128, 128);
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 100; msg.len = 2;
        bool corrupt_ok =
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
            rc == FLIP_CMD_ERROR;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.cmd = FLIP_CMD_BACKUP; msg.len = 2;
        msg.payload[0] = 1; msg.payload[1] = 100;
        uint32_t after_crc = 0;
        if (flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 9)
            memcpy(&after_crc, out + 3, 4);
        CHECK(corrupt_ok && after_crc == crcs3[4] &&
              flip_app_nam_status()->loaded &&
              flip_app_nam_status()->inchain,
              "restore corrupt NAM part rejected, bank/model kept");
        /* Corrupt config/meta ranges rejected the same way:
         * KEYS level 200 (internal CRC fixed) and NAM meta
         * active 9 (internal CRC fixed). */
        memcpy(junk3, backup3[2], sizeof(junk3));
        junk3[10] = 200;
        junk3_crc = flip_crc32(junk3, 17);
        for (int i = 0; i < 4; i++)
            junk3[17 + i] = (uint8_t)(junk3_crc >> (8 * i));
        junk3_crc = flip_crc32(junk3, sizeof(junk3));
        msg.cmd = FLIP_CMD_RESTORE;
        msg.payload[0] = 6; msg.payload[1] = 1;
        msg.payload[2] = 86; msg.payload[3] = 1;
        memcpy(msg.payload + 4, &junk3_crc, 4);
        msg.len = 8;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 86;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, junk3 + c * 128, 128);
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 86; msg.len = 2;
        corrupt_ok =
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
            rc == FLIP_CMD_ERROR &&
            flip_keys_config()->level == 77;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        memcpy(junk3, backup3[3], sizeof(junk3));
        junk3[5] = 9; /* active out of range */
        junk3_crc = flip_nam_crc32(junk3, 8);
        for (int i = 0; i < 4; i++)
            junk3[8 + i] = (uint8_t)(junk3_crc >> (8 * i));
        junk3_crc = flip_crc32(junk3, sizeof(junk3));
        msg.payload[0] = 6; msg.payload[1] = 1;
        msg.payload[2] = 87; msg.payload[3] = 1;
        memcpy(msg.payload + 4, &junk3_crc, 4);
        msg.len = 8;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 87;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, junk3 + c * 128, 128);
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 87; msg.len = 2;
        corrupt_ok = corrupt_ok &&
            flip_app_editor_handle(&msg, &rc, out, sizeof(out)) == 1 &&
            rc == FLIP_CMD_ERROR &&
            flip_app_nam_lib_active() == 2;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(corrupt_ok,
              "restore corrupt keys/meta ranges rejected");
        (void)nam_test_set(0, 0, out, sizeof(out));
        go_home();
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- Scenes A-D + IR persistence + editor SET_PRESET ---- */
    {
        stub_flash_reset();
        flip_app_init();
        flip_proto_msg_t msg; uint8_t rc, out[160];
        memset(&msg, 0, sizeof(msg));
        /* Factory preset (set v2): A base, B rhythm / C lead /
         * D contrast shipped enabled. */
        CHECK(flip_app_scene_active() == 0 &&
              flip_app_scene_enabled(0) &&
              flip_app_scene_enabled(1) &&
              flip_app_scene_enabled(2) &&
              flip_app_scene_enabled(3) &&
              flip_app_scene_params(1)->drive == 7 &&
              flip_app_scene_params(2)->drive == 41 &&
              flip_app_current_preset()->fx.drive == 25 &&
              !flip_app_preset_dirty(),
              "factory scenes A-D shipped (B rhythm, C lead)");
        CHECK(flip_app_scene_select(4) == -1 &&
              flip_app_scene_capture(9) == -1 &&
              flip_app_scene_params(4) == NULL &&
              !flip_app_scene_enabled(4),
              "scene API rejects out-of-range scenes");
        /* Selecting shipped B applies rhythm, dirties nothing;
         * edits then belong to B. */
        CHECK(flip_app_scene_select(1) == 0 &&
              flip_app_scene_active() == 1 &&
              flip_app_current_preset()->fx.drive == 7 &&
              !flip_app_preset_dirty(),
              "scene B select applies factory rhythm, clean");
        flip_app_edit_param(+41); /* DRIVE selected at boot: 7->48 */
        CHECK(flip_app_scene_select(0) == 0 &&
              flip_app_current_preset()->fx.drive == 25 &&
              flip_fx.params.drive == 25,
              "scene A restores base params into preset + DSP");
        CHECK(flip_app_scene_select(1) == 0 &&
              flip_app_current_preset()->fx.drive == 48,
              "scene B edit survives switching away and back");
        /* Capture live (B, drive 48) into C without switching,
         * then diverge C; D is the factory contrast. */
        CHECK(flip_app_scene_capture(2) == 0 &&
              flip_app_scene_active() == 1 &&
              flip_app_scene_params(2)->drive == 48,
              "scene capture snapshots live into C, no switch");
        (void)flip_app_scene_select(2);
        flip_app_edit_param(-16); /* C drive 48 -> 32 */
        CHECK(flip_app_scene_select(3) == 0 &&
              flip_app_current_preset()->fx.drive == 5 &&
              flip_app_scene_select(0) == 0 &&
              flip_app_current_preset()->fx.drive == 25,
              "scene D factory contrast, A still the base");
        /* Delay tail keeps ringing across a scene switch. */
        msg.cmd = FLIP_CMD_SET_PARAM; msg.len = 6;
        msg.payload[0] = FLIP_PID_DELAY_MIX; msg.payload[1] = 0;
        msg.payload[2] = 90;
        msg.payload[3] = msg.payload[4] = msg.payload[5] = 0;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        static int16_t inb[FLIP_BLOCK_SIZE], olb[FLIP_BLOCK_SIZE],
                       orb[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) inb[i] = 12000;
        for (int b = 0; b < 30; b++)
            flip_app_process_block(inb, inb, olb, orb,
                                   FLIP_BLOCK_SIZE);
        memset(inb, 0, sizeof(inb));
        (void)flip_app_scene_select(1); /* switch mid-tail */
        int tail_peak = 0;
        for (int b = 0; b < 40; b++) {
            flip_app_process_block(inb, inb, olb, orb,
                                   FLIP_BLOCK_SIZE);
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                int v = olb[i] < 0 ? -olb[i] : olb[i];
                if (v > tail_peak) tail_peak = v;
            }
        }
        CHECK(tail_peak > 0, "delay tail survives scene switch");
        /* Save + reboot: snapshots persist, load starts on A
         * clean, switching enabled scenes dirties nothing. */
        CHECK(flip_app_save_preset() == 0, "scene preset saves");
        flip_app_init();
        CHECK(flip_app_scene_active() == 0 &&
              !flip_app_preset_dirty() &&
              flip_app_current_preset()->fx.drive == 25 &&
              flip_app_scene_enabled(1) &&
              flip_app_scene_enabled(2) &&
              flip_app_scene_enabled(3) &&
              flip_app_scene_params(1)->drive == 48 &&
              flip_app_scene_params(2)->drive == 32 &&
              flip_app_scene_params(3)->drive == 5,
              "scenes A-D persist across reboot, load on A");
        (void)flip_app_scene_select(2);
        CHECK(!flip_app_preset_dirty() &&
              flip_app_current_preset()->fx.drive == 32,
              "switching enabled scenes does not dirty");
        msg.cmd = FLIP_CMD_GET_PRESET; msg.len = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out,
                                     sizeof(out)) == 25 &&
              out[20] == 2 && out[21] == 0x0F,
              "GET_PRESET reports active scene + enabled mask");
        /* Footswitch SCENE_C/D (appended action IDs). */
        flip_footswitch_t fscfg = *flip_app_footswitch();
        fscfg.action[0] = FLIP_FS_SCENE_C;
        fscfg.action[1] = FLIP_FS_SCENE_D;
        CHECK(flip_app_footswitch_set(&fscfg, true) == 0 &&
              strcmp(flip_app_footswitch_action_name(
                         FLIP_FS_SCENE_C), "SCENE C") == 0 &&
              strcmp(flip_app_footswitch_action_name(
                         FLIP_FS_SCENE_D), "SCENE D") == 0,
              "footswitch SCENE_C/D assignable");
        flip_app_midi_cc(21, 127); /* B switch -> scene D */
        CHECK(flip_app_scene_active() == 3,
              "footswitch scene D applies");
        flip_app_midi_cc(20, 127); /* A switch -> scene C */
        CHECK(flip_app_scene_active() == 2,
              "footswitch scene C applies");

        /* IR persistence: chunked upload of a full 256-tap IR,
         * commit persists to spare slot 123, reboot reloads. */
        stub_flash_reset();
        flip_app_init();
        CHECK(flip_app_ir_len() == 0, "no IR on fresh flash");
        static int16_t big_ir[FLIP_IR_MAX_TAPS];
        for (int i = 0; i < FLIP_IR_MAX_TAPS; i++)
            big_ir[i] = (int16_t)(16000 >> (i / 16));
        bool ir_chunks_ok = true;
        for (int chunk = 0; chunk < FLIP_IR_MAX_TAPS / 32; chunk++) {
            msg.cmd = FLIP_CMD_IR_CHUNK; msg.len = 3 + 64;
            msg.payload[0] = (uint8_t)(chunk * 32);
            msg.payload[1] = 0; msg.payload[2] = 32;
            memcpy(msg.payload + 3, big_ir + chunk * 32, 64);
            if (flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) != 2)
                ir_chunks_ok = false;
        }
        msg.cmd = FLIP_CMD_IR_COMMIT; msg.len = 2;
        msg.payload[0] = (uint8_t)FLIP_IR_MAX_TAPS;
        msg.payload[1] = (uint8_t)(FLIP_IR_MAX_TAPS >> 8);
        CHECK(ir_chunks_ok &&
              flip_app_editor_handle(&msg, &rc, out,
                                     sizeof(out)) == 3 &&
              (out[0] | (out[1] << 8)) == FLIP_IR_MAX_TAPS && out[2] == 1 &&
              flip_app_ir_len() == FLIP_IR_MAX_TAPS,
              "256-tap IR chunked commit persists");
        flip_app_init(); /* reboot */
        CHECK(flip_app_ir_len() == FLIP_IR_MAX_TAPS &&
              flip_fx.ir_taps[0] != 0,
              "persisted IR reloads at boot");
        /* Silent staged IR rejected, old IR kept sounding. */
        msg.cmd = FLIP_CMD_IR_CHUNK; msg.len = 3 + 8;
        msg.payload[0] = 0; msg.payload[1] = 0; msg.payload[2] = 4;
        memset(msg.payload + 3, 0, 8);
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.cmd = FLIP_CMD_IR_COMMIT; msg.len = 2;
        msg.payload[0] = 4; msg.payload[1] = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out,
                                     sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR &&
              flip_app_ir_len() == FLIP_IR_MAX_TAPS,
              "silent IR commit rejected, old IR kept");
        /* Power-cut IR commits: old (256) or new (4), never torn;
         * a failed commit keeps the old IR live for a retry. */
        static const int16_t small_ir[4] = { 9000, 4500, 2000, 900 };
        static const uint32_t ir_cuts[] = { 0, 16, 128, 512, 784 };
        bool ir_atomic = true;
        for (size_t ci = 0;
             ci < sizeof(ir_cuts) / sizeof(ir_cuts[0]); ci++) {
            msg.cmd = FLIP_CMD_IR_CHUNK; msg.len = 3 + 8;
            msg.payload[0] = 0; msg.payload[1] = 0;
            msg.payload[2] = 4;
            memcpy(msg.payload + 3, small_ir, 8);
            (void)flip_app_editor_handle(&msg, &rc, out,
                                         sizeof(out));
            flip_bank_inject_fault(flip_app_bank(), ir_cuts[ci]);
            msg.cmd = FLIP_CMD_IR_COMMIT; msg.len = 2;
            msg.payload[0] = 4; msg.payload[1] = 0;
            int r = flip_app_editor_handle(&msg, &rc, out,
                                           sizeof(out));
            if (rc == FLIP_CMD_ERROR &&
                flip_app_ir_len() != FLIP_IR_MAX_TAPS)
                ir_atomic = false; /* old IR must keep sounding */
            (void)r;
            flip_app_init(); /* reboot on the cut flash */
            uint16_t len = flip_app_ir_len();
            if (len != FLIP_IR_MAX_TAPS && len != 4)
                ir_atomic = false;
            if (len == 4) { /* restore the 256-tap IR cleanly */
                for (int chunk = 0; chunk < FLIP_IR_MAX_TAPS / 32; chunk++) {
                    msg.cmd = FLIP_CMD_IR_CHUNK; msg.len = 3 + 64;
                    msg.payload[0] = (uint8_t)(chunk * 32);
                    msg.payload[1] = 0; msg.payload[2] = 32;
                    memcpy(msg.payload + 3, big_ir + chunk * 32,
                           64);
                    (void)flip_app_editor_handle(&msg, &rc, out,
                                                 sizeof(out));
                }
                msg.cmd = FLIP_CMD_IR_COMMIT; msg.len = 2;
                msg.payload[0] = (uint8_t)FLIP_IR_MAX_TAPS;
                msg.payload[1] = (uint8_t)(FLIP_IR_MAX_TAPS >> 8);
                if (flip_app_editor_handle(&msg, &rc, out,
                                           sizeof(out)) != 3)
                    ir_atomic = false;
            }
        }
        CHECK(ir_atomic,
              "power-cut IR commits: old or new, bank usable");
        /* Backup kind 83 carries the IR record; restore reloads. */
        msg.cmd = FLIP_CMD_BACKUP; msg.len = 1; msg.payload[0] = 0;
        bool ir_backup = flip_app_editor_handle(
                             &msg, &rc, out, sizeof(out)) == 21 &&
                         out[1] == 3 && out[2] == 124 &&
                         (out[15] & 0x08) != 0;
        static uint8_t ir_record[FLIP_PRESET_SERIAL_SIZE];
        uint32_t ir_crc = 0;
        msg.len = 2; msg.payload[0] = 1; msg.payload[1] = 83;
        ir_backup = ir_backup &&
            flip_app_editor_handle(&msg, &rc, out,
                                   sizeof(out)) == 9 && out[2] == 1;
        memcpy(&ir_crc, out + 3, 4);
        for (int c = 0; c < 6; c++) {
            msg.len = 3; msg.payload[0] = 2; msg.payload[1] = 83;
            msg.payload[2] = (uint8_t)c;
            if (flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) != 132)
                ir_backup = false;
            memcpy(ir_record + c * 128, out + 4, 128);
        }
        stub_flash_reset();
        flip_app_init();
        ir_backup = ir_backup && flip_app_ir_len() == 0;
        msg.cmd = FLIP_CMD_RESTORE;
        msg.payload[0] = 4; msg.payload[1] = 1;
        msg.payload[2] = 83; msg.payload[3] = 1;
        memcpy(msg.payload + 4, &ir_crc, 4);
        msg.len = 8;
        ir_backup = ir_backup &&
            flip_app_editor_handle(&msg, &rc, out,
                                   sizeof(out)) == 2;
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 83;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, ir_record + c * 128, 128);
            msg.len = 131;
            if (flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) != 4)
                ir_backup = false;
        }
        msg.payload[0] = 2; msg.payload[1] = 83; msg.len = 2;
        ir_backup = ir_backup &&
            flip_app_editor_handle(&msg, &rc, out,
                                   sizeof(out)) == 3 &&
            out[2] == 0 &&
            flip_app_ir_len() == FLIP_IR_MAX_TAPS;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(ir_backup, "backup/restore kind 83 round-trips IR");
        /* Clear: commit total 0 persists a tombstone. */
        msg.cmd = FLIP_CMD_IR_COMMIT; msg.len = 2;
        msg.payload[0] = 0; msg.payload[1] = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out,
                                     sizeof(out)) == 3 &&
              out[0] == 0 && out[2] == 1 && flip_app_ir_len() == 0,
              "IR clear commit persists tombstone");
        flip_app_init();
        CHECK(flip_app_ir_len() == 0, "cleared IR stays cleared");
        /* Corrupt IR record (valid journal, bad record CRC):
         * boot falls back to no IR, never a torn load. */
        msg.cmd = FLIP_CMD_IR_CHUNK; msg.len = 3 + 8;
        msg.payload[0] = 0; msg.payload[1] = 0; msg.payload[2] = 4;
        memcpy(msg.payload + 3, small_ir, 8);
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.cmd = FLIP_CMD_IR_COMMIT; msg.len = 2;
        msg.payload[0] = 4; msg.payload[1] = 0;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        static uint8_t raw[FLIP_PRESET_SERIAL_SIZE];
        bool corrupt_ok =
            flip_bank_read(flip_app_bank(), 123, raw,
                           sizeof(raw)) == FLIP_PRESET_SERIAL_SIZE;
        raw[16] ^= 0xFF; /* flip a tap: record CRC now wrong */
        corrupt_ok = corrupt_ok &&
            flip_bank_write(flip_app_bank(), 123, raw,
                            sizeof(raw)) == 0;
        flip_app_init();
        CHECK(corrupt_ok && flip_app_ir_len() == 0,
              "corrupt IR record CRC: boot with no IR");

        /* SET_PRESET: chunked whole-record write to slot 5. */
        stub_flash_reset();
        flip_app_init();
        flip_preset_data_t pd;
        memset(&pd, 0, sizeof(pd));
        memcpy(pd.name, "EDITOR1", 8);
        pd.fx = flip_app_current_preset()->fx;
        pd.fx.drive = 71; pd.fx.master = 55;
        pd.fx_b = pd.fx; pd.fx_b.drive = 73;
        for (int i = 0; i < FLIP_SCENE_COUNT; i++)
            pd.scenes[i] = pd.fx;
        pd.scenes[1].drive = 72;
        pd.scene_enabled[0] = 1; pd.scene_enabled[1] = 1;
        static uint8_t record[FLIP_PRESET_SERIAL_SIZE];
        bool sp_ok = flip_preset_serialize(
                         &pd, record, sizeof(record)) ==
                     FLIP_PRESET_SERIAL_SIZE;
        uint32_t record_crc = flip_crc32(record, sizeof(record));
        msg.cmd = FLIP_CMD_SET_PRESET;
        msg.payload[0] = 0; msg.payload[1] = 5;
        memcpy(msg.payload + 2, &record_crc, 4);
        msg.len = 6;
        sp_ok = sp_ok &&
            flip_app_editor_handle(&msg, &rc, out,
                                   sizeof(out)) == 2 &&
            rc == FLIP_CMD_RESPONSE;
        static const uint8_t order[6] = { 5, 3, 0, 4, 1, 2 };
        for (int k = 0; k < 6; k++) {
            msg.payload[0] = 1; msg.payload[1] = 5;
            msg.payload[2] = order[k];
            memcpy(msg.payload + 3, record + order[k] * 128, 128);
            msg.len = 131;
            if (flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) != 4)
                sp_ok = false;
        }
        msg.payload[0] = 2; msg.payload[1] = 5; msg.len = 2;
        sp_ok = sp_ok &&
            flip_app_editor_handle(&msg, &rc, out,
                                   sizeof(out)) == 3 &&
            out[2] == 0 && flip_preset_slot == 0 &&
            flip_app_current_preset()->fx.drive == 25;
        CHECK(sp_ok, "SET_PRESET chunked commit, live untouched");
        flip_app_load_preset(5);
        CHECK(strcmp(flip_app_current_preset()->name,
                     "EDITOR1") == 0 &&
              flip_app_current_preset()->fx.drive == 71 &&
              flip_app_scene_params(1)->drive == 72 &&
              flip_app_scene_enabled(1),
              "SET_PRESET record loads with scenes");
        flip_app_init(); /* reboot: slot 5 record persists */
        flip_app_load_preset(5);
        CHECK(flip_app_current_preset()->fx.drive == 71,
              "SET_PRESET survives reboot");
        /* Writing the resident slot reloads it clean at once;
         * side B (drive 73) survives the following save. */
        pd.fx.drive = 74; pd.scenes[0].drive = 74;
        sp_ok = flip_preset_serialize(&pd, record,
                                      sizeof(record)) ==
                FLIP_PRESET_SERIAL_SIZE;
        record_crc = flip_crc32(record, sizeof(record));
        flip_app_edit_param(+9); /* unsaved edit, discarded below */
        msg.cmd = FLIP_CMD_SET_PRESET;
        msg.payload[0] = 0; msg.payload[1] = 5;
        memcpy(msg.payload + 2, &record_crc, 4);
        msg.len = 6;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 5;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, record + c * 128, 128);
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out,
                                         sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 5; msg.len = 2;
        sp_ok = sp_ok &&
            flip_app_editor_handle(&msg, &rc, out,
                                   sizeof(out)) == 3 &&
            flip_app_current_preset()->fx.drive == 74 &&
            !flip_app_preset_dirty();
        CHECK(sp_ok, "SET_PRESET resident slot reloads, edit dropped");
        CHECK(flip_app_save_preset() == 0, "save after SET_PRESET");
        sp_ok = flip_bank_read(flip_app_bank(), 5, raw,
                               sizeof(raw)) ==
                    FLIP_PRESET_SERIAL_SIZE &&
                flip_preset_deserialize(&pd, raw, sizeof(raw)) == 0 &&
                pd.fx_b.drive == 73 && pd.scenes[1].drive == 72;
        CHECK(sp_ok, "side B + scenes preserved across save");
        /* Rejections: spare slot, bad CRC, corrupt schema with
         * matching CRC, incomplete chunks, chunk after abort.
         * None of them writes. */
        msg.cmd = FLIP_CMD_SET_PRESET;
        msg.payload[0] = 0; msg.payload[1] = 80; /* spare/IR zone */
        memcpy(msg.payload + 2, &record_crc, 4);
        msg.len = 6;
        bool rej = flip_app_editor_handle(&msg, &rc, out,
                                          sizeof(out)) == 1 &&
                   rc == FLIP_CMD_ERROR;
        msg.payload[1] = 6;
        uint32_t bad_crc = record_crc ^ 0xFFu;
        memcpy(msg.payload + 2, &bad_crc, 4);
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 6;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, record + c * 128, 128);
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out,
                                         sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 6; msg.len = 2;
        rej = rej && flip_app_editor_handle(&msg, &rc, out,
                                            sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR;
        record[20] ^= 0xFF; /* corrupt schema, CRC recomputed */
        uint32_t corrupt_crc = flip_crc32(record, sizeof(record));
        msg.payload[0] = 0; msg.payload[1] = 6;
        memcpy(msg.payload + 2, &corrupt_crc, 4);
        msg.len = 6;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        for (int c = 0; c < 5; c++) { /* one chunk short */
            msg.payload[0] = 1; msg.payload[1] = 6;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, record + c * 128, 128);
            msg.len = 131;
            (void)flip_app_editor_handle(&msg, &rc, out,
                                         sizeof(out));
        }
        msg.payload[0] = 2; msg.payload[1] = 6; msg.len = 2;
        rej = rej && flip_app_editor_handle(&msg, &rc, out,
                                            sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR;
        msg.payload[0] = 1; msg.payload[1] = 6; msg.payload[2] = 5;
        memcpy(msg.payload + 3, record + 5 * 128, 128);
        msg.len = 131;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.payload[0] = 2; msg.payload[1] = 6; msg.len = 2;
        rej = rej && flip_app_editor_handle(&msg, &rc, out,
                                            sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR; /* schema CRC inside record */
        msg.payload[0] = 3; msg.len = 1; /* abort */
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.payload[0] = 1; msg.payload[1] = 6; msg.payload[2] = 0;
        msg.len = 131;
        rej = rej && flip_app_editor_handle(&msg, &rc, out,
                                            sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR;
        flip_app_load_preset(6);
        CHECK(rej &&
              strcmp(flip_app_current_preset()->name,
                     "EDITOR1") != 0,
              "SET_PRESET rejects spare/CRC/schema/partial/abort");
        /* Sessions exclude each other (shared staging buffer). */
        msg.cmd = FLIP_CMD_RESTORE;
        msg.payload[0] = 4; msg.payload[1] = 1;
        msg.payload[2] = 0; msg.payload[3] = 0;
        memset(msg.payload + 4, 0, 4);
        msg.len = 8;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.cmd = FLIP_CMD_SET_PRESET;
        msg.payload[0] = 0; msg.payload[1] = 5;
        memcpy(msg.payload + 2, &record_crc, 4);
        msg.len = 6;
        rej = flip_app_editor_handle(&msg, &rc, out,
                                     sizeof(out)) == 1 &&
              rc == FLIP_CMD_ERROR;
        msg.cmd = FLIP_CMD_RESTORE;
        msg.payload[0] = 3; msg.len = 1;
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        CHECK(rej, "SET_PRESET begin refused during restore");
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- Morph A<->B: interpolation, controls, persistence ---- */
    {
        /* Pure interpolation: endpoints exact, morphable params
         * linear, discrete fields switch at the midpoint. */
        flip_fx_params_t a, b, out;
        memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
        a.enabled = FLIP_FX_DRIVE; b.enabled = FLIP_FX_MOD;
        a.drive = 20; b.drive = 80;
        a.master = 40; b.master = 90;
        a.delay_ms = 200; b.delay_ms = 600;
        a.mod_mix = 10; b.mod_mix = 70;
        a.amp_model = FLIP_AMP_CLEAN; b.amp_model = FLIP_AMP_DOOM;
        a.cab_model = FLIP_CAB_1X12; b.cab_model = FLIP_CAB_4X12;
        a.output_profile = 0; b.output_profile = 2;
        a.dither = true; b.dither = false;
        for (int i = 0; i < 8; i++) { a.order[i] = (uint8_t)i; b.order[i] = (uint8_t)(7 - i); }
        flip_morph_interpolate(&a, &b, 0, &out);
        CHECK(memcmp(&out, &a, sizeof(out)) == 0,
              "morph 0 permille is exact side A");
        flip_morph_interpolate(&a, &b, 1000, &out);
        CHECK(memcmp(&out, &b, sizeof(out)) == 0,
              "morph 1000 permille is exact side B");
        flip_morph_interpolate(&a, &b, 500, &out);
        CHECK(out.drive == 50 && out.master == 65 &&
              out.delay_ms == 400 && out.mod_mix == 40,
              "morph midpoint interpolates morphable params");
        CHECK(out.amp_model == FLIP_AMP_DOOM &&
              out.cab_model == FLIP_CAB_4X12 &&
              out.enabled == FLIP_FX_MOD && !out.dither &&
              out.output_profile == 2 && out.order[0] == 7,
              "morph discrete fields take B at midpoint");
        flip_morph_interpolate(&a, &b, 499, &out);
        CHECK(out.amp_model == FLIP_AMP_CLEAN &&
              out.enabled == FLIP_FX_DRIVE && out.dither &&
              out.drive == 50,
              "morph discrete fields stay A below midpoint");
        flip_morph_interpolate(&a, &b, 250, &out);
        CHECK(out.drive == 35 && out.master == 53,
              "morph quarter point interpolates (rounded)");

        /* Apply rate limit: a full-sweep CC jump must not ask
         * for a DSP re-apply on every 32-frame block (that
         * starved the chip DMA halves), yet must settle exact
         * at the endpoint. */
        {
            flip_morph_t mm;
            flip_morph_init(&mm);
            flip_morph_set_permille(&mm, 1000);
            int applies = 0;
            for (int i = 0; i < 400; i++)
                if (flip_morph_advance(&mm, FLIP_BLOCK_SIZE, 120))
                    applies++;
            CHECK(applies >= 10 && applies <= 40 &&
                  flip_morph_permille(&mm) == 1000 &&
                  mm.applied_q16 == mm.smooth_q16,
                  "morph advance rate-limits applies, settles exact");
        }

        /* set_params dirty-check equivalence: incremental
         * applies (the morph path) must land on exactly the
         * coefficients of a fresh init, for every coefficient
         * group's inputs. */
        {
            static flip_fx_chain_t inc, fresh;
            flip_fx_params_t pp;
            memset(&pp, 0, sizeof(pp));
            pp.enabled = FLIP_FX_ALL;
            pp.input_gain = 50; pp.gate = 20; pp.comp = 20;
            pp.drive = 40; pp.bass = pp.mid = pp.treble = 50;
            pp.eq_low = pp.eq_mid = pp.eq_high = 50;
            pp.delay_ms = 380; pp.delay_fb = 35; pp.delay_mix = 15;
            pp.reverb_mix = 25; pp.reverb_decay = 50; pp.master = 80;
            pp.mod_rate = 35; pp.mod_depth = 50; pp.mod_mix = 40;
            pp.split.mix = 50; pp.split.drive = 40;
            pp.split.gate = 20; pp.split.comp = 20;
            pp.split.drive2 = 40; pp.split.eq_mid = 50;
            pp.split.mod_rate = 35; pp.split.mod_depth = 50;
            for (int i = 0; i < 8; i++) pp.order[i] = (uint8_t)i;
            flip_fx_init(&inc, &pp);
            bool equiv = true;
            /* One field at a time, like a morph sweep step. */
            for (int step = 0; step < 24 && equiv; step++) {
                switch (step) {
                case 0: pp.master = 61; break;
                case 1: pp.drive = 73; break;
                case 2: pp.bass = 38; break;
                case 3: pp.mid = 66; break;
                case 4: pp.treble = 44; break;
                case 5: pp.eq_low = 70; break;
                case 6: pp.eq_mid = 30; break;
                case 7: pp.eq_high = 58; pp.output_profile = 2; break;
                case 8: pp.amp_model = 5; break;
                case 9: pp.cab_model = 7; break;
                case 10: pp.input_gain = 64; pp.gate = 41; break;
                case 11: pp.comp = 57; pp.drive_model = 2; break;
                case 12: pp.mod_rate = 71; pp.mod_depth = 22; break;
                case 13: pp.delay_ms = 512; pp.delay_mix = 33; break;
                case 14: pp.reverb_decay = 81; pp.reverb_model = 3;
                    break;
                case 15: pp.split.amp_model = 9; pp.split.cab_model = 4;
                    break;
                case 16: pp.split.drive = 66;
                    pp.split.drive_model = 1; break;
                case 17: pp.split.gate = 48; pp.split.comp = 39;
                    break;
                case 18: pp.split.drive2 = 55;
                    pp.split.drive2_model = 3; break;
                case 19: pp.split.eq_mid = 68; pp.split.mod_rate = 60;
                    break;
                case 20: pp.cab_model = 0; pp.amp_model = 0; break;
                case 21: pp.bass = 50; pp.master = 80; break;
                case 22: break; /* identical re-apply: no-op */
                default: pp.drive = 40; pp.mod_rate = 35; break;
                }
                flip_fx_set_params(&inc, &pp);
                flip_fx_init(&fresh, &pp);
                equiv = fx_coefs_equal(&inc, &fresh);
            }
            CHECK(equiv,
                  "set_params dirty-check == fresh init coefficients");
        }

        stub_flash_reset();
        flip_app_init();
        static int16_t sil[FLIP_BLOCK_SIZE], ol[FLIP_BLOCK_SIZE],
                       orr[FLIP_BLOCK_SIZE];
        /* Factory B distinct for every preset, morph starts at A. */
        bool factory_b_ok = true;
        for (uint8_t slot = 0; slot < FLIP_USER_PRESET_COUNT; slot++) {
            flip_app_load_preset(slot);
            const flip_fx_params_t *fa = &flip_app_current_preset()->fx;
            const flip_fx_params_t *fb = flip_app_morph_side_b();
            if (memcmp(fa, fb, sizeof(*fa)) == 0 ||
                fa->drive == fb->drive ||
                flip_app_morph_permille() != 0)
                factory_b_ok = false;
        }
        CHECK(factory_b_ok,
              "factory side B distinct on all 80 presets, start at A");

        /* Capture workflow: dial A, capture B, dial new A. */
        flip_app_load_preset(0);
        flip_proto_msg_t msg; uint8_t rc, eout[160];
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_SET_PARAM; msg.len = 6;
        msg.payload[0] = FLIP_PID_DRIVE;
        msg.payload[2] = 33;
        (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        flip_app_morph_capture_b();
        CHECK(flip_app_morph_side_b()->drive == 33 &&
              flip_app_preset_dirty(),
              "capture B copies side A and dirties");
        msg.payload[2] = 77;
        (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        CHECK(flip_app_current_preset()->fx.drive == 77 &&
              flip_app_morph_side_b()->drive == 33,
              "editing after capture changes A only");
        /* Smoothing: one block must not jump to the target. */
        flip_app_morph_set_permille(1000);
        flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() > 0 &&
              flip_app_morph_permille() < 100,
              "morph smoothing: no zipper jump in one block");
        for (int i = 0; i < 400; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() == 1000 &&
              flip_fx.params.drive == 33 &&
              flip_app_current_preset()->fx.drive == 77,
              "morph settles exact at B, stored A untouched");
        flip_app_morph_set_permille(500);
        for (int i = 0; i < 400; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() == 500 &&
              flip_fx.params.drive == 55 &&
              flip_app_morph_live_params()->drive == 55,
              "live DSP hears interpolated drive at midpoint");
        /* Editing while morphed edits A, heard through morph. */
        msg.payload[2] = 87;
        (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        CHECK(flip_fx.params.drive == 60 &&
              flip_app_morph_side_b()->drive == 33,
              "edit while morphed: A edited, B kept, live re-mixed");
        /* Scene select resets morph to A. */
        (void)flip_app_scene_select(1);
        CHECK(flip_app_morph_permille() == 0 &&
              flip_app_morph_mode() == FLIP_MORPH_MANUAL,
              "scene select resets morph to side A");
        (void)flip_app_scene_select(0);

        /* Dedicated morph CC24 (free: switches 20-23, expr 11). */
        bool dirty_before = flip_app_preset_dirty();
        flip_app_midi_cc(24, 127);
        CHECK(flip_app_morph_target_permille() == 1000 &&
              flip_app_preset_dirty() == dirty_before,
              "MIDI CC24 drives morph, never dirties preset");
        flip_app_midi_cc(24, 0);
        CHECK(flip_app_morph_target_permille() == 0,
              "MIDI CC24 heel returns to A");
        /* Expression pedal assigned to morph (sentinel target). */
        CHECK(flip_app_set_expression_assign(FLIP_EXPR_TARGET_MORPH) == 0 &&
              flip_app_expression_assign() == FLIP_EXPR_TARGET_MORPH,
              "expression assign accepts MORPH target");
        uint8_t master_before = flip_app_current_preset()->fx.master;
        flip_app_midi_cc(11, 64);
        CHECK(flip_app_morph_target_permille() > 480 &&
              flip_app_morph_target_permille() < 530 &&
              flip_app_current_preset()->fx.master == master_before,
              "expression CC11 sweeps morph, master untouched");
        CHECK(flip_app_set_expression_assign(FLIP_PID_MASTER) == 0,
              "expression assign back to MASTER");

        /* Footswitch morph actions: ramp / hold / auto / capture. */
        flip_footswitch_t cfg = *flip_app_footswitch();
        cfg.action[0] = FLIP_FS_MORPH_RAMP;
        cfg.action[1] = FLIP_FS_MORPH_AUTO;
        cfg.action[2] = FLIP_FS_MORPH_HOLD;
        cfg.action[3] = FLIP_FS_MORPH_CAPTURE_B;
        memset(cfg.hold_action, 0, sizeof(cfg.hold_action));
        cfg.morph_ramp_ms = 100;
        cfg.morph_auto_bars = 1;
        CHECK(flip_app_footswitch_set(&cfg, true) == 0 &&
              strcmp(flip_app_footswitch_action_name(
                         FLIP_FS_MORPH_RAMP), "MORPH RAMP") == 0 &&
              strcmp(flip_app_footswitch_action_name(
                         FLIP_FS_MORPH_CAPTURE_B), "MORPH CAP B") == 0,
              "footswitch morph actions assignable");
        flip_app_morph_set_permille(0);
        for (int i = 0; i < 400; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        flip_app_midi_cc(20, 127); /* A: ramp to B */
        CHECK(flip_app_morph_mode() == FLIP_MORPH_RAMP,
              "footswitch MORPH RAMP starts ramp");
        for (int i = 0; i < 400; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() == 1000 &&
              flip_app_morph_mode() == FLIP_MORPH_MANUAL,
              "ramp arrives at B and returns to manual");
        flip_app_midi_cc(20, 127); /* ramp back to A */
        for (int i = 0; i < 400; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() == 0,
              "second ramp tap returns to A");
        /* Hold: press ramps, release freezes mid-way. */
        flip_footswitch_t cfg2 = *flip_app_footswitch();
        cfg2.morph_ramp_ms = 10000;
        (void)flip_app_footswitch_set(&cfg2, true);
        flip_app_midi_cc(22, 127); /* C down: hold ramp */
        CHECK(flip_app_morph_mode() == FLIP_MORPH_HOLD,
              "footswitch MORPH HOLD starts on press");
        for (int i = 0; i < 600; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        flip_app_midi_cc(22, 0); /* release: freeze */
        uint32_t frozen = flip_app_morph_target_permille();
        for (int i = 0; i < 400; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_mode() == FLIP_MORPH_MANUAL &&
              frozen > 20 && frozen < 300 &&
              flip_app_morph_permille() == frozen,
              "hold release freezes morph mid-way");
        /* Auto: 1 bar at 120 BPM = 2 s A->B->A cycle. */
        flip_app_morph_set_permille(0);
        for (int i = 0; i < 400; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        flip_app_midi_cc(21, 127); /* B: auto on */
        CHECK(flip_app_morph_mode() == FLIP_MORPH_AUTO,
              "footswitch MORPH AUTO toggles auto on");
        uint32_t peak = 0;
        for (int i = 0; i < 1400; i++) { /* ~1.02 s: rising half */
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
            if (flip_app_morph_permille() > peak)
                peak = flip_app_morph_permille();
        }
        CHECK(peak > 850, "auto-morph reaches B side in half cycle");
        for (int i = 0; i < 1400; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() < 200,
              "auto-morph returns toward A in second half");
        flip_app_midi_cc(21, 127); /* auto off: freeze */
        CHECK(flip_app_morph_mode() == FLIP_MORPH_MANUAL,
              "footswitch MORPH AUTO toggles auto off");
        /* Capture via footswitch D. */
        flip_app_morph_set_permille(0);
        msg.cmd = FLIP_CMD_SET_PARAM; msg.len = 6;
        msg.payload[0] = FLIP_PID_DRIVE; msg.payload[1] = 0;
        msg.payload[2] = 44;
        msg.payload[3] = msg.payload[4] = msg.payload[5] = 0;
        (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        flip_app_midi_cc(23, 127);
        CHECK(flip_app_morph_side_b()->drive == 44,
              "footswitch MORPH CAP B captures side A");

        /* Editor GET/SET_MORPH + GET_PRESET morph appends. */
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_SET_MORPH; msg.len = 3;
        msg.payload[0] = 0; msg.payload[1] = 250 & 0xFF;
        msg.payload[2] = 250 >> 8;
        CHECK(flip_app_editor_handle(&msg, &rc, eout, sizeof(eout)) == 28 &&
              flip_app_morph_target_permille() == 250 &&
              eout[5] == 24,
              "editor SET_MORPH sets permille, reports CC24");
        msg.cmd = FLIP_CMD_GET_MORPH; msg.len = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, eout, sizeof(eout)) == 28 &&
              (eout[2] | (eout[3] << 8)) == 250,
              "editor GET_MORPH reports target");
        msg.cmd = FLIP_CMD_GET_PRESET;
        CHECK(flip_app_editor_handle(&msg, &rc, eout, sizeof(eout)) == 25 &&
              eout[24] == FLIP_MORPH_MANUAL,
              "GET_PRESET appends morph permille + mode");

        /* Persistence: preset fx_b + morph settings (record v3)
         * survive save + reboot; position resets to A. */
        flip_footswitch_t cfg3 = *flip_app_footswitch();
        cfg3.expr_pid = FLIP_EXPR_TARGET_MORPH;
        cfg3.morph_cc = 25;
        cfg3.morph_ramp_ms = 2000;
        cfg3.morph_auto_bars = 2;
        CHECK(flip_app_footswitch_set(&cfg3, true) == 0,
              "morph settings + expr-to-morph save");
        CHECK(flip_app_save_preset() == 0, "preset with side B saves");
        flip_app_morph_set_permille(700);
        flip_app_init(); /* reboot */
        const flip_footswitch_t *fs = flip_app_footswitch();
        CHECK(fs->expr_pid == FLIP_EXPR_TARGET_MORPH &&
              fs->morph_cc == 25 && fs->morph_ramp_ms == 2000 &&
              fs->morph_auto_bars == 2 &&
              flip_app_morph_permille() == 0 &&
              flip_app_morph_side_b()->drive == 44,
              "fx_b + morph settings persist, position resets");
        flip_app_midi_cc(24, 127); /* old CC: now unmapped */
        CHECK(flip_app_morph_target_permille() == 0,
              "moved morph CC: CC24 no longer drives morph");
        flip_app_midi_cc(25, 127);
        CHECK(flip_app_morph_target_permille() == 1000,
              "moved morph CC25 drives morph after reboot");
        /* Backup carries the v3 footswitch record (kind 82). */
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_BACKUP; msg.len = 3;
        msg.payload[0] = 2; msg.payload[1] = 82; msg.payload[2] = 0;
        int blen = flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        CHECK(blen > 24 && eout[3] == 1 &&
              memcmp(eout + 4, "FLFS", 4) == 0 && eout[8] == 4 &&
              eout[4 + 19] == 25,
              "backup footswitch record is v4 with morph CC");

        /* Panel: SCENE encoder morphs, long PUSH captures B,
         * long PARA toggles auto. */
        stub_flash_reset();
        flip_app_init();
        go_home();
        for (int i = 0; i < 16 && flip_app_ui_mode() != UI_SCENE; i++)
            tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_SCENE, "HOME cycle reaches SCENE");
        flip_app_handle_input(0, 25); /* encoder +25% */
        CHECK(flip_app_morph_target_permille() == 250 &&
              flip_app_ui_stub()->morph_pct == 25,
              "SCENE encoder drives morph position");
        flip_app_handle_input(0, -25);
        uint8_t b_drive = flip_app_morph_side_b()->drive;
        flip_app_edit_param(+5); /* A drive 25 -> 30 (DRIVE sel) */
        flip_app_handle_input(FLIP_BTN_PUSH, 0);
        stub_ms += 700;
        flip_app_handle_input(FLIP_BTN_PUSH, 0); /* long: capture */
        flip_app_handle_input(0, 0);
        CHECK(flip_app_morph_side_b()->drive ==
                  flip_app_current_preset()->fx.drive &&
              flip_app_morph_side_b()->drive != b_drive &&
              flip_app_scene_active() == 0,
              "long PUSH on SCENE captures B, scene unchanged");
        flip_app_handle_input(FLIP_BTN_PARA, 0);
        stub_ms += 700;
        flip_app_handle_input(FLIP_BTN_PARA, 0); /* long: auto */
        flip_app_handle_input(0, 0);
        CHECK(flip_app_morph_mode() == FLIP_MORPH_AUTO,
              "long PARA on SCENE toggles auto-morph");
        flip_app_morph_set_auto(false);
        go_home();
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- Morph block 3: per-block mask/amount, scene
     * targets, persistence migration, protocol, panel ---- */
    {
        flip_fx_params_t a, b, out, out2;
        memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
        a.enabled = FLIP_FX_DRIVE | FLIP_FX_AMP;
        b.enabled = FLIP_FX_MOD | FLIP_FX_DELAY;
        a.drive = 20; b.drive = 80;
        a.master = 40; b.master = 90;
        a.input_gain = 50; b.input_gain = 90;
        a.bass = 30; b.bass = 70;         /* AMP block */
        a.eq_low = 30; b.eq_low = 70;     /* EQ -> AMP block */
        a.reverb_mix = 10; b.reverb_mix = 90;
        a.delay_ms = 200; b.delay_ms = 600;
        a.amp_model = FLIP_AMP_CLEAN; b.amp_model = FLIP_AMP_DOOM;
        a.cab_model = FLIP_CAB_1X12; b.cab_model = FLIP_CAB_4X12;
        a.dither = true; b.dither = false;
        for (int i = 0; i < 8; i++) {
            a.order[i] = (uint8_t)i; b.order[i] = (uint8_t)(7 - i);
        }
        flip_morph_config_t cfg;
        flip_morph_config_default(&cfg);
        /* Default + unset configs are the legacy morph. */
        bool legacy = true;
        for (uint32_t pm = 0; pm <= 1000; pm += 125) {
            flip_morph_interpolate(&a, &b, pm, &out);
            flip_morph_interpolate_cfg(&a, &b, pm, &cfg, &out2);
            if (memcmp(&out, &out2, sizeof(out)) != 0) legacy = false;
            flip_morph_config_t unset;
            memset(&unset, 0, sizeof(unset));
            flip_morph_interpolate_cfg(&a, &b, pm, &unset, &out2);
            if (memcmp(&out, &out2, sizeof(out)) != 0) legacy = false;
        }
        CHECK(legacy, "default/unset morph config = legacy morph");
        /* DRIVE masked, AMP 200%, REV 50%, MASTER amount 0. */
        cfg.block_mask &= (uint16_t)~(1u << FLIP_MORPH_BLOCK_DRIVE);
        cfg.amount[FLIP_MORPH_BLOCK_AMP] = 200;
        cfg.amount[FLIP_MORPH_BLOCK_REV] = 50;
        cfg.amount[FLIP_MORPH_BLOCK_MASTER] = 0;
        flip_morph_interpolate_cfg(&a, &b, 500, &cfg, &out);
        CHECK(out.drive == 20 && out.master == 40 &&
              out.input_gain == 50 && out.dither,
              "masked/zero-amount blocks stay on side A");
        CHECK(out.bass == 70 && out.eq_low == 70 &&
              out.amp_model == FLIP_AMP_DOOM,
              "amount 200 reaches B at half sweep (AMP+EQ)");
        CHECK(out.reverb_mix == 30,
              "amount 50 is quarter-way at half sweep");
        CHECK(out.enabled == (FLIP_FX_DRIVE | FLIP_FX_MOD |
                              FLIP_FX_DELAY),
              "enable bits flip per block, masked bit pinned");
        CHECK(out.order[0] == 0,
              "masked reorderable block pins slot order");
        flip_morph_interpolate_cfg(&a, &b, 1000, &cfg, &out);
        CHECK(out.drive == 20 && out.reverb_mix == 50 &&
              out.cab_model == FLIP_CAB_4X12,
              "full sweep: masked A, amount-50 halfway, rest B");
        flip_morph_interpolate_cfg(&a, &b, 0, &cfg, &out);
        CHECK(memcmp(&out, &a, sizeof(out)) == 0,
              "per-block morph at 0 is exact side A");
        cfg.amount[0] = 255; cfg.scene_target_pct[0] = 200;
        cfg.block_mask = 0xFFFF; cfg.scene_target_enabled = 0xFF;
        flip_morph_config_sanitize(&cfg);
        CHECK(cfg.amount[0] == 200 && cfg.scene_target_pct[0] == 100 &&
              cfg.block_mask == FLIP_MORPH_BLOCK_MASK_ALL &&
              cfg.scene_target_enabled == 0x0F,
              "morph config sanitize clamps every field");

        /* App: masked block heard pinned, setters validate. */
        stub_flash_reset();
        flip_app_init();
        static int16_t sil3[FLIP_BLOCK_SIZE], ol3[FLIP_BLOCK_SIZE],
                       or3[FLIP_BLOCK_SIZE];
        uint8_t a_drive = flip_app_current_preset()->fx.drive;
        uint8_t b_dly = flip_app_morph_side_b()->delay_mix;
        CHECK(flip_app_morph_set_block(FLIP_MORPH_BLOCK_DRIVE,
                                       false, 100) == 0 &&
              flip_app_preset_dirty(),
              "morph set_block masks DRIVE, dirties preset");
        CHECK(flip_app_morph_set_block(9, true, 100) == -1 &&
              flip_app_morph_set_block(0, true, 201) == -1 &&
              flip_app_morph_set_scene_target(4, 50, true) == -1 &&
              flip_app_morph_set_scene_target(0, 101, true) == -1,
              "morph setters reject out-of-range input");
        flip_app_morph_set_permille(1000);
        for (int i = 0; i < 400; i++)
            flip_app_process_block(sil3, sil3, ol3, or3,
                                   FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() == 1000 &&
              flip_app_morph_live_params()->drive == a_drive &&
              flip_app_morph_live_params()->delay_mix == b_dly,
              "at B: masked DRIVE pinned to A, DLY reaches B");

        /* Scene targets: select ramps, re-select re-ramps,
         * target 0 ramps home, no target resets (legacy). */
        CHECK(flip_app_morph_set_scene_target(1, 80, true) == 0 &&
              flip_app_morph_set_scene_target(0, 0, true) == 0,
              "scene morph targets set");
        CHECK(flip_app_scene_select(1) == 0 &&
              flip_app_morph_mode() == FLIP_MORPH_RAMP,
              "scene B select ramps morph to its 80% target");
        for (int i = 0; i < 3000; i++)
            flip_app_process_block(sil3, sil3, ol3, or3,
                                   FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() == 800 &&
              flip_app_morph_mode() == FLIP_MORPH_MANUAL,
              "scene target ramp arrives exactly, back to manual");
        flip_app_morph_set_permille(0);
        CHECK(flip_app_scene_select(1) == 0 &&
              flip_app_morph_mode() == FLIP_MORPH_RAMP,
              "re-selecting active scene re-ramps to target");
        for (int i = 0; i < 3000; i++)
            flip_app_process_block(sil3, sil3, ol3, or3,
                                   FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() == 800,
              "re-ramp arrives at scene target again");
        CHECK(flip_app_scene_select(0) == 0 &&
              flip_app_morph_mode() == FLIP_MORPH_RAMP,
              "scene A target 0 ramps morph home");
        for (int i = 0; i < 3000; i++)
            flip_app_process_block(sil3, sil3, ol3, or3,
                                   FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() == 0 &&
              flip_app_morph_mode() == FLIP_MORPH_MANUAL,
              "scene A target ramp arrives at pure A");
        (void)flip_app_morph_set_scene_target(0, 0, false);
        flip_app_morph_set_permille(700);
        CHECK(flip_app_scene_select(2) == 0 &&
              flip_app_morph_target_permille() == 0 &&
              flip_app_morph_mode() == FLIP_MORPH_MANUAL,
              "scene without target resets morph (legacy)");

        /* Persistence: config + scene A target survive
         * save/load; preset load ramps to scene A's target. */
        flip_app_load_preset(0);
        (void)flip_app_morph_set_block(FLIP_MORPH_BLOCK_REV,
                                       true, 50);
        (void)flip_app_morph_set_block(FLIP_MORPH_BLOCK_DRIVE,
                                       false, 100);
        (void)flip_app_morph_set_scene_target(0, 60, true);
        (void)flip_app_morph_set_scene_target(3, 25, true);
        CHECK(flip_app_save_preset() == 0, "save morph config");
        flip_app_load_preset(1);
        CHECK(flip_app_morph_config()->block_mask ==
                  FLIP_MORPH_BLOCK_MASK_ALL &&
              flip_app_morph_target_permille() == 0,
              "factory preset: default config, no target ramp");
        flip_app_load_preset(0);
        const flip_morph_config_t *mc = flip_app_morph_config();
        CHECK(mc->amount[FLIP_MORPH_BLOCK_REV] == 50 &&
              !(mc->block_mask & (1u << FLIP_MORPH_BLOCK_DRIVE)) &&
              mc->scene_target_pct[3] == 25 &&
              mc->scene_target_enabled == 0x09 &&
              flip_app_morph_mode() == FLIP_MORPH_RAMP,
              "morph config persists; load ramps to scene A target");
        for (int i = 0; i < 3000; i++)
            flip_app_process_block(sil3, sil3, ol3, or3,
                                   FLIP_BLOCK_SIZE);
        CHECK(flip_app_morph_permille() == 600,
              "preset load arrives at scene A morph target");

        /* Record migration: no extension -> defaults; wild
         * extension values sanitize; unset writes default. */
        {
            flip_preset_data_t pd, back;
            static uint8_t rec[FLIP_PRESET_SERIAL_SIZE];
            memset(&pd, 0, sizeof(pd));
            memcpy(pd.name, "MIG", 4);
            pd.fx = flip_app_current_preset()->fx;
            pd.fx_b = *flip_app_morph_side_b();
            for (int i = 0; i < FLIP_SCENE_COUNT; i++)
                pd.scenes[i] = pd.fx;
            pd.scene_enabled[0] = 1;
            CHECK(flip_preset_serialize(&pd, rec, sizeof(rec)) ==
                      FLIP_PRESET_SERIAL_SIZE &&
                  flip_preset_deserialize(&back, rec,
                                          sizeof(rec)) == 0 &&
                  back.morph.block_mask ==
                      FLIP_MORPH_BLOCK_MASK_ALL &&
                  back.morph.amount[0] == 100,
                  "unset morph config serializes as default");
            memset(rec + 256, 0, 20); /* pre-block-3 record */
            uint32_t crc = flip_crc32(rec,
                                      FLIP_PRESET_SERIAL_SIZE - 4);
            memcpy(rec + FLIP_PRESET_SERIAL_SIZE - 4, &crc, 4);
            /* CRC stored LE; host test is little-endian x86. */
            CHECK(flip_preset_deserialize(&back, rec,
                                          sizeof(rec)) == 0 &&
                  back.morph.block_mask ==
                      FLIP_MORPH_BLOCK_MASK_ALL &&
                  back.morph.scene_target_enabled == 0,
                  "record without morph extension migrates");
            pd.morph = *mc;
            pd.morph.amount[0] = 255;
            (void)flip_preset_serialize(&pd, rec, sizeof(rec));
            CHECK(flip_preset_deserialize(&back, rec,
                                          sizeof(rec)) == 0 &&
                  back.morph.amount[0] == 200 &&
                  back.morph.scene_target_pct[0] == 60,
                  "morph extension round-trips, values clamped");
        }

        /* Protocol: 28 B GET appends + subops 5-8 + errors. */
        {
            flip_proto_msg_t msg; uint8_t rc, eout[64];
            memset(&msg, 0, sizeof(msg));
            msg.cmd = FLIP_CMD_GET_MORPH; msg.len = 0;
            int n = flip_app_editor_handle(&msg, &rc, eout,
                                           sizeof(eout));
            CHECK(n == 28 && rc == FLIP_CMD_RESPONSE &&
                  eout[13 + FLIP_MORPH_BLOCK_REV] == 50 &&
                  eout[22] == 60 && eout[26] == 0x09 &&
                  eout[27] == 0,
                  "GET_MORPH appends mask/amount/targets/scene");
            msg.cmd = FLIP_CMD_SET_MORPH; msg.len = 3;
            msg.payload[0] = 5; /* AMP amount 150 */
            msg.payload[1] = FLIP_MORPH_BLOCK_AMP;
            msg.payload[2] = 150;
            n = flip_app_editor_handle(&msg, &rc, eout,
                                       sizeof(eout));
            CHECK(n == 28 &&
                  flip_app_morph_config()->
                      amount[FLIP_MORPH_BLOCK_AMP] == 150,
                  "SET_MORPH subop 5 sets block amount");
            msg.payload[0] = 6; /* CAB off */
            msg.payload[1] = FLIP_MORPH_BLOCK_CAB;
            msg.payload[2] = 0;
            (void)flip_app_editor_handle(&msg, &rc, eout,
                                         sizeof(eout));
            CHECK(!(flip_app_morph_config()->block_mask &
                    (1u << FLIP_MORPH_BLOCK_CAB)),
                  "SET_MORPH subop 6 masks a block");
            msg.payload[0] = 7; /* scene C target 33% on */
            uint16_t v = (uint16_t)(2u | (33u << 4) | (1u << 11));
            msg.payload[1] = (uint8_t)v;
            msg.payload[2] = (uint8_t)(v >> 8);
            (void)flip_app_editor_handle(&msg, &rc, eout,
                                         sizeof(eout));
            CHECK(flip_app_morph_config()->scene_target_pct[2] == 33 &&
                  (flip_app_morph_config()->scene_target_enabled &
                   0x04),
                  "SET_MORPH subop 7 sets scene target");
            msg.payload[0] = 5; msg.payload[1] = 9; /* bad block */
            msg.payload[2] = 100;
            n = flip_app_editor_handle(&msg, &rc, eout,
                                       sizeof(eout));
            CHECK(n == 1 && rc == FLIP_CMD_ERROR,
                  "SET_MORPH bad block is an error, no change");
            msg.payload[0] = 8; msg.payload[1] = 0;
            msg.payload[2] = 0;
            (void)flip_app_editor_handle(&msg, &rc, eout,
                                         sizeof(eout));
            CHECK(flip_app_morph_config()->block_mask ==
                      FLIP_MORPH_BLOCK_MASK_ALL &&
                  flip_app_morph_config()->scene_target_enabled == 0,
                  "SET_MORPH subop 8 resets morph config");
        }

        /* Panel MORPH screen: L/R row, encoder amount, PUSH
         * toggle, PARA reset. */
        go_home();
        for (int i = 0; i < 20 && flip_app_ui_mode() != UI_MORPH; i++)
            tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_MORPH,
              "HOME cycle reaches MORPH screen");
        tap_btn(FLIP_BTN_RIGHT); tap_btn(FLIP_BTN_RIGHT);
        flip_app_handle_input(0, -10); /* DRIVE amount 90 */
        CHECK(flip_app_ui_stub()->morph_sel ==
                  FLIP_MORPH_BLOCK_DRIVE &&
              flip_app_morph_config()->
                  amount[FLIP_MORPH_BLOCK_DRIVE] == 90,
              "MORPH screen encoder edits block amount");
        tap_btn(FLIP_BTN_PUSH); /* mask DRIVE off */
        CHECK(!(flip_app_morph_config()->block_mask &
                (1u << FLIP_MORPH_BLOCK_DRIVE)),
              "MORPH screen PUSH toggles block mask");
        for (int i = 0; i < 7; i++) tap_btn(FLIP_BTN_RIGHT);
        flip_app_handle_input(0, 40); /* scene A target 40% */
        tap_btn(FLIP_BTN_PUSH);       /* enable it */
        CHECK(flip_app_ui_stub()->morph_sel == 9 &&
              flip_app_morph_config()->scene_target_pct[0] == 40 &&
              (flip_app_morph_config()->scene_target_enabled & 1u),
              "MORPH screen edits scene target row");
        tap_btn(FLIP_BTN_PARA); /* reset all */
        CHECK(flip_app_morph_config()->block_mask ==
                  FLIP_MORPH_BLOCK_MASK_ALL &&
              flip_app_morph_config()->scene_target_enabled == 0,
              "MORPH screen PARA resets config");
        go_home();

        /* Realtime shape: auto-morph + per-block config over
         * DI blocks stays audible, bounded and moving. */
        flip_app_load_preset(0);
        (void)flip_app_morph_set_block(FLIP_MORPH_BLOCK_AMP,
                                       true, 200);
        (void)flip_app_morph_set_block(FLIP_MORPH_BLOCK_REV,
                                       false, 100);
        flip_app_morph_set_auto(true);
        int32_t peak = 0; uint32_t moved = 0;
        uint32_t prev = flip_app_morph_permille();
        for (int blk = 0; blk < 3000; blk++) {
            for (int i = 0; i < (int)FLIP_BLOCK_SIZE; i++)
                sil3[i] = (int16_t)(((blk * FLIP_BLOCK_SIZE + i) &
                                     32) ? 9000 : -9000);
            flip_app_process_block(sil3, sil3, ol3, or3,
                                   FLIP_BLOCK_SIZE);
            for (int i = 0; i < (int)FLIP_BLOCK_SIZE; i++) {
                int32_t m = ol3[i] < 0 ? -ol3[i] : ol3[i];
                if (m > peak) peak = m;
            }
            if (flip_app_morph_permille() != prev) moved++;
            prev = flip_app_morph_permille();
        }
        flip_app_morph_set_auto(false);
        CHECK(peak > 500 && peak <= 32767 && moved > 100,
              "auto-morph per-block: audible, bounded, moving");
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- CONNECT / SYSTEM screens: navigation + editing ---- */
    {
        stub_flash_reset();
        flip_app_init();
        go_home();
        for (int i = 0; i < 16 && flip_app_ui_mode() != UI_CONNECT; i++)
            tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_CONNECT,
              "HOME cycle reaches CONNECT");
        flip_app_handle_input(0, 2); /* FOOT A row */
        tap_btn(FLIP_BTN_PUSH);      /* edit */
        CHECK(flip_app_ui_stub()->connect_edit &&
              flip_app_edit_mode() == FLIP_MODE_EDIT,
              "CONNECT PUSH edits footswitch row");
        flip_app_handle_input(0, 1); /* PRESET - -> PRESET + */
        CHECK(flip_app_footswitch()->action[0] == FLIP_FS_PRESET_NEXT,
              "CONNECT encoder assigns action");
        tap_btn(FLIP_BTN_PUSH);      /* done editing */
        stub_ms += 3000;             /* debounce deadline passes */
        flip_app_main_iter();        /* saves slot 125 */
        flip_app_init();
        CHECK(flip_app_footswitch()->action[0] == FLIP_FS_PRESET_NEXT,
              "CONNECT edit persists after debounce save");
        go_home();
        for (int i = 0; i < 16 && flip_app_ui_mode() != UI_CONNECT; i++)
            tap_btn(FLIP_BTN_HOME);
        tap_btn(FLIP_BTN_PARA); /* defaults: confirm dialog */
        flip_app_handle_input(0, -1); /* Cancel -> Reset */
        tap_btn(FLIP_BTN_PUSH);       /* confirm reset */
        CHECK(flip_app_footswitch()->action[0] == FLIP_FS_PRESET_PREV,
              "CONNECT PARA restores defaults");
        tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_SYSTEM,
              "HOME cycle CONNECT -> SYSTEM");
        flip_app_handle_input(0, 3);
        CHECK(flip_app_ui_stub()->system_sel == 3,
              "SYSTEM encoder scrolls");
        flip_app_render_ui();
        bool varied = false;
        for (int i = 1; i < FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT; i++)
            if (captured[i] != captured[0]) varied = true;
        CHECK(varied, "SYSTEM frame non-blank");
        tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_NAM,
              "HOME cycle SYSTEM -> NAM");
        tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_HOME,
              "HOME cycle NAM wraps to HOME");
        stub_flash_reset();
        flip_app_init();
    }

    /* ---- Signal-chain graph: reorder + output profiles ---- */
    {
        flip_app_load_preset(1);
        flip_fx_params_t gp = flip_app_current_preset()->fx;
        /* Invalid order -> default; valid reorder accepted. */
        memset(gp.order, 0, sizeof(gp.order));
        flip_fx_set_params(&flip_fx, &gp);
        CHECK(flip_fx.params.order[0] == 0 && flip_fx.params.order[7] == 7,
              "invalid slot order falls back to default");
        uint8_t rev[8] = {5,4,3,2,1,0,6,7};
        memcpy(gp.order, rev, 8);
        gp.output_profile = 2;
        flip_fx_set_params(&flip_fx, &gp);
        CHECK(memcmp(flip_fx.params.order, rev, 8) == 0 &&
              flip_fx.params.output_profile == 2,
              "reordered slots + output profile accepted");
        double rms, dc; int peak;
        flip_fx_reset_tails(&flip_fx);
        render_di(1.0, &rms, &peak, &dc);
        /* render_di uses app chain (preset params), just bounds-check */
        CHECK(peak <= 32767 && rms > 100, "graph render bounded");
        gp.output_profile = 99;
        flip_fx_set_params(&flip_fx, &gp);
        CHECK(flip_fx.params.output_profile == 2,
              "output profile clamped");
        flip_app_load_preset(0);
    }

    /* UI render is non-blank. */
    memset(captured, 0, sizeof(captured));
    flip_app_render_ui();
    {
        uint32_t distinct = 0;
        for (uint32_t i = 0; i < FLIP_LCD_WIDTH * FLIP_LCD_HEIGHT; i++) {
            bool seen = false;
            for (uint32_t j = 0; j < i && j < 4096; j++)
                if (captured[j] == captured[i]) { seen = true; break; }
            if (!seen) distinct++;
            if (distinct > 8) break;
        }
        printf("ui distinct colors (sampled)=%u\n", distinct);
        CHECK(distinct > 4, "UI frame is non-blank (multiple colors)");
    }


    /* ---- Preset bank journal: 128 slots, GC, power loss ---- */
    {
        static uint8_t bflash[FLIP_FLASH_SIZE];
        static flip_bank_t bank;
        /* RAM NOR backend over bflash */
        struct { uint8_t *f; } ctx = { bflash };
        (void)ctx;
        memset(bflash, 0xFF, sizeof(bflash));
        /* backend via flip_store RAM image trick: use store backend
         * by opening a store and copying its backend (ctx = store). */
        static flip_store_t bstore;
        flip_store_init(&bstore, bflash, sizeof(bflash), 0);
        uint32_t half = FLIP_BANK_MIN_HALF_SECTORS;
        CHECK(flip_bank_init(&bank, &bstore.backend, sizeof(bflash),
                             0x40000, half) == 0,
              "bank formats blank region");
        CHECK(flip_bank_init(&bank, &bstore.backend, sizeof(bflash),
                             0x40000, half - 1) != 0,
              "bank rejects half too small for live set");
        static uint8_t pay[FLIP_PRESET_SERIAL_SIZE];
        static uint8_t outb[FLIP_PRESET_SERIAL_SIZE];
        bool all_ok = true;
        for (int slot = 0; slot < FLIP_BANK_SLOTS; slot++) {
            memset(pay, slot, sizeof(pay));
            if (flip_bank_write(&bank, (uint8_t)slot, pay,
                                sizeof(pay)) != 0) all_ok = false;
        }
        CHECK(all_ok, "128 preset slots written");
        all_ok = true;
        for (int slot = 0; slot < FLIP_BANK_SLOTS; slot++) {
            memset(pay, slot, sizeof(pay));
            if (flip_bank_read(&bank, (uint8_t)slot, outb,
                               sizeof(outb)) != FLIP_PRESET_SERIAL_SIZE ||
                memcmp(pay, outb, sizeof(pay)) != 0) all_ok = false;
        }
        CHECK(all_ok, "128 preset slots read back");
        /* Repeated saves of one slot force GC; bank survives, wear
         * is counted and spread (erases only during GC). */
        uint32_t erases_before = bank.stat_erases;
        for (int i = 0; i < 300; i++) {
            memset(pay, 0xA0 + (i & 0x1F), sizeof(pay));
            if (flip_bank_write(&bank, 7, pay, sizeof(pay)) != 0)
                all_ok = false;
        }
        CHECK(all_ok && bank.stat_gcs >= 1, "journal GC triggered");
        CHECK(bank.stat_erases > erases_before,
              "erase wear counted, only on GC");
        printf("bank appends=%u gcs=%u erases=%u gen=%u\n",
               bank.stat_appends, bank.stat_gcs, bank.stat_erases,
               bank.generation);
        memset(pay, 0xA0 + (299 & 0x1F), sizeof(pay));
        CHECK(flip_bank_read(&bank, 7, outb, sizeof(outb)) ==
              FLIP_PRESET_SERIAL_SIZE &&
              memcmp(pay, outb, sizeof(pay)) == 0,
              "newest slot value after GCs");
        memset(pay, 42, sizeof(pay));
        CHECK(flip_bank_read(&bank, 42, outb, sizeof(outb)) ==
              FLIP_PRESET_SERIAL_SIZE &&
              memcmp(pay, outb, sizeof(pay)) == 0,
              "untouched slot survives GCs");
        /* Reopen: index rebuilt from flash alone. */
        static flip_bank_t bank2;
        CHECK(flip_bank_init(&bank2, &bstore.backend, sizeof(bflash),
                             0x40000, half) == 0, "bank reopens");
        CHECK(flip_bank_read(&bank2, 42, outb, sizeof(outb)) ==
              FLIP_PRESET_SERIAL_SIZE &&
              memcmp(pay, outb, sizeof(pay)) == 0,
              "reopened bank reads live set");
        /* Corrupt newest record: CRC rejects it, older value wins. */
        memset(pay, 0x11, sizeof(pay));
        flip_bank_write(&bank2, 9, pay, sizeof(pay));
        memset(pay, 0x22, sizeof(pay));
        flip_bank_write(&bank2, 9, pay, sizeof(pay));
        uint32_t rec = 0x40000u + (uint32_t)bank2.active_half * half *
                       FLIP_STORE_SECTOR + FLIP_STORE_SECTOR +
                       bank2.slot_off[9] + 16u;
        bflash[rec] ^= 0x01;
        static flip_bank_t bank3;
        CHECK(flip_bank_init(&bank3, &bstore.backend, sizeof(bflash),
                             0x40000, half) == 0, "bank reopens corrupt");
        memset(pay, 0x11, sizeof(pay));
        CHECK(flip_bank_read(&bank3, 9, outb, sizeof(outb)) ==
              FLIP_PRESET_SERIAL_SIZE &&
              memcmp(pay, outb, sizeof(pay)) == 0,
              "corrupt newest record falls back via CRC");
        /* Restore slot 7 newest for the fault loop below. */
        memset(pay, 0xA0 + (299 & 0x1F), sizeof(pay));
        flip_bank_write(&bank3, 7, pay, sizeof(pay));
        /* Power loss at sampled cuts during append and during a
         * GC-forcing write: slot reads old or new, bank reopens. */
        bool atomic = true;
        static uint8_t snap[FLIP_FLASH_SIZE];
        for (uint32_t cut = 0; cut < 900; cut += 37) {
            memcpy(snap, bflash, sizeof(snap));
            static flip_store_t ss;
            static flip_bank_t bb;
            flip_store_init(&ss, snap, sizeof(snap), 0);
            if (flip_bank_init(&bb, &ss.backend, sizeof(snap),
                               0x40000, half) != 0) { atomic = false; break; }
            memset(pay, 0x5A, sizeof(pay));
            flip_bank_inject_fault(&bb, cut);
            (void)flip_bank_write(&bb, 7, pay, sizeof(pay));
            static flip_bank_t br;
            if (flip_bank_init(&br, &ss.backend, sizeof(snap),
                               0x40000, half) != 0) { atomic = false; break; }
            int n = flip_bank_read(&br, 7, outb, sizeof(outb));
            if (n != FLIP_PRESET_SERIAL_SIZE) atomic = false;
            else {
                bool is_new = true, is_old = true;
                for (size_t i = 0; i < sizeof(outb); i++) {
                    if (outb[i] != 0x5A) is_new = false;
                    if (outb[i] != (uint8_t)(0xA0 + (299 & 0x1F)))
                        is_old = false;
                }
                if (!is_new && !is_old) atomic = false;
            }
            /* untouched slot still there after any cut */
            memset(pay, 42, sizeof(pay));
            if (flip_bank_read(&br, 42, outb, sizeof(outb)) !=
                FLIP_PRESET_SERIAL_SIZE ||
                memcmp(pay, outb, sizeof(pay)) != 0) atomic = false;
        }
        CHECK(atomic, "bank power loss: old or new, bank intact");
    }

    /* ---- Coverage gaps: MIDI events, backend/HAL error paths ---- */
    {
        /* Valid MIDI CC/PC become queued events with id/value/time;
         * out-of-range program and NULL control are dropped. */
        flip_control_t ctl;
        flip_control_init(&ctl);
        flip_event_t ev;
        flip_control_midi_cc(&ctl, 7, 100, 4000);
        CHECK(flip_control_poll(&ctl, &ev) &&
              ev.type == FLIP_EV_MIDI_CC && ev.id == 7 &&
              ev.value == 100 && ev.time_ms == 4000,
              "valid MIDI CC queued as event");
        flip_control_midi_pc(&ctl, 42, 4100);
        CHECK(flip_control_poll(&ctl, &ev) &&
              ev.type == FLIP_EV_MIDI_PC && ev.id == 42 &&
              ev.value == 42 && ev.time_ms == 4100,
              "valid MIDI program change queued as event");
        flip_control_midi_pc(&ctl, 200, 4200);
        flip_control_midi_cc(NULL, 7, 100, 4200);
        flip_control_midi_pc(NULL, 1, 4200);
        CHECK(!flip_control_poll(&ctl, &ev),
              "invalid MIDI PC and NULL control rejected");

        /* NULL params to fx_init install the safe default chain. */
        static flip_fx_chain_t default_chain;
        flip_fx_init(&default_chain, NULL);
        CHECK(default_chain.params.master == 80 &&
              default_chain.params.delay_ms == 380 &&
              default_chain.params.input_gain == 50,
              "fx_init NULL params uses safe default");

        /* Proto: bad version and oversize length are dropped as bad
         * frames, and the parser resyncs onto the next valid frame. */
        flip_proto_parser_t parser;
        flip_proto_init(&parser);
        flip_proto_msg_t msg;
        const uint8_t bad_ver[4] = { 0xF0, 'F', 'S', 0xFF };
        for (int i = 0; i < 4; i++) flip_proto_feed(&parser, bad_ver[i], &msg);
        const uint8_t oversize[7] = { 0xF0, 'F', 'S', FLIP_PROTO_VERSION,
                                      FLIP_CMD_PING, 0xFF, 0xFF };
        for (int i = 0; i < 7; i++) flip_proto_feed(&parser, oversize[i], &msg);
        uint8_t frame[16];
        int flen = flip_proto_encode(FLIP_CMD_PING, NULL, 0,
                                     frame, sizeof(frame));
        bool got = false;
        for (int i = 0; i < flen; i++)
            if (flip_proto_feed(&parser, frame[i], &msg)) got = true;
        CHECK(parser.frames_bad == 2 && got && msg.cmd == FLIP_CMD_PING &&
              msg.len == 0,
              "proto bad version/oversize dropped, then resyncs");

        /* Store over a caller backend: guards, round-trip, and
         * backend failure at program / inspect / payload-copy. */
        static uint8_t gflash[FLIP_FLASH_SIZE];
        memset(gflash, 0xFF, sizeof(gflash));
        static flip_store_t ram_store;
        flip_store_init(&ram_store, gflash, sizeof(gflash), 0);
        flip_store_t store;
        flip_store_backend_t incomplete = { fault_read, NULL, fault_erase,
                                            NULL };
        CHECK(flip_store_init_backend(&store, NULL, sizeof(gflash),
                                      0x80000) == -1 &&
              flip_store_init_backend(&store, &incomplete, sizeof(gflash),
                                      0x80000) == -1 &&
              flip_store_init_backend(NULL, &ram_store.backend,
                                      sizeof(gflash), 0x80000) == -1,
              "store init_backend rejects NULL/incomplete backend");
        fault_ctx_t fc;
        flip_store_backend_t fb = fault_backend(&fc, &ram_store.backend);
        CHECK(flip_store_init_backend(&store, &fb, sizeof(gflash),
                                      0x80000) == 0,
              "store init over caller backend");
        static uint8_t big[FLIP_STORE_MAX_PAYLOAD + 1];
        CHECK(flip_store_write(&store, 1, big, sizeof(big)) == -1 &&
              flip_store_write(&store, FLIP_STORE_MAX_RECORDS,
                               big, 1) == -1 &&
              flip_store_write(&store, 1, NULL, 1) == -1,
              "store write rejects oversize/bad id/NULL payload");
        CHECK(flip_store_write(&store, 1, (const uint8_t *)"backend", 7)
              == 0, "store write via caller backend");
        uint8_t out[64];
        CHECK(flip_store_read(&store, 1, out, sizeof(out)) == 7 &&
              memcmp(out, "backend", 7) == 0,
              "store read via caller backend");
        fc.fail_program = true;
        CHECK(flip_store_write(&store, 1, (const uint8_t *)"nope", 4) == -2,
              "store backend program failure reported, not hidden");
        fc.fail_program = false;
        CHECK(flip_store_read(&store, 1, out, sizeof(out)) == 7 &&
              memcmp(out, "backend", 7) == 0,
              "old record survives backend program failure");
        /* Read failures: header (inspect), payload CRC chunk, and
         * the final payload copy must all read as "no record". */
        fc.read_calls = 0; fc.fail_reads = true;
        CHECK(flip_store_read(&store, 1, out, sizeof(out)) == -1,
              "store backend read failure reads as no record");
        fc.fail_reads = false;
        fc.read_calls = 0; fc.fail_read_from = 3; /* payload CRC chunk */
        CHECK(flip_store_read(&store, 1, out, sizeof(out)) == -1,
              "store payload read failure during CRC rejected");
        fc.read_calls = 0; fc.fail_read_from = 5; /* payload copy out */
        CHECK(flip_store_read(&store, 1, out, sizeof(out)) == -1,
              "store payload read failure during copy rejected");
        fc.fail_read_from = 0;

        /* HAL store backend over the stub flash: a record crossing
         * a 256 B page boundary programs in page-local chunks. */
        stub_flash_reset();
        flip_store_t hal_store;
        CHECK(flip_store_init_hal(&hal_store, 0x90000) == 0,
              "store init over HAL flash backend");
        static uint8_t page_pay[300];
        static uint8_t page_out[300];
        for (uint32_t i = 0; i < sizeof(page_pay); i++)
            page_pay[i] = (uint8_t)(i * 7u + 1u);
        CHECK(flip_store_write(&hal_store, 2, page_pay,
                               sizeof(page_pay)) == 0 &&
              flip_store_read(&hal_store, 2, page_out,
                              sizeof(page_out)) == (int)sizeof(page_pay) &&
              memcmp(page_pay, page_out, sizeof(page_pay)) == 0,
              "HAL store record crosses page boundary intact");

        /* Bank guards and backend failures. */
        static flip_bank_t gbank;
        CHECK(flip_bank_init(&gbank, &ram_store.backend, sizeof(gflash),
                             0x40001, FLIP_BANK_MIN_HALF_SECTORS) == -1 &&
              flip_bank_init(&gbank, &ram_store.backend, sizeof(gflash),
                             0xF0000, FLIP_BANK_MIN_HALF_SECTORS) == -1,
              "bank init rejects unaligned/out-of-range region");
        fault_ctx_t bc;
        flip_store_backend_t bb = fault_backend(&bc, &ram_store.backend);
        bc.fail_reads = true;
        CHECK(flip_bank_init(&gbank, &bb, sizeof(gflash), 0x40000,
                             FLIP_BANK_MIN_HALF_SECTORS) == -1,
              "bank init backend read failure reported");
        bc.fail_reads = false;
        bc.fail_erase = true;
        /* Point the bank at the backend without opening it, so
         * format exercises the erase-failure path directly. */
        memset(&gbank, 0, sizeof(gbank));
        gbank.backend = bb;
        gbank.region_base = 0x40000;
        gbank.half_sectors = FLIP_BANK_MIN_HALF_SECTORS;
        gbank.fault_after = UINT32_MAX;
        CHECK(flip_bank_format(&gbank) == -2,
              "bank format erase failure reported");
        bc.fail_erase = false;
        CHECK(flip_bank_format(&gbank) == 0, "bank format after erase ok");
        static uint8_t bpay[FLIP_PRESET_SERIAL_SIZE];
        static uint8_t bout[FLIP_PRESET_SERIAL_SIZE];
        memset(bpay, 0x33, sizeof(bpay));
        CHECK(flip_bank_write(&gbank, 5, bpay, sizeof(bpay) - 1) == -1 &&
              flip_bank_write(&gbank, FLIP_BANK_SLOTS, bpay,
                              sizeof(bpay)) == -1 &&
              flip_bank_read(&gbank, 5, bout, sizeof(bout) - 1) == -1 &&
              flip_bank_read(&gbank, 5, bout, sizeof(bout)) == -1,
              "bank write/read guards and empty slot rejected");
        CHECK(flip_bank_write(&gbank, 5, bpay, sizeof(bpay)) == 0,
              "bank write for fault-path checks");
        /* Power loss exactly at the commit byte: record must not
         * appear, and the bank must stay usable after reopen. */
        memset(bpay, 0x44, sizeof(bpay));
        flip_bank_inject_fault(&gbank, 16u + FLIP_PRESET_SERIAL_SIZE);
        CHECK(flip_bank_write(&gbank, 5, bpay, sizeof(bpay)) == -2,
              "bank commit-byte power loss reported");
        static flip_bank_t gbank2;
        CHECK(flip_bank_init(&gbank2, &bb, sizeof(gflash), 0x40000,
                             FLIP_BANK_MIN_HALF_SECTORS) == 0 &&
              flip_bank_read(&gbank2, 5, bout, sizeof(bout)) ==
                  FLIP_PRESET_SERIAL_SIZE && bout[0] == 0x33,
              "uncommitted bank record invisible after reopen");
        /* Garbage/torn header at the journal head: scan wastes to
         * the next sector and later appends still work. */
        uint32_t journal = 0x40000u +
            (uint32_t)gbank2.active_half * FLIP_BANK_MIN_HALF_SECTORS *
                FLIP_STORE_SECTOR + FLIP_STORE_SECTOR;
        gflash[journal] = 0x00; /* destroy first record magic (NOR) */
        static flip_bank_t gbank3;
        CHECK(flip_bank_init(&gbank3, &bb, sizeof(gflash), 0x40000,
                             FLIP_BANK_MIN_HALF_SECTORS) == 0 &&
              flip_bank_read(&gbank3, 5, bout, sizeof(bout)) == -1,
              "bank scan skips garbage header sector");
        memset(bpay, 0x55, sizeof(bpay));
        CHECK(flip_bank_write(&gbank3, 6, bpay, sizeof(bpay)) == 0 &&
              flip_bank_read(&gbank3, 6, bout, sizeof(bout)) ==
                  FLIP_PRESET_SERIAL_SIZE && bout[0] == 0x55,
              "bank appends after garbage header");
        /* Backend read failure while CRC-checking a record during
         * scan: the record is not indexed, bank still opens. */
        bc.read_calls = 0;
        /* header_valid x2 + garbage + record header, then CRC read */
        bc.fail_read_from = 5;
        static flip_bank_t gbank4;
        CHECK(flip_bank_init(&gbank4, &bb, sizeof(gflash), 0x40000,
                             FLIP_BANK_MIN_HALF_SECTORS) == 0 &&
              flip_bank_read(&gbank4, 6, bout, sizeof(bout)) == -1,
              "bank scan CRC read failure drops record, opens");
        bc.fail_read_from = 0;

        /* Power loss during GC copy (chunk program and commit
         * byte): the write fails, the old half stays authoritative
         * and every live slot still reads back after reopen. Fill
         * the journal exactly so the next write must GC first. */
        for (int scenario = 0; scenario < 2; scenario++) {
            memset(gflash, 0xFF, sizeof(gflash));
            flip_store_init(&ram_store, gflash, sizeof(gflash), 0);
            fault_ctx_t gc_ctx;
            flip_store_backend_t gb =
                fault_backend(&gc_ctx, &ram_store.backend);
            static flip_bank_t gc_bank;
            bool filled = flip_bank_init(&gc_bank, &gb, sizeof(gflash),
                                         0x40000,
                                         FLIP_BANK_MIN_HALF_SECTORS) == 0;
            uint32_t capacity = (FLIP_BANK_MIN_HALF_SECTORS - 1u) *
                                FLIP_STORE_SECTOR / FLIP_BANK_RECORD_SIZE;
            for (uint32_t i = 0; i < capacity && filled; i++) {
                memset(bpay, (int)(i % FLIP_BANK_SLOTS), sizeof(bpay));
                filled = flip_bank_write(&gc_bank,
                                         (uint8_t)(i % FLIP_BANK_SLOTS),
                                         bpay, sizeof(bpay)) == 0;
            }
            /* GC copies slot 0 first: header 16 B, payload 768 B,
             * then the commit byte. Cut inside the payload chunk
             * (scenario 0) and exactly at the commit (scenario 1). */
            flip_bank_inject_fault(&gc_bank, scenario == 0 ? 116u : 784u);
            memset(bpay, 0x77, sizeof(bpay));
            int rc = flip_bank_write(&gc_bank, 1, bpay, sizeof(bpay));
            static flip_bank_t gc_reopen;
            bool reopened = flip_bank_init(&gc_reopen, &gb,
                                           sizeof(gflash), 0x40000,
                                           FLIP_BANK_MIN_HALF_SECTORS) == 0;
            bool live = reopened &&
                flip_bank_read(&gc_reopen, 0, bout, sizeof(bout)) ==
                    FLIP_PRESET_SERIAL_SIZE && bout[0] == 0 &&
                flip_bank_read(&gc_reopen, 1, bout, sizeof(bout)) ==
                    FLIP_PRESET_SERIAL_SIZE && bout[0] == 1;
            CHECK(filled && rc == -2 && live &&
                  gc_reopen.generation == 1,
                  scenario == 0
                      ? "GC chunk power loss keeps old half live"
                      : "GC commit power loss keeps old half live");
        }
    }


    /* Tuner + metronome (flip_tools): real DSP behind the screens. */
    {
        static int16_t tin[FLIP_BLOCK_SIZE], tout_l[FLIP_BLOCK_SIZE],
                       tout_r[FLIP_BLOCK_SIZE];
        flip_app_init();
        tap_btn(FLIP_BTN_HOME); /* CHAIN */
        tap_btn(FLIP_BTN_HOME); /* TUNER */
        CHECK(flip_app_ui_mode() == UI_TUNER, "tuner screen reached");
        struct { double hz; int midi; int cents_lo, cents_hi; } cases[] = {
            {82.41, 40, -15, 15},    /* low E string */
            {110.0, 45, -10, 10},    /* A string */
            {440.0, 69, -10, 10},    /* A4 */
            {452.0, 69, 35, 55},     /* sharp A4 ~ +47 cents */
            {196.0, 55, -10, 10},    /* G string */
        };
        for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
            /* Re-enter TUNER to reset capture between cases. */
            go_home();
            tap_btn(FLIP_BTN_HOME);
            tap_btn(FLIP_BTN_HOME);
            for (uint32_t n = 0; n < 44118u / 4u; n += FLIP_BLOCK_SIZE) {
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                    tin[i] = (int16_t)(9000.0 * sin(2.0 * 3.141592653589793 *
                        cases[c].hz * (n + i) / 44118.0) +
                        3000.0 * sin(4.0 * 3.141592653589793 *
                        cases[c].hz * (n + i) / 44118.0));
                flip_app_process_block(tin, tin, tout_l, tout_r,
                                       FLIP_BLOCK_SIZE);
            }
            const flip_tuner_result_t *t = flip_app_tuner();
            CHECK(t->valid && t->midi == cases[c].midi &&
                  t->cents >= cases[c].cents_lo &&
                  t->cents <= cases[c].cents_hi,
                  "tuner detects pitch/note/cents");
            if (!(t->valid && t->midi == cases[c].midi &&
                  t->cents >= cases[c].cents_lo &&
                  t->cents <= cases[c].cents_hi))
                printf("  tuner case %.2f Hz: valid=%d midi=%u "
                       "cents=%d freq=%u mHz\n", cases[c].hz,
                       (int)t->valid, t->midi, t->cents, t->freq_mhz);
        }
        /* Silence: no fake note. */
        go_home(); tap_btn(FLIP_BTN_HOME); tap_btn(FLIP_BTN_HOME);
        memset(tin, 0, sizeof(tin));
        for (int n = 0; n < 300; n++)
            flip_app_process_block(tin, tin, tout_l, tout_r,
                                   FLIP_BLOCK_SIZE);
        CHECK(!flip_app_tuner()->valid, "tuner silence = NO SIGNAL");
        /* Mute silences output but capture still works. */
        tap_btn(FLIP_BTN_PUSH);
        for (uint32_t n = 0; n < 44118u / 4u; n += FLIP_BLOCK_SIZE) {
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                tin[i] = (int16_t)(9000.0 * sin(2.0 * 3.141592653589793 *
                    440.0 * (n + i) / 44118.0));
            flip_app_process_block(tin, tin, tout_l, tout_r,
                                   FLIP_BLOCK_SIZE);
        }
        int muted_peak = 0;
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
            if (abs(tout_l[i]) > muted_peak) muted_peak = abs(tout_l[i]);
        CHECK(muted_peak == 0 && flip_app_tuner()->valid,
              "tuner mute silences out, capture alive");
        tap_btn(FLIP_BTN_PUSH); /* unmute */

        /* Metronome: click over silence, accent > beat, gap quiet.
         * Fresh init so the fx delay/reverb tail of the tuner
         * cases cannot fill the gap. */
        flip_app_init();
        tap_btn(FLIP_BTN_HOME); /* CHAIN */
        tap_btn(FLIP_BTN_HOME); /* TUNER */
        tap_btn(FLIP_BTN_HOME); /* METRO */
        CHECK(flip_app_ui_mode() == UI_METRO, "metro screen reached");
        memset(tin, 0, sizeof(tin));
        /* 120 BPM: beat = 22059 samples. Peak in first 40 ms of
         * beat 0 (accent), of beat 1, and in a mid-beat gap. */
        int peak_accent = 0, peak_beat = 0, peak_gap = 0;
        for (uint32_t n = 0; n < 44118u; n += FLIP_BLOCK_SIZE) {
            flip_app_process_block(tin, tin, tout_l, tout_r,
                                   FLIP_BLOCK_SIZE);
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                uint32_t at = n + i;
                int a = abs(tout_l[i]);
                if (at < 1764u && a > peak_accent) peak_accent = a;
                if (at >= 22059u && at < 22059u + 1764u &&
                    a > peak_beat) peak_beat = a;
                if (at >= 8000u && at < 20000u && a > peak_gap)
                    peak_gap = a;
            }
        }
        CHECK(peak_accent > 8000, "metronome accent click audible");
        CHECK(peak_beat > 4000 && peak_beat < peak_accent,
              "metronome beat click softer than accent");
        CHECK(peak_gap < 500, "metronome gap quiet between clicks");
        printf("  metro peaks accent=%d beat=%d gap=%d\n",
               peak_accent, peak_beat, peak_gap);
        go_home();
    }

    /* Looper (flip_tools): rec 0.5 s of 440 Hz through the app,
     * close to PLAY, silence in -> loop still audible; overdub a
     * second layer, stop, clear. Direct state via flip_tools.h. */
    {
        static int16_t lin[FLIP_BLOCK_SIZE], lout_l[FLIP_BLOCK_SIZE],
                       lout_r[FLIP_BLOCK_SIZE];
        flip_app_init();
        for (int k = 0; k < 4; k++) tap_btn(FLIP_BTN_HOME); /* LOOPER */
        CHECK(flip_app_ui_mode() == UI_LOOPER, "looper screen reached");
        tap_btn(FLIP_BTN_PUSH); /* REC */
        CHECK(flip_looper_state() == FLIP_LOOP_REC, "looper recording");
        for (uint32_t n = 0; n < 44118u / 2u; n += FLIP_BLOCK_SIZE) {
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                lin[i] = (int16_t)(8000.0 * sin(6.283185307 *
                           440.0 * (double)(n + i) / 44118.0));
            flip_app_process_block(lin, lin, lout_l, lout_r,
                                   FLIP_BLOCK_SIZE);
        }
        tap_btn(FLIP_BTN_PUSH); /* close -> PLAY */
        CHECK(flip_looper_state() == FLIP_LOOP_PLAY, "looper playing");
        CHECK(flip_looper_length_ms() >= 450 &&
              flip_looper_length_ms() <= 550, "loop length ~0.5 s");
        memset(lin, 0, sizeof(lin));
        int peak_play = 0;
        for (uint32_t n = 0; n < 44118u; n += FLIP_BLOCK_SIZE) {
            flip_app_process_block(lin, lin, lout_l, lout_r,
                                   FLIP_BLOCK_SIZE);
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                if (abs(lout_l[i]) > peak_play) peak_play = abs(lout_l[i]);
        }
        CHECK(peak_play > 1000, "loop audible over silent input");
        tap_btn(FLIP_BTN_PUSH); /* OVERDUB */
        CHECK(flip_looper_state() == FLIP_LOOP_OVERDUB, "overdub on");
        for (uint32_t n = 0; n < 44118u / 2u; n += FLIP_BLOCK_SIZE) {
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                lin[i] = (int16_t)(8000.0 * sin(6.283185307 *
                           880.0 * (double)(n + i) / 44118.0));
            flip_app_process_block(lin, lin, lout_l, lout_r,
                                   FLIP_BLOCK_SIZE);
        }
        tap_btn(FLIP_BTN_PUSH); /* back to PLAY */
        memset(lin, 0, sizeof(lin));
        int peak_od = 0;
        for (uint32_t n = 0; n < 44118u; n += FLIP_BLOCK_SIZE) {
            flip_app_process_block(lin, lin, lout_l, lout_r,
                                   FLIP_BLOCK_SIZE);
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                if (abs(lout_l[i]) > peak_od) peak_od = abs(lout_l[i]);
        }
        CHECK(peak_od > peak_play, "overdub layer adds energy");
        flip_looper_stop_clear();
        CHECK(flip_looper_state() == FLIP_LOOP_STOP &&
              flip_looper_length_ms() > 0, "stop keeps loop");
        flip_looper_stop_clear();
        CHECK(flip_looper_length_ms() == 0, "second stop clears");
        /* Short recording (<100 ms) is discarded on close. */
        flip_looper_transport();
        memset(lout_l, 0, sizeof(lout_l));
        memset(lout_r, 0, sizeof(lout_r));
        flip_looper_audio(lout_l, lout_r, FLIP_BLOCK_SIZE);
        flip_looper_transport();
        CHECK(flip_looper_state() == FLIP_LOOP_STOP &&
              flip_looper_length_ms() == 0, "short take discarded");
        printf("  looper peaks play=%d overdub=%d\n", peak_play, peak_od);
    /* Looper expansion (block 2): UI chips, editor protocol,
     * quantize through the app, footswitch undo, chunk
     * transfer, slot-92 config persistence. */
    {
        static int16_t qin[64], qout_l[64], qout_r[64];
        static uint8_t eout[300];
        uint8_t rc = 0;
        flip_app_init();
        for (int k = 0; k < 4; k++) tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_LOOPER &&
              flip_app_ui_stub()->looper_sel == 2,
              "looper UI default chip SPEED");
        tap_btn(FLIP_BTN_LEFT); /* QUANT chip */
        flip_app_handle_input(0, +1);
        CHECK(flip_looper_quant() == FLIP_LOOP_QUANT_BEAT,
              "looper UI encoder sets quantize BEAT");
        tap_btn(FLIP_BTN_LEFT); /* MODE chip */
        flip_app_handle_input(0, +1);
        CHECK(flip_looper_mode() == FLIP_LOOP_MODE_LONG,
              "looper UI encoder sets LONG mode");
        tap_btn(FLIP_BTN_RIGHT);
        tap_btn(FLIP_BTN_RIGHT); /* SPEED chip */
        flip_app_handle_input(0, +5);
        CHECK(flip_looper_speed() == 105,
              "looper UI encoder sets speed");
        tap_btn(FLIP_BTN_RIGHT); /* REV chip */
        flip_app_handle_input(0, +1);
        CHECK(flip_looper_reverse(), "looper UI encoder sets REV");
        flip_app_handle_input(0, -1);
        CHECK(!flip_looper_reverse(), "looper UI encoder sets FWD");
        /* Editor: quantize BAR at 120 BPM in LONG, record one
         * exact bar through the app audio path. */
        CHECK(editor_loop_call(FLIP_CMD_SET_LOOP, 6, 2, eout,
                               &rc) == 32 && eout[2] == 2,
              "editor SET_LOOP quant BAR");
        CHECK(editor_loop_call(FLIP_CMD_SET_LOOP, 9, 120, eout,
                               &rc) == 32,
              "editor SET_LOOP bpm 120");
        CHECK(editor_loop_call(FLIP_CMD_SET_LOOP, 9, 500, eout,
                               &rc) == 1 && rc == FLIP_CMD_ERROR,
              "editor SET_LOOP bad bpm errors");
        CHECK(editor_loop_call(FLIP_CMD_SET_LOOP, 0, 0, eout,
                               &rc) == 32 && eout[3] == 1,
              "editor transport arms record (pending REC)");
        for (uint32_t n = 0; n < 88236u; n += 64) {
            uint32_t m = 88236u - n > 64 ? 64 : 88236u - n;
            for (uint32_t i = 0; i < m; i++)
                qin[i] = (int16_t)(8000.0 * sin(6.283185307 *
                           440.0 * (double)(n + i) / 44118.0));
            flip_app_process_block(qin, qin, qout_l, qout_r, m);
        }
        CHECK(flip_looper_state() == FLIP_LOOP_REC,
              "quantized record running");
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 0, 0, eout, &rc);
        memset(qin, 0, sizeof(qin));
        flip_app_process_block(qin, qin, qout_l, qout_r, 64);
        flip_looper_status_t lst;
        flip_looper_status(&lst);
        CHECK(flip_looper_state() == FLIP_LOOP_PLAY &&
              lst.length_ms == 2000 && lst.bars_x100 == 100 &&
              lst.stored_samples == 44118,
              "quantized one-bar LONG loop through app");
        /* Overdub, then undo from a footswitch action. */
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 0, 0, eout, &rc);
        CHECK(flip_looper_pending() == FLIP_LOOP_PEND_OVERDUB &&
              !flip_looper_undo_available(),
              "quantized overdub armed, undo at wrap");
        for (uint32_t n = 0; n < 88236u; n += 64) {
            uint32_t m = 88236u - n > 64 ? 64 : 88236u - n;
            for (uint32_t i = 0; i < m; i++)
                qin[i] = (int16_t)(6000.0 * sin(6.283185307 *
                           880.0 * (double)(n + i) / 44118.0));
            flip_app_process_block(qin, qin, qout_l, qout_r, m);
        }
        CHECK(flip_looper_state() == FLIP_LOOP_OVERDUB,
              "overdub started at loop wrap");
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 0, 0, eout, &rc);
        for (uint32_t n = 0; n < 88236u; n += 64) {
            uint32_t m = 88236u - n > 64 ? 64 : 88236u - n;
            memset(qin, 0, sizeof(qin));
            flip_app_process_block(qin, qin, qout_l, qout_r, m);
        }
        CHECK(flip_looper_state() == FLIP_LOOP_PLAY,
              "overdub exited at loop wrap");
        flip_footswitch_t fcfg = *flip_app_footswitch();
        fcfg.action[3] = FLIP_FS_LOOP_UNDO;
        CHECK(flip_app_footswitch_set(&fcfg, true) == 0 &&
              strcmp(flip_app_footswitch_action_name(
                         FLIP_FS_LOOP_UNDO), "LOOP UNDO") == 0,
              "footswitch LOOP UNDO assignable");
        flip_app_midi_cc(23, 127); /* switch D press */
        flip_app_midi_cc(23, 0);
        CHECK(flip_looper_redo_available() &&
              !flip_looper_undo_available(),
              "footswitch undo removes layer");
        fcfg.action[3] = FLIP_FS_LOOP_REDO;
        (void)flip_app_footswitch_set(&fcfg, true);
        flip_app_midi_cc(23, 127);
        flip_app_midi_cc(23, 0);
        CHECK(flip_looper_undo_available(),
              "footswitch redo restores layer");
        fcfg.action[3] = FLIP_FS_LOOPER;
        (void)flip_app_footswitch_set(&fcfg, true);
        /* Chunk download -> clear -> upload roundtrip. */
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 1, 0, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_GET_LOOP, 0, 0, eout, &rc);
        uint32_t stored = (uint32_t)eout[12] |
            ((uint32_t)eout[13] << 8) | ((uint32_t)eout[14] << 16) |
            ((uint32_t)eout[15] << 24);
        uint32_t want_crc = (uint32_t)eout[28] |
            ((uint32_t)eout[29] << 8) | ((uint32_t)eout[30] << 16) |
            ((uint32_t)eout[31] << 24);
        static uint8_t loop_bytes[44118];
        uint32_t done = 0;
        bool chunks_ok = stored == 44118;
        while (done < stored) {
            flip_proto_msg_t msg;
            memset(&msg, 0, sizeof(msg));
            msg.cmd = FLIP_CMD_LOOP_CHUNK;
            msg.len = 6;
            msg.payload[0] = 0;
            msg.payload[1] = (uint8_t)done;
            msg.payload[2] = (uint8_t)(done >> 8);
            msg.payload[3] = (uint8_t)(done >> 16);
            msg.payload[4] = (uint8_t)(done >> 24);
            uint32_t want = stored - done > 240 ? 240
                                                : stored - done;
            msg.payload[5] = (uint8_t)want;
            int r = flip_app_editor_handle(&msg, &rc, eout,
                                           sizeof(eout));
            if (r != (int)(5 + want) || eout[4] != want) {
                chunks_ok = false;
                break;
            }
            memcpy(loop_bytes + done, eout + 5, want);
            done += want;
        }
        CHECK(chunks_ok, "editor LOOP_CHUNK download");
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 4, 0, eout, &rc);
        CHECK(flip_looper_length_ms() == 0, "editor clear loop");
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 11,
                               FLIP_LOOP_MODE_LONG, eout, &rc);
        done = 0;
        chunks_ok = true;
        while (done < stored) {
            flip_proto_msg_t msg;
            memset(&msg, 0, sizeof(msg));
            msg.cmd = FLIP_CMD_LOOP_CHUNK;
            uint32_t want = stored - done > 240 ? 240
                                                : stored - done;
            msg.len = (uint16_t)(6 + want);
            msg.payload[0] = 1;
            msg.payload[1] = (uint8_t)done;
            msg.payload[2] = (uint8_t)(done >> 8);
            msg.payload[3] = (uint8_t)(done >> 16);
            msg.payload[4] = (uint8_t)(done >> 24);
            msg.payload[5] = (uint8_t)want;
            memcpy(msg.payload + 6, loop_bytes + done, want);
            int r = flip_app_editor_handle(&msg, &rc, eout,
                                           sizeof(eout));
            if (r != 5) { chunks_ok = false; break; }
            done += want;
        }
        {
            flip_proto_msg_t msg;
            memset(&msg, 0, sizeof(msg));
            msg.cmd = FLIP_CMD_SET_LOOP;
            msg.len = 9;
            msg.payload[0] = 12; /* import commit */
            msg.payload[1] = (uint8_t)stored;
            msg.payload[2] = (uint8_t)(stored >> 8);
            msg.payload[3] = (uint8_t)(stored >> 16);
            msg.payload[4] = (uint8_t)(stored >> 24);
            msg.payload[5] = (uint8_t)want_crc;
            msg.payload[6] = (uint8_t)(want_crc >> 8);
            msg.payload[7] = (uint8_t)(want_crc >> 16);
            msg.payload[8] = (uint8_t)(want_crc >> 24);
            int r = flip_app_editor_handle(&msg, &rc, eout,
                                           sizeof(eout));
            CHECK(chunks_ok && r == 32 &&
                  flip_looper_length_ms() == 2000,
                  "editor LOOP_CHUNK upload restores loop");
        }
        /* Config persistence (slot 92) across re-init. */
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 4, 0, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 5,
                               FLIP_LOOP_MODE_XL, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 6,
                               FLIP_LOOP_QUANT_BEAT, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 7, 90, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 8, 1, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 9, 132, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 10, 3, eout, &rc);
        flip_app_init();
        CHECK(flip_looper_mode() == FLIP_LOOP_MODE_XL &&
              flip_looper_quant() == FLIP_LOOP_QUANT_BEAT &&
              flip_looper_speed() == 90 && flip_looper_reverse() &&
              flip_app_ui_stub()->metro_bpm == 132 &&
              flip_app_ui_stub()->metro_sig == 3,
              "looper config persists across reboot (slot 92)");
        /* Restore defaults for later sections. */
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 5,
                               FLIP_LOOP_MODE_HI, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 6,
                               FLIP_LOOP_QUANT_OFF, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 7, 100, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 8, 0, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 9, 120, eout, &rc);
        (void)editor_loop_call(FLIP_CMD_SET_LOOP, 10, 4, eout, &rc);
        flip_app_init();
        CHECK(flip_looper_mode() == FLIP_LOOP_MODE_HI &&
              flip_looper_quant() == FLIP_LOOP_QUANT_OFF &&
              flip_app_ui_stub()->metro_bpm == 120,
              "looper defaults restored");
    }

    /* Drum/backing machine (docs/drums.md): METRO rows, editor
     * protocol, footswitch actions, slot-93 persistence. */
    {
        static int16_t din[64], dout_l[64], dout_r[64];
        static uint8_t eout[300];
        uint8_t rc = 0;
        flip_app_init();
        for (int k = 0; k < 3; k++) tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_METRO &&
              flip_app_ui_stub()->drum_sel == 0,
              "METRO default row BPM");
        flip_app_handle_input(0, +10);
        CHECK(flip_app_ui_stub()->metro_bpm == 130,
              "METRO encoder edits BPM on BPM row");
        flip_app_handle_input(0, -10);
        tap_btn(FLIP_BTN_RIGHT); /* DRUMS row */
        flip_app_handle_input(0, +1);
        CHECK(flip_app_ui_stub()->drum_sel == 1 &&
              flip_drum_pattern() == 1,
              "METRO L/R+encoder selects drum pattern");
        tap_btn(FLIP_BTN_RIGHT); /* LEVEL row */
        flip_app_handle_input(0, +10);
        CHECK(flip_drum_level() == 80, "METRO encoder edits level");
        flip_app_handle_input(0, -10);
        tap_btn(FLIP_BTN_LEFT);
        tap_btn(FLIP_BTN_LEFT); /* back to BPM row */
        tap_btn(FLIP_BTN_RIGHT); /* DRUMS row */
        tap_btn(FLIP_BTN_PUSH); /* start backing */
        CHECK(flip_drum_playing() &&
              flip_app_ui_stub()->drum_playing,
              "METRO PUSH on drum row starts backing");
        int peak = 0;
        for (int b = 0; b < 200; b++) {
            memset(din, 0, sizeof(din));
            flip_app_process_block(din, din, dout_l, dout_r, 64);
            for (int i = 0; i < 64; i++)
                if (abs(dout_l[i]) > peak) peak = abs(dout_l[i]);
        }
        CHECK(peak > 6000, "drums audible through app audio path");
        tap_btn(FLIP_BTN_HOME); /* LOOPER: drums keep playing */
        peak = 0;
        for (int b = 0; b < 200; b++) {
            memset(din, 0, sizeof(din));
            flip_app_process_block(din, din, dout_l, dout_r, 64);
            for (int i = 0; i < 64; i++)
                if (abs(dout_l[i]) > peak) peak = abs(dout_l[i]);
        }
        CHECK(flip_app_ui_mode() == UI_LOOPER &&
              flip_drum_playing() && peak > 6000,
              "drums keep playing on other screens");
        /* Editor protocol. */
        CHECK(editor_drum_call(FLIP_CMD_GET_DRUM, 0, 0, eout,
                               &rc) == 16 && eout[0] == 1 &&
              eout[2] == 1 && eout[14] == FLIP_DRUM_PATTERN_COUNT,
              "editor GET_DRUM status payload");
        CHECK(editor_drum_call(FLIP_CMD_SET_DRUM, 2, 3, eout,
                               &rc) == 16 && eout[2] == 3,
              "editor SET_DRUM pattern");
        CHECK(editor_drum_call(FLIP_CMD_SET_DRUM, 2, 99, eout,
                               &rc) == 1 && rc == FLIP_CMD_ERROR &&
              flip_drum_pattern() == 3,
              "editor SET_DRUM bad pattern errors, state kept");
        CHECK(editor_drum_call(FLIP_CMD_SET_DRUM, 3, 101, eout,
                               &rc) == 1 && rc == FLIP_CMD_ERROR,
              "editor SET_DRUM bad level errors");
        (void)editor_drum_call(FLIP_CMD_SET_DRUM, 3, 55, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_DRUM, 4, 12, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_DRUM, 5, 0, eout, &rc);
        CHECK(flip_drum_level() == 55 && flip_drum_swing() == 12 &&
              !flip_drum_fill(),
              "editor SET_DRUM level/swing/fill");
        CHECK(editor_drum_call(FLIP_CMD_SET_DRUM, 6, 500, eout,
                               &rc) == 1 && rc == FLIP_CMD_ERROR,
              "editor SET_DRUM bad bpm errors");
        (void)editor_drum_call(FLIP_CMD_SET_DRUM, 0, 0, eout, &rc);
        CHECK(!flip_drum_playing(), "editor SET_DRUM toggle stops");
        /* Persistence (slot 93): config restores, stopped. */
        flip_app_init();
        CHECK(flip_drum_pattern() == 3 && flip_drum_level() == 55 &&
              flip_drum_swing() == 12 && !flip_drum_fill() &&
              !flip_drum_playing(),
              "drum config persists across reboot (slot 93)");
        /* Footswitch DRUM / DRUM_NEXT actions. */
        flip_footswitch_t cfg = *flip_app_footswitch();
        flip_footswitch_t orig = cfg;
        cfg.action[0] = FLIP_FS_DRUM;
        cfg.action[1] = FLIP_FS_DRUM_NEXT;
        CHECK(flip_app_footswitch_set(&cfg, false) == 0,
              "footswitch drum actions assignable");
        flip_app_midi_cc(20, 127); /* switch A press */
        flip_app_midi_cc(20, 0);
        CHECK(flip_drum_playing(), "footswitch DRUM starts backing");
        flip_app_midi_cc(21, 127); /* switch B: next pattern */
        flip_app_midi_cc(21, 0);
        CHECK(flip_drum_pattern() == 4,
              "footswitch DRUM_NEXT cycles pattern");
        flip_app_midi_cc(20, 127);
        flip_app_midi_cc(20, 0);
        CHECK(!flip_drum_playing(), "footswitch DRUM stops backing");
        (void)flip_app_footswitch_set(&orig, true);
        /* Restore drum defaults for later sections. */
        (void)editor_drum_call(FLIP_CMD_SET_DRUM, 2, 0, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_DRUM, 3, 70, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_DRUM, 4, 0, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_DRUM, 5, 1, eout, &rc);
        flip_app_init();
        CHECK(flip_drum_pattern() == 0 && flip_drum_level() == 70 &&
              flip_drum_swing() == 0 && flip_drum_fill() &&
              !flip_drum_playing(),
              "drum defaults restored");
    }

        /* Drive model switching (stage A): PARA in CHAIN opens
         * the MODEL list, encoder picks, PUSH applies. */
        flip_app_init();
        tap_btn(FLIP_BTN_HOME); /* CHAIN, DRIVE selected */
        uint8_t m0 = flip_app_current_preset()->fx.drive_model;
        tap_btn(FLIP_BTN_PARA);
        CHECK(flip_app_ui_mode() == UI_MODEL,
              "PARA in CHAIN opens MODEL list");
        flip_app_handle_input(0, +1);
        tap_btn(FLIP_BTN_PUSH);
        CHECK(flip_app_ui_mode() == UI_CHAIN &&
              flip_app_current_preset()->fx.drive_model ==
              (m0 + 1u) % FLIP_DRIVE_MODEL_COUNT,
              "MODEL encoder+PUSH applies next drive model");
        tap_btn(FLIP_BTN_PARA);
        flip_app_handle_input(0, +1);
        tap_btn(FLIP_BTN_PUSH);
        tap_btn(FLIP_BTN_PARA);
        flip_app_handle_input(0, +1);
        tap_btn(FLIP_BTN_PUSH);
        tap_btn(FLIP_BTN_PARA);
        flip_app_handle_input(0, +1);
        tap_btn(FLIP_BTN_PUSH);
        tap_btn(FLIP_BTN_PARA);
        flip_app_handle_input(0, +1);
        tap_btn(FLIP_BTN_PUSH);
        tap_btn(FLIP_BTN_PARA);
        flip_app_handle_input(0, +1);
        tap_btn(FLIP_BTN_PUSH);
        tap_btn(FLIP_BTN_PARA);
        flip_app_handle_input(0, +1);
        tap_btn(FLIP_BTN_PUSH);
        CHECK(flip_app_current_preset()->fx.drive_model == m0,
              "drive model wraps through MODEL list (7 models)");
        go_home();
        /* Dialogs/rename/long-press + DLY/REV models. */
        flip_app_init();
        flip_app_edit_param(3); /* dirty */
        tap_btn(FLIP_BTN_RIGHT);
        CHECK(flip_app_ui_stub()->dialog == 1 && flip_preset_slot == 0,
              "unsaved dialog blocks preset switch");
        flip_app_handle_input(0, +1); /* Discard */
        tap_btn(FLIP_BTN_PUSH);
        CHECK(flip_preset_slot == 1 && !flip_app_preset_dirty(),
              "dialog discard switches preset");
        flip_app_edit_param(3);
        tap_btn(FLIP_BTN_LEFT);
        tap_btn(FLIP_BTN_HOME); /* cancel (deferred short HOME) */
        CHECK(flip_app_ui_stub()->dialog == 0 && flip_preset_slot == 1 &&
              flip_app_preset_dirty(),
              "dialog HOME cancels, edits kept");
        /* Long PUSH on HOME opens RENAME; encoder edits char. */
        stub_ms = 1000;
        flip_app_handle_input(FLIP_BTN_PUSH, 0);
        stub_ms += 700;
        flip_app_handle_input(FLIP_BTN_PUSH, 0);
        CHECK(flip_app_ui_mode() == UI_RENAME,
              "long PUSH opens rename");
        flip_app_handle_input(0, 0);
        flip_app_handle_input(0, +1); /* P -> Q in PRAISE DRIVE */
        tap_btn(FLIP_BTN_PUSH);
        CHECK(flip_app_ui_mode() == UI_HOME &&
              flip_app_current_preset()->name[0] == 'Q',
              "rename commit edits preset name");
        /* Long HOME opens save menu; Save clears dirty. */
        stub_ms += 1000;
        flip_app_handle_input(FLIP_BTN_HOME, 0);
        stub_ms += 700;
        flip_app_handle_input(FLIP_BTN_HOME, 0);
        CHECK(flip_app_ui_stub()->dialog == 2,
              "long HOME opens save menu");
        flip_app_handle_input(0, 0);
        tap_btn(FLIP_BTN_PUSH);
        CHECK(!flip_app_preset_dirty(), "save menu saves preset");
        /* DLY/REV models via MODEL list + serialization padding. */
        flip_app_init();
        (void)flip_app_install_choose(FLIP_INSTALL_BACKUP);
        flip_app_handle_input(0, +4); /* DRIVE row2 -> DLY row6 */
        tap_btn(FLIP_BTN_PUSH);
        CHECK(flip_app_ui_mode() == UI_MODEL, "HOME push opens DLY models");
        flip_app_handle_input(0, +2); /* TAPE */
        tap_btn(FLIP_BTN_PUSH);
        CHECK(flip_app_ui_mode() == UI_HOME &&
              flip_app_current_preset()->fx.delay_model == FLIP_DELAY_TAPE,
              "delay model applies, returns HOME");
        {
            flip_preset_data_t pd; static uint8_t buf[FLIP_PRESET_SERIAL_SIZE];
            memset(&pd, 0, sizeof(pd));
            pd.fx.delay_model = 2; pd.fx.reverb_model = 3;
            CHECK(flip_preset_serialize(&pd, buf, sizeof(buf)) ==
                  FLIP_PRESET_SERIAL_SIZE &&
                  flip_preset_deserialize(&pd, buf, sizeof(buf)) == 0 &&
                  pd.fx.delay_model == 2 && pd.fx.reverb_model == 3,
                  "delay/reverb models survive serialization");
        }
    }


    /* ---- AMP/MOD models: real DSP, distinct voicings ---- */
    {
        flip_app_load_preset(0);
        flip_fx_params_t base = flip_app_current_preset()->fx;
        base.enabled = FLIP_FX_DRIVE | FLIP_FX_AMP | FLIP_FX_MOD;
        base.drive = 50; base.master = 80;
        base.mod_rate = 60; base.mod_depth = 80; base.mod_mix = 70;
        int16_t in[FLIP_BLOCK_SIZE], ol[FLIP_BLOCK_SIZE],
                orr[FLIP_BLOCK_SIZE];
        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
            in[i] = (int16_t)(9000.0 * sin(2.0 * 3.14159265 * 220.0 *
                                           (double)i / 44118.0));
        /* Energy signature per model; all must differ + be audible. */
        int64_t sig[FLIP_MOD_MODEL_COUNT + FLIP_AMP_MODEL_COUNT +
                    FLIP_DRIVE_MODEL_COUNT];
        int n_sig = 0;
        for (int kind = 0; kind < 3; kind++) {
            int count = kind == 0 ? FLIP_MOD_MODEL_COUNT :
                        kind == 1 ? FLIP_AMP_MODEL_COUNT :
                                    FLIP_DRIVE_MODEL_COUNT;
            for (int m = 0; m < count; m++) {
                flip_fx_params_t pp = base;
                if (kind == 0) pp.mod_model = (uint8_t)m;
                if (kind == 1) { pp.amp_model = (uint8_t)m;
                                 pp.enabled &= (uint8_t)~FLIP_FX_MOD; }
                if (kind == 2) { pp.drive_model = (uint8_t)m;
                                 pp.enabled &= (uint8_t)~FLIP_FX_MOD; }
                flip_fx_init(&flip_fx, &pp);
                int64_t e = 0;
                for (int blk = 0; blk < 300; blk++) {
                    flip_fx_process(&flip_fx, in, in, ol, orr,
                                    FLIP_BLOCK_SIZE);
                    if (blk >= 100)
                        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                            e += (int64_t)ol[i] * ol[i] +
                                 (int64_t)orr[i] * orr[i] + ol[i];
                }
                sig[n_sig++] = e;
                CHECK(e > 1000000, "AMP/MOD/DRIVE model audible");
            }
        }
        bool distinct = true;
        /* Within each family signatures must differ. */
        const int fam[3][2] = {
            {0, FLIP_MOD_MODEL_COUNT},
            {FLIP_MOD_MODEL_COUNT,
             FLIP_MOD_MODEL_COUNT + FLIP_AMP_MODEL_COUNT},
            {FLIP_MOD_MODEL_COUNT + FLIP_AMP_MODEL_COUNT,
             FLIP_MOD_MODEL_COUNT + FLIP_AMP_MODEL_COUNT +
                 FLIP_DRIVE_MODEL_COUNT}};
        for (int f = 0; f < 3; f++)
            for (int a = fam[f][0]; a < fam[f][1]; a++)
                for (int b = a + 1; b < fam[f][1]; b++)
                    if (sig[a] == sig[b]) distinct = false;
        CHECK(distinct, "MOD/AMP/DRIVE models all sound distinct");
        /* MOD off vs chorus on must differ (stereo width). */
        flip_fx_params_t pp = base;
        pp.enabled &= (uint8_t)~FLIP_FX_MOD;
        flip_fx_init(&flip_fx, &pp);
        int64_t e_off = 0;
        for (int blk = 0; blk < 300; blk++) {
            flip_fx_process(&flip_fx, in, in, ol, orr, FLIP_BLOCK_SIZE);
            if (blk >= 100)
                for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                    e_off += (int64_t)(ol[i] - orr[i]) *
                             (ol[i] - orr[i]);
        }
        CHECK(e_off < sig[0] / 1000 + 1000000,
              "chorus adds stereo difference vs MOD off");
        /* Schema v2 round-trip incl AMP/MOD + legacy v1 load. */
        flip_preset_data_t pd, back;
        static uint8_t buf[FLIP_PRESET_SERIAL_SIZE];
        memset(&pd, 0, sizeof(pd));
        memcpy(pd.name, "MODTEST", 8);
        pd.fx = base; pd.fx.amp_model = FLIP_AMP_TWEED;
        pd.fx.mod_model = FLIP_MOD_FLANGER;
        pd.fx.mod_rate = 37; pd.fx.mod_depth = 61; pd.fx.mod_mix = 43;
        pd.scenes[2] = pd.fx; pd.scenes[2].amp_model = FLIP_AMP_BRIT;
        CHECK(flip_preset_serialize(&pd, buf, sizeof(buf)) ==
              FLIP_PRESET_SERIAL_SIZE && buf[4] == 3 &&
              flip_preset_deserialize(&back, buf, sizeof(buf)) == 0 &&
              back.fx.amp_model == FLIP_AMP_TWEED &&
              back.fx.mod_model == FLIP_MOD_FLANGER &&
              back.fx.mod_rate == 37 && back.fx.mod_depth == 61 &&
              back.fx.mod_mix == 43 &&
              back.scenes[2].amp_model == FLIP_AMP_BRIT,
              "schema v3 round-trips AMP/MOD params");
        /* Hand-built v1 record: PID records + M2 padding. */
        memset(buf, 0, sizeof(buf));
        memcpy(buf, "FLPR", 4); buf[4] = 1; buf[6] = 8;
        memcpy(buf + 8, "LEGACY", 7);
        uint32_t pos = 24;
        for (int set = 0; set < 6; set++) {
            if (set >= 2) buf[pos++] = (set == 3) ? 1 : 0;
            buf[pos++] = 0xFF; /* enabled: EQ bit set in v1 */
            buf[pos++] = 1;    /* dither */
            for (int i = 0; i < 8; i++) buf[pos++] = (uint8_t)i;
            for (uint16_t id = 0; id <= FLIP_PID_OUTPUT_PROFILE; id++) {
                buf[pos++] = (uint8_t)id; buf[pos++] = 0;
                int32_t v = id == FLIP_PID_DRIVE ? 66 :
                            id == FLIP_PID_DELAY_MS ? 420 : 50;
                memcpy(buf + pos, &v, 4); pos += 4;
            }
        }
        buf[736] = 'M'; buf[737] = '2'; buf[738] = 2; buf[739] = 3;
        uint32_t crc = flip_crc32(buf, FLIP_PRESET_SERIAL_SIZE - 4);
        memcpy(buf + FLIP_PRESET_SERIAL_SIZE - 4, &crc, 4);
        CHECK(flip_preset_deserialize(&back, buf, sizeof(buf)) == 0 &&
              back.fx.drive == 66 && back.fx.delay_ms == 420 &&
              back.fx.delay_model == 2 && back.fx.reverb_model == 3 &&
              back.fx.amp_model == FLIP_AMP_CLEAN &&
              !(back.fx.enabled & FLIP_FX_MOD),
              "legacy v1 preset migrates (MOD off, AMP clean)");
        flip_app_load_preset(0);
        /* FUZZ (drive_model 3) must persist + be editor-settable. */
        CHECK(flip_param_meta(FLIP_PID_DRIVE_MODEL)->max ==
                  FLIP_DRIVE_MODEL_COUNT - 1,
              "drive_model PID max covers PREAMP");
        /* 20/20 expansion: PID ranges, clamp, schema round-trip
         * of the last amp/cab IDs (no schema version bump). */
        CHECK(flip_param_meta(FLIP_PID_AMP_MODEL)->max ==
                  FLIP_AMP_MODEL_COUNT - 1 &&
              flip_param_meta(FLIP_PID_CAB_MODEL)->max ==
                  FLIP_CAB_MODEL_COUNT - 1,
              "amp/cab PID max covers all models");
        flip_fx_params_t mp = base;
        CHECK(flip_param_set(&mp, FLIP_PID_AMP_MODEL, 99) == 0 &&
              mp.amp_model == FLIP_AMP_MODEL_COUNT - 1 &&
              flip_param_set(&mp, FLIP_PID_CAB_MODEL, 99) == 0 &&
              mp.cab_model == FLIP_CAB_MODEL_COUNT - 1,
              "amp/cab PID set clamps to last model");
        memset(&pd, 0, sizeof(pd));
        memcpy(pd.name, "MODELS20", 9);
        pd.fx = base;
        pd.fx.amp_model = FLIP_AMP_ACOUSTIC;
        pd.fx.cab_model = FLIP_CAB_AIR_2X12;
        pd.scenes[0] = pd.fx;
        pd.scenes[0].amp_model = FLIP_AMP_DOOM;
        pd.scenes[0].cab_model = FLIP_CAB_IR;
        CHECK(flip_preset_serialize(&pd, buf, sizeof(buf)) ==
                  FLIP_PRESET_SERIAL_SIZE &&
              flip_preset_deserialize(&back, buf, sizeof(buf)) == 0 &&
              back.fx.amp_model == FLIP_AMP_ACOUSTIC &&
              back.fx.cab_model == FLIP_CAB_AIR_2X12 &&
              back.scenes[0].amp_model == FLIP_AMP_DOOM &&
              back.scenes[0].cab_model == FLIP_CAB_IR,
              "schema v3 round-trips new amp/cab IDs, IR stays 3");
    }

    /* ---- Block I: MOD 7 / DLY 9 / REV 7, 2x drive, cab 64 ---- */
    {
        CHECK(FLIP_MOD_MODEL_COUNT == 13 &&
              FLIP_DELAY_MODEL_COUNT == 9 &&
              FLIP_REVERB_MODEL_COUNT == 8,
              "MOD/DLY/REV counts 13/9/8 (SFX set appended)");
        CHECK(flip_param_meta(FLIP_PID_MOD_MODEL)->max == 12 &&
              flip_param_meta(FLIP_PID_DELAY_MODEL)->max == 8 &&
              flip_param_meta(FLIP_PID_REVERB_MODEL)->max == 7,
              "MOD/DLY/REV PID max covers new models");
        flip_fx_params_t base;
        memset(&base, 0, sizeof(base));
        base.enabled = FLIP_FX_DRIVE | FLIP_FX_AMP | FLIP_FX_MOD |
                       FLIP_FX_CAB | FLIP_FX_DELAY | FLIP_FX_REVERB;
        base.input_gain = 55; base.gate = 10; base.comp = 20;
        base.drive = 55; base.drive_model = FLIP_DRIVE_OD;
        base.bass = base.mid = base.treble = 50;
        base.eq_low = base.eq_mid = base.eq_high = 50;
        base.delay_ms = 300; base.delay_fb = 45; base.delay_mix = 40;
        base.reverb_mix = 45; base.reverb_decay = 60;
        base.master = 80; base.mod_rate = 55;
        base.mod_depth = 70; base.mod_mix = 60;
        for (int i = 0; i < 8; i++) base.order[i] = (uint8_t)i;
        /* Schema round-trip of the last new IDs (no version bump). */
        {
            flip_preset_data_t pd, back;
            static uint8_t buf[FLIP_PRESET_SERIAL_SIZE];
            memset(&pd, 0, sizeof(pd));
            memcpy(pd.name, "BLOCKI", 7);
            pd.fx = base;
            pd.fx.mod_model = FLIP_MOD_AUTO_WAH;
            pd.fx.delay_model = FLIP_DELAY_MODULATED;
            pd.fx.reverb_model = FLIP_REVERB_CLOUD;
            pd.scenes[1] = pd.fx;
            pd.scenes[1].mod_model = FLIP_MOD_ROTARY;
            pd.scenes[1].delay_model = FLIP_DELAY_REVERSE;
            pd.scenes[1].reverb_model = FLIP_REVERB_SHIMMER;
            CHECK(flip_preset_serialize(&pd, buf, sizeof(buf)) ==
                      FLIP_PRESET_SERIAL_SIZE &&
                  flip_preset_deserialize(&back, buf, sizeof(buf)) == 0 &&
                  back.fx.mod_model == FLIP_MOD_AUTO_WAH &&
                  back.fx.delay_model == FLIP_DELAY_MODULATED &&
                  back.fx.reverb_model == FLIP_REVERB_CLOUD &&
                  back.scenes[1].mod_model == FLIP_MOD_ROTARY &&
                  back.scenes[1].delay_model == FLIP_DELAY_REVERSE &&
                  back.scenes[1].reverb_model == FLIP_REVERB_SHIMMER,
                  "schema v3 round-trips block I model IDs");
        }
        /* Every MOD/DLY/REV model: audible, bounded, distinct
         * within its family, and tails decay to near-silence
         * (no limit cycle / runaway feedback at fb 45/decay 60). */
        {
            static int16_t in[FLIP_BLOCK_SIZE], sil[FLIP_BLOCK_SIZE];
            static int16_t ol[FLIP_BLOCK_SIZE], orr[FLIP_BLOCK_SIZE];
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++)
                in[i] = (int16_t)(10000.0 *
                    sin(2.0 * 3.14159265 * 220.0 * (double)i / 44118.0) +
                    5000.0 *
                    sin(2.0 * 3.14159265 * 554.0 * (double)i / 44118.0));
            memset(sil, 0, sizeof(sil));
            const int counts[3] = { FLIP_MOD_MODEL_COUNT,
                                    FLIP_DELAY_MODEL_COUNT,
                                    FLIP_REVERB_MODEL_COUNT };
            int64_t sig[FLIP_MOD_MODEL_COUNT + FLIP_DELAY_MODEL_COUNT +
                        FLIP_REVERB_MODEL_COUNT];
            int n_sig = 0;
            bool bounded = true, decays = true, audible = true;
            for (int kind = 0; kind < 3; kind++) {
                for (int m = 0; m < counts[kind]; m++) {
                    flip_fx_params_t pp = base;
                    if (kind == 0) pp.mod_model = (uint8_t)m;
                    if (kind == 1) pp.delay_model = (uint8_t)m;
                    if (kind == 2) pp.reverb_model = (uint8_t)m;
                    flip_fx_init(&flip_fx, &pp);
                    int64_t e = 0;
                    int peak = 0, tail_peak = 0;
                    /* 0.7 s playing, then 3.5 s silence. */
                    for (int blk = 0; blk < 2900; blk++) {
                        flip_fx_process(&flip_fx,
                            blk < 480 ? in : sil,
                            blk < 480 ? in : sil,
                            ol, orr, FLIP_BLOCK_SIZE);
                        for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                            int a = abs((int)ol[i]), b = abs((int)orr[i]);
                            if (a > peak) peak = a;
                            if (b > peak) peak = b;
                            if (blk >= 200 && blk < 480)
                                e += (int64_t)ol[i] * ol[i] +
                                     (int64_t)orr[i] * orr[i] +
                                     3 * (int64_t)ol[i] -
                                     5 * (int64_t)orr[i];
                            if (blk >= 2800) {
                                if (a > tail_peak) tail_peak = a;
                                if (b > tail_peak) tail_peak = b;
                            }
                        }
                    }
                    sig[n_sig++] = e;
                    if (peak >= 32760) bounded = false;
                    if (e < 1000000) audible = false;
                    if (tail_peak > 400) decays = false;
                }
            }
            bool distinct = true;
            const int fam[3][2] = {
                {0, FLIP_MOD_MODEL_COUNT},
                {FLIP_MOD_MODEL_COUNT,
                 FLIP_MOD_MODEL_COUNT + FLIP_DELAY_MODEL_COUNT},
                {FLIP_MOD_MODEL_COUNT + FLIP_DELAY_MODEL_COUNT,
                 FLIP_MOD_MODEL_COUNT + FLIP_DELAY_MODEL_COUNT +
                     FLIP_REVERB_MODEL_COUNT}};
            for (int f = 0; f < 3; f++)
                for (int a = fam[f][0]; a < fam[f][1]; a++)
                    for (int b = a + 1; b < fam[f][1]; b++)
                        if (sig[a] == sig[b]) distinct = false;
            CHECK(audible, "all MOD/DLY/REV models audible");
            CHECK(distinct, "MOD/DLY/REV models distinct in family");
            CHECK(bounded, "MOD/DLY/REV models never hard-clip");
            CHECK(decays, "MOD/DLY/REV tails decay to near-silence");
        }
        /* Anti-aliasing: 5 kHz sine into high-gain DIST/RECTO,
         * DRIVE+AMP only (cab would mask the measurement).
         * Legit harmonics 5/10/15/20 kHz vs fold-down aliases
         * of 25/30/35/40/45 kHz. The 1x path measured about
         * -14 dB alias/legit in simulation; 2x must beat
         * -18 dB through the real chain. */
        {
            flip_fx_params_t pp = base;
            pp.enabled = FLIP_FX_DRIVE | FLIP_FX_AMP;
            pp.drive_model = FLIP_DRIVE_DIST;
            pp.amp_model = FLIP_AMP_RECTO;
            pp.drive = 90; pp.master = 70; pp.input_gain = 60;
            flip_fx_init(&flip_fx, &pp);
            static int16_t in[FLIP_BLOCK_SIZE];
            static int16_t ol[FLIP_BLOCK_SIZE], orr[FLIP_BLOCK_SIZE];
            const double legit_f[4] = {5000, 10000, 15000, 20000};
            const double alias_f[5] = {19118, 14118, 9118, 4118, 882};
            double legit = 0, alias = 0;
            /* Stored output, exact DFT sums at each bin. */
            {
                static int16_t out[22059];
                flip_fx_init(&flip_fx, &pp);
                uint32_t pos = 0;
                for (int blk = 0; blk < 414 && pos < 22059; blk++) {
                    for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                        uint32_t n = (uint32_t)blk * FLIP_BLOCK_SIZE + i;
                        in[i] = (int16_t)(12000.0 * sin(
                            2.0 * 3.141592653589793 * 5000.0 *
                            (double)n / 44118.0));
                    }
                    flip_fx_process(&flip_fx, in, in, ol, orr,
                                    FLIP_BLOCK_SIZE);
                    if (blk < 69) continue;
                    for (uint32_t i = 0; i < FLIP_BLOCK_SIZE &&
                                        pos < 22059; i++)
                        out[pos++] = ol[i];
                }
                legit = alias = 0;
                for (int k = 0; k < 9; k++) {
                    double f = k < 4 ? legit_f[k] : alias_f[k - 4];
                    double re = 0, im = 0;
                    for (uint32_t n = 0; n < pos; n++) {
                        double ph = 2.0 * 3.141592653589793 * f *
                                    (double)n / 44118.0;
                        double y = out[n] / 32768.0;
                        re += y * cos(ph);
                        im -= y * sin(ph);
                    }
                    double power = re * re + im * im;
                    if (k < 4) legit += power; else alias += power;
                }
            }
            double ratio_db = 10.0 * log10(alias / legit);
            printf("  info: drive alias/legit %.1f dB (2x oversampled)\n",
                   ratio_db);
            CHECK(legit > 0 && ratio_db < -18.0,
                  "2x oversampled drive alias below -18 dB");
        }
        /* Cab FIR 64: symmetric, unity DC, centre-weighted. */
        {
            flip_fx_params_t pp = base;
            pp.cab_model = FLIP_CAB_2X12;
            flip_fx_init(&flip_fx, &pp);
            int64_t sum = 0;
            bool sym = true;
            for (int i = 0; i < 64; i++) {
                sum += flip_fx.cab_taps[i];
                int32_t d = flip_fx.cab_taps[i] -
                            flip_fx.cab_taps[63 - i];
                if (d < -4 || d > 4) sym = false;
            }
            double dc = (double)sum / 2097152.0;
            CHECK(sym && dc > 0.99 && dc < 1.01 &&
                  flip_fx.cab_taps[31] > 400000 &&
                  flip_fx.cab_taps[31] > -flip_fx.cab_taps[16] &&
                  flip_fx.cab_taps[0] > -10000 &&
                  flip_fx.cab_taps[0] < 10000,
                  "cab FIR 64 symmetric unity-DC centre-weighted");
        }
    }

    /* KEYS synth: BLE/USB notes sound, sustain holds, release ends. */
    {
        flip_app_init(); flip_app_load_preset(0);
        static int16_t sil[64], ol[64], orr[64];
        memset(sil,0,sizeof(sil));
        flip_app_midi_note(true, 69, 110);
        flip_app_midi_note(true, 73, 100);
        flip_app_midi_note(true, 76, 100);
        CHECK(flip_app_keys_active()==3, "keys polyphony 3 voices");
        int peak=0;
        for(int b=0;b<50;b++){ flip_app_process_block(sil,sil,ol,orr,64);
            for(int i=0;i<64;i++) if(abs(ol[i])>peak) peak=abs(ol[i]); }
        CHECK(peak>1000, "keys audible over silence");
        flip_app_midi_cc(64,127); /* sustain down */
        flip_app_midi_note(false,69,0); flip_app_midi_note(false,73,0);
        flip_app_midi_note(false,76,0);
        for(int b=0;b<50;b++) flip_app_process_block(sil,sil,ol,orr,64);
        CHECK(flip_app_keys_active()==3, "sustain pedal holds voices");
        flip_app_midi_cc(64,0);
        for(int b=0;b<400;b++) flip_app_process_block(sil,sil,ol,orr,64);
        CHECK(flip_app_keys_active()==0, "release ends voices");
        /* BLE-MIDI note packet + USB note packet reach the synth. */
        flip_ble_midi_reset();
        const uint8_t bp[5]={0x80,0x80,0x90,60,100};
        flip_ble_midi_rx_packet(bp,5,NULL,NULL);
        CHECK(flip_app_keys_active()==1, "ble-midi note on");
        CHECK(flip_app_keys_dedicated(),
              "ble keyboard note auto-enters dedicated KEYS");
        const uint8_t up[4]={0x09,0x90,64,100};
        flip_usb_midi_rx_packet(up,test_usb_tx,NULL);
        CHECK(flip_app_keys_active()==2, "usb-midi note on");
        flip_app_midi_cc(123,0);
        for(int b=0;b<400;b++) flip_app_process_block(sil,sil,ol,orr,64);
        CHECK(flip_app_keys_active()==0, "all-notes-off clears keys");
        flip_app_keys_set_dedicated(false);
        flip_app_keys_controller_event(FLIP_KEYS_SRC_BLE, false);
        flip_app_keys_controller_event(FLIP_KEYS_SRC_USB, false);
        flip_app_load_preset(0);
    }

    /* KEYS expanded: editor GET/SET_KEYS, slot-94 persistence,
     * CC27/CC28, footswitch actions, arp through the app path
     * at the metronome tempo. */
    {
        stub_flash_reset();
        flip_app_init(); flip_app_load_preset(0);
        uint8_t eout[64]; uint8_t rc = 0;
        CHECK(editor_drum_call(FLIP_CMD_GET_KEYS, 0, 0, eout,
                               &rc) == 22 && eout[0] == 0 &&
              eout[2] == FLIP_KEYS_SINGLE && eout[6] == 0,
              "editor GET_KEYS default status");
        (void)editor_drum_call(FLIP_CMD_SET_KEYS, 0,
                               FLIP_KEYS_ORGAN, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_KEYS, 1,
                               FLIP_KEYS_BASS, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_KEYS, 2,
                               FLIP_KEYS_SPLIT, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_KEYS, 3, 55, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_KEYS, 7,
                               FLIP_KEYS_ARP_UPDOWN, eout, &rc);
        (void)editor_drum_call(FLIP_CMD_SET_KEYS, 8,
                               FLIP_KEYS_DIV_1_8, eout, &rc);
        CHECK(flip_keys_config()->timbre_a == FLIP_KEYS_ORGAN &&
              flip_keys_config()->mode == FLIP_KEYS_SPLIT &&
              flip_keys_config()->split_note == 55 &&
              flip_keys_config()->arp_mode == FLIP_KEYS_ARP_UPDOWN &&
              flip_keys_config()->arp_div == FLIP_KEYS_DIV_1_8,
              "editor SET_KEYS config applied");
        CHECK(editor_drum_call(FLIP_CMD_SET_KEYS, 0, 99, eout,
                               &rc) == 1 && rc == FLIP_CMD_ERROR &&
              flip_keys_config()->timbre_a == FLIP_KEYS_ORGAN,
              "editor SET_KEYS bad timbre errors, state kept");
        /* Persistence (slot 94) across reboot. */
        flip_app_init();
        CHECK(flip_keys_config()->timbre_a == FLIP_KEYS_ORGAN &&
              flip_keys_config()->mode == FLIP_KEYS_SPLIT &&
              flip_keys_config()->split_note == 55,
              "keys config persists across reboot (slot 94)");
        /* CC27 arp on/off, CC28 next timbre. */
        flip_app_midi_cc(27, 127);
        CHECK(flip_keys_config()->arp_on == 1, "CC27 arp on");
        flip_app_midi_cc(27, 0);
        CHECK(flip_keys_config()->arp_on == 0, "CC27 arp off");
        flip_app_midi_cc(28, 127);
        CHECK(flip_keys_config()->timbre_a == FLIP_KEYS_PAD,
              "CC28 next timbre A");
        /* Arp through the app audio path: held chord cycles. */
        flip_keys_config_t kc;
        flip_keys_config_default(&kc);
        kc.arp_on = 1;
        flip_app_keys_set_config(&kc);
        static int16_t sil2[64], ol2[64], or2[64];
        memset(sil2, 0, sizeof(sil2));
        flip_app_midi_note(true, 60, 100);
        flip_app_midi_note(true, 64, 100);
        int peak = 0;
        for (int b = 0; b < 400; b++) {
            flip_app_process_block(sil2, sil2, ol2, or2, 64);
            for (int i = 0; i < 64; i++)
                if (abs(ol2[i]) > peak) peak = abs(ol2[i]);
        }
        flip_keys_status_t kst;
        flip_keys_status(&kst);
        CHECK(peak > 500 && kst.held == 2 &&
              (kst.arp_note == 60 || kst.arp_note == 64),
              "arp audible through app path at metro tempo");
        flip_app_midi_cc(123, 0);
        /* Footswitch KEYS ARP / KEYS TIMBRE actions. */
        flip_footswitch_t fcfg = *flip_app_footswitch();
        flip_footswitch_t forig = fcfg;
        fcfg.action[0] = FLIP_FS_KEYS_ARP;
        fcfg.action[1] = FLIP_FS_KEYS_NEXT;
        CHECK(flip_app_footswitch_set(&fcfg, false) == 0,
              "footswitch keys actions assignable");
        flip_app_midi_cc(20, 127); flip_app_midi_cc(20, 0);
        CHECK(flip_keys_config()->arp_on == 0,
              "footswitch KEYS ARP toggles arp off");
        flip_app_midi_cc(21, 127); flip_app_midi_cc(21, 0);
        CHECK(flip_keys_config()->timbre_a == FLIP_KEYS_EP_SOFT,
              "footswitch KEYS TIMBRE cycles timbre A");
        (void)flip_app_footswitch_set(&forig, true);
        /* Restore KEYS defaults for later sections. */
        flip_keys_config_default(&kc);
        flip_app_keys_set_config(&kc);
        (void)flip_app_keys_save();
        flip_app_init();
        CHECK(flip_keys_config()->timbre_a == FLIP_KEYS_EP_TINE &&
              flip_keys_config()->arp_on == 0,
              "keys defaults restored");
    }

    /* Dedicated KEYS mode: auto-entry on keyboard detection,
     * guitar chain fully bypassed, manual exit suppression,
     * disconnect exit, CC30/editor/footswitch, auto off. */
    {
        stub_flash_reset();
        flip_app_init(); flip_app_load_preset(0);
        static int16_t gin[64], gol[64], gor[64];
        for (int i = 0; i < 64; i++) gin[i] = 12000; /* loud guitar */
        flip_keys_mode_status_t ms;
        CHECK(!flip_app_keys_dedicated() &&
              flip_keys_config()->auto_enter == 1,
              "dedicated off at boot, auto-enter default on");
        /* Bare controller connect (USB host enumeration) enters. */
        flip_app_keys_controller_event(FLIP_KEYS_SRC_USB, true);
        flip_app_keys_mode_status(&ms);
        CHECK(ms.dedicated && ms.source == FLIP_KEYS_SRC_USB &&
              flip_app_ui_mode() == UI_KEYS,
              "usb controller connect auto-enters, KEYS screen");
        /* Guitar input must not reach the output; synth does. */
        flip_app_midi_note_from(FLIP_KEYS_SRC_USB, true, 69, 110);
        int gpeak = 0;
        for (int b = 0; b < 20; b++) {
            flip_app_process_block(gin, gin, gol, gor, 64);
            for (int i = 0; i < 64; i++)
                if (abs(gol[i]) > gpeak) gpeak = abs(gol[i]);
        }
        CHECK(gpeak > 500, "dedicated synth audible");
        flip_app_midi_cc(123, 0);
        for (int b = 0; b < 400; b++)
            flip_app_process_block(gin, gin, gol, gor, 64);
        int leak = 0;
        for (int b = 0; b < 20; b++) {
            flip_app_process_block(gin, gin, gol, gor, 64);
            for (int i = 0; i < 64; i++)
                if (abs(gol[i]) > leak) leak = abs(gol[i]);
        }
        CHECK(leak == 0, "dedicated mode: guitar chain silent");
        /* Manual exit suppresses re-entry while connected. */
        flip_app_keys_set_dedicated(false);
        flip_app_keys_mode_status(&ms);
        CHECK(!ms.dedicated && ms.auto_suppressed,
              "manual exit suppresses auto re-entry");
        flip_app_midi_note_from(FLIP_KEYS_SRC_USB, true, 60, 100);
        CHECK(!flip_app_keys_dedicated(),
              "note does not re-enter while suppressed");
        flip_app_midi_cc(123, 0);
        /* Disconnect clears suppression; next note re-enters. */
        flip_app_keys_controller_event(FLIP_KEYS_SRC_USB, false);
        flip_app_midi_note_from(FLIP_KEYS_SRC_BLE, true, 62, 100);
        flip_app_keys_mode_status(&ms);
        CHECK(ms.dedicated && ms.source == FLIP_KEYS_SRC_BLE,
              "ble note re-enters after disconnect");
        /* Disconnect of the auto source exits to return screen. */
        flip_app_keys_controller_event(FLIP_KEYS_SRC_BLE, false);
        CHECK(!flip_app_keys_dedicated() &&
              flip_app_ui_mode() == UI_HOME,
              "controller disconnect exits to return screen");
        /* CC30 manual toggle. */
        flip_app_midi_cc(30, 127);
        CHECK(flip_app_keys_dedicated(), "CC30 enters dedicated");
        flip_app_midi_cc(30, 0);
        CHECK(!flip_app_keys_dedicated(), "CC30 exits dedicated");
        /* Editor subops 14/15 + status bytes. */
        uint8_t eout[64]; uint8_t rc = 0;
        (void)editor_drum_call(FLIP_CMD_SET_KEYS, 14, 1, eout, &rc);
        CHECK(flip_app_keys_dedicated() && eout[18] == 1 &&
              eout[19] == 1, "editor SET_KEYS dedicated + status");
        (void)editor_drum_call(FLIP_CMD_SET_KEYS, 15, 0, eout, &rc);
        CHECK(flip_keys_config()->auto_enter == 0 && eout[19] == 0,
              "editor SET_KEYS auto-enter off");
        flip_app_keys_set_dedicated(false);
        flip_app_midi_note_from(FLIP_KEYS_SRC_BLE, true, 65, 100);
        CHECK(!flip_app_keys_dedicated(),
              "auto-enter off: note stays in guitar mode");
        flip_app_midi_cc(123, 0);
        flip_app_keys_controller_event(FLIP_KEYS_SRC_BLE, false);
        /* auto_enter persists (slot 94 v2) across reboot. */
        flip_app_init();
        CHECK(flip_keys_config()->auto_enter == 0 &&
              !flip_app_keys_dedicated(),
              "auto-enter off persists, boot not dedicated");
        /* Footswitch KEYS MODE action. */
        flip_footswitch_t fcfg = *flip_app_footswitch();
        flip_footswitch_t forig = fcfg;
        fcfg.action[0] = FLIP_FS_KEYS_MODE;
        CHECK(flip_app_footswitch_set(&fcfg, false) == 0,
              "footswitch KEYS MODE assignable");
        flip_app_midi_cc(20, 127); flip_app_midi_cc(20, 0);
        CHECK(flip_app_keys_dedicated(),
              "footswitch KEYS MODE enters dedicated");
        flip_app_midi_cc(20, 127); flip_app_midi_cc(20, 0);
        CHECK(!flip_app_keys_dedicated(),
              "footswitch KEYS MODE exits dedicated");
        (void)flip_app_footswitch_set(&forig, true);
        /* Restore defaults for later sections. */
        flip_keys_config_t kc;
        flip_keys_config_default(&kc);
        flip_app_keys_set_config(&kc);
        (void)flip_app_keys_save();
        flip_app_init();
    }

    /* Automation: LFO/envelope move the heard params, stored
     * base untouched, off restores, config persists in the
     * preset record (AU extension), footswitch toggles. */
    {
        stub_flash_reset();
        flip_app_init(); flip_app_load_preset(0);
        static int16_t ain[64], aol[64], aor[64];
        memset(ain, 0, sizeof(ain));
        uint8_t base_mix = flip_app_current_preset()->fx.delay_mix;
        /* Editor SET_PARAM drives automation PIDs. */
        flip_proto_msg_t msg; uint8_t rc = 0; uint8_t eout[64];
        memset(&msg, 0, sizeof(msg));
        msg.cmd = FLIP_CMD_SET_PARAM; msg.len = 6;
        msg.payload[0] = FLIP_PID_AUTO_LFO_TARGET;
        msg.payload[2] = FLIP_PID_DELAY_MIX;
        CHECK(flip_app_editor_handle(&msg, &rc, eout,
                                     sizeof(eout)) == 6 &&
              flip_app_current_preset()->fx.auto_cfg.lfo_target ==
                  FLIP_PID_DELAY_MIX,
              "editor SET_PARAM auto target");
        /* LFO on, fast + deep: heard delay_mix must swing
         * both sides of base while stored base stays put. */
        flip_app_auto_lfo_toggle();
        msg.payload[0] = FLIP_PID_AUTO_LFO_RATE; msg.payload[2] = 100;
        (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        msg.payload[0] = FLIP_PID_AUTO_LFO_DEPTH; msg.payload[2] = 100;
        (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        int lo = 1000, hi = -1;
        for (int b = 0; b < 2000; b++) {
            flip_app_process_block(ain, ain, aol, aor, 64);
            int heard = flip_fx.params.delay_mix;
            if (heard < lo) lo = heard;
            if (heard > hi) hi = heard;
        }
        CHECK(hi > base_mix + 20 && lo < base_mix - 5,
              "LFO swings heard delay_mix around base");
        CHECK(flip_app_current_preset()->fx.delay_mix == base_mix,
              "automation never writes stored base");
        flip_app_auto_lfo_toggle(); /* off: base restored */
        for (int b = 0; b < 10; b++)
            flip_app_process_block(ain, ain, aol, aor, 64);
        CHECK(flip_fx.params.delay_mix == base_mix,
              "LFO off restores base exactly");
        /* Envelope: loud input pushes drive up (depth +100),
         * silence lets it fall back. */
        uint8_t base_drive = flip_app_current_preset()->fx.drive;
        flip_app_auto_env_toggle();
        msg.payload[0] = FLIP_PID_AUTO_ENV_TARGET;
        msg.payload[2] = FLIP_PID_DRIVE;
        (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        msg.payload[0] = FLIP_PID_AUTO_ENV_DEPTH;
        msg.payload[2] = 100; /* +100 signed */
        (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        msg.payload[0] = FLIP_PID_AUTO_ENV_SENS;
        msg.payload[2] = 100;
        (void)flip_app_editor_handle(&msg, &rc, eout, sizeof(eout));
        for (int i = 0; i < 64; i++) ain[i] = 20000;
        for (int b = 0; b < 500; b++)
            flip_app_process_block(ain, ain, aol, aor, 64);
        CHECK(flip_fx.params.drive > base_drive + 30,
              "envelope pushes heard drive with loud input");
        memset(ain, 0, sizeof(ain));
        for (int b = 0; b < 3000; b++)
            flip_app_process_block(ain, ain, aol, aor, 64);
        CHECK(flip_fx.params.drive <= base_drive + 5,
              "envelope releases back toward base");
        /* Persistence: save preset, reboot, config restored. */
        CHECK(flip_app_save_preset() == 0, "auto preset saved");
        flip_app_init();
        CHECK(flip_app_current_preset()->fx.auto_cfg.env_on == 1 &&
              flip_app_current_preset()->fx.auto_cfg.env_target ==
                  FLIP_PID_DRIVE &&
              flip_app_current_preset()->fx.auto_cfg.lfo_rate == 100,
              "automation config persists in preset (AU ext)");
        /* Footswitch AUTO LFO / AUTO ENV actions. */
        flip_footswitch_t fcfg = *flip_app_footswitch();
        flip_footswitch_t forig = fcfg;
        fcfg.action[0] = FLIP_FS_AUTO_LFO;
        fcfg.action[1] = FLIP_FS_AUTO_ENV;
        CHECK(flip_app_footswitch_set(&fcfg, false) == 0,
              "footswitch auto actions assignable");
        flip_app_midi_cc(20, 127); flip_app_midi_cc(20, 0);
        CHECK(flip_app_current_preset()->fx.auto_cfg.lfo_on == 1,
              "footswitch AUTO LFO toggles on");
        flip_app_midi_cc(21, 127); flip_app_midi_cc(21, 0);
        CHECK(flip_app_current_preset()->fx.auto_cfg.env_on == 0,
              "footswitch AUTO ENV toggles off");
        (void)flip_app_footswitch_set(&forig, true);
        flip_app_load_preset(1); /* leave P01 saved config behind */
    }

    /* ---- Block L: expression cal, hold, clock, spillover ---- */
    {
        stub_flash_reset();
        stub_ms = 100000;
        flip_app_init();
        flip_app_load_preset(1);
        /* Calibration: pedal only reaches CC 20..110. */
        flip_footswitch_t cfg = *flip_app_footswitch();
        cfg.expr_min = 20; cfg.expr_max = 110;
        cfg.expr_curve = FLIP_EXPR_CURVE_LINEAR;
        cfg.expr_pid = FLIP_PID_MASTER;
        CHECK(flip_app_footswitch_set(&cfg, true) == 0,
              "expr cal config accepted");
        flip_app_midi_cc(11, 20);
        CHECK(flip_app_expression_permille() == 0 &&
              flip_app_current_preset()->fx.master == 0,
              "expr heel at cal min = 0");
        flip_app_midi_cc(11, 110);
        CHECK(flip_app_expression_permille() == 1000 &&
              flip_app_current_preset()->fx.master == 100,
              "expr toe at cal max = full");
        flip_app_midi_cc(11, 65); /* midpoint of 20..110 */
        CHECK(flip_app_expression_permille() >= 490 &&
              flip_app_expression_permille() <= 510,
              "expr cal midpoint ~500 permille");
        flip_app_midi_cc(11, 0); /* below heel clamps */
        CHECK(flip_app_expression_permille() == 0,
              "expr below heel clamps to 0");
        /* Curves fix endpoints, bend the middle. */
        cfg = *flip_app_footswitch();
        cfg.expr_curve = FLIP_EXPR_CURVE_EXP;
        (void)flip_app_footswitch_set(&cfg, false);
        flip_app_midi_cc(11, 65);
        CHECK(flip_app_expression_permille() < 400,
              "expr EXP curve softens low end");
        cfg.expr_curve = FLIP_EXPR_CURVE_SOFT;
        (void)flip_app_footswitch_set(&cfg, false);
        flip_app_midi_cc(11, 65);
        CHECK(flip_app_expression_permille() > 600,
              "expr SOFT curve lifts low end");
        cfg.expr_min = 100; cfg.expr_max = 104; /* span < 8 */
        CHECK(flip_app_footswitch_set(&cfg, false) == -1,
              "expr cal degenerate span rejected");
        /* Persistence across reboot (record v2). */
        cfg = *flip_app_footswitch();
        cfg.expr_min = 20; cfg.expr_max = 110;
        cfg.expr_curve = FLIP_EXPR_CURVE_LINEAR;
        cfg.hold_action[1] = FLIP_FS_TUNER;
        (void)flip_app_footswitch_set(&cfg, true);
        flip_app_init();
        CHECK(flip_app_footswitch()->expr_min == 20 &&
              flip_app_footswitch()->expr_max == 110 &&
              flip_app_footswitch()->hold_action[1] == FLIP_FS_TUNER,
              "expr cal + hold persist (slot 125 v2)");

        /* Hold: B tap = preset+, hold = tuner. Short press
         * defers to release; long press fires hold once and
         * the tap never fires. */
        flip_app_load_preset(1);
        stub_ms = 200000;
        flip_app_midi_cc(21, 127); /* press B */
        CHECK(flip_preset_slot == 1,
              "hold-assigned tap deferred on press");
        stub_ms += 200;
        flip_app_midi_cc(21, 0); /* short release -> tap */
        CHECK(flip_preset_slot == 2, "short release fires tap");
        flip_app_midi_cc(21, 127);
        stub_ms += 700;
        flip_app_footswitch_poll(stub_ms);
        CHECK(flip_app_ui_mode() == UI_TUNER &&
              flip_preset_slot == 2,
              "hold fires hold action, not tap");
        flip_app_footswitch_poll(stub_ms + 5000);
        flip_app_midi_cc(21, 0); /* release after hold: nothing */
        CHECK(flip_app_ui_mode() == UI_TUNER &&
              flip_preset_slot == 2,
              "release after hold fires nothing");
        /* No-hold switch still fires on press (legacy). */
        flip_app_midi_cc(20, 127); /* A preset- */
        CHECK(flip_preset_slot == 1, "no-hold tap fires on press");
        go_home();

        /* MIDI clock: 120 BPM = 500 ms beat, 24 clocks/beat.
         * Feed start + 49 clocks at 500/24 ms spacing via
         * integer ms (beat boundaries exact at 500/1000). */
        flip_app_load_preset(1);
        flip_app_midi_realtime(0xFA, 300000);
        for (int i = 0; i <= 24; i++)
            flip_app_midi_realtime(0xF8,
                300000u + (uint32_t)((i * 500) / 24));
        CHECK(flip_app_midi_clock_locked() &&
              flip_app_midi_clock_bpm() == 120,
              "midi clock locks exact on first full beat");
        for (int i = 25; i <= 48; i++)
            flip_app_midi_realtime(0xF8,
                300000u + (uint32_t)((i * 500) / 24));
        CHECK(flip_app_midi_clock_locked() &&
              flip_app_midi_clock_bpm() == 120 &&
              flip_app_current_preset()->fx.delay_ms == 500 &&
              flip_app_ui_stub()->metro_bpm == 120,
              "midi clock 120bpm syncs delay+metro");
        flip_app_midi_realtime(0xFC, 301100);
        CHECK(!flip_app_midi_clock_locked(),
              "midi clock stop unlocks");
        /* Tap tempo unlocks clock and syncs metro too. */
        flip_app_tap_tempo(400000);
        flip_app_tap_tempo(400400);
        CHECK(flip_app_current_preset()->fx.delay_ms == 400 &&
              flip_app_ui_stub()->metro_bpm == 150,
              "tap tempo syncs delay+metro (150bpm)");
        /* Footswitch TAP TEMPO action. */
        cfg = *flip_app_footswitch();
        cfg.action[3] = FLIP_FS_TAP_TEMPO;
        cfg.hold_action[3] = FLIP_FS_NONE;
        (void)flip_app_footswitch_set(&cfg, false);
        stub_ms = 500000;
        flip_app_midi_cc(23, 127);
        stub_ms = 500600;
        flip_app_midi_cc(23, 127);
        CHECK(flip_app_current_preset()->fx.delay_ms == 600 &&
              flip_app_ui_stub()->metro_bpm == 100,
              "footswitch tap tempo action");
        /* Double-tap: A tap = preset-, double = tuner. Single
         * tap defers 350 ms; second press fires double only. */
        cfg = *flip_app_footswitch();
        cfg.action[0] = FLIP_FS_PRESET_PREV;
        cfg.hold_action[0] = FLIP_FS_NONE;
        cfg.double_action[0] = FLIP_FS_TUNER;
        (void)flip_app_footswitch_set(&cfg, true);
        flip_app_load_preset(2);
        go_home();
        stub_ms = 700000;
        flip_app_midi_cc(20, 127);
        stub_ms += 100;
        flip_app_midi_cc(20, 0);
        CHECK(flip_preset_slot == 2,
              "double-assigned tap deferred on release");
        stub_ms += 400;
        flip_app_footswitch_poll(stub_ms);
        CHECK(flip_preset_slot == 1,
              "double window expiry fires tap");
        flip_app_midi_cc(20, 127);
        stub_ms += 100;
        flip_app_midi_cc(20, 0);
        stub_ms += 100;
        flip_app_midi_cc(20, 127); /* second press: double */
        CHECK(flip_app_ui_mode() == UI_TUNER &&
              flip_preset_slot == 1,
              "second press fires double, not tap");
        flip_app_midi_cc(20, 0);
        stub_ms += 1000;
        flip_app_footswitch_poll(stub_ms);
        CHECK(flip_preset_slot == 1,
              "no deferred tap after double");
        go_home();
        /* MIDI learn: param binding, switch CC pairing,
         * expression CC, persistence (record v4). */
        CHECK(flip_app_midi_learn_arm(FLIP_LEARN_PARAM,
                                      FLIP_PID_DRIVE) == 0 &&
              flip_app_midi_learn_kind() == FLIP_LEARN_PARAM,
              "learn arm param");
        flip_app_midi_cc(20, 127); /* switch CC: stays armed */
        CHECK(flip_app_midi_learn_kind() == FLIP_LEARN_PARAM,
              "learn ignores switch CC for param target");
        flip_app_midi_cc(85, 64); /* capture CC85 -> drive */
        CHECK(flip_app_midi_learn_kind() == FLIP_LEARN_NONE &&
              flip_app_current_preset()->fx.drive >= 40,
              "learn captures CC by pressing/sending");
        flip_app_midi_cc(85, 127);
        CHECK(flip_app_current_preset()->fx.drive == 100,
              "learned CC drives parameter");
        CHECK(flip_app_midi_learn_arm(FLIP_LEARN_SWITCH, 0) == 0,
              "learn arm switch A");
        flip_app_midi_cc(90, 0); /* release: still armed */
        CHECK(flip_app_midi_learn_kind() == FLIP_LEARN_SWITCH,
              "switch learn waits for press");
        flip_app_midi_cc(90, 127); /* Chocolate on CC90 */
        CHECK(flip_app_footswitch()->switch_cc[0] == 90,
              "switch learn pairs non-default Chocolate CC");
        flip_app_load_preset(2);
        stub_ms += 1000;
        flip_app_midi_cc(90, 127);
        stub_ms += 100;
        flip_app_midi_cc(90, 0);
        stub_ms += 400;
        flip_app_footswitch_poll(stub_ms);
        CHECK(flip_preset_slot == 1,
              "learned switch CC fires its action");
        CHECK(flip_app_midi_learn_arm(FLIP_LEARN_EXPRESSION, 0) == 0,
              "learn arm expression");
        flip_app_midi_cc(86, 100);
        CHECK(flip_app_footswitch()->expr_cc == 86,
              "expression learn captures pedal CC");
        flip_app_init(); /* reboot: v4 record persists */
        CHECK(flip_app_footswitch()->switch_cc[0] == 90 &&
              flip_app_footswitch()->expr_cc == 86 &&
              flip_app_footswitch()->double_action[0] ==
                  FLIP_FS_TUNER &&
              flip_app_footswitch()->learn_cc[0] == 85,
              "learn/double/switch-cc persist (slot 125 v4)");
        /* Restore defaults for later sections. */
        cfg = *flip_app_footswitch();
        cfg.switch_cc[0] = 20;
        cfg.expr_cc = 11;
        cfg.double_action[0] = FLIP_FS_NONE;
        (void)flip_app_footswitch_set(&cfg, true);
        (void)flip_app_midi_learn_clear();
        /* Whammy footswitch: held bends, release returns. */
        cfg = *flip_app_footswitch();
        cfg.action[3] = FLIP_FS_WHAMMY;
        cfg.hold_action[3] = FLIP_FS_NONE;
        cfg.double_action[3] = FLIP_FS_NONE;
        (void)flip_app_footswitch_set(&cfg, false);
        flip_app_load_preset(0);
        flip_app_midi_cc(23, 127);
        CHECK(flip_app_current_preset()->fx.pitch.mode ==
                  FLIP_PITCH_WHAMMY &&
              flip_app_current_preset()->fx.pitch.on == 1 &&
              flip_app_current_preset()->fx.pitch.bend == 100,
              "whammy held: mode on, bend full");
        flip_app_midi_cc(23, 0);
        CHECK(flip_app_current_preset()->fx.pitch.bend == 0,
              "whammy release: bend returns");
        flip_app_midi_cc(29, 127); /* CC29 = pitch bend */
        CHECK(flip_app_current_preset()->fx.pitch.bend == 100,
              "CC29 drives whammy bend");
        flip_app_midi_cc(29, 0);
        /* Device status for editor battery/diagnostics. */
        {
            flip_proto_msg_t msg; uint8_t rc, out[64];
            memset(&msg, 0, sizeof(msg));
            msg.cmd = FLIP_CMD_GET_DEVICE_STATUS;
            CHECK(flip_app_editor_handle(&msg, &rc, out,
                                         sizeof(out)) == 20 &&
                  rc == FLIP_CMD_RESPONSE,
                  "editor GET_DEVICE_STATUS (battery/cpu) 20 B");
        }
        /* Re-lock MIDI clock at 120 BPM (the learn block
         * rebooted the app, clearing clock state). */
        flip_app_midi_realtime(0xFA, 610000);
        for (int i = 0; i <= 24; i++)
            flip_app_midi_realtime(0xF8,
                610000u + (uint32_t)((i * 500) / 24));
        /* BLE realtime clock byte reaches the app. */
        flip_ble_midi_reset();
        const uint8_t clk_pkt[3] = {0x80, 0x80, 0xF8};
        stub_ms = 600000;
        flip_ble_midi_rx_packet(clk_pkt, 3, NULL, NULL);
        CHECK(flip_app_midi_clock_bpm() == 120,
              "ble realtime clock dispatched (bpm kept)");

        /* Spillover + gapless: excite delay/reverb, switch to
         * a preset with both disabled; tail must keep ringing
         * in silence, and the switch click must stay near the
         * steady-state sample delta. */
        {
            static flip_fx_chain_t fx2;
            flip_fx_params_t pa, pb;
            memset(&pa, 0, sizeof(pa));
            pa.enabled = FLIP_FX_ALL; pa.input_gain = 50;
            pa.bass = pa.mid = pa.treble = 50;
            pa.eq_low = pa.eq_mid = pa.eq_high = 50;
            pa.delay_ms = 250; pa.delay_fb = 55; pa.delay_mix = 60;
            pa.reverb_mix = 60; pa.reverb_decay = 70; pa.master = 80;
            pa.mod_rate = 30; pa.mod_depth = 30; pa.mod_mix = 20;
            for (int i = 0; i < 8; i++) pa.order[i] = (uint8_t)i;
            pb = pa;
            pb.enabled &= (uint8_t)~(FLIP_FX_DELAY | FLIP_FX_REVERB |
                                     FLIP_FX_MOD);
            flip_fx_init(&fx2, &pa);
            int16_t in[64], ol[64], orr[64];
            for (int blk = 0; blk < 200; blk++) {
                for (int i = 0; i < 64; i++) {
                    double t = (blk * 64 + i) / 44118.0;
                    in[i] = (int16_t)(12000 *
                        sin(2 * 3.14159265 * 220 * t) * exp(-t * 2));
                }
                flip_fx_process(&fx2, in, in, ol, orr, 64);
            }
            flip_fx_preset_switch(&fx2, &pb);
            CHECK(flip_fx_spillover_active(&fx2),
                  "spillover armed on switch to delay/rev off");
            memset(in, 0, sizeof(in));
            int peak = 0;
            for (int blk = 0; blk < 700; blk++) {
                flip_fx_process(&fx2, in, in, ol, orr, 64);
                if (blk < 40) continue; /* past filter ring */
                for (int i = 0; i < 64; i++)
                    if (abs(ol[i]) > peak) peak = abs(ol[i]);
            }
            printf("  spillover tail peak=%d (cut was 35)\n", peak);
            CHECK(peak > 500, "spillover tail rings after switch");
            /* Gapless click measure. */
            pa.enabled &= (uint8_t)~(FLIP_FX_DELAY | FLIP_FX_REVERB |
                                     FLIP_FX_MOD);
            pb = pa; pb.master = 15; pb.drive = 90;
            pb.drive_model = 2; pb.amp_model = 5;
            flip_fx_init(&fx2, &pa);
            int prev = 0, maxd = 0, maxref = 0;
            for (int blk = 0; blk < 400; blk++) {
                if (blk == 200) flip_fx_preset_switch(&fx2, &pb);
                for (int i = 0; i < 64; i++) {
                    double t = (blk * 64 + i) / 44118.0;
                    in[i] = (int16_t)(10000 *
                        sin(2 * 3.14159265 * 110 * t));
                }
                flip_fx_process(&fx2, in, in, ol, orr, 64);
                for (int i = 0; i < 64; i++) {
                    int d = abs(ol[i] - prev);
                    if (blk >= 190 && blk < 200 && d > maxref)
                        maxref = d;
                    if (blk >= 200 && blk < 210 && d > maxd)
                        maxd = d;
                    prev = ol[i];
                }
            }
            printf("  gapless delta steady=%d switch=%d "
                   "(was 1661)\n", maxref, maxd);
            CHECK(maxd < maxref * 3,
                  "gapless switch delta near steady state");
        }
        /* CONNECT EXP CAL capture flow. */
        stub_flash_reset();
        flip_app_init();
        go_home();
        for (int i = 0; i < 16 && flip_app_ui_mode() != UI_CONNECT; i++)
            tap_btn(FLIP_BTN_HOME);
        flip_app_handle_input(0, 11); /* EXP CAL row */
        CHECK(flip_app_ui_stub()->connect_sel == 11,
              "CONNECT EXP CAL row reachable");
        flip_app_midi_cc(11, 18); /* heel position */
        tap_btn(FLIP_BTN_PUSH);   /* start */
        CHECK(flip_app_expr_cal_stage() == 1, "exp cal heel stage");
        tap_btn(FLIP_BTN_PUSH);   /* capture heel 18 */
        CHECK(flip_app_expr_cal_stage() == 2, "exp cal toe stage");
        flip_app_midi_cc(11, 112); /* toe position */
        tap_btn(FLIP_BTN_PUSH);    /* capture toe, apply */
        CHECK(flip_app_expr_cal_stage() == 0 &&
              flip_app_footswitch()->expr_min == 18 &&
              flip_app_footswitch()->expr_max == 112,
              "exp cal capture applies heel/toe");
        flip_app_render_ui();
        go_home();
    }
    /* ---- SBC frame layer (BT audio): real encoder vectors ----
     * Frames below are verbatim ffmpeg SBC encoder output
     * (2026-12-23): joint stereo 44.1 kHz bitpool 5, mono
     * 44.1 kHz bitpool 19, stereo 44.1 kHz bitpool 29. They pin
     * the frame-length formula and the CRC-8 (init 0x0F, covering
     * header + join bits + scale factors). Transport/decoder are
     * UNVERIFIED/absent -- this only proves the frame boundary. */
    {
        static const uint8_t joint[] = {
            0x9c,0xbd,0x05,0xe6,0xfe,0xb5,0x43,0x23,0x22,0x00,0x00,
            0x00,0x02,0x7b,0xdf,0x09,0x5f,0x59,0xb4,0x98,0x72,0x90,0xeb};
        static const uint8_t mono[] = {
            0x9c,0xb1,0x13,0x3d,0xb6,0x53,0x33,0x23,0x7f,0x76,0xb0,
            0x0e,0xd6,0x09,0xda,0xc4,0xc3,0x1a,0x39,0xb1,0xc0,0x72,
            0x3f,0x61,0xaf,0xc3,0xb5,0xd6,0x76,0xb3,0xce,0xd5,0x7d,
            0xda,0x94,0x3b,0x50,0x67,0x6a,0x04,0xed,0x47,0x5d,0xaa,
            0x83,0xb5};
        static const uint8_t stereo[] = {
            0x9c,0xb9,0x1d,0x88,0xb5,0x43,0x23,0x22,0xb5,0x43,0x23,
            0x22,0x7f,0xb6,0xfe,0xdc,0x01,0xb7,0xf6,0xe0,0x8d,0xc0,
            0xb7,0x0d,0x8e,0x1a,0x39,0x8c,0xd3,0x13,0x62,0x04,0xc4,
            0x13,0x63,0x1e,0xc4,0x7a,0xb6,0xf5,0x5b,0xbd,0x37,0x78,
            0xdc,0xad,0xb9,0x56,0xda,0x4d,0xb4,0x36,0x83,0x6d,0x05,
            0xb2,0x9b,0x65,0x2d,0x93,0x9b,0x26,0x6c,0xe8,0xd9,0xcb,
            0x6b,0xc6,0xd7,0x9b};
        flip_sbc_info_t info;
        CHECK(flip_sbc_parse(joint, sizeof(joint), &info) == FLIP_SBC_OK
              && info.channel_mode == FLIP_SBC_JOINT_STEREO
              && info.sample_rate == 44100 && info.bitpool == 5
              && info.blocks == 16 && info.subbands == 8
              && info.channels == 2 && info.frame_len == sizeof(joint)
              && info.samples == 128, "sbc joint frame parses + CRC");
        CHECK(flip_sbc_parse(mono, sizeof(mono), &info) == FLIP_SBC_OK
              && info.channel_mode == FLIP_SBC_MONO
              && info.channels == 1 && info.bitpool == 19
              && info.frame_len == sizeof(mono), "sbc mono frame");
        CHECK(flip_sbc_parse(stereo, sizeof(stereo), &info) == FLIP_SBC_OK
              && info.channel_mode == FLIP_SBC_STEREO
              && info.bitpool == 29
              && info.frame_len == sizeof(stereo), "sbc stereo frame");
        /* stream walk: concatenated frames split exactly */
        uint8_t stream[sizeof(joint) + sizeof(mono) + sizeof(stereo)];
        memcpy(stream, joint, sizeof(joint));
        memcpy(stream + sizeof(joint), mono, sizeof(mono));
        memcpy(stream + sizeof(joint) + sizeof(mono), stereo,
               sizeof(stereo));
        uint16_t at = 0; int frames = 0;
        while (at < sizeof(stream)
               && flip_sbc_parse(stream + at,
                                 (uint16_t)(sizeof(stream) - at),
                                 &info) == FLIP_SBC_OK) {
            at = (uint16_t)(at + info.frame_len);
            frames++;
        }
        CHECK(frames == 3 && at == sizeof(stream), "sbc stream walk");
        /* rejections are named, never guessed */
        uint8_t bad[sizeof(joint)];
        memcpy(bad, joint, sizeof(bad)); bad[0] = 0x00;
        CHECK(flip_sbc_parse(bad, sizeof(bad), &info)
              == FLIP_SBC_BAD_SYNC, "sbc bad sync");
        memcpy(bad, joint, sizeof(bad)); bad[2] = 1;
        CHECK(flip_sbc_parse(bad, sizeof(bad), &info)
              == FLIP_SBC_BAD_BITPOOL, "sbc bitpool below spec");
        memcpy(bad, joint, sizeof(bad)); bad[2] = 251;
        CHECK(flip_sbc_parse(bad, sizeof(bad), &info)
              == FLIP_SBC_BAD_BITPOOL, "sbc bitpool above spec");
        memcpy(bad, joint, sizeof(bad)); bad[5] ^= 0x40; /* scale factor */
        CHECK(flip_sbc_parse(bad, sizeof(bad), &info)
              == FLIP_SBC_BAD_CRC, "sbc corrupt scale factor caught");
        memcpy(bad, joint, sizeof(bad)); bad[4] ^= 0x80; /* join bit */
        CHECK(flip_sbc_parse(bad, sizeof(bad), &info)
              == FLIP_SBC_BAD_CRC, "sbc corrupt join bit caught");
        CHECK(flip_sbc_parse(joint, 10, &info) == FLIP_SBC_SHORT
              && info.frame_len == sizeof(joint),
              "sbc short frame reports needed length");
        CHECK(flip_sbc_parse(joint, 2, &info) == FLIP_SBC_SHORT
              && flip_sbc_parse(NULL, 0, &info) == FLIP_SBC_SHORT,
              "sbc truncated header");
    }

    /* ---- Pitch/harmonizer (docs/pitch.md) ---- */
    {
        flip_app_load_preset(0);
        const flip_pitch_params_t *pc =
            &flip_app_current_preset()->fx.pitch;
        CHECK(pc->on == 0 && pc->mode == FLIP_PITCH_OCT_UP &&
              pc->mix == 50 && pc->key == 0 &&
              pc->scale == FLIP_PITCH_SCALE_MAJOR,
              "pitch factory defaults off/oct-up/50/C/major");
        CHECK(flip_param_count() == 62, "62 PIDs with split duplicates");
        CHECK(strcmp(flip_app_footswitch_action_name(FLIP_FS_PITCH),
                     "PITCH") == 0 &&
              strcmp(flip_app_footswitch_action_name(FLIP_FS_PITCH_NEXT),
                     "PITCH MODE") == 0,
              "pitch footswitch action names");

        /* Record roundtrip: distinct pitch per param set. */
        static flip_preset_data_t pd, pd2;
        static uint8_t rec[FLIP_PRESET_SERIAL_SIZE];
        memset(&pd, 0, sizeof(pd));
        memcpy(pd.name, "HARM", 5);
        pd.fx = pd.fx_b = flip_app_current_preset()->fx;
        for (int i = 0; i < FLIP_SCENE_COUNT; i++) {
            pd.scenes[i] = pd.fx;
            pd.scene_enabled[i] = 1;
        }
        pd.fx.pitch = (flip_pitch_params_t){1, FLIP_PITCH_THIRD_UP,
                                            65, 9, FLIP_PITCH_SCALE_MINOR, 0, -2};
        pd.fx_b.pitch = (flip_pitch_params_t){1, FLIP_PITCH_FIFTH_UP,
                                              30, 9, FLIP_PITCH_SCALE_MINOR, 0, -2};
        pd.scenes[2].pitch = (flip_pitch_params_t){0, FLIP_PITCH_OCT_DOWN,
                                                   80, 4, FLIP_PITCH_SCALE_CHROMATIC, 0, -2};
        CHECK(flip_preset_serialize(&pd, rec, sizeof(rec)) ==
              FLIP_PRESET_SERIAL_SIZE, "pitch record serializes");
        CHECK(rec[288] == 'P' && rec[289] == 'H' && rec[290] == 1,
              "pitch PH extension at offset 288");
        CHECK(flip_preset_deserialize(&pd2, rec, sizeof(rec)) == 0,
              "pitch record deserializes");
        CHECK(pd2.fx.pitch.on == 1 &&
              pd2.fx.pitch.mode == FLIP_PITCH_THIRD_UP &&
              pd2.fx.pitch.mix == 65 && pd2.fx.pitch.key == 9 &&
              pd2.fx.pitch.scale == FLIP_PITCH_SCALE_MINOR &&
              pd2.fx_b.pitch.mode == FLIP_PITCH_FIFTH_UP &&
              pd2.fx_b.pitch.mix == 30 &&
              pd2.scenes[2].pitch.mode == FLIP_PITCH_OCT_DOWN &&
              pd2.scenes[2].pitch.mix == 80 &&
              pd2.scenes[0].pitch.mode == FLIP_PITCH_OCT_UP &&
              pd2.scenes[2].pitch.key == 4,
              "pitch roundtrip fx/fx_b/scenes");
        /* Pre-pitch record: extension zeroed -> defaults. */
        memset(rec + 288, 0, 33);
        uint32_t crc = flip_crc32(rec, FLIP_PRESET_SERIAL_SIZE - 4);
        memcpy(rec + FLIP_PRESET_SERIAL_SIZE - 4, &crc, 4);
        CHECK(flip_preset_deserialize(&pd2, rec, sizeof(rec)) == 0 &&
              pd2.fx.pitch.on == 0 &&
              pd2.fx.pitch.mode == FLIP_PITCH_OCT_UP &&
              pd2.fx.pitch.mix == 50,
              "pre-pitch record loads pitch defaults");
        /* Wild extension values clamp, never reject the preset. */
        rec[288] = 'P'; rec[289] = 'H'; rec[290] = 1;
        rec[291] = 7; rec[292] = 99; rec[293] = 200;
        rec[294] = 40; rec[295] = 9;
        crc = flip_crc32(rec, FLIP_PRESET_SERIAL_SIZE - 4);
        memcpy(rec + FLIP_PRESET_SERIAL_SIZE - 4, &crc, 4);
        CHECK(flip_preset_deserialize(&pd2, rec, sizeof(rec)) == 0 &&
              pd2.fx.pitch.on == 1 &&
              pd2.fx.pitch.mode == FLIP_PITCH_MODE_COUNT - 1 &&
              pd2.fx.pitch.mix == 100 && pd2.fx.pitch.key == 11 &&
              pd2.fx.pitch.scale == FLIP_PITCH_SCALE_COUNT - 1,
              "wild PH values clamp on load");

        /* Morph: mix interpolates, discrete fields flip at the
         * MOD-block midpoint, masking MOD holds the harmony. */
        flip_fx_params_t ma = pd.fx, mb = pd.fx, mout;
        ma.pitch = (flip_pitch_params_t){0, FLIP_PITCH_OCT_UP, 20, 0, 0, 0, -2};
        mb.pitch = (flip_pitch_params_t){1, FLIP_PITCH_FIFTH_UP, 80, 7, 1, 0, -2};
        flip_morph_interpolate(&ma, &mb, 250, &mout);
        CHECK(mout.pitch.mix == 35 && mout.pitch.on == 0 &&
              mout.pitch.mode == FLIP_PITCH_OCT_UP,
              "morph pitch mix interp, discrete holds A <500");
        flip_morph_interpolate(&ma, &mb, 750, &mout);
        CHECK(mout.pitch.mix == 65 && mout.pitch.on == 1 &&
              mout.pitch.mode == FLIP_PITCH_FIFTH_UP &&
              mout.pitch.key == 7,
              "morph pitch discrete flips past midpoint");
        flip_morph_config_t mcfg;
        flip_morph_config_default(&mcfg);
        mcfg.block_mask &= (uint16_t)~(1u << FLIP_MORPH_BLOCK_MOD);
        flip_morph_interpolate_cfg(&ma, &mb, 1000, &mcfg, &mout);
        CHECK(mout.pitch.mix == 20 && mout.pitch.on == 0 &&
              mout.pitch.mode == FLIP_PITCH_OCT_UP,
              "morph MOD mask holds pitch at A");

        /* CC25 mix / CC26 on-off + toggle/next helpers. */
        flip_app_load_preset(0);
        flip_app_midi_cc(26, 127);
        CHECK(flip_app_current_preset()->fx.pitch.on == 1,
              "CC26 switches pitch on");
        flip_app_midi_cc(25, 127);
        CHECK(flip_app_current_preset()->fx.pitch.mix == 100,
              "CC25 sets pitch mix");
        flip_app_midi_cc(26, 0);
        CHECK(flip_app_current_preset()->fx.pitch.on == 0,
              "CC26 switches pitch off");
        flip_app_pitch_next_mode(); /* FIFTH UP, switches on */
        CHECK(flip_app_current_preset()->fx.pitch.on == 1 &&
              flip_app_current_preset()->fx.pitch.mode ==
                  FLIP_PITCH_FIFTH_UP,
              "pitch next-mode cycles and switches on");
        flip_app_pitch_toggle();
        CHECK(flip_app_current_preset()->fx.pitch.on == 0,
              "pitch toggle off");

        /* UI: HOME cycle reaches PITCH after MORPH; PUSH toggles,
         * L/R + encoder edits the mix row. */
        flip_app_load_preset(0);
        go_home();
        for (int i = 0; i < 7; i++) tap_btn(FLIP_BTN_HOME);
        CHECK(flip_app_ui_mode() == UI_PITCH,
              "HOME cycle reaches PITCH screen");
        tap_btn(FLIP_BTN_PUSH);
        CHECK(flip_app_current_preset()->fx.pitch.on == 1,
              "PITCH screen PUSH toggles on");
        tap_btn(FLIP_BTN_RIGHT);
        tap_btn(FLIP_BTN_RIGHT); /* MIX row */
        flip_app_handle_input(0, 10);
        CHECK(flip_app_current_preset()->fx.pitch.mix == 60,
              "PITCH screen encoder edits mix");
        flip_app_main_iter(); /* renders PITCH, must not crash */
        go_home();
        CHECK(flip_app_ui_mode() == UI_HOME, "HOME cycle returns");

        /* Diatonic third end to end: A3 in C major -> +3 st,
         * fed by the off-screen tuner capture + main-loop poll. */
        flip_app_load_preset(0);
        flip_app_midi_cc(26, 127); /* on, OCT UP */
        flip_app_pitch_next_mode(); /* FIFTH UP */
        flip_app_pitch_next_mode(); /* FIFTH DOWN */
        flip_app_pitch_next_mode(); /* THIRD UP */
        CHECK(flip_app_current_preset()->fx.pitch.mode ==
              FLIP_PITCH_THIRD_UP, "third-up selected for detector test");
        bool third_ok = false;
        for (uint32_t base = 0; base < FLIP_SAMPLE_RATE * 2u &&
             !third_ok; base += FLIP_BLOCK_SIZE) {
            int16_t in_l[FLIP_BLOCK_SIZE], in_r[FLIP_BLOCK_SIZE];
            int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
            for (uint32_t i = 0; i < FLIP_BLOCK_SIZE; i++) {
                double t = (double)(base + i) / FLIP_SAMPLE_RATE;
                in_l[i] = in_r[i] = (int16_t)(
                    sin(2.0 * 3.141592653589793 * 220.0 * t) * 12000.0);
            }
            flip_app_process_block(in_l, in_r, out_l, out_r,
                                   FLIP_BLOCK_SIZE);
            flip_app_main_iter();
            third_ok = flip_fx_pitch_note(&flip_fx) == 57 &&
                       flip_fx_pitch_semitones(&flip_fx) == 3;
        }
        CHECK(third_ok, "detector feeds A3, third-up = +3 st in C major");
        flip_app_load_preset(0);
        go_home();
    }
    /* ---- Gap-map block: freeze/momentary/relieve/cpu/usb ---- */
    {
        flip_app_init();
        flip_app_load_preset(0);
        /* Footswitch FREEZE held via CC20 press/release. */
        flip_footswitch_t cfg = *flip_app_footswitch();
        cfg.action[0] = FLIP_FS_FREEZE;
        cfg.hold_action[0] = FLIP_FS_NONE;
        cfg.action[1] = FLIP_FS_MOMENT_MOD;
        cfg.hold_action[1] = FLIP_FS_NONE;
        cfg.action[2] = FLIP_FS_RELIEVE;
        cfg.hold_action[2] = FLIP_FS_NONE;
        CHECK(flip_app_footswitch_set(&cfg, false) == 0,
              "gap footswitch actions assignable");
        CHECK(strcmp(flip_app_footswitch_action_name(FLIP_FS_FREEZE),
                     "FREEZE") == 0, "FREEZE action named");
        flip_app_midi_cc(20, 127);
        CHECK(flip_app_freeze_active(), "CC20 press holds freeze");
        flip_app_midi_cc(20, 0);
        int16_t sil[FLIP_BLOCK_SIZE] = {0};
        int16_t ol[FLIP_BLOCK_SIZE], orr[FLIP_BLOCK_SIZE];
        for (int i = 0; i < 200; i++)
            flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        CHECK(!flip_app_freeze_active(),
              "CC20 release ends freeze after fade");
        /* Momentary MOD inverts while held, restores on release. */
        uint8_t en_before = flip_fx.params.enabled;
        flip_app_midi_cc(21, 127);
        CHECK(flip_app_momentary_bits() == FLIP_FX_MOD,
              "momentary MOD bit held");
        flip_app_process_block(sil, sil, ol, orr, FLIP_BLOCK_SIZE);
        CHECK((flip_fx.params.enabled & FLIP_FX_MOD) !=
              (en_before & FLIP_FX_MOD),
              "momentary MOD inverts block while held");
        flip_app_midi_cc(21, 0);
        CHECK(flip_app_momentary_bits() == 0 &&
              flip_fx.params.enabled == en_before,
              "momentary release restores preset enables");
        /* Relieve toggle via footswitch. */
        CHECK(!flip_app_relieve(), "relieve off by default");
        flip_app_midi_cc(22, 127);
        CHECK(flip_app_relieve(), "RELIEVE action toggles on");
        flip_app_midi_cc(22, 127);
        CHECK(!flip_app_relieve(), "RELIEVE action toggles off");
        /* CPU meter accounting. */
        flip_app_cpu_note_block(725, 32); /* ~full block period */
        CHECK(flip_app_cpu_load_permille() > 900 &&
              flip_app_cpu_peak_permille() >=
                  flip_app_cpu_load_permille(),
              "CPU meter reports block load + peak");
        /* USB capture mode through the app API. */
        flip_app_set_usb_capture_mode(2);
        CHECK(flip_app_usb_capture_mode() == 2,
              "USB capture split selectable");
        flip_app_set_usb_capture_mode(0);
        /* Safe mode state is sane on a clean boot. */
        CHECK(!flip_app_safe_mode() &&
              flip_app_boot_fail_streak() == 0,
              "clean boot: no safe mode, streak 0");
        flip_app_init(); /* restore defaults for any later code */
    }
    printf(failures ? "RESULT: %d FAILURE(S)\n" : "RESULT: ALL PASS\n",
           failures);
    return failures ? 1 : 0;
}
