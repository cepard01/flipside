/*
 * flip_ble_lesc.c — original P-256 ECDH, AES-CMAC and SMP
 * f4/f5/f6. See flip_ble_lesc.h for provenance, byte-order
 * contract and honest scope (not constant-time; f4/f5/f6
 * pinned to Part H Appendix D, no real peer paired yet).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_lesc.h"
#include "flip_ble_crypto.h"
#include <string.h>

/* ---- AES-CMAC (RFC 4493) ---- */

static void cmac_subkey(const uint8_t in[16], uint8_t out[16])
{
    uint8_t carry = (uint8_t)(in[0] >> 7);
    for (int i = 0; i < 15; i++)
        out[i] = (uint8_t)((in[i] << 1) | (in[i + 1] >> 7));
    out[15] = (uint8_t)(in[15] << 1);
    if (carry)
        out[15] = (uint8_t)(out[15] ^ 0x87u);
}

void flip_aes_cmac(const uint8_t key[16], const uint8_t *msg,
                   uint16_t len, uint8_t out[16])
{
    uint8_t zero[16] = { 0 };
    /* Zero-initialised so -fanalyzer can prove cmac_subkey
     * never reads uninitialised bytes (it cannot see that
     * flip_aes128_encrypt fills l in another TU). */
    uint8_t l[16] = { 0 }, k1[16] = { 0 }, k2[16] = { 0 };
    uint8_t x[16] = { 0 }, block[16];
    flip_aes128_encrypt(key, zero, l);
    cmac_subkey(l, k1);
    cmac_subkey(k1, k2);
    uint16_t blocks = len == 0u ? 1u
                                : (uint16_t)((len + 15u) / 16u);
    for (uint16_t i = 0; i < blocks; i++) {
        uint16_t off = (uint16_t)(i * 16u);
        uint16_t take = len > off ? (uint16_t)(len - off) : 0u;
        if (take > 16u)
            take = 16u;
        memset(block, 0, sizeof(block));
        if (take > 0u)
            memcpy(block, msg + off, take);
        if (i == blocks - 1u) {
            if (take == 16u) {
                for (int j = 0; j < 16; j++)
                    block[j] = (uint8_t)(block[j] ^ k1[j]);
            } else {
                block[take] = 0x80u; /* padding 10* */
                for (int j = 0; j < 16; j++)
                    block[j] = (uint8_t)(block[j] ^ k2[j]);
            }
        }
        for (int j = 0; j < 16; j++)
            block[j] = (uint8_t)(block[j] ^ x[j]);
        flip_aes128_encrypt(key, block, x);
    }
    memcpy(out, x, 16);
    memset(l, 0, sizeof(l));
    memset(k1, 0, sizeof(k1));
    memset(k2, 0, sizeof(k2));
}

/* ---- P-256 field arithmetic ----
 * 8 little-endian 32-bit limbs. Multiplication is schoolbook
 * into 512 bits followed by a plain bit-by-bit long-division
 * reduction: slow and obviously correct, which is the right
 * trade for one ECDH per pairing on this base. Inversion is
 * Fermat (a^(p-2)). Nothing here is constant-time. */

typedef struct { uint32_t v[8]; } fe_t;

static const uint8_t P_BE[32] = {
    0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x01,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
};
static const uint8_t N_BE[32] = { /* group order */
    0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x00,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xbc,0xe6,0xfa,0xad,0xa7,0x17,0x9e,0x84,
    0xf3,0xb9,0xca,0xc2,0xfc,0x63,0x25,0x51
};
static const uint8_t B_BE[32] = {
    0x5a,0xc6,0x35,0xd8,0xaa,0x3a,0x93,0xe7,
    0xb3,0xeb,0xbd,0x55,0x76,0x98,0x86,0xbc,
    0x65,0x1d,0x06,0xb0,0xcc,0x53,0xb0,0xf6,
    0x3b,0xce,0x3c,0x3e,0x27,0xd2,0x60,0x4b
};
static const uint8_t GX_BE[32] = {
    0x6b,0x17,0xd1,0xf2,0xe1,0x2c,0x42,0x47,
    0xf8,0xbc,0xe6,0xe5,0x63,0xa4,0x40,0xf2,
    0x77,0x03,0x7d,0x81,0x2d,0xeb,0x33,0xa0,
    0xf4,0xa1,0x39,0x45,0xd8,0x98,0xc2,0x96
};
static const uint8_t GY_BE[32] = {
    0x4f,0xe3,0x42,0xe2,0xfe,0x1a,0x7f,0x9b,
    0x8e,0xe7,0xeb,0x4a,0x7c,0x0f,0x9e,0x16,
    0x2b,0xce,0x33,0x57,0x6b,0x31,0x5e,0xce,
    0xcb,0xb6,0x40,0x68,0x37,0xbf,0x51,0xf5
};

