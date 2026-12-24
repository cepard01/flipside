#ifndef FLIP_BLE_STACK_H
#define FLIP_BLE_STACK_H
/*
 * flip_ble_stack.h — portable BLE link layer / L2CAP / SMP.
 *
 * Original implementation from the public Bluetooth Low Energy
 * specification facts (Core Specification, Vol. 3 Part C/H and
 * Vol. 6 Part B): packet formats, field layouts, opcodes and
 * procedure shapes. No third-party stack code was consulted.
 *
 * What is here:
 *   - LL advertising channel PDU codec (ADV_IND, ADV_DIRECT_IND,
 *     ADV_NONCONN_IND, SCAN_REQ, SCAN_RSP, CONNECT_IND,
 *     ADV_SCAN_IND), advertising-data (AD structure) validation,
 *     CONNECT_IND / LLData encode+parse with parameter range
 *     checks, and the data channel PDU header codec.
 *   - CRC-24 (x^24+x^10+x^9+x^6+x^4+x^3+x+1, advertising preset
 *     0x555555) and data whitening (7-bit LFSR x^7+x^4+1 seeded
 *     from the channel index), plus whole air-packet framing
 *     (preamble + access address + whitened PDU + CRC).
 *   - CONNECT_IND carries the ChSel bit (CSA#2 selected by
 *     the central) in ll_data.ch_sel; ADV_IND built by the
 *     radio endpoint sets ChSel to advertise CSA#2 support.
 *   - L2CAP over the fixed LE channels (ATT 0x0004, signaling
 *     0x0005, SMP 0x0006): fragmentation of outbound SDUs into
 *     LL data PDUs, reassembly of inbound fragments, the LE
 *     signaling Connection Parameter Update request/response
 *     procedure, and Command Reject for anything else.
 *   - SMP pairing state machine for both roles: feature
 *     exchange, legacy Just Works confirm/random exchange,
 *     Pairing Failed, Security Request, key-distribution
 *     receive (and send, when the caller supplies key
 *     material), and honest handling of LE Secure Connections
 *     feature bits (see below).
 *
 * HONEST SCOPE: this is the portable protocol layer only.
 * Scheduling, channel hopping, LL encryption setup, LL
 * control procedures (feature exchange, version, ping,
 * connection update, channel map, terminate) and AES-CCM
 * live in flip_ble_radio/flip_ble_crypto (loopback-proven
 * central<->peripheral); ATT/GATT is flip_ble_gatt. PHY and
 * data-length procedures run there honestly (1M only;
 * 2M/Coded requests are rejected, never faked). The AC791N radio path is
 * still UNVERIFIED: nothing here advertises, connects or
 * encrypts on real hardware by itself.
 *
 * CRYPTO IS NEVER FAKED: SMP confirm/STK derivation and random
 * generation are caller callbacks (the c1/s1 functions and a
 * real RNG). If a needed callback is missing or fails, pairing
 * is refused with Pairing Failed instead of inventing values.
 * LE Secure Connections (ECDH P-256 + f4/f5/f6, Just Works
 * only) runs only when the caller opts in with
 * secure_connections AND supplies the SC callbacks
 * (flip_ble_lesc_callbacks); f4/f5/f6 are pinned to the
 * Part H Appendix D sample data (see flip_ble_lesc.h) and
 * flip_ble_app opts in, but no real peer has paired yet.
 * With SC off the SC bit is
 * never set by us and is cleared in our Pairing Response so
 * pairing falls back to legacy; a peer that then sends a
 * Pairing Public Key / DHKey Check gets Pairing Failed.
 * require_sc additionally refuses peers without SC up front,
 * and refuses to start at all when SC is not enabled.
 *
 * No heap; all state lives in the caller's flip_ble_stack_t.
 * Addresses are stored in wire order (least significant octet
 * first), exactly as they appear in LL PDUs.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

/* ---- sizes and fixed values (specification facts) ---- */
#define FLIP_BLE_ADDR_LEN 6u
#define FLIP_BLE_ADV_AA 0x8E89BED6u /* advertising access address */
#define FLIP_BLE_ADV_CRC_INIT 0x555555u
#define FLIP_BLE_ADV_PAYLOAD_MAX 37u /* legacy adv PDU payload */
#define FLIP_BLE_ADV_DATA_MAX 31u    /* AdvData / ScanRspData */
#define FLIP_BLE_LL_PAYLOAD_MIN 27u  /* smallest maxTxOctets */
#define FLIP_BLE_LL_PAYLOAD_MAX 251u /* Data Length Extension */
#define FLIP_BLE_L2CAP_HDR_LEN 4u
/* Largest L2CAP SDU buffered here. ATT needs at most the
 * negotiated MTU (<= 247 in flip_ble_gatt), SMP at most 65;
 * 512 leaves room for a future LE CoC channel. */
