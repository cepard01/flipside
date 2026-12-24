/*
 * flip_ble_radio_test.c — offline tests for the BLE crypto
 * toolbox (flip_ble_crypto) and the radio HAL / connection-
 * event scheduler / loopback link (flip_ble_radio).
 *
 * Crypto vectors are the published ones: FIPS-197 Appendix B/C
 * AES-128 examples, Bluetooth Core Specification Vol. 3 Part H
 * c1/s1 examples and Vol. 6 Part C encryption sample data
 * (session key, LL_START_ENC_RSP and LL data packet CCM).
 * The loopback test then runs the whole stack for real:
 * advertising -> CONNECT_IND -> connection events -> SMP
 * Just Works pairing with c1/s1 -> LL encryption setup ->
 * AES-CCM protected ATT -> BLE-MIDI CC/PC into the app
 * handlers and editor SysEx back out as notifications.
 * App MIDI/editor handlers are stubbed here and record what
 * reached them (same pattern as flip_ble_gatt_a2dp_test.c);
 * the RNG is a deterministic test double, not entropy.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_radio.h"
#include "flip_ble_crypto.h"
#include "flip_ble_midi.h"
#include "flip_app.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); \
        failures++; \
    } \
} while (0)

static bool bytes_eq(const uint8_t *got, const uint8_t *want,
                     size_t len)
{
    return memcmp(got, want, len) == 0;
}
#define CHECK_BYTES(got, name, ...) do { \
    static const uint8_t want_[] = { __VA_ARGS__ }; \
    CHECK(bytes_eq((got), want_, sizeof(want_)), name); \
} while (0)

/* ---- app handler stubs ---- */
static int stub_cc_count, stub_pc_count, stub_editor_count;
static uint8_t stub_last_cc, stub_last_cc_value, stub_last_pc;
void flip_app_midi_cc(uint8_t cc, uint8_t value)
{
    stub_cc_count++;
    stub_last_cc = cc;
    stub_last_cc_value = value;
}
void flip_app_midi_pc(uint8_t program)
{
    stub_pc_count++;
    stub_last_pc = program;
}
void flip_app_midi_note(bool on, uint8_t note, uint8_t velocity)
{
    (void)on; (void)note; (void)velocity;
}
void flip_app_midi_note_from(uint8_t source, bool on,
                             uint8_t note, uint8_t velocity)
{ (void)source; flip_app_midi_note(on, note, velocity); }
void flip_app_midi_pitch_bend(int16_t bend) { (void)bend; }
void flip_app_midi_realtime(uint8_t b, uint32_t ms)
{ (void)b; (void)ms; }
uint32_t flip_hal_ms(void) { return 0; }
int flip_app_editor_handle(const flip_proto_msg_t *msg,
                           uint8_t *resp_cmd, uint8_t *out,
                           uint32_t out_cap)
{
    (void)msg;
    stub_editor_count++;
    if (out_cap < 2)
        return -1;
    *resp_cmd = FLIP_CMD_RESPONSE;
    out[0] = 'O';
    out[1] = 'K';
    return 2;
}

/* Deterministic RNG test double (xorshift32): proves the
 * plumbing calls for entropy; it is NOT a real RNG. */
typedef struct { uint32_t state; int calls; } rng_double_t;
static bool rng_double(void *ctx, uint8_t out[16])
{
    rng_double_t *r = ctx;
    r->calls++;
    for (int i = 0; i < 16; i++) {
        r->state ^= r->state << 13;
        r->state ^= r->state >> 17;
        r->state ^= r->state << 5;
        out[i] = (uint8_t)(r->state >> 24);
    }
    return true;
}
static bool rng_refuse(void *ctx, uint8_t out[16])
{
    (void)ctx; (void)out;
    return false;
}

