/*
 * flip_ble_block_d_test.c — bonding persistence, LL control
 * procedures and LE Secure Connections.
 *
 * Vectors: RFC 4493 AES-CMAC examples; P-256 generator
 * multiples (1G/2G) and an ECDH exchange cross-checked with
 * an independent implementation; f4/f5/f6 pinned to the
 * Bluetooth Core Specification Vol. 3 Part H Appendix D
 * sample data (D.2/D.3/D.4, values below reversed into this
 * API's wire order). Role symmetry is checked too — symmetry
 * alone cannot catch a wrong salt/counter/address order,
 * because both loopback sides would err identically.
 * The loopback parts run the real radio link: feature/
 * version/ping, connection + channel-map updates at an
 * instant, terminate, legacy bonding persisted to the bank
 * journal and re-encryption after reconnect without pairing,
 * and SC pairing with bonded re-encryption. RNG is a
 * deterministic test double, not entropy.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_radio.h"
#include "flip_ble_lesc.h"
#include "flip_ble_bond.h"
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
static bool bytes_eq(const uint8_t *a, const uint8_t *b, size_t n)
{ return memcmp(a, b, n) == 0; }
#define CHECK_BYTES(got, name, ...) do { \
    static const uint8_t want_[] = { __VA_ARGS__ }; \
    CHECK(bytes_eq((got), want_, sizeof(want_)), name); \
} while (0)

/* App handler stubs (gatt/midi/proto link surface). */
void flip_app_midi_cc(uint8_t cc, uint8_t value)
{ (void)cc; (void)value; }
void flip_app_midi_pc(uint8_t program) { (void)program; }
void flip_app_midi_note(bool on, uint8_t note, uint8_t velocity)
{ (void)on; (void)note; (void)velocity; }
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
    if (out_cap < 2)
        return -1;
    *resp_cmd = FLIP_CMD_RESPONSE;
    out[0] = 'O'; out[1] = 'K';
    return 2;
}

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

typedef struct {
    int pairing_complete, pairing_failed, keys_received;
    int features, version, ping, conn_update, channel_map;
    int terminate;
    bool sc;
    uint8_t stk[16];
    uint8_t peer_features[8];
    uint8_t term_reason;
} evcap_t;
static void ev_capture(void *ctx, const flip_ble_event_t *ev)
{
    evcap_t *e = ctx;
    switch (ev->type) {
    case FLIP_BLE_EV_PAIRING_COMPLETE:
        e->pairing_complete++;
        e->sc = ev->secure_connections;
        memcpy(e->stk, ev->stk, 16);
        break;
    case FLIP_BLE_EV_PAIRING_FAILED: e->pairing_failed++; break;
    case FLIP_BLE_EV_KEYS_RECEIVED: e->keys_received++; break;
    case FLIP_BLE_EV_LL_FEATURES:
        e->features++;
        memcpy(e->peer_features, ev->features, 8);
        break;
    case FLIP_BLE_EV_LL_VERSION: e->version++; break;
    case FLIP_BLE_EV_LL_PING: e->ping++; break;
    case FLIP_BLE_EV_LL_CONN_UPDATE: e->conn_update++; break;
    case FLIP_BLE_EV_LL_CHANNEL_MAP: e->channel_map++; break;
    case FLIP_BLE_EV_LL_TERMINATE:
        e->terminate++;
        e->term_reason = ev->reason;
        break;
    default: break;
    }
}

static void reverse_bytes(const uint8_t *in, uint8_t *out, int len)
{
    for (int i = 0; i < len; i++)
        out[i] = in[len - 1 - i];
}

/* ---------- crypto vectors ---------- */

