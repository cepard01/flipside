#ifndef FLIP_BLE_LESC_H
#define FLIP_BLE_LESC_H
/*
 * flip_ble_lesc.h — LE Secure Connections mathematics:
 * original NIST P-256 ECDH, AES-CMAC (RFC 4493 construction
 * over flip_aes128_encrypt) and the SMP functions f4/f5/f6
 * (Bluetooth Core Specification Vol. 3 Part H shapes:
 * f4 = CMAC confirm, f5 = MacKey/LTK derivation with the
 * "btle" key ID and salt, f6 = DHKey check). No third-party
 * crypto or stack code was consulted.
 *
 * Byte-order contract: every BLE value here is WIRE order
 * (least significant octet first, as in SMP PDUs), matching
 * flip_ble_crypto. Public keys are X[32] || Y[32], each
 * coordinate least significant octet first; the DHKey is the
 * shared X coordinate in the same order. Internally values
 * are reversed into the most-significant-first notation the
 * f4/f5/f6 definitions use. Addresses for f5/f6 are the
 * 7-octet form: address type octet (0 public, 1 random)
 * followed by the 6 address octets in wire order.
 *
 * HONEST SCOPE: P-256 and AES-CMAC are pinned against
 * published vectors in tests/flip_ble_block_d_test.c
 * (RFC 4493 CMAC examples; P-256 generator multiples and an
 * ECDH exchange cross-checked with an independent
 * implementation), and f4/f5/f6 are pinned to the Bluetooth
 * Core Specification Vol. 3 Part H Appendix D sample data
 * (D.2/D.3/D.4). That check caught real interop bugs the
 * loopback could not (f5 salt/counters/address order: both
 * sides erred identically), so the app now offers SC by
 * default (flip_ble_app); the stack-level opt-in remains,
 * a peer without the SC bit still pairs legacy, and no
 * real phone/footswitch has paired yet (RF UNVERIFIED).
 * Just Works only: no passkey,
 * numeric comparison or OOB method is implemented, so SC
 * here gives confidentiality without MITM protection.
 * Arithmetic is NOT constant-time (scalar multiplication is
 * plain double-and-add); private keys must come from a real
 * RNG supplied by the caller, never from this module.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_ble_stack.h"
#ifdef __cplusplus
extern "C" {
#endif

/* AES-CMAC (RFC 4493) in FIPS-197 byte order (the one
 * exception to wire order, like flip_aes128_encrypt). */
void flip_aes_cmac(const uint8_t key[16], const uint8_t *msg,
                   uint16_t len, uint8_t out[16]);

/* P-256 key pair from a caller-supplied private scalar
 * (wire order). Returns false when the scalar is outside
 * [1, n-1] — the caller must draw fresh entropy and retry,
 * the scalar is never clamped or invented here. pub receives
 * X || Y, each coordinate wire order. */
bool flip_p256_keypair(const uint8_t priv[32], uint8_t pub[64]);

/* True when pub is a valid P-256 point: coordinates below p
 * and on the curve. The point at infinity has no affine
 * encoding, so it cannot be smuggled in here. */
bool flip_p256_pubkey_valid(const uint8_t pub[64]);

/* ECDH: dhkey = X coordinate of priv * peer_pub, wire order.
 * False on an invalid scalar, an invalid peer point, or a
 * shared point at infinity; dhkey is zeroed then. */
bool flip_p256_ecdh(const uint8_t priv[32],
                    const uint8_t peer_pub[64],
                    uint8_t dhkey[32]);

/* f4(U, V, X, Z): U/V are public-key X coordinates (wire
 * order), X a 128-bit random (wire order), Z one octet
 * (0 for Just Works). out is the confirm value, wire order. */
bool flip_ble_f4(const uint8_t u[32], const uint8_t v[32],
                 const uint8_t x[16], uint8_t z, uint8_t out[16]);

/* f5(W, N1, N2, A1, A2): W is the DHKey, N1/N2 the
 * initiator/responder randoms, A1/A2 the initiator/responder
 * addresses in 7-octet form (type || wire address). Outputs
 * MacKey and LTK, wire order. */
bool flip_ble_f5(const uint8_t w[32], const uint8_t n1[16],
                 const uint8_t n2[16], const uint8_t a1[7],
                 const uint8_t a2[7], uint8_t mackey[16],
                 uint8_t ltk[16]);

/* f6(MacKey, N1, N2, R, IOcap, A1, A2): DHKey check value,
 * keyed with the MacKey from f5. R is 16 octets (all zero
 * for Just Works), IOcap the 3-octet form
 * AuthReq || OOB || IO capability of the device whose check
 * value this is. out wire order. */
bool flip_ble_f6(const uint8_t mackey[16], const uint8_t n1[16],
                 const uint8_t n2[16], const uint8_t r[16],
                 const uint8_t iocap[3], const uint8_t a1[7],
                 const uint8_t a2[7], uint8_t out[16]);

/* Fill the Secure Connections callbacks of a stack crypto
 * set (keypair/ECDH/f4/f5/f6 above). Random generation stays
 * the caller's; see flip_ble_crypto_callbacks. */
void flip_ble_lesc_callbacks(flip_ble_crypto_t *crypto);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_BLE_LESC_H */