#define FLIP_BLE_L2CAP_SDU_MAX 512u
#define FLIP_BLE_CID_ATT 0x0004u
#define FLIP_BLE_CID_SIGNALING 0x0005u
#define FLIP_BLE_CID_SMP 0x0006u
#define FLIP_BLE_SIG_MTU 23u  /* LE signaling channel MTU */
#define FLIP_BLE_SMP_MTU 65u  /* SMP channel MTU (public key) */
#define FLIP_BLE_SMP_TIMEOUT_MS 30000u /* SMP procedure timeout */
#define FLIP_BLE_KEY_LEN 16u

/* Local (non-wire) result codes. Wire-level failures are
 * answered on the wire (Command Reject / Pairing Failed) and
 * still return FLIP_BLE_OK: the procedure was handled. */
enum {
    FLIP_BLE_OK = 0,
    FLIP_BLE_ERR_ARG = -1,
    FLIP_BLE_ERR_NOT_CONNECTED = -2,
    FLIP_BLE_ERR_TOO_LONG = -3,
    FLIP_BLE_ERR_MALFORMED = -4, /* dropped, no response */
    FLIP_BLE_ERR_STATE = -5,     /* wrong state/role for this */
    FLIP_BLE_ERR_UNSUPPORTED = -6,
    FLIP_BLE_ERR_CRC = -7
};

/* Device address in wire order (LSB first) + type:
 * random=false is a public address, true a random address. */
typedef struct {
    uint8_t bytes[FLIP_BLE_ADDR_LEN];
    bool random;
} flip_ble_addr_t;

/* Connection parameters in wire units: interval in 1.25 ms
 * (6..3200), latency in connection events (0..499), timeout
 * in 10 ms (10..3200). */
typedef struct {
    uint16_t interval;
    uint16_t latency;
    uint16_t timeout;
} flip_ble_conn_params_t;
/* Range proposed in a Connection Parameter Update Request. */
typedef struct {
    uint16_t interval_min;
    uint16_t interval_max;
    uint16_t latency;
    uint16_t timeout;
} flip_ble_conn_param_range_t;

/* True when the parameters are inside the spec ranges and the
 * supervision timeout exceeds (1 + latency) * interval * 2,
 * as the specification requires. */
bool flip_ble_conn_params_valid(const flip_ble_conn_params_t *p);
bool flip_ble_conn_param_range_valid(
    const flip_ble_conn_param_range_t *r);

/* ================= LL: CRC-24 and whitening ================= */

/* BLE CRC-24 over data (PDU octets, LSB of each octet first),
 * starting from init (FLIP_BLE_ADV_CRC_INIT on advertising
 * channels, the CONNECT_IND CRCInit on a connection). The
 * result is transmitted most significant octet first. */
uint32_t flip_ble_crc24(const uint8_t *data, uint16_t len,
                        uint32_t init);
/* Append the 3 CRC octets (MSB first) for pdu to out. Returns
 * len + 3, or FLIP_BLE_ERR_TOO_LONG when cap is too small. */
int flip_ble_crc24_append(const uint8_t *pdu, uint16_t len,
                          uint32_t init, uint8_t *out,
                          uint16_t cap);
/* Verify the trailing 3 CRC octets of pdu_with_crc. */
bool flip_ble_crc24_verify(const uint8_t *pdu_with_crc,
                           uint16_t len, uint32_t init);

/* Data whitening, in place (its own inverse). Applied to the
 * PDU + CRC octets, never to preamble/access address. Channel
 * is the physical channel index 0..39 (37/38/39 advertising).
 * Returns FLIP_BLE_ERR_ARG for a channel above 39. */
int flip_ble_whiten(uint8_t *data, uint16_t len, uint8_t channel);

/* Preamble octet for an access address: 0xAA when its LSB is
 * 0, 0x55 when 1, so the alternating pattern continues into
 * the access address. */
uint8_t flip_ble_preamble(uint32_t access_address);