static void test_cmac_p256_vectors(void)
{
    /* RFC 4493 AES-CMAC examples. */
    static const uint8_t key[16] = {
        0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
        0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c };
    static const uint8_t msg[64] = {
        0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,
        0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
        0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,
        0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
        0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,
        0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
        0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,
        0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10 };
    uint8_t out[16];
    flip_aes_cmac(key, msg, 0, out);
    CHECK_BYTES(out, "CMAC empty",
                0xbb,0x1d,0x69,0x29,0xe9,0x59,0x37,0x28,
                0x7f,0xa3,0x7d,0x12,0x9b,0x75,0x67,0x46);
    flip_aes_cmac(key, msg, 16, out);
    CHECK_BYTES(out, "CMAC 16",
                0x07,0x0a,0x16,0xb4,0x6b,0x4d,0x41,0x44,
                0xf7,0x9b,0xdd,0x9d,0xd0,0x4a,0x28,0x7c);
    flip_aes_cmac(key, msg, 40, out);
    CHECK_BYTES(out, "CMAC 40",
                0xdf,0xa6,0x67,0x47,0xde,0x9a,0xe6,0x30,
                0x30,0xca,0x32,0x61,0x14,0x97,0xc8,0x27);
    flip_aes_cmac(key, msg, 64, out);
    CHECK_BYTES(out, "CMAC 64",
                0x51,0xf0,0xbe,0xbf,0x7e,0x3b,0x9d,0x92,
                0xfc,0x49,0x74,0x17,0x79,0x36,0x3c,0xfe);

    /* P-256: 1G and 2G (wire order in, reversed to check). */
    uint8_t priv[32] = { 0 }, pub[64], be[32];
    priv[0] = 1;
    CHECK(flip_p256_keypair(priv, pub), "keypair 1");
    reverse_bytes(pub, be, 32);
    CHECK_BYTES(be, "1G x",
                0x6b,0x17,0xd1,0xf2,0xe1,0x2c,0x42,0x47,
                0xf8,0xbc,0xe6,0xe5,0x63,0xa4,0x40,0xf2,
                0x77,0x03,0x7d,0x81,0x2d,0xeb,0x33,0xa0,
                0xf4,0xa1,0x39,0x45,0xd8,0x98,0xc2,0x96);
    reverse_bytes(pub + 32, be, 32);
    CHECK_BYTES(be, "1G y",
                0x4f,0xe3,0x42,0xe2,0xfe,0x1a,0x7f,0x9b,
                0x8e,0xe7,0xeb,0x4a,0x7c,0x0f,0x9e,0x16,
                0x2b,0xce,0x33,0x57,0x6b,0x31,0x5e,0xce,
                0xcb,0xb6,0x40,0x68,0x37,0xbf,0x51,0xf5);
    priv[0] = 2;
    CHECK(flip_p256_keypair(priv, pub), "keypair 2");
    reverse_bytes(pub, be, 32);
    CHECK_BYTES(be, "2G x",
                0x7c,0xf2,0x7b,0x18,0x8d,0x03,0x4f,0x7e,
                0x8a,0x52,0x38,0x03,0x04,0xb5,0x1a,0xc3,
                0xc0,0x89,0x69,0xe2,0x77,0xf2,0x1b,0x35,
                0xa6,0x0b,0x48,0xfc,0x47,0x66,0x99,0x78);
    CHECK(flip_p256_pubkey_valid(pub), "2G valid point");

    /* ECDH exchange, scalars 0102..20 and 201f..01 (BE),
     * cross-checked against an independent implementation. */
    uint8_t da[32], db[32], qa[64], qb[64], s1[32], s2[32];
    for (int i = 0; i < 32; i++) {
        da[i] = (uint8_t)(32 - i); /* wire: LSB 0x20 .. MSB 0x01 */
        db[i] = (uint8_t)(i + 1);
    }
    CHECK(flip_p256_keypair(da, qa), "keypair A");
    CHECK(flip_p256_keypair(db, qb), "keypair B");
    reverse_bytes(qa, be, 32);
    CHECK_BYTES(be, "QA x",
                0x51,0x5c,0x3d,0x6e,0xb9,0xe3,0x96,0xb9,
                0x04,0xd3,0xfe,0xca,0x7f,0x54,0xfd,0xcd,
                0x0c,0xc1,0xe9,0x97,0xbf,0x37,0x5d,0xca,
                0x51,0x5a,0xd0,0xa6,0xc3,0xb4,0x03,0x5f);
    CHECK(flip_p256_ecdh(da, qb, s1), "ecdh A");
    CHECK(flip_p256_ecdh(db, qa, s2), "ecdh B");
    CHECK(bytes_eq(s1, s2, 32), "ECDH shared secret agrees");
    reverse_bytes(s1, be, 32);
    CHECK_BYTES(be, "ECDH shared x",
                0x05,0xbb,0x19,0x41,0xbe,0xb3,0x12,0xe6,
                0x0e,0xb1,0xa8,0xe2,0x37,0x2d,0xb6,0xfc,
                0x0e,0x2e,0xa9,0x85,0xe7,0x12,0x38,0xf5,
                0x21,0x64,0x3a,0xe3,0x2b,0xbf,0x3c,0x86);

    /* Invalid inputs refused, never clamped. */
    uint8_t zero32[32] = { 0 }, bad[64] = { 0 };
    CHECK(!flip_p256_keypair(zero32, pub), "scalar 0 refused");
    memset(priv, 0xFF, 32);
    CHECK(!flip_p256_keypair(priv, pub), "scalar >= n refused");
    CHECK(!flip_p256_pubkey_valid(bad), "point (0,0) refused");
    bad[0] = 1; bad[32] = 1;
    CHECK(!flip_p256_pubkey_valid(bad), "off-curve refused");
    memset(bad, 0xFF, 64);
    CHECK(!flip_p256_pubkey_valid(bad), "coords >= p refused");
    uint8_t s_bad[32];
    CHECK(!flip_p256_ecdh(da, bad, s_bad), "ecdh bad peer refused");

    /* f4/f5/f6 role symmetry. */
    uint8_t na[16], nb[16];
    for (int i = 0; i < 16; i++) {
        na[i] = (uint8_t)(0xA0 + i);
        nb[i] = (uint8_t)(0x50 + i);
    }
    uint8_t ca[16], cb[16];
    CHECK(flip_ble_f4(qa, qb, na, 0, ca), "f4 runs");
    CHECK(flip_ble_f4(qa, qb, nb, 0, cb), "f4 runs 2");
    CHECK(!bytes_eq(ca, cb, 16), "f4 binds the random");
    uint8_t a1[7] = { 0, 1, 2, 3, 4, 5, 6 };
    uint8_t a2[7] = { 1, 6, 5, 4, 3, 2, 1 };
    uint8_t mk1[16], ltk1[16], mk2[16], ltk2[16];
    CHECK(flip_ble_f5(s1, na, nb, a1, a2, mk1, ltk1), "f5 runs");
    CHECK(flip_ble_f5(s2, na, nb, a1, a2, mk2, ltk2), "f5 runs 2");
    CHECK(bytes_eq(mk1, mk2, 16) && bytes_eq(ltk1, ltk2, 16),
          "f5 MacKey/LTK agree both sides");
    CHECK(!bytes_eq(mk1, ltk1, 16), "MacKey != LTK");
    uint8_t io_a[3] = { 0x0D, 0, 3 }, io_b[3] = { 0x0D, 0, 3 };
    uint8_t r0[16] = { 0 }, ea[16], eb[16];
    CHECK(flip_ble_f6(mk1, na, nb, r0, io_a, a1, a2, ea), "f6 Ea");
    CHECK(flip_ble_f6(mk1, nb, na, r0, io_b, a2, a1, eb), "f6 Eb");
    CHECK(!bytes_eq(ea, eb, 16), "Ea != Eb (role-bound)");

    /* Appendix D sample data (MSO-first in the spec; every
     * array here is that value reversed into wire order,
     * addresses as type || wire address). */
    static const uint8_t d_u[32] = {
        0xe6,0x9d,0x35,0x0e,0x48,0x01,0x03,0xcc,
        0xdb,0xfd,0xf4,0xac,0x11,0x91,0xf4,0xef,
        0xb9,0xa5,0xf9,0xe9,0xa7,0x83,0x2c,0x5e,
        0x2c,0xbe,0x97,0xf2,0xd2,0x03,0xb0,0x20 };
    static const uint8_t d_v[32] = {
        0xfd,0xc5,0x7f,0xf4,0x49,0xdd,0x4f,0x6b,
        0xfb,0x7c,0x9d,0xf1,0xc2,0x9a,0xcb,0x59,
        0x2a,0xe7,0xd4,0xee,0xfb,0xfc,0x0a,0x90,
        0x9a,0xbb,0xf6,0x32,0x3d,0x8b,0x18,0x55 };
    static const uint8_t d_n1[16] = {
        0xab,0xae,0x2b,0x71,0xec,0xb2,0xff,0xff,
        0x3e,0x73,0x77,0xd1,0x54,0x84,0xcb,0xd5 };
    static const uint8_t d_n2[16] = {
        0xcf,0xc4,0x3d,0xff,0xf7,0x83,0x65,0x21,
        0x6e,0x5f,0xa7,0x25,0xcc,0xe7,0xe8,0xa6 };
    uint8_t d_out[16];
    CHECK(flip_ble_f4(d_u, d_v, d_n1, 0, d_out), "f4 D.2 runs");
    CHECK_BYTES(d_out, "f4 Appendix D.2",
                0x2d,0x87,0x74,0xa9,0xbe,0xa1,0xed,0xf1,
                0x1c,0xbd,0xa9,0x07,0xf1,0x16,0xc9,0xf2);
    static const uint8_t d_w[32] = {
        0x98,0xa6,0xbf,0x73,0xf3,0x34,0x8d,0x86,
        0xf1,0x66,0xf8,0xb4,0x13,0x6b,0x79,0x99,
        0x9b,0x7d,0x39,0x0a,0xa6,0x10,0x10,0x34,
        0x05,0xad,0xc8,0x57,0xa3,0x34,0x02,0xec };
    /* Spec A1=00 56123737bfce, A2=00 a713702dcfc1 (MSO). */
    static const uint8_t d_a1[7] = {
        0x00,0xce,0xbf,0x37,0x37,0x12,0x56 };
    static const uint8_t d_a2[7] = {
        0x00,0xc1,0xcf,0x2d,0x70,0x13,0xa7 };
    uint8_t d_mk[16], d_ltk[16];
    CHECK(flip_ble_f5(d_w, d_n1, d_n2, d_a1, d_a2,
                      d_mk, d_ltk), "f5 D.3 runs");
    CHECK_BYTES(d_mk, "f5 MacKey Appendix D.3",
                0x20,0x6e,0x63,0xce,0x20,0x6a,0x3f,0xfd,
                0x02,0x4a,0x08,0xa1,0x76,0xf1,0x65,0x29);
    CHECK_BYTES(d_ltk, "f5 LTK Appendix D.3",
                0x38,0x0a,0x75,0x94,0xb5,0x22,0x05,0x98,
                0x23,0xcd,0xd7,0x69,0x11,0x79,0x86,0x69);
    static const uint8_t d_r[16] = {
        0xc8,0x0f,0x2d,0x0c,0xd2,0x42,0xda,0x08,
        0x54,0xbb,0x53,0xb4,0x3b,0x34,0xa3,0x12 };
    static const uint8_t d_iocap[3] = { 0x01, 0x01, 0x02 };
    CHECK(flip_ble_f6(d_mk, d_n1, d_n2, d_r, d_iocap,
                      d_a1, d_a2, d_out), "f6 D.4 runs");
    CHECK_BYTES(d_out, "f6 Appendix D.4",
                0x61,0x8f,0x95,0xda,0x09,0x0b,0x6c,0xd2,
                0xc5,0xe8,0xd0,0x9c,0x98,0x73,0xc4,0xe3);
}

