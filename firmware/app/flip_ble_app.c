/*
 * flip_ble_app.c — BLE peripheral wired into the app/chip
 * path. See flip_ble_app.h for provenance and honest scope:
 * endpoint + GATT + bond journal live in the app, the
 * AC791N HAL refuses every transmission, CONNECT shows the
 * real state, and Chocolate Plus over BLE is proven on the
 * host loopback pump.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_app.h"
#include "flip_app.h" /* KEYS controller disconnect event */
#include <string.h>

/* Endpoint + bonds live in plain .bss (the 72 KiB RAM window),
 * not POOL: POOL capacity is 368,384 B (app.ld 0x59F00, not
 * 368 KiB) and flip_fx + fb + loop_buf leave only ~320 B of it
 * free, while cross .bss uses ~31 KiB of 72 KiB. QA audit
 * 2026-12-25, docs/memory-map.md. Both regions are zeroed at
 * boot (hal_jieli.c flip_cstart), so semantics are unchanged. */
static flip_ble_radio_endpoint_t ble_ep;
static flip_ble_bond_store_t ble_bonds;
static flip_ble_gatt_t ble_gatt;
static uint8_t ble_adv[FLIP_BLE_ADV_DATA_MAX];
static uint8_t ble_adv_len;
static flip_ble_app_status_t ble_status;
static bool ble_ready;
static bool ble_loopback;
static bool ble_was_connected;
static uint32_t ble_last_adv_ms;
static uint8_t ble_adv_channel; /* 37..39 rotation */
static flip_bank_t *ble_bank;

/* Fixed locally administered random identity until RF/MAC
 * provisioning exists (top two bits 11 = static random).
 * A stored bond identity wins over this placeholder. */
static const flip_ble_addr_t ble_default_addr = {
    { 0xDE, 0x51, 0x50, 0x49, 0x4C, 0xC7 }, true
};

static void ble_refresh_status(void)
{
    ble_status.bank_open = ble_bank != NULL;
    ble_status.have_rng = ble_ep.cfg.random != NULL;
    ble_status.loopback = ble_loopback;
    ble_status.bond_count = ble_bonds.count;
    ble_status.events = ble_ep.stats.events;
    ble_status.encrypted = flip_ble_radio_encrypted(&ble_ep);
    ble_status.csa2 = ble_ep.ll.ch_sel;
    ble_status.phy_tx = ble_ep.phy_tx;
    ble_status.phy_rx = ble_ep.phy_rx;
    ble_status.max_tx_octets = ble_ep.eff_tx_octets;
    ble_status.max_rx_octets = ble_ep.eff_rx_octets;
    ble_status.local_addr = ble_ep.cfg.local_addr;
    ble_status.peer_addr = ble_ep.peer_addr;
    if (!ble_ready)
        ble_status.state = FLIP_BLE_APP_OFF;
    else if (ble_ep.state == FLIP_BLE_RADIO_CONNECTED)
        ble_status.state = ble_status.encrypted
            ? FLIP_BLE_APP_ENCRYPTED : FLIP_BLE_APP_CONNECTED;
    else if (ble_was_connected
             && ble_ep.state == FLIP_BLE_RADIO_DISCONNECTED)
        ble_status.state = FLIP_BLE_APP_DISCONNECTED;
    else if (ble_ep.stats.adv_tx > 0u)
        ble_status.state = FLIP_BLE_APP_ADVERTISING;
    else
        /* Endpoint up and advertising requested, but no
         * ADV_IND has ever really been transmitted: the
         * AC791N HAL refuses. Say exactly that. */
        ble_status.state = FLIP_BLE_APP_RF_UNVERIFIED;
}

void flip_ble_app_init(flip_bank_t *bank,
                       flip_ble_random_fn random,
                       void *random_ctx)
{
    ble_bank = bank;
    ble_loopback = false;
    ble_was_connected = false;
    ble_last_adv_ms = 0;
    ble_adv_channel = 37;
    memset(&ble_status, 0, sizeof(ble_status));

    /* Bonds first: the stored local identity (if any) is
     * the address we advertise with. Corrupt/absent record
     * loads empty — pair again, never invented keys. The
     * endpoint's own 768 B scratch doubles as load scratch
     * (endpoint is re-initialised right after). */
    flip_ble_bond_store_init(&ble_bonds);
    if (bank != NULL)
        (void)flip_ble_bond_load(&ble_bonds, bank,
                                 ble_ep.bond_scratch);

    flip_ble_gatt_init(&ble_gatt, NULL, NULL, "FLIPSIDE",
                       FLIP_BLE_GATT_MTU_MAX);
    int adv_len = flip_ble_gatt_build_advertising(
        &ble_gatt, ble_adv, sizeof(ble_adv));
    ble_adv_len = adv_len > 0 ? (uint8_t)adv_len : 0u;

    flip_ble_radio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.central = false;
    cfg.local_addr = ble_bonds.have_local_irk
        ? ble_bonds.local_identity : ble_default_addr;
    cfg.adv_data = ble_adv;
    cfg.adv_len = ble_adv_len;
    /* Supported ceiling for DLE; effective starts at 27. */
    cfg.ll_payload_max = FLIP_BLE_LL_PAYLOAD_MAX;
    cfg.random = random;
    cfg.random_ctx = random_ctx;
    cfg.gatt = &ble_gatt;
    cfg.bonding = true;
    /* LE Secure Connections (Just Works, no MITM) offered by
     * default now that f4/f5/f6 are pinned to the spec's
     * Appendix D sample data; a peer without the SC bit
     * still pairs legacy, and with no RNG wired the SC bit
     * is not claimed at all (sc_ready in flip_ble_stack). */
    cfg.secure_connections = true;
    cfg.bond_store = &ble_bonds;
    cfg.bond_bank = bank; /* NULL: RAM-only, never journaled */
    flip_ble_radio_init(&ble_ep, &cfg);
    (void)flip_ble_radio_start_advertising(&ble_ep);
    ble_ready = true;
    ble_refresh_status();
}