/* Central ATT capture. */
#define ATT_CAP_MAX 24
static uint8_t att_cap[ATT_CAP_MAX][64];
static uint16_t att_cap_len[ATT_CAP_MAX];
static int att_cap_count;
static void att_capture(void *ctx, const uint8_t *pdu, uint16_t len)
{
    (void)ctx;
    if (att_cap_count < ATT_CAP_MAX && len <= 64u) {
        memcpy(att_cap[att_cap_count], pdu, len);
        att_cap_len[att_cap_count] = len;
        att_cap_count++;
    }
}
static int att_find_opcode(uint8_t opcode)
{
    for (int i = 0; i < att_cap_count; i++)
        if (att_cap_len[i] > 0u && att_cap[i][0] == opcode)
            return i;
    return -1;
}

/* Stack event capture. */
typedef struct {
    int pairing_complete, pairing_failed;
    uint8_t stk[16];
} evcap_t;
static void ev_capture(void *ctx, const flip_ble_event_t *ev)
{
    evcap_t *e = ctx;
    if (ev->type == FLIP_BLE_EV_PAIRING_COMPLETE) {
        e->pairing_complete++;
        memcpy(e->stk, ev->stk, 16);
    } else if (ev->type == FLIP_BLE_EV_PAIRING_FAILED) {
        e->pairing_failed++;
    }
}

static void reverse_bytes(const uint8_t *in, uint8_t *out, int len)
{
    for (int i = 0; i < len; i++)
        out[i] = in[len - 1 - i];
}

