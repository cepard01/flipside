/*
 * flip_fuzz_test.c — deterministic seeded fuzzing of every
 * parser that eats external bytes:
 *
 *   - flip_proto frame parser + SysEx pack7/unpack7
 *   - BLE LL codecs (adv / CONNECT_IND / data PDU / air frame /
 *     AD structures), the L2CAP/SMP stack RX path, the ATT/GATT
 *     server, and the BLE-MIDI packet decoder (incl. SysEx)
 *   - editor BACKUP/RESTORE validation via flip_app_editor_handle
 *     (random messages + structured restore sessions whose
 *     manifest CRC matches the mutated record, so the record
 *     format validation itself is what gets fuzzed)
 *   - NAM FNM1 binary validation (CRC repaired after mutation
 *     in a share of cases, same reason)
 *   - SBC frame parse/unpack/decode + A2DP packet unpack and
 *     the fragment-reassembly receiver
 *   - USB host device/configuration descriptor parsing
 *
 * Determinism: one xorshift64* PRNG with a fixed default seed
 * (argv[1] overrides it for reproducing a failure found with a
 * different seed; argv[2] scales the iteration counts). Every
 * mutated input is handed over in an exact-size heap buffer so
 * ASan catches any read past the declared length, and the
 * suite runs in both `make test` and `make test-sanitize`.
 * Bounded: the default counts finish in a few seconds even
 * under ASan/UBSan. Invariants are asserted, not just
 * "did not crash": accepted inputs must satisfy the documented
 * bounds of each parser.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_proto.h"
#include "flip_ble_stack.h"
#include "flip_ble_gatt.h"
#include "flip_ble_midi.h"
#include "flip_bt_audio.h"
#include "flip_a2dp.h"
#include "flip_sbc_decode.h"
#include "flip_nam.h"
#include "flip_usb_host.h"
#include "flip_param.h" /* flip_crc32, FLIP_PRESET_SERIAL_SIZE */
#include "flip_app.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* HAL stubs like the audit suite (blank NOR flash in RAM);
 * the clock advances a little per call so time-based parser
 * paths (SysEx/session timeouts) also get exercised. */
void flip_log(const char *fmt, ...) { (void)fmt; }
void flip_log_hex(const uint8_t *d, uint32_t n) { (void)d; (void)n; }
int flip_lcd_draw_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                       const flip_color_t *pixels)
{ (void)x; (void)y; (void)w; (void)h; (void)pixels; return 0; }
int flip_lcd_clear(flip_color_t color) { (void)color; return 0; }
int flip_lcd_backlight(uint32_t pct) { (void)pct; return 0; }
uint32_t flip_hal_read_buttons(void) { return 0; }
int32_t flip_hal_read_encoder_delta(void) { return 0; }
uint32_t flip_hal_read_adc(uint32_t ch) { (void)ch; return 2048; }
uint32_t flip_hal_read_volume_pct(void) { return 1000; }
static uint32_t stub_ms;
uint32_t flip_hal_ms(void) { return stub_ms += 7u; }
uint32_t flip_hal_us(void) { return stub_ms * 1000u; }
void flip_hal_wdt_feed(void) {}
void flip_hal_wdt_stop(void) {}
int flip_hal_init(void) { return 0; }
void flip_hal_deinit(void) {}
int flip_hal_run(void) { return 0; }
int flip_audio_setup(flip_audio_cb_t cb, void *u, uint32_t sr,
                     uint32_t bs)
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

static int failures;
static const char *cur_target;
static uint64_t cur_iter;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s iter %llu %s:%d %s\n", cur_target, \
               (unsigned long long)cur_iter, __FILE__, __LINE__, \
               name); \
        failures++; \
    } \
} while (0)

/* ---- deterministic PRNG (xorshift64*) ---- */
static uint64_t rng_state;
static uint64_t rnd64(void)
{
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * 0x2545F4914F6CDD1Dull;
}
static uint32_t rnd(uint32_t n) /* 0..n-1, n >= 1 */
{
    return (uint32_t)(rnd64() % n);
}
static uint8_t rnd_byte(void) { return (uint8_t)(rnd64() >> 32); }
static bool rnd_chance(uint32_t pct) { return rnd(100) < pct; }

/* Exact-size heap copy: ASan redzone sits right at len. */
static uint8_t *dup_exact(const uint8_t *src, uint32_t len)
{
    uint8_t *p = malloc(len ? len : 1u);
    if (!p) { printf("OOM\n"); exit(2); }
    if (len) memcpy(p, src, len);
    return p;
}

#define FUZZ_MAX 4200u /* > NAM binary, the largest seed */
static uint8_t work[FUZZ_MAX];

/* Mutate src[0..len) into work; returns the new length.
 * Mix: bit flips, byte overwrites (biased to interesting
 * values), truncation, extension, chunk swap, and a share of
 * pure-random buffers (keeping a valid magic prefix when the
 * caller asks, so deep paths stay reachable). */
static uint32_t mutate(const uint8_t *src, uint32_t len,
                       uint32_t magic_keep)
{
    static const uint8_t interesting[] = {
        0x00, 0x01, 0x02, 0x07, 0x08, 0x0F, 0x10, 0x1F, 0x20,
        0x3F, 0x40, 0x7F, 0x80, 0x81, 0xF0, 0xF7, 0xFE, 0xFF
    };
    if (len > FUZZ_MAX - 64u) len = FUZZ_MAX - 64u;
    memcpy(work, src, len);
    uint32_t n = len;
    uint32_t mode = rnd(100);
    if (mode < 8) { /* pure random, optional magic prefix */
        n = rnd(300);
        for (uint32_t i = 0; i < n; i++) work[i] = rnd_byte();
        uint32_t keep = magic_keep < n ? magic_keep : n;
        if (keep > len) keep = len;
        memcpy(work, src, keep);
        return n;
    }
    uint32_t flips = 1u + rnd(rnd_chance(25) ? 24u : 4u);
    for (uint32_t i = 0; i < flips && n; i++) {
        uint32_t at = rnd(n);
        switch (rnd(4)) {
        case 0: work[at] ^= (uint8_t)(1u << rnd(8)); break;
        case 1: work[at] = rnd_byte(); break;
        case 2: work[at] = interesting[rnd(sizeof(interesting))];
            break;
        default: work[at] = (uint8_t)(work[at] + 1u + rnd(3));
            break;
        }
    }
    if (mode >= 78 && mode < 88 && n > 1) {
        n = rnd(n); /* truncate (may reach 0) */
    } else if (mode >= 88 && mode < 94) {
        uint32_t extra = 1u + rnd(40);
        for (uint32_t i = 0; i < extra; i++)
            work[n + i] = rnd_byte();
        n += extra;
    } else if (mode >= 94 && n > 8) { /* swap two chunks */
        uint32_t a = rnd(n - 4), b = rnd(n - 4), c = 1u + rnd(4);
        for (uint32_t i = 0; i < c; i++) {
            uint8_t t = work[a + i];
            work[a + i] = work[b + i];
            work[b + i] = t;
        }
    }
    return n;
}

