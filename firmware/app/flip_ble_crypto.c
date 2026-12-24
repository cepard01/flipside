/*
 * flip_ble_crypto.c — original AES-128 + BLE c1/s1/ah/CCM.
 * See flip_ble_crypto.h for provenance, the wire-order
 * contract and the honest scope (not constant-time, no ECDH,
 * radio still UNVERIFIED).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_crypto.h"
#include <string.h>

/* ---- GF(2^8) arithmetic, FIPS-197 polynomial x^8+x^4+x^3+x+1 ---- */

static uint8_t gf_mul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    while (b != 0u) {
        if ((b & 1u) != 0u)
            r = (uint8_t)(r ^ a);
        a = (uint8_t)((a << 1) ^ ((a & 0x80u) != 0u ? 0x1Bu : 0u));
        b = (uint8_t)(b >> 1);
    }
    return r;
}

/* Multiplicative inverse by Fermat: a^254 (0 maps to 0). */
static uint8_t gf_inv(uint8_t a)
{
    if (a == 0u)
        return 0;
    uint8_t r = 1;
    uint8_t base = a;
    unsigned exp = 254;
    while (exp != 0u) {
        if ((exp & 1u) != 0u)
            r = gf_mul(r, base);
        base = gf_mul(base, base);
        exp >>= 1;
    }
    return r;
}

/* AES S-box from its definition: affine transform of the
 * GF inverse, s = 0x63 ^ b ^ rotl(b,1..4). Computed, not a
 * copied table; the cost is irrelevant at BLE packet rates
 * and keeps 256 bytes of rodata out of the image. */
static uint8_t aes_sbox(uint8_t a)
{
    uint8_t b = gf_inv(a);
    uint8_t s = b;
    for (int i = 1; i <= 4; i++)
        s = (uint8_t)(s ^ (uint8_t)((b << i) | (b >> (8 - i))));
    return (uint8_t)(s ^ 0x63u);
}

/* Key expansion: 11 round keys, FIPS-197 section 5.2. */
static void aes_expand(const uint8_t key[16], uint8_t rk[176])
{
    memcpy(rk, key, 16);
    uint8_t rcon = 1;
    for (int word = 4; word < 44; word++) {
        uint8_t t[4];
        memcpy(t, rk + (word - 1) * 4, 4);
        if (word % 4 == 0) {
            uint8_t first = t[0];
            t[0] = (uint8_t)(aes_sbox(t[1]) ^ rcon);
            t[1] = aes_sbox(t[2]);
            t[2] = aes_sbox(t[3]);
            t[3] = aes_sbox(first);
            rcon = gf_mul(rcon, 2);
        }
        for (int i = 0; i < 4; i++)
            rk[word * 4 + i] =
                (uint8_t)(rk[(word - 4) * 4 + i] ^ t[i]);
    }
}

void flip_aes128_encrypt(const uint8_t key[16],
                         const uint8_t in[16], uint8_t out[16])
{
    uint8_t rk[176];
    uint8_t s[16];
    aes_expand(key, rk);
    /* State is column-major: s[row + 4*col] = in[row + 4*col],
     * which is exactly the FIPS-197 input mapping, so the
     * block can be held in wire/FIPS order throughout. */
    for (int i = 0; i < 16; i++)
        s[i] = (uint8_t)(in[i] ^ rk[i]);
    for (int round = 1; round <= 10; round++) {
        uint8_t t[16];
        /* SubBytes + ShiftRows (row r rotates left by r). */
        for (int row = 0; row < 4; row++)
            for (int col = 0; col < 4; col++)
                t[row + 4 * col] = aes_sbox(
                    s[row + 4 * ((col + row) & 3)]);
        if (round < 10) {
            /* MixColumns. */
            for (int col = 0; col < 4; col++) {
                uint8_t *c = t + 4 * col;
                uint8_t a0 = c[0], a1 = c[1], a2 = c[2], a3 = c[3];
                c[0] = (uint8_t)(gf_mul(a0, 2) ^ gf_mul(a1, 3)
                                 ^ a2 ^ a3);
                c[1] = (uint8_t)(a0 ^ gf_mul(a1, 2)
                                 ^ gf_mul(a2, 3) ^ a3);
                c[2] = (uint8_t)(a0 ^ a1 ^ gf_mul(a2, 2)
                                 ^ gf_mul(a3, 3));
                c[3] = (uint8_t)(gf_mul(a0, 3) ^ a1 ^ a2
                                 ^ gf_mul(a3, 2));
            }
        }
        for (int i = 0; i < 16; i++)
            s[i] = (uint8_t)(t[i] ^ rk[round * 16 + i]);
    }
    memcpy(out, s, 16);
}

