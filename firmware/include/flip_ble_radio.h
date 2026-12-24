#ifndef FLIP_BLE_RADIO_H
#define FLIP_BLE_RADIO_H
/*
 * flip_ble_radio.h — BLE radio HAL interface, connection-event
 * scheduler and emulator loopback link.
 *
 * Original implementation from the public Bluetooth Low Energy
 * specification facts (Core Specification Vol. 6 Part B:
 * advertising, CONNECT_IND, connection events, channel
 * selection algorithm #1, SN/NESN/MD flow control, slave
 * latency, supervision timeout; Part E: LL encryption setup
 * and AES-CCM via flip_ble_crypto). No third-party stack code
 * was consulted.
 *
 * Layers, bottom up:
 *   - flip_ble_radio_hal_t: the seam a real radio driver
 *     implements — transmit one whole air packet (preamble,
 *     access address, whitened PDU+CRC) on a physical channel,
 *     and report received air packets. The loopback link below
 *     is one implementation (two endpoints wired through a
 *     modeled air interface); the AC791N implementation is a
 *     stub that returns FLIP_BLE_RADIO_ERR_UNVERIFIED for
 *     everything and never claims a packet was sent.
 *   - flip_ble_radio_endpoint_t: one connection endpoint
 *     (central or peripheral) owning the scheduler state:
 *     anchor/interval timing, channel hopping, TX queue with
 *     SN/NESN retransmission and MD, duplicate suppression,
 *     slave-latency skipping, supervision timeout, and the LL
 *     encryption-setup procedure (LL_ENC_REQ/RSP,
 *     LL_START_ENC_REQ/RSP) driving AES-CCM with per-direction
 *     packet counters (empty PDUs are not encrypted and do not
 *     advance the counter, per spec).
 *   - Glue to flip_ble_stack (LL/L2CAP/SMP) and, on the
 *     peripheral, flip_ble_gatt (ATT/GATT BLE-MIDI): stack TX
 *     PDUs queue into the scheduler, received PDUs feed the
 *     stack, ATT goes to the GATT server / central callback,
 *     SMP pairing completion starts LL encryption with the
 *     STK (central) or arms it (peripheral), and encryption
 *     coming up is reported back to the stack for key
 *     distribution.
 *   - LL control procedures executed by the endpoint:
 *     feature exchange (LL_FEATURE_REQ/RSP and peripheral-
 *     initiated LL_SLAVE_FEATURE_REQ), LL_VERSION_IND,
 *     LE ping (LL_PING_REQ/RSP), connection update and
 *     channel map update at a connection-event instant
 *     (LL_CONN_UPDATE_IND / LL_CHANNEL_MAP_IND, applied by
 *     both sides at the same event, latency skipping never
 *     skips an instant), LL_TERMINATE_IND with reason, and
 *     LL_UNKNOWN_RSP / LL_REJECT_EXT_IND for opcodes and
 *     procedures not supported (PHY, data length, ...).
 *   - Bonding glue: with a bond store (and optionally its
 *     bank journal) configured, key distribution results are
 *     persisted, local LTK/IRK/CSRK material is generated
 *     from the caller's RNG or reused from the stored bond,
 *     LL_ENC_REQ Rand/EDIV identify the stored LTK on
 *     reconnect, and a bonded central can re-encrypt without
 *     pairing. Secure Connections is opt-in at this layer
 *     (flip_ble_app enables it; see flip_ble_lesc.h).
 *   - Single-endpoint drive API (advertise_air / rx_connect /
 *     tx_next / rx_air / pump_pair): the seam the app/chip
 *     path (flip_ble_app) and a future AC791N baseband driver
 *     use, so the peripheral endpoint lives in the app, not
 *     only inside the loopback link. pump_pair exchanges air
 *     packets between two endpoints (host loopback peer).
 *   - flip_ble_radio_link_t: the emulator loopback — a
 *     central and a peripheral endpoint exchanging air packets
 *     through modeled channels with whitening/CRC, 150 us
 *     inter-frame spacing and 1 Mbit/s airtime accounting,
 *     plus drop/corrupt injection for retransmission tests.
 *
 * HONEST SCOPE: this proves the protocol and scheduling model
 * end to end in the emulator — advertising, connect, pairing
 * with real c1/s1, LL encryption with real AES-CCM, BLE-MIDI
 * CC/PC and editor notifications over ATT. It does NOT prove
 * the AC791N radio: RF timing, the baseband descriptor/column
 * interface, sleep-clock behaviour and on-air interoperability
 * remain UNVERIFIED (see emulator/docs/ble-radio.md). Nothing
 * here transmits on real hardware. Time is supplied by the
 * caller in microseconds (monotonic); the scheduler never
 * reads a clock itself, so emulator runs are deterministic.
 * No heap; all state lives in the caller's structs.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_ble_stack.h"
#include "flip_ble_gatt.h"
#include "flip_ble_crypto.h"
#include "flip_ble_bond.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    FLIP_BLE_RADIO_OK = 0,
    FLIP_BLE_RADIO_ERR_ARG = -1,
    FLIP_BLE_RADIO_ERR_STATE = -2,     /* wrong state/role */
    FLIP_BLE_RADIO_ERR_QUEUE_FULL = -3,
    FLIP_BLE_RADIO_ERR_TOO_LONG = -4,
    FLIP_BLE_RADIO_ERR_UNVERIFIED = -5, /* AC791N RF: no driver */
    FLIP_BLE_RADIO_ERR_NO_RNG = -6,     /* crypto needs entropy */
    FLIP_BLE_RADIO_ERR_MIC = -7         /* CCM authentication */
};