/* ================= proto / pack7 ================= */
static void fuzz_proto(uint32_t iters)
{
    cur_target = "proto";
    /* Valid seeds: a few editor frames, one max-payload. */
    static uint8_t seeds[4][FLIP_PROTO_MAX_PAYLOAD + 16];
    static uint32_t seed_len[4];
    const uint8_t p1[] = { 0 };                      /* PING */
    const uint8_t p2[] = { 6, 1, 80, 1, 0, 0, 0, 0 }; /* RESTORE */
    uint8_t p3[FLIP_PROTO_MAX_PAYLOAD];
    for (uint32_t i = 0; i < sizeof(p3); i++) p3[i] = (uint8_t)i;
    seed_len[0] = (uint32_t)flip_proto_encode(FLIP_CMD_PING, p1, 1,
                                              seeds[0], sizeof(seeds[0]));
    seed_len[1] = (uint32_t)flip_proto_encode(FLIP_CMD_RESTORE, p2,
                                              sizeof(p2), seeds[1],
                                              sizeof(seeds[1]));
    seed_len[2] = (uint32_t)flip_proto_encode(FLIP_CMD_BACKUP, p3,
                                              sizeof(p3), seeds[2],
                                              sizeof(seeds[2]));
    /* Packed SysEx carriage of seed 1. */
    uint16_t packed = flip_proto_pack7(seeds[1],
                                       (uint16_t)seed_len[1],
                                       seeds[3] + 3, 300);
    seeds[3][0] = 0xF0; seeds[3][1] = 'F'; seeds[3][2] = 'S';
    seeds[3][3 + packed] = 0xF7;
    seed_len[3] = 4u + packed;
    for (int i = 0; i < 4; i++) CHECK(seed_len[i] > 0, "seed");

    uint32_t accepted = 0;
    for (uint32_t it = 0; it < iters; it++) {
        cur_iter = it;
        uint32_t s = rnd(4);
        uint32_t n = mutate(seeds[s], seed_len[s], 3);
        /* Sometimes repair the frame CRC so payload/cmd
         * handling past the checksum is reached. Frame layout:
         * F0 'F' 'S' ver cmd len_lo len_hi payload crc F7. */
        if (n >= 10 && work[0] == 0xF0 && rnd_chance(30)) {
            uint32_t plen = (uint32_t)work[5] |
                            ((uint32_t)work[6] << 8);
            if (plen <= FLIP_PROTO_MAX_PAYLOAD &&
                7u + plen + 3u == n) {
                uint16_t crc = flip_proto_crc16(work + 3, 4u + plen);
                work[7 + plen] = (uint8_t)crc;
                work[8 + plen] = (uint8_t)(crc >> 8);
            }
        }
        uint8_t *buf = dup_exact(work, n);
        flip_proto_parser_t parser;
        flip_proto_init(&parser);
        flip_proto_msg_t msg;
        memset(&msg, 0, sizeof(msg));
        for (uint32_t i = 0; i < n; i++) {
            if (flip_proto_feed(&parser, buf[i], &msg)) {
                accepted++;
                CHECK(msg.len <= FLIP_PROTO_MAX_PAYLOAD,
                      "msg len bound");
            }
        }
        CHECK(parser.frames_ok + parser.frames_bad <= n + 1u,
              "frame counters bounded");
        /* pack7/unpack7 on the same bytes. */
        uint8_t out[FUZZ_MAX];
        uint16_t cap = (uint16_t)(rnd_chance(20) ? rnd(64)
                                                  : sizeof(out));
        uint16_t un = flip_proto_unpack7(buf, (uint16_t)n, out, cap);
        CHECK(un <= cap, "unpack7 within cap");
        if (un > 0) { /* re-packing must stay 7-bit clean */
            uint8_t repack[FUZZ_MAX];
            uint16_t rp = flip_proto_pack7(out, un, repack,
                                           sizeof(repack));
            CHECK(rp > 0, "repack of unpacked");
            for (uint32_t i = 0; i < rp; i++)
                CHECK(repack[i] < 0x80, "packed byte 7-bit");
            uint8_t back[FUZZ_MAX];
            uint16_t bn = flip_proto_unpack7(repack, rp, back,
                                             sizeof(back));
            CHECK(bn == un && memcmp(back, out, un) == 0,
                  "pack7 roundtrip");
        }
        /* In-place unpack (documented as supported). */
        uint8_t *inplace = dup_exact(work, n);
        uint16_t iu = flip_proto_unpack7(inplace, (uint16_t)n,
                                         inplace, (uint16_t)n);
        CHECK(iu <= n, "in-place unpack bound");
        free(inplace);
        free(buf);
    }
    printf("fuzz proto: %u iters, %u frames accepted\n",
           iters, accepted);
}

/* ================= BLE-MIDI ================= */
static uint32_t midi_tx_count;
static void midi_tx_sink(void *ctx, const uint8_t *pkt, uint16_t len)
{
    (void)ctx;
    CHECK(len <= 20, "ble-midi tx packet bound");
    CHECK(pkt != NULL || len == 0, "ble-midi tx ptr");
    midi_tx_count++;
}