/* Frame a whole air packet: preamble, access address (LSB
 * first), then PDU + CRC whitened for channel. Returns the
 * total length or a negative error. */
int flip_ble_air_encode(uint32_t access_address, uint32_t crc_init,
                        uint8_t channel, const uint8_t *pdu,
                        uint16_t pdu_len, uint8_t *out,
                        uint16_t cap);
/* Inverse: check preamble/access address, de-whiten, verify
 * CRC, copy the PDU to out. Returns PDU length or a negative
 * error (FLIP_BLE_ERR_CRC on a CRC mismatch). */
int flip_ble_air_decode(uint32_t access_address, uint32_t crc_init,
                        uint8_t channel, const uint8_t *air,
                        uint16_t air_len, uint8_t *out,
                        uint16_t cap);

/* ================= LL: advertising PDUs ================= */

enum {
    FLIP_BLE_ADV_IND = 0,
    FLIP_BLE_ADV_DIRECT_IND = 1,
    FLIP_BLE_ADV_NONCONN_IND = 2,
    FLIP_BLE_SCAN_REQ = 3,
    FLIP_BLE_SCAN_RSP = 4,
    FLIP_BLE_CONNECT_IND = 5,
    FLIP_BLE_ADV_SCAN_IND = 6
};

/* Decoded advertising channel PDU (payload copied). tx_add /
 * rx_add say whether the transmitter's / receiver's address in
 * the payload is random. ch_sel is the BT5 channel-selection
 * algorithm bit (parsed, not acted on). */
typedef struct {
    uint8_t type;
    bool tx_add;
    bool rx_add;
    bool ch_sel;
    uint8_t payload_len;
    uint8_t payload[FLIP_BLE_ADV_PAYLOAD_MAX];
} flip_ble_adv_pdu_t;

/* Encode header + payload. Validates the payload length for
 * the PDU type (e.g. CONNECT_IND is exactly 34). Returns the
 * PDU length (payload + 2) or a negative error. */
int flip_ble_adv_encode(uint8_t type, bool tx_add, bool rx_add,
                        const uint8_t *payload, uint8_t payload_len,
                        uint8_t *out, uint16_t cap);
int flip_ble_adv_decode(const uint8_t *pdu, uint16_t len,
                        flip_ble_adv_pdu_t *out);

/* Convenience builders; ad_data is a sequence of AD structures
 * (validated), may be NULL when ad_len is 0. */
int flip_ble_adv_build_ind(uint8_t type, const flip_ble_addr_t *adv,
                           const uint8_t *ad_data, uint8_t ad_len,
                           uint8_t *out, uint16_t cap);
int flip_ble_adv_build_scan_req(const flip_ble_addr_t *scan,
                                const flip_ble_addr_t *adv,
                                uint8_t *out, uint16_t cap);
int flip_ble_adv_build_direct_ind(const flip_ble_addr_t *adv,
                                  const flip_ble_addr_t *target,
                                  uint8_t *out, uint16_t cap);

/* Validate a sequence of AD structures (length, type, data):
 * structures must tile the buffer exactly, none may claim
 * more than remains. Empty input is valid. */
bool flip_ble_ad_data_valid(const uint8_t *ad, uint8_t len);
/* Append one AD structure to out at *pos. Returns FLIP_BLE_OK
 * or FLIP_BLE_ERR_TOO_LONG (nothing written then). */
int flip_ble_ad_append(uint8_t *out, uint16_t cap, uint16_t *pos,
                       uint8_t ad_type, const uint8_t *data,
                       uint8_t data_len);

/* LLData of CONNECT_IND, in host values. channel_map is the
 * 5-octet map as transmitted (bit n = data channel n used);
 * hop is 5..16, sca 0..7 (sleep clock accuracy). */
typedef struct {
    uint32_t access_address;
    uint32_t crc_init; /* 24-bit */
    uint8_t win_size;  /* transmit window, 1.25 ms units */
    uint16_t win_offset;
    flip_ble_conn_params_t params;
    uint8_t channel_map[5];
    uint8_t hop;
    uint8_t sca;
    bool ch_sel; /* CONNECT_IND ChSel: CSA#2 when true */
} flip_ble_ll_data_t;

/* Number of used channels in a channel map (spec: at least 2
 * for a connection). */
uint8_t flip_ble_channel_map_count(const uint8_t channel_map[5]);
bool flip_ble_ll_data_valid(const flip_ble_ll_data_t *d);