/* Air packet ceiling: preamble+AA+header+251 payload+CRC. */
#define FLIP_BLE_RADIO_AIR_MAX (1u + 4u + 2u + 251u + 3u)
/* TX queue depth per endpoint (PDUs, not bytes). */
#define FLIP_BLE_RADIO_TX_QUEUE 8u
/* Inter-frame spacing T_IFS, microseconds (1M PHY model). */
#define FLIP_BLE_RADIO_IFS_US 150u

/* ---- radio HAL seam ---- */
/* Transmit one whole air packet on physical channel 0..39.
 * The driver must copy the bytes before returning. Returns
 * FLIP_BLE_RADIO_OK only when the packet was really handed
 * to the radio; the AC791N stub never returns OK. */
typedef int (*flip_ble_radio_tx_air_fn)(void *ctx,
                                        uint8_t channel,
                                        const uint8_t *air,
                                        uint16_t len);
typedef struct {
    flip_ble_radio_tx_air_fn tx_air;
    void *ctx;
    /* Human-readable driver name for status screens/logs,
     * e.g. "loopback" or "ac791n-unverified". */
    const char *name;
} flip_ble_radio_hal_t;

/* The AC791N HAL: present so callers wire the real seam, but
 * every operation fails UNVERIFIED until a hardware-proven
 * baseband driver exists. Never fakes a transmission. */
const flip_ble_radio_hal_t *flip_ble_radio_ac791n_hal(void);

/* ---- endpoint ---- */

enum {
    FLIP_BLE_RADIO_IDLE = 0,       /* not advertising/connected */
    FLIP_BLE_RADIO_ADVERTISING,    /* peripheral, connectable */
    FLIP_BLE_RADIO_CONNECTED,      /* in connection events */
    FLIP_BLE_RADIO_DISCONNECTED    /* supervision/terminate */
};

enum {
    FLIP_BLE_ENC_OFF = 0,
    FLIP_BLE_ENC_SETUP,   /* ENC_REQ/RSP or START_ENC in flight */
    FLIP_BLE_ENC_ON       /* CCM active both directions */
};

typedef struct {
    uint32_t adv_tx, connect_rx, connect_tx;
    uint32_t events, events_skipped_latency;
    uint32_t air_tx, air_rx, air_dropped, air_corrupt;
    uint32_t pdu_tx, pdu_tx_retx, pdu_rx, pdu_rx_duplicate;
    uint32_t empty_tx, empty_rx;
    uint32_t crc_errors, mic_errors, queue_drops;
    uint32_t enc_setups, enc_failures;
    uint32_t supervision_timeouts;
    uint32_t ll_feature_exchanges, ll_pings, ll_conn_updates;
    uint32_t ll_channel_maps, ll_terminates, ll_unknown_rx;
    uint32_t ll_rejects_tx, ll_rejects_rx;
    uint32_t ll_length_exchanges, ll_phy_updates;
    uint32_t ll_phy_rejects, length_violations;
    uint32_t bonds_saved, bond_save_failures;
    uint64_t airtime_us; /* modeled 1 Mbit/s + IFS accounting */
} flip_ble_radio_stats_t;