static void fuzz_ble_midi(uint32_t iters)
{
    cur_target = "ble-midi";
    /* Seeds: CC, PC, note on/off, running status, editor
     * SysEx (packed PING) split as one packet, multi-message. */
    static uint8_t seeds[6][320];
    static uint32_t seed_len[6];
    seed_len[0] = (uint32_t)flip_ble_midi_encode_cc(20, 127,
                                                    seeds[0], 20);
    seed_len[1] = (uint32_t)flip_ble_midi_encode_pc(5, seeds[1], 20);
    const uint8_t note[] = { 0x80, 0x80, 0x90, 60, 100,
                             0x81, 62, 90, 0x82, 0x80, 60, 0 };
    memcpy(seeds[2], note, sizeof(note));
    seed_len[2] = sizeof(note);
    uint8_t frame[32];
    int fl = flip_proto_encode(FLIP_CMD_PING, NULL, 0,
                               frame, sizeof(frame));
    uint8_t pk[64];
    /* Packed body only (ver..crc), F0 'F' 'S' ... F7 outside. */
    uint16_t pl = flip_proto_pack7(frame + 3, (uint16_t)(fl - 4),
                                   pk, sizeof(pk));
    uint32_t at = 0;
    seeds[3][at++] = 0x80; seeds[3][at++] = 0x80;
    seeds[3][at++] = 0xF0; seeds[3][at++] = 'F'; seeds[3][at++] = 'S';
    memcpy(seeds[3] + at, pk, pl); at += pl;
    seeds[3][at++] = 0x80; seeds[3][at++] = 0xF7;
    seed_len[3] = at;
    const uint8_t bend[] = { 0x83, 0x83, 0xE0, 0x00, 0x40,
                             0x84, 0xB0, 11, 64, 0x85, 24, 32 };
    memcpy(seeds[4], bend, sizeof(bend));
    seed_len[4] = sizeof(bend);
    /* Unterminated SysEx start (reassembly state). */
    memcpy(seeds[5], seeds[3], seed_len[3] - 2);
    seed_len[5] = seed_len[3] - 2;
    for (int i = 0; i < 6; i++) CHECK(seed_len[i] > 0, "seed");

    flip_ble_midi_reset();
    flip_ble_midi_stats_t total;
    memset(&total, 0, sizeof(total));
    for (uint32_t it = 0; it < iters; it++) {
        cur_iter = it;
        if (it % 512 == 511) { /* reset clears stats: fold first */
            const flip_ble_midi_stats_t *st = flip_ble_midi_stats();
            total.messages += st->messages;
            total.sysex_ok += st->sysex_ok;
            total.malformed += st->malformed;
            flip_ble_midi_reset();
        }
        uint32_t s = rnd(6);
        uint32_t n = mutate(seeds[s], seed_len[s], 2);
        uint8_t *buf = dup_exact(work, n);
        flip_ble_midi_rx_packet(buf, (uint16_t)n,
                                midi_tx_sink, NULL);
        free(buf);
    }
    const flip_ble_midi_stats_t *st = flip_ble_midi_stats();
    printf("fuzz ble-midi: %u iters, %u msgs, %u sysex ok, "
           "%u malformed, %u tx\n", iters,
           total.messages + st->messages,
           total.sysex_ok + st->sysex_ok,
           total.malformed + st->malformed, midi_tx_count);
}

/* ================= BLE LL codecs ================= */
static void fuzz_ble_ll(uint32_t iters)
{
    cur_target = "ble-ll";
    flip_ble_addr_t addr_a = { { 1, 2, 3, 4, 5, 6 }, false };
    flip_ble_addr_t addr_b = { { 6, 5, 4, 3, 2, 1 }, true };
    static uint8_t seeds[5][300];
    static uint32_t seed_len[5];
    const uint8_t ad[] = { 2, 1, 0x06, 5, 9, 'F', 'L', 'I', 'P' };
    seed_len[0] = (uint32_t)flip_ble_adv_build_ind(
        FLIP_BLE_ADV_IND, &addr_a, ad, sizeof(ad),
        seeds[0], sizeof(seeds[0]));
    flip_ble_ll_data_t ll;
    memset(&ll, 0, sizeof(ll));
    ll.access_address = 0x9A7B3C4Du;
    ll.crc_init = 0xABCDEFu;
    ll.win_size = 3; ll.win_offset = 2;
    ll.params.interval = 24; ll.params.timeout = 200;
    memset(ll.channel_map, 0xFF, 5);
    ll.channel_map[4] = 0x1F;
    ll.hop = 7; ll.sca = 1;
    seed_len[1] = (uint32_t)flip_ble_connect_ind_build(
        &addr_b, &addr_a, &ll, seeds[1], sizeof(seeds[1]));
    const uint8_t l2cap_att[] = { 3, 0, 4, 0, 0x02, 247, 0 };
    seed_len[2] = (uint32_t)flip_ble_data_pdu_encode(
        FLIP_BLE_LLID_START, false, false, false,
        l2cap_att, sizeof(l2cap_att), seeds[2], sizeof(seeds[2]));
    const uint8_t ll_ctrl[] = { FLIP_BLE_LL_VERSION_IND,
                                13, 0xFF, 0xFF, 0x34, 0x12 };
    seed_len[3] = (uint32_t)flip_ble_data_pdu_encode(
        FLIP_BLE_LLID_CONTROL, true, true, true,
        ll_ctrl, sizeof(ll_ctrl), seeds[3], sizeof(seeds[3]));
    seed_len[4] = (uint32_t)flip_ble_air_encode(
        FLIP_BLE_ADV_AA, FLIP_BLE_ADV_CRC_INIT, 37,
        seeds[0], (uint16_t)seed_len[0], seeds[4], sizeof(seeds[4]));
    for (int i = 0; i < 5; i++) CHECK(seed_len[i] > 0, "seed");

    uint32_t accepted = 0;
    for (uint32_t it = 0; it < iters; it++) {
        cur_iter = it;
        uint32_t s = rnd(5);
        uint32_t n = mutate(seeds[s], seed_len[s], 2);
        uint8_t *buf = dup_exact(work, n);
        flip_ble_adv_pdu_t adv;
        if (flip_ble_adv_decode(buf, (uint16_t)n, &adv) == FLIP_BLE_OK) {
            accepted++;
            CHECK(adv.payload_len <= FLIP_BLE_ADV_PAYLOAD_MAX,
                  "adv payload bound");
            CHECK((uint32_t)adv.payload_len + 2u <= n,
                  "adv length within input");
        }
        flip_ble_addr_t ia, aa;
        flip_ble_ll_data_t back;
        if (flip_ble_connect_ind_parse(buf, (uint16_t)n,
                                       &ia, &aa, &back) == FLIP_BLE_OK) {
            accepted++;
            CHECK(flip_ble_ll_data_valid(&back),
                  "accepted CONNECT_IND is valid");
        }
        flip_ble_data_pdu_t dp;
        if (flip_ble_data_pdu_decode(buf, (uint16_t)n, &dp)
                == FLIP_BLE_OK) {
            accepted++;
            CHECK(dp.payload_len + 2u <= n + (dp.cp ? 1u : 0u),
                  "data pdu length within input");
            if (dp.payload_len)
                CHECK(dp.payload >= buf &&
                      dp.payload + dp.payload_len <= buf + n,
                      "data pdu payload points inside input");
        }
        uint8_t air_out[300];
        int an = flip_ble_air_decode(FLIP_BLE_ADV_AA,
                                     FLIP_BLE_ADV_CRC_INIT,
                                     (uint8_t)rnd(40), buf,
                                     (uint16_t)n, air_out,
                                     sizeof(air_out));
        CHECK(an <= (int)sizeof(air_out), "air decode bound");
        if (an > 0) accepted++;
        (void)flip_ble_ad_data_valid(buf, (uint8_t)(n > 255 ? 255 : n));
        (void)flip_ble_crc24_verify(buf, (uint16_t)n,
                                    FLIP_BLE_ADV_CRC_INIT);
        free(buf);
    }
    printf("fuzz ble-ll: %u iters, %u accepted\n", iters, accepted);
}

