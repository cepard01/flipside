/*
 * flip_ble_gatt.c — portable BLE ATT/GATT server for BLE-MIDI
 * (see flip_ble_gatt.h for scope: ATT/GATT layer only, no
 * radio/L2CAP/SMP; the AC791N path is UNVERIFIED).
 *
 * Original implementation from the public ATT/GATT and
 * BLE-MIDI specification facts: opcodes, error codes, UUIDs,
 * characteristic properties and procedure shapes. Attribute
 * table is fixed:
 *
 *   0x0001 GAP primary service (0x1800), group 0x0001-0x0005
 *   0x0002   Device Name declaration (read)
 *   0x0003   Device Name value (0x2A00)
 *   0x0004   Appearance declaration (read)
 *   0x0005   Appearance value (0x2A01, generic = 0)
 *   0x0006 MIDI primary service (128-bit), group 0x0006-0x0009
 *   0x0007   MIDI Data I/O declaration (read|write-no-rsp|notify)
 *   0x0008   MIDI Data I/O value (128-bit; read = no payload,
 *            writes feed flip_ble_midi_rx_packet)
 *   0x0009   CCCD (0x2902, read/write, bit 0 = notifications)
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_gatt.h"
#include "flip_ble_midi.h"
#include <stddef.h>
#include <string.h>

/* Canonical 03B80E5A-EDE8-4B33-A751-6CE34EC4C700, wire order. */
const uint8_t flip_ble_midi_service_uuid[16] = {
    0x00, 0xC7, 0xC4, 0x4E, 0xE3, 0x6C, 0x51, 0xA7,
    0x33, 0x4B, 0xE8, 0xED, 0x5A, 0x0E, 0xB8, 0x03
};
/* Canonical 7772E5DB-3868-4112-A1A9-F2669D106BF3, wire order. */
const uint8_t flip_ble_midi_char_uuid[16] = {
    0xF3, 0x6B, 0x10, 0x9D, 0x66, 0xF2, 0xA9, 0xA1,
    0x12, 0x41, 0x68, 0x38, 0xDB, 0xE5, 0x72, 0x77
};

/* ATT opcodes used here. */
enum {
    ATT_ERROR_RSP = 0x01,
    ATT_MTU_REQ = 0x02, ATT_MTU_RSP = 0x03,
    ATT_FIND_INFO_REQ = 0x04, ATT_FIND_INFO_RSP = 0x05,
    ATT_FIND_BY_TYPE_REQ = 0x06, ATT_FIND_BY_TYPE_RSP = 0x07,
    ATT_READ_BY_TYPE_REQ = 0x08, ATT_READ_BY_TYPE_RSP = 0x09,
    ATT_READ_REQ = 0x0A, ATT_READ_RSP = 0x0B,
    ATT_READ_BLOB_REQ = 0x0C, ATT_READ_BLOB_RSP = 0x0D,
    ATT_READ_MULTIPLE_REQ = 0x0E, ATT_READ_MULTIPLE_RSP = 0x0F,
    ATT_READ_BY_GROUP_REQ = 0x10, ATT_READ_BY_GROUP_RSP = 0x11,
    ATT_WRITE_REQ = 0x12, ATT_WRITE_RSP = 0x13,
    ATT_PREPARE_WRITE_REQ = 0x16, ATT_PREPARE_WRITE_RSP = 0x17,
    ATT_EXECUTE_WRITE_REQ = 0x18, ATT_EXECUTE_WRITE_RSP = 0x19,
    ATT_HANDLE_NOTIFY = 0x1B, ATT_HANDLE_INDICATE = 0x1D,
    ATT_HANDLE_CONFIRM = 0x1E,
    ATT_WRITE_CMD = 0x52, ATT_SIGNED_WRITE_CMD = 0xD2
};
/* ATT error codes used here. */
enum {
    ATT_ERR_INVALID_HANDLE = 0x01,
    ATT_ERR_READ_NOT_PERMITTED = 0x02,
    ATT_ERR_WRITE_NOT_PERMITTED = 0x03,
    ATT_ERR_INVALID_PDU = 0x04,
    ATT_ERR_REQUEST_NOT_SUPPORTED = 0x06,
    ATT_ERR_INVALID_OFFSET = 0x07,
    ATT_ERR_PREPARE_QUEUE_FULL = 0x09,
    ATT_ERR_ATTRIBUTE_NOT_FOUND = 0x0A,
    ATT_ERR_ATTRIBUTE_NOT_LONG = 0x0B,
    ATT_ERR_INVALID_VALUE_LENGTH = 0x0D,
    ATT_ERR_UNSUPPORTED_GROUP_TYPE = 0x10
};
/* Characteristic property bits. */
enum { PROP_READ = 0x02, PROP_WRITE_NO_RSP = 0x04, PROP_NOTIFY = 0x10 };
/* Attribute permissions in the table below. */
enum { PERM_READ = 0x01, PERM_WRITE = 0x02, PERM_WRITE_CMD = 0x04 };