typedef struct flip_ble_radio_endpoint flip_ble_radio_endpoint_t;

/* Central-side ATT sink (notifications/responses from the
 * peripheral). Peripheral ATT goes to its GATT server. */
typedef void (*flip_ble_radio_att_rx_fn)(void *ctx,
                                         const uint8_t *pdu,
                                         uint16_t len);

typedef struct {
    bool central;
    flip_ble_addr_t local_addr;
    /* Advertising payload (peripheral): AD structures, e.g.
     * from flip_ble_gatt_build_advertising. Borrowed. */
    const uint8_t *adv_data;
    uint8_t adv_len;
    /* LL payload ceiling for queued PDUs (0 -> 27). Encrypted
     * payloads additionally carry the 4-octet MIC inside this
     * ceiling, so plaintext fragments shrink accordingly. */
    uint16_t ll_payload_max;
    /* Real entropy for SKD/IV generation (16 octets per call;
     * only the first 12 are used per side). NULL refuses LL
     * encryption setup honestly. Same callback shape as the
     * stack's SMP RNG so one source serves both. */
    flip_ble_random_fn random;
    void *random_ctx;
    /* Optional observers (may be NULL). stack_event receives
     * every flip_ble_stack event after the radio glue has
     * acted on it; att_rx is central-only. */
    flip_ble_event_fn stack_event;
    void *stack_event_ctx;
    flip_ble_radio_att_rx_fn att_rx;
    void *att_rx_ctx;
    /* Peripheral GATT server (borrowed, may be NULL for a
     * stack-only peripheral; ATT then goes to att_rx). */
    flip_ble_gatt_t *gatt;
    /* SMP bonding/key distribution, passed to the stack.
     * Default (zeroed) is no bonding and no key material:
     * pairing then ends at LL encryption, honestly, instead
     * of distributing invented keys. */
    bool bonding;
    flip_ble_key_material_t keys;
    /* LE Secure Connections opt-in at this layer (zeroed
     * config = off; flip_ble_app enables it) and SC-only
     * requirement. See flip_ble_lesc.h. */
    bool secure_connections;
    bool require_sc;
    /* Bonding persistence: store is borrowed; when bond_bank
     * is also set, every bond update is journaled to slot
     * 124. NULL store = pairing ends at encryption, as
     * before. Local key material is generated/reused only
     * when bonding is on and cfg.keys supplies none. */
    flip_ble_bond_store_t *bond_store;
    flip_bank_t *bond_bank;
    /* LL identity: VersNr (0 -> 9, BT 5.0), company ID
     * (0 -> 0xFFFF, internal use), subversion. features
     * overrides the default feature set when non-NULL. */
    uint8_t ll_version;
    uint16_t company_id;
    uint16_t subversion;
    const uint8_t *features;
} flip_ble_radio_config_t;

typedef struct {
    uint16_t len;         /* header + payload, plaintext */
    bool encrypt;         /* CCM-protect this PDU */
    bool counter_set;     /* packet counter assigned */
    bool terminate;       /* LL_TERMINATE_IND: disconnect on ack */
    uint64_t counter;     /* CCM packet counter (encrypt) */
    uint8_t data[2u + FLIP_BLE_LL_PAYLOAD_MAX];
} flip_ble_radio_tx_slot_t;