/* ---------- bond store ---------- */

static flip_ble_bond_entry_t make_entry(uint8_t seed, bool random)
{
    flip_ble_bond_entry_t e;
    memset(&e, 0, sizeof(e));
    e.flags = FLIP_BLE_BOND_HAS_LTK | FLIP_BLE_BOND_HAS_PEER_LTK
        | FLIP_BLE_BOND_HAS_IRK | FLIP_BLE_BOND_HAS_CSRK;
    e.enc_key_size = 16;
    e.identity.random = random;
    for (int i = 0; i < 6; i++)
        e.identity.bytes[i] = (uint8_t)(seed + i);
    for (int i = 0; i < 16; i++) {
        e.ltk[i] = (uint8_t)(seed + i);
        e.peer_ltk[i] = (uint8_t)(seed + 0x40 + i);
        e.peer_irk[i] = (uint8_t)(seed + 0x80 + i);
        e.peer_csrk[i] = (uint8_t)(seed + 0xC0 + i);
    }
    e.ediv = (uint16_t)(0x1000 + seed);
    e.peer_ediv = (uint16_t)(0x2000 + seed);
    for (int i = 0; i < 8; i++) {
        e.rand[i] = (uint8_t)(seed + i);
        e.peer_rand[i] = (uint8_t)(seed + 0x20 + i);
    }
    return e;
}

