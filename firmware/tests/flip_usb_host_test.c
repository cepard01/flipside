/*
 * flip_usb_host_test.c — offline tests for the USB OTG/host
 * model (flip_usb_host): facts gate, descriptor parsing,
 * enumeration over a virtual bus, MIDI bulk path, error and
 * disconnect handling. The virtual device below is a test
 * fixture with hand-built descriptors, not a claim about any
 * real product.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_usb_host.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); \
        failures++; \
    } \
} while (0)

/* ---- descriptor fixtures ------------------------------------ */
/* MIDI footswitch-like device: audio control IF0, MIDI
 * streaming IF1 (class 1 subclass 3) bulk EP 0x81/0x01. */
static const uint8_t dev_midi[18] = {
    18, 1, 0x00, 0x02, 0, 0, 0, 64,
    0x34, 0x12, 0x78, 0x56, 0x00, 0x01, 1, 2, 3, 1
};
static const uint8_t cfg_midi[] = {
    9, 2, 32, 0, 2, 1, 0, 0x80, 50,          /* 100 mA */
    9, 4, 0, 0, 0, 1, 1, 0, 0,               /* IF0 audio ctl */
    9, 4, 1, 0, 2, 1, 3, 0, 0,               /* IF1 MIDI */
    /* (config total patched below: 9+9+9+7+7 = 41) */
    7, 5, 0x81, 2, 64, 0, 0,
    7, 5, 0x01, 2, 64, 0, 0
};
/* HID + mass-storage composite, 500 mA, no MIDI. */
static const uint8_t cfg_hid_msc[] = {
    9, 2, 41, 0, 2, 1, 0, 0x80, 250,         /* 500 mA */
    9, 4, 0, 0, 1, 3, 1, 1, 0,               /* IF0 HID */
    7, 5, 0x81, 3, 8, 0, 10,                 /* interrupt IN */
    9, 4, 1, 0, 2, 8, 6, 0x50, 0,            /* IF1 MSC */
    7, 5, 0x82, 2, 64, 0, 0
};

/* ---- virtual bus device ------------------------------------- */
typedef struct {
    const uint8_t *dev;
    const uint8_t *cfg;
    uint16_t cfg_len;
    int nak_first;        /* NAK the next N control transfers */
    int stall_at;         /* stall control transfer #N (-1 off) */
    int drop_at;          /* disconnect at control #N (-1 off) */
    int control_count;
    uint8_t address;
    uint8_t config;
    uint8_t in_queue[16];
    uint16_t in_len;
    int in_nak;
    uint8_t out_last[4];
    int out_count;
    int out_nak_forever;
} vdev_t;

static flip_usb_bus_result_t v_control(void *ctx,
                                       const uint8_t setup[8],
                                       uint8_t *buf, uint16_t len,
                                       uint16_t *actual)
{
    vdev_t *v = ctx;
    int n = v->control_count++;
    if (v->nak_first > 0) {
        v->nak_first--;
        return FLIP_USB_BUS_NAK;
    }
    if (n == v->stall_at)
        return FLIP_USB_BUS_STALL;
    if (n == v->drop_at)
        return FLIP_USB_BUS_DISCONNECT;
    *actual = 0;
    if (setup[1] == 6 && setup[3] == 1) {          /* device */
        uint16_t want = (uint16_t)(setup[6] | (setup[7] << 8));
        uint16_t give = want < 18 ? want : 18;
        if (give > len) give = len;
        memcpy(buf, v->dev, give);
        *actual = give;
        return FLIP_USB_BUS_OK;
    }
    if (setup[1] == 6 && setup[3] == 2) {          /* config */
        uint16_t want = (uint16_t)(setup[6] | (setup[7] << 8));
        uint16_t give = want < v->cfg_len ? want : v->cfg_len;
        if (give > len) give = len;
        memcpy(buf, v->cfg, give);
        *actual = give;
        return FLIP_USB_BUS_OK;
    }
    if (setup[1] == 5) {                           /* SET_ADDRESS */
        v->address = setup[2];
        return FLIP_USB_BUS_OK;
    }
    if (setup[1] == 9) {                           /* SET_CONFIG */
        v->config = setup[2];
        return FLIP_USB_BUS_OK;
    }
    return FLIP_USB_BUS_STALL;
}