struct flip_ble_radio_endpoint {
    flip_ble_radio_config_t cfg;
    flip_ble_stack_t stack;
    uint8_t state;        /* FLIP_BLE_RADIO_* */
    /* Connection parameters from CONNECT_IND. */
    flip_ble_ll_data_t ll;
    flip_ble_addr_t peer_addr;
    uint64_t anchor_us;        /* next connection event */
    uint64_t event_index;      /* events since connect */
    uint8_t unmapped_channel;  /* CSA#1 state */
    uint8_t channel;           /* channel of current/last event */
    uint16_t latency_skipped;  /* consecutive skipped events */
    uint64_t last_rx_us;       /* last valid peer PDU */
    /* Flow control. */
    bool tx_sn;           /* SN of next new TX PDU */
    bool rx_nesn;         /* NESN we advertise (next expected) */
    bool have_rx;         /* at least one peer PDU seen */
    flip_ble_radio_tx_slot_t txq[FLIP_BLE_RADIO_TX_QUEUE];
    uint8_t txq_head, txq_count;
    /* Encryption. */
    uint8_t enc_state;    /* FLIP_BLE_ENC_* */
    bool have_ltk;
    uint8_t ltk[16];      /* wire order, truncated to key size */
    uint8_t enc_key_size;
    uint8_t sk[16];       /* session key, wire order */
    uint8_t iv[8];        /* wire order */
    uint8_t skd_central[8], skd_peripheral[8];
    uint8_t iv_central[4], iv_peripheral[4];
    uint64_t tx_counter, rx_counter;
    uint8_t enc_phase;    /* LL encryption-setup sub-state */
    uint64_t enc_setup_start_us; /* for the procedure timeout */
    bool enc_rx_active;   /* decrypt non-empty RX PDUs */
    bool tx_pending_ack;  /* current TX PDU sent, unacked */
    bool tx_pending_empty; /* ...and it was an empty PDU */
    /* LL control procedure state. */
    uint8_t local_features[8], peer_features[8];
    bool have_peer_features, feature_pending;
    uint64_t feature_start_us;
    bool version_sent, have_peer_version;
    uint8_t peer_version;
    uint16_t peer_company_id, peer_subversion;
    bool ping_pending;
    uint64_t ping_start_event;
    bool conn_update_pending;
    flip_ble_conn_params_t pending_params;
    uint64_t conn_update_instant; /* event_index to apply at */
    bool channel_map_pending;
    uint8_t pending_channel_map[5];
    uint64_t channel_map_instant;
    bool terminate_pending; /* sent, awaiting ack */
    bool terminate_acked;
    bool terminate_rx;      /* received, disconnect after ack */
    uint8_t terminate_reason;
    /* Data length / PHY (block G). Effective octets start
     * at 27/27; cfg.ll_payload_max is the supported ceiling
     * advertised in LL_LENGTH_REQ/RSP. PHY values are LL
     * PHY codes (1 = LE 1M, the only one ever active). */
    uint16_t eff_tx_octets, eff_rx_octets;
    uint16_t eff_tx_time_us, eff_rx_time_us;
    bool length_pending;
    uint8_t phy_tx, phy_rx;
    bool phy_pending;       /* PHY_REQ sent, awaiting RSP */
    bool phy_update_pending;
    uint64_t phy_update_instant;
    uint8_t phy_next_tx, phy_next_rx;
    /* Generated/reused local key material (bonding). */
    uint8_t local_ltk[16], local_rand[8], local_irk[16];
    uint8_t local_csrk[16];
    uint16_t local_ediv;
    flip_ble_addr_t local_identity;
    bool generated_keys;
    uint8_t bond_scratch[FLIP_BLE_BOND_RECORD_SIZE];
    flip_ble_radio_stats_t stats;
};

/* Initialise an endpoint and its embedded stack (real c1/s1
 * crypto wired in; SMP RNG = cfg.random). Starts idle. */
void flip_ble_radio_init(flip_ble_radio_endpoint_t *ep,
                         const flip_ble_radio_config_t *cfg);

/* Peripheral: start connectable advertising (ADV_IND on
 * 37/38/39 when the link runs advertising events). */
int flip_ble_radio_start_advertising(flip_ble_radio_endpoint_t *ep);
void flip_ble_radio_stop(flip_ble_radio_endpoint_t *ep);

/* Queue one LL data/control PDU (header + payload, SN/NESN/MD
 * bits are overwritten by the scheduler). This is also the
 * stack's ll_tx sink. Returns OK or a negative error; a full
 * queue drops honestly and counts queue_drops. */
