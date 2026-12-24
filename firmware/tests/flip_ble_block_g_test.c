/*
 * flip_ble_block_g_test.c — BLE endpoint wired into the
 * app/chip path (block G): CONNECT real state, bond journal
 * on the app path, Chocolate Plus via host loopback, CSA#2,
 * PHY/data-length procedures.
 *
 * Real app + emulator HAL flash (like flip_bank_app_test):
 * flip_app_init instantiates the BLE peripheral with the
 * opened bank; the AC791N HAL refuses advertising and the
 * status says RF_UNVERIFIED. A virtual central (Chocolate
 * Plus model) then connects over modeled air packets
 * (CONNECT_IND ChSel -> CSA#2), exchanges data length and
 * PHY (1M only, 2M refused), pairs LE Secure Connections
 * with bonding (journaled
 * to slot 124), and its encrypted CC21/CC20 footswitch
 * presses move the app preset. After a simulated reboot the
 * bond reloads from the journal and the central re-encrypts
 * without pairing. RNG is a deterministic test double, not
 * entropy. CSA#2 is pinned to the Core Specification sample
 * sequence (AA 0x8E89BED6, full map, events 0..3).
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <string.h>
#include "flip_hal.h"
#include "flip_app.h"
#include "flip_ble_app.h"
#include "../emu/flip_emu.h"

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failures++; } \
    else printf("  ok: %s\n", msg); \
} while (0)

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
    int pairing_complete, length, phy;
    bool sc;
    uint16_t max_tx, max_rx;
    uint8_t phy_tx, phy_rx;
} evcap_t;
static void ev_capture(void *ctx, const flip_ble_event_t *ev)
{
    evcap_t *e = ctx;
    if (ev->type == FLIP_BLE_EV_PAIRING_COMPLETE) {
        e->pairing_complete++;
        e->sc = ev->secure_connections;
    }
    if (ev->type == FLIP_BLE_EV_LL_LENGTH) {
        e->length++;
        e->max_tx = ev->max_tx_octets;
        e->max_rx = ev->max_rx_octets;
    }
    if (ev->type == FLIP_BLE_EV_LL_PHY) {
        e->phy++;
        e->phy_tx = ev->phy_tx;
        e->phy_rx = ev->phy_rx;
    }
}

static flip_ble_ll_data_t test_ll(bool ch_sel)
{
    flip_ble_ll_data_t ll;
    memset(&ll, 0, sizeof(ll));
    ll.access_address = 0x9E3779B1u;
    ll.crc_init = 0xA1B2C3u;
    ll.win_size = 2;
    ll.win_offset = 0;
    ll.params.interval = 24;  /* 30 ms */
    ll.params.latency = 0;
    ll.params.timeout = 200;  /* 2 s */
    memset(ll.channel_map, 0xFF, 5);
    ll.channel_map[4] = 0x1F; /* channels 0..36 */
    ll.hop = 5;
    ll.sca = 0;
    ll.ch_sel = ch_sel;
    return ll;
}