typedef struct {
    uint16_t uuid16;          /* 0 for the 128-bit MIDI value */
    bool uuid128_midi_char;   /* the one 128-bit attribute UUID;
                                 a flag, not a pointer, keeps the
                                 table in rodata (no relocations) */
    uint8_t perms;
    uint16_t group_end;       /* services: last handle of group */
} attr_t;

static const attr_t attrs[FLIP_BLE_GATT_H_LAST] = {
    { 0x2800, false, PERM_READ, FLIP_BLE_GATT_H_GAP_APPEARANCE },
    { 0x2803, false, PERM_READ, 0 },
    { 0x2A00, false, PERM_READ, 0 },
    { 0x2803, false, PERM_READ, 0 },
    { 0x2A01, false, PERM_READ, 0 },
    { 0x2800, false, PERM_READ, FLIP_BLE_GATT_H_MIDI_CCCD },
    { 0x2803, false, PERM_READ, 0 },
    { 0, true,
      PERM_READ | PERM_WRITE | PERM_WRITE_CMD, 0 },
    { 0x2902, false, PERM_READ | PERM_WRITE | PERM_WRITE_CMD, 0 },
};

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static bool handle_valid(uint16_t h)
{
    return h >= 1 && h <= FLIP_BLE_GATT_H_LAST;
}
static const attr_t *attr_of(uint16_t h)
{
    return handle_valid(h) ? &attrs[h - 1] : NULL;
}

/* Current value of an attribute. Generated values land in
 * scratch (>= 19 bytes); name/UUID values point at stable
 * storage. The MIDI value reads as no payload, per BLE-MIDI. */
static void value_of(const flip_ble_gatt_t *srv, uint16_t h,
                     uint8_t *scratch, const uint8_t **ptr,
                     uint16_t *len)
{
    *ptr = scratch;
    *len = 0;
    switch (h) {
    case FLIP_BLE_GATT_H_GAP_SERVICE:
        put16(scratch, 0x1800);
        *len = 2;
        break;
    case FLIP_BLE_GATT_H_GAP_NAME_DECL:
        scratch[0] = PROP_READ;
        put16(scratch + 1, FLIP_BLE_GATT_H_GAP_NAME);
        put16(scratch + 3, 0x2A00);
        *len = 5;
        break;
    case FLIP_BLE_GATT_H_GAP_NAME:
        *ptr = (const uint8_t *)srv->name;
        *len = srv->name_len;
        break;
    case FLIP_BLE_GATT_H_GAP_APPEARANCE_DECL:
        scratch[0] = PROP_READ;
        put16(scratch + 1, FLIP_BLE_GATT_H_GAP_APPEARANCE);
        put16(scratch + 3, 0x2A01);
        *len = 5;
        break;
    case FLIP_BLE_GATT_H_GAP_APPEARANCE:
        put16(scratch, 0x0000); /* generic appearance */
        *len = 2;
        break;
    case FLIP_BLE_GATT_H_MIDI_SERVICE:
        *ptr = flip_ble_midi_service_uuid;
        *len = 16;
        break;
    case FLIP_BLE_GATT_H_MIDI_DECL:
        scratch[0] = (uint8_t)(PROP_READ | PROP_WRITE_NO_RSP
                               | PROP_NOTIFY);
        put16(scratch + 1, FLIP_BLE_GATT_H_MIDI_VALUE);
        memcpy(scratch + 3, flip_ble_midi_char_uuid, 16);
        *len = 19;
        break;
    case FLIP_BLE_GATT_H_MIDI_VALUE:
        *len = 0; /* read responds with no payload (BLE-MIDI) */
        break;
    case FLIP_BLE_GATT_H_MIDI_CCCD:
        put16(scratch, srv->notify_enabled ? 0x0001 : 0x0000);
        *len = 2;
        break;
    default:
        break;
    }
}

/* Does attribute h carry the queried UUID? query128 is in wire
 * order; a 16-bit attribute also matches its Bluetooth base
 * UUID expansion (0000xxxx-0000-1000-8000-00805F9B34FB). */
