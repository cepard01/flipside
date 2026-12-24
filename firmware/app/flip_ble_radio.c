/*
 * flip_ble_radio.c — BLE radio HAL seam, connection-event
 * scheduler and emulator loopback link. See flip_ble_radio.h
 * for provenance and honest scope: protocol/scheduling model
 * proven in the emulator, AC791N RF UNVERIFIED, nothing here
 * transmits on real hardware.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_radio.h"
#include "flip_ble_lesc.h"
#include <string.h>

/* LL encryption-setup sub-states (enc_phase). */
enum {
    ENC_PHASE_NONE = 0,
    ENC_PHASE_WAIT_ENC_RSP,      /* central */
    ENC_PHASE_WAIT_START_REQ,    /* peripheral */
    ENC_PHASE_WAIT_START_RSP,    /* central */
    ENC_PHASE_DONE
};

/* ---- AC791N HAL stub: honest UNVERIFIED ---- */

static int ac791n_tx_air(void *ctx, uint8_t channel,
                         const uint8_t *air, uint16_t len)
{
    (void)ctx; (void)channel; (void)air; (void)len;
    /* No hardware-proven baseband driver exists yet (see
     * emulator/docs/ble-radio.md). Refuse rather than claim
     * a transmission that never happened. */
    return FLIP_BLE_RADIO_ERR_UNVERIFIED;
}

const flip_ble_radio_hal_t *flip_ble_radio_ac791n_hal(void)
{
    static const flip_ble_radio_hal_t hal = {
        ac791n_tx_air, NULL, "ac791n-unverified"
    };
    return &hal;
}

/* ---- channel selection algorithm #1 ---- */

uint8_t flip_ble_radio_next_channel(uint8_t *unmapped,
                                    uint8_t hop,
                                    const uint8_t channel_map[5])
{
    uint8_t next = (uint8_t)(((unsigned)*unmapped + hop) % 37u);
    *unmapped = next;
    if ((channel_map[next >> 3] & (uint8_t)(1u << (next & 7u)))
        != 0u)
        return next;
    /* Remap: index into the used-channel list. */
    uint8_t used = flip_ble_channel_map_count(channel_map);
    if (used == 0u)
        return next; /* invalid map; caller validates earlier */
    uint8_t index = (uint8_t)(next % used);
    for (uint8_t ch = 0; ch < 37u; ch++) {
        if ((channel_map[ch >> 3]
             & (uint8_t)(1u << (ch & 7u))) == 0u)
            continue;
        if (index == 0u)
            return ch;
        index--;
    }
    return next; /* unreachable with a non-empty map */
}

/* ---- channel selection algorithm #2 ---- */

static uint16_t csa2_perm(uint16_t x)
{
    /* Bit-reverse each octet separately. */
    uint16_t out = 0;
    for (int i = 0; i < 8; i++) {
        if ((x & (uint16_t)(1u << i)) != 0u)
            out = (uint16_t)(out | (uint16_t)(1u << (7 - i)));
        if ((x & (uint16_t)(1u << (8 + i))) != 0u)
            out = (uint16_t)(out | (uint16_t)(1u << (15 - i)));
    }
    return out;
}

uint16_t flip_ble_radio_csa2_prn(uint32_t access_address,
                                 uint16_t event_counter)
{
    uint16_t ci = (uint16_t)((access_address >> 16)
                             ^ (access_address & 0xFFFFu));
    uint16_t prn = (uint16_t)(event_counter ^ ci);
    for (int i = 0; i < 3; i++) {
        prn = csa2_perm(prn);
        /* MAM: (17 * x + channelIdentifier) mod 2^16. */
        prn = (uint16_t)(17u * (uint32_t)prn + ci);
    }
    return (uint16_t)(prn ^ ci);
}

uint8_t flip_ble_radio_csa2_channel(uint32_t access_address,
                                    uint16_t event_counter,
                                    const uint8_t channel_map[5])
{
    uint16_t prn = flip_ble_radio_csa2_prn(access_address,
                                           event_counter);
    uint8_t unmapped = (uint8_t)(prn % 37u);
    if ((channel_map[unmapped >> 3]
         & (uint8_t)(1u << (unmapped & 7u))) != 0u)
        return unmapped;
    uint8_t used = flip_ble_channel_map_count(channel_map);
    if (used == 0u)
        return unmapped; /* invalid map; caller validates */
    uint8_t index = (uint8_t)(((uint32_t)used * prn) >> 16);
    for (uint8_t ch = 0; ch < 37u; ch++) {
        if ((channel_map[ch >> 3]
             & (uint8_t)(1u << (ch & 7u))) == 0u)
            continue;
        if (index == 0u)
            return ch;
        index--;
    }
    return unmapped; /* unreachable with a non-empty map */
}

/* ---- endpoint glue callbacks ---- */

static void ep_ll_tx(void *ctx, const uint8_t *pdu, uint16_t len)
{
    (void)flip_ble_radio_queue_pdu(ctx, pdu, len);
}

static void ep_att_rx(void *ctx, const uint8_t *pdu, uint16_t len)
{
    flip_ble_radio_endpoint_t *ep = ctx;
    if (!ep->cfg.central && ep->cfg.gatt != NULL) {
        (void)flip_ble_gatt_rx_pdu(ep->cfg.gatt, pdu, len);
    } else if (ep->cfg.att_rx != NULL) {
        ep->cfg.att_rx(ep->cfg.att_rx_ctx, pdu, len);
    }
}

static void ep_gatt_tx(void *ctx, const uint8_t *pdu, uint16_t len)
{
    flip_ble_radio_endpoint_t *ep = ctx;
    (void)flip_ble_stack_tx_att(&ep->stack, pdu, len);
}

static void ep_emit(flip_ble_radio_endpoint_t *ep,
                    flip_ble_event_t *ev)
{
    if (ep->cfg.stack_event != NULL)
        ep->cfg.stack_event(ep->cfg.stack_event_ctx, ev);
}

static void ep_bond_save(flip_ble_radio_endpoint_t *ep)
{
    if (ep->cfg.bond_store == NULL || ep->cfg.bond_bank == NULL)
        return;
    if (flip_ble_bond_save(ep->cfg.bond_store, ep->cfg.bond_bank,
                           ep->bond_scratch) == 0)
        ep->stats.bonds_saved++;
    else
        ep->stats.bond_save_failures++;
}

/* Capture the current pairing's keys into the bond store
 * (merge-upsert) and journal them. sc_ltk is non-NULL only
 * on Secure Connections pairing completion. Partial key
 * distribution merges, so calling this on every
 * KEYS_RECEIVED is safe. */
static void ep_bond_capture(flip_ble_radio_endpoint_t *ep,
                            const uint8_t *sc_ltk)
{
    if (ep->cfg.bond_store == NULL || !ep->stack.negotiated_bonding)
        return;
    flip_ble_bond_entry_t entry;
    memset(&entry, 0, sizeof(entry));
    entry.identity = ep->stack.have_peer_identity
        ? ep->stack.peer_identity : ep->peer_addr;
    entry.enc_key_size = ep->stack.negotiated_key_size;
    if (ep->stack.sc_active)
        entry.flags |= FLIP_BLE_BOND_SC;
    if (sc_ltk != NULL) {
        memcpy(entry.ltk, sc_ltk, 16);
        entry.flags |= FLIP_BLE_BOND_HAS_LTK;
    } else if (!ep->cfg.central && ep->generated_keys
               && !ep->stack.sc_active) {
        memcpy(entry.ltk, ep->local_ltk, 16);
        entry.ediv = ep->local_ediv;
        memcpy(entry.rand, ep->local_rand, 8);
        entry.flags |= FLIP_BLE_BOND_HAS_LTK;
    } else if (!ep->cfg.central && !ep->stack.sc_active
               && ep->cfg.keys.ltk != NULL
               && ep->cfg.keys.rand != NULL) {
        memcpy(entry.ltk, ep->cfg.keys.ltk, 16);
        entry.ediv = ep->cfg.keys.ediv;
        memcpy(entry.rand, ep->cfg.keys.rand, 8);
        entry.flags |= FLIP_BLE_BOND_HAS_LTK;
    }
    if (ep->stack.have_peer_ltk
        && ep->stack.have_peer_central_id) {
        memcpy(entry.peer_ltk, ep->stack.peer_ltk, 16);
        entry.peer_ediv = ep->stack.peer_ediv;
        memcpy(entry.peer_rand, ep->stack.peer_rand, 8);
        entry.flags |= FLIP_BLE_BOND_HAS_PEER_LTK;
    }
    if (ep->stack.have_peer_irk) {
        memcpy(entry.peer_irk, ep->stack.peer_irk, 16);
        entry.flags |= FLIP_BLE_BOND_HAS_IRK;
    }
    if (ep->stack.have_peer_csrk) {
        memcpy(entry.peer_csrk, ep->stack.peer_csrk, 16);
        entry.flags |= FLIP_BLE_BOND_HAS_CSRK;
    }
    if (ep->generated_keys) {
        memcpy(entry.local_csrk, ep->local_csrk, 16);
        entry.flags |= FLIP_BLE_BOND_HAS_LOCAL_CSRK;
    }
    (void)flip_ble_bond_upsert(ep->cfg.bond_store, &entry);
    ep_bond_save(ep);
}

static bool ep_draw16(flip_ble_radio_endpoint_t *ep,
                      uint8_t out[16])
{
    return ep->cfg.random != NULL
        && ep->cfg.random(ep->cfg.random_ctx, out);
}

/* Bonding key material for this connection: reuse the stored
 * bond's local LTK/CSRK and the device IRK, generate what is
 * missing from the caller's RNG. Explicit cfg.keys always
 * wins; no RNG leaves distribution to fail honestly. */
static void ep_prepare_key_material(flip_ble_radio_endpoint_t *ep)
{
    ep->generated_keys = false;
    if (!ep->cfg.bonding || ep->cfg.keys.ltk != NULL
        || ep->cfg.keys.irk != NULL)
        return;
    flip_ble_bond_entry_t *bond = NULL;
    if (ep->cfg.bond_store != NULL) {
        bond = flip_ble_bond_find(ep->cfg.bond_store,
                                  &ep->peer_addr);
        if (bond == NULL)
            bond = flip_ble_bond_resolve_rpa(ep->cfg.bond_store,
                                             &ep->peer_addr);
    }
    uint8_t draw[16];
    if (ep->cfg.bond_store != NULL
        && ep->cfg.bond_store->have_local_irk) {
        memcpy(ep->local_irk, ep->cfg.bond_store->local_irk, 16);
    } else if (ep_draw16(ep, ep->local_irk)) {
        if (ep->cfg.bond_store != NULL) {
            memcpy(ep->cfg.bond_store->local_irk, ep->local_irk,
                   16);
            ep->cfg.bond_store->have_local_irk = true;
            ep->cfg.bond_store->local_identity
                = ep->cfg.local_addr;
        }
    } else {
        return;
    }
    if (bond != NULL
        && (bond->flags & FLIP_BLE_BOND_HAS_LTK) != 0u
        && (bond->flags & FLIP_BLE_BOND_SC) == 0u) {
        memcpy(ep->local_ltk, bond->ltk, 16);
        ep->local_ediv = bond->ediv;
        memcpy(ep->local_rand, bond->rand, 8);
    } else if (ep_draw16(ep, ep->local_ltk)
               && ep_draw16(ep, draw)) {
        memcpy(ep->local_rand, draw, 8);
        ep->local_ediv = (uint16_t)(draw[8] | (draw[9] << 8));
    } else {
        return;
    }
    if (bond != NULL
        && (bond->flags & FLIP_BLE_BOND_HAS_LOCAL_CSRK) != 0u)
        memcpy(ep->local_csrk, bond->local_csrk, 16);
    else if (!ep_draw16(ep, ep->local_csrk))
        return;
    ep->local_identity = ep->cfg.local_addr;
    ep->generated_keys = true;
    ep->stack.cfg.keys.ltk = ep->local_ltk;
    ep->stack.cfg.keys.ediv = ep->local_ediv;
    ep->stack.cfg.keys.rand = ep->local_rand;
    ep->stack.cfg.keys.irk = ep->local_irk;
    ep->stack.cfg.keys.identity = &ep->local_identity;
    ep->stack.cfg.keys.csrk = ep->local_csrk;
}