int flip_ble_connect_ind_build(const flip_ble_addr_t *init,
                               const flip_ble_addr_t *adv,
                               const flip_ble_ll_data_t *ll,
                               uint8_t *out, uint16_t cap);
/* Parse a CONNECT_IND PDU (whole PDU, header included). */
int flip_ble_connect_ind_parse(const uint8_t *pdu, uint16_t len,
                               flip_ble_addr_t *init,
                               flip_ble_addr_t *adv,
                               flip_ble_ll_data_t *ll);

/* ================= LL: data channel PDUs ================= */

enum {
    FLIP_BLE_LLID_RESERVED = 0,
    FLIP_BLE_LLID_CONTINUATION = 1, /* fragment or empty PDU */
    FLIP_BLE_LLID_START = 2,        /* start/complete L2CAP */
    FLIP_BLE_LLID_CONTROL = 3       /* LL control PDU */
};

/* Decoded data PDU header; payload points into the input.
 * When cp is set, cte_info holds the Constant Tone Extension
 * info octet that follows the header (parsed, not used) and
 * payload starts after it. */
typedef struct {
    uint8_t llid;
    bool nesn;
    bool sn;
    bool md;
    bool cp;
    uint8_t cte_info;
    const uint8_t *payload;
    uint16_t payload_len;
} flip_ble_data_pdu_t;

int flip_ble_data_pdu_encode(uint8_t llid, bool nesn, bool sn,
                             bool md, const uint8_t *payload,
                             uint16_t payload_len, uint8_t *out,
                             uint16_t cap);
int flip_ble_data_pdu_decode(const uint8_t *pdu, uint16_t len,
                             flip_ble_data_pdu_t *out);

/* LL control opcodes (reported via event, not executed). */
enum {
    FLIP_BLE_LL_CONN_UPDATE_IND = 0x00,
    FLIP_BLE_LL_CHANNEL_MAP_IND = 0x01,
    FLIP_BLE_LL_TERMINATE_IND = 0x02,
    FLIP_BLE_LL_ENC_REQ = 0x03,
    FLIP_BLE_LL_ENC_RSP = 0x04,
    FLIP_BLE_LL_START_ENC_REQ = 0x05,
    FLIP_BLE_LL_START_ENC_RSP = 0x06,
    FLIP_BLE_LL_UNKNOWN_RSP = 0x07,
    FLIP_BLE_LL_FEATURE_REQ = 0x08,
    FLIP_BLE_LL_FEATURE_RSP = 0x09,
    FLIP_BLE_LL_PAUSE_ENC_REQ = 0x0A,
    FLIP_BLE_LL_PAUSE_ENC_RSP = 0x0B,
    FLIP_BLE_LL_VERSION_IND = 0x0C,
    FLIP_BLE_LL_REJECT_IND = 0x0D,
    FLIP_BLE_LL_SLAVE_FEATURE_REQ = 0x0E,
    FLIP_BLE_LL_CONN_PARAM_REQ = 0x0F,
    FLIP_BLE_LL_CONN_PARAM_RSP = 0x10,
    FLIP_BLE_LL_REJECT_EXT_IND = 0x11,
    FLIP_BLE_LL_PING_REQ = 0x12,
    FLIP_BLE_LL_PING_RSP = 0x13,
    FLIP_BLE_LL_LENGTH_REQ = 0x14,
    FLIP_BLE_LL_LENGTH_RSP = 0x15,
    FLIP_BLE_LL_PHY_REQ = 0x16,
    FLIP_BLE_LL_PHY_RSP = 0x17,
    FLIP_BLE_LL_PHY_UPDATE_IND = 0x18,
    FLIP_BLE_LL_MIN_USED_CHANNELS_IND = 0x19
};

/* ================= stack: callbacks and events ================= */

/* Outbound LL data PDU sink (header + payload, one PDU per
 * call, at most the configured LL payload + 2). The radio HAL
 * queues these for connection events; it must copy the bytes
 * before returning. SN/NESN/MD are emitted as 0: sequencing
 * and retransmission belong to the HAL's connection-event
 * scheduler, which this layer does not fake. */
typedef void (*flip_ble_ll_tx_fn)(void *ctx, const uint8_t *pdu,
                                  uint16_t len);
/* Inbound ATT SDU sink (L2CAP CID 0x0004 payload, i.e. one ATT
 * PDU for flip_ble_gatt_rx_pdu). */