int flip_ble_radio_queue_pdu(flip_ble_radio_endpoint_t *ep,
                             const uint8_t *pdu, uint16_t len);

/* Central: start LL encryption with an LTK/STK (wire order)
 * and negotiated key size 7..16. Sends LL_ENC_REQ at the next
 * connection event; completion is observable via
 * flip_ble_radio_encrypted() and the stack encryption report.
 * Peripheral: arm the key so an incoming LL_ENC_REQ can be
 * answered (SMP pairing completion does this automatically). */
int flip_ble_radio_start_encryption(flip_ble_radio_endpoint_t *ep,
                                    const uint8_t ltk[16],
                                    uint8_t key_size);
int flip_ble_radio_arm_encryption(flip_ble_radio_endpoint_t *ep,
                                  const uint8_t ltk[16],
                                  uint8_t key_size);
bool flip_ble_radio_encrypted(const flip_ble_radio_endpoint_t *ep);

/* Central: start LL encryption identifying a stored bond:
 * ediv/rand go into LL_ENC_REQ (legacy bonding); all-zero
 * is the STK/SC form flip_ble_radio_start_encryption uses. */
int flip_ble_radio_start_encryption_bonded(
    flip_ble_radio_endpoint_t *ep, const uint8_t ltk[16],
    uint8_t key_size, uint16_t ediv, const uint8_t rand[8]);
/* Central: re-encrypt from the bond store by peer identity
 * (peer LTK + EDIV/Rand, or the SC LTK). ERR_STATE when no
 * usable bond exists — pairing is then required, honestly. */
int flip_ble_radio_reencrypt_bonded(flip_ble_radio_endpoint_t *ep);

/* ---- LL control procedures ----
 * All queue one LL control PDU for the next connection
 * events and complete asynchronously; outcomes arrive as
 * FLIP_BLE_EV_LL_* stack events and in endpoint state/stats.
 * Encrypted automatically when the link is encrypted. */
int flip_ble_radio_exchange_features(flip_ble_radio_endpoint_t *ep);
int flip_ble_radio_send_version(flip_ble_radio_endpoint_t *ep);
int flip_ble_radio_ping(flip_ble_radio_endpoint_t *ep);
/* Central only: apply new parameters / channel map at the
 * connection event instant_offset events from the last run
 * event (0 -> 6; minimum 2 so the PDU is acked first). Both
 * sides switch at that event; invalid values are refused
 * locally and rejected on the wire by the peer. */
int flip_ble_radio_update_conn_params(
    flip_ble_radio_endpoint_t *ep,
    const flip_ble_conn_params_t *params, uint16_t instant_offset);
int flip_ble_radio_update_channel_map(
    flip_ble_radio_endpoint_t *ep, const uint8_t channel_map[5],
    uint16_t instant_offset);
/* Queue LL_TERMINATE_IND with an HCI reason (e.g. 0x13
 * remote user terminated, 0x16 local host); the link
 * disconnects once the peer acks it. */
int flip_ble_radio_terminate(flip_ble_radio_endpoint_t *ep,
                             uint8_t reason);
/* Data-length exchange: queue LL_LENGTH_REQ advertising our
 * supported ceiling (cfg.ll_payload_max, clamped 27..251).
 * Completion (either direction) applies effective
 * maxTx = min(ours, peer maxRx), maxRx = min(ours, peer
 * maxTx), retunes stack fragmentation, and emits
 * FLIP_BLE_EV_LL_LENGTH. One exchange at a time. */
int flip_ble_radio_request_data_length(
    flip_ble_radio_endpoint_t *ep);
/* PHY update procedure, LE 1M only: tx/rx are PHY masks
 * (bit0 1M, bit1 2M, bit2 Coded). A mask asking for 2M or
 * Coded returns FLIP_BLE_RADIO_ERR_UNVERIFIED and queues
 * nothing — no RF here can do those PHYs. 1M queues
 * LL_PHY_REQ; the central then sends LL_PHY_UPDATE_IND
 * (1M/1M) applied at its instant by both sides. A peer
 * update to 2M/Coded is rejected on the wire (0x1A). */