static void fe_from_be(fe_t *r, const uint8_t be[32])
{
    for (int i = 0; i < 8; i++) {
        const uint8_t *b = be + (7 - i) * 4;
        r->v[i] = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16)
                | ((uint32_t)b[2] << 8) | (uint32_t)b[3];
    }
}
static void fe_from_wire(fe_t *r, const uint8_t wire[32])
{
    uint8_t be[32];
    for (int i = 0; i < 32; i++)
        be[i] = wire[31 - i];
    fe_from_be(r, be);
}
static void fe_to_wire(const fe_t *a, uint8_t wire[32])
{
    for (int i = 0; i < 8; i++) {
        uint8_t *b = wire + i * 4; /* least significant first */
        b[0] = (uint8_t)a->v[i];
        b[1] = (uint8_t)(a->v[i] >> 8);
        b[2] = (uint8_t)(a->v[i] >> 16);
        b[3] = (uint8_t)(a->v[i] >> 24);
    }
}
static int fe_cmp(const fe_t *a, const fe_t *b)
{
    for (int i = 7; i >= 0; i--) {
        if (a->v[i] != b->v[i])
            return a->v[i] > b->v[i] ? 1 : -1;
    }
    return 0;
}
static bool fe_is_zero(const fe_t *a)
{
    uint32_t acc = 0;
    for (int i = 0; i < 8; i++)
        acc |= a->v[i];
    return acc == 0u;
}
/* r = a + b (raw, returns carry) */
static uint32_t fe_add_raw(fe_t *r, const fe_t *a, const fe_t *b)
{
    uint64_t carry = 0;
    for (int i = 0; i < 8; i++) {
        uint64_t s = (uint64_t)a->v[i] + b->v[i] + carry;
        r->v[i] = (uint32_t)s;
        carry = s >> 32;
    }
    return (uint32_t)carry;
}
/* r = a - b (raw, returns borrow) */
static uint32_t fe_sub_raw(fe_t *r, const fe_t *a, const fe_t *b)
{
    uint64_t borrow = 0;
    for (int i = 0; i < 8; i++) {
        uint64_t d = (uint64_t)a->v[i] - b->v[i] - borrow;
        r->v[i] = (uint32_t)d;
        borrow = (d >> 63) & 1u;
    }
    return (uint32_t)borrow;
}
static void fe_addmod(fe_t *r, const fe_t *a, const fe_t *b)
{
    fe_t p, t;
    fe_from_be(&p, P_BE);
    uint32_t carry = fe_add_raw(&t, a, b);
    if (carry != 0u || fe_cmp(&t, &p) >= 0)
        (void)fe_sub_raw(&t, &t, &p);
    *r = t;
}
static void fe_submod(fe_t *r, const fe_t *a, const fe_t *b)
{
    fe_t p, t;
    fe_from_be(&p, P_BE);
    if (fe_sub_raw(&t, a, b) != 0u)
        (void)fe_add_raw(&t, &t, &p);
    *r = t;
}
static void fe_mulmod(fe_t *r, const fe_t *a, const fe_t *b)
{
    uint32_t prod[16] = { 0 };
    for (int i = 0; i < 8; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < 8; j++) {
            uint64_t cur = (uint64_t)a->v[i] * b->v[j]
                         + prod[i + j] + carry;
            prod[i + j] = (uint32_t)cur;
            carry = cur >> 32;
        }
        prod[i + 8] = (uint32_t)carry;
    }
    /* Long division by p, one bit at a time. */
    fe_t p;
    fe_from_be(&p, P_BE);
    uint32_t rem[9] = { 0 };
    for (int bit = 511; bit >= 0; bit--) {
        uint32_t carry = (prod[bit >> 5] >> (bit & 31)) & 1u;
        for (int i = 0; i < 9; i++) {
            uint32_t next = rem[i] >> 31;
            rem[i] = (rem[i] << 1) | carry;
            carry = next;
        }
        bool ge = rem[8] != 0u;
        if (!ge) {
            ge = true;
            for (int i = 7; i >= 0; i--) {
                if (rem[i] != p.v[i]) {
                    ge = rem[i] > p.v[i];
                    break;
                }
            }
        }
        if (ge) {
            uint64_t borrow = 0;
            for (int i = 0; i < 8; i++) {
                uint64_t d = (uint64_t)rem[i] - p.v[i] - borrow;
                rem[i] = (uint32_t)d;
                borrow = (d >> 63) & 1u;
            }
            rem[8] = (uint32_t)((uint64_t)rem[8] - borrow);
        }
    }
    memcpy(r->v, rem, sizeof(r->v));
    memset(prod, 0, sizeof(prod));
}
static void fe_inv(fe_t *r, const fe_t *a)
{
    /* Fermat: a^(p-2). Exponent bits from p-2 big-endian. */
    uint8_t exp_be[32];
    memcpy(exp_be, P_BE, 32);
    exp_be[31] = (uint8_t)(exp_be[31] - 2u); /* ...ff -> ...fd */
    fe_t acc;
    memset(&acc, 0, sizeof(acc));
    acc.v[0] = 1;
    for (int bit = 255; bit >= 0; bit--) {
        fe_mulmod(&acc, &acc, &acc);
        if ((exp_be[31 - (bit >> 3)] >> (bit & 7)) & 1u)
            fe_mulmod(&acc, &acc, a);
    }
    *r = acc;
}

