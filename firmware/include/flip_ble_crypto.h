#ifndef FLIP_BLE_CRYPTO_H
#define FLIP_BLE_CRYPTO_H
/*
 * flip_ble_crypto.h — original AES-128 and BLE security toolbox.
 *
 * Implemented from the public algorithm specifications only:
 * FIPS-197 (AES-128 block encryption; the S-box is computed
 * from its GF(2^8) inverse + affine definition, no table is
 * copied), Bluetooth Core Specification Vol. 3 Part H
 * (security function e, confirm function c1, STK function s1,
 * address hash ah) and Vol. 6 Part E (AES-CCM link encryption:
 * M=4 MIC octets, L=2, 13-octet nonce from the 39-bit packet
 * counter, direction bit and IV; additional data is the LL
 * header octet with NESN/SN/MD masked to zero). No third-party
 * crypto or stack code was consulted or copied.
 *
 * Byte-order contract (the part that bites): every BLE value
 * here is in WIRE order — least significant octet first, as it
 * appears in LL/SMP PDUs — except flip_aes128_encrypt, which
 * is plain FIPS-197 (first octet = most significant, the order
 * of the published test vectors). The BLE security function e
 * is therefore AES over the reversed key/plaintext with the
 * result reversed back; c1/s1/ah and the session-key/CCM
 * helpers below all speak wire order so they plug straight
 * into flip_ble_stack's crypto callbacks and LL PDUs.
 *
 * HONEST SCOPE: this is mathematics, proven against the
 * FIPS-197 and Bluetooth sample-data vectors in
 * tests/flip_ble_radio_test.c. It is not constant-time (the
 * computed S-box and GF multiplies are data-dependent in
 * timing) and it does not by itself encrypt a radio link:
 * flip_ble_radio sequences it, and the AC791N RF path remains
 * UNVERIFIED. LE Secure Connections (ECDH/AES-CMAC f4/f5/f6)
 * is NOT implemented here. Random generation is never faked:
 * callers supply a real RNG callback.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_ble_stack.h"
#ifdef __cplusplus
extern "C" {
#endif

/* FIPS-197 AES-128 encryption of one 16-octet block.
 * in/out may alias. Encryption only: CCM, c1 and s1 never
 * need the inverse cipher. */
void flip_aes128_encrypt(const uint8_t key[16],
                         const uint8_t in[16], uint8_t out[16]);

/* BLE security function e in wire order (both operands and
 * the result least-significant-octet first). */
void flip_ble_e_wire(const uint8_t key[16], const uint8_t in[16],
                     uint8_t out[16]);

/* c1 confirm value, signature-compatible with
 * flip_ble_confirm_fn (ctx ignored). tk/rand/pres/preq/ia/ra
 * and out are wire order; iat/rat are 0=public, 1=random.
 * Always succeeds (pure function); false only on NULL. */
bool flip_ble_c1(void *ctx, const uint8_t tk[16],
                 const uint8_t rand[16], const uint8_t pres[7],
                 const uint8_t preq[7], uint8_t iat,
                 const uint8_t ia[6], uint8_t rat,
                 const uint8_t ra[6], uint8_t out[16]);

/* s1 STK derivation, signature-compatible with
 * flip_ble_stk_fn (ctx ignored). srand is the responder
 * (peripheral) random, mrand the initiator (central) random,
 * both wire order; only their least significant 64 bits are
 * used, per the specification. */
bool flip_ble_s1(void *ctx, const uint8_t tk[16],
                 const uint8_t srand[16], const uint8_t mrand[16],
                 uint8_t out[16]);

/* ah address hash: low 24 bits of e(irk, padding||r), for
 * resolvable private addresses. r and out are wire order. */
void flip_ble_ah(const uint8_t irk[16], const uint8_t r[3],
                 uint8_t out[3]);

/* Fill a flip_ble_stack crypto callback set with c1/s1 above
 * and the caller's RNG (which must be a real entropy source;
 * NULL random leaves pairing honestly refused by the stack). */
void flip_ble_crypto_callbacks(flip_ble_random_fn random,
                               void *random_ctx,
                               flip_ble_crypto_t *out);

/* Zero the most significant octets of a wire-order key above
 * key_size (7..16, clamped): the negotiated encryption key
 * size rule applied to an LTK/STK before session-key
 * derivation. in/out may alias. */
void flip_ble_key_truncate_wire(const uint8_t in[16],
                                uint8_t key_size, uint8_t out[16]);

/* Session key SK = e(LTK, SKD) with SKD = SKD_peripheral ||
 * SKD_central in specification (most-significant-first)
 * notation. All inputs/output wire order: skd_central and
 * skd_peripheral are the 8 octets as transmitted in
 * LL_ENC_REQ / LL_ENC_RSP. */
void flip_ble_session_key(const uint8_t ltk[16],
                          const uint8_t skd_central[8],
                          const uint8_t skd_peripheral[8],
                          uint8_t sk[16]);

/* AES-CCM for one LL data PDU payload (Vol. 6 Part E).
 * sk: session key, wire order. iv: 8 octets, wire order
 * (IV_central octets as transmitted, then IV_peripheral).
 * packet_counter: 39-bit, per direction, starting at 0 for
 * the first encrypted PDU in that direction.
 * central_to_peripheral: the nonce direction bit (1 for
 * central->peripheral, 0 for peripheral->central).
 * header_octet: first LL header octet; NESN/SN/MD are masked
 * out here before it becomes the CCM additional data.
 * encrypt: out receives len ciphertext octets + 4 MIC octets
 * (MIC transmitted most significant octet first, as on air);
 * returns len+4 or -1 on bad args / counter >= 2^39.
 * decrypt: in is len ciphertext+MIC octets (len >= 4); on
 * MIC failure returns -1 and writes nothing the caller may
 * use (out is zeroed); on success returns len-4. */
int flip_ble_ccm_encrypt(const uint8_t sk[16],
                         const uint8_t iv[8],
                         uint64_t packet_counter,
                         bool central_to_peripheral,
                         uint8_t header_octet,
                         const uint8_t *plain, uint16_t len,
                         uint8_t *out, uint16_t cap);
int flip_ble_ccm_decrypt(const uint8_t sk[16],
                         const uint8_t iv[8],
                         uint64_t packet_counter,
                         bool central_to_peripheral,
                         uint8_t header_octet,
                         const uint8_t *cipher, uint16_t len,
                         uint8_t *out, uint16_t cap);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_BLE_CRYPTO_H */