static void test_bond_store(void)
{
    static flip_ble_bond_store_t store, back;
    static uint8_t record[FLIP_BLE_BOND_RECORD_SIZE];
    flip_ble_bond_store_init(&store);
    flip_ble_bond_entry_t e1 = make_entry(0x10, false);
    flip_ble_bond_entry_t e2 = make_entry(0x30, true);
    CHECK(flip_ble_bond_upsert(&store, &e1) != NULL, "upsert 1");
    CHECK(flip_ble_bond_upsert(&store, &e2) != NULL, "upsert 2");
    CHECK(store.count == 2, "two bonds");
    store.have_local_irk = true;
    memset(store.local_irk, 0x5A, 16);
    store.local_identity = e1.identity;

    flip_ble_bond_serialize(&store, record);
    CHECK(flip_ble_bond_parse(&back, record), "record parses");
    CHECK(back.count == 2 && back.have_local_irk
          && back.local_irk[0] == 0x5A, "header round-trips");
    flip_ble_bond_entry_t *f = flip_ble_bond_find(&back,
                                                  &e2.identity);
    CHECK(f != NULL && bytes_eq(f->ltk, e2.ltk, 16)
          && bytes_eq(f->peer_irk, e2.peer_irk, 16)
          && f->ediv == e2.ediv, "entry round-trips");
    CHECK(flip_ble_bond_find_ediv(&back, e1.ediv, e1.rand)
              != NULL, "EDIV/Rand lookup");
    uint8_t zero8[8] = { 0 };
    CHECK(flip_ble_bond_find_ediv(&back, 0, zero8) == NULL,
          "zero EDIV/Rand never matches legacy");
    CHECK(flip_ble_bond_find_ediv(&back, e1.ediv, zero8) == NULL,
          "wrong Rand no match");

    /* Corruption -> empty store, never invented keys. */
    record[100] ^= 0x01;
    CHECK(!flip_ble_bond_parse(&back, record) && back.count == 0,
          "corrupt record loads empty");
    flip_ble_bond_serialize(&store, record);
    record[5] = 99; /* count out of range (CRC now wrong too) */
    CHECK(!flip_ble_bond_parse(&back, record),
          "bad count refused");

    /* Partial merge: IRK-only update keeps the LTK. */
    flip_ble_bond_entry_t partial;
    memset(&partial, 0, sizeof(partial));
    partial.identity = e1.identity;
    partial.enc_key_size = 16;
    partial.flags = FLIP_BLE_BOND_HAS_IRK;
    memset(partial.peer_irk, 0x77, 16);
    f = flip_ble_bond_upsert(&store, &partial);
    CHECK(f != NULL && bytes_eq(f->ltk, e1.ltk, 16)
          && f->peer_irk[0] == 0x77, "partial update merges");

    /* RPA resolution against the stored IRK. */
    flip_ble_bond_entry_t *bond = flip_ble_bond_find(
        &store, &e2.identity);
    flip_ble_addr_t rpa;
    rpa.random = true;
    rpa.bytes[3] = 0x11; rpa.bytes[4] = 0x22; rpa.bytes[5] = 0x43;
    flip_ble_ah(bond->peer_irk, rpa.bytes + 3, rpa.bytes);
    CHECK(flip_ble_bond_resolve_rpa(&store, &rpa) == bond,
          "RPA resolves via IRK");
    rpa.bytes[0] ^= 0x01;
    CHECK(flip_ble_bond_resolve_rpa(&store, &rpa) == NULL,
          "tampered RPA does not resolve");

    /* LRU eviction at capacity. */
    flip_ble_bond_store_init(&store);
    for (int i = 0; i < (int)FLIP_BLE_BOND_MAX; i++) {
        flip_ble_bond_entry_t e = make_entry(
            (uint8_t)(0x10 + i * 0x10), false);
        (void)flip_ble_bond_upsert(&store, &e);
    }
    flip_ble_bond_entry_t first = make_entry(0x10, false);
    flip_ble_bond_touch(&store,
                        flip_ble_bond_find(&store, &first.identity));
    flip_ble_bond_entry_t extra = make_entry(0xF0, false);
    (void)flip_ble_bond_upsert(&store, &extra);
    CHECK(store.count == FLIP_BLE_BOND_MAX, "capacity held");
    CHECK(flip_ble_bond_find(&store, &first.identity) != NULL,
          "touched bond survives eviction");
    flip_ble_bond_entry_t second = make_entry(0x20, false);
    CHECK(flip_ble_bond_find(&store, &second.identity) == NULL,
          "least recently used evicted");
    CHECK(flip_ble_bond_remove(&store, &extra.identity)
          && store.count == FLIP_BLE_BOND_MAX - 1u, "remove");
    flip_ble_bond_clear(&store);
    CHECK(store.count == 0, "clear");
}