/* ---- BLE security functions (wire order) ---- */

static void reverse16(const uint8_t in[16], uint8_t out[16])
{
    for (int i = 0; i < 16; i++)
        out[i] = in[15 - i];
}

void flip_ble_e_wire(const uint8_t key[16], const uint8_t in[16],
                     uint8_t out[16])
{
    uint8_t k[16], p[16], c[16];
    reverse16(key, k);
    reverse16(in, p);
    flip_aes128_encrypt(k, p, c);
    reverse16(c, out);
}

bool flip_ble_c1(void *ctx, const uint8_t tk[16],
                 const uint8_t rand[16], const uint8_t pres[7],
                 const uint8_t preq[7], uint8_t iat,
                 const uint8_t ia[6], uint8_t rat,
                 const uint8_t ra[6], uint8_t out[16])
{
    (void)ctx;
    if (tk == NULL || rand == NULL || pres == NULL
        || preq == NULL || ia == NULL || ra == NULL
        || out == NULL)
        return false;
    /* Specification (MSO-first): p1 = pres||preq||rat||iat,
     * p2 = padding||ia||ra, c1 = e(k, e(k, r^p1)^p2). In wire
     * (LSO-first) order each 128-bit value reverses, giving
     * p1w = iat,rat,preq,pres and p2w = ra,ia,0,0,0,0 with
     * the PDUs/addresses exactly as transmitted. XOR and e
     * (flip_ble_e_wire) are reversal-invariant as used here. */
    uint8_t p1[16], p2[16], x[16];
    p1[0] = iat;
    p1[1] = rat;
    memcpy(p1 + 2, preq, 7);
    memcpy(p1 + 9, pres, 7);
    memcpy(p2, ra, 6);
    memcpy(p2 + 6, ia, 6);
    memset(p2 + 12, 0, 4);
    for (int i = 0; i < 16; i++)
        x[i] = (uint8_t)(rand[i] ^ p1[i]);
    flip_ble_e_wire(tk, x, x);
    for (int i = 0; i < 16; i++)
        x[i] = (uint8_t)(x[i] ^ p2[i]);
    flip_ble_e_wire(tk, x, out);
    return true;
}

bool flip_ble_s1(void *ctx, const uint8_t tk[16],
                 const uint8_t srand[16], const uint8_t mrand[16],
                 uint8_t out[16])
{
    (void)ctx;
    if (tk == NULL || srand == NULL || mrand == NULL
        || out == NULL)
        return false;
    /* s1 = e(k, srand' || mrand') with ' = least significant
     * 64 bits. Wire order: those are the first 8 transmitted
     * octets of each random, and the concatenation reverses
     * to mrand[0..7] || srand[0..7]. */
    uint8_t x[16];
    memcpy(x, mrand, 8);
    memcpy(x + 8, srand, 8);
    flip_ble_e_wire(tk, x, out);
    return true;
}

void flip_ble_ah(const uint8_t irk[16], const uint8_t r[3],
                 uint8_t out[3])
{
    /* ah = e(irk, padding||r) truncated to the low 24 bits;
     * wire order puts r first, then 13 zero octets. */
    uint8_t x[16];
    memset(x, 0, sizeof(x));
    memcpy(x, r, 3);
    flip_ble_e_wire(irk, x, x);
    memcpy(out, x, 3);
}