typedef void (*flip_ble_att_rx_fn)(void *ctx, const uint8_t *pdu,
                                   uint16_t len);

enum {
    FLIP_BLE_EV_CONN_PARAM_REQUEST = 1, /* peer asks (range) */
    FLIP_BLE_EV_CONN_PARAM_RESULT,      /* our request answered */
    FLIP_BLE_EV_SECURITY_REQUEST,       /* peer wants security */
    FLIP_BLE_EV_PAIRING_COMPLETE,       /* STK derived (stk) */
    FLIP_BLE_EV_PAIRING_FAILED,         /* reason; remote flag */
    FLIP_BLE_EV_PAIRING_TIMEOUT,
    FLIP_BLE_EV_KEYS_RECEIVED,  /* key distribution stored */
    FLIP_BLE_EV_LL_CONTROL,     /* LL control PDU seen (opcode) */
    FLIP_BLE_EV_KEYPRESS,       /* SMP keypress notification */
    FLIP_BLE_EV_LL_FEATURES,    /* feature exchange done */
    FLIP_BLE_EV_LL_VERSION,     /* peer LL version received */
    FLIP_BLE_EV_LL_PING,        /* ping answered / requested */
    FLIP_BLE_EV_LL_CONN_UPDATE, /* conn params applied (instant) */
    FLIP_BLE_EV_LL_CHANNEL_MAP, /* channel map applied */
    FLIP_BLE_EV_LL_TERMINATE,   /* terminate sent/received */
    FLIP_BLE_EV_LL_LENGTH,      /* data-length exchange done */
    FLIP_BLE_EV_LL_PHY          /* PHY procedure outcome */
};

typedef struct {
    uint8_t type;
    uint8_t reason;  /* pairing-failed reason / reject reason */
    bool remote;     /* failure came from the peer */
    bool accepted;   /* conn-param result / request decision */
    uint8_t auth_req; /* security request AuthReq octet */
    uint8_t opcode;  /* LL control opcode / keypress type */
    flip_ble_conn_param_range_t range;
    /* Pairing outcome: stk is valid only when stk_valid; this
     * layer never claims encryption — the HAL must run LL
     * encryption setup with the STK and report back through
     * flip_ble_stack_encryption_enabled(). */
    bool stk_valid;
    uint8_t stk[FLIP_BLE_KEY_LEN];
    uint8_t enc_key_size; /* negotiated, 7..16 */
    bool authenticated;   /* MITM protection (never for JW) */
    bool bonding;
    bool secure_connections; /* SC pairing actually used */
    /* LL control procedure detail (radio endpoint emits these
     * through the same observer): peer feature set, peer
     * version, terminate reason in `reason`. */
    uint8_t features[8];
    uint8_t version;       /* LL VersNr */
    uint16_t company_id;
    uint16_t subversion;
    /* Data-length outcome: effective maxTx/maxRx octets.
     * PHY outcome: phy_tx/phy_rx are LL PHY values
     * (1 = LE 1M; 2M/Coded are never claimed here). */
    uint16_t max_tx_octets, max_rx_octets;
    uint8_t phy_tx, phy_rx;
} flip_ble_event_t;
typedef void (*flip_ble_event_fn)(void *ctx,
                                  const flip_ble_event_t *ev);

/* Decide an inbound Connection Parameter Update Request.
 * Return true to accept (the central still chooses the final
 * parameters via LL); NULL callback accepts any valid range. */
typedef bool (*flip_ble_conn_param_decide_fn)(
    void *ctx, const flip_ble_conn_param_range_t *range);

/* Crypto callbacks — the real c1/s1 functions and RNG live
 * with the caller (AES-128 based); this layer only sequences
 * them. Any of them returning false aborts pairing honestly.
 *   random:  fill 16 octets from a real RNG.
 *   confirm: c1(tk, rand, pres, preq, iat, ia, rat, ra);
 *            pres/preq are the 7-octet Pairing Response /
 *            Request PDUs, ia/ra the initiator/responder
 *            addresses in wire order, iat/rat their types
 *            (0 public, 1 random).
 *   stk:     s1(tk, srand, mrand), srand = responder random,
 *            mrand = initiator random. */