static flip_usb_bus_result_t v_bulk_in(void *ctx, uint8_t ep,
                                       uint8_t *buf, uint16_t cap,
                                       uint16_t *actual)
{
    vdev_t *v = ctx;
    (void)ep;
    if (v->in_nak || v->in_len == 0)
        return FLIP_USB_BUS_NAK;
    uint16_t give = v->in_len < cap ? v->in_len : cap;
    memcpy(buf, v->in_queue, give);
    *actual = give;
    v->in_len = 0;
    return FLIP_USB_BUS_OK;
}

static flip_usb_bus_result_t v_bulk_out(void *ctx, uint8_t ep,
                                        const uint8_t *buf,
                                        uint16_t len)
{
    vdev_t *v = ctx;
    (void)ep;
    if (v->out_nak_forever)
        return FLIP_USB_BUS_NAK;
    if (len == 4)
        memcpy(v->out_last, buf, 4);
    v->out_count++;
    return FLIP_USB_BUS_OK;
}

static flip_usb_host_facts_t good_facts(void)
{
    flip_usb_host_facts_t f;
    memset(&f, 0, sizeof(f));
    f.id_pin_known = true;
    f.id_grounded = true;
    f.vbus_drive_known = true;
    f.vbus_drive_ok = true;
    f.vbus_budget_ma = 500;
    f.host_regs_known = true;
    return f;
}

static void vdev_init(vdev_t *v, const uint8_t *cfg, uint16_t cfg_len)
{
    memset(v, 0, sizeof(*v));
    v->dev = dev_midi;
    v->cfg = cfg;
    v->cfg_len = cfg_len;
    v->stall_at = -1;
    v->drop_at = -1;
}

static uint8_t rx_seen[8][4];
static int rx_count;
static void rx_cb(void *ctx, const uint8_t pkt[4])
{
    (void)ctx;
    if (rx_count < 8)
        memcpy(rx_seen[rx_count], pkt, 4);
    rx_count++;
}