static bool uuid_matches(uint16_t h, uint16_t query16,
                         const uint8_t *query128)
{
    const attr_t *a = attr_of(h);
    if (!a)
        return false;
    if (!query128)
        return query16 != 0 && a->uuid16 == query16;
    if (a->uuid128_midi_char)
        return memcmp(flip_ble_midi_char_uuid, query128, 16) == 0;
    uint8_t base[16] = {
        0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80,
        0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    put16(base + 12, a->uuid16);
    return memcmp(base, query128, 16) == 0;
}

static void send_pdu(flip_ble_gatt_t *srv, const uint8_t *pdu,
                     uint16_t len)
{
    srv->stats.tx_pdus++;
    if (srv->tx)
        srv->tx(srv->tx_ctx, pdu, len);
}
static void send_error(flip_ble_gatt_t *srv, uint8_t req_op,
                       uint16_t handle, uint8_t code)
{
    uint8_t rsp[5];
    rsp[0] = ATT_ERROR_RSP;
    rsp[1] = req_op;
    put16(rsp + 2, handle);
    rsp[4] = code;
    srv->stats.error_responses++;
    send_pdu(srv, rsp, sizeof(rsp));
}

/* Validate a discovery handle range. On success *end is clamped
 * to the table; on failure an Error Response has been sent. */
static bool check_range(flip_ble_gatt_t *srv, uint8_t req_op,
                        uint16_t start, uint16_t *end)
{
    if (start == 0 || start > *end || !handle_valid(start)) {
        send_error(srv, req_op, start, ATT_ERR_INVALID_HANDLE);
        return false;
    }
    if (*end > FLIP_BLE_GATT_H_LAST)
        *end = FLIP_BLE_GATT_H_LAST;
    return true;
}

/* Validate a write without applying it; returns 0 or an ATT
 * error code. from_prepare lifts the single-PDU length bound
 * (the value was assembled from MTU-sized chunks). Split from
 * apply_write so a Write/Execute response can be sent before
 * the decoder runs: a SysEx reply notification must not jump
 * ahead of the response to the request that triggered it. */
static uint8_t validate_write(flip_ble_gatt_t *srv, uint16_t h,
                              uint16_t len, bool from_prepare)
{
    if (!handle_valid(h))
        return ATT_ERR_INVALID_HANDLE;
    if (h == FLIP_BLE_GATT_H_MIDI_VALUE) {
        if (len == 0 || len > FLIP_BLE_GATT_VALUE_MAX
            || (!from_prepare && len > srv->mtu - 3u))
            return ATT_ERR_INVALID_VALUE_LENGTH;
        return 0;
    }
    if (h == FLIP_BLE_GATT_H_MIDI_CCCD)
        return len == 2 ? 0 : ATT_ERR_INVALID_VALUE_LENGTH;
    return ATT_ERR_WRITE_NOT_PERMITTED;
}

/* Apply a previously validated write. */
static void apply_write(flip_ble_gatt_t *srv, uint16_t h,
                        const uint8_t *value, uint16_t len)
{
    if (h == FLIP_BLE_GATT_H_MIDI_VALUE) {
        srv->stats.midi_writes++;
        flip_ble_midi_rx_packet(value, len, flip_ble_gatt_midi_tx,
                                srv);
    } else if (h == FLIP_BLE_GATT_H_MIDI_CCCD) {
        /* Bit 0 = notifications; indication/reserved bits are
         * ignored (indications are not offered on this
         * characteristic, and reserved bits shall be ignored). */
        srv->notify_enabled = (value[0] & 0x01u) != 0;
        srv->stats.cccd_writes++;
    }
}

void flip_ble_gatt_init(flip_ble_gatt_t *srv, flip_ble_gatt_tx_fn tx,
                        void *tx_ctx, const char *device_name,
                        uint16_t server_mtu)
{
    if (!srv)
        return;
    memset(srv, 0, sizeof(*srv));
    srv->tx = tx;
    srv->tx_ctx = tx_ctx;
    if (!device_name || device_name[0] == '\0')
        device_name = "FLIPSIDE";
    uint16_t n = 0;
    while (device_name[n] != '\0' && n < FLIP_BLE_GATT_NAME_MAX) {
        srv->name[n] = device_name[n];
        n++;
    }
    srv->name[n] = '\0';
    srv->name_len = (uint8_t)n;
    if (server_mtu < FLIP_BLE_GATT_MTU_MIN)
        server_mtu = FLIP_BLE_GATT_MTU_MIN;
    if (server_mtu > FLIP_BLE_GATT_MTU_MAX)
        server_mtu = FLIP_BLE_GATT_MTU_MAX;
    srv->server_mtu = server_mtu;
    srv->mtu = FLIP_BLE_GATT_MTU_MIN;
}

static void reset_connection(flip_ble_gatt_t *srv)
{
    srv->mtu = FLIP_BLE_GATT_MTU_MIN;
    srv->notify_enabled = false;
    srv->prepare_active = false;
    srv->prepare_handle = 0;
    srv->prepare_len = 0;
    flip_ble_midi_reset();
}
void flip_ble_gatt_connect(flip_ble_gatt_t *srv)
{
    if (!srv)
        return;
    reset_connection(srv);
    srv->connected = true;
}
void flip_ble_gatt_disconnect(flip_ble_gatt_t *srv)
{
    if (!srv)
        return;
    srv->connected = false;
    reset_connection(srv);
}
uint16_t flip_ble_gatt_mtu(const flip_ble_gatt_t *srv)
{
    return srv ? srv->mtu : 0;
}
bool flip_ble_gatt_notify_enabled(const flip_ble_gatt_t *srv)
{
    return srv && srv->notify_enabled;
}

int flip_ble_gatt_notify_midi(flip_ble_gatt_t *srv,
                              const uint8_t *pkt, uint16_t len)
{
    if (!srv || !pkt || len == 0) {
        if (srv)
            srv->stats.notify_dropped++;
        return FLIP_BLE_GATT_ERR_ARG;
    }
    if (!srv->connected) {
        srv->stats.notify_dropped++;
        srv->stats.not_connected++;
        return FLIP_BLE_GATT_ERR_NOT_CONNECTED;
    }
    if (!srv->notify_enabled) {
        srv->stats.notify_dropped++;
        return FLIP_BLE_GATT_ERR_NOT_SUBSCRIBED;
    }
    if (len > srv->mtu - 3u) {
        srv->stats.notify_dropped++;
        return FLIP_BLE_GATT_ERR_TOO_LONG;
    }
    uint8_t pdu[FLIP_BLE_GATT_MTU_MAX];
    pdu[0] = ATT_HANDLE_NOTIFY;
    put16(pdu + 1, FLIP_BLE_GATT_H_MIDI_VALUE);
    memcpy(pdu + 3, pkt, len);
    srv->stats.notifications++;
    send_pdu(srv, pdu, (uint16_t)(len + 3u));
    return FLIP_BLE_GATT_OK;
}
void flip_ble_gatt_midi_tx(void *ctx, const uint8_t *pkt, uint16_t len)
{
    (void)flip_ble_gatt_notify_midi((flip_ble_gatt_t *)ctx, pkt, len);
}

int flip_ble_gatt_build_advertising(const flip_ble_gatt_t *srv,
                                    uint8_t *out, uint16_t cap)
{
    if (!srv || !out)
        return -1;
    uint16_t avail = cap > 31u ? 31u : cap; /* legacy AD limit */
    if (avail < 21u) /* flags (3) + 128-bit UUID list (18) */
        return -1;
    uint16_t n = 0;
    out[n++] = 2; out[n++] = 0x01; out[n++] = 0x06; /* flags */
    out[n++] = 17; out[n++] = 0x07; /* complete 128-bit UUIDs */
    memcpy(out + n, flip_ble_midi_service_uuid, 16);
    n = (uint16_t)(n + 16u);
    if (avail >= 23u && srv->name_len > 0) {
        uint16_t room = (uint16_t)(avail - 23u);
        uint16_t take = srv->name_len < room ? srv->name_len : room;
        if (take > 0) {
            out[n++] = (uint8_t)(take + 1u);
            out[n++] = take == srv->name_len ? 0x09 : 0x08;
            memcpy(out + n, srv->name, take);
            n = (uint16_t)(n + take);
        }
    }
    return (int)n;
}

/* ---- ATT procedure handlers (request already length-checked
 * to fit the MTU; each sends exactly one response) ---- */

static void handle_find_info(flip_ble_gatt_t *srv,
                             const uint8_t *pdu, uint16_t len)
{
    if (len != 5) {
        send_error(srv, ATT_FIND_INFO_REQ, 0, ATT_ERR_INVALID_PDU);
        return;
    }
    uint16_t start = get16(pdu + 1);
    uint16_t end = get16(pdu + 3);
    if (!check_range(srv, ATT_FIND_INFO_REQ, start, &end))
        return;
    /* Format is set by the first attribute in range; entries of
     * the other UUID size end the response (the central resumes
     * discovery from the next handle). */
    const attr_t *first = attr_of(start);
    bool first128 = first && first->uuid128_midi_char;
    uint8_t rsp[FLIP_BLE_GATT_MTU_MAX];
    rsp[0] = ATT_FIND_INFO_RSP;
    rsp[1] = first128 ? 0x02 : 0x01;
    uint16_t n = 2;
    for (uint16_t h = start; h <= end; h++) {
        const attr_t *a = attr_of(h);
        if (!a)
            continue;
        bool is128 = a->uuid128_midi_char;
        if (is128 != first128)
            break;
        uint16_t entry = is128 ? 18u : 4u;
        if (n + entry > srv->mtu)
            break;
        put16(rsp + n, h);
        if (is128)
            memcpy(rsp + n + 2, flip_ble_midi_char_uuid, 16);
        else
            put16(rsp + n + 2, a->uuid16);
        n = (uint16_t)(n + entry);
    }
    send_pdu(srv, rsp, n);
}

static void handle_find_by_type(flip_ble_gatt_t *srv,
                                const uint8_t *pdu, uint16_t len)
{
    if (len < 7) {
        send_error(srv, ATT_FIND_BY_TYPE_REQ, 0,
                   ATT_ERR_INVALID_PDU);
        return;
    }
    uint16_t start = get16(pdu + 1);
    uint16_t end = get16(pdu + 3);
    uint16_t type = get16(pdu + 5);
    const uint8_t *want = pdu + 7;
    uint16_t want_len = (uint16_t)(len - 7u);
    if (!check_range(srv, ATT_FIND_BY_TYPE_REQ, start, &end))
        return;
    uint8_t rsp[FLIP_BLE_GATT_MTU_MAX];
    rsp[0] = ATT_FIND_BY_TYPE_RSP;
    uint16_t n = 1;
    for (uint16_t h = start; h <= end; h++) {
        if (!uuid_matches(h, type, NULL))
            continue;
        uint8_t scratch[19];
        const uint8_t *value;
        uint16_t value_len;
        value_of(srv, h, scratch, &value, &value_len);
        if (value_len != want_len
            || memcmp(value, want, want_len) != 0)
            continue;
        if (n + 4u > srv->mtu)
            break;
        put16(rsp + n, h);
        const attr_t *ga = attr_of(h);
        uint16_t group_end = ga ? ga->group_end : 0;
        put16(rsp + n + 2, group_end ? group_end : h);
        n = (uint16_t)(n + 4u);
    }
    if (n == 1) {
        send_error(srv, ATT_FIND_BY_TYPE_REQ, start,
                   ATT_ERR_ATTRIBUTE_NOT_FOUND);
        return;
    }
    send_pdu(srv, rsp, n);
}

static void handle_read_by_type(flip_ble_gatt_t *srv,
                                const uint8_t *pdu, uint16_t len)
{
    uint16_t query16 = 0;
    const uint8_t *query128 = NULL;
    if (len == 7) {
        query16 = get16(pdu + 5);
    } else if (len == 21) {
        query128 = pdu + 5;
    } else {
        send_error(srv, ATT_READ_BY_TYPE_REQ, 0,
                   ATT_ERR_INVALID_PDU);
        return;
    }
    uint16_t start = get16(pdu + 1);
    uint16_t end = get16(pdu + 3);
    if (!check_range(srv, ATT_READ_BY_TYPE_REQ, start, &end))
        return;
    uint8_t rsp[FLIP_BLE_GATT_MTU_MAX];
    rsp[0] = ATT_READ_BY_TYPE_RSP;
    uint16_t n = 2;
    uint16_t entry_value_len = 0;
    bool have_entry = false;
    for (uint16_t h = start; h <= end; h++) {
        if (!uuid_matches(h, query16, query128))
            continue;
        const attr_t *ra = attr_of(h);
        if (!ra || !(ra->perms & PERM_READ))
            continue;
        uint8_t scratch[19];
        const uint8_t *value;
        uint16_t value_len;
        value_of(srv, h, scratch, &value, &value_len);
        /* All entries carry the same value length; a value too
         * long for one entry is truncated to fit (the central
         * uses Read/Read Blob for the rest). */
        uint16_t room = (uint16_t)(srv->mtu - 4u);
        uint16_t take = value_len < room ? value_len : room;
        if (!have_entry) {
            entry_value_len = take;
            rsp[1] = (uint8_t)(entry_value_len + 2u);
            have_entry = true;
        } else if (take != entry_value_len) {
            break;
        }
        if (n + 2u + entry_value_len > srv->mtu)
            break;
        put16(rsp + n, h);
        memcpy(rsp + n + 2, value, entry_value_len);
        n = (uint16_t)(n + 2u + entry_value_len);
    }
    if (!have_entry) {
        send_error(srv, ATT_READ_BY_TYPE_REQ, start,
                   ATT_ERR_ATTRIBUTE_NOT_FOUND);
        return;
    }
    send_pdu(srv, rsp, n);
}

static void handle_read_by_group(flip_ble_gatt_t *srv,
                                 const uint8_t *pdu, uint16_t len)
{
    uint16_t query16 = 0;
    const uint8_t *query128 = NULL;
    if (len == 7) {
        query16 = get16(pdu + 5);
    } else if (len == 21) {
        query128 = pdu + 5;
    } else {
        send_error(srv, ATT_READ_BY_GROUP_REQ, 0,
                   ATT_ERR_INVALID_PDU);
        return;
    }
    uint16_t start = get16(pdu + 1);
    uint16_t end = get16(pdu + 3);
    if (!check_range(srv, ATT_READ_BY_GROUP_REQ, start, &end))
        return;
    /* Only primary services exist here; secondary (0x2801) is a
     * grouping type but matches nothing. */
    bool primary = query128
        ? uuid_matches(FLIP_BLE_GATT_H_GAP_SERVICE, 0, query128)
        : query16 == 0x2800;
    bool secondary = !query128 && query16 == 0x2801;
    if (!primary && !secondary) {
        send_error(srv, ATT_READ_BY_GROUP_REQ, start,
                   ATT_ERR_UNSUPPORTED_GROUP_TYPE);
        return;
    }
    uint8_t rsp[FLIP_BLE_GATT_MTU_MAX];
    rsp[0] = ATT_READ_BY_GROUP_RSP;
    uint16_t n = 2;
    uint16_t entry_value_len = 0;
    bool have_entry = false;
    if (primary) {
        for (uint16_t h = start; h <= end; h++) {
            const attr_t *a = attr_of(h);
            if (!a || a->uuid16 != 0x2800 || a->group_end == 0)
                continue;
            uint8_t scratch[19];
            const uint8_t *value;
            uint16_t value_len;
            value_of(srv, h, scratch, &value, &value_len);
            /* Entry value lengths must agree: the GAP service
             * (2-byte UUID) and the MIDI service (16-byte) are
             * therefore returned by separate responses. */
            if (!have_entry) {
                entry_value_len = value_len;
                rsp[1] = (uint8_t)(entry_value_len + 4u);
                have_entry = true;
            } else if (value_len != entry_value_len) {
                break;
            }
            if (n + 4u + entry_value_len > srv->mtu)
                break;
            put16(rsp + n, h);
            put16(rsp + n + 2, a->group_end);
            memcpy(rsp + n + 4, value, entry_value_len);
            n = (uint16_t)(n + 4u + entry_value_len);
        }
    }
    if (!have_entry) {
        send_error(srv, ATT_READ_BY_GROUP_REQ, start,
                   ATT_ERR_ATTRIBUTE_NOT_FOUND);
        return;
    }
    send_pdu(srv, rsp, n);
}

static void handle_read(flip_ble_gatt_t *srv, const uint8_t *pdu,
                        uint16_t len, bool blob)
{
    uint8_t req_op = blob ? ATT_READ_BLOB_REQ : ATT_READ_REQ;
    if (len != (blob ? 5u : 3u)) {
        send_error(srv, req_op, 0, ATT_ERR_INVALID_PDU);
        return;
    }
    uint16_t h = get16(pdu + 1);
    uint16_t offset = blob ? get16(pdu + 3) : 0;
    if (!handle_valid(h)) {
        send_error(srv, req_op, h, ATT_ERR_INVALID_HANDLE);
        return;
    }
    const attr_t *ra = attr_of(h);
        if (!ra || !(ra->perms & PERM_READ)) {
        send_error(srv, req_op, h, ATT_ERR_READ_NOT_PERMITTED);
        return;
    }
    uint8_t scratch[19];
    const uint8_t *value;
    uint16_t value_len;
    value_of(srv, h, scratch, &value, &value_len);
    if (blob) {
        if (offset > value_len) {
            send_error(srv, req_op, h, ATT_ERR_INVALID_OFFSET);
            return;
        }
        if (value_len <= srv->mtu - 1u) {
            send_error(srv, req_op, h, ATT_ERR_ATTRIBUTE_NOT_LONG);
            return;
        }
    }
    uint16_t avail = (uint16_t)(value_len - offset);
    uint16_t room = (uint16_t)(srv->mtu - 1u);
    uint16_t take = avail < room ? avail : room;
    uint8_t rsp[FLIP_BLE_GATT_MTU_MAX];
    rsp[0] = blob ? ATT_READ_BLOB_RSP : ATT_READ_RSP;
    memcpy(rsp + 1, value + offset, take);
    send_pdu(srv, rsp, (uint16_t)(take + 1u));
}

static void handle_read_multiple(flip_ble_gatt_t *srv,
                                 const uint8_t *pdu, uint16_t len)
{
    if (len < 3 || (len & 1u) == 0) {
        send_error(srv, ATT_READ_MULTIPLE_REQ, 0,
                   ATT_ERR_INVALID_PDU);
        return;
    }
    /* Validate every handle before answering with a prefix. */
    for (uint16_t i = 1; i + 1u < len; i = (uint16_t)(i + 2u)) {
        uint16_t h = get16(pdu + i);
        if (!handle_valid(h)) {
            send_error(srv, ATT_READ_MULTIPLE_REQ, h,
                       ATT_ERR_INVALID_HANDLE);
            return;
        }
        const attr_t *ra = attr_of(h);
        if (!ra || !(ra->perms & PERM_READ)) {
            send_error(srv, ATT_READ_MULTIPLE_REQ, h,
                       ATT_ERR_READ_NOT_PERMITTED);
            return;
        }
    }
    uint8_t rsp[FLIP_BLE_GATT_MTU_MAX];
    rsp[0] = ATT_READ_MULTIPLE_RSP;
    uint16_t n = 1;
    for (uint16_t i = 1; i + 1u < len; i = (uint16_t)(i + 2u)) {
        uint8_t scratch[19];
        const uint8_t *value;
        uint16_t value_len;
        value_of(srv, get16(pdu + i), scratch, &value, &value_len);
        uint16_t room = (uint16_t)(srv->mtu - n);
        uint16_t take = value_len < room ? value_len : room;
        memcpy(rsp + n, value, take);
        n = (uint16_t)(n + take);
        if (take < value_len)
            break; /* response full; rest is silently truncated */
    }
    send_pdu(srv, rsp, n);
}

static void handle_prepare(flip_ble_gatt_t *srv,
                           const uint8_t *pdu, uint16_t len)
{
    if (len < 5) {
        send_error(srv, ATT_PREPARE_WRITE_REQ, 0,
                   ATT_ERR_INVALID_PDU);
        return;
    }
    uint16_t h = get16(pdu + 1);
    uint16_t offset = get16(pdu + 3);
    const uint8_t *chunk = pdu + 5;
    uint16_t chunk_len = (uint16_t)(len - 5u);
    if (!handle_valid(h)) {
        send_error(srv, ATT_PREPARE_WRITE_REQ, h,
                   ATT_ERR_INVALID_HANDLE);
        return;
    }
    const attr_t *wa = attr_of(h);
    if (!wa || !(wa->perms & PERM_WRITE)) {
        send_error(srv, ATT_PREPARE_WRITE_REQ, h,
                   ATT_ERR_WRITE_NOT_PERMITTED);
        return;
    }
    if (srv->prepare_active && srv->prepare_handle != h) {
        /* One attribute at a time (see header): a second target
         * is reported as a full prepare queue. */
        send_error(srv, ATT_PREPARE_WRITE_REQ, h,
                   ATT_ERR_PREPARE_QUEUE_FULL);
        return;
    }
    uint16_t cap = h == FLIP_BLE_GATT_H_MIDI_CCCD
        ? 2u : FLIP_BLE_GATT_VALUE_MAX;
    uint16_t buffered = srv->prepare_active ? srv->prepare_len : 0;
    if (offset > buffered) {
        send_error(srv, ATT_PREPARE_WRITE_REQ, h,
                   ATT_ERR_INVALID_OFFSET);
        return;
    }
    if ((uint32_t)offset + chunk_len > cap) {
        send_error(srv, ATT_PREPARE_WRITE_REQ, h,
                   ATT_ERR_INVALID_VALUE_LENGTH);
        return;
    }
    memcpy(srv->prepare_buf + offset, chunk, chunk_len);
    srv->prepare_active = true;
    srv->prepare_handle = h;
    if (offset + chunk_len > srv->prepare_len)
        srv->prepare_len = (uint16_t)(offset + chunk_len);
    /* Response echoes handle, offset and chunk. */
    uint8_t rsp[FLIP_BLE_GATT_MTU_MAX];
    rsp[0] = ATT_PREPARE_WRITE_RSP;
    memcpy(rsp + 1, pdu + 1, (uint16_t)(len - 1u));
    send_pdu(srv, rsp, len);
}

static void handle_execute(flip_ble_gatt_t *srv,
                           const uint8_t *pdu, uint16_t len)
{
    if (len != 2 || pdu[1] > 1) {
        send_error(srv, ATT_EXECUTE_WRITE_REQ, 0,
                   ATT_ERR_INVALID_PDU);
        return;
    }
    if (pdu[1] == 1 && srv->prepare_active) {
        uint16_t h = srv->prepare_handle;
        uint16_t value_len = srv->prepare_len;
        srv->prepare_active = false;
        srv->prepare_handle = 0;
        srv->prepare_len = 0;
        uint8_t err = validate_write(srv, h, value_len, true);
        if (err) {
            send_error(srv, ATT_EXECUTE_WRITE_REQ, h, err);
            return;
        }
        uint8_t rsp = ATT_EXECUTE_WRITE_RSP;
        send_pdu(srv, &rsp, 1); /* response before any notify */
        apply_write(srv, h, srv->prepare_buf, value_len);
        return;
    }
    srv->prepare_active = false; /* cancel (or empty queue) */
    srv->prepare_handle = 0;
    srv->prepare_len = 0;
    uint8_t rsp = ATT_EXECUTE_WRITE_RSP;
    send_pdu(srv, &rsp, 1);
}

int flip_ble_gatt_rx_pdu(flip_ble_gatt_t *srv, const uint8_t *pdu,
                         uint16_t len)
{
    if (!srv)
        return FLIP_BLE_GATT_ERR_ARG;
    srv->stats.rx_pdus++;
    if (!pdu || len == 0) {
        srv->stats.malformed++;
        return FLIP_BLE_GATT_ERR_MALFORMED;
    }
    if (!srv->connected) {
        srv->stats.not_connected++;
        return FLIP_BLE_GATT_ERR_NOT_CONNECTED;
    }
    uint8_t op = pdu[0];
    bool is_command = op == ATT_WRITE_CMD
        || op == ATT_SIGNED_WRITE_CMD || (op & 0xC0u) == 0x40u;
    if (len > srv->mtu && op != ATT_MTU_REQ) {
        /* An ATT PDU never exceeds the negotiated MTU. Requests
         * get an Error Response; commands are dropped silently,
         * as commands never have responses. */
        srv->stats.malformed++;
        if (is_command)
            return FLIP_BLE_GATT_ERR_MALFORMED;
        send_error(srv, op, 0, ATT_ERR_INVALID_PDU);
        return FLIP_BLE_GATT_OK;
    }
    switch (op) {
    case ATT_MTU_REQ: {
        if (len != 3) {
            send_error(srv, op, 0, ATT_ERR_INVALID_PDU);
            return FLIP_BLE_GATT_OK;
        }
        uint16_t client_mtu = get16(pdu + 1);
        uint16_t effective = client_mtu < FLIP_BLE_GATT_MTU_MIN
            ? FLIP_BLE_GATT_MTU_MIN : client_mtu;
        if (effective > srv->server_mtu)
            effective = srv->server_mtu;
        srv->mtu = effective;
        srv->stats.mtu_exchanges++;
        uint8_t rsp[3] = { ATT_MTU_RSP, 0, 0 };
        put16(rsp + 1, srv->server_mtu);
        send_pdu(srv, rsp, sizeof(rsp));
        return FLIP_BLE_GATT_OK;
    }
    case ATT_FIND_INFO_REQ:
        handle_find_info(srv, pdu, len);
        return FLIP_BLE_GATT_OK;
    case ATT_FIND_BY_TYPE_REQ:
        handle_find_by_type(srv, pdu, len);
        return FLIP_BLE_GATT_OK;
    case ATT_READ_BY_TYPE_REQ:
        handle_read_by_type(srv, pdu, len);
        return FLIP_BLE_GATT_OK;
    case ATT_READ_BY_GROUP_REQ:
        handle_read_by_group(srv, pdu, len);
        return FLIP_BLE_GATT_OK;
    case ATT_READ_REQ:
        handle_read(srv, pdu, len, false);
        return FLIP_BLE_GATT_OK;
    case ATT_READ_BLOB_REQ:
        handle_read(srv, pdu, len, true);
        return FLIP_BLE_GATT_OK;
    case ATT_READ_MULTIPLE_REQ:
        handle_read_multiple(srv, pdu, len);
        return FLIP_BLE_GATT_OK;
    case ATT_WRITE_REQ: {
        if (len < 3) {
            send_error(srv, op, 0, ATT_ERR_INVALID_PDU);
            return FLIP_BLE_GATT_OK;
        }
        uint16_t h = get16(pdu + 1);
        uint16_t value_len = (uint16_t)(len - 3u);
        uint8_t err = validate_write(srv, h, value_len, false);
        if (err) {
            send_error(srv, op, h, err);
        } else {
            uint8_t rsp = ATT_WRITE_RSP;
            send_pdu(srv, &rsp, 1); /* response before any notify */
            apply_write(srv, h, pdu + 3, value_len);
        }
        return FLIP_BLE_GATT_OK;
    }
    case ATT_WRITE_CMD: {
        if (len < 3) {
            srv->stats.malformed++;
            return FLIP_BLE_GATT_ERR_MALFORMED;
        }
        uint16_t h = get16(pdu + 1);
        uint16_t value_len = (uint16_t)(len - 3u);
        if (validate_write(srv, h, value_len, false)) {
            srv->stats.malformed++;
            return FLIP_BLE_GATT_ERR_MALFORMED;
        }
        apply_write(srv, h, pdu + 3, value_len);
        return FLIP_BLE_GATT_OK;
    }
    case ATT_PREPARE_WRITE_REQ:
        handle_prepare(srv, pdu, len);
        return FLIP_BLE_GATT_OK;
    case ATT_EXECUTE_WRITE_REQ:
        handle_execute(srv, pdu, len);
        return FLIP_BLE_GATT_OK;
    case ATT_HANDLE_CONFIRM:
        /* We never indicate, so a confirmation is inert. */
        if (len != 1) {
            srv->stats.malformed++;
            return FLIP_BLE_GATT_ERR_MALFORMED;
        }
        return FLIP_BLE_GATT_OK;
    case ATT_SIGNED_WRITE_CMD:
        /* No bonding/CSRK state to verify a signature against:
         * dropped, never applied, never answered (command). */
        srv->stats.unsupported++;
        return FLIP_BLE_GATT_ERR_MALFORMED;
    case ATT_HANDLE_NOTIFY:
    case ATT_HANDLE_INDICATE:
        /* Server role: the peer does not notify/indicate us. */
        srv->stats.unsupported++;
        return FLIP_BLE_GATT_ERR_MALFORMED;
    default:
        if (is_command || (op & 1u)) {
            /* Unknown command or a response PDU: no answer. */
            srv->stats.unsupported++;
            return FLIP_BLE_GATT_ERR_MALFORMED;
        }
        /* Unknown request (even opcode): standard refusal. */
        srv->stats.unsupported++;
        send_error(srv, op, 0, ATT_ERR_REQUEST_NOT_SUPPORTED);
        return FLIP_BLE_GATT_OK;
    }
}