static void test_csa2(void)
{
    printf("CSA#2\n");
    uint8_t full[5] = { 0xFF, 0xFF, 0xFF, 0xFF, 0x1F };
    static const uint8_t want[4] = { 25, 20, 6, 21 };
    for (uint16_t ec = 0; ec < 4; ec++)
        CHECK(flip_ble_radio_csa2_channel(0x8E89BED6u, ec, full)
                  == want[ec],
              "CSA#2 spec sample sequence");
    /* Sparse map: every result lands on a used channel and
     * both endpoints (same inputs) agree by construction. */
    uint8_t sparse[5] = { 0x01, 0, 0, 0, 0x10 }; /* 0 and 36 */
    bool sparse_ok = true;
    for (uint16_t ec = 0; ec < 200; ec++) {
        uint8_t ch = flip_ble_radio_csa2_channel(0x12345678u,
                                                 ec, sparse);
        if (ch != 0 && ch != 36)
            sparse_ok = false;
    }
    CHECK(sparse_ok, "CSA#2 remap stays in sparse map");
    /* CONNECT_IND ChSel round-trips through build/parse. */
    flip_ble_addr_t init = { { 1, 2, 3, 4, 5, 0xC0 }, true };
    flip_ble_addr_t adv = { { 6, 7, 8, 9, 10, 0xC1 }, true };
    flip_ble_ll_data_t ll = test_ll(true), parsed;
    uint8_t pdu[36];
    int n = flip_ble_connect_ind_build(&init, &adv, &ll, pdu,
                                       sizeof(pdu));
    flip_ble_addr_t pi, pa;
    CHECK(n == 36 && (pdu[0] & 0x20u) != 0u
          && flip_ble_connect_ind_parse(pdu, (uint16_t)n,
                                        &pi, &pa, &parsed)
                 == FLIP_BLE_OK
          && parsed.ch_sel,
          "CONNECT_IND ChSel set and parsed (CSA#2)");
    ll.ch_sel = false;
    n = flip_ble_connect_ind_build(&init, &adv, &ll, pdu,
                                   sizeof(pdu));
    CHECK(n == 36 && (pdu[0] & 0x20u) == 0u
          && flip_ble_connect_ind_parse(pdu, (uint16_t)n,
                                        &pi, &pa, &parsed)
                 == FLIP_BLE_OK
          && !parsed.ch_sel,
          "CONNECT_IND without ChSel stays CSA#1");
}

/* HAL refusal rollback on a standalone connected endpoint:
 * tx_next through the AC791N stub must not lose the queued
 * PDU, spend a CCM counter, or count a transmission. */
static void test_tx_next_refusal(void)
{
    printf("endpoint drive API refusal\n");
    static flip_ble_radio_endpoint_t cen, per;
    flip_ble_radio_config_t ccfg, pcfg;
    memset(&ccfg, 0, sizeof(ccfg));
    memset(&pcfg, 0, sizeof(pcfg));
    ccfg.local_addr.bytes[5] = 0xC0;
    ccfg.local_addr.random = true;
    pcfg.local_addr.bytes[5] = 0xC1;
    pcfg.local_addr.random = true;
    ccfg.central = true;
    flip_ble_radio_init(&cen, &ccfg);
    flip_ble_radio_init(&per, &pcfg);
    CHECK(flip_ble_radio_start_advertising(&per)
              == FLIP_BLE_RADIO_OK, "peripheral advertising");
    /* Advertise through the AC791N HAL: refused, uncounted. */
    CHECK(flip_ble_radio_endpoint_advertise_air(
              &per, flip_ble_radio_ac791n_hal(), 37)
              == FLIP_BLE_RADIO_ERR_UNVERIFIED
          && per.stats.adv_tx == 0,
          "ADV_IND refused UNVERIFIED, never counted sent");
    flip_ble_ll_data_t ll = test_ll(true);
    uint8_t air[FLIP_BLE_RADIO_AIR_MAX];
    int air_len = flip_ble_radio_build_connect_air(
        &cen, &pcfg.local_addr, &ll, 37, air, sizeof(air));
    CHECK(air_len > 0
          && flip_ble_radio_endpoint_rx_connect(
                 &per, 37, air, (uint16_t)air_len, 1000000)
                 == FLIP_BLE_RADIO_OK
          && per.state == FLIP_BLE_RADIO_CONNECTED
          && per.ll.ch_sel,
          "rx_connect parses CONNECT_IND, CSA#2 armed");
    uint8_t pdu[5] = { FLIP_BLE_LLID_START, 3, 4, 0, 0x52 };
    CHECK(flip_ble_radio_queue_pdu(&per, pdu, sizeof(pdu))
              == FLIP_BLE_RADIO_OK, "PDU queued");
    bool sent = true;
    int rc = flip_ble_radio_endpoint_tx_next(
        &per, flip_ble_radio_ac791n_hal(), per.anchor_us,
        &sent);
    CHECK(rc == FLIP_BLE_RADIO_ERR_UNVERIFIED && !sent
          && per.txq_count == 1 && !per.tx_pending_ack
          && per.stats.pdu_tx == 0 && per.stats.air_tx == 0,
          "tx_next refusal rolls back queue/stats/pending");
}