int main(void)
{
    /* cfg_midi total: fix the fixture's wTotalLength. */
    static uint8_t cfg[sizeof(cfg_midi)];
    memcpy(cfg, cfg_midi, sizeof(cfg));
    cfg[2] = (uint8_t)sizeof(cfg_midi);
    uint8_t config_buf[512];
    vdev_t v;
    flip_usb_host_bus_t bus = { &v, v_control, v_bulk_out, v_bulk_in };

    /* ---- facts gate: shipped defaults refuse host mode ---- */
    flip_usb_host_reset();
    uint32_t blockers = flip_usb_host_blockers();
    CHECK(blockers & FLIP_USB_HOST_BLOCK_ID_UNKNOWN, "ID unknown blocks");
    CHECK(blockers & FLIP_USB_HOST_BLOCK_VBUS_UNKNOWN,
          "VBUS unknown blocks");
    CHECK(blockers & FLIP_USB_HOST_BLOCK_REGS_UNKNOWN,
          "host regs unknown blocks");
    vdev_init(&v, cfg, sizeof(cfg));
    CHECK(flip_usb_host_enumerate(&bus, config_buf,
                                  sizeof(config_buf)) == -1,
          "enumerate refused under default facts");
    CHECK(flip_usb_host_status()->role == FLIP_USB_ROLE_DEVICE,
          "still a device after refusal");
    CHECK(v.control_count == 0, "no bus traffic while gated");

    /* Each fact individually gates. */
    flip_usb_host_facts_t f = good_facts();
    f.id_grounded = false;
    flip_usb_host_set_facts(&f);
    CHECK(flip_usb_host_blockers() ==
              FLIP_USB_HOST_BLOCK_ID_FLOATING,
          "floating ID blocks alone");
    f = good_facts();
    f.vbus_budget_ma = 0;
    flip_usb_host_set_facts(&f);
    CHECK(flip_usb_host_blockers() & FLIP_USB_HOST_BLOCK_VBUS_NONE,
          "zero VBUS budget blocks");
    f = good_facts();
    flip_usb_host_set_facts(&f);
    CHECK(flip_usb_host_blockers() == 0, "all facts known: no blockers");

    /* ---- descriptor parsing ---- */
    flip_usb_host_plan_t plan;
    CHECK(flip_usb_host_parse(dev_midi, 18, cfg, sizeof(cfg),
                              &plan) == 0, "MIDI descriptors parse");
    CHECK(plan.vid == 0x1234 && plan.pid == 0x5678, "VID/PID");
    CHECK(plan.midi_interface == 1 && plan.midi_bulk_in == 0x81 &&
          plan.midi_bulk_out == 0x01 &&
          plan.midi_in_max_packet == 64, "MIDI bulk pair found");
    CHECK(plan.max_power_ma == 100 && plan.has_audio &&
          !plan.has_hid, "power/class summary");
    CHECK(flip_usb_host_parse(dev_midi, 18, cfg_hid_msc,
                              sizeof(cfg_hid_msc), &plan) == 0,
          "HID/MSC descriptors parse");
    CHECK(plan.has_hid && plan.has_mass_storage &&
          plan.midi_interface == -1 && plan.max_power_ma == 500,
          "HID/MSC plan, no MIDI");
    /* Every truncation of either descriptor: error, no crash,
     * plan untouched on failure. */
    plan.vid = 0xBEEF;
    for (uint16_t n = 0; n < sizeof(cfg); n++) {
        flip_usb_host_plan_t p2 = plan;
        int r = flip_usb_host_parse(dev_midi, 18, cfg, n, &p2);
        CHECK(r != 0 || n == sizeof(cfg), "truncated config refused");
        if (r != 0)
            CHECK(p2.vid == 0xBEEF, "failed parse leaves plan alone");
    }
    for (uint16_t n = 0; n < 18; n++)
        CHECK(flip_usb_host_parse(dev_midi, n, cfg, sizeof(cfg),
                                  &plan) != 0,
              "truncated device refused");
    /* Corrupt lengths inside the chain. */
    uint8_t bad[sizeof(cfg)];
    memcpy(bad, cfg, sizeof(bad));
    bad[9] = 0; /* interface bLength 0: would loop forever */
    CHECK(flip_usb_host_parse(dev_midi, 18, bad, sizeof(bad),
                              &plan) != 0, "zero bLength refused");
    memcpy(bad, cfg, sizeof(bad));
    bad[9] = 200; /* overruns total */
    CHECK(flip_usb_host_parse(dev_midi, 18, bad, sizeof(bad),
                              &plan) != 0, "overrun bLength refused");
    CHECK(flip_usb_host_parse(NULL, 18, cfg, sizeof(cfg), &plan) != 0 &&
          flip_usb_host_parse(dev_midi, 18, NULL, 0, &plan) != 0,
          "NULL descriptors refused");

    /* ---- enumeration over the virtual bus ---- */
    vdev_init(&v, cfg, sizeof(cfg));
    CHECK(flip_usb_host_enumerate(&bus, config_buf,
                                  sizeof(config_buf)) == 0,
          "MIDI device enumerates");
    CHECK(flip_usb_host_status()->role == FLIP_USB_ROLE_HOST_READY &&
          v.address == 1 && v.config == 1,
          "address+config set, HOST READY");
    CHECK(flip_usb_host_status()->plan.midi_bulk_in == 0x81,
          "plan stored");

    /* MIDI poll/send. */
    rx_count = 0;
    memcpy(v.in_queue, "\x09\x90\x3c\x64\x08\x80\x3c\x00", 8);
    v.in_len = 8;
    CHECK(flip_usb_host_midi_poll(&bus, rx_cb, NULL) == 2 &&
          rx_count == 2 && rx_seen[0][1] == 0x90 &&
          rx_seen[1][1] == 0x80, "poll delivers event packets");
    CHECK(flip_usb_host_midi_poll(&bus, rx_cb, NULL) == 0,
          "NAK poll is quiet zero");
    memcpy(v.in_queue, "\x09\x90\x3c", 3);
    v.in_len = 3;
    CHECK(flip_usb_host_midi_poll(&bus, rx_cb, NULL) == 0 &&
          flip_usb_host_status()->midi_bad_packets == 1,
          "non-multiple-of-4 dropped whole");
    static const uint8_t note_on[4] = { 0x09, 0x90, 0x40, 0x7F };
    CHECK(flip_usb_host_midi_send(&bus, note_on) == 0 &&
          v.out_count == 1 && memcmp(v.out_last, note_on, 4) == 0,
          "send reaches bulk OUT");
    /* NAK-forever send: bounded retry, then HOST_ERROR. */
    v.out_nak_forever = 1;
    CHECK(flip_usb_host_midi_send(&bus, note_on) == -2 &&
          flip_usb_host_status()->role == FLIP_USB_ROLE_HOST_ERROR,
          "NAK forever errors after bounded retry");
    flip_usb_host_release();
    CHECK(flip_usb_host_status()->role == FLIP_USB_ROLE_DEVICE,
          "release returns to DEVICE");

    /* NAKs during enumeration retry and succeed. */
    vdev_init(&v, cfg, sizeof(cfg));
    v.nak_first = 3;
    CHECK(flip_usb_host_enumerate(&bus, config_buf,
                                  sizeof(config_buf)) == 0 &&
          flip_usb_host_status()->nak_retries >= 3,
          "enumeration survives NAKs");
    flip_usb_host_release();

    /* Stall / disconnect mid-enumeration: HOST_ERROR, counted. */
    vdev_init(&v, cfg, sizeof(cfg));
    v.stall_at = 1;
    CHECK(flip_usb_host_enumerate(&bus, config_buf,
                                  sizeof(config_buf)) == -2 &&
          flip_usb_host_status()->role == FLIP_USB_ROLE_HOST_ERROR &&
          flip_usb_host_status()->stalls >= 1, "stall errors");
    flip_usb_host_release();
    vdev_init(&v, cfg, sizeof(cfg));
    v.drop_at = 2;
    CHECK(flip_usb_host_enumerate(&bus, config_buf,
                                  sizeof(config_buf)) == -2 &&
          flip_usb_host_status()->disconnects >= 1,
          "disconnect errors");
    flip_usb_host_release();

    /* VBUS budget: 500 mA device on a 100 mA budget refused
     * before SET_CONFIGURATION, role back to DEVICE. */
    f = good_facts();
    f.vbus_budget_ma = 100;
    flip_usb_host_set_facts(&f);
    vdev_init(&v, cfg_hid_msc, sizeof(cfg_hid_msc));
    CHECK(flip_usb_host_enumerate(&bus, config_buf,
                                  sizeof(config_buf)) == -1 &&
          (flip_usb_host_status()->blockers &
           FLIP_USB_HOST_BLOCK_POWER) &&
          v.config == 0 &&
          flip_usb_host_status()->role == FLIP_USB_ROLE_DEVICE,
          "over-budget device refused unconfigured");
    /* Same device within budget enumerates; no MIDI pair. */
    f.vbus_budget_ma = 500;
    flip_usb_host_set_facts(&f);
    vdev_init(&v, cfg_hid_msc, sizeof(cfg_hid_msc));
    CHECK(flip_usb_host_enumerate(&bus, config_buf,
                                  sizeof(config_buf)) == 0 &&
          flip_usb_host_midi_poll(&bus, rx_cb, NULL) == -1,
          "HID/MSC enumerates, MIDI poll refused");
    flip_usb_host_release();

    /* Facts change while ready releases the role. */
    vdev_init(&v, cfg, sizeof(cfg));
    CHECK(flip_usb_host_enumerate(&bus, config_buf,
                                  sizeof(config_buf)) == 0,
          "re-enumerate");
    flip_usb_host_set_facts(NULL);
    CHECK(flip_usb_host_status()->role == FLIP_USB_ROLE_DEVICE &&
          flip_usb_host_blockers() != 0,
          "facts withdrawn: back to gated DEVICE");

    printf(failures ? "flip_usb_host_test: %d FAILURES\n"
                    : "flip_usb_host_test: ALL PASS\n", failures);
    return failures ? 1 : 0;
}