/* Jacobian point; infinity is z == 0. */
typedef struct { fe_t x, y, z; } point_t;

static void point_double(point_t *r, const point_t *p)
{
    if (fe_is_zero(&p->z) || fe_is_zero(&p->y)) {
        memset(r, 0, sizeof(*r)); /* infinity */
        return;
    }
    fe_t a, b, c, d, e, f, t;
    point_t out; /* r may alias p */
    /* A = X^2, B = Y^2, C = B^2 */
    fe_mulmod(&a, &p->x, &p->x);
    fe_mulmod(&b, &p->y, &p->y);
    fe_mulmod(&c, &b, &b);
    /* D = 2*((X+B)^2 - A - C) */
    fe_addmod(&t, &p->x, &b);
    fe_mulmod(&d, &t, &t);
    fe_submod(&d, &d, &a);
    fe_submod(&d, &d, &c);
    fe_addmod(&d, &d, &d);
    /* E = 3*(X-Z^2)*(X+Z^2)  (curve a = -3) */
    fe_mulmod(&t, &p->z, &p->z);
    fe_submod(&e, &p->x, &t);
    fe_addmod(&f, &p->x, &t);
    fe_mulmod(&e, &e, &f);
    fe_addmod(&t, &e, &e);
    fe_addmod(&e, &t, &e);
    /* F = E^2 */
    fe_mulmod(&f, &e, &e);
    /* X' = F - 2D */
    fe_addmod(&t, &d, &d);
    fe_submod(&out.x, &f, &t);
    /* Y' = E*(D - X') - 8C */
    fe_submod(&t, &d, &out.x);
    fe_mulmod(&t, &e, &t);
    fe_addmod(&c, &c, &c);
    fe_addmod(&c, &c, &c);
    fe_addmod(&c, &c, &c);
    fe_submod(&out.y, &t, &c);
    /* Z' = 2*Y*Z */
    fe_mulmod(&t, &p->y, &p->z);
    fe_addmod(&out.z, &t, &t);
    *r = out;
}
static void point_add(point_t *r, const point_t *p,
                      const point_t *q)
{
    if (fe_is_zero(&p->z)) { *r = *q; return; }
    if (fe_is_zero(&q->z)) { *r = *p; return; }
    fe_t z1z1, z2z2, u1, u2, s1, s2, h, i, rr, v, t;
    fe_mulmod(&z1z1, &p->z, &p->z);
    fe_mulmod(&z2z2, &q->z, &q->z);
    fe_mulmod(&u1, &p->x, &z2z2);
    fe_mulmod(&u2, &q->x, &z1z1);
    fe_mulmod(&t, &q->z, &z2z2);
    fe_mulmod(&s1, &p->y, &t);
    fe_mulmod(&t, &p->z, &z1z1);
    fe_mulmod(&s2, &q->y, &t);
    fe_submod(&h, &u2, &u1);
    if (fe_is_zero(&h)) {
        fe_submod(&t, &s2, &s1);
        if (fe_is_zero(&t))
            point_double(r, p);
        else
            memset(r, 0, sizeof(*r)); /* P + (-P) */
        return;
    }
    fe_addmod(&t, &h, &h);
    fe_mulmod(&i, &t, &t);          /* I = (2H)^2 */
    fe_mulmod(&v, &u1, &i);         /* V = U1*I */
    fe_mulmod(&i, &h, &i);          /* J = H*I, reusing I */
    fe_submod(&rr, &s2, &s1);
    fe_addmod(&rr, &rr, &rr);       /* r = 2*(S2-S1) */
    /* X3 = r^2 - J - 2V (r may alias p: p->x/y are dead by
     * now, p->z is still needed below and written last). */
    fe_mulmod(&t, &rr, &rr);
    fe_submod(&t, &t, &i);
    fe_addmod(&r->x, &v, &v);
    fe_submod(&r->x, &t, &r->x);
    /* Y3 = r*(V-X3) - 2*S1*J */
    fe_submod(&t, &v, &r->x);
    fe_mulmod(&t, &rr, &t);
    fe_mulmod(&i, &s1, &i);
    fe_addmod(&i, &i, &i);
    fe_submod(&r->y, &t, &i);
    /* Z3 = ((Z1+Z2)^2 - Z1Z1 - Z2Z2) * H */
    fe_addmod(&t, &p->z, &q->z);
    fe_mulmod(&t, &t, &t);
    fe_submod(&t, &t, &z1z1);
    fe_submod(&t, &t, &z2z2);
    fe_mulmod(&t, &t, &h);
    r->z = t;
}
/* r = scalar * affine point (scalar big-endian bits). */
static void point_mul(point_t *r, const uint8_t scalar_be[32],
                      const fe_t *ax, const fe_t *ay)
{
    point_t acc, base;
    memset(&acc, 0, sizeof(acc)); /* infinity */
    base.x = *ax;
    base.y = *ay;
    memset(&base.z, 0, sizeof(base.z));
    base.z.v[0] = 1;
    for (int bit = 255; bit >= 0; bit--) {
        point_double(&acc, &acc);
        if ((scalar_be[31 - (bit >> 3)] >> (bit & 7)) & 1u)
            point_add(&acc, &acc, &base);
    }
    *r = acc;
    memset(&base, 0, sizeof(base));
}
static bool point_to_affine(const point_t *p, fe_t *x, fe_t *y)
{
    if (fe_is_zero(&p->z))
        return false;
    fe_t zinv, zinv2, zinv3;
    fe_inv(&zinv, &p->z);
    fe_mulmod(&zinv2, &zinv, &zinv);
    fe_mulmod(&zinv3, &zinv2, &zinv);
    fe_mulmod(x, &p->x, &zinv2);
    if (y != NULL)
        fe_mulmod(y, &p->y, &zinv3);
    return true;
}
static bool scalar_valid(const uint8_t priv_wire[32],
                         uint8_t scalar_be[32])
{
    for (int i = 0; i < 32; i++)
        scalar_be[i] = priv_wire[31 - i];
    fe_t d, n;
    fe_from_be(&d, scalar_be);
    fe_from_be(&n, N_BE);
    return !fe_is_zero(&d) && fe_cmp(&d, &n) < 0;
}