void flip_ble_app_poll(uint32_t now_ms)
{
    if (!ble_ready)
        return;
    if (ble_ep.state == FLIP_BLE_RADIO_CONNECTED)
        ble_was_connected = true;
    if (ble_ep.state == FLIP_BLE_RADIO_DISCONNECTED
        && ble_was_connected && !ble_loopback) {
        /* Link dropped: want advertising again. If the peer
         * was a MIDI keyboard that auto-entered dedicated
         * KEYS, this exits it (no-op otherwise). */
        ble_was_connected = false;
        flip_app_keys_controller_event(FLIP_KEYS_SRC_BLE, false);
        (void)flip_ble_radio_start_advertising(&ble_ep);
    }
    if (!ble_loopback
        && ble_ep.state == FLIP_BLE_RADIO_ADVERTISING
        && (uint32_t)(now_ms - ble_last_adv_ms) >= 1000u) {
        ble_last_adv_ms = now_ms;
        ble_status.adv_attempts++;
        int rc = flip_ble_radio_endpoint_advertise_air(
            &ble_ep, flip_ble_radio_ac791n_hal(),
            ble_adv_channel);
        if (rc == FLIP_BLE_RADIO_ERR_UNVERIFIED)
            ble_status.adv_refused++;
        ble_adv_channel = ble_adv_channel >= 39u
            ? 37u : (uint8_t)(ble_adv_channel + 1u);
    }
    ble_refresh_status();
}

const flip_ble_app_status_t *flip_ble_app_status(void)
{
    if (ble_ready) {
        if (ble_ep.state == FLIP_BLE_RADIO_CONNECTED)
            ble_was_connected = true;
        ble_refresh_status();
    }
    return &ble_status;
}

const char *flip_ble_app_state_name(void)
{
    switch (flip_ble_app_status()->state) {
    case FLIP_BLE_APP_RF_UNVERIFIED: return "RF UNVERIF";
    case FLIP_BLE_APP_ADVERTISING:   return "ADVERTISE";
    case FLIP_BLE_APP_CONNECTED:     return "CONNECTED";
    case FLIP_BLE_APP_ENCRYPTED:     return "ENCRYPTED";
    case FLIP_BLE_APP_DISCONNECTED:  return "DISCONN";
    default:                         return "OFF";
    }
}

flip_ble_radio_endpoint_t *flip_ble_app_endpoint(void)
{
    return ble_ready ? &ble_ep : NULL;
}

flip_ble_gatt_t *flip_ble_app_gatt(void)
{
    return ble_ready ? &ble_gatt : NULL;
}

const flip_ble_bond_store_t *flip_ble_app_bonds(void)
{
    return &ble_bonds;
}

int flip_ble_app_loopback_connect(
    flip_ble_radio_endpoint_t *central,
    const flip_ble_ll_data_t *ll, uint64_t now_us)
{
    if (!ble_ready || central == NULL || ll == NULL)
        return FLIP_BLE_RADIO_ERR_ARG;
    if (ble_ep.state != FLIP_BLE_RADIO_ADVERTISING)
        return FLIP_BLE_RADIO_ERR_STATE;
    uint8_t air[FLIP_BLE_RADIO_AIR_MAX];
    int air_len = flip_ble_radio_build_connect_air(
        central, &ble_ep.cfg.local_addr, ll, 37, air,
        sizeof(air));
    if (air_len < 0)
        return air_len;
    int rc = flip_ble_radio_endpoint_rx_connect(
        &ble_ep, 37, air, (uint16_t)air_len, now_us);
    if (rc != FLIP_BLE_RADIO_OK)
        return rc;
    central->stats.connect_tx++;
    uint64_t anchor = now_us
        + (uint64_t)ll->win_offset * 1250u + 1250u;
    flip_ble_radio_endpoint_connected(central,
                                      &ble_ep.cfg.local_addr,
                                      ll, anchor, now_us);
    ble_loopback = true;
    ble_was_connected = true;
    ble_refresh_status();
    return FLIP_BLE_RADIO_OK;
}