void flip_ble_crypto_callbacks(flip_ble_random_fn random,
                               void *random_ctx,
                               flip_ble_crypto_t *out)
{
    if (out == NULL)
        return;
    out->random = random;
    out->confirm = flip_ble_c1;
    out->stk = flip_ble_s1;
    out->ctx = random_ctx;
}

void flip_ble_key_truncate_wire(const uint8_t in[16],
                                uint8_t key_size, uint8_t out[16])
{
    if (key_size < 7u)
        key_size = 7u;
    if (key_size > 16u)
        key_size = 16u;
    /* Wire order: most significant octets are the last ones. */
    for (int i = 0; i < 16; i++)
        out[i] = i < key_size ? in[i] : 0u;
}

void flip_ble_session_key(const uint8_t ltk[16],
                          const uint8_t skd_central[8],
                          const uint8_t skd_peripheral[8],
                          uint8_t sk[16])
{
    /* SKD (MSO-first) = SKD_P || SKD_C, so wire order is
     * SKD_C as transmitted, then SKD_P as transmitted. */
    uint8_t skd[16];
    memcpy(skd, skd_central, 8);
    memcpy(skd + 8, skd_peripheral, 8);
    flip_ble_e_wire(ltk, skd, sk);
}

/* ---- AES-CCM, BLE parameters (M=4, L=2) ---- */

/* Nonce (13 octets, sample-data order): packet counter
 * least significant octet first with the direction bit as
 * bit 7 of octet 4, then the IV in wire order. */
static void ccm_nonce(uint64_t counter, bool c2p,
                      const uint8_t iv[8], uint8_t nonce[13])
{
    for (int i = 0; i < 5; i++)
        nonce[i] = (uint8_t)(counter >> (8 * i));
    if (c2p)
        nonce[4] = (uint8_t)(nonce[4] | 0x80u);
    memcpy(nonce + 5, iv, 8);
}

/* One CCM formatting block: flags || nonce || 16-bit value
 * (payload length for B0, block counter for A_i). */
static void ccm_block(uint8_t flags, const uint8_t nonce[13],
                      uint16_t value, uint8_t block[16])
{
    block[0] = flags;
    memcpy(block + 1, nonce, 13);
    block[14] = (uint8_t)(value >> 8);
    block[15] = (uint8_t)value;
}

static bool ccm_args_ok(const uint8_t *sk, const uint8_t *iv,
                        uint64_t counter, const uint8_t *data,
                        uint16_t len, const uint8_t *out)
{
    return sk != NULL && iv != NULL && out != NULL
        && (data != NULL || len == 0u)
        && counter < (1ull << 39);
}

/* CBC-MAC over B0, the AAD block (2-octet length + the one
 * masked header octet, zero padded) and the plaintext,
 * zero padded to a block boundary. Returns the 4-octet MIC
 * in transmitted (MSO-first) order, still to be masked with
 * S0 by the caller. */
static void ccm_mic(const uint8_t sk_fips[16],
                    const uint8_t nonce[13], uint8_t aad,
                    const uint8_t *plain, uint16_t len,
                    uint8_t mic[4])
{
    uint8_t x[16], b[16];
    /* B0 flags: Adata=1, M'=(4-2)/2=1, L'=L-1=1 -> 0x49. */
    ccm_block(0x49u, nonce, len, b);
    flip_aes128_encrypt(sk_fips, b, x);
    memset(b, 0, sizeof(b));
    b[1] = 1; /* AAD length 1, big-endian */
    b[2] = aad;
    for (int i = 0; i < 16; i++)
        x[i] = (uint8_t)(x[i] ^ b[i]);
    flip_aes128_encrypt(sk_fips, x, x);
    for (uint16_t pos = 0; pos < len; pos = (uint16_t)(pos + 16u)) {
        memset(b, 0, sizeof(b));
        uint16_t chunk = (uint16_t)(len - pos);
        if (chunk > 16u)
            chunk = 16u;
        memcpy(b, plain + pos, chunk);
        for (int i = 0; i < 16; i++)
            x[i] = (uint8_t)(x[i] ^ b[i]);
        flip_aes128_encrypt(sk_fips, x, x);
    }
    memcpy(mic, x, 4);
}