bool flip_p256_keypair(const uint8_t priv[32], uint8_t pub[64])
{
    if (priv == NULL || pub == NULL)
        return false;
    uint8_t scalar_be[32];
    if (!scalar_valid(priv, scalar_be))
        return false;
    fe_t gx, gy, x, y;
    fe_from_be(&gx, GX_BE);
    fe_from_be(&gy, GY_BE);
    point_t r;
    point_mul(&r, scalar_be, &gx, &gy);
    memset(scalar_be, 0, sizeof(scalar_be));
    if (!point_to_affine(&r, &x, &y))
        return false;
    fe_to_wire(&x, pub);
    fe_to_wire(&y, pub + 32);
    return true;
}

bool flip_p256_pubkey_valid(const uint8_t pub[64])
{
    if (pub == NULL)
        return false;
    fe_t x, y, p, lhs, rhs, t;
    fe_from_wire(&x, pub);
    fe_from_wire(&y, pub + 32);
    fe_from_be(&p, P_BE);
    if (fe_cmp(&x, &p) >= 0 || fe_cmp(&y, &p) >= 0)
        return false;
    fe_mulmod(&lhs, &y, &y);
    fe_mulmod(&rhs, &x, &x);
    fe_mulmod(&rhs, &rhs, &x);       /* x^3 */
    fe_addmod(&t, &x, &x);
    fe_addmod(&t, &t, &x);           /* 3x */
    fe_submod(&rhs, &rhs, &t);
    fe_from_be(&t, B_BE);
    fe_addmod(&rhs, &rhs, &t);
    return fe_cmp(&lhs, &rhs) == 0;
}