/* Bond journal through the real bank: save, reopen, and
 * power loss at every programmed byte of a save. */
static void test_bond_journal(void)
{
    static uint8_t flash[1024u * 1024u];
    static uint8_t snap[1024u * 1024u];
    static uint8_t scratch[FLIP_BLE_BOND_RECORD_SIZE];
    memset(flash, 0xFF, sizeof(flash));
    flip_store_t ram;
    CHECK(flip_store_init(&ram, flash, sizeof(flash), 0) == 0,
          "ram store");
    flip_bank_t bank;
    CHECK(flip_bank_init(&bank, &ram.backend, sizeof(flash),
                         FLIP_BANK_REGION_BASE,
                         FLIP_BANK_HALF_SECTORS) == 0, "bank open");
    static flip_ble_bond_store_t store, back;
    flip_ble_bond_store_init(&store);
    CHECK(flip_ble_bond_load(&back, &bank, scratch) == 1
          && back.count == 0, "absent bond record = empty");
    flip_ble_bond_entry_t e1 = make_entry(0x10, false);
    (void)flip_ble_bond_upsert(&store, &e1);
    CHECK(flip_ble_bond_save(&store, &bank, scratch) == 0,
          "bond save");
    CHECK(flip_ble_bond_load(&back, &bank, scratch) == 0
          && back.count == 1, "bond reload");
    memcpy(snap, flash, sizeof(flash));

    /* Second save under power loss at each byte: reload must
     * yield the old bond or the new pair, never a torn mix. */
    flip_ble_bond_entry_t e2 = make_entry(0x30, true);
    (void)flip_ble_bond_upsert(&store, &e2);
    int torn = 0;
    for (uint32_t cut = 0; cut < 900u; cut++) {
        memcpy(flash, snap, sizeof(flash));
        flip_store_t ram2;
        (void)flip_store_init(&ram2, flash, sizeof(flash), 0);
        flip_bank_t b2;
        if (flip_bank_init(&b2, &ram2.backend, sizeof(flash),
                           FLIP_BANK_REGION_BASE,
                           FLIP_BANK_HALF_SECTORS) != 0) {
            torn++;
            continue;
        }
        flip_bank_inject_fault(&b2, cut);
        (void)flip_ble_bond_save(&store, &b2, scratch);
        flip_bank_inject_fault(&b2, UINT32_MAX);
        flip_bank_t b3;
        if (flip_bank_init(&b3, &ram2.backend, sizeof(flash),
                           FLIP_BANK_REGION_BASE,
                           FLIP_BANK_HALF_SECTORS) != 0
            || flip_ble_bond_load(&back, &b3, scratch) != 0
            || (back.count != 1 && back.count != 2)
            || flip_ble_bond_find(&back, &e1.identity) == NULL)
            torn++;
    }
    CHECK(torn == 0, "power loss never tears the bond record");
}

/* ---------- loopback helpers ---------- */

static flip_ble_ll_data_t test_ll(uint16_t latency)
{
    flip_ble_ll_data_t ll;
    memset(&ll, 0, sizeof(ll));
    ll.access_address = 0x9E3779B1u;
    ll.crc_init = 0xA1B2C3u;
    ll.win_size = 2;
    ll.params.interval = 24;
    ll.params.latency = latency;
    ll.params.timeout = 200;
    memset(ll.channel_map, 0xFF, 5);
    ll.channel_map[4] = 0x1F;
    ll.hop = 5;
    return ll;
}

typedef struct {
    flip_ble_radio_link_t *link;
    rng_double_t rng_c, rng_p;
    evcap_t ev_c, ev_p;
} fixture_t;

