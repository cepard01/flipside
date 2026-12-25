/*
 * flip_usb_host.c — USB OTG/host model. See flip_usb_host.h
 * for the research summary and the facts gate: no ID pin,
 * VBUS drive or host register map is known for this board,
 * so host mode is refused until bring-up supplies them.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_usb_host.h"
#include <string.h>

#define NAK_RETRY_MAX 10u
#define HOST_ADDRESS 1u

static flip_usb_host_facts_t facts;
static flip_usb_host_status_t status;

void flip_usb_host_reset(void)
{
    memset(&facts, 0, sizeof(facts));
    memset(&status, 0, sizeof(status));
    status.role = FLIP_USB_ROLE_DEVICE;
    status.plan.midi_interface = -1;
    status.blockers = flip_usb_host_blockers();
}

void flip_usb_host_set_facts(const flip_usb_host_facts_t *f)
{
    if (f)
        facts = *f;
    else
        memset(&facts, 0, sizeof(facts));
    if (status.role != FLIP_USB_ROLE_DEVICE)
        flip_usb_host_release();
    status.blockers = flip_usb_host_blockers();
}

uint32_t flip_usb_host_blockers(void)
{
    uint32_t b = FLIP_USB_HOST_BLOCK_NONE;
    if (!facts.id_pin_known)
        b |= FLIP_USB_HOST_BLOCK_ID_UNKNOWN;
    else if (!facts.id_grounded)
        b |= FLIP_USB_HOST_BLOCK_ID_FLOATING;
    if (!facts.vbus_drive_known)
        b |= FLIP_USB_HOST_BLOCK_VBUS_UNKNOWN;
    else if (!facts.vbus_drive_ok || facts.vbus_budget_ma == 0)
        b |= FLIP_USB_HOST_BLOCK_VBUS_NONE;
    if (!facts.host_regs_known)
        b |= FLIP_USB_HOST_BLOCK_REGS_UNKNOWN;
    return b;
}

void flip_usb_host_release(void)
{
    status.role = FLIP_USB_ROLE_DEVICE;
    memset(&status.plan, 0, sizeof(status.plan));
    status.plan.midi_interface = -1;
    status.blockers = flip_usb_host_blockers();
}

/* ---- descriptor parsing ------------------------------------- */

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

int flip_usb_host_parse(const uint8_t *dev, uint16_t dev_len,
                        const uint8_t *cfg, uint16_t cfg_len,
                        flip_usb_host_plan_t *plan)
{
    if (!dev || !cfg || !plan)
        return -1;
    if (dev_len < 18 || dev[0] < 18 || dev[1] != 1)
        return -1; /* device descriptor: 18 B, type 1 */
    if (cfg_len < 9 || cfg[0] < 9 || cfg[1] != 2)
        return -1; /* configuration descriptor: 9 B, type 2 */
    uint16_t total = le16(cfg + 2);
    if (total < 9 || total > cfg_len)
        return -1;

    flip_usb_host_plan_t p;
    memset(&p, 0, sizeof(p));
    p.midi_interface = -1;
    p.vid = le16(dev + 8);
    p.pid = le16(dev + 10);
    p.ep0_max_packet = dev[7];
    if (p.ep0_max_packet == 0)
        return -1;
    p.interface_count = cfg[4];
    p.config_value = cfg[5];
    p.self_powered = (cfg[7] & 0x40u) != 0;
    p.max_power_ma = (uint16_t)(cfg[8] * 2u);

    /* Walk the descriptor chain. Interface context decides
     * which class an endpoint belongs to; alternate settings
     * of the MIDI interface keep the first bulk pair found. */
    int cur_if = -1;
    uint8_t cur_class = 0, cur_sub = 0;
    uint32_t off = cfg[0];
    while (off + 2u <= total) {
        uint8_t len = cfg[off];
        uint8_t type = cfg[off + 1];
        if (len < 2 || off + len > total)
            return -1; /* malformed chain: refuse, never guess */
        const uint8_t *d = cfg + off;
        if (type == 4 && len >= 9) {          /* interface */
            cur_if = d[2];
            cur_class = d[5];
            cur_sub = d[6];
            if (cur_class == 1)
                p.has_audio = true;
            else if (cur_class == 3)
                p.has_hid = true;
            else if (cur_class == 8)
                p.has_mass_storage = true;
            /* Audio class 1 subclass 3 is MIDI streaming. The
             * plan stores the interface in an int8 (-1 = none),
             * so a bInterfaceNumber above 127 cannot be claimed
             * (it would wrap negative and alias "none"). */
            if (cur_class == 1 && cur_sub == 3 &&
                p.midi_interface < 0 && cur_if <= 127)
                p.midi_interface = (int8_t)cur_if;
        } else if (type == 5 && len >= 7) {   /* endpoint */
            uint8_t addr = d[2];
            uint8_t attr = d[3] & 0x03u;      /* 2 = bulk */
            uint16_t maxp = (uint16_t)(le16(d + 4) & 0x07FFu);
            /* Only the claimed MIDI interface's own endpoints,
             * and never EP0 (0x00/0x80 is the control pipe,
             * not a bulk MIDI endpoint; 0x00 also aliases the
             * "none" sentinel in the plan). */
            if (cur_class == 1 && cur_sub == 3 && attr == 2 &&
                maxp > 0 && p.midi_interface >= 0 &&
                cur_if == p.midi_interface &&
                (addr & 0x0Fu) != 0) {
                if ((addr & 0x80u) && p.midi_bulk_in == 0) {
                    p.midi_bulk_in = addr;
                    p.midi_in_max_packet = maxp;
                } else if (!(addr & 0x80u) && p.midi_bulk_out == 0) {
                    p.midi_bulk_out = addr;
                    p.midi_out_max_packet = maxp;
                }
            }
        }
        off += len;
    }
    if (off != total)
        return -1; /* trailing partial descriptor */
    *plan = p;
    return 0;
}

