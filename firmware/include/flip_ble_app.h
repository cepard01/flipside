#ifndef FLIP_BLE_APP_H
#define FLIP_BLE_APP_H
/*
 * flip_ble_app.h — BLE peripheral wired into the app/chip path.
 *
 * This module owns the app's one BLE peripheral endpoint
 * (flip_ble_radio), its GATT/BLE-MIDI server (flip_ble_gatt,
 * feeding flip_app_midi_cc/pc and the editor protocol — the
 * Chocolate Plus footswitch path) and the bonding store
 * persisted in bank journal slot 124 (flip_ble_bond, excluded
 * from editor backup). flip_app_init instantiates it with the
 * opened preset bank, so the chip path carries the real
 * endpoint, bond load/save and CONNECT-screen state; the
 * main loop polls it (flip_ble_app_poll).
 *
 * HONEST SCOPE: the AC791N radio HAL still refuses every
 * transmission (ERR_UNVERIFIED — no hardware-proven baseband
 * driver), so on chip the status is RF_UNVERIFIED with the
 * refused advertising attempts counted; nothing claims to be
 * advertising or connected on real hardware. There is also
 * no entropy source wired yet: flip_app passes a NULL RNG, so
 * pairing/LL encryption refuse honestly until a real RNG
 * exists (tests inject a deterministic double through
 * flip_ble_app_init and drive the endpoint over the host
 * loopback pump, which is where Chocolate-via-BLE, bonding
 * persistence across reboot and bonded re-encryption are
 * proven). The identity address is a fixed locally
 * administered random address until RF/MAC provisioning
 * exists; a stored bond identity, when present, wins.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_ble_radio.h"
#include "flip_ble_bond.h"
#include "flip_bank.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    FLIP_BLE_APP_OFF = 0,        /* not initialised */
    FLIP_BLE_APP_RF_UNVERIFIED,  /* endpoint up, HAL refuses TX */
    FLIP_BLE_APP_ADVERTISING,    /* ADV really transmitted */
    FLIP_BLE_APP_CONNECTED,      /* link up, not encrypted */
    FLIP_BLE_APP_ENCRYPTED,      /* link up, LL encryption on */
    FLIP_BLE_APP_DISCONNECTED    /* was connected, now down */
};

typedef struct {
    uint8_t state;          /* FLIP_BLE_APP_* */
    bool bank_open;         /* bond journal available */
    bool have_rng;          /* entropy wired (pairing possible) */
    bool loopback;          /* host loopback transport in use */
    uint8_t bond_count;     /* stored bonds (slot 124) */
    uint32_t adv_attempts;  /* advertising TX attempts via HAL */
    uint32_t adv_refused;   /* ...refused UNVERIFIED by the HAL */
    uint32_t events;        /* connection events run */
    bool encrypted;
    bool csa2;              /* current connection uses CSA#2 */
    uint8_t phy_tx, phy_rx; /* LL PHY codes (1 = LE 1M) */
    uint16_t max_tx_octets, max_rx_octets; /* effective DLE */
    flip_ble_addr_t local_addr;
    flip_ble_addr_t peer_addr; /* valid when connected */
} flip_ble_app_status_t;

/* (Re)initialise the app BLE peripheral: load bonds from
 * bank slot 124 (bank may be NULL: bonds then live in RAM
 * only and are never journaled), build advertising, init the
 * endpoint (bonding on, supported LL payload 251, GATT
 * BLE-MIDI) and request advertising. random may be NULL
 * (chip today): pairing then refuses honestly. Safe to call
 * again (app reboot / test RNG injection): bond state is
 * reloaded from the bank, never carried in RAM across. */
void flip_ble_app_init(flip_bank_t *bank,
                       flip_ble_random_fn random,
                       void *random_ctx);

/* Main-loop service: while advertising is wanted and the
 * transport is the radio HAL, attempt one ADV_IND per second
 * (37/38/39 rotating) and count refusals. A connected
 * loopback link is pumped by its owner, never here, so the
 * UNVERIFIED HAL can never corrupt a live loopback event.
 * After a disconnect, advertising is re-requested. */
void flip_ble_app_poll(uint32_t now_ms);

const flip_ble_app_status_t *flip_ble_app_status(void);
/* Short CONNECT/SYSTEM-screen words for the status state:
 * "RF UNVERIF", "ADVERTISE", "CONNECTED", "ENCRYPTED",
 * "DISCONN", "OFF". Never claims more than the state. */
const char *flip_ble_app_state_name(void);

/* The app-owned peripheral endpoint (host loopback pump,
 * tests, future baseband driver). NULL before init. */
flip_ble_radio_endpoint_t *flip_ble_app_endpoint(void);
flip_ble_gatt_t *flip_ble_app_gatt(void);
const flip_ble_bond_store_t *flip_ble_app_bonds(void);

/* Host loopback connect: a virtual central (Chocolate Plus /
 * phone model) connects to the app peripheral over modeled
 * air packets — CONNECT_IND through the real parse path,
 * then flip_ble_radio_pump_pair_settle drives events. Marks
 * the transport loopback so flip_ble_app_poll stays out.
 * Returns FLIP_BLE_RADIO_OK or a negative error. The caller
 * owns the central endpoint and its RNG/ATT sink. */
int flip_ble_app_loopback_connect(
    flip_ble_radio_endpoint_t *central,
    const flip_ble_ll_data_t *ll, uint64_t now_us);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_BLE_APP_H */