typedef bool (*flip_ble_random_fn)(void *ctx, uint8_t out[16]);
typedef bool (*flip_ble_confirm_fn)(void *ctx, const uint8_t tk[16],
                                    const uint8_t rand[16],
                                    const uint8_t pres[7],
                                    const uint8_t preq[7],
                                    uint8_t iat, const uint8_t ia[6],
                                    uint8_t rat, const uint8_t ra[6],
                                    uint8_t out[16]);
typedef bool (*flip_ble_stk_fn)(void *ctx, const uint8_t tk[16],
                                const uint8_t srand[16],
                                const uint8_t mrand[16],
                                uint8_t out[16]);
/* Secure Connections callbacks (flip_ble_lesc): keypair from
 * a caller-drawn private scalar, ECDH shared X, and the
 * f4/f5/f6 functions. All values wire order; addresses in
 * 7-octet form (type || wire address). Any NULL callback
 * disables SC honestly. */
typedef bool (*flip_ble_sc_keypair_fn)(void *ctx,
                                       const uint8_t priv[32],
                                       uint8_t pub[64]);
typedef bool (*flip_ble_sc_ecdh_fn)(void *ctx,
                                    const uint8_t priv[32],
                                    const uint8_t peer_pub[64],
                                    uint8_t dhkey[32]);
typedef bool (*flip_ble_sc_f4_fn)(void *ctx, const uint8_t u[32],
                                  const uint8_t v[32],
                                  const uint8_t x[16], uint8_t z,
                                  uint8_t out[16]);
typedef bool (*flip_ble_sc_f5_fn)(void *ctx, const uint8_t w[32],
                                  const uint8_t n1[16],
                                  const uint8_t n2[16],
                                  const uint8_t a1[7],
                                  const uint8_t a2[7],
                                  uint8_t mackey[16],
                                  uint8_t ltk[16]);
typedef bool (*flip_ble_sc_f6_fn)(void *ctx, const uint8_t mackey[16],
                                  const uint8_t n1[16],
                                  const uint8_t n2[16],
                                  const uint8_t r[16],
                                  const uint8_t iocap[3],
                                  const uint8_t a1[7],
                                  const uint8_t a2[7],
                                  uint8_t out[16]);
typedef struct {
    flip_ble_random_fn random;
    flip_ble_confirm_fn confirm;
    flip_ble_stk_fn stk;
    void *ctx;
    flip_ble_sc_keypair_fn sc_keypair;
    flip_ble_sc_ecdh_fn sc_ecdh;
    flip_ble_sc_f4_fn sc_f4;
    flip_ble_sc_f5_fn sc_f5;
    flip_ble_sc_f6_fn sc_f6;
} flip_ble_crypto_t;

/* Key material we can distribute after encryption when the
 * negotiated key-distribution bits ask for it. Pointers are
 * borrowed; NULL means "not available" and distribution of a
 * negotiated key then fails honestly instead of sending
 * invented bytes. */
typedef struct {
    const uint8_t *ltk;      /* 16 octets, EncKey bit */
    uint16_t ediv;
    const uint8_t *rand;     /* 8 octets, with the LTK */
    const uint8_t *irk;      /* 16 octets, IdKey bit */
    const flip_ble_addr_t *identity; /* with the IRK */
    const uint8_t *csrk;     /* 16 octets, SignKey bit */
} flip_ble_key_material_t;

/* SMP IO capabilities. */
enum {
    FLIP_BLE_IO_DISPLAY_ONLY = 0,
    FLIP_BLE_IO_DISPLAY_YES_NO = 1,
    FLIP_BLE_IO_KEYBOARD_ONLY = 2,
    FLIP_BLE_IO_NO_INPUT_NO_OUTPUT = 3,
    FLIP_BLE_IO_KEYBOARD_DISPLAY = 4
};
/* AuthReq bits. */
enum {
    FLIP_BLE_AUTH_BONDING_MASK = 0x03,
    FLIP_BLE_AUTH_MITM = 0x04,
    FLIP_BLE_AUTH_SC = 0x08,
    FLIP_BLE_AUTH_KEYPRESS = 0x10,
    FLIP_BLE_AUTH_CT2 = 0x20
};
/* Key distribution bits. */
enum {
    FLIP_BLE_KEYDIST_ENC = 0x01,
    FLIP_BLE_KEYDIST_ID = 0x02,
    FLIP_BLE_KEYDIST_SIGN = 0x04,
    FLIP_BLE_KEYDIST_LINK = 0x08
};
/* Pairing Failed reasons. */
enum {
    FLIP_BLE_SMP_FAIL_PASSKEY = 0x01,
    FLIP_BLE_SMP_FAIL_OOB_NOT_AVAILABLE = 0x02,
    FLIP_BLE_SMP_FAIL_AUTH_REQUIREMENTS = 0x03,
    FLIP_BLE_SMP_FAIL_CONFIRM_VALUE = 0x04,
    FLIP_BLE_SMP_FAIL_PAIRING_NOT_SUPPORTED = 0x05,
    FLIP_BLE_SMP_FAIL_ENCRYPTION_KEY_SIZE = 0x06,
    FLIP_BLE_SMP_FAIL_COMMAND_NOT_SUPPORTED = 0x07,
    FLIP_BLE_SMP_FAIL_UNSPECIFIED = 0x08,
    FLIP_BLE_SMP_FAIL_REPEATED_ATTEMPTS = 0x09,
    FLIP_BLE_SMP_FAIL_INVALID_PARAMETERS = 0x0A,
    FLIP_BLE_SMP_FAIL_DHKEY_CHECK = 0x0B,
    FLIP_BLE_SMP_FAIL_NUMERIC_COMPARISON = 0x0C
};