static void fixture_connect(fixture_t *fx,
                            flip_ble_radio_config_t *ccfg,
                            flip_ble_radio_config_t *pcfg)
{
    fx->rng_c.state = 0x12345678u; fx->rng_c.calls = 0;
    fx->rng_p.state = 0x9abcdef1u; fx->rng_p.calls = 0;
    memset(&fx->ev_c, 0, sizeof(fx->ev_c));
    memset(&fx->ev_p, 0, sizeof(fx->ev_p));
    memset(ccfg, 0, sizeof(*ccfg));
    memset(pcfg, 0, sizeof(*pcfg));
    ccfg->local_addr.bytes[0] = 0xC1;
    ccfg->local_addr.bytes[5] = 0xC0;
    ccfg->random = rng_double; ccfg->random_ctx = &fx->rng_c;
    ccfg->stack_event = ev_capture; ccfg->stack_event_ctx = &fx->ev_c;
    pcfg->local_addr.bytes[0] = 0xB1;
    pcfg->local_addr.bytes[5] = 0xB0;
    pcfg->random = rng_double; pcfg->random_ctx = &fx->rng_p;
    pcfg->stack_event = ev_capture; pcfg->stack_event_ctx = &fx->ev_p;
}

static void fixture_start(fixture_t *fx,
                          flip_ble_radio_config_t *ccfg,
                          flip_ble_radio_config_t *pcfg,
                          uint16_t latency)
{
    flip_ble_radio_link_init(fx->link, ccfg, pcfg);
    (void)flip_ble_radio_start_advertising(&fx->link->peripheral);
    flip_ble_ll_data_t ll = test_ll(latency);
    CHECK(flip_ble_radio_link_connect(fx->link, &ll, 1000000)
              == FLIP_BLE_RADIO_OK, "connect");
    flip_ble_radio_link_settle(fx->link, 20);
}

/* ---------- LL control procedures ---------- */

