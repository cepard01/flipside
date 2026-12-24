/*
 * flip_ble_stack_test.c — offline tests for the portable BLE
 * LL/L2CAP/SMP layer (flip_ble_stack). Two stack instances
 * are wired back to back through their LL TX sinks, so SMP
 * pairing and L2CAP fragmentation run end to end.
 *
 * The crypto callbacks below are deterministic TEST DOUBLES,
 * not cryptography: they only prove the state machine calls
 * c1/s1/random with consistent inputs on both sides. Real
 * AES-128 c1/s1 and a real RNG belong to the caller.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_stack.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); \
        failures++; \
    } \
} while (0)

/* ---- crypto test doubles (NOT cryptography) ---- */
typedef struct { uint8_t seed; int calls; } rng_double_t;
static bool rng_double(void *ctx, uint8_t out[16])
{
    rng_double_t *r = ctx;
    for (int i = 0; i < 16; i++)
        out[i] = (uint8_t)(r->seed + (uint8_t)(r->calls * 37)
                           + (uint8_t)(i * 11));
    r->calls++;
    return true;
}
static void hash_double(const uint8_t *parts[], const uint16_t lens[],
                        int nparts, uint8_t out[16])
{
    uint32_t h = 2166136261u;
    for (int p = 0; p < nparts; p++) {
        for (uint16_t i = 0; i < lens[p]; i++) {
            h ^= parts[p][i];
            h *= 16777619u;
        }
    }
    for (int i = 0; i < 16; i++) {
        h ^= h << 13;
        h ^= h >> 17;
        h ^= h << 5;
        out[i] = (uint8_t)(h >> 24);
    }
}
static bool confirm_double(void *ctx, const uint8_t tk[16],
                           const uint8_t rand[16],
                           const uint8_t pres[7],
                           const uint8_t preq[7], uint8_t iat,
                           const uint8_t ia[6], uint8_t rat,
                           const uint8_t ra[6], uint8_t out[16])
{
    (void)ctx;
    const uint8_t types[2] = { iat, rat };
    const uint8_t *parts[] = { tk, rand, pres, preq, types, ia, ra };
    const uint16_t lens[] = { 16, 16, 7, 7, 2, 6, 6 };
    hash_double(parts, lens, 7, out);
    return true;
}
static bool stk_double(void *ctx, const uint8_t tk[16],
                       const uint8_t srand[16],
                       const uint8_t mrand[16], uint8_t out[16])
{
    (void)ctx;
    const uint8_t *parts[] = { tk, srand, mrand };
    const uint16_t lens[] = { 16, 16, 16 };
    hash_double(parts, lens, 3, out);
    return true;
}

/* ---- loopback harness ---- */
#define CAP_PDUS 64
typedef struct {
    flip_ble_stack_t *peer;
    bool deliver;
    bool tamper_confirm;
    int cap_count;
    uint8_t cap[CAP_PDUS][64];
    uint16_t cap_len[CAP_PDUS];
} link_t;
static void link_tx(void *ctx, const uint8_t *pdu, uint16_t len)
{
    link_t *l = ctx;
    uint8_t copy[64];
    if (len > sizeof(copy))
        return;
    memcpy(copy, pdu, len);
    /* SMP confirm SDU in a single fragment: LL hdr(2) +
     * L2CAP hdr(4) + opcode at [6], confirm value from [7]. */
    if (l->tamper_confirm && len > 8u && copy[6] == 0x03u)
        copy[7] = (uint8_t)(copy[7] ^ 0xFFu);
    if (l->cap_count < CAP_PDUS) {
        memcpy(l->cap[l->cap_count], copy, len);
        l->cap_len[l->cap_count] = len;
        l->cap_count++;
    }
    if (l->deliver && l->peer != NULL)
        (void)flip_ble_stack_rx_ll_pdu(l->peer, copy, len);
}

typedef struct {
    int complete, failed, sec_req, conn_req, conn_result;
    int ll_control, keys_received, timeouts;
    uint8_t fail_reason;
    bool fail_remote, conn_accepted, stk_valid, authenticated;
    uint8_t stk[16];
    uint8_t auth_req, ll_opcode;
} evcap_t;
static void ev_cb(void *ctx, const flip_ble_event_t *ev)
{
    evcap_t *e = ctx;
    switch (ev->type) {
    case FLIP_BLE_EV_PAIRING_COMPLETE:
        e->complete++;
        e->stk_valid = ev->stk_valid;
        e->authenticated = ev->authenticated;
        memcpy(e->stk, ev->stk, 16);
        break;
    case FLIP_BLE_EV_PAIRING_FAILED:
        e->failed++;
        e->fail_reason = ev->reason;
        e->fail_remote = ev->remote;
        break;
    case FLIP_BLE_EV_SECURITY_REQUEST:
        e->sec_req++;
        e->auth_req = ev->auth_req;
        break;
    case FLIP_BLE_EV_CONN_PARAM_REQUEST:
        e->conn_req++;
        e->conn_accepted = ev->accepted;
        break;
    case FLIP_BLE_EV_CONN_PARAM_RESULT:
        e->conn_result++;
        e->conn_accepted = ev->accepted;
        break;
    case FLIP_BLE_EV_LL_CONTROL:
        e->ll_control++;
        e->ll_opcode = ev->opcode;
        break;
    case FLIP_BLE_EV_KEYS_RECEIVED:
        e->keys_received++;
        break;
    case FLIP_BLE_EV_PAIRING_TIMEOUT:
        e->timeouts++;
        break;
    default:
        break;
    }
}