/* CTR keystream: S_i = AES(A_i), A flags = L' = 1. i=0 masks
 * the MIC, payload starts at i=1. XORs len octets. */
static void ccm_ctr(const uint8_t sk_fips[16],
                    const uint8_t nonce[13], uint16_t first_block,
                    const uint8_t *in, uint16_t len, uint8_t *out)
{
    uint16_t pos = 0;
    uint16_t block_no = first_block;
    while (pos < len) {
        uint8_t a[16], s[16];
        ccm_block(0x01u, nonce, block_no, a);
        flip_aes128_encrypt(sk_fips, a, s);
        uint16_t chunk = (uint16_t)(len - pos);
        if (chunk > 16u)
            chunk = 16u;
        for (uint16_t i = 0; i < chunk; i++)
            out[pos + i] = (uint8_t)(in[pos + i] ^ s[i]);
        pos = (uint16_t)(pos + chunk);
        block_no++;
    }
}

int flip_ble_ccm_encrypt(const uint8_t sk[16],
                         const uint8_t iv[8],
                         uint64_t packet_counter,
                         bool central_to_peripheral,
                         uint8_t header_octet,
                         const uint8_t *plain, uint16_t len,
                         uint8_t *out, uint16_t cap)
{
    if (!ccm_args_ok(sk, iv, packet_counter, plain, len, out)
        || cap < (uint16_t)(len + 4u))
        return -1;
    uint8_t sk_fips[16], nonce[13], mic[4];
    reverse16(sk, sk_fips);
    ccm_nonce(packet_counter, central_to_peripheral, iv, nonce);
    uint8_t aad = (uint8_t)(header_octet & (uint8_t)~0x1Cu);
    ccm_mic(sk_fips, nonce, aad, plain, len, mic);
    ccm_ctr(sk_fips, nonce, 1, plain, len, out);
    ccm_ctr(sk_fips, nonce, 0, mic, 4, out + len);
    return (int)len + 4;
}

int flip_ble_ccm_decrypt(const uint8_t sk[16],
                         const uint8_t iv[8],
                         uint64_t packet_counter,
                         bool central_to_peripheral,
                         uint8_t header_octet,
                         const uint8_t *cipher, uint16_t len,
                         uint8_t *out, uint16_t cap)
{
    if (!ccm_args_ok(sk, iv, packet_counter, cipher, len, out)
        || len < 4u || cap < (uint16_t)(len - 4u))
        return -1;
    uint16_t plain_len = (uint16_t)(len - 4u);
    uint8_t sk_fips[16], nonce[13], mic[4], want[4];
    reverse16(sk, sk_fips);
    ccm_nonce(packet_counter, central_to_peripheral, iv, nonce);
    ccm_ctr(sk_fips, nonce, 1, cipher, plain_len, out);
    uint8_t aad = (uint8_t)(header_octet & (uint8_t)~0x1Cu);
    ccm_mic(sk_fips, nonce, aad, out, plain_len, mic);
    ccm_ctr(sk_fips, nonce, 0, mic, 4, want);
    uint8_t diff = 0; /* constant-time MIC compare */
    for (int i = 0; i < 4; i++)
        diff = (uint8_t)(diff
                         | (uint8_t)(want[i] ^ cipher[plain_len + i]));
    if (diff != 0u) {
        memset(out, 0, plain_len);
        return -1;
    }
    return plain_len;
}