static void test_ll_control(void)
{
    static flip_ble_radio_link_t link;
    fixture_t fx = { .link = &link };
    flip_ble_radio_config_t ccfg, pcfg;
    fixture_connect(&fx, &ccfg, &pcfg);
    fixture_start(&fx, &ccfg, &pcfg, 0);
    flip_ble_radio_endpoint_t *cen = &link.central;
    flip_ble_radio_endpoint_t *per = &link.peripheral;

    /* Feature exchange, central-initiated. */
    CHECK(flip_ble_radio_exchange_features(cen)
              == FLIP_BLE_RADIO_OK, "feature req queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(cen->have_peer_features && per->have_peer_features,
          "features known both sides");
    /* Block G: + Data Length Extension (0x20), CSA#2 in
     * byte 1; 2M/Coded PHY still not claimed. */
    CHECK(cen->peer_features[0] == 0x3D
          && per->peer_features[0] == 0x3D
          && cen->peer_features[1] == 0x40
          && per->peer_features[1] == 0x40,
          "default feature set exchanged (DLE+CSA2, no 2M)");
    CHECK(fx.ev_c.features >= 1 && fx.ev_p.features >= 1,
          "feature events emitted");
    CHECK(!cen->feature_pending, "feature procedure complete");

    /* Peripheral-initiated feature exchange. */
    CHECK(flip_ble_radio_exchange_features(per)
              == FLIP_BLE_RADIO_OK, "slave feature req queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(!per->feature_pending
          && per->stats.ll_feature_exchanges >= 2,
          "peripheral-initiated exchange completes");

    /* Version exchange (peer answers with its own). */
    CHECK(flip_ble_radio_send_version(cen) == FLIP_BLE_RADIO_OK,
          "version queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(per->have_peer_version && per->peer_version == 9
          && per->peer_company_id == 0xFFFF, "peer version stored");
    CHECK(cen->have_peer_version, "version answered");
    CHECK(fx.ev_c.version >= 1 && fx.ev_p.version >= 1,
          "version events");

    /* LE ping. */
    CHECK(flip_ble_radio_ping(per) == FLIP_BLE_RADIO_ERR_STATE,
          "peripheral cannot ping");
    CHECK(flip_ble_radio_ping(cen) == FLIP_BLE_RADIO_OK,
          "ping queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(!cen->ping_pending && fx.ev_c.ping == 1
          && per->stats.ll_pings == 1, "ping answered");

    /* Connection update at an instant: both sides switch. */
    flip_ble_conn_params_t params = { 12, 2, 100 };
    uint64_t before = cen->event_index;
    CHECK(flip_ble_radio_update_conn_params(cen, &params, 4)
              == FLIP_BLE_RADIO_OK, "conn update queued");
    CHECK(cen->ll.params.interval == 24,
          "old params until instant");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(cen->ll.params.interval == 12
          && per->ll.params.interval == 12
          && per->ll.params.latency == 2
          && per->ll.params.timeout == 100,
          "conn params applied both sides at instant");
    CHECK(cen->event_index >= before + 4,
          "instant was in the future");
    CHECK(fx.ev_c.conn_update == 1 && fx.ev_p.conn_update == 1,
          "conn update events");
    flip_ble_conn_params_t bad = { 4, 0, 100 };
    CHECK(flip_ble_radio_update_conn_params(cen, &bad, 4)
              == FLIP_BLE_RADIO_ERR_ARG, "bad params refused");
    CHECK(flip_ble_radio_update_conn_params(per, &params, 4)
              == FLIP_BLE_RADIO_ERR_STATE,
          "peripheral cannot conn-update");

    /* Channel map update at an instant. */
    uint8_t map[5] = { 0xFF, 0x0F, 0, 0, 0 }; /* channels 0..11 */
    CHECK(flip_ble_radio_update_channel_map(cen, map, 4)
              == FLIP_BLE_RADIO_OK, "channel map queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(bytes_eq(cen->ll.channel_map, map, 5)
          && bytes_eq(per->ll.channel_map, map, 5),
          "channel map applied both sides");
    CHECK(cen->channel < 12 && per->channel < 12,
          "hopping inside new map");
    uint8_t tiny[5] = { 0x01, 0, 0, 0, 0 };
    CHECK(flip_ble_radio_update_channel_map(cen, tiny, 4)
              == FLIP_BLE_RADIO_ERR_ARG, "1-channel map refused");

    /* Unknown opcode -> LL_UNKNOWN_RSP; PHY_REQ asking for
     * 2M is answered honestly with 1M RSP + 1M UPDATE_IND
     * (block G), never a faked 2M switch. */
    uint8_t unknown[3] = { FLIP_BLE_LLID_CONTROL, 1, 0x7F };
    CHECK(flip_ble_radio_queue_pdu(cen, unknown, 3)
              == FLIP_BLE_RADIO_OK, "unknown opcode queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(per->stats.ll_unknown_rx == 1, "unknown counted");
    uint8_t phy[5] = { FLIP_BLE_LLID_CONTROL, 3,
                       FLIP_BLE_LL_PHY_REQ, 0x03, 0x03 };
    CHECK(flip_ble_radio_queue_pdu(cen, phy, 5)
              == FLIP_BLE_RADIO_OK, "phy req queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(per->phy_tx == 1 && per->phy_rx == 1
          && cen->phy_tx == 1 && cen->phy_rx == 1
          && per->stats.ll_phy_updates >= 1
          && cen->stats.ll_phy_updates >= 1,
          "PHY procedure completes on honest 1M");

    /* Terminate with reason, acked disconnect. */
    CHECK(flip_ble_radio_terminate(cen, 0x13)
              == FLIP_BLE_RADIO_OK, "terminate queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(cen->state == FLIP_BLE_RADIO_DISCONNECTED
          && per->state == FLIP_BLE_RADIO_DISCONNECTED,
          "both disconnected after terminate");
    CHECK(fx.ev_p.terminate == 1 && fx.ev_p.term_reason == 0x13,
          "terminate reason delivered");
}

/* Latency skipping must not skip an instant. */
static void test_instant_vs_latency(void)
{
    static flip_ble_radio_link_t link;
    fixture_t fx = { .link = &link };
    flip_ble_radio_config_t ccfg, pcfg;
    fixture_connect(&fx, &ccfg, &pcfg);
    fixture_start(&fx, &ccfg, &pcfg, 4);
    flip_ble_conn_params_t params = { 12, 0, 100 };
    CHECK(flip_ble_radio_update_conn_params(&link.central,
                                            &params, 3)
              == FLIP_BLE_RADIO_OK, "conn update queued (latency)");
    flip_ble_radio_link_settle(&link, 100);
    CHECK(link.peripheral.ll.params.interval == 12
          && link.central.ll.params.interval == 12,
          "instant applied despite slave latency");
    CHECK(link.central.channel == link.peripheral.channel,
          "channels still in sync after instant");
}

/* ---------- bonding + reconnect ---------- */

static void test_bonding_reconnect(bool secure)
{
    static flip_ble_radio_link_t link;
    static flip_ble_bond_store_t store_c, store_p;
    static uint8_t flash[1024u * 1024u];
    static uint8_t scratch[FLIP_BLE_BOND_RECORD_SIZE];
    memset(flash, 0xFF, sizeof(flash));
    flip_store_t ram;
    (void)flip_store_init(&ram, flash, sizeof(flash), 0);
    flip_bank_t bank;
    CHECK(flip_bank_init(&bank, &ram.backend, sizeof(flash),
                         FLIP_BANK_REGION_BASE,
                         FLIP_BANK_HALF_SECTORS) == 0, "bank open");
    flip_ble_bond_store_init(&store_c);
    flip_ble_bond_store_init(&store_p);

    fixture_t fx = { .link = &link };
    flip_ble_radio_config_t ccfg, pcfg;
    fixture_connect(&fx, &ccfg, &pcfg);
    ccfg.bonding = pcfg.bonding = true;
    ccfg.secure_connections = pcfg.secure_connections = secure;
    ccfg.require_sc = pcfg.require_sc = secure;
    ccfg.bond_store = &store_c;
    pcfg.bond_store = &store_p;
    pcfg.bond_bank = &bank; /* peripheral journals its bonds */
    fixture_start(&fx, &ccfg, &pcfg, 0);

    CHECK(flip_ble_stack_start_pairing(&link.central.stack)
              == FLIP_BLE_OK, secure ? "SC pairing starts"
                                     : "legacy pairing starts");
    flip_ble_radio_link_settle(&link, 200);
    CHECK(fx.ev_c.pairing_complete == 1
          && fx.ev_p.pairing_complete == 1,
          "pairing completes");
    CHECK(fx.ev_c.pairing_failed == 0
          && fx.ev_p.pairing_failed == 0, "no pairing failure");
    CHECK(fx.ev_c.sc == secure && fx.ev_p.sc == secure,
          secure ? "SC actually used" : "legacy actually used");
    CHECK(bytes_eq(fx.ev_c.stk, fx.ev_p.stk, 16),
          "same link key both sides");
    CHECK(flip_ble_radio_encrypted(&link.central)
          && flip_ble_radio_encrypted(&link.peripheral),
          "encrypted after pairing");
    CHECK(flip_ble_stack_smp_state(&link.central.stack)
              == FLIP_BLE_SMP_DONE
          && flip_ble_stack_smp_state(&link.peripheral.stack)
              == FLIP_BLE_SMP_DONE,
          "SMP done after key distribution");
    CHECK(store_c.count == 1 && store_p.count == 1,
          "bond stored both sides");
    flip_ble_bond_entry_t *bc = &store_c.entries[0];
    flip_ble_bond_entry_t *bp = &store_p.entries[0];
    if (secure) {
        CHECK((bc->flags & FLIP_BLE_BOND_SC) != 0
              && (bc->flags & FLIP_BLE_BOND_HAS_LTK) != 0
              && bytes_eq(bc->ltk, bp->ltk, 16),
              "SC LTK bonded identically");
    } else {
        CHECK((bc->flags & FLIP_BLE_BOND_HAS_PEER_LTK) != 0
              && (bp->flags & FLIP_BLE_BOND_HAS_LTK) != 0
              && bytes_eq(bc->peer_ltk, bp->ltk, 16)
              && bc->peer_ediv == bp->ediv
              && bytes_eq(bc->peer_rand, bp->rand, 8),
              "legacy LTK/EDIV/Rand bonded");
    }
    CHECK((bc->flags & FLIP_BLE_BOND_HAS_IRK) != 0
          && (bp->flags & FLIP_BLE_BOND_HAS_IRK) != 0,
          "IRKs distributed and stored");
    CHECK(link.peripheral.stats.bonds_saved >= 1
          && link.peripheral.stats.bond_save_failures == 0,
          "bond journaled to slot 124");

    /* Reload the peripheral bond from flash into a fresh
     * store: persistence is real, not RAM-only. */
    static flip_ble_bond_store_t reloaded;
    CHECK(flip_ble_bond_load(&reloaded, &bank, scratch) == 0
          && reloaded.count == 1
          && bytes_eq(reloaded.entries[0].ltk, bp->ltk, 16),
          "bond survives journal reload");

    /* Disconnect, reconnect, re-encrypt from the bond with
     * no pairing at all. */
    flip_ble_radio_link_disconnect(&link);
    fixture_t fx2 = { .link = &link };
    flip_ble_radio_config_t ccfg2, pcfg2;
    fixture_connect(&fx2, &ccfg2, &pcfg2);
    ccfg2.bonding = pcfg2.bonding = true;
    ccfg2.secure_connections = pcfg2.secure_connections = secure;
    ccfg2.bond_store = &store_c;
    pcfg2.bond_store = &reloaded;
    pcfg2.bond_bank = &bank;
    fixture_start(&fx2, &ccfg2, &pcfg2, 0);
    CHECK(flip_ble_radio_reencrypt_bonded(&link.central)
              == FLIP_BLE_RADIO_OK, "bonded re-encrypt starts");
    flip_ble_radio_link_settle(&link, 100);
    CHECK(flip_ble_radio_encrypted(&link.central)
          && flip_ble_radio_encrypted(&link.peripheral),
          "re-encrypted from stored bond");
    CHECK(fx2.ev_c.pairing_complete == 0,
          "no re-pairing needed");
    CHECK(link.central.stats.mic_errors == 0
          && link.peripheral.stats.mic_errors == 0,
          "no MIC errors on bonded link");

    /* LL control still works under encryption. */
    CHECK(flip_ble_radio_ping(&link.central) == FLIP_BLE_RADIO_OK,
          "encrypted ping queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(fx2.ev_c.ping == 1, "encrypted ping answered");
    CHECK(flip_ble_radio_terminate(&link.peripheral, 0x16)
              == FLIP_BLE_RADIO_OK, "encrypted terminate queued");
    flip_ble_radio_link_settle(&link, 50);
    CHECK(link.central.state == FLIP_BLE_RADIO_DISCONNECTED
          && fx2.ev_c.term_reason == 0x16,
          "encrypted terminate delivered");
}

/* SC refused honestly when not opted in / no callbacks. */
static void test_sc_refusal(void)
{
    static flip_ble_radio_link_t link;
    fixture_t fx = { .link = &link };
    flip_ble_radio_config_t ccfg, pcfg;
    fixture_connect(&fx, &ccfg, &pcfg);
    ccfg.require_sc = true; /* but secure_connections off */
    fixture_start(&fx, &ccfg, &pcfg, 0);
    CHECK(flip_ble_stack_start_pairing(&link.central.stack)
              == FLIP_BLE_ERR_UNSUPPORTED,
          "require_sc without SC opt-in refuses to start");
}

int main(void)
{
    test_cmac_p256_vectors();
    test_bond_store();
    test_bond_journal();
    test_ll_control();
    test_instant_vs_latency();
    test_bonding_reconnect(false);
    test_bonding_reconnect(true);
    test_sc_refusal();
    if (failures == 0)
        printf("flip_ble_block_d_test: all checks passed\n");
    else
        printf("flip_ble_block_d_test: %d FAILURES\n", failures);
    return failures != 0;
}