typedef struct {
    int count;
    uint16_t len;
    uint8_t buf[FLIP_BLE_L2CAP_SDU_MAX];
} attcap_t;
static void att_cb(void *ctx, const uint8_t *pdu, uint16_t len)
{
    attcap_t *a = ctx;
    a->count++;
    a->len = len;
    if (len <= sizeof(a->buf))
        memcpy(a->buf, pdu, len);
}

static flip_ble_stack_t central, peripheral;
static link_t link_c, link_p;
static evcap_t ev_c, ev_p;
static attcap_t att_c, att_p;
static rng_double_t rng_c, rng_p;
static const uint8_t ltk_c[16] = { 0xC0 }, ltk_p[16] = { 0x90 };
static const uint8_t irk_c[16] = { 0xC1 }, irk_p[16] = { 0x91 };
static const uint8_t rand_c[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
static const uint8_t rand_p[8] = { 8, 7, 6, 5, 4, 3, 2, 1 };
static const flip_ble_addr_t addr_c = { { 1, 2, 3, 4, 5, 6 }, false };
static const flip_ble_addr_t addr_p = { { 0x11, 0x22, 0x33, 0x44,
                                          0x55, 0x66 }, true };

static void setup_pair(void)
{
    memset(&link_c, 0, sizeof(link_c));
    memset(&link_p, 0, sizeof(link_p));
    memset(&ev_c, 0, sizeof(ev_c));
    memset(&ev_p, 0, sizeof(ev_p));
    memset(&att_c, 0, sizeof(att_c));
    memset(&att_p, 0, sizeof(att_p));
    rng_c.seed = 0x30; rng_c.calls = 0;
    rng_p.seed = 0x70; rng_p.calls = 0;
    link_c.peer = &peripheral;
    link_p.peer = &central;
    link_c.deliver = link_p.deliver = true;

    flip_ble_stack_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.io_cap = FLIP_BLE_IO_NO_INPUT_NO_OUTPUT;
    cfg.bonding = true;
    cfg.initiator_key_dist = FLIP_BLE_KEYDIST_ENC
        | FLIP_BLE_KEYDIST_ID;
    cfg.responder_key_dist = FLIP_BLE_KEYDIST_ENC
        | FLIP_BLE_KEYDIST_ID;
    cfg.crypto.confirm = confirm_double;
    cfg.crypto.stk = stk_double;

    cfg.central = true;
    cfg.ll_tx = link_tx; cfg.ll_tx_ctx = &link_c;
    cfg.att_rx = att_cb; cfg.att_rx_ctx = &att_c;
    cfg.event = ev_cb; cfg.event_ctx = &ev_c;
    cfg.crypto.random = rng_double; cfg.crypto.ctx = &rng_c;
    cfg.keys.ltk = ltk_c; cfg.keys.ediv = 0x1234;
    cfg.keys.rand = rand_c; cfg.keys.irk = irk_c;
    cfg.keys.identity = &addr_c;
    flip_ble_stack_init(&central, &cfg);
    flip_ble_stack_set_local_address(&central, &addr_c);

    cfg.central = false;
    cfg.ll_tx_ctx = &link_p;
    cfg.att_rx_ctx = &att_p;
    cfg.event_ctx = &ev_p;
    cfg.crypto.ctx = &rng_p;
    cfg.keys.ltk = ltk_p; cfg.keys.ediv = 0x5678;
    cfg.keys.rand = rand_p; cfg.keys.irk = irk_p;
    cfg.keys.identity = &addr_p;
    flip_ble_stack_init(&peripheral, &cfg);
    flip_ble_stack_set_local_address(&peripheral, &addr_p);

    flip_ble_conn_params_t params = { 24, 0, 200 };
    flip_ble_stack_connected(&central, &addr_p, &params);
    flip_ble_stack_connected(&peripheral, &addr_c, &params);
}

static bool decide_reject(void *ctx,
                          const flip_ble_conn_param_range_t *r)
{
    (void)ctx; (void)r;
    return false;
}

/* Last captured SDU payload on a link (single-fragment PDUs
 * only, which all signaling/SMP PDUs here are except the
 * public-key one). Returns payload pointer or NULL. */
static const uint8_t *last_sdu(const link_t *l, uint16_t *len)
{
    if (l->cap_count == 0)
        return NULL;
    int i = l->cap_count - 1;
    if (l->cap_len[i] < 6u)
        return NULL;
    *len = (uint16_t)(l->cap_len[i] - 6u);
    return l->cap[i] + 6;
}

int main(void)
{
    /* ================= CRC-24 / whitening ================= */
    CHECK(flip_ble_crc24(NULL, 0, FLIP_BLE_ADV_CRC_INIT)
          == FLIP_BLE_ADV_CRC_INIT, "crc of empty is the preset");
    {
        /* ADV_IND, random addr 11..66, flags + name "FLIP". */
        uint8_t ad[16];
        uint16_t pos = 0;
        const uint8_t flags = 0x06;
        CHECK(flip_ble_ad_append(ad, sizeof(ad), &pos, 0x01,
                                 &flags, 1) == FLIP_BLE_OK,
              "ad append flags");
        CHECK(flip_ble_ad_append(ad, sizeof(ad), &pos, 0x09,
                                 (const uint8_t *)"FLIP", 4)
              == FLIP_BLE_OK && pos == 9u, "ad append name");
        CHECK(flip_ble_ad_append(ad, 10, &pos, 0x09,
                                 (const uint8_t *)"XX", 2)
              == FLIP_BLE_ERR_TOO_LONG && pos == 9u,
              "ad append refuses overflow");
        flip_ble_addr_t adv_addr = { { 0x11, 0x22, 0x33, 0x44,
                                       0x55, 0x66 }, true };
        uint8_t pdu[40];
        int n = flip_ble_adv_build_ind(FLIP_BLE_ADV_IND, &adv_addr,
                                       ad, (uint8_t)pos, pdu,
                                       sizeof(pdu));
        CHECK(n == 17 && pdu[0] == 0x40 && pdu[1] == 15,
              "adv_ind header: type + TxAdd random + length");
        /* CRC vector pinned from the spec bit model
         * (poly 0x65B, preset 0x555555, LSB-first data). */
        CHECK(flip_ble_crc24(pdu, (uint16_t)n, FLIP_BLE_ADV_CRC_INIT)
              == 0x98822Fu, "crc24 pinned vector");
        uint8_t with_crc[24];
        int m = flip_ble_crc24_append(pdu, (uint16_t)n,
                                      FLIP_BLE_ADV_CRC_INIT,
                                      with_crc, sizeof(with_crc));
        CHECK(m == n + 3 && with_crc[n] == 0x98
              && with_crc[n + 1] == 0x82 && with_crc[n + 2] == 0x2F,
              "crc appended MSB octet first");
        CHECK(flip_ble_crc24_verify(with_crc, (uint16_t)m,
                                    FLIP_BLE_ADV_CRC_INIT),
              "crc verify ok");
        with_crc[3] = (uint8_t)(with_crc[3] ^ 0x01u);
        CHECK(!flip_ble_crc24_verify(with_crc, (uint16_t)m,
                                     FLIP_BLE_ADV_CRC_INIT),
              "crc verify catches a flipped bit");
        CHECK(flip_ble_crc24_append(pdu, (uint16_t)n,
                                    FLIP_BLE_ADV_CRC_INIT,
                                    with_crc, 10)
              == FLIP_BLE_ERR_TOO_LONG, "crc append cap check");

        /* Whitening vectors from the spec LFSR position model. */
        uint8_t zeros[8] = { 0 };
        static const uint8_t want37[8] = { 0x8D, 0xD2, 0x57, 0xA1,
                                           0x3D, 0xA7, 0x66, 0xB0 };
        static const uint8_t want39[8] = { 0x1F, 0x37, 0x4A, 0x5F,
                                           0x85, 0xF6, 0x9C, 0x9A };
        uint8_t buf[8];
        memcpy(buf, zeros, 8);
        CHECK(flip_ble_whiten(buf, 8, 37) == FLIP_BLE_OK
              && memcmp(buf, want37, 8) == 0,
              "whitening ch37 pinned vector");
        memcpy(buf, zeros, 8);
        CHECK(flip_ble_whiten(buf, 8, 39) == FLIP_BLE_OK
              && memcmp(buf, want39, 8) == 0,
              "whitening ch39 pinned vector");
        CHECK(flip_ble_whiten(buf, 8, 40) == FLIP_BLE_ERR_ARG,
              "whitening rejects channel 40");
        for (uint8_t ch = 0; ch < 40u; ch++) {
            uint8_t data[20], orig[20];
            for (int i = 0; i < 20; i++)
                orig[i] = data[i] = (uint8_t)(i * 37 + ch);
            (void)flip_ble_whiten(data, 20, ch);
            CHECK(memcmp(data, orig, 20) != 0,
                  "whitening changes data");
            (void)flip_ble_whiten(data, 20, ch);
            CHECK(memcmp(data, orig, 20) == 0,
                  "whitening is its own inverse");
        }

        /* Whole air packet round trip on each adv channel. */
        for (uint8_t ch = 37; ch < 40u; ch++) {
            uint8_t air[32], back[40];
            int an = flip_ble_air_encode(FLIP_BLE_ADV_AA,
                                         FLIP_BLE_ADV_CRC_INIT, ch,
                                         pdu, (uint16_t)n, air,
                                         sizeof(air));
            CHECK(an == 5 + n + 3 && air[0] == 0xAA
                  && air[1] == 0xD6 && air[2] == 0xBE
                  && air[3] == 0x89 && air[4] == 0x8E,
                  "air packet preamble + access address");
            int bn = flip_ble_air_decode(FLIP_BLE_ADV_AA,
                                         FLIP_BLE_ADV_CRC_INIT, ch,
                                         air, (uint16_t)an, back,
                                         sizeof(back));
            CHECK(bn == n && memcmp(back, pdu, (size_t)n) == 0,
                  "air packet round trip");
            air[8] = (uint8_t)(air[8] ^ 0x10u);
            CHECK(flip_ble_air_decode(FLIP_BLE_ADV_AA,
                                      FLIP_BLE_ADV_CRC_INIT, ch,
                                      air, (uint16_t)an, back,
                                      sizeof(back))
                  == FLIP_BLE_ERR_CRC,
                  "air packet corruption caught by CRC");
        }
        CHECK(flip_ble_preamble(0x8E89BED6u) == 0xAA
              && flip_ble_preamble(0x8E89BED7u) == 0x55,
              "preamble follows access-address LSB");
    }

    /* ================= advertising codec ================= */
    {
        flip_ble_adv_pdu_t dec;
        uint8_t pdu[40];
        int n = flip_ble_adv_build_scan_req(&addr_c, &addr_p, pdu,
                                            sizeof(pdu));
        CHECK(n == 14 && pdu[0] == 0x83,
              "scan_req header: type + RxAdd random");
        CHECK(flip_ble_adv_decode(pdu, (uint16_t)n, &dec)
              == FLIP_BLE_OK && dec.type == FLIP_BLE_SCAN_REQ
              && !dec.tx_add && dec.rx_add
              && dec.payload_len == 12,
              "scan_req decode");
        n = flip_ble_adv_build_direct_ind(&addr_p, &addr_c, pdu,
                                          sizeof(pdu));
        CHECK(n == 14 && pdu[0] == 0x41, "direct_ind header");
        static const uint8_t bad_type[] = { 0x07, 0x06,
                                            1, 2, 3, 4, 5, 6 };
        CHECK(flip_ble_adv_decode(bad_type, sizeof(bad_type), &dec)
              == FLIP_BLE_ERR_MALFORMED, "adv type 7 rejected");
        static const uint8_t bad_len[] = { 0x00, 0x0A, 1, 2, 3 };
        CHECK(flip_ble_adv_decode(bad_len, sizeof(bad_len), &dec)
              == FLIP_BLE_ERR_MALFORMED, "adv length mismatch");
        static const uint8_t bad_ad[] = { 0x05, 0x09, 'F', 'L' };
        CHECK(!flip_ble_ad_data_valid(bad_ad, sizeof(bad_ad)),
              "ad structure overrun rejected");
        static const uint8_t zero_ad[] = { 0x00 };
        CHECK(!flip_ble_ad_data_valid(zero_ad, sizeof(zero_ad)),
              "ad zero length rejected");
        CHECK(flip_ble_ad_data_valid(NULL, 0), "empty ad data ok");
        uint8_t big_ad[32];
        memset(big_ad, 0, sizeof(big_ad));
        CHECK(flip_ble_adv_build_ind(FLIP_BLE_ADV_IND, &addr_p,
                                     big_ad, 32, pdu, sizeof(pdu))
              == FLIP_BLE_ERR_MALFORMED, "adv data over 31 refused");
    }

    /* ================= CONNECT_IND ================= */
    {
        flip_ble_ll_data_t ll;
        memset(&ll, 0, sizeof(ll));
        ll.access_address = 0x9A7B3C4Du;
        ll.crc_init = 0xABCDEFu;
        ll.win_size = 3;
        ll.win_offset = 2;
        ll.params.interval = 24;
        ll.params.latency = 0;
        ll.params.timeout = 200;
        memset(ll.channel_map, 0xFF, 5);
        ll.channel_map[4] = 0x1F;
        ll.hop = 7;
        ll.sca = 1;
        uint8_t pdu[40];
        int n = flip_ble_connect_ind_build(&addr_c, &addr_p, &ll,
                                           pdu, sizeof(pdu));
        CHECK(n == 36 && pdu[0] == 0x85 && pdu[1] == 34,
              "connect_ind header + length");
        flip_ble_addr_t init, adv;
        flip_ble_ll_data_t back;
        CHECK(flip_ble_connect_ind_parse(pdu, (uint16_t)n, &init,
                                         &adv, &back)
              == FLIP_BLE_OK
              && memcmp(init.bytes, addr_c.bytes, 6) == 0
              && !init.random && adv.random
              && back.access_address == ll.access_address
              && back.crc_init == ll.crc_init
              && back.win_size == 3 && back.win_offset == 2
              && back.params.interval == 24
              && back.params.timeout == 200
              && back.hop == 7 && back.sca == 1
              && flip_ble_channel_map_count(back.channel_map)
                     == 37,
              "connect_ind round trip");
        flip_ble_ll_data_t bad = ll;
        bad.hop = 4;
        CHECK(flip_ble_connect_ind_build(&addr_c, &addr_p, &bad,
                                         pdu, sizeof(pdu))
              == FLIP_BLE_ERR_MALFORMED, "hop below 5 rejected");
        bad = ll;
        memset(bad.channel_map, 0, 5);
        bad.channel_map[0] = 0x01;
        CHECK(!flip_ble_ll_data_valid(&bad),
              "channel map with one channel rejected");
        bad = ll;
        bad.params.interval = 5;
        CHECK(!flip_ble_ll_data_valid(&bad),
              "interval below 6 rejected");
        bad = ll;
        bad.params.latency = 10;
        bad.params.timeout = 20; /* 20*4 !> 11*24 */
        CHECK(!flip_ble_ll_data_valid(&bad),
              "timeout too short for latency rejected");
        flip_ble_conn_param_range_t range = { 12, 24, 0, 200 };
        CHECK(flip_ble_conn_param_range_valid(&range),
              "conn param range valid");
        range.interval_min = 30;
        CHECK(!flip_ble_conn_param_range_valid(&range),
              "conn param range min>max rejected");
    }

    /* ================= data PDU header ================= */
    {
        uint8_t pdu[32];
        const uint8_t payload[] = { 9, 8, 7 };
        int n = flip_ble_data_pdu_encode(FLIP_BLE_LLID_START, true,
                                         false, true, payload, 3,
                                         pdu, sizeof(pdu));
        CHECK(n == 5 && pdu[0] == (0x02 | 0x04 | 0x10)
              && pdu[1] == 3, "data pdu header bits");
        flip_ble_data_pdu_t dec;
        CHECK(flip_ble_data_pdu_decode(pdu, (uint16_t)n, &dec)
              == FLIP_BLE_OK && dec.llid == FLIP_BLE_LLID_START
              && dec.nesn && !dec.sn && dec.md && !dec.cp
              && dec.payload_len == 3 && dec.payload[0] == 9,
              "data pdu decode");
        static const uint8_t with_cte[] = { 0x22, 0x05, 0x10,
                                            1, 2, 3, 4 };
        CHECK(flip_ble_data_pdu_decode(with_cte, sizeof(with_cte),
                                       &dec) == FLIP_BLE_OK
              && dec.cp && dec.cte_info == 0x10
              && dec.payload_len == 4 && dec.payload[0] == 1,
              "data pdu CP/CTE info parsed");
        static const uint8_t reserved[] = { 0x00, 0x00 };
        CHECK(flip_ble_data_pdu_decode(reserved, sizeof(reserved),
                                       &dec)
              == FLIP_BLE_ERR_MALFORMED, "LLID 0 rejected");
        CHECK(flip_ble_data_pdu_encode(0, false, false, false,
                                       payload, 3, pdu,
                                       sizeof(pdu))
              == FLIP_BLE_ERR_ARG, "encode LLID 0 refused");
    }

    /* ================= L2CAP fragmentation ================= */
    setup_pair();
    {
        uint8_t sdu[100];
        for (int i = 0; i < 100; i++)
            sdu[i] = (uint8_t)i;
        CHECK(flip_ble_stack_tx_att(&central, sdu, sizeof(sdu))
              == FLIP_BLE_OK, "att sdu tx");
        CHECK(link_c.cap_count == 4,
              "100-byte sdu fragments 23+27+27+23 at LL 27");
        CHECK((link_c.cap[0][0] & 0x03u) == FLIP_BLE_LLID_START
              && (link_c.cap[1][0] & 0x03u)
                     == FLIP_BLE_LLID_CONTINUATION,
              "fragment LLIDs start then continuation");
        CHECK(att_p.count == 1 && att_p.len == 100
              && memcmp(att_p.buf, sdu, 100) == 0,
              "att sdu reassembled byte-exact");
        CHECK(flip_ble_stack_tx_l2cap(&central, 0x0040, sdu, 4)
              == FLIP_BLE_ERR_UNSUPPORTED,
              "non-fixed CID refused on tx");
        flip_ble_stack_disconnected(&central);
        CHECK(flip_ble_stack_tx_att(&central, sdu, 4)
              == FLIP_BLE_ERR_NOT_CONNECTED,
              "tx while disconnected refused");
        CHECK(flip_ble_stack_rx_ll_pdu(&central, link_c.cap[0],
                                       link_c.cap_len[0])
              == FLIP_BLE_ERR_NOT_CONNECTED,
              "rx while disconnected refused");
    }
    setup_pair();
    {
        /* Reassembly abuse, fed as raw LL PDUs. */
        uint8_t pdu[40];
        const uint8_t frag[] = { 1, 2, 3 };
        int n = flip_ble_data_pdu_encode(
            FLIP_BLE_LLID_CONTINUATION, false, false, false, frag,
            3, pdu, sizeof(pdu));
        CHECK(flip_ble_stack_rx_ll_pdu(&peripheral, pdu,
                                       (uint16_t)n)
              == FLIP_BLE_ERR_MALFORMED,
              "continuation without start dropped");
        /* Start a 10-byte ATT SDU, then abandon it with a new
         * complete SDU. */
        uint8_t start[9] = { 10, 0, 0x04, 0x00, 1, 2, 3, 4, 5 };
        n = flip_ble_data_pdu_encode(FLIP_BLE_LLID_START, false,
                                     false, false, start,
                                     sizeof(start), pdu,
                                     sizeof(pdu));
        CHECK(flip_ble_stack_rx_ll_pdu(&peripheral, pdu,
                                       (uint16_t)n) == FLIP_BLE_OK
              && att_p.count == 0, "partial sdu buffered");
        uint8_t whole[7] = { 3, 0, 0x04, 0x00, 0xAA, 0xBB, 0xCC };
        n = flip_ble_data_pdu_encode(FLIP_BLE_LLID_START, false,
                                     false, false, whole,
                                     sizeof(whole), pdu,
                                     sizeof(pdu));
        CHECK(flip_ble_stack_rx_ll_pdu(&peripheral, pdu,
                                       (uint16_t)n) == FLIP_BLE_OK
              && att_p.count == 1 && att_p.len == 3
              && att_p.buf[0] == 0xAA,
              "new start abandons partial sdu");
        /* Oversize SDU declaration. */
        uint8_t huge[6] = { 0x58, 0x02, 0x04, 0x00, 1, 2 };
        n = flip_ble_data_pdu_encode(FLIP_BLE_LLID_START, false,
                                     false, false, huge,
                                     sizeof(huge), pdu,
                                     sizeof(pdu));
        CHECK(flip_ble_stack_rx_ll_pdu(&peripheral, pdu,
                                       (uint16_t)n)
              == FLIP_BLE_ERR_MALFORMED, "oversize sdu dropped");
        /* Unknown CID: dropped, counted, not dispatched. */
        uint8_t unknown[6] = { 2, 0, 0x40, 0x00, 1, 2 };
        n = flip_ble_data_pdu_encode(FLIP_BLE_LLID_START, false,
                                     false, false, unknown,
                                     sizeof(unknown), pdu,
                                     sizeof(pdu));
        uint32_t dropped = peripheral.stats.l2cap_dropped;
        CHECK(flip_ble_stack_rx_ll_pdu(&peripheral, pdu,
                                       (uint16_t)n) == FLIP_BLE_OK
              && peripheral.stats.l2cap_dropped == dropped + 1,
              "unknown CID dropped and counted");
        /* Empty PDU and LL control PDU. */
        n = flip_ble_data_pdu_encode(FLIP_BLE_LLID_CONTINUATION,
                                     false, false, false, NULL, 0,
                                     pdu, sizeof(pdu));
        CHECK(flip_ble_stack_rx_ll_pdu(&peripheral, pdu,
                                       (uint16_t)n) == FLIP_BLE_OK,
              "empty ll pdu inert");
        const uint8_t ctrl[] = { FLIP_BLE_LL_VERSION_IND,
                                 0x0B, 0x00, 0x00, 0x00, 0x00 };
        n = flip_ble_data_pdu_encode(FLIP_BLE_LLID_CONTROL, false,
                                     false, false, ctrl,
                                     sizeof(ctrl), pdu,
                                     sizeof(pdu));
        CHECK(flip_ble_stack_rx_ll_pdu(&peripheral, pdu,
                                       (uint16_t)n) == FLIP_BLE_OK
              && ev_p.ll_control == 1
              && ev_p.ll_opcode == FLIP_BLE_LL_VERSION_IND,
              "ll control reported, not executed");
    }

    /* ================= signaling ================= */
    setup_pair();
    {
        flip_ble_conn_param_range_t range = { 12, 24, 0, 200 };
        CHECK(flip_ble_stack_request_conn_params(&peripheral,
                                                 &range)
              == FLIP_BLE_OK, "conn param request sent");
        CHECK(ev_c.conn_req == 1 && ev_c.conn_accepted,
              "central accepted valid range");
        CHECK(ev_p.conn_result == 1 && ev_p.conn_accepted,
              "peripheral got accepted result");
        central.cfg.conn_param_decide = decide_reject;
        CHECK(flip_ble_stack_request_conn_params(&peripheral,
                                                 &range)
              == FLIP_BLE_OK, "second conn param request");
        CHECK(ev_p.conn_result == 2 && !ev_p.conn_accepted,
              "decide callback rejection honoured");
        flip_ble_conn_param_range_t bad = { 4, 24, 0, 200 };
        int before = link_p.cap_count;
        CHECK(flip_ble_stack_request_conn_params(&peripheral,
                                                 &bad)
              == FLIP_BLE_ERR_MALFORMED
              && link_p.cap_count == before,
              "invalid range never sent");
        /* Crafted invalid request on the wire: answered with
         * result 1 (rejected). */
        const uint8_t req[] = { 0x12, 0x09, 8, 0, 4, 0, 24, 0,
                                0, 0, 200, 0 };
        link_c.cap_count = 0;
        (void)flip_ble_stack_tx_l2cap(&peripheral,
                                      FLIP_BLE_CID_SIGNALING, req,
                                      sizeof(req));
        uint16_t slen = 0;
        const uint8_t *rsp = last_sdu(&link_c, &slen);
        CHECK(rsp != NULL && slen == 6 && rsp[0] == 0x13
              && rsp[1] == 0x09 && rsp[4] == 1 && rsp[5] == 0,
              "invalid wire range rejected with result 1");
        /* Unknown signaling command: Command Reject, reason 0. */
        const uint8_t unknown[] = { 0x14, 0x0A, 0, 0 };
        link_c.cap_count = 0;
        (void)flip_ble_stack_tx_l2cap(&peripheral,
                                      FLIP_BLE_CID_SIGNALING,
                                      unknown, sizeof(unknown));
        rsp = last_sdu(&link_c, &slen);
        CHECK(rsp != NULL && rsp[0] == 0x01 && rsp[1] == 0x0A
              && rsp[4] == 0 && rsp[5] == 0,
              "unknown signaling command rejected");
        /* Signaling SDU over the 23-byte MTU: reject reason 1
         * with our MTU. */
        uint8_t big[30];
        memset(big, 0, sizeof(big));
        big[0] = 0x12; big[1] = 0x0B; big[2] = 26;
        link_c.cap_count = 0;
        (void)flip_ble_stack_tx_l2cap(&peripheral,
                                      FLIP_BLE_CID_SIGNALING, big,
                                      sizeof(big));
        rsp = last_sdu(&link_c, &slen);
        CHECK(rsp != NULL && rsp[0] == 0x01 && rsp[4] == 1
              && rsp[6] == FLIP_BLE_SIG_MTU,
              "oversize signaling rejected with MTU");
    }

    /* ================= SMP Just Works, full loop ================= */
    setup_pair();
    {
        CHECK(flip_ble_stack_start_pairing(&peripheral)
              == FLIP_BLE_ERR_STATE,
              "peripheral cannot start pairing");
        CHECK(flip_ble_stack_start_pairing(&central) == FLIP_BLE_OK,
              "central starts pairing");
        CHECK(ev_c.complete == 1 && ev_p.complete == 1,
              "both sides complete pairing");
        CHECK(ev_c.stk_valid && ev_p.stk_valid
              && memcmp(ev_c.stk, ev_p.stk, 16) == 0,
              "both sides derive the same STK");
        CHECK(!ev_c.authenticated && !ev_p.authenticated,
              "Just Works honestly unauthenticated");
        CHECK(flip_ble_stack_smp_state(&central)
                  == FLIP_BLE_SMP_WAIT_ENCRYPTION
              && flip_ble_stack_smp_state(&peripheral)
                     == FLIP_BLE_SMP_WAIT_ENCRYPTION,
              "waiting for LL encryption after pairing");
        CHECK(central.negotiated_key_size == 16
              && central.negotiated_bonding,
              "key size and bonding negotiated");
        /* Encryption on: key distribution both ways. */
        CHECK(flip_ble_stack_encryption_enabled(&peripheral, true,
                                                16)
              == FLIP_BLE_OK, "peripheral encryption enabled");
        CHECK(central.have_peer_ltk
              && memcmp(central.peer_ltk, ltk_p, 16) == 0
              && central.peer_ediv == 0x5678
              && central.have_peer_irk
              && memcmp(central.peer_irk, irk_p, 16) == 0
              && central.have_peer_identity
              && central.peer_identity.random,
              "central stored peripheral keys");
        CHECK(flip_ble_stack_encryption_enabled(&central, true, 16)
              == FLIP_BLE_OK, "central encryption enabled");
        CHECK(peripheral.have_peer_ltk
              && memcmp(peripheral.peer_ltk, ltk_c, 16) == 0
              && peripheral.peer_ediv == 0x1234,
              "peripheral stored central keys");
        CHECK(flip_ble_stack_smp_state(&central)
                  == FLIP_BLE_SMP_DONE
              && flip_ble_stack_smp_state(&peripheral)
                     == FLIP_BLE_SMP_DONE,
              "pairing done after key distribution");
        CHECK(ev_c.keys_received >= 4 && ev_p.keys_received >= 4,
              "key distribution events fired");
    }

    /* Tampered confirm: pairing fails, nobody completes. */
    setup_pair();
    link_c.tamper_confirm = true;
    CHECK(flip_ble_stack_start_pairing(&central) == FLIP_BLE_OK,
          "tamper run starts");
    CHECK(ev_c.complete == 0 && ev_p.complete == 0,
          "tampered confirm completes nobody");
    CHECK(ev_p.failed == 1 && !ev_p.fail_remote
          && ev_p.fail_reason == FLIP_BLE_SMP_FAIL_CONFIRM_VALUE,
          "peripheral fails confirm value");
    CHECK(ev_c.failed == 1 && ev_c.fail_remote
          && ev_c.fail_reason == FLIP_BLE_SMP_FAIL_CONFIRM_VALUE,
          "central sees remote confirm failure");
    CHECK(flip_ble_stack_smp_state(&central) == FLIP_BLE_SMP_IDLE
          && flip_ble_stack_smp_state(&peripheral)
                 == FLIP_BLE_SMP_IDLE,
          "states reset after failure");

    /* Missing crypto: refused, never faked. */
    setup_pair();
    peripheral.cfg.crypto.random = NULL;
    peripheral.cfg.crypto.confirm = NULL;
    peripheral.cfg.crypto.stk = NULL;
    CHECK(flip_ble_stack_start_pairing(&central) == FLIP_BLE_OK,
          "no-crypto run starts");
    CHECK(ev_c.failed == 1 && ev_c.fail_remote
          && ev_c.fail_reason
                 == FLIP_BLE_SMP_FAIL_PAIRING_NOT_SUPPORTED
          && ev_c.complete == 0,
          "peripheral without crypto refuses pairing");
    setup_pair();
    central.cfg.crypto.confirm = NULL;
    CHECK(flip_ble_stack_start_pairing(&central)
          == FLIP_BLE_ERR_UNSUPPORTED,
          "central without crypto cannot start");

    /* LE SC requested by peer: SC bit cleared in our response
     * (legacy fallback), public key then refused honestly. */
    setup_pair();
    {
        const uint8_t req[] = { 0x01, 0x03, 0x00, 0x0D, 16,
                                0x03, 0x03 };
        link_p.cap_count = 0;
        (void)flip_ble_stack_tx_l2cap(&central, FLIP_BLE_CID_SMP,
                                      req, sizeof(req));
        uint16_t slen = 0;
        const uint8_t *rsp = last_sdu(&link_p, &slen);
        CHECK(rsp != NULL && rsp[0] == 0x02
              && (rsp[3] & FLIP_BLE_AUTH_SC) == 0,
              "SC bit cleared in pairing response");
        CHECK(peripheral.peer_sc,
              "peer SC request parsed and recorded");
        uint8_t pubkey[65];
        memset(pubkey, 0xA5, sizeof(pubkey));
        pubkey[0] = 0x0C;
        pubkey[1] = 0x04;
        link_p.cap_count = 0;
        (void)flip_ble_stack_tx_l2cap(&central, FLIP_BLE_CID_SMP,
                                      pubkey, sizeof(pubkey));
        rsp = last_sdu(&link_p, &slen);
        CHECK(rsp != NULL && rsp[0] == 0x05
              && rsp[1] == FLIP_BLE_SMP_FAIL_PAIRING_NOT_SUPPORTED,
              "public key refused: no fake ECDH");
        CHECK(flip_ble_stack_smp_state(&peripheral)
              == FLIP_BLE_SMP_IDLE, "state reset after SC refusal");
    }

    /* require_sc: a legacy-only peer is refused up front. */
    setup_pair();
    peripheral.cfg.require_sc = true;
    CHECK(flip_ble_stack_start_pairing(&central) == FLIP_BLE_OK,
          "require-sc run starts");
    CHECK(ev_c.failed == 1 && ev_c.fail_remote
          && ev_c.fail_reason
                 == FLIP_BLE_SMP_FAIL_AUTH_REQUIREMENTS,
          "legacy peer refused when SC required");

    /* MITM with passkey-capable IO: refused, not faked. */
    setup_pair();
    central.cfg.io_cap = FLIP_BLE_IO_DISPLAY_ONLY;
    central.cfg.mitm = true;
    peripheral.cfg.io_cap = FLIP_BLE_IO_KEYBOARD_ONLY;
    peripheral.cfg.mitm = true;
    CHECK(flip_ble_stack_start_pairing(&central) == FLIP_BLE_OK,
          "mitm run starts");
    CHECK(ev_c.failed == 1
          && ev_c.fail_reason
                 == FLIP_BLE_SMP_FAIL_AUTH_REQUIREMENTS,
          "passkey method refused honestly");

    /* Feature-exchange rejections on the wire. */
    setup_pair();
    {
        const uint8_t small_key[] = { 0x01, 0x03, 0x00, 0x01, 6,
                                      0x00, 0x00 };
        link_p.cap_count = 0;
        (void)flip_ble_stack_tx_l2cap(&central, FLIP_BLE_CID_SMP,
                                      small_key,
                                      sizeof(small_key));
        uint16_t slen = 0;
        const uint8_t *rsp = last_sdu(&link_p, &slen);
        CHECK(rsp != NULL && rsp[0] == 0x05
              && rsp[1] == FLIP_BLE_SMP_FAIL_ENCRYPTION_KEY_SIZE,
              "max key size below 7 refused");
        const uint8_t oob[] = { 0x01, 0x03, 0x01, 0x01, 16,
                                0x00, 0x00 };
        link_p.cap_count = 0;
        (void)flip_ble_stack_tx_l2cap(&central, FLIP_BLE_CID_SMP,
                                      oob, sizeof(oob));
        rsp = last_sdu(&link_p, &slen);
        CHECK(rsp != NULL && rsp[0] == 0x05
              && rsp[1] == FLIP_BLE_SMP_FAIL_OOB_NOT_AVAILABLE,
              "OOB refused: no OOB data here");
        const uint8_t unknown[] = { 0x7F };
        link_p.cap_count = 0;
        (void)flip_ble_stack_tx_l2cap(&central, FLIP_BLE_CID_SMP,
                                      unknown, sizeof(unknown));
        rsp = last_sdu(&link_p, &slen);
        CHECK(rsp != NULL && rsp[0] == 0x05
              && rsp[1]
                     == FLIP_BLE_SMP_FAIL_COMMAND_NOT_SUPPORTED,
              "unknown SMP opcode refused");
    }

    /* Security Request both directions. */
    setup_pair();
    CHECK(flip_ble_stack_send_security_request(&central)
          == FLIP_BLE_ERR_STATE,
          "central cannot send security request");
    CHECK(flip_ble_stack_send_security_request(&peripheral)
          == FLIP_BLE_OK, "peripheral sends security request");
    CHECK(ev_c.sec_req == 1
          && (ev_c.auth_req & FLIP_BLE_AUTH_BONDING_MASK) == 1,
          "central got security request with bonding");
    {
        const uint8_t sec[] = { 0x0B, 0x01 };
        link_p.cap_count = 0;
        (void)flip_ble_stack_tx_l2cap(&central, FLIP_BLE_CID_SMP,
                                      sec, sizeof(sec));
        uint16_t slen = 0;
        const uint8_t *rsp = last_sdu(&link_p, &slen);
        CHECK(rsp != NULL && rsp[0] == 0x05
              && rsp[1]
                     == FLIP_BLE_SMP_FAIL_COMMAND_NOT_SUPPORTED,
              "security request to peripheral refused");
    }

    /* Pairing Failed from the peer; SMP timeout. */
    setup_pair();
    link_c.deliver = false;
    CHECK(flip_ble_stack_start_pairing(&central) == FLIP_BLE_OK,
          "pairing started, request held");
    flip_ble_stack_tick(&central, FLIP_BLE_SMP_TIMEOUT_MS - 1u);
    CHECK(flip_ble_stack_smp_state(&central)
          == FLIP_BLE_SMP_WAIT_RESPONSE, "no early timeout");
    flip_ble_stack_tick(&central, 1);
    CHECK(flip_ble_stack_smp_state(&central) == FLIP_BLE_SMP_IDLE
          && ev_c.timeouts == 1, "smp timeout abandons pairing");
    setup_pair();
    link_c.deliver = false;
    CHECK(flip_ble_stack_start_pairing(&central) == FLIP_BLE_OK,
          "pairing started again");
    {
        const uint8_t failed[] = { 0x05,
                                   FLIP_BLE_SMP_FAIL_REPEATED_ATTEMPTS };
        (void)flip_ble_stack_tx_l2cap(&peripheral, FLIP_BLE_CID_SMP,
                                      failed, sizeof(failed));
        CHECK(ev_c.failed == 1 && ev_c.fail_remote
              && ev_c.fail_reason
                     == FLIP_BLE_SMP_FAIL_REPEATED_ATTEMPTS
              && flip_ble_stack_smp_state(&central)
                     == FLIP_BLE_SMP_IDLE,
              "remote pairing failed honoured");
    }

    /* Negotiated key distribution without material: honest
     * failure at distribution time, no invented LTK. */
    setup_pair();
    peripheral.cfg.keys.ltk = NULL;
    CHECK(flip_ble_stack_start_pairing(&central) == FLIP_BLE_OK,
          "no-material run pairs");
    CHECK(ev_p.complete == 1, "pairing itself completed");
    link_p.cap_count = 0;
    CHECK(flip_ble_stack_encryption_enabled(&peripheral, true, 16)
          == FLIP_BLE_OK, "encryption enabled call handled");
    CHECK(ev_p.failed == 1 && !ev_p.fail_remote
          && flip_ble_stack_smp_state(&peripheral)
                 == FLIP_BLE_SMP_IDLE,
          "missing LTK material fails honestly");
    CHECK(!central.have_peer_ltk,
          "no invented LTK reached the central");

    /* Encryption refused by the HAL after pairing. */
    setup_pair();
    CHECK(flip_ble_stack_start_pairing(&central) == FLIP_BLE_OK,
          "enc-refused run pairs");
    CHECK(flip_ble_stack_encryption_enabled(&central, false, 0)
          == FLIP_BLE_OK
          && flip_ble_stack_smp_state(&central)
                 == FLIP_BLE_SMP_IDLE
          && ev_c.failed == 1,
          "encryption failure abandons pairing");

    printf(failures ? "RESULT: %d FAILURE(S)\n"
                    : "RESULT: ALL PASS (ble ll/l2cap/smp)\n",
           failures);
    return failures ? 1 : 0;
}