#define FLIP_BLE_PHY_MASK_1M 0x01u
#define FLIP_BLE_PHY_MASK_2M 0x02u
#define FLIP_BLE_PHY_MASK_CODED 0x04u
#define FLIP_BLE_PHY_1M 1u
int flip_ble_radio_request_phy(flip_ble_radio_endpoint_t *ep,
                               uint8_t tx_phys_mask,
                               uint8_t rx_phys_mask);

/* Channel selection algorithm #1 step: given the previous
 * unmapped channel, hop and channel map, return the next
 * data channel and store the new unmapped channel. Pure
 * function, exposed for tests and the emulator model. */
uint8_t flip_ble_radio_next_channel(uint8_t *unmapped,
                                    uint8_t hop,
                                    const uint8_t channel_map[5]);

/* Channel selection algorithm #2 (pure): prn_e from the
 * access-address channel identifier and the 16-bit event
 * counter (PERM = bit-reverse each octet, MAM =
 * (17*x + channelIdentifier) mod 2^16, three rounds, XOR
 * channelIdentifier at both ends), unmapped = prn_e % 37,
 * remapped via floor(used * prn_e / 65536) into the used
 * list when the unmapped channel is unused. Pinned to the
 * Core Specification sample (AA 0x8E89BED6, full map:
 * events 0..3 -> channels 25, 20, 6, 21). */
uint16_t flip_ble_radio_csa2_prn(uint32_t access_address,
                                 uint16_t event_counter);
uint8_t flip_ble_radio_csa2_channel(uint32_t access_address,
                                    uint16_t event_counter,
                                    const uint8_t channel_map[5]);

/* ---- single-endpoint drive API (app/chip seam) ----
 * The loopback link below owns both endpoints; the app path
 * owns one peripheral and drives it through these calls and
 * a radio HAL. On the AC791N HAL every transmission returns
 * ERR_UNVERIFIED and no state claims otherwise. */

/* Peripheral: build ADV_IND (ChSel set: CSA#2 supported)
 * and transmit it on channel 37..39 through hal. Returns
 * the HAL result; adv_tx counts only real transmissions. */
int flip_ble_radio_endpoint_advertise_air(
    flip_ble_radio_endpoint_t *ep,
    const flip_ble_radio_hal_t *hal, uint8_t channel);
/* Peripheral: feed a received CONNECT_IND air packet.
 * Connects (stack/GATT hooks, anchor after transmit window)
 * only when addressed to this endpoint while advertising. */
int flip_ble_radio_endpoint_rx_connect(
    flip_ble_radio_endpoint_t *ep, uint8_t channel,
    const uint8_t *air, uint16_t air_len, uint64_t now_us);
/* Mark an endpoint connected with negotiated LL parameters
 * (central side after sending CONNECT_IND, or a driver that
 * parsed it). anchor_us is the first connection event. */
void flip_ble_radio_endpoint_connected(
    flip_ble_radio_endpoint_t *ep, const flip_ble_addr_t *peer,
    const flip_ble_ll_data_t *ll, uint64_t anchor_us,
    uint64_t now_us);
/* Build the CONNECT_IND air packet a central sends to peer
 * (ChSel from ll->ch_sel). Returns air length or <0. */
int flip_ble_radio_build_connect_air(
    const flip_ble_radio_endpoint_t *central,
    const flip_ble_addr_t *peer, const flip_ble_ll_data_t *ll,
    uint8_t channel, uint8_t *air, uint16_t cap);
/* Transmit this endpoint's next PDU (queue head or empty)
 * for the current connection event through hal, beginning
 * the event (instants, channel, supervision) when its
 * anchor is due. *sent (may be NULL) reports a real HAL
 * transmission; a HAL refusal rolls the pending-ack state
 * back so nothing is silently lost or double-counted.
 * Peripheral slave-latency skipping reports sent=false. */
int flip_ble_radio_endpoint_tx_next(
    flip_ble_radio_endpoint_t *ep,
    const flip_ble_radio_hal_t *hal, uint64_t now_us,
    bool *sent);
/* Feed one received air packet on channel. True when a
 * valid peer PDU was processed (CRC/MIC ok, duplicates
 * acked but not redelivered). */