static void ep_stack_event(void *ctx, const flip_ble_event_t *ev)
{
    flip_ble_radio_endpoint_t *ep = ctx;
    if (ev->type == FLIP_BLE_EV_PAIRING_COMPLETE && ev->stk_valid) {
        /* The STK becomes the LL encryption key: central
         * starts the procedure, peripheral arms for ENC_REQ. */
        if (ep->cfg.central)
            (void)flip_ble_radio_start_encryption(
                ep, ev->stk, ev->enc_key_size);
        else
            (void)flip_ble_radio_arm_encryption(
                ep, ev->stk, ev->enc_key_size);
    }
    if (ev->type == FLIP_BLE_EV_PAIRING_COMPLETE
        && ev->secure_connections && ev->bonding)
        ep_bond_capture(ep, ev->stk);
    if (ev->type == FLIP_BLE_EV_KEYS_RECEIVED)
        ep_bond_capture(ep, NULL);
    ep_emit(ep, (flip_ble_event_t *)ev);
}

void flip_ble_radio_init(flip_ble_radio_endpoint_t *ep,
                         const flip_ble_radio_config_t *cfg)
{
    memset(ep, 0, sizeof(*ep));
    if (cfg != NULL)
        ep->cfg = *cfg;
    if (ep->cfg.ll_payload_max == 0u)
        ep->cfg.ll_payload_max = FLIP_BLE_LL_PAYLOAD_MIN;
    if (ep->cfg.ll_payload_max > FLIP_BLE_LL_PAYLOAD_MAX)
        ep->cfg.ll_payload_max = FLIP_BLE_LL_PAYLOAD_MAX;
    ep->state = FLIP_BLE_RADIO_IDLE;
    ep->enc_state = FLIP_BLE_ENC_OFF;

    flip_ble_stack_config_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.ll_tx = ep_ll_tx;
    scfg.ll_tx_ctx = ep;
    scfg.att_rx = ep_att_rx;
    scfg.att_rx_ctx = ep;
    scfg.event = ep_stack_event;
    scfg.event_ctx = ep;
    flip_ble_crypto_callbacks(ep->cfg.random, ep->cfg.random_ctx,
                              &scfg.crypto);
    scfg.keys = ep->cfg.keys;
    scfg.central = ep->cfg.central;
    scfg.io_cap = FLIP_BLE_IO_NO_INPUT_NO_OUTPUT;
    scfg.bonding = ep->cfg.bonding;
    scfg.secure_connections = ep->cfg.secure_connections;
    scfg.require_sc = ep->cfg.require_sc;
    if (ep->cfg.secure_connections)
        flip_ble_lesc_callbacks(&scfg.crypto);
    /* Responder distributes LTK/IRK/CSRK, initiator IRK/CSRK
     * (EncKey from the initiator is not used; in SC the LTK
     * is derived and the stack ignores the EncKey bit). */
    scfg.initiator_key_dist = FLIP_BLE_KEYDIST_ID
        | FLIP_BLE_KEYDIST_SIGN;
    scfg.responder_key_dist = FLIP_BLE_KEYDIST_ENC
        | FLIP_BLE_KEYDIST_ID | FLIP_BLE_KEYDIST_SIGN;
    /* Effective data length starts at the spec default
     * 27/27; cfg.ll_payload_max is only the supported
     * ceiling LL_LENGTH_REQ/RSP advertise. */
    ep->eff_tx_octets = FLIP_BLE_LL_PAYLOAD_MIN;
    ep->eff_rx_octets = FLIP_BLE_LL_PAYLOAD_MIN;
    ep->eff_tx_time_us = 328u;
    ep->eff_rx_time_us = 328u;
    ep->phy_tx = FLIP_BLE_PHY_1M;
    ep->phy_rx = FLIP_BLE_PHY_1M;
    scfg.ll_payload_max = FLIP_BLE_LL_PAYLOAD_MIN;
    if (ep->cfg.features != NULL)
        memcpy(ep->local_features, ep->cfg.features, 8);
    else
        /* LE Encryption, Extended Reject, Peripheral-initiated
         * Feature Exchange, LE Ping, Data Packet Length
         * Extension (byte 0); Channel Selection Algorithm #2
         * (byte 1 bit 6). 2M/Coded PHY, privacy and extended
         * advertising are NOT claimed: no such RF exists here. */
    {
        ep->local_features[0] = 0x3Du;
        ep->local_features[1] = 0x40u;
    }
    flip_ble_stack_init(&ep->stack, &scfg);
    flip_ble_stack_set_local_address(&ep->stack,
                                     &ep->cfg.local_addr);
    if (ep->cfg.gatt != NULL) {
        /* GATT TX sink must route through this endpoint's
         * stack; rebind it (name/MTU were set at gatt_init). */
        ep->cfg.gatt->tx = ep_gatt_tx;
        ep->cfg.gatt->tx_ctx = ep;
    }
}

int flip_ble_radio_start_advertising(flip_ble_radio_endpoint_t *ep)
{
    if (ep == NULL || ep->cfg.central)
        return FLIP_BLE_RADIO_ERR_STATE;
    if (ep->state == FLIP_BLE_RADIO_CONNECTED)
        return FLIP_BLE_RADIO_ERR_STATE;
    ep->state = FLIP_BLE_RADIO_ADVERTISING;
    return FLIP_BLE_RADIO_OK;
}

static void ep_disconnected(flip_ble_radio_endpoint_t *ep)
{
    ep->state = FLIP_BLE_RADIO_DISCONNECTED;
    ep->enc_state = FLIP_BLE_ENC_OFF;
    ep->enc_phase = ENC_PHASE_NONE;
    ep->enc_rx_active = false;
    ep->txq_count = 0;
    ep->tx_pending_ack = false;
    ep->feature_pending = false;
    ep->ping_pending = false;
    ep->conn_update_pending = false;
    ep->channel_map_pending = false;
    ep->terminate_pending = false;
    ep->terminate_acked = false;
    ep->terminate_rx = false;
    ep->length_pending = false;
    ep->phy_pending = false;
    ep->phy_update_pending = false;
    ep->have_ltk = false;
    flip_ble_stack_disconnected(&ep->stack);
    if (ep->cfg.gatt != NULL)
        flip_ble_gatt_disconnect(ep->cfg.gatt);
}

void flip_ble_radio_stop(flip_ble_radio_endpoint_t *ep)
{
    if (ep == NULL)
        return;
    if (ep->state == FLIP_BLE_RADIO_CONNECTED)
        ep_disconnected(ep);
    ep->state = FLIP_BLE_RADIO_IDLE;
}

/* ---- TX queue ---- */

static int queue_pdu_ex(flip_ble_radio_endpoint_t *ep,
                        const uint8_t *pdu, uint16_t len,
                        bool encrypt)
{
    if (ep == NULL || pdu == NULL || len < 2u)
        return FLIP_BLE_RADIO_ERR_ARG;
    uint16_t payload = (uint16_t)(len - 2u);
    /* Effective maxTxOctets is the wire ceiling (MIC inside
     * it). LL control PDUs are all <= 23 payload octets, so
     * procedures never trip the 27-octet starting ceiling. */
    if (payload > ep->eff_tx_octets
        || (encrypt && payload > 0u
            && (uint16_t)(payload + 4u) > ep->eff_tx_octets))
        return FLIP_BLE_RADIO_ERR_TOO_LONG;
    if (ep->txq_count >= FLIP_BLE_RADIO_TX_QUEUE) {
        ep->stats.queue_drops++;
        return FLIP_BLE_RADIO_ERR_QUEUE_FULL;
    }
    uint8_t slot = (uint8_t)((ep->txq_head + ep->txq_count)
                             % FLIP_BLE_RADIO_TX_QUEUE);
    flip_ble_radio_tx_slot_t *s = &ep->txq[slot];
    s->len = len;
    s->encrypt = encrypt && payload > 0u;
    s->counter_set = false;
    s->terminate = false;
    s->counter = 0;
    memcpy(s->data, pdu, len);
    /* Length octet is ours to set (payload, MIC excluded
     * until transmission adds it). */
    s->data[1] = (uint8_t)payload;
    ep->txq_count++;
    return FLIP_BLE_RADIO_OK;
}

int flip_ble_radio_queue_pdu(flip_ble_radio_endpoint_t *ep,
                             const uint8_t *pdu, uint16_t len)
{
    /* Data queued while encryption is setting up or on is
     * CCM-protected: it sits behind the setup PDUs in the
     * FIFO, so by transmission time the session key exists
     * and the peer expects ciphertext. LL control PDUs of
     * the setup procedure itself use queue_pdu_ex directly. */
    bool encrypt = ep != NULL && ep->enc_state != FLIP_BLE_ENC_OFF;
    return queue_pdu_ex(ep, pdu, len, encrypt);
}

static flip_ble_radio_tx_slot_t *tx_head(
    flip_ble_radio_endpoint_t *ep)
{
    return ep->txq_count > 0u ? &ep->txq[ep->txq_head] : NULL;
}

static void tx_pop(flip_ble_radio_endpoint_t *ep)
{
    if (ep->txq_count == 0u)
        return;
    if (ep->txq[ep->txq_head].terminate)
        ep->terminate_acked = true;
    ep->txq_head = (uint8_t)((ep->txq_head + 1u)
                             % FLIP_BLE_RADIO_TX_QUEUE);
    ep->txq_count--;
}

/* ---- LL encryption setup ---- */

static bool ep_random12(flip_ble_radio_endpoint_t *ep,
                        uint8_t out[12])
{
    if (ep->cfg.random == NULL)
        return false;
    uint8_t buf[16];
    if (!ep->cfg.random(ep->cfg.random_ctx, buf))
        return false;
    memcpy(out, buf, 12);
    return true;
}

static void ep_derive_session_key(flip_ble_radio_endpoint_t *ep)
{
    flip_ble_session_key(ep->ltk, ep->skd_central,
                         ep->skd_peripheral, ep->sk);
    memcpy(ep->iv, ep->iv_central, 4);
    memcpy(ep->iv + 4, ep->iv_peripheral, 4);
    ep->tx_counter = 0;
    ep->rx_counter = 0;
}

/* Stack fragmentation follows the effective maxTxOctets,
 * leaving room for the MIC once encryption is on/coming. */
static void ep_sync_fragmentation(flip_ble_radio_endpoint_t *ep)
{
    uint16_t plain = ep->eff_tx_octets;
    if (ep->enc_state != FLIP_BLE_ENC_OFF && plain > 4u)
        plain = (uint16_t)(plain - 4u);
    ep->stack.cfg.ll_payload_max = plain;
}

static void ep_encryption_on(flip_ble_radio_endpoint_t *ep)
{
    ep->enc_state = FLIP_BLE_ENC_ON;
    ep->enc_phase = ENC_PHASE_DONE;
    ep->stats.enc_setups++;
    ep_sync_fragmentation(ep);
    ep_bond_capture(ep, NULL);
    /* Report to SMP: runs key distribution when bonding. */
    (void)flip_ble_stack_encryption_enabled(&ep->stack, true,
                                            ep->enc_key_size);
}

static void ep_encryption_failed(flip_ble_radio_endpoint_t *ep)
{
    ep->enc_state = FLIP_BLE_ENC_OFF;
    ep_sync_fragmentation(ep);
    ep->enc_phase = ENC_PHASE_NONE;
    ep->enc_rx_active = false;
    ep->stats.enc_failures++;
    (void)flip_ble_stack_encryption_enabled(&ep->stack, false, 0);
}