static void boot_fresh(void)
{
    flip_emu_set_headless(true);
    flip_emu_set_flash_persistent(false);
    flip_hal_deinit();
    (void)flip_hal_init();
    flip_app_init();
}
static void reboot(void)
{
    flip_emu_set_flash_persistent(true);
    flip_hal_deinit();
    (void)flip_hal_init();
    flip_app_init();
}

/* Virtual Chocolate Plus central: bonding on, RAM bond
 * store (its journal would be its own device), 251 ceiling. */
static flip_ble_bond_store_t cen_bonds;
static void central_init(flip_ble_radio_endpoint_t *cen,
                         rng_double_t *rng, evcap_t *ev)
{
    flip_ble_radio_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.central = true;
    cfg.local_addr.bytes[0] = 0xC1;
    cfg.local_addr.bytes[5] = 0xC0;
    cfg.local_addr.random = true;
    cfg.ll_payload_max = FLIP_BLE_LL_PAYLOAD_MAX;
    cfg.random = rng_double;
    cfg.random_ctx = rng;
    cfg.bonding = true;
    cfg.secure_connections = true; /* app offers SC by default */
    cfg.bond_store = &cen_bonds;
    cfg.stack_event = ev_capture;
    cfg.stack_event_ctx = ev;
    flip_ble_radio_init(cen, &cfg);
}

static void att_write_cc(flip_ble_radio_endpoint_t *cen,
                         uint8_t cc, uint8_t value)
{
    uint8_t write[8] = { 0x52, 0x08, 0x00, 0x80, 0x80,
                         0xB0, cc, value };
    (void)flip_ble_stack_tx_att(&cen->stack, write,
                                sizeof(write));
}