bool flip_p256_ecdh(const uint8_t priv[32],
                    const uint8_t peer_pub[64],
                    uint8_t dhkey[32])
{
    if (priv == NULL || peer_pub == NULL || dhkey == NULL)
        return false;
    memset(dhkey, 0, 32);
    uint8_t scalar_be[32];
    if (!scalar_valid(priv, scalar_be)
        || !flip_p256_pubkey_valid(peer_pub))
        return false;
    fe_t px, py, x;
    fe_from_wire(&px, peer_pub);
    fe_from_wire(&py, peer_pub + 32);
    point_t r;
    point_mul(&r, scalar_be, &px, &py);
    memset(scalar_be, 0, sizeof(scalar_be));
    if (!point_to_affine(&r, &x, NULL))
        return false;
    fe_to_wire(&x, dhkey);
    return true;
}

/* ---- f4/f5/f6 (wire order in/out, MSO inside) ---- */

static void reverse_into(uint8_t *dst, const uint8_t *src,
                         uint16_t len)
{
    for (uint16_t i = 0; i < len; i++)
        dst[i] = src[len - 1u - i];
}

/* 7-octet address (type || wire address) into the spec's
 * MSO-first form: type octet is most significant, then the
 * address most-to-least significant (Part H 2.2.7/2.2.8). */
static void addr7_into(uint8_t dst[7], const uint8_t src[7])
{
    dst[0] = src[0];
    reverse_into(dst + 1, src + 1, 6);
}

bool flip_ble_f4(const uint8_t u[32], const uint8_t v[32],
                 const uint8_t x[16], uint8_t z, uint8_t out[16])
{
    if (u == NULL || v == NULL || x == NULL || out == NULL)
        return false;
    uint8_t key[16], msg[65], mac[16];
    reverse_into(key, x, 16);
    reverse_into(msg, u, 32);
    reverse_into(msg + 32, v, 32);
    msg[64] = z;
    flip_aes_cmac(key, msg, sizeof(msg), mac);
    reverse_into(out, mac, 16);
    memset(key, 0, sizeof(key));
    return true;
}