int flip_ble_radio_arm_encryption(flip_ble_radio_endpoint_t *ep,
                                  const uint8_t ltk[16],
                                  uint8_t key_size)
{
    if (ep == NULL || ltk == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (key_size < 7u || key_size > 16u)
        return FLIP_BLE_RADIO_ERR_ARG;
    flip_ble_key_truncate_wire(ltk, key_size, ep->ltk);
    ep->enc_key_size = key_size;
    ep->have_ltk = true;
    return FLIP_BLE_RADIO_OK;
}

int flip_ble_radio_start_encryption_bonded(
    flip_ble_radio_endpoint_t *ep, const uint8_t ltk[16],
    uint8_t key_size, uint16_t ediv, const uint8_t rand[8])
{
    if (ep == NULL || ltk == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (!ep->cfg.central || ep->state != FLIP_BLE_RADIO_CONNECTED
        || ep->enc_state != FLIP_BLE_ENC_OFF)
        return FLIP_BLE_RADIO_ERR_STATE;
    int rc = flip_ble_radio_arm_encryption(ep, ltk, key_size);
    if (rc != FLIP_BLE_RADIO_OK)
        return rc;
    uint8_t rnd[12];
    if (!ep_random12(ep, rnd)) {
        ep->stats.enc_failures++;
        return FLIP_BLE_RADIO_ERR_NO_RNG;
    }
    memcpy(ep->skd_central, rnd, 8);
    memcpy(ep->iv_central, rnd + 8, 4);
    /* LL_ENC_REQ: opcode, Rand(8), EDIV(2), SKD_C(8), IV_C(4).
     * Rand/EDIV identify a stored LTK under legacy bonding;
     * with an STK or SC LTK they are zero, per spec. */
    uint8_t pdu[2 + 23];
    memset(pdu, 0, sizeof(pdu));
    pdu[0] = FLIP_BLE_LLID_CONTROL;
    pdu[2] = FLIP_BLE_LL_ENC_REQ;
    if (rand != NULL)
        memcpy(pdu + 3, rand, 8);
    pdu[11] = (uint8_t)ediv;
    pdu[12] = (uint8_t)(ediv >> 8);
    memcpy(pdu + 2 + 1 + 8 + 2, ep->skd_central, 8);
    memcpy(pdu + 2 + 1 + 8 + 2 + 8, ep->iv_central, 4);
    ep->enc_state = FLIP_BLE_ENC_SETUP;
    ep->enc_phase = ENC_PHASE_WAIT_ENC_RSP;
    ep->enc_setup_start_us = ep->anchor_us;
    rc = queue_pdu_ex(ep, pdu, sizeof(pdu), false);
    if (rc != FLIP_BLE_RADIO_OK)
        ep_encryption_failed(ep);
    return rc;
}

int flip_ble_radio_start_encryption(flip_ble_radio_endpoint_t *ep,
                                    const uint8_t ltk[16],
                                    uint8_t key_size)
{
    return flip_ble_radio_start_encryption_bonded(
        ep, ltk, key_size, 0u, NULL);
}

int flip_ble_radio_reencrypt_bonded(flip_ble_radio_endpoint_t *ep)
{
    if (ep == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (!ep->cfg.central || ep->state != FLIP_BLE_RADIO_CONNECTED
        || ep->cfg.bond_store == NULL)
        return FLIP_BLE_RADIO_ERR_STATE;
    flip_ble_bond_entry_t *bond = flip_ble_bond_find(
        ep->cfg.bond_store, &ep->peer_addr);
    if (bond == NULL)
        bond = flip_ble_bond_resolve_rpa(ep->cfg.bond_store,
                                         &ep->peer_addr);
    if (bond == NULL)
        return FLIP_BLE_RADIO_ERR_STATE;
    int rc;
    if ((bond->flags & FLIP_BLE_BOND_HAS_PEER_LTK) != 0u)
        rc = flip_ble_radio_start_encryption_bonded(
            ep, bond->peer_ltk, bond->enc_key_size,
            bond->peer_ediv, bond->peer_rand);
    else if ((bond->flags & FLIP_BLE_BOND_HAS_LTK) != 0u
             && (bond->flags & FLIP_BLE_BOND_SC) != 0u)
        rc = flip_ble_radio_start_encryption_bonded(
            ep, bond->ltk, bond->enc_key_size, 0u, NULL);
    else
        return FLIP_BLE_RADIO_ERR_STATE;
    if (rc == FLIP_BLE_RADIO_OK) {
        flip_ble_bond_touch(ep->cfg.bond_store, bond);
        ep_bond_save(ep);
    }
    return rc;
}

bool flip_ble_radio_encrypted(const flip_ble_radio_endpoint_t *ep)
{
    return ep != NULL && ep->enc_state == FLIP_BLE_ENC_ON;
}

/* Queue an LL control PDU; encrypt=true only for
 * LL_START_ENC_RSP, the first encrypted PDU each way. */
static int queue_control(flip_ble_radio_endpoint_t *ep,
                         uint8_t opcode, const uint8_t *body,
                         uint16_t body_len, bool encrypt)
{
    uint8_t pdu[2 + 1 + 23];
    if (body_len > 23u)
        return FLIP_BLE_RADIO_ERR_TOO_LONG;
    pdu[0] = FLIP_BLE_LLID_CONTROL;
    pdu[2] = opcode;
    if (body_len > 0u)
        memcpy(pdu + 3, body, body_len);
    return queue_pdu_ex(ep, pdu, (uint16_t)(3u + body_len),
                        encrypt);
}

/* Queue an LL control PDU for a procedure (not encryption
 * setup): CCM-protected whenever encryption is on or coming
 * up behind it in the FIFO. */
static int queue_ll_control(flip_ble_radio_endpoint_t *ep,
                            uint8_t opcode, const uint8_t *body,
                            uint16_t body_len)
{
    return queue_control(ep, opcode, body, body_len,
                         ep->enc_state != FLIP_BLE_ENC_OFF);
}

static int queue_reject_ext(flip_ble_radio_endpoint_t *ep,
                            uint8_t rejected_opcode, uint8_t reason)
{
    uint8_t body[2] = { rejected_opcode, reason };
    ep->stats.ll_rejects_tx++;
    return queue_ll_control(ep, FLIP_BLE_LL_REJECT_EXT_IND,
                            body, sizeof(body));
}

int flip_ble_radio_exchange_features(flip_ble_radio_endpoint_t *ep)
{
    if (ep == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (ep->state != FLIP_BLE_RADIO_CONNECTED
        || ep->feature_pending)
        return FLIP_BLE_RADIO_ERR_STATE;
    uint8_t opcode = ep->cfg.central
        ? FLIP_BLE_LL_FEATURE_REQ : FLIP_BLE_LL_SLAVE_FEATURE_REQ;
    int rc = queue_ll_control(ep, opcode, ep->local_features, 8);
    if (rc == FLIP_BLE_RADIO_OK) {
        ep->feature_pending = true;
        ep->feature_start_us = ep->anchor_us;
    }
    return rc;
}

int flip_ble_radio_send_version(flip_ble_radio_endpoint_t *ep)
{
    if (ep == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (ep->state != FLIP_BLE_RADIO_CONNECTED)
        return FLIP_BLE_RADIO_ERR_STATE;
    uint8_t body[5];
    body[0] = ep->cfg.ll_version != 0u ? ep->cfg.ll_version : 9u;
    uint16_t company = ep->cfg.company_id != 0u
        ? ep->cfg.company_id : 0xFFFFu;
    body[1] = (uint8_t)company;
    body[2] = (uint8_t)(company >> 8);
    body[3] = (uint8_t)ep->cfg.subversion;
    body[4] = (uint8_t)(ep->cfg.subversion >> 8);
    int rc = queue_ll_control(ep, FLIP_BLE_LL_VERSION_IND,
                              body, sizeof(body));
    if (rc == FLIP_BLE_RADIO_OK)
        ep->version_sent = true;
    return rc;
}

int flip_ble_radio_ping(flip_ble_radio_endpoint_t *ep)
{
    if (ep == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (!ep->cfg.central
        || ep->state != FLIP_BLE_RADIO_CONNECTED
        || ep->ping_pending)
        return FLIP_BLE_RADIO_ERR_STATE;
    if (ep->have_peer_features
        && (ep->peer_features[0] & 0x10u) == 0u)
        return FLIP_BLE_RADIO_ERR_STATE; /* peer has no LE Ping */
    int rc = queue_ll_control(ep, FLIP_BLE_LL_PING_REQ, NULL, 0);
    if (rc == FLIP_BLE_RADIO_OK) {
        ep->ping_pending = true;
        ep->ping_start_event = ep->event_index;
        ep->feature_start_us = ep->anchor_us;
    }
    return rc;
}

static uint16_t instant_wire(const flip_ble_radio_endpoint_t *ep,
                             uint16_t offset, uint64_t *apply_at)
{
    if (offset == 0u)
        offset = 6u;
    *apply_at = ep->event_index + offset;
    return (uint16_t)(*apply_at & 0xFFFFu);
}

int flip_ble_radio_update_conn_params(
    flip_ble_radio_endpoint_t *ep,
    const flip_ble_conn_params_t *params, uint16_t instant_offset)
{
    if (ep == NULL || params == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (!ep->cfg.central
        || ep->state != FLIP_BLE_RADIO_CONNECTED
        || ep->conn_update_pending)
        return FLIP_BLE_RADIO_ERR_STATE;
    if (!flip_ble_conn_params_valid(params)
        || (instant_offset != 0u && instant_offset < 2u))
        return FLIP_BLE_RADIO_ERR_ARG;
    uint64_t apply_at;
    uint16_t instant = instant_wire(ep, instant_offset, &apply_at);
    uint8_t body[11];
    body[0] = 1; /* transmit window size, 1.25 ms units */
    body[1] = 0; body[2] = 0; /* window offset */
    body[3] = (uint8_t)params->interval;
    body[4] = (uint8_t)(params->interval >> 8);
    body[5] = (uint8_t)params->latency;
    body[6] = (uint8_t)(params->latency >> 8);
    body[7] = (uint8_t)params->timeout;
    body[8] = (uint8_t)(params->timeout >> 8);
    body[9] = (uint8_t)instant;
    body[10] = (uint8_t)(instant >> 8);
    int rc = queue_ll_control(ep, FLIP_BLE_LL_CONN_UPDATE_IND,
                              body, sizeof(body));
    if (rc == FLIP_BLE_RADIO_OK) {
        ep->conn_update_pending = true;
        ep->pending_params = *params;
        ep->conn_update_instant = apply_at;
    }
    return rc;
}

int flip_ble_radio_update_channel_map(
    flip_ble_radio_endpoint_t *ep, const uint8_t channel_map[5],
    uint16_t instant_offset)
{
    if (ep == NULL || channel_map == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (!ep->cfg.central
        || ep->state != FLIP_BLE_RADIO_CONNECTED
        || ep->channel_map_pending)
        return FLIP_BLE_RADIO_ERR_STATE;
    if (flip_ble_channel_map_count(channel_map) < 2u
        || (channel_map[4] & 0xE0u) != 0u
        || (instant_offset != 0u && instant_offset < 2u))
        return FLIP_BLE_RADIO_ERR_ARG;
    uint64_t apply_at;
    uint16_t instant = instant_wire(ep, instant_offset, &apply_at);
    uint8_t body[7];
    memcpy(body, channel_map, 5);
    body[5] = (uint8_t)instant;
    body[6] = (uint8_t)(instant >> 8);
    int rc = queue_ll_control(ep, FLIP_BLE_LL_CHANNEL_MAP_IND,
                              body, sizeof(body));
    if (rc == FLIP_BLE_RADIO_OK) {
        ep->channel_map_pending = true;
        memcpy(ep->pending_channel_map, channel_map, 5);
        ep->channel_map_instant = apply_at;
    }
    return rc;
}

int flip_ble_radio_terminate(flip_ble_radio_endpoint_t *ep,
                             uint8_t reason)
{
    if (ep == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (ep->state != FLIP_BLE_RADIO_CONNECTED
        || ep->terminate_pending)
        return FLIP_BLE_RADIO_ERR_STATE;
    int rc = queue_ll_control(ep, FLIP_BLE_LL_TERMINATE_IND,
                              &reason, 1);
    if (rc == FLIP_BLE_RADIO_OK) {
        /* Mark the queued slot so its ack disconnects us. */
        uint8_t tail = (uint8_t)((ep->txq_head + ep->txq_count - 1u)
                                 % FLIP_BLE_RADIO_TX_QUEUE);
        ep->txq[tail].terminate = true;
        ep->terminate_pending = true;
        ep->terminate_reason = reason;
        ep->stats.ll_terminates++;
    }
    return rc;
}

/* ---- data length / PHY procedures (block G) ---- */

/* 1M air time for a payload: (octets + 14) * 8 us, so the
 * 27-octet default is the spec's 328 us, 251 -> 2120 us. */
static uint16_t length_time_us(uint16_t octets)
{
    return (uint16_t)((octets + 14u) * 8u);
}
static uint16_t clamp_octets(uint16_t v)
{
    if (v < FLIP_BLE_LL_PAYLOAD_MIN)
        return FLIP_BLE_LL_PAYLOAD_MIN;
    if (v > FLIP_BLE_LL_PAYLOAD_MAX)
        return FLIP_BLE_LL_PAYLOAD_MAX;
    return v;
}
static void length_body(const flip_ble_radio_endpoint_t *ep,
                        uint8_t body[8])
{
    uint16_t sup = clamp_octets(ep->cfg.ll_payload_max);
    body[0] = (uint8_t)sup; body[1] = (uint8_t)(sup >> 8);
    uint16_t t = length_time_us(sup);
    body[2] = (uint8_t)t; body[3] = (uint8_t)(t >> 8);
    body[4] = (uint8_t)sup; body[5] = (uint8_t)(sup >> 8);
    body[6] = (uint8_t)t; body[7] = (uint8_t)(t >> 8);
}
/* Apply a peer's advertised limits: effective maxTx is the
 * smaller of our supported TX and peer maxRx, and vice
 * versa. Times follow the effective octets on 1M. */
static void ep_apply_length(flip_ble_radio_endpoint_t *ep,
                            uint16_t peer_max_rx,
                            uint16_t peer_max_tx)
{
    uint16_t sup = clamp_octets(ep->cfg.ll_payload_max);
    uint16_t tx = clamp_octets(peer_max_rx);
    uint16_t rx = clamp_octets(peer_max_tx);
    ep->eff_tx_octets = tx < sup ? tx : sup;
    ep->eff_rx_octets = rx < sup ? rx : sup;
    ep->eff_tx_time_us = length_time_us(ep->eff_tx_octets);
    ep->eff_rx_time_us = length_time_us(ep->eff_rx_octets);
    ep_sync_fragmentation(ep);
    ep->stats.ll_length_exchanges++;
    flip_ble_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = FLIP_BLE_EV_LL_LENGTH;
    ev.accepted = true;
    ev.max_tx_octets = ep->eff_tx_octets;
    ev.max_rx_octets = ep->eff_rx_octets;
    ep_emit(ep, &ev);
}

int flip_ble_radio_request_data_length(
    flip_ble_radio_endpoint_t *ep)
{
    if (ep == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (ep->state != FLIP_BLE_RADIO_CONNECTED
        || ep->length_pending)
        return FLIP_BLE_RADIO_ERR_STATE;
    uint8_t body[8];
    length_body(ep, body);
    int rc = queue_ll_control(ep, FLIP_BLE_LL_LENGTH_REQ,
                              body, sizeof(body));
    if (rc == FLIP_BLE_RADIO_OK)
        ep->length_pending = true;
    return rc;
}

int flip_ble_radio_request_phy(flip_ble_radio_endpoint_t *ep,
                               uint8_t tx_phys_mask,
                               uint8_t rx_phys_mask)
{
    if (ep == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    /* Honest refusal: this base has no 2M/Coded RF, so a
     * request naming them queues nothing and claims
     * nothing. Unknown mask bits are an argument error. */
    if ((tx_phys_mask & ~0x07u) != 0u
        || (rx_phys_mask & ~0x07u) != 0u
        || tx_phys_mask == 0u || rx_phys_mask == 0u)
        return FLIP_BLE_RADIO_ERR_ARG;
    if ((tx_phys_mask & ~FLIP_BLE_PHY_MASK_1M) != 0u
        || (rx_phys_mask & ~FLIP_BLE_PHY_MASK_1M) != 0u)
        return FLIP_BLE_RADIO_ERR_UNVERIFIED;
    if (ep->state != FLIP_BLE_RADIO_CONNECTED || ep->phy_pending
        || ep->phy_update_pending)
        return FLIP_BLE_RADIO_ERR_STATE;
    uint8_t body[2] = { FLIP_BLE_PHY_MASK_1M,
                        FLIP_BLE_PHY_MASK_1M };
    int rc = queue_ll_control(ep, FLIP_BLE_LL_PHY_REQ,
                              body, sizeof(body));
    if (rc == FLIP_BLE_RADIO_OK)
        ep->phy_pending = true;
    return rc;
}

/* Central: after PHY_RSP (or a peripheral PHY_REQ answered
 * with PHY_RSP), announce the 1M/1M update at an instant. */
static int queue_phy_update_ind(flip_ble_radio_endpoint_t *ep)
{
    uint64_t apply_at;
    uint16_t instant = instant_wire(ep, 6u, &apply_at);
    uint8_t body[4] = { FLIP_BLE_PHY_1M, FLIP_BLE_PHY_1M,
                        (uint8_t)instant,
                        (uint8_t)(instant >> 8) };
    int rc = queue_ll_control(ep, FLIP_BLE_LL_PHY_UPDATE_IND,
                              body, sizeof(body));
    if (rc == FLIP_BLE_RADIO_OK) {
        ep->phy_update_pending = true;
        ep->phy_update_instant = apply_at;
        ep->phy_next_tx = FLIP_BLE_PHY_1M;
        ep->phy_next_rx = FLIP_BLE_PHY_1M;
    }
    return rc;
}

/* Instant delta from the wire (16-bit event count): events
 * from the last run event until apply, 0 = invalid/past. */
static uint16_t instant_delta(const flip_ble_radio_endpoint_t *ep,
                              uint16_t instant)
{
    uint16_t now = (uint16_t)(ep->event_index & 0xFFFFu);
    uint16_t delta = (uint16_t)(instant - now);
    return delta == 0u || delta > 32768u ? 0u : delta;
}

static void ep_rx_control(flip_ble_radio_endpoint_t *ep,
                          const uint8_t *pdu, uint16_t len)
{
    uint8_t opcode = pdu[2];
    const uint8_t *body = pdu + 3;
    uint16_t body_len = (uint16_t)(len - 3u);
    switch (opcode) {
    case FLIP_BLE_LL_ENC_REQ: {
        if (ep->cfg.central || body_len != 22u)
            break;
        if (!ep->have_ltk && ep->cfg.bond_store != NULL) {
            /* Reconnect: Rand/EDIV identify the stored LTK
             * (legacy), or zero identifies the SC bond for
             * this peer identity. */
            uint16_t ediv = (uint16_t)(body[8] | (body[9] << 8));
            flip_ble_bond_entry_t *bond = flip_ble_bond_find_ediv(
                ep->cfg.bond_store, ediv, body);
            if (bond == NULL && ediv == 0u) {
                bond = flip_ble_bond_find(ep->cfg.bond_store,
                                          &ep->peer_addr);
                if (bond == NULL)
                    bond = flip_ble_bond_resolve_rpa(
                        ep->cfg.bond_store, &ep->peer_addr);
                if (bond != NULL
                    && ((bond->flags & FLIP_BLE_BOND_SC) == 0u
                        || (bond->flags
                            & FLIP_BLE_BOND_HAS_LTK) == 0u))
                    bond = NULL;
            }
            if (bond != NULL) {
                (void)flip_ble_radio_arm_encryption(
                    ep, bond->ltk, bond->enc_key_size);
                flip_ble_bond_touch(ep->cfg.bond_store, bond);
                ep_bond_save(ep);
            }
        }
        if (!ep->have_ltk) {
            /* LL_REJECT_EXT_IND: rejected opcode + reason
             * 0x06 (PIN or Key Missing). No invented key. */
            uint8_t rej[2] = { FLIP_BLE_LL_ENC_REQ, 0x06u };
            (void)queue_control(ep, FLIP_BLE_LL_REJECT_EXT_IND,
                                rej, sizeof(rej), false);
            ep->stats.enc_failures++;
            break;
        }
        memcpy(ep->skd_central, body + 8 + 2, 8);
        memcpy(ep->iv_central, body + 8 + 2 + 8, 4);
        uint8_t rnd[12];
        if (!ep_random12(ep, rnd)) {
            ep_encryption_failed(ep);
            break;
        }
        memcpy(ep->skd_peripheral, rnd, 8);
        memcpy(ep->iv_peripheral, rnd + 8, 4);
        uint8_t rsp[12];
        memcpy(rsp, ep->skd_peripheral, 8);
        memcpy(rsp + 8, ep->iv_peripheral, 4);
        ep->enc_state = FLIP_BLE_ENC_SETUP;
        ep->enc_phase = ENC_PHASE_WAIT_START_REQ;
        ep->enc_setup_start_us = ep->anchor_us;
        (void)queue_control(ep, FLIP_BLE_LL_ENC_RSP, rsp,
                            sizeof(rsp), false);
        break;
    }
    case FLIP_BLE_LL_ENC_RSP:
        if (!ep->cfg.central || body_len != 12u
            || ep->enc_phase != ENC_PHASE_WAIT_ENC_RSP)
            break;
        memcpy(ep->skd_peripheral, body, 8);
        memcpy(ep->iv_peripheral, body + 8, 4);
        ep_derive_session_key(ep);
        ep->enc_phase = ENC_PHASE_WAIT_START_RSP;
        /* LL_START_ENC_REQ is the last clear PDU from the
         * central; the peripheral's reply is encrypted, so
         * RX decryption arms now. */
        ep->enc_rx_active = true;
        (void)queue_control(ep, FLIP_BLE_LL_START_ENC_REQ,
                            NULL, 0, false);
        break;
    case FLIP_BLE_LL_START_ENC_REQ:
        if (ep->cfg.central
            || ep->enc_phase != ENC_PHASE_WAIT_START_REQ)
            break;
        ep_derive_session_key(ep);
        ep->enc_rx_active = true;
        (void)queue_control(ep, FLIP_BLE_LL_START_ENC_RSP,
                            NULL, 0, true);
        ep_encryption_on(ep);
        break;
    case FLIP_BLE_LL_START_ENC_RSP:
        if (ep->cfg.central
            && ep->enc_phase == ENC_PHASE_WAIT_START_RSP) {
            (void)queue_control(ep, FLIP_BLE_LL_START_ENC_RSP,
                                NULL, 0, true);
            ep_encryption_on(ep);
        }
        /* Peripheral receiving the central's START_ENC_RSP:
         * procedure complete, nothing to answer. */
        break;
    case FLIP_BLE_LL_FEATURE_REQ:
    case FLIP_BLE_LL_SLAVE_FEATURE_REQ: {
        /* Central-initiated request goes to the peripheral,
         * peripheral-initiated to the central; both answer
         * LL_FEATURE_RSP with their own feature set. */
        bool for_us = opcode == FLIP_BLE_LL_FEATURE_REQ
            ? !ep->cfg.central : ep->cfg.central;
        if (!for_us || body_len != 8u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        memcpy(ep->peer_features, body, 8);
        ep->have_peer_features = true;
        ep->stats.ll_feature_exchanges++;
        (void)queue_ll_control(ep, FLIP_BLE_LL_FEATURE_RSP,
                               ep->local_features, 8);
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_FEATURES;
        ev.accepted = true;
        memcpy(ev.features, ep->peer_features, 8);
        ep_emit(ep, &ev);
        break;
    }
    case FLIP_BLE_LL_FEATURE_RSP: {
        if (body_len != 8u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        memcpy(ep->peer_features, body, 8);
        ep->have_peer_features = true;
        if (ep->feature_pending) {
            ep->feature_pending = false;
            ep->stats.ll_feature_exchanges++;
        }
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_FEATURES;
        ev.accepted = true;
        memcpy(ev.features, ep->peer_features, 8);
        ep_emit(ep, &ev);
        break;
    }
    case FLIP_BLE_LL_VERSION_IND: {
        if (body_len != 5u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        ep->peer_version = body[0];
        ep->peer_company_id = (uint16_t)(body[1] | (body[2] << 8));
        ep->peer_subversion = (uint16_t)(body[3] | (body[4] << 8));
        ep->have_peer_version = true;
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_VERSION;
        ev.version = ep->peer_version;
        ev.company_id = ep->peer_company_id;
        ev.subversion = ep->peer_subversion;
        ep_emit(ep, &ev);
        if (!ep->version_sent)
            (void)flip_ble_radio_send_version(ep);
        break;
    }
    case FLIP_BLE_LL_PING_REQ:
        if (ep->cfg.central) {
            (void)queue_reject_ext(ep, opcode, 0x1Au);
            break;
        }
        ep->stats.ll_pings++;
        (void)queue_ll_control(ep, FLIP_BLE_LL_PING_RSP, NULL, 0);
        break;
    case FLIP_BLE_LL_PING_RSP:
        if (ep->cfg.central && ep->ping_pending) {
            ep->ping_pending = false;
            ep->stats.ll_pings++;
            flip_ble_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.type = FLIP_BLE_EV_LL_PING;
            ev.accepted = true;
            ep_emit(ep, &ev);
        }
        break;
    case FLIP_BLE_LL_CONN_UPDATE_IND: {
        if (ep->cfg.central || body_len != 11u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        flip_ble_conn_params_t params;
        params.interval = (uint16_t)(body[3] | (body[4] << 8));
        params.latency = (uint16_t)(body[5] | (body[6] << 8));
        params.timeout = (uint16_t)(body[7] | (body[8] << 8));
        uint16_t instant = (uint16_t)(body[9] | (body[10] << 8));
        uint16_t delta = instant_delta(ep, instant);
        if (!flip_ble_conn_params_valid(&params)) {
            /* 0x3B Unacceptable Connection Parameters. */
            (void)queue_reject_ext(ep, opcode, 0x3Bu);
        } else if (delta == 0u || body[0] == 0u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
        } else {
            ep->conn_update_pending = true;
            ep->pending_params = params;
            ep->conn_update_instant = ep->event_index + delta;
        }
        break;
    }
    case FLIP_BLE_LL_CHANNEL_MAP_IND: {
        if (ep->cfg.central || body_len != 7u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        uint16_t instant = (uint16_t)(body[5] | (body[6] << 8));
        uint16_t delta = instant_delta(ep, instant);
        if (flip_ble_channel_map_count(body) < 2u
            || (body[4] & 0xE0u) != 0u || delta == 0u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
        } else {
            ep->channel_map_pending = true;
            memcpy(ep->pending_channel_map, body, 5);
            ep->channel_map_instant = ep->event_index + delta;
        }
        break;
    }
    case FLIP_BLE_LL_REJECT_EXT_IND:
    case FLIP_BLE_LL_REJECT_IND: {
        ep->stats.ll_rejects_rx++;
        uint8_t rejected = opcode == FLIP_BLE_LL_REJECT_EXT_IND
            && body_len >= 1u ? body[0] : 0xFFu;
        if (rejected == FLIP_BLE_LL_FEATURE_REQ
            || rejected == FLIP_BLE_LL_SLAVE_FEATURE_REQ)
            ep->feature_pending = false;
        if (rejected == FLIP_BLE_LL_PING_REQ)
            ep->ping_pending = false;
        if (rejected == FLIP_BLE_LL_CONN_UPDATE_IND)
            ep->conn_update_pending = false;
        if (rejected == FLIP_BLE_LL_CHANNEL_MAP_IND)
            ep->channel_map_pending = false;
        if (rejected == FLIP_BLE_LL_LENGTH_REQ)
            ep->length_pending = false;
        if (rejected == FLIP_BLE_LL_PHY_REQ)
            ep->phy_pending = false;
        if (rejected == FLIP_BLE_LL_PHY_UPDATE_IND)
            ep->phy_update_pending = false;
        if (ep->enc_state == FLIP_BLE_ENC_SETUP)
            ep_encryption_failed(ep);
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_CONTROL;
        ev.opcode = opcode;
        ev.reason = body_len >= 1u
            ? body[body_len - 1u] : 0u;
        ep_emit(ep, &ev);
        break;
    }
    case FLIP_BLE_LL_TERMINATE_IND: {
        /* Disconnect after our ack empty PDU in this event;
         * the link loop finishes the exchange first. */
        ep->terminate_reason = body_len >= 1u ? body[0] : 0x13u;
        ep->terminate_rx = true;
        ep->stats.ll_terminates++;
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_TERMINATE;
        ev.reason = ep->terminate_reason;
        ev.remote = true;
        ep_emit(ep, &ev);
        break;
    }
    case FLIP_BLE_LL_LENGTH_REQ: {
        if (body_len != 8u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        uint16_t peer_rx = (uint16_t)(body[0] | (body[1] << 8));
        uint16_t peer_tx = (uint16_t)(body[4] | (body[5] << 8));
        uint8_t rsp[8];
        length_body(ep, rsp);
        (void)queue_ll_control(ep, FLIP_BLE_LL_LENGTH_RSP,
                               rsp, sizeof(rsp));
        ep_apply_length(ep, peer_rx, peer_tx);
        break;
    }
    case FLIP_BLE_LL_LENGTH_RSP: {
        if (body_len != 8u || !ep->length_pending) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        ep->length_pending = false;
        uint16_t peer_rx = (uint16_t)(body[0] | (body[1] << 8));
        uint16_t peer_tx = (uint16_t)(body[4] | (body[5] << 8));
        ep_apply_length(ep, peer_rx, peer_tx);
        break;
    }
    case FLIP_BLE_LL_PHY_REQ: {
        if (body_len != 2u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        /* Answer with the only PHY we have, whatever the
         * peer asked for: the RSP mask is the honest
         * capability statement (1M), never 2M/Coded. */
        uint8_t rsp[2] = { FLIP_BLE_PHY_MASK_1M,
                           FLIP_BLE_PHY_MASK_1M };
        (void)queue_ll_control(ep, FLIP_BLE_LL_PHY_RSP,
                               rsp, sizeof(rsp));
        if (ep->cfg.central)
            (void)queue_phy_update_ind(ep);
        break;
    }
    case FLIP_BLE_LL_PHY_RSP: {
        /* A central always answers PHY_RSP with UPDATE_IND
         * (its own REQ may have been queued by a driver);
         * a peripheral only expects RSP to its own REQ. */
        if (body_len != 2u
            || (!ep->cfg.central && !ep->phy_pending)) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        ep->phy_pending = false;
        if (ep->cfg.central) {
            (void)queue_phy_update_ind(ep);
        } else {
            /* Peripheral: the central's UPDATE_IND is the
             * outcome; report the negotiated 1M now. */
            flip_ble_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.type = FLIP_BLE_EV_LL_PHY;
            ev.accepted = true;
            ev.phy_tx = ep->phy_tx;
            ev.phy_rx = ep->phy_rx;
            ep_emit(ep, &ev);
        }
        break;
    }
    case FLIP_BLE_LL_PHY_UPDATE_IND: {
        if (ep->cfg.central || body_len != 4u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
            break;
        }
        uint16_t instant = (uint16_t)(body[2] | (body[3] << 8));
        uint16_t delta = instant_delta(ep, instant);
        /* 0 = no change, 1 = LE 1M; 2M (2) and Coded (3/4)
         * are rejected, never silently accepted. */
        if (body[0] > 1u || body[1] > 1u) {
            ep->stats.ll_phy_rejects++;
            (void)queue_reject_ext(ep, opcode, 0x1Au);
        } else if (delta == 0u) {
            (void)queue_reject_ext(ep, opcode, 0x1Eu);
        } else {
            ep->phy_update_pending = true;
            ep->phy_update_instant = ep->event_index + delta;
            ep->phy_next_rx = body[0] != 0u ? body[0]
                                            : ep->phy_rx;
            ep->phy_next_tx = body[1] != 0u ? body[1]
                                            : ep->phy_tx;
        }
        break;
    }
    case FLIP_BLE_LL_MIN_USED_CHANNELS_IND:
    case FLIP_BLE_LL_CONN_PARAM_REQ:
    case FLIP_BLE_LL_CONN_PARAM_RSP:
    case FLIP_BLE_LL_PAUSE_ENC_REQ:
    case FLIP_BLE_LL_PAUSE_ENC_RSP:
    case FLIP_BLE_LL_UNKNOWN_RSP:
        /* Known procedures this base does not execute (and
         * does not claim in its feature set): reject with
         * 0x1A Unsupported Remote Feature, never fake them.
         * LL_UNKNOWN_RSP itself is not answered. */
        if (opcode != FLIP_BLE_LL_UNKNOWN_RSP)
            (void)queue_reject_ext(ep, opcode, 0x1Au);
        break;
    default: {
        ep->stats.ll_unknown_rx++;
        uint8_t body1[1] = { opcode };
        (void)queue_ll_control(ep, FLIP_BLE_LL_UNKNOWN_RSP,
                               body1, 1);
        break;
    }
    }
}

/* ---- air packet TX/RX for one endpoint ---- */

/* Build the air packet for the endpoint's current TX PDU
 * (queue head, or an empty PDU when the queue is empty) on
 * channel. Sets SN/NESN/MD, encrypts when required, and
 * records the pending-ack state. Returns air length. */
static int ep_build_air(flip_ble_radio_endpoint_t *ep,
                        uint8_t channel, uint8_t *air,
                        uint16_t cap, bool *md_out)
{
    flip_ble_radio_tx_slot_t *slot = tx_head(ep);
    uint8_t pdu[2 + FLIP_BLE_LL_PAYLOAD_MAX];
    uint16_t pdu_len;
    bool md = false;
    if (ep->tx_pending_ack && ep->tx_pending_empty) {
        /* An unacked empty PDU owns the current SN: it is
         * retransmitted until acked, queued data waits for
         * the next SN (MD keeps the event alive meanwhile). */
        slot = NULL;
        md = ep->txq_count > 0u;
    }
    if (slot == NULL) {
        /* Empty PDU: LLID=1, zero payload, never encrypted. */
        pdu[0] = FLIP_BLE_LLID_CONTINUATION;
        pdu[1] = 0;
        pdu_len = 2;
        ep->stats.empty_tx++;
        ep->tx_pending_empty = true;
        /* md already set when retransmitting past queued data */
    } else {
        memcpy(pdu, slot->data, slot->len);
        pdu_len = slot->len;
        md = ep->txq_count > 1u;
        ep->tx_pending_empty = false;
        if (ep->tx_pending_ack)
            ep->stats.pdu_tx_retx++;
    }
    pdu[0] = (uint8_t)((pdu[0] & 0x03u)
                       | (ep->rx_nesn ? 0x04u : 0u)
                       | (ep->tx_sn ? 0x08u : 0u)
                       | (md ? 0x10u : 0u));
    ep->tx_pending_ack = true;
    *md_out = md;

    if (slot != NULL && slot->encrypt) {
        if (!slot->counter_set) {
            slot->counter = ep->tx_counter++;
            slot->counter_set = true;
        }
        /* In place: CCM MIC is computed before the CTR pass
         * overwrites the plaintext octet by octet. */
        int n = flip_ble_ccm_encrypt(
            ep->sk, ep->iv, slot->counter, ep->cfg.central,
            pdu[0], pdu + 2, (uint16_t)(pdu_len - 2u),
            pdu + 2, FLIP_BLE_LL_PAYLOAD_MAX);
        if (n < 0)
            return FLIP_BLE_RADIO_ERR_MIC;
        pdu[1] = (uint8_t)n;
        pdu_len = (uint16_t)(2 + n);
    }
    ep->stats.pdu_tx++;
    ep->stats.air_tx++;
    int air_len = flip_ble_air_encode(ep->ll.access_address,
                                      ep->ll.crc_init, channel,
                                      pdu, pdu_len, air, cap);
    return air_len;
}

/* Receive one air packet. Returns true when a valid peer PDU
 * was processed (CRC and, when applicable, MIC ok). */
static bool ep_rx_air(flip_ble_radio_endpoint_t *ep,
                      uint8_t channel, const uint8_t *air,
                      uint16_t air_len, uint64_t now_us,
                      bool *md_out)
{
    *md_out = false;
    uint8_t pdu[2 + FLIP_BLE_LL_PAYLOAD_MAX];
    int n = flip_ble_air_decode(ep->ll.access_address,
                                ep->ll.crc_init, channel, air,
                                air_len, pdu, sizeof(pdu));
    if (n < 2) {
        if (n == FLIP_BLE_ERR_CRC)
            ep->stats.crc_errors++;
        return false;
    }
    flip_ble_data_pdu_t hdr;
    if (flip_ble_data_pdu_decode(pdu, (uint16_t)n, &hdr)
        != FLIP_BLE_OK)
        return false;
    /* Data-length ceiling: a PDU longer than the effective
     * maxRxOctets is a protocol violation — counted and
     * dropped without ack (peer retransmits, supervision
     * eventually ends a peer that never complies). */
    if (hdr.payload_len > ep->eff_rx_octets) {
        ep->stats.length_violations++;
        return false;
    }
    ep->stats.air_rx++;

    /* Duplicate suppression comes before decryption: a
     * retransmission reuses its CCM packet counter, which
     * the receiver has already advanced past, so decrypting
     * a duplicate would fail the MIC by construction. The
     * spec decrypts each *new* PDU; SN says whether it is
     * new. The duplicate still carries a valid NESN ack. */
    if (ep->have_rx && hdr.sn != ep->rx_nesn) {
        ep->last_rx_us = now_us;
        *md_out = hdr.md;
        if (ep->tx_pending_ack && hdr.nesn != ep->tx_sn) {
            if (!ep->tx_pending_empty)
                tx_pop(ep);
            ep->tx_sn = hdr.nesn;
            ep->tx_pending_ack = false;
        }
        ep->stats.pdu_rx_duplicate++;
        return true; /* valid, acked, not redelivered */
    }

    /* Decrypt before anything trusts the payload. Empty PDUs
     * carry no MIC and do not advance the counter. A MIC
     * failure means the PDU is considered lost: no ack, no
     * delivery, peer retransmits with the same counter. */
    uint8_t *plain = pdu; /* decrypt in place (stack budget) */
    uint16_t plain_len = (uint16_t)n;
    if (ep->enc_rx_active && hdr.payload_len > 0u) {
        int m = flip_ble_ccm_decrypt(
            ep->sk, ep->iv, ep->rx_counter, !ep->cfg.central,
            pdu[0], pdu + 2, hdr.payload_len, plain + 2,
            FLIP_BLE_LL_PAYLOAD_MAX);
        if (m < 0) {
            ep->stats.mic_errors++;
            return false;
        }
        plain[1] = (uint8_t)m;
        plain_len = (uint16_t)(2 + m);
    }

    ep->last_rx_us = now_us;
    *md_out = hdr.md;

    /* NESN acknowledges our current TX PDU. */
    if (ep->tx_pending_ack && hdr.nesn != ep->tx_sn) {
        if (!ep->tx_pending_empty)
            tx_pop(ep);
        ep->tx_sn = hdr.nesn;
        ep->tx_pending_ack = false;
    }

    ep->have_rx = true;
    ep->rx_nesn = !hdr.sn;
    if (ep->enc_rx_active && hdr.payload_len > 0u)
        ep->rx_counter++;
    ep->stats.pdu_rx++;
    if (hdr.payload_len == 0u) {
        ep->stats.empty_rx++;
        return true;
    }
    if (hdr.llid == FLIP_BLE_LLID_CONTROL)
        ep_rx_control(ep, plain, plain_len);
    else if (hdr.llid != FLIP_BLE_LLID_RESERVED)
        (void)flip_ble_stack_rx_ll_pdu(&ep->stack, plain,
                                       plain_len);
    return true;
}

/* ---- loopback link ---- */

void flip_ble_radio_link_init(flip_ble_radio_link_t *link,
                              const flip_ble_radio_config_t *central_cfg,
                              const flip_ble_radio_config_t *peripheral_cfg)
{
    memset(link, 0, sizeof(*link));
    flip_ble_radio_config_t c, p; /* memset: clang -Wmissing-field */
    memset(&c, 0, sizeof(c));
    memset(&p, 0, sizeof(p));
    if (central_cfg != NULL)
        c = *central_cfg;
    if (peripheral_cfg != NULL)
        p = *peripheral_cfg;
    c.central = true;
    p.central = false;
    flip_ble_radio_init(&link->central, &c);
    flip_ble_radio_init(&link->peripheral, &p);
}

int flip_ble_radio_link_advertise(flip_ble_radio_link_t *link)
{
    flip_ble_radio_endpoint_t *per = &link->peripheral;
    if (per->state != FLIP_BLE_RADIO_ADVERTISING)
        return FLIP_BLE_RADIO_ERR_STATE;
    uint8_t pdu[2 + FLIP_BLE_ADV_PAYLOAD_MAX];
    int pdu_len = flip_ble_adv_build_ind(
        FLIP_BLE_ADV_IND, &per->cfg.local_addr,
        per->cfg.adv_data, per->cfg.adv_len, pdu, sizeof(pdu));
    if (pdu_len < 0)
        return FLIP_BLE_RADIO_ERR_ARG;
    int heard = 0;
    for (uint8_t ch = 37; ch <= 39u; ch++) {
        uint8_t air[FLIP_BLE_RADIO_AIR_MAX];
        int air_len = flip_ble_air_encode(FLIP_BLE_ADV_AA,
                                          FLIP_BLE_ADV_CRC_INIT,
                                          ch, pdu,
                                          (uint16_t)pdu_len, air,
                                          sizeof(air));
        if (air_len < 0)
            return FLIP_BLE_RADIO_ERR_ARG;
        per->stats.adv_tx++;
        per->stats.airtime_us += (uint64_t)air_len * 8u
            + FLIP_BLE_RADIO_IFS_US;
        /* Central hears it: verify preamble/AA/CRC/whitening
         * and that the advertiser address is the peripheral. */
        uint8_t rx[2 + FLIP_BLE_ADV_PAYLOAD_MAX];
        int n = flip_ble_air_decode(FLIP_BLE_ADV_AA,
                                    FLIP_BLE_ADV_CRC_INIT, ch,
                                    air, (uint16_t)air_len, rx,
                                    sizeof(rx));
        flip_ble_adv_pdu_t adv;
        if (n > 0 && flip_ble_adv_decode(rx, (uint16_t)n, &adv)
                         == FLIP_BLE_OK
            && adv.type == FLIP_BLE_ADV_IND
            && adv.payload_len >= FLIP_BLE_ADDR_LEN
            && memcmp(adv.payload, per->cfg.local_addr.bytes,
                      FLIP_BLE_ADDR_LEN) == 0)
            heard++;
    }
    link->adv_events++;
    return heard;
}

static void ep_connected(flip_ble_radio_endpoint_t *ep,
                         const flip_ble_addr_t *peer,
                         const flip_ble_ll_data_t *ll,
                         uint64_t anchor_us, uint64_t now_us)
{
    ep->ll = *ll;
    ep->peer_addr = *peer;
    ep->state = FLIP_BLE_RADIO_CONNECTED;
    ep->anchor_us = anchor_us;
    ep->event_index = 0;
    ep->unmapped_channel = 0;
    ep->latency_skipped = 0;
    ep->last_rx_us = now_us;
    ep->tx_sn = false;
    ep->rx_nesn = false;
    ep->have_rx = false;
    ep->txq_count = 0;
    ep->tx_pending_ack = false;
    ep->enc_state = FLIP_BLE_ENC_OFF;
    ep->enc_phase = ENC_PHASE_NONE;
    ep->enc_rx_active = false;
    ep->tx_counter = 0;
    ep->rx_counter = 0;
    ep->have_peer_features = false;
    ep->feature_pending = false;
    ep->version_sent = false;
    ep->have_peer_version = false;
    ep->ping_pending = false;
    ep->conn_update_pending = false;
    ep->channel_map_pending = false;
    ep->terminate_pending = false;
    ep->terminate_acked = false;
    ep->terminate_rx = false;
    ep->eff_tx_octets = FLIP_BLE_LL_PAYLOAD_MIN;
    ep->eff_rx_octets = FLIP_BLE_LL_PAYLOAD_MIN;
    ep->eff_tx_time_us = 328u;
    ep->eff_rx_time_us = 328u;
    ep->length_pending = false;
    ep->phy_tx = FLIP_BLE_PHY_1M;
    ep->phy_rx = FLIP_BLE_PHY_1M;
    ep->phy_pending = false;
    ep->phy_update_pending = false;
    ep->have_ltk = false;
    flip_ble_stack_connected(&ep->stack, peer, &ll->params);
    ep_sync_fragmentation(ep);
    ep_prepare_key_material(ep);
    if (ep->cfg.gatt != NULL)
        flip_ble_gatt_connect(ep->cfg.gatt);
}

int flip_ble_radio_link_connect(flip_ble_radio_link_t *link,
                                const flip_ble_ll_data_t *ll,
                                uint64_t now_us)
{
    flip_ble_radio_endpoint_t *cen = &link->central;
    flip_ble_radio_endpoint_t *per = &link->peripheral;
    if (ll == NULL || !flip_ble_ll_data_valid(ll))
        return FLIP_BLE_RADIO_ERR_ARG;
    if (per->state != FLIP_BLE_RADIO_ADVERTISING)
        return FLIP_BLE_RADIO_ERR_STATE;
    uint8_t pdu[36];
    int pdu_len = flip_ble_connect_ind_build(
        &cen->cfg.local_addr, &per->cfg.local_addr, ll, pdu,
        sizeof(pdu));
    if (pdu_len < 0)
        return FLIP_BLE_RADIO_ERR_ARG;
    uint8_t *air = link->scratch_air;
    int air_len = flip_ble_air_encode(FLIP_BLE_ADV_AA,
                                      FLIP_BLE_ADV_CRC_INIT, 37,
                                      pdu, (uint16_t)pdu_len, air,
                                      FLIP_BLE_RADIO_AIR_MAX);
    if (air_len < 0)
        return FLIP_BLE_RADIO_ERR_ARG;
    cen->stats.connect_tx++;
    /* Peripheral receives it on the advertising channel
     * (decoded back into the pdu buffer). */
    uint8_t *rx = pdu;
    int n = flip_ble_air_decode(FLIP_BLE_ADV_AA,
                                FLIP_BLE_ADV_CRC_INIT, 37, air,
                                (uint16_t)air_len, rx, sizeof(pdu));
    flip_ble_addr_t init, adv;
    flip_ble_ll_data_t rx_ll;
    if (n < 0 || flip_ble_connect_ind_parse(rx, (uint16_t)n,
                                            &init, &adv, &rx_ll)
                     != FLIP_BLE_OK)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (memcmp(adv.bytes, per->cfg.local_addr.bytes,
               FLIP_BLE_ADDR_LEN) != 0)
        return FLIP_BLE_RADIO_ERR_STATE; /* not addressed to us */
    per->stats.connect_rx++;
    link->now_us = now_us;
    /* First anchor at the start of the transmit window
     * (model choice inside the spec window). */
    uint64_t anchor = now_us
        + (uint64_t)ll->win_offset * 1250u + 1250u;
    ep_connected(cen, &per->cfg.local_addr, ll, anchor, now_us);
    ep_connected(per, &cen->cfg.local_addr, ll, anchor, now_us);
    link->connect_events++;
    return FLIP_BLE_RADIO_OK;
}

/* One air transmission through the modeled medium, with
 * fault injection. Returns true when the receiver processed
 * a valid PDU. */
static bool link_transmit(flip_ble_radio_link_t *link,
                          flip_ble_radio_endpoint_t *from,
                          flip_ble_radio_endpoint_t *to,
                          uint8_t channel, uint64_t now_us,
                          bool *md_from, bool *md_to)
{
    uint8_t *air = link->scratch_air;
    int air_len = ep_build_air(from, channel, air,
                               FLIP_BLE_RADIO_AIR_MAX, md_from);
    *md_to = false;
    if (air_len < 0)
        return false;
    from->stats.airtime_us += (uint64_t)air_len * 8u
        + FLIP_BLE_RADIO_IFS_US;
    if (link->drop_next > 0u
        || (from == &link->peripheral
            && link->drop_next_peripheral > 0u)) {
        if (link->drop_next > 0u)
            link->drop_next--;
        else
            link->drop_next_peripheral--;
        from->stats.air_dropped++;
        return false;
    }
    if (link->mic_tamper_next > 0u) {
        /* Flip one payload bit and repair whitening/CRC, so
         * only CCM authentication can reject this packet. */
        uint8_t *pdu = link->scratch_pdu;
        int n = flip_ble_air_decode(from->ll.access_address,
                                    from->ll.crc_init, channel,
                                    air, (uint16_t)air_len, pdu,
                                    sizeof(link->scratch_pdu));
        if (n > 2) {
            link->mic_tamper_next--;
            pdu[n - 1] = (uint8_t)(pdu[n - 1] ^ 0x01u);
            air_len = flip_ble_air_encode(
                from->ll.access_address, from->ll.crc_init,
                channel, pdu, (uint16_t)n, air,
                FLIP_BLE_RADIO_AIR_MAX);
            if (air_len < 0)
                return false;
        }
    }
    if (link->corrupt_next > 0u && air_len > 8) {
        link->corrupt_next--;
        from->stats.air_corrupt++;
        air[7] = (uint8_t)(air[7] ^ 0x01u); /* inside PDU */
    }
    return ep_rx_air(to, channel, air, (uint16_t)air_len,
                     now_us, md_to);
}

static void link_disconnect_both(flip_ble_radio_link_t *link,
                                 bool supervision)
{
    if (supervision) {
        link->central.stats.supervision_timeouts++;
        link->peripheral.stats.supervision_timeouts++;
    }
    ep_disconnected(&link->central);
    ep_disconnected(&link->peripheral);
}

/* Apply due instants (conn params / channel map / PHY) at
 * the start of an event, before channel selection, so both
 * sides switch together. The anchor of this event was set
 * with the old interval; the next anchor uses the new one. */
static void ep_apply_instants(flip_ble_radio_endpoint_t *ep)
{
    if (ep->conn_update_pending
        && ep->event_index + 1u >= ep->conn_update_instant) {
        ep->conn_update_pending = false;
        ep->ll.params = ep->pending_params;
        ep->stack.conn_params = ep->pending_params;
        ep->stats.ll_conn_updates++;
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_CONN_UPDATE;
        ev.accepted = true;
        ep_emit(ep, &ev);
    }
    if (ep->channel_map_pending
        && ep->event_index + 1u >= ep->channel_map_instant) {
        ep->channel_map_pending = false;
        memcpy(ep->ll.channel_map, ep->pending_channel_map, 5);
        ep->stats.ll_channel_maps++;
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_CHANNEL_MAP;
        ev.accepted = true;
        ep_emit(ep, &ev);
    }
    if (ep->phy_update_pending
        && ep->event_index + 1u >= ep->phy_update_instant) {
        ep->phy_update_pending = false;
        ep->phy_tx = ep->phy_next_tx;
        ep->phy_rx = ep->phy_next_rx;
        ep->stats.ll_phy_updates++;
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_PHY;
        ev.accepted = true;
        ev.phy_tx = ep->phy_tx;
        ev.phy_rx = ep->phy_rx;
        ep_emit(ep, &ev);
    }
}

/* Begin one connection event on an endpoint: instants,
 * channel (CSA#2 when CONNECT_IND ChSel was set, else
 * CSA#1; event counter is the pre-increment index, so the
 * first event is counter 0), counters, next anchor, and LL
 * procedure timeouts. Supervision is the caller's call. */
static uint64_t ep_begin_event(flip_ble_radio_endpoint_t *ep,
                               uint64_t anchor)
{
    ep_apply_instants(ep);
    uint64_t interval_us = (uint64_t)ep->ll.params.interval
        * 1250u;
    ep->channel = ep->ll.ch_sel
        ? flip_ble_radio_csa2_channel(
              ep->ll.access_address,
              (uint16_t)(ep->event_index & 0xFFFFu),
              ep->ll.channel_map)
        : flip_ble_radio_next_channel(&ep->unmapped_channel,
                                      ep->ll.hop,
                                      ep->ll.channel_map);
    ep->stats.events++;
    ep->event_index++;
    ep->anchor_us += interval_us;
    /* LL procedure timeout (40 s in the spec, modeled): a
     * setup that never completes fails honestly instead of
     * wedging the endpoint forever. */
    if (ep->enc_state == FLIP_BLE_ENC_SETUP
        && anchor - ep->enc_setup_start_us > 40000000ull)
        ep_encryption_failed(ep);
    if ((ep->feature_pending || ep->ping_pending)
        && anchor - ep->feature_start_us > 40000000ull) {
        ep->feature_pending = false;
        ep->ping_pending = false;
        flip_ble_event_t ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = FLIP_BLE_EV_LL_CONTROL;
        ev.reason = 0x08u; /* supervision/procedure timeout */
        ep_emit(ep, &ev);
    }
    return interval_us;
}

static bool ep_instant_due(const flip_ble_radio_endpoint_t *ep)
{
    return (ep->conn_update_pending
            && ep->event_index >= ep->conn_update_instant)
        || (ep->channel_map_pending
            && ep->event_index >= ep->channel_map_instant)
        || (ep->phy_update_pending
            && ep->event_index >= ep->phy_update_instant);
}

static bool ep_busy(const flip_ble_radio_endpoint_t *ep)
{
    return ep->txq_count > 0u
        || (ep->tx_pending_ack && !ep->tx_pending_empty)
        || ep->enc_state == FLIP_BLE_ENC_SETUP
        || ep->feature_pending || ep->ping_pending
        || ep->conn_update_pending || ep->channel_map_pending
        || ep->terminate_pending || ep->length_pending
        || ep->phy_pending || ep->phy_update_pending;
}

/* Run one connection event at its anchor. */
static void link_run_event(flip_ble_radio_link_t *link)
{
    flip_ble_radio_endpoint_t *cen = &link->central;
    flip_ble_radio_endpoint_t *per = &link->peripheral;
    uint64_t anchor = cen->anchor_us;
    uint64_t interval_us = ep_begin_event(cen, anchor);
    (void)ep_begin_event(per, anchor);
    uint64_t timeout_us = (uint64_t)cen->ll.params.timeout
        * 10000u;
    link->now_us = anchor;

    /* Supervision: no valid peer PDU inside the timeout. */
    if (cen->event_index > 1u
        && (anchor - cen->last_rx_us > timeout_us
            || anchor - per->last_rx_us > timeout_us)) {
        link_disconnect_both(link, true);
        return;
    }

    /* Slave latency: the peripheral may skip events while it
     * has nothing to send, up to the negotiated latency. The
     * central still transmits (and retransmits next event);
     * the peripheral simply does not listen. The first event
     * after connect is never skipped. */
    bool instant_due = ep_instant_due(per)
        || per->terminate_rx || cen->terminate_pending;
    if (cen->event_index > 1u && per->txq_count == 0u
        && !instant_due
        && per->latency_skipped < cen->ll.params.latency) {
        per->latency_skipped++;
        cen->stats.events_skipped_latency++;
        per->stats.events_skipped_latency++;
        bool md;
        int air_len = ep_build_air(cen, cen->channel,
                                   link->scratch_air,
                                   FLIP_BLE_RADIO_AIR_MAX, &md);
        if (air_len > 0)
            cen->stats.airtime_us += (uint64_t)air_len * 8u
                + FLIP_BLE_RADIO_IFS_US;
        return;
    }
    per->latency_skipped = 0;

    /* Alternating exchange while either side sets MD. The
     * round bound keeps a pathological queue from spinning
     * inside one event; leftovers go to the next event. */
    for (int round = 0; round < 32; round++) {
        bool md_cen = false, md_per = false, heard;
        heard = link_transmit(link, cen, per, cen->channel,
                              anchor, &md_cen, &md_per);
        if (!heard)
            break; /* peripheral never syncs this event */
        bool md_cen_rx = false;
        heard = link_transmit(link, per, cen, per->channel,
                              anchor, &md_per, &md_cen_rx);
        if (!heard)
            break;
        if (!md_cen && !md_per)
            break;
        if (cen->state != FLIP_BLE_RADIO_CONNECTED
            || per->state != FLIP_BLE_RADIO_CONNECTED)
            break;
    }
    /* Terminate completes once acked (sender) or ack-sent
     * (receiver): both sides drop together. */
    if (cen->terminate_acked || per->terminate_acked
        || cen->terminate_rx || per->terminate_rx) {
        link_disconnect_both(link, false);
        return;
    }
    /* SMP procedure timers advance with modeled time. */
    flip_ble_stack_tick(&cen->stack,
                        (uint32_t)(interval_us / 1000u));
    flip_ble_stack_tick(&per->stack,
                        (uint32_t)(interval_us / 1000u));
}

int flip_ble_radio_link_tick(flip_ble_radio_link_t *link,
                             uint64_t now_us)
{
    if (link == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (link->central.state != FLIP_BLE_RADIO_CONNECTED)
        return FLIP_BLE_RADIO_ERR_STATE;
    int events = 0;
    while (link->central.state == FLIP_BLE_RADIO_CONNECTED
           && link->central.anchor_us <= now_us
           && events < 1000) {
        link_run_event(link);
        events++;
    }
    if (now_us > link->now_us)
        link->now_us = now_us;
    return events;
}

int flip_ble_radio_link_advance(flip_ble_radio_link_t *link,
                                uint64_t delta_us)
{
    if (link == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    return flip_ble_radio_link_tick(link, link->now_us + delta_us);
}

int flip_ble_radio_link_settle(flip_ble_radio_link_t *link,
                               uint32_t max_events)
{
    if (link == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (link->central.state != FLIP_BLE_RADIO_CONNECTED)
        return FLIP_BLE_RADIO_ERR_STATE;
    int events = 0;
    while ((uint32_t)events < max_events) {
        flip_ble_radio_endpoint_t *cen = &link->central;
        flip_ble_radio_endpoint_t *per = &link->peripheral;
        bool busy = ep_busy(cen) || ep_busy(per);
        if (!busy)
            break;
        int ran = flip_ble_radio_link_tick(link, cen->anchor_us);
        if (ran < 0)
            return ran;
        events += ran;
        if (link->central.state != FLIP_BLE_RADIO_CONNECTED)
            break;
    }
    return events;
}

void flip_ble_radio_link_disconnect(flip_ble_radio_link_t *link)
{
    if (link == NULL)
        return;
    link_disconnect_both(link, false);
}

/* ---- single-endpoint drive API (app/chip seam) ---- */

int flip_ble_radio_endpoint_advertise_air(
    flip_ble_radio_endpoint_t *ep,
    const flip_ble_radio_hal_t *hal, uint8_t channel)
{
    if (ep == NULL || hal == NULL || hal->tx_air == NULL
        || channel < 37u || channel > 39u)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (ep->cfg.central
        || ep->state != FLIP_BLE_RADIO_ADVERTISING)
        return FLIP_BLE_RADIO_ERR_STATE;
    uint8_t pdu[2 + FLIP_BLE_ADV_PAYLOAD_MAX];
    int pdu_len = flip_ble_adv_build_ind(
        FLIP_BLE_ADV_IND, &ep->cfg.local_addr,
        ep->cfg.adv_data, ep->cfg.adv_len, pdu, sizeof(pdu));
    if (pdu_len < 0)
        return FLIP_BLE_RADIO_ERR_ARG;
    pdu[0] = (uint8_t)(pdu[0] | 0x20u); /* ChSel: CSA#2 */
    uint8_t air[FLIP_BLE_RADIO_AIR_MAX];
    int air_len = flip_ble_air_encode(FLIP_BLE_ADV_AA,
                                      FLIP_BLE_ADV_CRC_INIT,
                                      channel, pdu,
                                      (uint16_t)pdu_len, air,
                                      sizeof(air));
    if (air_len < 0)
        return FLIP_BLE_RADIO_ERR_ARG;
    int rc = hal->tx_air(hal->ctx, channel, air,
                         (uint16_t)air_len);
    if (rc == FLIP_BLE_RADIO_OK) {
        ep->stats.adv_tx++;
        ep->stats.airtime_us += (uint64_t)air_len * 8u
            + FLIP_BLE_RADIO_IFS_US;
    }
    return rc;
}

void flip_ble_radio_endpoint_connected(
    flip_ble_radio_endpoint_t *ep, const flip_ble_addr_t *peer,
    const flip_ble_ll_data_t *ll, uint64_t anchor_us,
    uint64_t now_us)
{
    if (ep == NULL || peer == NULL || ll == NULL
        || !flip_ble_ll_data_valid(ll))
        return;
    ep_connected(ep, peer, ll, anchor_us, now_us);
}

int flip_ble_radio_endpoint_rx_connect(
    flip_ble_radio_endpoint_t *ep, uint8_t channel,
    const uint8_t *air, uint16_t air_len, uint64_t now_us)
{
    if (ep == NULL || air == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (ep->cfg.central
        || ep->state != FLIP_BLE_RADIO_ADVERTISING)
        return FLIP_BLE_RADIO_ERR_STATE;
    uint8_t pdu[36];
    int n = flip_ble_air_decode(FLIP_BLE_ADV_AA,
                                FLIP_BLE_ADV_CRC_INIT, channel,
                                air, air_len, pdu, sizeof(pdu));
    flip_ble_addr_t init, adv;
    flip_ble_ll_data_t ll;
    if (n < 0 || flip_ble_connect_ind_parse(pdu, (uint16_t)n,
                                            &init, &adv, &ll)
                     != FLIP_BLE_OK)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (memcmp(adv.bytes, ep->cfg.local_addr.bytes,
               FLIP_BLE_ADDR_LEN) != 0
        || adv.random != ep->cfg.local_addr.random)
        return FLIP_BLE_RADIO_ERR_STATE; /* not addressed to us */
    ep->stats.connect_rx++;
    uint64_t anchor = now_us
        + (uint64_t)ll.win_offset * 1250u + 1250u;
    ep_connected(ep, &init, &ll, anchor, now_us);
    return FLIP_BLE_RADIO_OK;
}

int flip_ble_radio_build_connect_air(
    const flip_ble_radio_endpoint_t *central,
    const flip_ble_addr_t *peer, const flip_ble_ll_data_t *ll,
    uint8_t channel, uint8_t *air, uint16_t cap)
{
    if (central == NULL || peer == NULL || ll == NULL
        || air == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    uint8_t pdu[36];
    int pdu_len = flip_ble_connect_ind_build(
        &central->cfg.local_addr, peer, ll, pdu, sizeof(pdu));
    if (pdu_len < 0)
        return FLIP_BLE_RADIO_ERR_ARG;
    return flip_ble_air_encode(FLIP_BLE_ADV_AA,
                               FLIP_BLE_ADV_CRC_INIT, channel,
                               pdu, (uint16_t)pdu_len, air, cap);
}

int flip_ble_radio_endpoint_tx_next(
    flip_ble_radio_endpoint_t *ep,
    const flip_ble_radio_hal_t *hal, uint64_t now_us,
    bool *sent)
{
    if (sent != NULL)
        *sent = false;
    if (ep == NULL || hal == NULL || hal->tx_air == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (ep->state != FLIP_BLE_RADIO_CONNECTED)
        return FLIP_BLE_RADIO_ERR_STATE;
    if (now_us < ep->anchor_us)
        return FLIP_BLE_RADIO_ERR_STATE; /* event not due */
    uint64_t anchor = ep->anchor_us;
    (void)ep_begin_event(ep, anchor);
    uint64_t timeout_us = (uint64_t)ep->ll.params.timeout
        * 10000u;
    if (ep->event_index > 1u
        && anchor - ep->last_rx_us > timeout_us) {
        ep->stats.supervision_timeouts++;
        ep_disconnected(ep);
        return FLIP_BLE_RADIO_ERR_STATE;
    }
    /* Slave latency: peripheral with nothing to send may
     * skip listening this event (never an instant). */
    if (!ep->cfg.central && ep->event_index > 1u
        && ep->txq_count == 0u && !ep_instant_due(ep)
        && !ep->terminate_rx
        && ep->latency_skipped < ep->ll.params.latency) {
        ep->latency_skipped++;
        ep->stats.events_skipped_latency++;
        return FLIP_BLE_RADIO_OK; /* sent stays false */
    }
    ep->latency_skipped = 0;
    /* Snapshot pending-ack/counter state so a HAL refusal
     * (the AC791N stub) rolls back cleanly: the PDU stays
     * queued, its CCM counter unspent, stats uncounted. */
    bool was_pending = ep->tx_pending_ack;
    bool was_empty = ep->tx_pending_empty;
    uint64_t was_tx_counter = ep->tx_counter;
    flip_ble_radio_tx_slot_t *slot = tx_head(ep);
    bool slot_counter_set = slot != NULL && slot->counter_set;
    uint64_t slot_counter = slot != NULL ? slot->counter : 0;
    uint32_t was_pdu_tx = ep->stats.pdu_tx;
    uint32_t was_air_tx = ep->stats.air_tx;
    uint32_t was_empty_tx = ep->stats.empty_tx;
    uint32_t was_retx = ep->stats.pdu_tx_retx;
    /* Air scratch is file-static (pump_scratch_air below is
     * declared later, so this has its own): main-loop only,
     * not reentrant, off the 512 B stack budget. */
    static uint8_t tx_scratch_air[FLIP_BLE_RADIO_AIR_MAX];
    bool md = false;
    int air_len = ep_build_air(ep, ep->channel, tx_scratch_air,
                               sizeof(tx_scratch_air), &md);
    if (air_len < 0)
        return air_len;
    int rc = hal->tx_air(hal->ctx, ep->channel, tx_scratch_air,
                         (uint16_t)air_len);
    if (rc != FLIP_BLE_RADIO_OK) {
        ep->tx_pending_ack = was_pending;
        ep->tx_pending_empty = was_empty;
        ep->tx_counter = was_tx_counter;
        if (slot != NULL) {
            slot->counter_set = slot_counter_set;
            slot->counter = slot_counter;
        }
        ep->stats.pdu_tx = was_pdu_tx;
        ep->stats.air_tx = was_air_tx;
        ep->stats.empty_tx = was_empty_tx;
        ep->stats.pdu_tx_retx = was_retx;
        return rc;
    }
    ep->stats.airtime_us += (uint64_t)air_len * 8u
        + FLIP_BLE_RADIO_IFS_US;
    if (sent != NULL)
        *sent = true;
    return FLIP_BLE_RADIO_OK;
}

bool flip_ble_radio_endpoint_rx_air(
    flip_ble_radio_endpoint_t *ep, uint8_t channel,
    const uint8_t *air, uint16_t air_len, uint64_t now_us)
{
    if (ep == NULL || air == NULL
        || ep->state != FLIP_BLE_RADIO_CONNECTED)
        return false;
    bool md = false;
    return ep_rx_air(ep, channel, air, air_len, now_us, &md);
}

/* Host loopback pump between two endpoints (either may be
 * app-owned). Scratch is file-static: main-loop only, not
 * reentrant, kept off the 512 B stack budget. */
static uint8_t pump_scratch_air[FLIP_BLE_RADIO_AIR_MAX];

static bool pump_transmit(flip_ble_radio_endpoint_t *from,
                          flip_ble_radio_endpoint_t *to,
                          uint64_t anchor, bool *md_from)
{
    int air_len = ep_build_air(from, from->channel,
                               pump_scratch_air,
                               FLIP_BLE_RADIO_AIR_MAX, md_from);
    if (air_len < 0)
        return false;
    from->stats.airtime_us += (uint64_t)air_len * 8u
        + FLIP_BLE_RADIO_IFS_US;
    bool md_to = false;
    return ep_rx_air(to, from->channel, pump_scratch_air,
                     (uint16_t)air_len, anchor, &md_to);
}

int flip_ble_radio_pump_pair(flip_ble_radio_endpoint_t *cen,
                             flip_ble_radio_endpoint_t *per,
                             uint64_t now_us)
{
    if (cen == NULL || per == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (cen->state != FLIP_BLE_RADIO_CONNECTED
        || per->state != FLIP_BLE_RADIO_CONNECTED)
        return FLIP_BLE_RADIO_ERR_STATE;
    int events = 0;
    while (cen->state == FLIP_BLE_RADIO_CONNECTED
           && per->state == FLIP_BLE_RADIO_CONNECTED
           && cen->anchor_us <= now_us && events < 1000) {
        uint64_t anchor = cen->anchor_us;
        uint64_t interval_us = ep_begin_event(cen, anchor);
        (void)ep_begin_event(per, anchor);
        events++;
        uint64_t timeout_us = (uint64_t)cen->ll.params.timeout
            * 10000u;
        if (cen->event_index > 1u
            && (anchor - cen->last_rx_us > timeout_us
                || anchor - per->last_rx_us > timeout_us)) {
            cen->stats.supervision_timeouts++;
            per->stats.supervision_timeouts++;
            ep_disconnected(cen);
            ep_disconnected(per);
            break;
        }
        bool instant_due = ep_instant_due(per)
            || per->terminate_rx || cen->terminate_pending;
        if (cen->event_index > 1u && per->txq_count == 0u
            && !instant_due
            && per->latency_skipped < cen->ll.params.latency) {
            per->latency_skipped++;
            cen->stats.events_skipped_latency++;
            per->stats.events_skipped_latency++;
            bool md = false;
            int air_len = ep_build_air(cen, cen->channel,
                                       pump_scratch_air,
                                       FLIP_BLE_RADIO_AIR_MAX,
                                       &md);
            if (air_len > 0)
                cen->stats.airtime_us += (uint64_t)air_len * 8u
                    + FLIP_BLE_RADIO_IFS_US;
            continue;
        }
        per->latency_skipped = 0;
        for (int round = 0; round < 32; round++) {
            bool md_cen = false, md_per = false;
            if (!pump_transmit(cen, per, anchor, &md_cen))
                break;
            if (!pump_transmit(per, cen, anchor, &md_per))
                break;
            if (!md_cen && !md_per)
                break;
            if (cen->state != FLIP_BLE_RADIO_CONNECTED
                || per->state != FLIP_BLE_RADIO_CONNECTED)
                break;
        }
        if (cen->terminate_acked || per->terminate_acked
            || cen->terminate_rx || per->terminate_rx) {
            ep_disconnected(cen);
            ep_disconnected(per);
            break;
        }
        flip_ble_stack_tick(&cen->stack,
                            (uint32_t)(interval_us / 1000u));
        flip_ble_stack_tick(&per->stack,
                            (uint32_t)(interval_us / 1000u));
    }
    return events;
}

int flip_ble_radio_pump_pair_settle(
    flip_ble_radio_endpoint_t *cen,
    flip_ble_radio_endpoint_t *per, uint32_t max_events)
{
    if (cen == NULL || per == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (cen->state != FLIP_BLE_RADIO_CONNECTED
        || per->state != FLIP_BLE_RADIO_CONNECTED)
        return FLIP_BLE_RADIO_ERR_STATE;
    int events = 0;
    while ((uint32_t)events < max_events
           && (ep_busy(cen) || ep_busy(per))) {
        int ran = flip_ble_radio_pump_pair(cen, per,
                                           cen->anchor_us);
        if (ran < 0)
            return ran;
        events += ran;
        if (cen->state != FLIP_BLE_RADIO_CONNECTED
            || per->state != FLIP_BLE_RADIO_CONNECTED)
            break;
        if (ran == 0)
            break;
    }
    return events;
}