int main(void)
{
    test_csa2();
    test_tx_next_refusal();

    printf("app/chip wiring + Chocolate loopback\n");
    boot_fresh();
    const flip_ble_app_status_t *st = flip_ble_app_status();
    CHECK(st->state == FLIP_BLE_APP_RF_UNVERIFIED
          && strcmp(flip_ble_app_state_name(), "RF UNVERIF") == 0,
          "CONNECT state honest after app init: RF UNVERIF");
    CHECK(st->bank_open && st->bond_count == 0 && !st->have_rng
          && flip_ble_app_endpoint() != NULL
          && flip_ble_app_endpoint()->state
                 == FLIP_BLE_RADIO_ADVERTISING,
          "endpoint in app, bond journal open, no RNG claimed");
    uint32_t attempts = st->adv_attempts;
    flip_ble_app_poll(100000);
    flip_ble_app_poll(100500); /* inside 1 s throttle */
    st = flip_ble_app_status();
    CHECK(st->adv_attempts == attempts + 1
          && st->adv_refused == st->adv_attempts,
          "poll attempts ADV via HAL, refusal counted");
    (void)flip_app_main_iter(); /* poll wired into main loop */

    /* Inject test RNG (chip has none yet) and connect the
     * virtual Chocolate Plus over CSA#2 loopback. */
    rng_double_t rng_p = { 0x9abcdef1u, 0 };
    rng_double_t rng_c = { 0x12345678u, 0 };
    flip_ble_app_init(flip_app_bank(), rng_double, &rng_p);
    CHECK(flip_ble_app_status()->have_rng
          && flip_ble_app_status()->state
                 == FLIP_BLE_APP_RF_UNVERIFIED,
          "RNG injection does not fake RF");
    flip_ble_bond_store_init(&cen_bonds);
    static flip_ble_radio_endpoint_t cen;
    evcap_t ev_c = { 0 };
    central_init(&cen, &rng_c, &ev_c);
    flip_ble_radio_endpoint_t *per = flip_ble_app_endpoint();
    flip_ble_ll_data_t ll = test_ll(true);
    CHECK(flip_ble_app_loopback_connect(&cen, &ll, 2000000)
              == FLIP_BLE_RADIO_OK,
          "Chocolate central connects via loopback");
    st = flip_ble_app_status();
    CHECK(st->state == FLIP_BLE_APP_CONNECTED && st->csa2
          && st->loopback && st->max_tx_octets == 27,
          "status CONNECTED, CSA#2, DLE still 27");
    /* First events hop on the CSA#2 sequence, both sides. */
    bool hop_ok = true;
    for (uint16_t ec = 0; ec < 4; ec++) {
        (void)flip_ble_radio_pump_pair(&cen, per, cen.anchor_us);
        uint8_t want = flip_ble_radio_csa2_channel(
            ll.access_address, ec, ll.channel_map);
        if (cen.channel != want || per->channel != want)
            hop_ok = false;
    }
    CHECK(hop_ok, "connection events hop CSA#2 both sides");

    /* Data-length exchange: 27 -> 251 both directions. */
    CHECK(flip_ble_radio_request_data_length(&cen)
              == FLIP_BLE_RADIO_OK, "DLE request queued");
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(cen.eff_tx_octets == 251 && cen.eff_rx_octets == 251
          && per->eff_tx_octets == 251
          && per->eff_rx_octets == 251
          && ev_c.length >= 1 && ev_c.max_tx == 251,
          "DLE negotiated 251/251, event emitted");
    CHECK(per->stack.cfg.ll_payload_max == 251,
          "stack fragmentation follows effective maxTx");
    /* Length violation: shrink peer ceiling, send long PDU. */
    per->eff_rx_octets = 27;
    uint8_t big[40];
    memset(big, 0x52, sizeof(big));
    big[1] = 0x08;
    (void)flip_ble_stack_tx_att(&cen.stack, big, sizeof(big));
    flip_ble_radio_pump_pair(&cen, per, cen.anchor_us);
    CHECK(per->stats.length_violations >= 1,
          "oversize PDU dropped as length violation");
    per->eff_rx_octets = 251;
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(cen.txq_count == 0,
          "retransmit accepted once ceiling restored");

    /* PHY procedure: 2M refused locally, 1M executed. */
    CHECK(flip_ble_radio_request_phy(
              &cen, FLIP_BLE_PHY_MASK_2M, FLIP_BLE_PHY_MASK_1M)
              == FLIP_BLE_RADIO_ERR_UNVERIFIED
          && cen.txq_count == 0,
          "2M PHY request refused, nothing queued");
    CHECK(flip_ble_radio_request_phy(
              per, FLIP_BLE_PHY_MASK_1M, FLIP_BLE_PHY_MASK_1M)
              == FLIP_BLE_RADIO_OK,
          "peripheral PHY_REQ (1M) queued");
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(cen.phy_tx == 1 && per->phy_tx == 1
          && cen.stats.ll_phy_updates >= 1
          && per->stats.ll_phy_updates >= 1,
          "PHY update applied at instant, stays 1M");
    uint8_t phy2m[7] = { FLIP_BLE_LLID_CONTROL, 5,
                         FLIP_BLE_LL_PHY_UPDATE_IND,
                         2, 2, 0, 0 };
    /* Instant field filled below is irrelevant: PHY value
     * is rejected before the instant is considered. */
    CHECK(flip_ble_radio_queue_pdu(&cen, phy2m, sizeof(phy2m))
              == FLIP_BLE_RADIO_OK, "raw 2M update queued");
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(per->stats.ll_phy_rejects >= 1 && per->phy_tx == 1,
          "peer 2M PHY_UPDATE_IND rejected on wire");

    /* ATT MTU + CCCD, then bonding pairing + encryption. */
    static const uint8_t mtu_req[3] = { 0x02, 100, 0x00 };
    (void)flip_ble_stack_tx_att(&cen.stack, mtu_req, 3);
    static const uint8_t cccd_on[5] = {
        0x12, 0x09, 0x00, 0x01, 0x00 };
    (void)flip_ble_stack_tx_att(&cen.stack, cccd_on, 5);
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(flip_ble_gatt_mtu(flip_ble_app_gatt()) == 100
          && flip_ble_gatt_notify_enabled(flip_ble_app_gatt()),
          "GATT MTU/CCCD over app endpoint");
    CHECK(flip_ble_stack_start_pairing(&cen.stack)
              == FLIP_BLE_OK, "pairing starts");
    flip_ble_radio_pump_pair_settle(&cen, per, 100);
    st = flip_ble_app_status();
    CHECK(ev_c.pairing_complete == 1 && ev_c.sc
          && flip_ble_radio_encrypted(&cen)
          && flip_ble_radio_encrypted(per)
          && st->state == FLIP_BLE_APP_ENCRYPTED,
          "SC bonding pairing + LL encryption, status ENCRYPTED");
    CHECK(st->bond_count == 1
          && per->stats.bonds_saved >= 1
          && per->stats.bond_save_failures == 0,
          "bond journaled to slot 124 on app path");
    CHECK(per->stack.cfg.ll_payload_max == 251 - 4,
          "fragmentation leaves MIC room when encrypted");

    /* Chocolate Plus footswitches over encrypted BLE-MIDI:
     * CC21 = FOOT B (PRESET +), CC20 = FOOT A (PRESET -). */
    CHECK(flip_preset_slot == 0, "preset slot 0 before Chocolate");
    att_write_cc(&cen, 21, 127);
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(flip_preset_slot == 1,
          "Chocolate CC21 press moves preset +1 via BLE");
    att_write_cc(&cen, 20, 127);
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(flip_preset_slot == 0,
          "Chocolate CC20 press moves preset -1 via BLE");
    att_write_cc(&cen, 21, 0); /* release: ignored */
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(flip_preset_slot == 0, "footswitch release ignored");

    /* Terminate, then reboot: bond must reload from journal. */
    CHECK(flip_ble_radio_terminate(&cen, 0x13)
              == FLIP_BLE_RADIO_OK, "terminate queued");
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(flip_ble_app_status()->state
              == FLIP_BLE_APP_DISCONNECTED,
          "status DISCONNECTED after terminate");
    reboot();
    st = flip_ble_app_status();
    CHECK(st->state == FLIP_BLE_APP_RF_UNVERIFIED
          && st->bond_count == 1 && !st->have_rng,
          "after reboot bond reloads from slot 124");
    CHECK(flip_preset_slot == 0, "preset back to slot 0");

    /* Bonded reconnect: re-encrypt without pairing. */
    rng_double_t rng_p2 = { 0x13579bdfu, 0 };
    rng_double_t rng_c2 = { 0x2468ace0u, 0 };
    flip_ble_app_init(flip_app_bank(), rng_double, &rng_p2);
    evcap_t ev_c2 = { 0 };
    central_init(&cen, &rng_c2, &ev_c2); /* same cen_bonds */
    per = flip_ble_app_endpoint();
    CHECK(flip_ble_app_loopback_connect(&cen, &ll, 5000000)
              == FLIP_BLE_RADIO_OK,
          "bonded central reconnects");
    CHECK(flip_ble_radio_reencrypt_bonded(&cen)
              == FLIP_BLE_RADIO_OK,
          "bonded re-encryption starts from stored LTK");
    flip_ble_radio_pump_pair_settle(&cen, per, 100);
    CHECK(ev_c2.pairing_complete == 0
          && flip_ble_radio_encrypted(&cen)
          && flip_ble_radio_encrypted(per)
          && flip_ble_app_status()->state
                 == FLIP_BLE_APP_ENCRYPTED,
          "re-encrypted without re-pairing");
    att_write_cc(&cen, 21, 127);
    flip_ble_radio_pump_pair_settle(&cen, per, 50);
    CHECK(flip_preset_slot == 1,
          "Chocolate works after bonded reconnect");

    printf("flip_ble_block_g_test: %s\n",
           failures ? "FAILURES" : "all checks passed");
    return failures ? 1 : 0;
}