bool flip_ble_f5(const uint8_t w[32], const uint8_t n1[16],
                 const uint8_t n2[16], const uint8_t a1[7],
                 const uint8_t a2[7], uint8_t mackey[16],
                 uint8_t ltk[16])
{
    if (w == NULL || n1 == NULL || n2 == NULL || a1 == NULL
        || a2 == NULL || mackey == NULL || ltk == NULL)
        return false;
    static const uint8_t salt[16] = {
        0x6c,0x88,0x83,0x91,0xaa,0xf5,0xa5,0x38,
        0x60,0x37,0x0b,0xdb,0x5a,0x60,0x83,0xbe
    };
    uint8_t w_mso[32], t[16];
    reverse_into(w_mso, w, 32);
    /* T = CMAC_W(salt) with the 256-bit W as the CMAC key
     * input of the derivation step: the specification feeds
     * W through AES-CMAC with the salt as key. */
    flip_aes_cmac(salt, w_mso, 32, t);
    uint8_t msg[53];
    msg[1] = 0x62; msg[2] = 0x74; msg[3] = 0x6c; msg[4] = 0x65;
    reverse_into(msg + 5, n1, 16);
    reverse_into(msg + 21, n2, 16);
    addr7_into(msg + 37, a1);
    addr7_into(msg + 44, a2);
    msg[51] = 0x01; msg[52] = 0x00; /* length 256 */
    uint8_t mac[16];
    msg[0] = 0x00; /* MacKey is counter 0, LTK counter 1 */
    flip_aes_cmac(t, msg, sizeof(msg), mac);
    reverse_into(mackey, mac, 16);
    msg[0] = 0x01;
    flip_aes_cmac(t, msg, sizeof(msg), mac);
    reverse_into(ltk, mac, 16);
    memset(w_mso, 0, sizeof(w_mso));
    memset(t, 0, sizeof(t));
    return true;
}

bool flip_ble_f6(const uint8_t mackey[16], const uint8_t n1[16],
                 const uint8_t n2[16], const uint8_t r[16],
                 const uint8_t iocap[3], const uint8_t a1[7],
                 const uint8_t a2[7], uint8_t out[16])
{
    if (mackey == NULL || n1 == NULL || n2 == NULL || r == NULL
        || iocap == NULL || a1 == NULL || a2 == NULL
        || out == NULL)
        return false;
    uint8_t key[16], msg[65], mac[16];
    reverse_into(key, mackey, 16);
    reverse_into(msg, n1, 16);
    reverse_into(msg + 16, n2, 16);
    reverse_into(msg + 32, r, 16);
    memcpy(msg + 48, iocap, 3);
    addr7_into(msg + 51, a1);
    addr7_into(msg + 58, a2);
    flip_aes_cmac(key, msg, sizeof(msg), mac);
    reverse_into(out, mac, 16);
    memset(key, 0, sizeof(key));
    return true;
}

/* Callback adapters (ctx ignored, pure functions). */
static bool cb_keypair(void *ctx, const uint8_t priv[32],
                       uint8_t pub[64])
{ (void)ctx; return flip_p256_keypair(priv, pub); }
static bool cb_ecdh(void *ctx, const uint8_t priv[32],
                    const uint8_t peer_pub[64], uint8_t dhkey[32])
{ (void)ctx; return flip_p256_ecdh(priv, peer_pub, dhkey); }
static bool cb_f4(void *ctx, const uint8_t u[32],
                  const uint8_t v[32], const uint8_t x[16],
                  uint8_t z, uint8_t out[16])
{ (void)ctx; return flip_ble_f4(u, v, x, z, out); }
static bool cb_f5(void *ctx, const uint8_t w[32],
                  const uint8_t n1[16], const uint8_t n2[16],
                  const uint8_t a1[7], const uint8_t a2[7],
                  uint8_t mackey[16], uint8_t ltk[16])
{ (void)ctx; return flip_ble_f5(w, n1, n2, a1, a2, mackey, ltk); }
static bool cb_f6(void *ctx, const uint8_t mackey[16],
                  const uint8_t n1[16], const uint8_t n2[16],
                  const uint8_t r[16], const uint8_t iocap[3],
                  const uint8_t a1[7], const uint8_t a2[7],
                  uint8_t out[16])
{ (void)ctx; return flip_ble_f6(mackey, n1, n2, r, iocap, a1, a2, out); }

void flip_ble_lesc_callbacks(flip_ble_crypto_t *crypto)
{
    if (crypto == NULL)
        return;
    crypto->sc_keypair = cb_keypair;
    crypto->sc_ecdh = cb_ecdh;
    crypto->sc_f4 = cb_f4;
    crypto->sc_f5 = cb_f5;
    crypto->sc_f6 = cb_f6;
}
