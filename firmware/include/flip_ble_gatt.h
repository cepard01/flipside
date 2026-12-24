#ifndef FLIP_BLE_GATT_H
#define FLIP_BLE_GATT_H
/*
 * flip_ble_gatt.h — portable BLE ATT/GATT server for BLE-MIDI.
 *
 * Original implementation of the ATT server procedures a BLE-MIDI
 * peripheral needs, from the public specification facts:
 *
 *   - MIDI Service      03B80E5A-EDE8-4B33-A751-6CE34EC4C700
 *   - MIDI Data I/O     7772E5DB-3868-4112-A1A9-F2669D106BF3
 *     characteristic, properties Read | Write Without Response |
 *     Notify, plus its CCCD (0x2902). A Write Request is also
 *     accepted on the value (the spec requires write-without-
 *     response, it does not forbid answering a write request),
 *     and reading the value responds with no payload, as the
 *     BLE-MIDI specification prescribes for the initial read.
 *   - A minimal GAP service (0x1800: Device Name 0x2A00,
 *     Appearance 0x2A01 = generic) ahead of the MIDI service.
 *   - ATT procedures: Exchange MTU, Find Information, Find By
 *     Type Value, Read By Type, Read By Group Type, Read,
 *     Read Blob, Read Multiple, Write Request, Write Command,
 *     Prepare/Execute Write (single attribute, sequential
 *     chunks), Handle Value Notification (server -> client,
 *     gated on the CCCD), and Error Responses with the standard
 *     ATT error codes. Signed Write Commands are dropped: there
 *     is no CSRK/bonding state here to verify them against.
 *
 * Writes to the MIDI characteristic feed the existing packet
 * decoder (flip_ble_midi_rx_packet) with this server's notify
 * path as its TX sink, so editor SysEx replies leave as
 * notifications when the central subscribed.
 *
 * HONEST SCOPE: this is the ATT/GATT layer only. There is no
 * link layer, L2CAP, SMP pairing/bonding or encryption here —
 * the AC791N radio/HAL path is UNVERIFIED and nothing in this
 * file advertises, pairs or connects by itself. A future proven
 * radio HAL owns advertising/connect events and hands ATT PDUs
 * (L2CAP CID 0x0004 payloads) to flip_ble_gatt_rx_pdu, sending
 * whatever the TX sink emits back on that channel. BLE-MIDI
 * recommends encryption for the characteristic; enforcing it is
 * that HAL's job, and until it exists no connection is faked.
 * The advertising payload builder below only formats bytes for
 * that HAL. No heap; all state lives in the caller's struct.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

/* ATT MTU bounds: 23 is the BLE minimum every link starts at;
 * 247 matches a 251-byte LL payload (Data Length Extension),
 * so one notification can carry a 244-byte BLE-MIDI packet. */
#define FLIP_BLE_GATT_MTU_MIN 23u
#define FLIP_BLE_GATT_MTU_MAX 247u
#define FLIP_BLE_GATT_NAME_MAX 24u
/* Largest characteristic value this server accepts in one
 * (possibly prepare/execute-assembled) write: MTU_MAX - 3. */
#define FLIP_BLE_GATT_VALUE_MAX (FLIP_BLE_GATT_MTU_MAX - 3u)

/* Attribute handles (fixed table; see flip_ble_gatt.c). */
enum {
    FLIP_BLE_GATT_H_GAP_SERVICE = 0x0001,
    FLIP_BLE_GATT_H_GAP_NAME_DECL = 0x0002,
    FLIP_BLE_GATT_H_GAP_NAME = 0x0003,
    FLIP_BLE_GATT_H_GAP_APPEARANCE_DECL = 0x0004,
    FLIP_BLE_GATT_H_GAP_APPEARANCE = 0x0005,
    FLIP_BLE_GATT_H_MIDI_SERVICE = 0x0006,
    FLIP_BLE_GATT_H_MIDI_DECL = 0x0007,
    FLIP_BLE_GATT_H_MIDI_VALUE = 0x0008,
    FLIP_BLE_GATT_H_MIDI_CCCD = 0x0009,
    FLIP_BLE_GATT_H_LAST = FLIP_BLE_GATT_H_MIDI_CCCD
};

/* BLE-MIDI UUIDs in ATT wire order (little-endian, i.e. the
 * canonical text form byte-reversed). */
extern const uint8_t flip_ble_midi_service_uuid[16];
extern const uint8_t flip_ble_midi_char_uuid[16];

/* Outbound ATT PDU sink: responses and notifications, one PDU
 * per call, already bounded by the negotiated MTU. The radio
 * HAL queues these onto the ATT bearer; it must copy the bytes
 * before returning (the buffer is reused). */
typedef void (*flip_ble_gatt_tx_fn)(void *ctx, const uint8_t *pdu,
                                    uint16_t len);