typedef struct {
    flip_ble_ll_tx_fn ll_tx;
    void *ll_tx_ctx;
    flip_ble_att_rx_fn att_rx;
    void *att_rx_ctx;
    flip_ble_event_fn event;
    void *event_ctx;
    flip_ble_conn_param_decide_fn conn_param_decide;
    void *conn_param_decide_ctx;
    flip_ble_crypto_t crypto;
    flip_ble_key_material_t keys;
    bool central;      /* role: false peripheral, true central */
    uint8_t io_cap;    /* FLIP_BLE_IO_* (default NoInputNoOutput
                          when config is zeroed: pass it explicitly,
                          0 means DisplayOnly) */
    bool bonding;      /* request bonding in AuthReq */
    bool mitm;         /* request MITM in AuthReq */
    bool secure_connections; /* opt in to LE SC (needs the SC
                                crypto callbacks + RNG) */
    bool require_sc;   /* refuse peers without LE SC */
    uint8_t max_enc_key_size; /* 0 -> 16; clamped to 7..16 */
    uint8_t initiator_key_dist; /* key-distribution wire fields
                                   sent in Pairing Request/Response:
                                   keys the initiator / responder
                                   will distribute when bonding */
    uint8_t responder_key_dist;
    uint16_t ll_payload_max; /* 0 -> 27; clamped to 27..251 */
} flip_ble_stack_config_t;

typedef struct {
    uint32_t ll_rx_pdus, ll_tx_pdus, ll_control_rx;
    uint32_t l2cap_rx_sdu, l2cap_tx_sdu, l2cap_fragments_tx;
    uint32_t l2cap_dropped;    /* bad CID/length/reassembly */
    uint32_t signaling_rx, signaling_rejects_sent;
    uint32_t smp_rx, smp_tx, pairing_failures;
    uint32_t malformed;
} flip_ble_stack_stats_t;

/* SMP states (exposed for inspection/tests). */
enum {
    FLIP_BLE_SMP_IDLE = 0,
    FLIP_BLE_SMP_WAIT_RESPONSE, /* central: request sent */
    FLIP_BLE_SMP_WAIT_CONFIRM,  /* peer confirm expected */
    FLIP_BLE_SMP_WAIT_RANDOM,   /* peer random expected */
    FLIP_BLE_SMP_WAIT_ENCRYPTION, /* STK/LTK ready, encrypting */
    FLIP_BLE_SMP_KEY_DISTRIBUTION,
    FLIP_BLE_SMP_DONE,
    FLIP_BLE_SMP_WAIT_PUBLIC_KEY, /* SC: peer public key */
    FLIP_BLE_SMP_WAIT_DHKEY_CHECK /* SC: peer DHKey check */
};