/* ---- enumeration over the virtual bus ----------------------- */

static flip_usb_bus_result_t control_retry(
    const flip_usb_host_bus_t *bus, const uint8_t setup[8],
    uint8_t *buf, uint16_t len, uint16_t *actual)
{
    flip_usb_bus_result_t r = FLIP_USB_BUS_NAK;
    for (uint32_t i = 0; i <= NAK_RETRY_MAX; i++) {
        r = bus->control(bus->ctx, setup, buf, len, actual);
        if (r != FLIP_USB_BUS_NAK)
            break;
        status.nak_retries++;
    }
    if (r == FLIP_USB_BUS_STALL)
        status.stalls++;
    if (r == FLIP_USB_BUS_TIMEOUT || r == FLIP_USB_BUS_DISCONNECT)
        status.disconnects++;
    return r;
}

static int enum_fail(void)
{
    status.role = FLIP_USB_ROLE_HOST_ERROR;
    return -2;
}

int flip_usb_host_enumerate(const flip_usb_host_bus_t *bus,
                            uint8_t *config_buf, uint16_t config_cap)
{
    if (!bus || !bus->control || !config_buf || config_cap < 9)
        return -2;
    status.blockers = flip_usb_host_blockers();
    if (status.blockers != FLIP_USB_HOST_BLOCK_NONE)
        return -1; /* facts gate: stays a device */
    status.role = FLIP_USB_ROLE_HOST_ENUMERATING;

    uint8_t dev[18];
    uint16_t actual = 0;
    /* GET_DESCRIPTOR device, first 8 bytes (EP0 size). */
    static const uint8_t get_dev8[8] =
        { 0x80, 6, 0, 1, 0, 0, 8, 0 };
    if (control_retry(bus, get_dev8, dev, 8, &actual) !=
            FLIP_USB_BUS_OK || actual < 8)
        return enum_fail();
    /* SET_ADDRESS 1 (no data stage). */
    static const uint8_t set_addr[8] =
        { 0x00, 5, HOST_ADDRESS, 0, 0, 0, 0, 0 };
    if (control_retry(bus, set_addr, NULL, 0, &actual) !=
            FLIP_USB_BUS_OK)
        return enum_fail();
    /* Full device descriptor. */
    static const uint8_t get_dev[8] =
        { 0x80, 6, 0, 1, 0, 0, 18, 0 };
    if (control_retry(bus, get_dev, dev, 18, &actual) !=
            FLIP_USB_BUS_OK || actual < 18)
        return enum_fail();
    /* Configuration head, then the whole configuration. */
    static const uint8_t get_cfg9[8] =
        { 0x80, 6, 0, 2, 0, 0, 9, 0 };
    if (control_retry(bus, get_cfg9, config_buf, 9, &actual) !=
            FLIP_USB_BUS_OK || actual < 9)
        return enum_fail();
    uint16_t total = le16(config_buf + 2);
    if (total < 9 || total > config_cap)
        return enum_fail();
    uint8_t get_cfg[8] = { 0x80, 6, 0, 2, 0, 0,
                           (uint8_t)(total & 0xFFu),
                           (uint8_t)(total >> 8) };
    if (control_retry(bus, get_cfg, config_buf, total, &actual) !=
            FLIP_USB_BUS_OK || actual < total)
        return enum_fail();

    flip_usb_host_plan_t plan;
    if (flip_usb_host_parse(dev, 18, config_buf, total, &plan) != 0)
        return enum_fail();
    /* VBUS budget: a bus-powered device may not ask for more
     * than the board can source. Self-powered devices still
     * get enumerated (their draw is the traced bMaxPower,
     * checked the same way: the budget is ours to enforce). */
    if (plan.max_power_ma > facts.vbus_budget_ma) {
        status.blockers |= FLIP_USB_HOST_BLOCK_POWER;
        status.role = FLIP_USB_ROLE_DEVICE;
        return -1;
    }
    uint8_t set_cfg[8] = { 0x00, 9, plan.config_value, 0, 0, 0, 0, 0 };
    if (control_retry(bus, set_cfg, NULL, 0, &actual) !=
            FLIP_USB_BUS_OK)
        return enum_fail();

    status.plan = plan;
    status.role = FLIP_USB_ROLE_HOST_READY;
    status.enumerations++;
    return 0;
}