bool flip_ble_radio_endpoint_rx_air(
    flip_ble_radio_endpoint_t *ep, uint8_t channel,
    const uint8_t *air, uint16_t air_len, uint64_t now_us);
/* Host loopback pump: run every connection event of the
 * pair whose anchor is <= now_us, exchanging air packets
 * central-first with MD continuation, latency skipping and
 * supervision (same model as the link). Either endpoint may
 * be the app-owned peripheral. Returns events run or <0. */
int flip_ble_radio_pump_pair(flip_ble_radio_endpoint_t *central,
                             flip_ble_radio_endpoint_t *peripheral,
                             uint64_t now_us);
/* Pump until both queues/procedures settle or max_events. */
int flip_ble_radio_pump_pair_settle(
    flip_ble_radio_endpoint_t *central,
    flip_ble_radio_endpoint_t *peripheral, uint32_t max_events);

/* ---- loopback link (emulator air interface) ---- */

typedef struct {
    flip_ble_radio_endpoint_t central;
    flip_ble_radio_endpoint_t peripheral;
    uint64_t now_us;
    /* Fault injection: drop/corrupt the next N air packets
     * (either direction). Corruption flips one PDU bit so the
     * receiver's CRC rejects it. */
    uint32_t drop_next, corrupt_next;
    /* Drop only peripheral->central packets (ack loss, so the
     * central retransmits and duplicate suppression is what
     * saves the payload), and tamper only the MIC-protected
     * payload while repairing the CRC (so CCM, not CRC, is
     * what rejects it). */
    uint32_t drop_next_peripheral, mic_tamper_next;
    uint32_t adv_events, connect_events;
    /* Air/PDU scratch, kept off the stack (512 B budget):
     * one transmission at a time through the modeled medium. */
    uint8_t scratch_air[FLIP_BLE_RADIO_AIR_MAX];
    uint8_t scratch_pdu[2u + FLIP_BLE_LL_PAYLOAD_MAX];
} flip_ble_radio_link_t;

void flip_ble_radio_link_init(flip_ble_radio_link_t *link,
                              const flip_ble_radio_config_t *central_cfg,
                              const flip_ble_radio_config_t *peripheral_cfg);

/* Run one advertising event: peripheral transmits ADV_IND on
 * 37, 38, 39 through the modeled air; returns the number of
 * packets the central could hear (3 when advertising). */
int flip_ble_radio_link_advertise(flip_ble_radio_link_t *link);

/* Central connects to the advertising peripheral with the
 * given LL parameters (access address, CRC init, window,
 * interval/latency/timeout, channel map, hop, SCA). Builds
 * and delivers a real CONNECT_IND air packet; on success both
 * endpoints are connected, the stack/GATT connection hooks
 * have run, and the first anchor is scheduled after the
 * transmit window. now_us is the CONNECT_IND transmit time. */
int flip_ble_radio_link_connect(flip_ble_radio_link_t *link,
                                const flip_ble_ll_data_t *ll,
                                uint64_t now_us);

/* Run every connection event whose anchor is <= now_us
 * (bounded, so a huge time jump cannot spin forever; events
 * past the bound are counted as skipped by supervision).
 * Returns the number of events run, or a negative error when
 * not connected. Each event: central transmits first,
 * peripheral answers after IFS, alternating while either
 * side sets MD, with SN/NESN retransmission, latency
 * skipping and supervision timeout applied. */
int flip_ble_radio_link_tick(flip_ble_radio_link_t *link,
                             uint64_t now_us);

/* Convenience: advance modeled time by delta_us and tick. */
int flip_ble_radio_link_advance(flip_ble_radio_link_t *link,
                                uint64_t delta_us);

/* Run events until both TX queues are empty and no procedure
 * is in flight, or max_events is hit. Returns events run.
 * This is the deterministic "let the link settle" primitive
 * tests and the host emulator use. */
int flip_ble_radio_link_settle(flip_ble_radio_link_t *link,
                               uint32_t max_events);

void flip_ble_radio_link_disconnect(flip_ble_radio_link_t *link);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_BLE_RADIO_H */