typedef struct {
    flip_ble_stack_config_t cfg;
    bool connected;
    bool have_local_addr, have_peer_addr;
    flip_ble_addr_t local_addr, peer_addr;
    flip_ble_conn_params_t conn_params;
    /* L2CAP reassembly (one bearer: fragments never interleave
     * on a single LL connection). */
    bool rx_active;
    uint16_t rx_cid, rx_total, rx_have;
    uint8_t rx_buf[FLIP_BLE_L2CAP_SDU_MAX];
    /* Signaling: one outstanding request of ours. */
    uint8_t sig_next_id;
    uint8_t sig_pending_id; /* 0 = none */
    /* SMP pairing state. */
    uint8_t smp_state;
    uint8_t preq[7], pres[7]; /* feature exchange PDUs */
    uint8_t peer_confirm[16], local_rand[16];
    uint8_t negotiated_key_size;
    bool negotiated_bonding;
    uint8_t peer_auth_req;
    bool peer_sc; /* peer asked for LE Secure Connections */
    bool sc_active; /* this pairing runs Secure Connections */
    uint8_t sc_priv[32], sc_pub[64], sc_peer_pub[64];
    uint8_t sc_dhkey[32], sc_mackey[16], sc_ltk[16];
    uint8_t sc_peer_random[16];
    bool sc_have_peer_random, sc_check_sent;
    uint32_t smp_elapsed_ms;
    /* Received key distribution (valid flags per key). */
    bool have_peer_ltk, have_peer_irk, have_peer_csrk;
    bool have_peer_central_id;
    uint8_t peer_ltk[16], peer_irk[16], peer_csrk[16];
    uint16_t peer_ediv;
    uint8_t peer_rand[8];
    flip_ble_addr_t peer_identity;
    bool have_peer_identity;
    bool keys_sent; /* our key distribution already emitted */
    flip_ble_stack_stats_t stats;
} flip_ble_stack_t;

/* Initialise from cfg (copied; NULL cfg = all defaults, TX
 * counted and dropped). Starts disconnected, SMP idle. */
void flip_ble_stack_init(flip_ble_stack_t *st,
                         const flip_ble_stack_config_t *cfg);
void flip_ble_stack_set_local_address(flip_ble_stack_t *st,
                                      const flip_ble_addr_t *addr);
/* Connection established (radio HAL / CONNECT_IND): records
 * the peer and parameters, resets L2CAP/SMP per-connection
 * state. Either address may be NULL when unknown, but SMP
 * pairing then refuses to run (c1 needs both addresses). */
void flip_ble_stack_connected(flip_ble_stack_t *st,
                              const flip_ble_addr_t *peer,
                              const flip_ble_conn_params_t *params);
void flip_ble_stack_disconnected(flip_ble_stack_t *st);

/* Feed one inbound LL data PDU (header + payload, as received
 * after de-whitening/CRC in the HAL). L2CAP fragments are
 * reassembled and dispatched by CID; LL control PDUs are
 * reported via event and otherwise left to the HAL. */
int flip_ble_stack_rx_ll_pdu(flip_ble_stack_t *st,
                             const uint8_t *pdu, uint16_t len);

/* Send one L2CAP SDU on a fixed CID, fragmented into LL data
 * PDUs of at most the configured LL payload. ATT is the usual
 * caller (flip_ble_stack_tx_att); signaling/SMP SDUs normally
 * go through their procedures below. */
int flip_ble_stack_tx_l2cap(flip_ble_stack_t *st, uint16_t cid,
                            const uint8_t *sdu, uint16_t len);
int flip_ble_stack_tx_att(flip_ble_stack_t *st, const uint8_t *pdu,
                          uint16_t len);

/* Ask the peer (peripheral -> central in practice) for new
 * connection parameters. The answer arrives as
 * FLIP_BLE_EV_CONN_PARAM_RESULT. One request at a time. */
int flip_ble_stack_request_conn_params(
    flip_ble_stack_t *st, const flip_ble_conn_param_range_t *range);

/* SMP: central starts pairing; peripheral asks for security
 * (the central then starts pairing, or not). */
int flip_ble_stack_start_pairing(flip_ble_stack_t *st);
int flip_ble_stack_send_security_request(flip_ble_stack_t *st);
/* The HAL reports LL encryption state after pairing: on
 * success this runs key distribution for the negotiated bits
 * (sending our keys when material was supplied, then
 * expecting the peer's); on failure pairing is abandoned. */
int flip_ble_stack_encryption_enabled(flip_ble_stack_t *st,
                                      bool encrypted,
                                      uint8_t key_size);
/* Advance the SMP procedure timer; pairing that stalls past
 * 30 s is abandoned with FLIP_BLE_EV_PAIRING_TIMEOUT. */
void flip_ble_stack_tick(flip_ble_stack_t *st, uint32_t elapsed_ms);
uint8_t flip_ble_stack_smp_state(const flip_ble_stack_t *st);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_BLE_STACK_H */