/* ---- MIDI data path ----------------------------------------- */

static bool midi_ready(const flip_usb_host_bus_t *bus)
{
    return bus && status.role == FLIP_USB_ROLE_HOST_READY &&
           status.plan.midi_bulk_in != 0 &&
           status.plan.midi_bulk_out != 0;
}

int flip_usb_host_midi_poll(const flip_usb_host_bus_t *bus,
                            flip_usb_host_midi_rx_fn rx, void *rx_ctx)
{
    if (!midi_ready(bus) || !bus->bulk_in || !rx)
        return -1;
    uint8_t buf[64];
    uint16_t cap = status.plan.midi_in_max_packet;
    if (cap > sizeof(buf))
        cap = sizeof(buf);
    uint16_t actual = 0;
    flip_usb_bus_result_t r =
        bus->bulk_in(bus->ctx, status.plan.midi_bulk_in,
                     buf, cap, &actual);
    if (r == FLIP_USB_BUS_NAK)
        return 0; /* nothing pending */
    if (r != FLIP_USB_BUS_OK) {
        if (r == FLIP_USB_BUS_STALL)
            status.stalls++;
        else
            status.disconnects++;
        status.role = FLIP_USB_ROLE_HOST_ERROR;
        return -2;
    }
    if (actual % 4u != 0 || actual > cap) {
        status.midi_bad_packets++;
        return 0; /* dropped whole, never partially dispatched */
    }
    int delivered = 0;
    for (uint16_t off = 0; off + 4u <= actual; off += 4u) {
        rx(rx_ctx, buf + off);
        delivered++;
        status.midi_rx_packets++;
    }
    return delivered;
}

int flip_usb_host_midi_send(const flip_usb_host_bus_t *bus,
                            const uint8_t pkt[4])
{
    if (!midi_ready(bus) || !bus->bulk_out || !pkt)
        return -1;
    flip_usb_bus_result_t r = FLIP_USB_BUS_NAK;
    for (uint32_t i = 0; i <= NAK_RETRY_MAX; i++) {
        r = bus->bulk_out(bus->ctx, status.plan.midi_bulk_out,
                          pkt, 4);
        if (r != FLIP_USB_BUS_NAK)
            break;
        status.nak_retries++;
    }
    if (r != FLIP_USB_BUS_OK) {
        if (r == FLIP_USB_BUS_STALL)
            status.stalls++;
        else if (r != FLIP_USB_BUS_NAK)
            status.disconnects++;
        status.role = FLIP_USB_ROLE_HOST_ERROR;
        return -2;
    }
    status.midi_tx_packets++;
    return 0;
}

const flip_usb_host_status_t *flip_usb_host_status(void)
{
    return &status;
}

const char *flip_usb_role_name(flip_usb_role_t role)
{
    switch (role) {
    case FLIP_USB_ROLE_HOST_ENUMERATING: return "ENUMERATING";
    case FLIP_USB_ROLE_HOST_READY:       return "HOST READY";
    case FLIP_USB_ROLE_HOST_ERROR:       return "HOST ERROR";
    default:                             return "DEVICE";
    }
}