static void test_crypto_vectors(void)
{
    uint8_t out[64], tmp[16];

    /* FIPS-197 Appendix C.1 AES-128. */
    static const uint8_t key1[16] = {
        0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
        0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f };
    static const uint8_t pt1[16] = {
        0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,
        0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff };
    flip_aes128_encrypt(key1, pt1, out);
    CHECK_BYTES(out, "FIPS-197 AES-128 vector",
                0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,
                0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a);
    /* All-zero key/plaintext. */
    static const uint8_t zero16[16] = { 0 };
    flip_aes128_encrypt(zero16, zero16, out);
    CHECK_BYTES(out, "AES-128 zero vector",
                0x66,0xe9,0x4b,0xd4,0xef,0x8a,0x2c,0x3b,
                0x88,0x4c,0xfa,0x59,0xca,0x34,0x2b,0x2e);
    /* In-place aliasing. */
    memcpy(tmp, pt1, 16);
    flip_aes128_encrypt(key1, tmp, tmp);
    CHECK_BYTES(tmp, "AES-128 in-place",
                0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,
                0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a);

    /* c1 example (Vol. 3 Part H): k=0,
     * r=5783D52156AD6F0E6388274EC6702EE0,
     * preq=07071000000101, pres=05000800000302, iat=1, rat=0,
     * ia=A1A2A3A4A5A6, ra=B1B2B3B4B5B6 (all MSO-first in the
     * spec; reversed here into wire order) ->
     * 1E1E3FEF878988EAD2A74DC5BEF13B86. */
    {
        static const uint8_t r_mso[16] = {
            0x57,0x83,0xd5,0x21,0x56,0xad,0x6f,0x0e,
            0x63,0x88,0x27,0x4e,0xc6,0x70,0x2e,0xe0 };
        static const uint8_t pres_mso[7] = {
            0x05,0x00,0x08,0x00,0x00,0x03,0x02 };
        static const uint8_t preq_mso[7] = {
            0x07,0x07,0x10,0x00,0x00,0x01,0x01 };
        static const uint8_t ia_mso[6] = {
            0xa1,0xa2,0xa3,0xa4,0xa5,0xa6 };
        static const uint8_t ra_mso[6] = {
            0xb1,0xb2,0xb3,0xb4,0xb5,0xb6 };
        uint8_t r[16], pres[7], preq[7], ia[6], ra[6], got[16];
        reverse_bytes(r_mso, r, 16);
        reverse_bytes(pres_mso, pres, 7);
        reverse_bytes(preq_mso, preq, 7);
        reverse_bytes(ia_mso, ia, 6);
        reverse_bytes(ra_mso, ra, 6);
        CHECK(flip_ble_c1(NULL, zero16, r, pres, preq, 1, ia,
                          0, ra, got), "c1 runs");
        reverse_bytes(got, tmp, 16);
        CHECK_BYTES(tmp, "c1 spec example",
                    0x1e,0x1e,0x3f,0xef,0x87,0x89,0x88,0xea,
                    0xd2,0xa7,0x4d,0xc5,0xbe,0xf1,0x3b,0x86);
        CHECK(!flip_ble_c1(NULL, NULL, r, pres, preq, 1, ia,
                           0, ra, got), "c1 refuses NULL");
    }

    /* s1 example (Vol. 3 Part H): k=0,
     * r1=000F0E0D0C0B0A091122334455667788,
     * r2=010203040506070899AABBCCDDEEFF00 ->
     * 9A1FE1F0E8B0F49B5B4216AE796DA062. */
    {
        static const uint8_t r1_mso[16] = {
            0x00,0x0f,0x0e,0x0d,0x0c,0x0b,0x0a,0x09,
            0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88 };
        static const uint8_t r2_mso[16] = {
            0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,
            0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff,0x00 };
        uint8_t r1[16], r2[16], got[16];
        reverse_bytes(r1_mso, r1, 16);
        reverse_bytes(r2_mso, r2, 16);
        CHECK(flip_ble_s1(NULL, zero16, r1, r2, got), "s1 runs");
        reverse_bytes(got, tmp, 16);
        CHECK_BYTES(tmp, "s1 spec example",
                    0x9a,0x1f,0xe1,0xf0,0xe8,0xb0,0xf4,0x9b,
                    0x5b,0x42,0x16,0xae,0x79,0x6d,0xa0,0x62);
    }

    /* Session key + CCM sample data (Vol. 6 Part C). */
    {
        static const uint8_t ltk_wire[16] = {
            0xbf,0x01,0xfb,0x9d,0x4e,0xf3,0xbc,0x36,
            0xd8,0x74,0xf5,0x39,0x41,0x38,0x68,0x4c };
        static const uint8_t skd_c[8] = {
            0x13,0x02,0xf1,0xe0,0xdf,0xce,0xbd,0xac };
        static const uint8_t skd_p[8] = {
            0x79,0x68,0x57,0x46,0x35,0x24,0x13,0x02 };
        static const uint8_t iv_wire[8] = {
            0x24,0xab,0xdc,0xba,0xbe,0xba,0xaf,0xde };
        uint8_t sk[16];
        flip_ble_session_key(ltk_wire, skd_c, skd_p, sk);
        CHECK_BYTES(sk, "session key sample (wire order)",
                    0x66,0xc6,0xc2,0x27,0x8e,0x3b,0x8e,0x05,
                    0x3e,0x7e,0xa3,0x26,0x52,0x1b,0xad,0x99);

        /* LL_START_ENC_RSP1: central, counter 0, header 0x0F,
         * payload {0x06} -> 9F + MIC CDA7F448. */
        static const uint8_t start_rsp[1] = { 0x06 };
        int n = flip_ble_ccm_encrypt(sk, iv_wire, 0, true, 0x0f,
                                     start_rsp, 1, out,
                                     sizeof(out));
        CHECK(n == 5, "ccm start_rsp length");
        CHECK_BYTES(out, "ccm LL_START_ENC_RSP central",
                    0x9f,0xcd,0xa7,0xf4,0x48);
        /* LL_START_ENC_RSP2: peripheral, counter 0, header
         * 0x07 -> A3 + MIC 4C13A415. */
        n = flip_ble_ccm_encrypt(sk, iv_wire, 0, false, 0x07,
                                 start_rsp, 1, out, sizeof(out));
        CHECK(n == 5, "ccm start_rsp2 length");
        CHECK_BYTES(out, "ccm LL_START_ENC_RSP peripheral",
                    0xa3,0x4c,0x13,0xa4,0x15);

        /* Data packet 1: central, counter 1, header 0x0E,
         * 27-octet payload -> sample ciphertext + MIC. */
        static const uint8_t data1[27] = {
            0x17,0x00,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
            0x6a,0x6b,0x6c,0x6d,0x6e,0x6f,0x70,0x71,0x31,
            0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x30 };
        n = flip_ble_ccm_encrypt(sk, iv_wire, 1, true, 0x0e,
                                 data1, 27, out, sizeof(out));
        CHECK(n == 31, "ccm data1 length");
        CHECK_BYTES(out, "ccm data packet 1 sample",
                    0x7a,0x70,0xd6,0x64,0x15,0x22,0x6d,0xf2,
                    0x6b,0x17,0x83,0x9a,0x06,0x04,0x05,0x59,
                    0x6b,0xd6,0x56,0x4f,0x79,0x6b,0x5b,0x9c,
                    0xe6,0xff,0x32,0xf7,0x5a,0x6d,0x33);
        /* Decrypt round-trip + tamper/wrong-counter refusal. */
        uint8_t dec[64];
        int m = flip_ble_ccm_decrypt(sk, iv_wire, 1, true, 0x0e,
                                     out, 31, dec, sizeof(dec));
        CHECK(m == 27 && bytes_eq(dec, data1, 27),
              "ccm decrypt round-trip");
        out[3] = (uint8_t)(out[3] ^ 0x01u);
        CHECK(flip_ble_ccm_decrypt(sk, iv_wire, 1, true, 0x0e,
                                   out, 31, dec, sizeof(dec)) == -1,
              "ccm tampered ciphertext refused");
        CHECK(dec[0] == 0 && dec[26] == 0,
              "ccm failure zeroes plaintext");
        out[3] = (uint8_t)(out[3] ^ 0x01u);
        CHECK(flip_ble_ccm_decrypt(sk, iv_wire, 2, true, 0x0e,
                                   out, 31, dec, sizeof(dec)) == -1,
              "ccm wrong packet counter refused");
        CHECK(flip_ble_ccm_encrypt(sk, iv_wire, 1ull << 39,
                                   true, 0x0e, data1, 27, out,
                                   sizeof(out)) == -1,
              "ccm counter >= 2^39 refused");
        /* NESN/SN/MD bits are masked out of the AAD: flipping
         * them must not change the ciphertext/MIC. */
        uint8_t out2[64];
        int n2 = flip_ble_ccm_encrypt(sk, iv_wire, 1, true,
                                      0x0e | 0x1c, data1, 27,
                                      out2, sizeof(out2));
        CHECK(n2 == 31 && bytes_eq(out, out2, 31),
              "ccm AAD masks NESN/SN/MD");
    }

    /* Key truncation: most significant octets zeroed (wire
     * order: the last ones), clamped to 7..16. */
    {
        static const uint8_t key[16] = {
            1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
        uint8_t trunc[16];
        flip_ble_key_truncate_wire(key, 7, trunc);
        CHECK_BYTES(trunc, "key truncate to 7",
                    1,2,3,4,5,6,7,0,0,0,0,0,0,0,0,0);
        flip_ble_key_truncate_wire(key, 99, trunc);
        CHECK(bytes_eq(trunc, key, 16), "key truncate clamp 16");
    }
}

static flip_ble_ll_data_t test_ll(uint16_t latency)
{
    flip_ble_ll_data_t ll;
    memset(&ll, 0, sizeof(ll));
    ll.access_address = 0x9E3779B1u;
    ll.crc_init = 0xA1B2C3u;
    ll.win_size = 2;
    ll.win_offset = 0;
    ll.params.interval = 24;  /* 30 ms */
    ll.params.latency = latency;
    ll.params.timeout = 200;  /* 2 s */
    memset(ll.channel_map, 0xFF, 5);
    ll.channel_map[4] = 0x1F; /* channels 0..36 */
    ll.hop = 5;
    ll.sca = 0;
    return ll;
}

static void test_channel_selection(void)
{
    uint8_t map[5] = { 0xFF, 0xFF, 0xFF, 0xFF, 0x1F };
    uint8_t unmapped = 0;
    static const uint8_t want[8] = { 5, 10, 15, 20, 25, 30, 35, 3 };
    for (int i = 0; i < 8; i++)
        CHECK(flip_ble_radio_next_channel(&unmapped, 5, map)
                  == want[i],
              "CSA#1 full map hop 5");
    /* Sparse map: only channels 0 and 36 used; unmapped 5
     * remaps to index 5%2=1 -> channel 36. */
    uint8_t sparse[5] = { 0x01, 0, 0, 0, 0x10 };
    unmapped = 0;
    CHECK(flip_ble_radio_next_channel(&unmapped, 5, sparse) == 36,
          "CSA#1 remap onto used list");
    CHECK(flip_ble_radio_next_channel(&unmapped, 5, sparse) == 0,
          "CSA#1 remap wraps");
}

/* Full loopback: advertise, connect, pair, encrypt, MIDI. */
static void test_loopback_end_to_end(void)
{
    static flip_ble_radio_link_t link;
    static flip_ble_gatt_t gatt;
    rng_double_t rng_c = { 0x12345678u, 0 };
    rng_double_t rng_p = { 0x9abcdef1u, 0 };
    evcap_t ev_c = { 0 }, ev_p = { 0 };

    flip_ble_gatt_init(&gatt, NULL, NULL, "FLIPSIDE", 247);
    uint8_t adv[31];
    int adv_len = flip_ble_gatt_build_advertising(&gatt, adv,
                                                  sizeof(adv));
    CHECK(adv_len == 31, "adv payload built");

    flip_ble_radio_config_t ccfg, pcfg;
    memset(&ccfg, 0, sizeof(ccfg));
    memset(&pcfg, 0, sizeof(pcfg));
    ccfg.local_addr.bytes[0] = 0xC1;
    ccfg.local_addr.bytes[5] = 0xC0;
    ccfg.random = rng_double;
    ccfg.random_ctx = &rng_c;
    ccfg.att_rx = att_capture;
    ccfg.stack_event = ev_capture;
    ccfg.stack_event_ctx = &ev_c;
    pcfg.local_addr.bytes[0] = 0xB1;
    pcfg.local_addr.bytes[5] = 0xB0;
    pcfg.adv_data = adv;
    pcfg.adv_len = (uint8_t)adv_len;
    pcfg.random = rng_double;
    pcfg.random_ctx = &rng_p;
    pcfg.gatt = &gatt;
    pcfg.stack_event = ev_capture;
    pcfg.stack_event_ctx = &ev_p;
    flip_ble_radio_link_init(&link, &ccfg, &pcfg);

    /* AC791N HAL refuses honestly. */
    const flip_ble_radio_hal_t *hal = flip_ble_radio_ac791n_hal();
    uint8_t dummy[4] = { 0 };
    CHECK(hal->tx_air(hal->ctx, 37, dummy, 4)
              == FLIP_BLE_RADIO_ERR_UNVERIFIED,
          "AC791N HAL never fakes TX");

    CHECK(flip_ble_radio_start_advertising(&link.peripheral)
              == FLIP_BLE_RADIO_OK, "advertising starts");
    CHECK(flip_ble_radio_link_advertise(&link) == 3,
          "ADV_IND heard on 37/38/39");

    flip_ble_ll_data_t ll = test_ll(0);
    CHECK(flip_ble_radio_link_connect(&link, &ll, 1000000)
              == FLIP_BLE_RADIO_OK, "CONNECT_IND connects");
    CHECK(link.central.state == FLIP_BLE_RADIO_CONNECTED
          && link.peripheral.state == FLIP_BLE_RADIO_CONNECTED,
          "both endpoints connected");
    CHECK(gatt.connected, "GATT server connected");

    /* ATT MTU exchange in the clear, before pairing. */
    att_cap_count = 0;
    static const uint8_t mtu_req[3] = { 0x02, 100, 0x00 };
    CHECK(flip_ble_stack_tx_att(&link.central.stack, mtu_req, 3)
              == FLIP_BLE_OK, "MTU request queued");
    flip_ble_radio_link_settle(&link, 50);
    int idx = att_find_opcode(0x03);
    CHECK(idx >= 0 && att_cap_len[idx] == 3
          && att_cap[idx][1] == 0xF7,
          "MTU response over the air (247)");
    CHECK(flip_ble_gatt_mtu(&gatt) == 100, "effective MTU 100");

    /* CCCD subscribe so notifications can flow. */
    static const uint8_t cccd_on[5] = {
        0x12, 0x09, 0x00, 0x01, 0x00 };
    (void)flip_ble_stack_tx_att(&link.central.stack, cccd_on, 5);
    flip_ble_radio_link_settle(&link, 50);
    CHECK(flip_ble_gatt_notify_enabled(&gatt), "CCCD subscribed");

    /* SMP Just Works pairing with real c1/s1, then the radio
     * glue starts LL encryption with the STK automatically. */
    CHECK(flip_ble_stack_start_pairing(&link.central.stack)
              == FLIP_BLE_OK, "pairing starts");
    flip_ble_radio_link_settle(&link, 100);
    CHECK(ev_c.pairing_complete == 1 && ev_p.pairing_complete == 1,
          "pairing completes both sides");
    CHECK(ev_c.pairing_failed == 0 && ev_p.pairing_failed == 0,
          "no pairing failure");
    CHECK(bytes_eq(ev_c.stk, ev_p.stk, 16),
          "both sides derive the same STK");
    CHECK(flip_ble_radio_encrypted(&link.central)
          && flip_ble_radio_encrypted(&link.peripheral),
          "LL encryption on both sides");
    CHECK(link.central.stats.enc_setups == 1
          && link.peripheral.stats.enc_setups == 1,
          "encryption setup counted");
    CHECK(link.central.tx_counter >= 1
          && link.peripheral.tx_counter >= 1,
          "CCM counters advanced (START_ENC_RSP)");
    CHECK(link.central.stats.mic_errors == 0
          && link.peripheral.stats.mic_errors == 0,
          "no MIC errors on the happy path");
    CHECK(flip_ble_stack_smp_state(&link.central.stack)
              == FLIP_BLE_SMP_DONE
          && flip_ble_stack_smp_state(&link.peripheral.stack)
              == FLIP_BLE_SMP_DONE,
          "SMP done after encryption (no bonding)");

    /* Encrypted BLE-MIDI CC (Chocolate Plus CC20) + PC from
     * the central, as ATT write commands to the MIDI value. */
    stub_cc_count = stub_pc_count = 0;
    static const uint8_t cc_write[8] = {
        0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 20, 127 };
    static const uint8_t pc_write[7] = {
        0x52, 0x08, 0x00, 0x80, 0x80, 0xC0, 5 };
    (void)flip_ble_stack_tx_att(&link.central.stack, cc_write, 8);
    (void)flip_ble_stack_tx_att(&link.central.stack, pc_write, 7);
    flip_ble_radio_link_settle(&link, 50);
    CHECK(stub_cc_count == 1 && stub_last_cc == 20
          && stub_last_cc_value == 127,
          "encrypted CC20 reaches app handler");
    CHECK(stub_pc_count == 1 && stub_last_pc == 5,
          "encrypted PC reaches app handler");

    /* Editor PING SysEx in, response notification out — all
     * under CCM. */
    att_cap_count = 0;
    stub_editor_count = 0;
    {
        uint8_t body[6] = { 1, FLIP_CMD_PING, 0, 0, 0, 0 };
        uint16_t crc = flip_proto_crc16(body, 4);
        body[4] = (uint8_t)crc;
        body[5] = (uint8_t)(crc >> 8);
        uint8_t wire[24];
        int wn = 0;
        wire[wn++] = 0x80; wire[wn++] = 0x80;
        wire[wn++] = 0xF0; wire[wn++] = 'F'; wire[wn++] = 'S';
        uint8_t hdr = 0;
        for (int i = 0; i < 6; i++)
            if (body[i] & 0x80)
                hdr = (uint8_t)(hdr | (1u << i));
        wire[wn++] = hdr;
        for (int i = 0; i < 6; i++)
            wire[wn++] = (uint8_t)(body[i] & 0x7F);
        wire[wn++] = 0x80; /* timestamp before F7 */
        wire[wn++] = 0xF7;
        uint8_t pdu[32];
        pdu[0] = 0x52; pdu[1] = 0x08; pdu[2] = 0x00;
        memcpy(pdu + 3, wire, (size_t)wn);
        (void)flip_ble_stack_tx_att(&link.central.stack, pdu,
                                    (uint16_t)(3 + wn));
    }
    flip_ble_radio_link_settle(&link, 50);
    CHECK(stub_editor_count == 1, "editor PING handled");
    idx = att_find_opcode(0x1B); /* Handle Value Notification */
    CHECK(idx >= 0 && att_cap_len[idx] > 8
          && att_cap[idx][1] == 0x08 && att_cap[idx][2] == 0x00
          && att_cap[idx][5] == 0xF0 && att_cap[idx][6] == 'F'
          && att_cap[idx][7] == 'S',
          "editor reply notification received by central");

    /* Unsolicited peripheral notify (e.g. KEYS/preset change). */
    att_cap_count = 0;
    static const uint8_t notify_pkt[5] = {
        0x80, 0x80, 0xB0, 11, 64 };
    CHECK(flip_ble_gatt_notify_midi(&gatt, notify_pkt, 5)
              == FLIP_BLE_GATT_OK, "notify queued");
    flip_ble_radio_link_settle(&link, 50);
    idx = att_find_opcode(0x1B);
    CHECK(idx >= 0 && att_cap_len[idx] == 8
          && att_cap[idx][7] == 64,
          "unsolicited notify reaches central");

    /* Fault injection: one dropped + one corrupted air packet
     * must retransmit, not lose or duplicate the CC. */
    stub_cc_count = 0;
    link.drop_next = 1;
    static const uint8_t cc21[8] = {
        0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 21, 127 };
    (void)flip_ble_stack_tx_att(&link.central.stack, cc21, 8);
    flip_ble_radio_link_settle(&link, 50);
    CHECK(stub_cc_count == 1 && stub_last_cc == 21,
          "CC survives dropped air packet (retransmit)");
    CHECK(link.central.stats.air_dropped == 1,
          "drop counted");
    stub_cc_count = 0;
    link.corrupt_next = 1;
    static const uint8_t cc22[8] = {
        0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 22, 127 };
    (void)flip_ble_stack_tx_att(&link.central.stack, cc22, 8);
    flip_ble_radio_link_settle(&link, 50);
    CHECK(stub_cc_count == 1 && stub_last_cc == 22,
          "CC survives corrupted air packet (CRC + retx)");
    CHECK(link.peripheral.stats.crc_errors >= 1,
          "CRC error counted at receiver");

    /* Ack loss: peripheral response dropped, central
     * retransmits the same SN, duplicate suppression keeps
     * the CC single. */
    stub_cc_count = 0;
    link.drop_next_peripheral = 1;
    static const uint8_t cc23[8] = {
        0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 23, 127 };
    (void)flip_ble_stack_tx_att(&link.central.stack, cc23, 8);
    flip_ble_radio_link_settle(&link, 50);
    CHECK(stub_cc_count == 1 && stub_last_cc == 23,
          "CC delivered once despite ack loss");
    CHECK(link.peripheral.stats.pdu_rx_duplicate >= 1,
          "retransmission suppressed as duplicate");

    /* MIC tamper with repaired CRC: CCM rejects, peer
     * retransmits with the same counter, CC lands once. */
    stub_cc_count = 0;
    uint32_t mic_before = link.peripheral.stats.mic_errors;
    link.mic_tamper_next = 1;
    static const uint8_t cc11[8] = {
        0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 11, 99 };
    (void)flip_ble_stack_tx_att(&link.central.stack, cc11, 8);
    flip_ble_radio_link_settle(&link, 50);
    CHECK(stub_cc_count == 1 && stub_last_cc == 11
          && stub_last_cc_value == 99,
          "CC survives MIC tamper (retransmit)");
    CHECK(link.peripheral.stats.mic_errors == mic_before + 1,
          "MIC failure counted exactly once");

    flip_ble_radio_link_disconnect(&link);
    CHECK(link.central.state == FLIP_BLE_RADIO_DISCONNECTED
          && !gatt.connected, "disconnect propagates");
}

/* Latency skipping + supervision timeout + no-RNG refusal. */
static void test_latency_supervision_and_refusals(void)
{
    static flip_ble_radio_link_t link;
    rng_double_t rng_c = { 0x11111111u, 0 };
    flip_ble_radio_config_t ccfg, pcfg;
    memset(&ccfg, 0, sizeof(ccfg));
    memset(&pcfg, 0, sizeof(pcfg));
    ccfg.local_addr.bytes[0] = 0xC1;
    ccfg.random = rng_double;
    ccfg.random_ctx = &rng_c;
    ccfg.att_rx = att_capture;
    pcfg.local_addr.bytes[0] = 0xB1;
    pcfg.random = rng_refuse; /* peripheral has no entropy */
    flip_ble_radio_link_init(&link, &ccfg, &pcfg);
    (void)flip_ble_radio_start_advertising(&link.peripheral);
    flip_ble_ll_data_t ll = test_ll(2); /* latency 2 */
    CHECK(flip_ble_radio_link_connect(&link, &ll, 0)
              == FLIP_BLE_RADIO_OK, "latency link connects");

    /* First event is never skipped; then the peripheral may
     * skip 2 events while idle, delaying central data. */
    flip_ble_radio_link_tick(&link, link.central.anchor_us);
    static const uint8_t mtu_req[3] = { 0x02, 100, 0x00 };
    att_cap_count = 0;
    /* No GATT on this peripheral: ATT goes to att_rx = NULL,
     * so observe delivery via the stack ATT counter instead. */
    (void)flip_ble_stack_tx_att(&link.central.stack, mtu_req, 3);
    uint32_t rx_before = link.peripheral.stats.pdu_rx;
    flip_ble_radio_link_tick(&link, link.central.anchor_us);
    flip_ble_radio_link_tick(&link, link.central.anchor_us);
    CHECK(link.peripheral.stats.events_skipped_latency == 2,
          "peripheral skipped 2 latency events");
    CHECK(link.peripheral.stats.pdu_rx == rx_before,
          "central data not delivered during latency skip");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(link.peripheral.stats.pdu_rx > rx_before,
          "central data delivered after latency window");

    /* Encryption with an armed key but no peripheral RNG:
     * ENC_REQ is answered only if entropy exists; here the
     * peripheral must fail honestly, not invent SKD/IV. */
    static const uint8_t ltk[16] = {
        1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    CHECK(flip_ble_radio_arm_encryption(&link.peripheral, ltk, 16)
              == FLIP_BLE_RADIO_OK, "peripheral key armed");
    CHECK(flip_ble_radio_start_encryption(&link.central, ltk, 16)
              == FLIP_BLE_RADIO_OK, "central starts encryption");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(!flip_ble_radio_encrypted(&link.central)
          && !flip_ble_radio_encrypted(&link.peripheral),
          "no encryption without peripheral entropy");
    CHECK(link.peripheral.stats.enc_failures >= 1,
          "entropy failure counted, not faked");

    /* Supervision: jump far past the 2 s timeout with no
     * successful exchange (drop everything). */
    link.drop_next = 100000;
    flip_ble_radio_link_advance(&link, 3000000);
    CHECK(link.central.state == FLIP_BLE_RADIO_DISCONNECTED
          && link.central.stats.supervision_timeouts == 1,
          "supervision timeout disconnects");
}

int main(void)
{
    test_crypto_vectors();
    test_channel_selection();
    test_loopback_end_to_end();
    test_latency_supervision_and_refusals();
    if (failures == 0)
        printf("flip_ble_radio_test: all checks passed\n");
    else
        printf("flip_ble_radio_test: %d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