typedef struct {
    uint32_t rx_pdus;         /* PDUs handed to rx_pdu */
    uint32_t tx_pdus;         /* PDUs emitted via the sink */
    uint32_t error_responses; /* ATT Error Responses sent */
    uint32_t mtu_exchanges;
    uint32_t midi_writes;     /* writes fed to the BLE-MIDI decoder */
    uint32_t cccd_writes;
    uint32_t notifications;   /* Handle Value Notifications sent */
    uint32_t notify_dropped;  /* notify refused (see return codes) */
    uint32_t malformed;       /* dropped: bad length/opcode/value */
    uint32_t unsupported;     /* dropped: signed write, peer notify… */
    uint32_t not_connected;   /* dropped: rx/notify while down */
} flip_ble_gatt_stats_t;

typedef struct {
    flip_ble_gatt_tx_fn tx;
    void *tx_ctx;
    char name[FLIP_BLE_GATT_NAME_MAX + 1u];
    uint8_t name_len;
    uint16_t server_mtu; /* our ceiling, reported on MTU exchange */
    uint16_t mtu;        /* effective MTU of this connection */
    bool connected;
    bool notify_enabled; /* CCCD bit 0, per-connection */
    /* Prepare-write assembly: one attribute, sequential chunks
     * (offset must not skip past what is buffered; overwriting
     * already-buffered bytes is allowed). */
    bool prepare_active;
    uint16_t prepare_handle;
    uint16_t prepare_len;
    uint8_t prepare_buf[FLIP_BLE_GATT_VALUE_MAX];
    flip_ble_gatt_stats_t stats;
} flip_ble_gatt_t;

/* Local (non-ATT) result codes. ATT-level failures are answered
 * with an Error Response PDU and still return FLIP_BLE_GATT_OK
 * from rx_pdu: the procedure was handled. */
enum {
    FLIP_BLE_GATT_OK = 0,
    FLIP_BLE_GATT_ERR_ARG = -1,
    FLIP_BLE_GATT_ERR_NOT_CONNECTED = -2,
    FLIP_BLE_GATT_ERR_NOT_SUBSCRIBED = -3, /* CCCD notifications off */
    FLIP_BLE_GATT_ERR_TOO_LONG = -4,       /* value > MTU - 3 */
    FLIP_BLE_GATT_ERR_MALFORMED = -5       /* dropped, no response */
};

/* Initialise a server. device_name NULL/empty -> "FLIPSIDE",
 * truncated to FLIP_BLE_GATT_NAME_MAX. server_mtu is clamped to
 * [23, 247]. tx may be NULL (responses/notifications counted
 * and dropped) for offline inspection. Starts disconnected. */
void flip_ble_gatt_init(flip_ble_gatt_t *srv, flip_ble_gatt_tx_fn tx,
                        void *tx_ctx, const char *device_name,
                        uint16_t server_mtu);
/* Connection lifecycle, driven by the radio HAL. Connect resets
 * per-connection state (MTU back to 23, CCCD off, prepare queue
 * cleared) and the BLE-MIDI decoder; disconnect does the same
 * and marks the server down. */
void flip_ble_gatt_connect(flip_ble_gatt_t *srv);
void flip_ble_gatt_disconnect(flip_ble_gatt_t *srv);

/* Feed one inbound ATT PDU (no L2CAP header). Responses and any
 * notifications triggered by a MIDI write leave via the TX sink
 * before this returns. */
int flip_ble_gatt_rx_pdu(flip_ble_gatt_t *srv, const uint8_t *pdu,
                         uint16_t len);

/* Send one BLE-MIDI packet to the central as a Handle Value
 * Notification. Refused (counted, nothing sent) when
 * disconnected, when the CCCD has notifications off, or when
 * the packet exceeds MTU - 3: chunking BLE-MIDI packets is the
 * caller's job (the decoder's replies are already <= 20 B). */
int flip_ble_gatt_notify_midi(flip_ble_gatt_t *srv,
                              const uint8_t *pkt, uint16_t len);
/* flip_ble_tx_fn adapter: ctx is the server. Lets any producer
 * of BLE-MIDI packets (decoder replies, a future synth/keys
 * source) notify through this server; refusals are counted in
 * stats.notify_dropped. Signature matches flip_ble_midi.h. */
void flip_ble_gatt_midi_tx(void *ctx, const uint8_t *pkt,
                           uint16_t len);

uint16_t flip_ble_gatt_mtu(const flip_ble_gatt_t *srv);
bool flip_ble_gatt_notify_enabled(const flip_ble_gatt_t *srv);

/* Format a legacy advertising payload: Flags (LE general
 * discoverable, BR/EDR not supported), Complete List of 128-bit
 * Service UUIDs (the MIDI service, so centrals filtering on it
 * find us), and the device name (Complete, or Shortened when
 * it does not fit the 31-byte legacy limit). Returns the byte
 * count, or -1 when cap is too small for flags + UUID list. */
int flip_ble_gatt_build_advertising(const flip_ble_gatt_t *srv,
                                    uint8_t *out, uint16_t cap);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_BLE_GATT_H */