/* ================= BLE stack RX (L2CAP/SMP/signaling) ==== */
static uint32_t stack_tx_count, stack_att_count;
static void stack_ll_tx(void *ctx, const uint8_t *pdu, uint16_t len)
{
    (void)ctx; (void)pdu;
    CHECK(len <= FLIP_BLE_LL_PAYLOAD_MAX + 2u, "ll tx bound");
    stack_tx_count++;
}
static void stack_att_rx(void *ctx, const uint8_t *pdu, uint16_t len)
{
    (void)ctx; (void)pdu;
    CHECK(len <= FLIP_BLE_L2CAP_SDU_MAX, "att sdu bound");
    stack_att_count++;
}

static void fuzz_ble_stack(uint32_t iters)
{
    cur_target = "ble-stack";
    /* Seeds are LL data PDUs carrying L2CAP SDUs: ATT MTU,
     * signaling conn-param request, SMP pairing request /
     * confirm / random / public key, a continuation fragment,
     * and an LL control PDU. */
    static const uint8_t sdu_att[] = { 3, 0, 4, 0, 0x02, 247, 0 };
    static const uint8_t sdu_sig[] = { 14, 0, 5, 0, 0x12, 0x09,
                                       8, 0, 4, 0, 24, 0, 0, 0,
                                       200, 0, 0, 0 };
    static const uint8_t sdu_smp_req[] = { 7, 0, 6, 0, 0x01, 0x03,
                                           0x00, 0x0D, 16, 0x01,
                                           0x01 };
    static const uint8_t sdu_smp_cfm[] = {
        17, 0, 6, 0, 0x03,
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    static const uint8_t sdu_smp_key[] = {
        65, 0, 6, 0, 0x0C,
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
        17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30,
        31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44,
        45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58,
        59, 60, 61, 62, 63, 64 };
    static const uint8_t frag[] = { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE };
    static const uint8_t ctrl[] = { FLIP_BLE_LL_LENGTH_REQ,
                                    251, 0, 251, 0, 2120 & 0xFF,
                                    2120 >> 8, 2120 & 0xFF,
                                    2120 >> 8 };
    const uint8_t *sdus[] = { sdu_att, sdu_sig, sdu_smp_req,
                              sdu_smp_cfm, sdu_smp_key, frag, ctrl };
    const uint32_t sdu_len[] = { sizeof(sdu_att), sizeof(sdu_sig),
                                 sizeof(sdu_smp_req),
                                 sizeof(sdu_smp_cfm),
                                 sizeof(sdu_smp_key), sizeof(frag),
                                 sizeof(ctrl) };
    static uint8_t seeds[7][300];
    static uint32_t seed_len[7];
    for (int i = 0; i < 7; i++) {
        uint8_t llid = i == 5 ? FLIP_BLE_LLID_CONTINUATION
                       : i == 6 ? FLIP_BLE_LLID_CONTROL
                                : FLIP_BLE_LLID_START;
        seed_len[i] = (uint32_t)flip_ble_data_pdu_encode(
            llid, false, false, false, sdus[i],
            (uint16_t)sdu_len[i], seeds[i], sizeof(seeds[i]));
        CHECK(seed_len[i] > 0, "seed");
    }

    static flip_ble_stack_t stack;
    flip_ble_stack_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ll_tx = stack_ll_tx;
    cfg.att_rx = stack_att_rx;
    cfg.io_cap = FLIP_BLE_IO_NO_INPUT_NO_OUTPUT;
    cfg.bonding = true;
    flip_ble_addr_t local = { { 1, 2, 3, 4, 5, 6 }, false };
    flip_ble_addr_t peer = { { 6, 5, 4, 3, 2, 1 }, true };
    flip_ble_conn_params_t params = { 24, 0, 200 };

    for (uint32_t it = 0; it < iters; it++) {
        cur_iter = it;
        if (it % 256 == 0) { /* fresh connection state */
            flip_ble_stack_init(&stack, &cfg);
            flip_ble_stack_set_local_address(&stack, &local);
            flip_ble_stack_connected(&stack, &peer, &params);
        }
        uint32_t s = rnd(7);
        uint32_t n = mutate(seeds[s], seed_len[s], 2);
        uint8_t *buf = dup_exact(work, n);
        int r = flip_ble_stack_rx_ll_pdu(&stack, buf, (uint16_t)n);
        CHECK(r == FLIP_BLE_OK || r < 0, "stack rx result");
        if (it % 997 == 996)
            flip_ble_stack_tick(&stack, 31000); /* SMP timeout */
        free(buf);
    }
    printf("fuzz ble-stack: %u iters, %u ll tx, %u att sdu, "
           "%u malformed, %u l2cap dropped\n", iters,
           stack_tx_count, stack_att_count, stack.stats.malformed,
           stack.stats.l2cap_dropped);
}

/* ================= ATT/GATT server ================= */
static uint32_t gatt_tx_count;
static void gatt_tx_sink(void *ctx, const uint8_t *pdu, uint16_t len)
{
    (void)ctx; (void)pdu;
    CHECK(len <= FLIP_BLE_GATT_MTU_MAX, "att tx within mtu max");
    gatt_tx_count++;
}

static void fuzz_gatt(uint32_t iters)
{
    cur_target = "gatt";
    static const uint8_t mtu[] = { 0x02, 247, 0 };
    static const uint8_t find_info[] = { 0x04, 1, 0, 9, 0 };
    static const uint8_t read_by_type[] = { 0x08, 1, 0, 9, 0,
                                            0x00, 0x28 };
    static const uint8_t read_group[] = { 0x10, 1, 0, 0xFF, 0xFF,
                                          0x00, 0x28 };
    static const uint8_t read_name[] = { 0x0A, 3, 0 };
    static const uint8_t read_blob[] = { 0x0C, 3, 0, 2, 0 };
    static const uint8_t read_multi[] = { 0x0E, 3, 0, 5, 0, 8, 0 };
    static const uint8_t write_cccd[] = { 0x12, 9, 0, 1, 0 };
    static const uint8_t write_midi[] = { 0x52, 8, 0,
                                          0x80, 0x80, 0xB0, 20, 127 };
    static const uint8_t write_req_midi[] = { 0x12, 8, 0,
                                              0x80, 0x80, 0xC0, 5 };
    static const uint8_t prep[] = { 0x16, 8, 0, 0, 0,
                                    0x80, 0x80, 0xB0, 11, 64 };
    static const uint8_t exec[] = { 0x18, 1 };
    static const uint8_t find_by_type[] = {
        0x06, 1, 0, 0xFF, 0xFF, 0x00, 0x28,
        0xC7, 0x00, 0x34, 0x6C, 0x51, 0xA7, 0x33, 0x4B,
        0xE8, 0xED, 0x5A, 0x0E, 0xB8, 0x03 };
    const uint8_t *pdus[] = { mtu, find_info, read_by_type,
                              read_group, read_name, read_blob,
                              read_multi, write_cccd, write_midi,
                              write_req_midi, prep, exec,
                              find_by_type };
    const uint32_t pdu_len[] = {
        sizeof(mtu), sizeof(find_info), sizeof(read_by_type),
        sizeof(read_group), sizeof(read_name), sizeof(read_blob),
        sizeof(read_multi), sizeof(write_cccd), sizeof(write_midi),
        sizeof(write_req_midi), sizeof(prep), sizeof(exec),
        sizeof(find_by_type) };
    enum { NSEED = 13 };

    static flip_ble_gatt_t srv;
    flip_ble_gatt_init(&srv, gatt_tx_sink, NULL, "FLIPSIDE", 247);
    for (uint32_t it = 0; it < iters; it++) {
        cur_iter = it;
        if (it % 256 == 0) flip_ble_gatt_connect(&srv);
        uint32_t s = rnd(NSEED);
        uint32_t n = mutate(pdus[s], pdu_len[s], 1);
        uint8_t *buf = dup_exact(work, n);
        int r = flip_ble_gatt_rx_pdu(&srv, buf, (uint16_t)n);
        CHECK(r == FLIP_BLE_GATT_OK || r < 0, "gatt rx result");
        CHECK(flip_ble_gatt_mtu(&srv) >= FLIP_BLE_GATT_MTU_MIN &&
              flip_ble_gatt_mtu(&srv) <= FLIP_BLE_GATT_MTU_MAX,
              "mtu in range");
        CHECK(srv.prepare_len <= FLIP_BLE_GATT_VALUE_MAX,
              "prepare bound");
        free(buf);
    }
    flip_ble_gatt_disconnect(&srv);
    printf("fuzz gatt: %u iters, %u tx, %u errors, %u malformed\n",
           iters, gatt_tx_count, srv.stats.error_responses,
           srv.stats.malformed);
}

/* ================= backup / restore ================= */
static int editor_call(uint8_t cmd, const uint8_t *payload,
                       uint16_t len, uint8_t *resp_cmd,
                       uint8_t *out, uint32_t out_cap)
{
    flip_proto_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.cmd = cmd;
    msg.len = len;
    if (len) memcpy(msg.payload, payload, len);
    return flip_app_editor_handle(&msg, resp_cmd, out, out_cap);
}

/* Fetch one backup record (768 B) through the editor protocol;
 * returns present (0/1/2). */
static uint8_t backup_fetch(uint8_t kind, uint8_t *record)
{
    uint8_t resp_cmd = 0, out[FLIP_PROTO_MAX_PAYLOAD];
    uint8_t present = 0;
    for (uint8_t idx = 0; idx < 6; idx++) {
        uint8_t req[3] = { 2, kind, idx };
        int n = editor_call(FLIP_CMD_BACKUP, req, 3,
                            &resp_cmd, out, sizeof(out));
        if (n < 4) return 0;
        present = out[3];
        if (!present) return 0;
        memcpy(record + idx * 128u, out + 4, 128);
    }
    return present;
}

static void fuzz_backup(uint32_t msg_iters, uint32_t sessions)
{
    cur_target = "backup";
    /* Random BACKUP/RESTORE messages. */
    static const uint8_t seed_msg[] = { 6, 1, 80, 1, 0, 0, 0, 0 };
    uint8_t out[FLIP_PROTO_MAX_PAYLOAD];
    for (uint32_t it = 0; it < msg_iters; it++) {
        cur_iter = it;
        uint32_t n = mutate(seed_msg, sizeof(seed_msg), 1);
        if (n > FLIP_PROTO_MAX_PAYLOAD) n = FLIP_PROTO_MAX_PAYLOAD;
        uint8_t resp_cmd = 0;
        int r = editor_call(rnd_chance(50) ? FLIP_CMD_BACKUP
                                           : FLIP_CMD_RESTORE,
                            work, (uint16_t)n, &resp_cmd,
                            out, sizeof(out));
        CHECK(r <= (int)sizeof(out), "editor resp bound");
        /* Close any session a random begin may have opened. */
        if (it % 64 == 63) {
            uint8_t end = 3;
            (void)editor_call(FLIP_CMD_RESTORE, &end, 1,
                              &resp_cmd, out, sizeof(out));
        }
    }

    /* Structured restore: valid seed records (preset slot 0
     * after a save, global EQ, setlist, footswitch, looper,
     * drums, KEYS — the always-present kinds) mutated, then
     * restored under a matching manifest CRC into a cycling
     * kind, so record_validate() is the gate under test.
     * Preset records also get their internal CRC32 repaired
     * in a share of cases. */
    int save_r = flip_app_save_preset();
    static uint8_t records[7][FLIP_PRESET_SERIAL_SIZE];
    /* Earlier targets may have moved the current slot (PC). */
    uint8_t seed_kinds[7] = { flip_preset_slot, 80, 81, 82,
                              84, 85, 86 };
    printf("fuzz backup: save_preset=%d seed presents", save_r);
    for (int i = 0; i < 7; i++) {
        uint8_t present = backup_fetch(seed_kinds[i], records[i]);
        printf(" %u:%u", seed_kinds[i], present);
        CHECK(present == 1, "seed record present");
    }
    printf("\n");

    /* Harness sanity: an unmutated record restored into its
     * own kind must commit. */
    {
        uint8_t resp_cmd = 0;
        uint8_t begin[8] = { 6, 1, 80, 1, 0, 0, 0, 0 };
        uint32_t crc = flip_crc32(records[1],
                                  FLIP_PRESET_SERIAL_SIZE);
        memcpy(begin + 4, &crc, 4);
        CHECK(editor_call(FLIP_CMD_RESTORE, begin, sizeof(begin),
                          &resp_cmd, out, sizeof(out)) == 2 &&
              resp_cmd == FLIP_CMD_RESPONSE, "sanity begin");
        for (uint8_t idx = 0; idx < 6; idx++) {
            uint8_t chunk[3 + 128];
            chunk[0] = 1; chunk[1] = 80; chunk[2] = idx;
            memcpy(chunk + 3, records[1] + idx * 128u, 128);
            CHECK(editor_call(FLIP_CMD_RESTORE, chunk,
                              sizeof(chunk), &resp_cmd,
                              out, sizeof(out)) == 4,
                  "sanity chunk");
        }
        uint8_t commit[2] = { 2, 80 };
        int r = editor_call(FLIP_CMD_RESTORE, commit, 2,
                            &resp_cmd, out, sizeof(out));
        CHECK(r == 3 && resp_cmd == FLIP_CMD_RESPONSE &&
              out[2] == 0, "sanity commit of valid record");
        uint8_t end = 3;
        (void)editor_call(FLIP_CMD_RESTORE, &end, 1,
                          &resp_cmd, out, sizeof(out));
    }

    uint32_t committed = 0, rejected = 0;
    for (uint32_t it = 0; it < sessions; it++) {
        cur_iter = it;
        uint32_t s = rnd(7);
        /* Half the sessions restore into the record's own kind
         * (validation + commit/reload path), half cycle every
         * kind 0..123 (cross-kind validation). */
        uint8_t kind = rnd_chance(50) ? seed_kinds[s]
                                      : (uint8_t)(it % 124u);
        static uint8_t record[FLIP_PRESET_SERIAL_SIZE];
        uint32_t n = mutate(records[s], FLIP_PRESET_SERIAL_SIZE, 4);
        if (n < FLIP_PRESET_SERIAL_SIZE)
            memset(work + n, 0, FLIP_PRESET_SERIAL_SIZE - n);
        memcpy(record, work, FLIP_PRESET_SERIAL_SIZE);
        if (rnd_chance(35)) { /* repair preset-internal CRC */
            uint32_t crc = flip_crc32(record,
                                      FLIP_PRESET_SERIAL_SIZE - 4u);
            memcpy(record + FLIP_PRESET_SERIAL_SIZE - 4u, &crc, 4);
        }
        uint8_t resp_cmd = 0;
        uint8_t begin[8] = { 6, 1, kind, 1, 0, 0, 0, 0 };
        uint32_t crc = flip_crc32(record, FLIP_PRESET_SERIAL_SIZE);
        memcpy(begin + 4, &crc, 4);
        int r = editor_call(FLIP_CMD_RESTORE, begin, sizeof(begin),
                            &resp_cmd, out, sizeof(out));
        CHECK(r == 2, "restore begin accepted");
        for (uint8_t idx = 0; idx < 6; idx++) {
            uint8_t chunk[3 + 128];
            chunk[0] = 1; chunk[1] = kind; chunk[2] = idx;
            /* Chunk order shuffled in a share of sessions. */
            uint8_t src_idx = rnd_chance(20)
                ? (uint8_t)((idx + 1u + rnd(5)) % 6u) : idx;
            memcpy(chunk + 3, record + src_idx * 128u, 128);
            r = editor_call(FLIP_CMD_RESTORE, chunk, sizeof(chunk),
                            &resp_cmd, out, sizeof(out));
            CHECK(r == 4, "restore chunk accepted");
        }
        uint8_t commit[2] = { 2, kind };
        r = editor_call(FLIP_CMD_RESTORE, commit, 2,
                        &resp_cmd, out, sizeof(out));
        if (r == 3 && resp_cmd == FLIP_CMD_RESPONSE && out[2] == 0)
            committed++;
        else
            rejected++;
        uint8_t end = 3;
        (void)editor_call(FLIP_CMD_RESTORE, &end, 1,
                          &resp_cmd, out, sizeof(out));
    }
    printf("fuzz backup: %u msgs, %u restore sessions "
           "(%u committed, %u rejected)\n",
           msg_iters, sessions, committed, rejected);
}

/* ================= NAM binary validate ================= */
static void nam_fix_crc(uint8_t *bin)
{
    /* CRC over header[0..132) + weights (flip_nam.h). */
    static uint8_t joined[132 + 2 * FLIP_NAM_WEIGHTS];
    memcpy(joined, bin, 132);
    memcpy(joined + 132, bin + FLIP_NAM_BINARY_HEADER,
           2u * FLIP_NAM_WEIGHTS);
    uint32_t crc = flip_nam_crc32(joined, sizeof(joined));
    memcpy(bin + 132, &crc, 4);
}

static void fuzz_nam(uint32_t iters)
{
    cur_target = "nam";
    static uint8_t seed[FLIP_NAM_BINARY_SIZE];
    memset(seed, 0, sizeof(seed));
    memcpy(seed, "FNM1", 4);
    seed[4] = 1;
    uint32_t sr = 48000;
    memcpy(seed + 6, &sr, 4);
    uint16_t wc = FLIP_NAM_WEIGHTS, gain = 100;
    memcpy(seed + 10, &wc, 2);
    memcpy(seed + 12, &gain, 2);
    memcpy(seed + 14, &gain, 2);
    memcpy(seed + 16, "FUZZ SEED", 10);
    for (uint32_t i = 0; i < FLIP_NAM_WEIGHTS; i++) {
        int16_t q = (int16_t)((int)rnd(2001) - 1000);
        memcpy(seed + FLIP_NAM_BINARY_HEADER + 2u * i, &q, 2);
    }
    nam_fix_crc(seed);
    CHECK(flip_nam_validate_binary(seed, sizeof(seed)) == 0,
          "nam seed valid");

    uint32_t accepted = 0;
    for (uint32_t it = 0; it < iters; it++) {
        cur_iter = it;
        uint32_t n = mutate(seed, sizeof(seed), 4);
        if (n == sizeof(seed) && rnd_chance(40))
            nam_fix_crc(work); /* reach field validation */
        uint8_t *buf = dup_exact(work, n);
        if (flip_nam_validate_binary(buf, n) == 0) {
            accepted++;
            CHECK(n == FLIP_NAM_BINARY_SIZE, "accepted size exact");
        }
        free(buf);
    }
    printf("fuzz nam: %u iters, %u accepted\n", iters, accepted);
}

/* ================= SBC / A2DP ================= */
/* Verbatim ffmpeg SBC encoder vectors, pinned in flip_test.c:
 * joint stereo / mono / stereo, 44.1 kHz. */
static const uint8_t sbc_joint[] = {
    0x9c,0xbd,0x05,0xe6,0xfe,0xb5,0x43,0x23,0x22,0x00,0x00,
    0x00,0x02,0x7b,0xdf,0x09,0x5f,0x59,0xb4,0x98,0x72,0x90,0xeb };
static const uint8_t sbc_mono[] = {
    0x9c,0xb1,0x13,0x3d,0xb6,0x53,0x33,0x23,0x7f,0x76,0xb0,
    0x0e,0xd6,0x09,0xda,0xc4,0xc3,0x1a,0x39,0xb1,0xc0,0x72,
    0x3f,0x61,0xaf,0xc3,0xb5,0xd6,0x76,0xb3,0xce,0xd5,0x7d,
    0xda,0x94,0x3b,0x50,0x67,0x6a,0x04,0xed,0x47,0x5d,0xaa,
    0x83,0xb5 };
static const uint8_t sbc_stereo[] = {
    0x9c,0xb9,0x1d,0x88,0xb5,0x43,0x23,0x22,0xb5,0x43,0x23,
    0x22,0x7f,0xb6,0xfe,0xdc,0x01,0xb7,0xf6,0xe0,0x8d,0xc0,
    0xb7,0x0d,0x8e,0x1a,0x39,0x8c,0xd3,0x13,0x62,0x04,0xc4,
    0x13,0x63,0x1e,0xc4,0x7a,0xb6,0xf5,0x5b,0xbd,0x37,0x78,
    0xdc,0xad,0xb9,0x56,0xda,0x4d,0xb4,0x36,0x83,0x6d,0x05,
    0xb2,0x9b,0x65,0x2d,0x93,0x9b,0x26,0x6c,0xe8,0xd9,0xcb,
    0x6b,0xc6,0xd7,0x9b };

static uint32_t a2dp_frames_seen;
static void a2dp_frame_sink(void *ctx, const flip_a2dp_frame_t *f)
{
    (void)ctx;
    CHECK(f->frame_len <= FLIP_A2DP_FRAME_MAX, "a2dp frame bound");
    CHECK(f->info.frame_len == f->frame_len, "a2dp frame info");
    a2dp_frames_seen++;
}

static void fuzz_sbc_a2dp(uint32_t iters)
{
    cur_target = "sbc-a2dp";
    const uint8_t *frames[] = { sbc_joint, sbc_mono, sbc_stereo };
    const uint32_t frame_len[] = { sizeof(sbc_joint),
                                   sizeof(sbc_mono),
                                   sizeof(sbc_stereo) };
    /* A2DP seeds: RTP header + media header + 1-2 SBC frames;
     * and a fragmented pair (start / last). */
    static uint8_t seeds[4][256];
    static uint32_t seed_len[4];
    for (int i = 0; i < 3; i++) {
        uint8_t *p = seeds[i];
        p[0] = 0x80; p[1] = 0x60; p[2] = 0; p[3] = 1;
        p[4] = 0; p[5] = 0; p[6] = 0x04; p[7] = 0x00;
        p[8] = 0xDE; p[9] = 0xAD; p[10] = 0xBE; p[11] = 0xEF;
        p[12] = (uint8_t)(i == 2 ? 2 : 1); /* frame count */
        memcpy(p + 13, frames[i], frame_len[i]);
        uint32_t n = 13u + frame_len[i];
        if (i == 2) {
            memcpy(p + n, frames[i], frame_len[i]);
            n += frame_len[i];
        }
        seed_len[i] = n;
    }
    /* Fragmented: first half of the stereo frame, F|S, rem 2. */
    {
        uint8_t *p = seeds[3];
        memcpy(p, seeds[2], 12);
        p[12] = 0xC2; /* F=1 S=1 L=0 count=2 */
        memcpy(p + 13, sbc_stereo, 30);
        seed_len[3] = 43;
    }

    static flip_sbc_decoder_t decoder;
    flip_sbc_decoder_reset(&decoder);
    static flip_a2dp_sbc_rx_t rx;
    flip_a2dp_sbc_rx_init(&rx);
    static int16_t pcm[256 * 2];
    uint32_t decoded = 0;

    for (uint32_t it = 0; it < iters; it++) {
        cur_iter = it;
        if (it % 512 == 511) {
            flip_sbc_decoder_reset(&decoder);
            flip_a2dp_sbc_rx_init(&rx);
        }
        if (rnd_chance(50)) { /* raw SBC frame */
            uint32_t s = rnd(3);
            uint32_t n;
            if (rnd_chance(40)) {
                /* Audio-region-only mutation: header+CRC stay
                 * valid, so unpack/decode run on hostile
                 * scale/audio bits. CRC covers header + join
                 * + scale factors (first ~12 bytes here). */
                n = frame_len[s];
                memcpy(work, frames[s], n);
                uint32_t from = n > 16 ? 12 : 4;
                for (uint32_t i = from; i < n; i++)
                    if (rnd_chance(30)) work[i] = rnd_byte();
            } else {
                n = mutate(frames[s], frame_len[s], 1);
            }
            uint8_t *buf = dup_exact(work, n);
            flip_sbc_info_t info;
            flip_sbc_status_t st = flip_sbc_parse(buf, (uint16_t)n,
                                                  &info);
            if (st == FLIP_SBC_OK) {
                CHECK(info.frame_len <= n, "sbc frame within input");
                CHECK(info.samples ==
                      (uint16_t)(info.blocks * info.subbands),
                      "sbc samples");
                flip_sbc_unpacked_t un;
                CHECK(flip_sbc_unpack(buf, (uint16_t)n, &un)
                          == FLIP_SBC_OK, "unpack of valid");
                CHECK((uint32_t)un.audio_bit_offset +
                      (uint32_t)un.audio_bit_len +
                      (uint32_t)un.padding_bits ==
                      (uint32_t)info.frame_len * 8u,
                      "audio region tiles frame");
                uint8_t bits[FLIP_SBC_MAX_CHANNELS]
                            [FLIP_SBC_MAX_SUBBANDS];
                uint16_t leftover = 0;
                CHECK(flip_sbc_allocate(&un, bits, &leftover),
                      "allocate of valid");
            }
            uint16_t frames_out = 0;
            flip_sbc_status_t dst = flip_sbc_decode_frame(
                &decoder, buf, (uint16_t)n, pcm, 256,
                &frames_out, NULL);
            if (dst == FLIP_SBC_OK) {
                decoded++;
                CHECK(frames_out <= 256, "decoded frames bound");
            }
            free(buf);
        } else { /* A2DP packet */
            uint32_t s = rnd(4);
            uint32_t n = mutate(seeds[s], seed_len[s], 2);
            uint8_t *buf = dup_exact(work, n);
            flip_a2dp_packet_t pkt;
            if (flip_a2dp_parse_sbc_packet(buf, (uint16_t)n, &pkt)
                    == FLIP_A2DP_OK) {
                CHECK(pkt.payload >= buf &&
                      pkt.payload + pkt.payload_len <= buf + n,
                      "a2dp payload inside input");
            }
            uint16_t delivered = 0;
            (void)flip_a2dp_unpack_sbc_packet(buf, (uint16_t)n,
                                              a2dp_frame_sink,
                                              NULL, &delivered);
            (void)flip_a2dp_sbc_rx_packet(&rx, buf, (uint16_t)n,
                                          a2dp_frame_sink, NULL);
            CHECK(rx.len <= FLIP_A2DP_FRAME_MAX,
                  "reassembly bound");
            free(buf);
        }
    }
    printf("fuzz sbc-a2dp: %u iters, %u decoded, %u a2dp frames\n",
           iters, decoded, a2dp_frames_seen);
}

/* ================= USB host descriptors ================= */
static void fuzz_usb_host(uint32_t iters)
{
    cur_target = "usb-host";
    static const uint8_t dev[18] = {
        18, 1, 0x00, 0x02, 0, 0, 0, 64,
        0x34, 0x12, 0x78, 0x56, 0x00, 0x01, 1, 2, 3, 1 };
    static const uint8_t cfg_midi[] = {
        9, 2, 41, 0, 2, 1, 0, 0x80, 50,
        9, 4, 0, 0, 0, 1, 1, 0, 0,
        9, 4, 1, 0, 2, 1, 3, 0, 0,
        7, 5, 0x81, 2, 64, 0, 0,
        7, 5, 0x01, 2, 64, 0, 0 };
    static const uint8_t cfg_hid_msc[] = {
        9, 2, 41, 0, 2, 1, 0, 0x80, 250,
        9, 4, 0, 0, 1, 3, 1, 1, 0,
        7, 5, 0x81, 3, 8, 0, 10,
        9, 4, 1, 0, 2, 8, 6, 0x50, 0,
        7, 5, 0x82, 2, 64, 0, 0 };
    /* Class-specific MIDIStreaming descriptors interleaved. */
    static const uint8_t cfg_ms[] = {
        9, 2, 65, 0, 2, 1, 0, 0xC0, 100,
        9, 4, 0, 0, 0, 1, 1, 0, 0,
        9, 0x24, 1, 0x00, 0x01, 9, 0, 1, 1,
        9, 4, 1, 0, 2, 1, 3, 0, 0,
        7, 0x24, 2, 0x01, 0x01, 0x01, 0x01,
        9, 5, 0x81, 2, 64, 0, 0, 0, 0,
        5, 0x25, 1, 1, 1,
        9, 5, 0x01, 2, 64, 0, 0, 0, 0,
        5, 0x25, 1, 1, 1 };
    const uint8_t *cfgs[] = { cfg_midi, cfg_hid_msc, cfg_ms };
    const uint32_t cfg_len[] = { sizeof(cfg_midi),
                                 sizeof(cfg_hid_msc),
                                 sizeof(cfg_ms) };

    uint32_t accepted = 0;
    for (uint32_t it = 0; it < iters; it++) {
        cur_iter = it;
        uint32_t dn = mutate(dev, sizeof(dev), 2);
        static uint8_t dev_work[512];
        memcpy(dev_work, work, dn < sizeof(dev_work)
                                   ? dn : sizeof(dev_work));
        uint32_t s = rnd(3);
        uint32_t cn = mutate(cfgs[s], cfg_len[s], 2);
        uint8_t *dbuf = dup_exact(dev_work,
                                  dn < sizeof(dev_work)
                                      ? dn : sizeof(dev_work));
        uint8_t *cbuf = dup_exact(work, cn);
        flip_usb_host_plan_t plan;
        memset(&plan, 0xA5, sizeof(plan));
        int r = flip_usb_host_parse(dbuf,
                                    (uint16_t)(dn < sizeof(dev_work)
                                                   ? dn
                                                   : sizeof(dev_work)),
                                    cbuf, (uint16_t)cn, &plan);
        if (r == 0) {
            accepted++;
            CHECK(plan.midi_interface >= -1, "midi iface sane");
            if (plan.midi_interface < 0)
                CHECK(plan.midi_bulk_in == 0 &&
                      plan.midi_bulk_out == 0,
                      "no midi iface, no midi eps");
            /* A claimed EP (either direction may be absent;
             * midi_ready gates on both) is a real bulk EP:
             * right direction bit, never EP0. */
            if (plan.midi_bulk_in)
                CHECK((plan.midi_bulk_in & 0x80) != 0 &&
                      (plan.midi_bulk_in & 0x0F) != 0 &&
                      plan.midi_in_max_packet > 0,
                      "midi in ep sane");
            if (plan.midi_bulk_out)
                CHECK((plan.midi_bulk_out & 0x80) == 0 &&
                      (plan.midi_bulk_out & 0x0F) != 0 &&
                      plan.midi_out_max_packet > 0,
                      "midi out ep sane");
        }
        free(dbuf);
        free(cbuf);
    }
    printf("fuzz usb-host: %u iters, %u accepted\n",
           iters, accepted);
}

int main(int argc, char **argv)
{
    uint64_t seed = 0xF17A5EED12345678ull;
    uint32_t scale = 1;
    if (argc > 1) seed = strtoull(argv[1], NULL, 0);
    if (argc > 2) scale = (uint32_t)strtoul(argv[2], NULL, 0);
    if (!seed) seed = 1;
    if (!scale) scale = 1;
    rng_state = seed;
    printf("flipside parser fuzz (seed 0x%llx, scale %u)\n",
           (unsigned long long)seed, scale);

    flip_app_init(); /* editor/backup paths need the app up */

    fuzz_proto(20000u * scale);
    fuzz_ble_midi(8000u * scale);
    fuzz_ble_ll(12000u * scale);
    fuzz_ble_stack(8000u * scale);
    fuzz_gatt(8000u * scale);
    fuzz_backup(6000u * scale, 744u * scale);
    fuzz_nam(3000u * scale);
    fuzz_sbc_a2dp(8000u * scale);
    fuzz_usb_host(8000u * scale);

    if (failures) {
        printf("fuzz: %d FAILURES (seed 0x%llx)\n", failures,
               (unsigned long long)seed);
        return 1;
    }
    printf("fuzz: all parser targets passed\n");
    return 0;
}
