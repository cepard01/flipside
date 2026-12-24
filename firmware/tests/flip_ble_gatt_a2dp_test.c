/*
 * flip_ble_gatt_a2dp_test.c — offline tests for the portable
 * BLE ATT/GATT server (flip_ble_gatt) and the A2DP/SBC media
 * packet unpacker (flip_a2dp). Standalone: the app MIDI/editor
 * handlers the BLE-MIDI decoder dispatches into are stubbed
 * here and record what reached them, so a GATT write can be
 * proven to land in the real decoder. SBC frames are the same
 * verbatim ffmpeg encoder vectors pinned in flip_test.c.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_gatt.h"
#include "flip_ble_midi.h"
#include "flip_a2dp.h"
#include "flip_app.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); \
        failures++; \
    } \
} while (0)

/* ---- app handler stubs (decoder dispatch targets) ---- */
static int stub_cc_count, stub_pc_count, stub_note_count;
static uint8_t stub_last_cc, stub_last_cc_value, stub_last_pc;
void flip_app_midi_cc(uint8_t cc, uint8_t value)
{
    stub_cc_count++;
    stub_last_cc = cc;
    stub_last_cc_value = value;
}
void flip_app_midi_pc(uint8_t program)
{
    stub_pc_count++;
    stub_last_pc = program;
}
void flip_app_midi_note(bool on, uint8_t note, uint8_t velocity)
{
    (void)on; (void)note; (void)velocity;
    stub_note_count++;
}
void flip_app_midi_note_from(uint8_t source, bool on,
                             uint8_t note, uint8_t velocity)
{ (void)source; flip_app_midi_note(on, note, velocity); }
void flip_app_midi_pitch_bend(int16_t bend) { (void)bend; }
void flip_app_midi_realtime(uint8_t b, uint32_t ms)
{ (void)b; (void)ms; }
uint32_t flip_hal_ms(void) { return 0; }
int flip_app_editor_handle(const flip_proto_msg_t *msg,
                           uint8_t *resp_cmd, uint8_t *out,
                           uint32_t out_cap)
{
    (void)msg;
    if (out_cap < 2)
        return -1;
    *resp_cmd = FLIP_CMD_RESPONSE;
    out[0] = 'O';
    out[1] = 'K';
    return 2;
}

/* ---- ATT TX capture ---- */
#define CAP_MAX_PDUS 16
static uint8_t cap_pdu[CAP_MAX_PDUS][FLIP_BLE_GATT_MTU_MAX];
static uint16_t cap_len[CAP_MAX_PDUS];
static int cap_count;
static void cap_tx(void *ctx, const uint8_t *pdu, uint16_t len)
{
    (void)ctx;
    if (cap_count < CAP_MAX_PDUS && len <= FLIP_BLE_GATT_MTU_MAX) {
        memcpy(cap_pdu[cap_count], pdu, len);
        cap_len[cap_count] = len;
        cap_count++;
    }
}
static int rx(flip_ble_gatt_t *srv, const uint8_t *pdu, uint16_t len)
{
    cap_count = 0;
    return flip_ble_gatt_rx_pdu(srv, pdu, len);
}
#define RX(srv, ...) do { \
    static const uint8_t pdu_[] = { __VA_ARGS__ }; \
    rx_result = rx((srv), pdu_, (uint16_t)sizeof(pdu_)); \
} while (0)
static int rx_result;
static bool cap_is(int idx, const uint8_t *want, uint16_t len)
{
    return idx < cap_count && cap_len[idx] == len
        && memcmp(cap_pdu[idx], want, len) == 0;
}
#define CHECK_PDU(idx, name, ...) do { \
    static const uint8_t want_[] = { __VA_ARGS__ }; \
    CHECK(cap_is((idx), want_, (uint16_t)sizeof(want_)), name); \
} while (0)

/* ffmpeg SBC vectors (see flip_test.c for provenance). */
static const uint8_t sbc_joint[] = {
    0x9c,0xbd,0x05,0xe6,0xfe,0xb5,0x43,0x23,0x22,0x00,0x00,
    0x00,0x02,0x7b,0xdf,0x09,0x5f,0x59,0xb4,0x98,0x72,0x90,0xeb};
static const uint8_t sbc_mono[] = {
    0x9c,0xb1,0x13,0x3d,0xb6,0x53,0x33,0x23,0x7f,0x76,0xb0,
    0x0e,0xd6,0x09,0xda,0xc4,0xc3,0x1a,0x39,0xb1,0xc0,0x72,
    0x3f,0x61,0xaf,0xc3,0xb5,0xd6,0x76,0xb3,0xce,0xd5,0x7d,
    0xda,0x94,0x3b,0x50,0x67,0x6a,0x04,0xed,0x47,0x5d,0xaa,
    0x83,0xb5};
static const uint8_t sbc_stereo[] = {
    0x9c,0xb9,0x1d,0x88,0xb5,0x43,0x23,0x22,0xb5,0x43,0x23,
    0x22,0x7f,0xb6,0xfe,0xdc,0x01,0xb7,0xf6,0xe0,0x8d,0xc0,
    0xb7,0x0d,0x8e,0x1a,0x39,0x8c,0xd3,0x13,0x62,0x04,0xc4,
    0x13,0x63,0x1e,0xc4,0x7a,0xb6,0xf5,0x5b,0xbd,0x37,0x78,
    0xdc,0xad,0xb9,0x56,0xda,0x4d,0xb4,0x36,0x83,0x6d,0x05,
    0xb2,0x9b,0x65,0x2d,0x93,0x9b,0x26,0x6c,0xe8,0xd9,0xcb,
    0x6b,0xc6,0xd7,0x9b};

/* ---- A2DP frame capture ---- */
static int a2dp_frames;
static uint16_t a2dp_lens[8];
static uint32_t a2dp_timestamps[8];
static bool a2dp_reassembled[8];
static uint8_t a2dp_last[FLIP_A2DP_FRAME_MAX];
static uint16_t a2dp_last_len;
static void a2dp_cb(void *ctx, const flip_a2dp_frame_t *frame)
{
    (void)ctx;
    if (a2dp_frames < 8) {
        a2dp_lens[a2dp_frames] = frame->frame_len;
        a2dp_timestamps[a2dp_frames] = frame->timestamp;
        a2dp_reassembled[a2dp_frames] = frame->reassembled;
    }
    memcpy(a2dp_last, frame->frame, frame->frame_len);
    a2dp_last_len = frame->frame_len;
    a2dp_frames++;
}
static void a2dp_reset_capture(void)
{
    a2dp_frames = 0;
    a2dp_last_len = 0;
}
/* Build an RTP/A2DP packet: PT 96, SSRC 0x11223344. */
static uint16_t make_packet(uint8_t *out, uint16_t seq, uint32_t ts,
                            uint8_t media_hdr, const uint8_t *payload,
                            uint16_t payload_len)
{
    out[0] = 0x80;
    out[1] = 0x60;
    out[2] = (uint8_t)(seq >> 8);
    out[3] = (uint8_t)seq;
    out[4] = (uint8_t)(ts >> 24);
    out[5] = (uint8_t)(ts >> 16);
    out[6] = (uint8_t)(ts >> 8);
    out[7] = (uint8_t)ts;
    out[8] = 0x11; out[9] = 0x22; out[10] = 0x33; out[11] = 0x44;
    out[12] = media_hdr;
    memcpy(out + 13, payload, payload_len);
    return (uint16_t)(13u + payload_len);
}

int main(void)
{
    flip_ble_gatt_t srv;
    flip_ble_gatt_init(&srv, cap_tx, NULL, NULL, 247);

    /* ---- advertising payload ---- */
    {
        uint8_t adv[31];
        int n = flip_ble_gatt_build_advertising(&srv, adv, sizeof(adv));
        CHECK(n == 31, "adv fills legacy 31 bytes");
        CHECK(adv[0] == 2 && adv[1] == 0x01 && adv[2] == 0x06,
              "adv flags");
        CHECK(adv[3] == 17 && adv[4] == 0x07
              && memcmp(adv + 5, flip_ble_midi_service_uuid, 16) == 0,
              "adv complete 128-bit MIDI service UUID");
        CHECK(adv[21] == 9 && adv[22] == 0x09
              && memcmp(adv + 23, "FLIPSIDE", 8) == 0,
              "adv complete local name");
        CHECK(flip_ble_gatt_build_advertising(&srv, adv, 20) == -1,
              "adv refuses cap without room for UUID list");
        flip_ble_gatt_t named;
        flip_ble_gatt_init(&named, cap_tx, NULL,
                           "FLIPSIDE-POCKET-AMP-EXTRA", 247);
        n = flip_ble_gatt_build_advertising(&named, adv, sizeof(adv));
        CHECK(n == 31 && adv[22] == 0x08
              && memcmp(adv + 23, "FLIPSIDE", 8) == 0,
              "adv shortened name when it does not fit");
    }

    /* ---- disconnected: everything refused, nothing sent ---- */
    cap_count = 0;
    RX(&srv, 0x0A, 0x03, 0x00);
    CHECK(rx_result == FLIP_BLE_GATT_ERR_NOT_CONNECTED
          && cap_count == 0, "rx while disconnected refused");
    {
        const uint8_t pkt[] = { 0x80, 0x80, 0xB0, 20, 127 };
        CHECK(flip_ble_gatt_notify_midi(&srv, pkt, sizeof(pkt))
              == FLIP_BLE_GATT_ERR_NOT_CONNECTED,
              "notify while disconnected refused");
    }

    flip_ble_gatt_connect(&srv);
    CHECK(flip_ble_gatt_mtu(&srv) == 23, "MTU starts at 23");

    /* ---- MTU exchange ---- */
    RX(&srv, 0x02, 100, 0x00);
    CHECK_PDU(0, "mtu rsp reports server MTU 247", 0x03, 0xF7, 0x00);
    CHECK(flip_ble_gatt_mtu(&srv) == 100, "effective MTU = min");
    RX(&srv, 0x02, 0x00, 0x02); /* client 512 */
    CHECK(flip_ble_gatt_mtu(&srv) == 247, "effective MTU capped");
    flip_ble_gatt_disconnect(&srv);
    flip_ble_gatt_connect(&srv);
    RX(&srv, 0x02, 10, 0x00); /* below BLE minimum */
    CHECK(flip_ble_gatt_mtu(&srv) == 23, "client MTU clamped to 23");
    RX(&srv, 0x02, 100); /* malformed length */
    CHECK_PDU(0, "malformed mtu req error", 0x01, 0x02, 0x00, 0x00, 0x04);

    /* ---- discovery at MTU 23 ---- */
    RX(&srv, 0x10, 0x01, 0x00, 0xFF, 0xFF, 0x00, 0x28);
    CHECK_PDU(0, "read by group: GAP service first",
              0x11, 0x06, 0x01, 0x00, 0x05, 0x00, 0x00, 0x18);
    RX(&srv, 0x10, 0x06, 0x00, 0xFF, 0xFF, 0x00, 0x28);
    CHECK(cap_count == 1 && cap_len[0] == 22 && cap_pdu[0][0] == 0x11
          && cap_pdu[0][1] == 20
          && memcmp(cap_pdu[0] + 2, "\x06\x00\x09\x00", 4) == 0
          && memcmp(cap_pdu[0] + 6, flip_ble_midi_service_uuid, 16) == 0,
          "read by group: MIDI service, 128-bit UUID");
    RX(&srv, 0x10, 0x01, 0x00, 0xFF, 0xFF, 0x01, 0x28);
    CHECK_PDU(0, "read by group secondary: not found",
              0x01, 0x10, 0x01, 0x00, 0x0A);
    RX(&srv, 0x10, 0x01, 0x00, 0xFF, 0xFF, 0x00, 0x2A);
    CHECK_PDU(0, "read by group non-group type refused",
              0x01, 0x10, 0x01, 0x00, 0x10);
    {
        uint8_t req[23] = { 0x06, 0x01, 0x00, 0xFF, 0xFF, 0x00, 0x28 };
        memcpy(req + 7, flip_ble_midi_service_uuid, 16);
        /* 23-byte PDU fits MTU 23 exactly. */
        rx_result = rx(&srv, req, sizeof(req));
        CHECK_PDU(0, "find by type value: MIDI service",
                  0x07, 0x06, 0x00, 0x09, 0x00);
    }
    RX(&srv, 0x06, 0x01, 0x00, 0xFF, 0xFF, 0x00, 0x28, 0x00, 0x18);
    CHECK_PDU(0, "find by type value: GAP service",
              0x07, 0x01, 0x00, 0x05, 0x00);
    RX(&srv, 0x06, 0x01, 0x00, 0xFF, 0xFF, 0x00, 0x28, 0x0F, 0x18);
    CHECK_PDU(0, "find by type value: absent service",
              0x01, 0x06, 0x01, 0x00, 0x0A);
    RX(&srv, 0x04, 0x01, 0x00, 0x09, 0x00);
    CHECK(cap_count == 1 && cap_len[0] == 22
          && cap_pdu[0][0] == 0x05 && cap_pdu[0][1] == 0x01
          && cap_pdu[0][2] == 0x01 && cap_pdu[0][18] == 0x05,
          "find information 1..9: 16-bit entries stop at MTU");
    RX(&srv, 0x04, 0x06, 0x00, 0x09, 0x00);
    CHECK(cap_count == 1 && cap_len[0] == 10 && cap_pdu[0][1] == 0x01,
          "find information 6..9 stops before 128-bit handle 8");
    RX(&srv, 0x04, 0x08, 0x00, 0x09, 0x00);
    CHECK(cap_count == 1 && cap_len[0] == 20 && cap_pdu[0][1] == 0x02
          && memcmp(cap_pdu[0] + 4, flip_ble_midi_char_uuid, 16) == 0,
          "find information 8..9: 128-bit MIDI characteristic");
    RX(&srv, 0x04, 0x09, 0x00, 0x09, 0x00);
    CHECK_PDU(0, "find information CCCD",
              0x05, 0x01, 0x09, 0x00, 0x02, 0x29);
    RX(&srv, 0x04, 0x00, 0x00, 0x09, 0x00);
    CHECK_PDU(0, "find information start 0 invalid",
              0x01, 0x04, 0x00, 0x00, 0x01);
    RX(&srv, 0x08, 0x01, 0x00, 0xFF, 0xFF, 0x03, 0x28);
    CHECK(cap_count == 1 && cap_pdu[0][0] == 0x09
          && cap_pdu[0][1] == 7 && cap_len[0] == 16
          && cap_pdu[0][4] == 0x02 /* read-only name decl props */
          && cap_pdu[0][9] == 0x04 && cap_pdu[0][11] == 0x02,
          "read by type char decls: GAP pair, MIDI decl differs");
    RX(&srv, 0x08, 0x07, 0x00, 0x09, 0x00, 0x03, 0x28);
    CHECK(cap_count == 1 && cap_len[0] == 23 && cap_pdu[0][1] == 21
          && cap_pdu[0][4] == 0x16 /* read|write-no-rsp|notify */
          && cap_pdu[0][5] == 0x08
          && memcmp(cap_pdu[0] + 7, flip_ble_midi_char_uuid, 16) == 0,
          "read by type MIDI declaration properties/handle/UUID");
    {
        uint8_t req[21] = { 0x08, 0x01, 0x00, 0xFF, 0xFF };
        memcpy(req + 5, flip_ble_midi_char_uuid, 16);
        rx_result = rx(&srv, req, sizeof(req));
        CHECK_PDU(0, "read by type MIDI value reads empty",
                  0x09, 0x02, 0x08, 0x00);
    }
    RX(&srv, 0x08, 0x01, 0x00, 0xFF, 0xFF, 0x02, 0x29);
    CHECK_PDU(0, "read by type CCCD", 0x09, 0x04, 0x09, 0x00, 0x00, 0x00);
    {
        /* Device Name via its Bluetooth base UUID expansion. */
        uint8_t req[21] = { 0x08, 0x01, 0x00, 0xFF, 0xFF,
            0xFB,0x34,0x9B,0x5F,0x80,0x00,0x00,0x80,
            0x00,0x10,0x00,0x00,0x00,0x2A,0x00,0x00 };
        rx_result = rx(&srv, req, sizeof(req));
        CHECK(cap_count == 1 && cap_pdu[0][2] == 0x03
              && memcmp(cap_pdu[0] + 4, "FLIPSIDE", 8) == 0,
              "read by type base-UUID expansion matches 0x2A00");
    }
    RX(&srv, 0x08, 0x01, 0x00, 0xFF, 0xFF, 0x19, 0x2A);
    CHECK_PDU(0, "read by type absent UUID",
              0x01, 0x08, 0x01, 0x00, 0x0A);

    /* ---- plain reads ---- */
    RX(&srv, 0x0A, 0x03, 0x00);
    CHECK(cap_count == 1 && cap_len[0] == 9
          && memcmp(cap_pdu[0] + 1, "FLIPSIDE", 8) == 0,
          "read device name");
    RX(&srv, 0x0A, 0x05, 0x00);
    CHECK_PDU(0, "read appearance generic", 0x0B, 0x00, 0x00);
    RX(&srv, 0x0A, 0x08, 0x00);
    CHECK_PDU(0, "read MIDI value: no payload", 0x0B);
    RX(&srv, 0x0A, 0x09, 0x00);
    CHECK_PDU(0, "read CCCD off", 0x0B, 0x00, 0x00);
    RX(&srv, 0x0A, 0x34, 0x12);
    CHECK_PDU(0, "read invalid handle", 0x01, 0x0A, 0x34, 0x12, 0x01);
    RX(&srv, 0x0C, 0x03, 0x00, 0x00, 0x00);
    CHECK_PDU(0, "read blob of short value refused",
              0x01, 0x0C, 0x03, 0x00, 0x0B);
    RX(&srv, 0x0E, 0x03, 0x00, 0x05, 0x00, 0x09, 0x00);
    CHECK(cap_count == 1 && cap_len[0] == 13
          && memcmp(cap_pdu[0] + 1, "FLIPSIDE", 8) == 0
          && cap_pdu[0][9] == 0 && cap_pdu[0][12] == 0,
          "read multiple name+appearance+cccd");
    RX(&srv, 0x0E, 0x03, 0x00, 0x34, 0x12);
    CHECK_PDU(0, "read multiple invalid handle named",
              0x01, 0x0E, 0x34, 0x12, 0x01);

    /* Long device name: Read truncates, Read Blob continues. */
    {
        flip_ble_gatt_t long_srv;
        flip_ble_gatt_init(&long_srv, cap_tx, NULL,
                           "FLIPSIDE-POCKET-AMP-1234", 247);
        flip_ble_gatt_connect(&long_srv);
        RX(&long_srv, 0x0A, 0x03, 0x00);
        CHECK(cap_count == 1 && cap_len[0] == 23,
              "read long name truncates at MTU-1");
        RX(&long_srv, 0x0C, 0x03, 0x00, 22, 0x00);
        CHECK(cap_count == 1 && cap_len[0] == 3
              && memcmp(cap_pdu[0] + 1, "34", 2) == 0,
              "read blob returns the tail");
        RX(&long_srv, 0x0C, 0x03, 0x00, 24, 0x00);
        CHECK_PDU(0, "read blob at end: empty", 0x0D);
        RX(&long_srv, 0x0C, 0x03, 0x00, 25, 0x00);
        CHECK_PDU(0, "read blob past end: invalid offset",
                  0x01, 0x0C, 0x03, 0x00, 0x07);
    }

    /* ---- CCCD gating + notifications ---- */
    {
        const uint8_t pkt[] = { 0x80, 0x80, 0xB0, 20, 127 };
        cap_count = 0;
        CHECK(flip_ble_gatt_notify_midi(&srv, pkt, sizeof(pkt))
              == FLIP_BLE_GATT_ERR_NOT_SUBSCRIBED && cap_count == 0,
              "notify refused before CCCD subscribe");
    }
    RX(&srv, 0x12, 0x09, 0x00, 0x01, 0x00);
    CHECK_PDU(0, "cccd write request answered", 0x13);
    CHECK(flip_ble_gatt_notify_enabled(&srv), "cccd enables notify");
    RX(&srv, 0x0A, 0x09, 0x00);
    CHECK_PDU(0, "read CCCD on", 0x0B, 0x01, 0x00);
    {
        const uint8_t pkt[] = { 0x80, 0x80, 0xB0, 20, 127 };
        cap_count = 0;
        CHECK(flip_ble_gatt_notify_midi(&srv, pkt, sizeof(pkt))
              == FLIP_BLE_GATT_OK, "notify after subscribe");
        CHECK_PDU(0, "notification PDU shape",
                  0x1B, 0x08, 0x00, 0x80, 0x80, 0xB0, 20, 127);
        uint8_t big[21];
        memset(big, 0x80, sizeof(big));
        CHECK(flip_ble_gatt_notify_midi(&srv, big, sizeof(big))
              == FLIP_BLE_GATT_ERR_TOO_LONG,
              "notify longer than MTU-3 refused at MTU 23");
    }
    RX(&srv, 0x12, 0x09, 0x00, 0x01); /* CCCD wrong length */
    CHECK_PDU(0, "cccd short write error",
              0x01, 0x12, 0x09, 0x00, 0x0D);
    RX(&srv, 0x52, 0x09, 0x00, 0x00, 0x00); /* write cmd: silent */
    CHECK(rx_result == FLIP_BLE_GATT_OK && cap_count == 0
          && !flip_ble_gatt_notify_enabled(&srv),
          "cccd write command unsubscribes silently");
    RX(&srv, 0x52, 0x09, 0x00, 0x03, 0x00); /* notify+indicate bits */
    CHECK(flip_ble_gatt_notify_enabled(&srv),
          "cccd indication/reserved bits ignored");
    RX(&srv, 0x0A, 0x09, 0x00);
    CHECK_PDU(0, "cccd reads back masked", 0x0B, 0x01, 0x00);

    /* ---- MIDI writes feed the real decoder ---- */
    stub_cc_count = stub_pc_count = 0;
    RX(&srv, 0x52, 0x08, 0x00, 0x80, 0x80, 0xB0, 21, 127);
    CHECK(rx_result == FLIP_BLE_GATT_OK && cap_count == 0
          && stub_cc_count == 1 && stub_last_cc == 21
          && stub_last_cc_value == 127,
          "write-no-response CC reaches decoder");
    RX(&srv, 0x12, 0x08, 0x00, 0x80, 0x80, 0xC0, 3);
    CHECK_PDU(0, "midi write request answered", 0x13);
    CHECK(stub_pc_count == 1 && stub_last_pc == 3,
          "write-request PC reaches decoder");
    RX(&srv, 0x12, 0x07, 0x00, 0x01);
    CHECK_PDU(0, "write to declaration refused",
              0x01, 0x12, 0x07, 0x00, 0x03);
    RX(&srv, 0x12, 0x08, 0x00);
    CHECK_PDU(0, "empty midi write refused",
              0x01, 0x12, 0x08, 0x00, 0x0D);
    RX(&srv, 0x52, 0x34, 0x12, 0x80, 0x80);
    CHECK(rx_result == FLIP_BLE_GATT_ERR_MALFORMED && cap_count == 0,
          "write command to invalid handle dropped silently");

    /* Identity SysEx in, notification out (CCCD still on). */
    RX(&srv, 0x52, 0x08, 0x00,
       0x80, 0x80, 0xF0, 0x7E, 0x7F, 0x06, 0x01, 0x80, 0xF7);
    CHECK(cap_count == 1 && cap_pdu[0][0] == 0x1B
          && cap_pdu[0][5] == 0xF0 && cap_pdu[0][6] == 0x7E,
          "identity SysEx reply leaves as notification");
    /* Editor PING SysEx through GATT (stub editor answers OK). */
    {
        uint8_t body[6] = {1, FLIP_CMD_PING, 0, 0, 0, 0};
        uint16_t crc = flip_proto_crc16(body, 4);
        body[4] = (uint8_t)crc;
        body[5] = (uint8_t)(crc >> 8);
        uint8_t wire[16];
        int wn = 0;
        wire[wn++] = 0xF0; wire[wn++] = 'F'; wire[wn++] = 'S';
        uint8_t hdr = 0;
        for (int i = 0; i < 6; i++)
            if (body[i] & 0x80)
                hdr = (uint8_t)(hdr | (1u << i));
        wire[wn++] = hdr;
        for (int i = 0; i < 6; i++)
            wire[wn++] = (uint8_t)(body[i] & 0x7F);
        wire[wn++] = 0xF7;
        uint8_t pdu[24];
        pdu[0] = 0x52; pdu[1] = 0x08; pdu[2] = 0x00;
        pdu[3] = 0x80; pdu[4] = 0x80;
        memcpy(pdu + 5, wire, (size_t)wn - 1);
        pdu[5 + wn - 1] = 0x80; /* timestamp before F7 */
        pdu[5 + wn] = 0xF7;
        rx_result = rx(&srv, pdu, (uint16_t)(wn + 6));
        CHECK(cap_count >= 1 && cap_pdu[0][0] == 0x1B
              && cap_pdu[0][5] == 0xF0 && cap_pdu[0][6] == 'F'
              && cap_pdu[0][7] == 'S',
              "editor PING reply leaves as notification");
    }
    /* Same identity request with CCCD off: decoded, reply dropped. */
    RX(&srv, 0x52, 0x09, 0x00, 0x00, 0x00);
    {
        uint32_t dropped_before = srv.stats.notify_dropped;
        RX(&srv, 0x52, 0x08, 0x00,
           0x80, 0x80, 0xF0, 0x7E, 0x7F, 0x06, 0x01, 0x80, 0xF7);
        CHECK(cap_count == 0
              && srv.stats.notify_dropped > dropped_before,
              "reply dropped+counted when unsubscribed");
    }
    RX(&srv, 0x52, 0x09, 0x00, 0x01, 0x00); /* resubscribe */

    /* ---- prepare / execute write ---- */
    stub_cc_count = 0;
    RX(&srv, 0x16, 0x08, 0x00, 0x00, 0x00, 0x80, 0x80, 0xB0);
    CHECK(cap_count == 1 && cap_pdu[0][0] == 0x17
          && cap_len[0] == 8, "prepare write echoes chunk");
    RX(&srv, 0x16, 0x09, 0x00, 0x00, 0x00, 0x01, 0x00);
    CHECK_PDU(0, "prepare second attribute: queue full",
              0x01, 0x16, 0x09, 0x00, 0x09);
    RX(&srv, 0x16, 0x08, 0x00, 0x03, 0x00, 22, 127);
    CHECK(cap_count == 1 && cap_pdu[0][0] == 0x17,
          "prepare second chunk");
    CHECK(stub_cc_count == 0, "nothing dispatched before execute");
    RX(&srv, 0x18, 0x01);
    CHECK_PDU(0, "execute write answered", 0x19);
    CHECK(stub_cc_count == 1 && stub_last_cc == 22,
          "assembled packet dispatched on execute");
    /* Cancel path. */
    RX(&srv, 0x16, 0x08, 0x00, 0x00, 0x00, 0x80, 0x80, 0xB0, 20, 127);
    RX(&srv, 0x18, 0x00);
    CHECK_PDU(0, "execute cancel answered", 0x19);
    CHECK(stub_cc_count == 1, "cancelled prepare never dispatched");
    /* Offset skip refused; execute with empty queue is fine. */
    RX(&srv, 0x16, 0x08, 0x00, 0x05, 0x00, 0x80);
    CHECK_PDU(0, "prepare offset skip refused",
              0x01, 0x16, 0x08, 0x00, 0x07);
    RX(&srv, 0x18, 0x01);
    CHECK_PDU(0, "execute empty queue answered", 0x19);
    RX(&srv, 0x18, 0x02);
    CHECK_PDU(0, "execute bad flags refused",
              0x01, 0x18, 0x00, 0x00, 0x04);
    /* Prepare a packet longer than the MTU (identity SysEx in
     * two chunks at MTU 23) and execute it. */
    {
        static const uint8_t ident[] = {
            0x80, 0x80, 0xF0, 0x7E, 0x7F, 0x06, 0x01, 0x80, 0xF7 };
        uint8_t pdu[23];
        pdu[0] = 0x16; pdu[1] = 0x08; pdu[2] = 0x00;
        pdu[3] = 0; pdu[4] = 0;
        memcpy(pdu + 5, ident, 5);
        rx_result = rx(&srv, pdu, 10);
        pdu[3] = 5;
        memcpy(pdu + 5, ident + 5, 4);
        rx_result = rx(&srv, pdu, 9);
        RX(&srv, 0x18, 0x01);
        CHECK(cap_count == 2 && cap_pdu[0][0] == 0x19
              && cap_pdu[1][0] == 0x1B,
              "prepare/execute identity reply notified");
    }

    /* ---- robustness: unknown/oversize/peer-role PDUs ---- */
    RX(&srv, 0x20, 0x08, 0x00); /* Read Multiple Variable: unknown */
    CHECK_PDU(0, "unknown request refused",
              0x01, 0x20, 0x00, 0x00, 0x06);
    RX(&srv, 0x13); /* a response PDU from the peer */
    CHECK(rx_result == FLIP_BLE_GATT_ERR_MALFORMED && cap_count == 0,
          "peer response PDU dropped");
    RX(&srv, 0xD2, 0x08, 0x00, 0x80, 0x80, 1, 2, 3, 4, 5, 6, 7, 8,
       9, 10, 11, 12);
    CHECK(rx_result == FLIP_BLE_GATT_ERR_MALFORMED && cap_count == 0,
          "signed write dropped (no CSRK)");
    RX(&srv, 0x1B, 0x08, 0x00, 0x80, 0x80);
    CHECK(rx_result == FLIP_BLE_GATT_ERR_MALFORMED && cap_count == 0,
          "peer notification dropped (server role)");
    RX(&srv, 0x1E);
    CHECK(rx_result == FLIP_BLE_GATT_OK && cap_count == 0,
          "confirmation is inert");
    {
        uint8_t big[30];
        memset(big, 0x80, sizeof(big));
        big[0] = 0x12; big[1] = 0x08; big[2] = 0x00;
        rx_result = rx(&srv, big, sizeof(big)); /* > MTU 23 */
        CHECK_PDU(0, "oversize request error",
                  0x01, 0x12, 0x00, 0x00, 0x04);
        big[0] = 0x52;
        rx_result = rx(&srv, big, sizeof(big));
        CHECK(rx_result == FLIP_BLE_GATT_ERR_MALFORMED
              && cap_count == 0, "oversize command dropped silently");
    }
    cap_count = 0;
    CHECK(flip_ble_gatt_rx_pdu(&srv, NULL, 0)
          == FLIP_BLE_GATT_ERR_MALFORMED && cap_count == 0,
          "empty PDU dropped");

    /* Disconnect resets CCCD + MTU; reconnect needs resubscribe. */
    flip_ble_gatt_disconnect(&srv);
    CHECK(flip_ble_gatt_mtu(&srv) == 23
          && !flip_ble_gatt_notify_enabled(&srv),
          "disconnect resets MTU and CCCD");
    flip_ble_gatt_connect(&srv);
    {
        const uint8_t pkt[] = { 0x80, 0x80, 0xB0, 20, 127 };
        CHECK(flip_ble_gatt_notify_midi(&srv, pkt, sizeof(pkt))
              == FLIP_BLE_GATT_ERR_NOT_SUBSCRIBED,
              "reconnect starts unsubscribed");
    }
    /* Large MTU: long notification fits. */
    RX(&srv, 0x02, 0xF7, 0x00);
    RX(&srv, 0x52, 0x09, 0x00, 0x01, 0x00);
    {
        uint8_t pkt[100];
        memset(pkt, 0x80, sizeof(pkt));
        cap_count = 0;
        CHECK(flip_ble_gatt_notify_midi(&srv, pkt, sizeof(pkt))
              == FLIP_BLE_GATT_OK && cap_len[0] == 103,
              "long notification at MTU 247");
    }
    CHECK(srv.stats.midi_writes >= 5 && srv.stats.notifications >= 3
          && srv.stats.error_responses >= 5
          && srv.stats.mtu_exchanges >= 3,
          "gatt stats accumulate");

    /* ================= A2DP / SBC unpacking ================= */
    {
        uint8_t payload[sizeof(sbc_mono) + sizeof(sbc_joint)];
        memcpy(payload, sbc_mono, sizeof(sbc_mono));
        memcpy(payload + sizeof(sbc_mono), sbc_joint,
               sizeof(sbc_joint));
        uint8_t pkt[13 + sizeof(payload)];
        uint16_t n = make_packet(pkt, 7, 44100, 0x02, payload,
                                 (uint16_t)sizeof(payload));
        flip_a2dp_packet_t info;
        CHECK(flip_a2dp_parse_sbc_packet(pkt, n, &info) == FLIP_A2DP_OK
              && info.sequence == 7 && info.timestamp == 44100
              && info.ssrc == 0x11223344 && info.payload_type == 96
              && !info.fragmented && info.count == 2
              && info.payload_len == sizeof(payload),
              "a2dp header parse");
        a2dp_reset_capture();
        uint16_t frames = 0;
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, a2dp_cb, NULL,
                                          &frames) == FLIP_A2DP_OK
              && frames == 2 && a2dp_frames == 2
              && a2dp_lens[0] == sizeof(sbc_mono)
              && a2dp_lens[1] == sizeof(sbc_joint)
              && a2dp_timestamps[0] == 44100
              && a2dp_timestamps[1] == 44100 + 128,
              "a2dp two frames, timestamps advance by samples");
        /* Declared count disagrees with payload tiling. */
        n = make_packet(pkt, 8, 0, 0x01, payload,
                        (uint16_t)sizeof(payload));
        a2dp_reset_capture();
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, a2dp_cb, NULL,
                                          &frames)
              == FLIP_A2DP_BAD_FRAME && frames == 1,
              "a2dp trailing frames vs count rejected");
        n = make_packet(pkt, 8, 0, 0x03, payload,
                        (uint16_t)sizeof(payload));
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, a2dp_cb, NULL,
                                          &frames)
              == FLIP_A2DP_BAD_FRAME && frames == 2,
              "a2dp missing frame vs count rejected");
        /* Corrupt SBC frame (scale factor bit) fails CRC. */
        uint8_t bad[sizeof(sbc_joint)];
        memcpy(bad, sbc_joint, sizeof(bad));
        bad[5] ^= 0x40;
        n = make_packet(pkt, 9, 0, 0x01, bad, (uint16_t)sizeof(bad));
        a2dp_reset_capture();
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, a2dp_cb, NULL,
                                          &frames)
              == FLIP_A2DP_BAD_FRAME && a2dp_frames == 0,
              "a2dp corrupt SBC frame rejected, none delivered");
        /* Header-level rejections. */
        n = make_packet(pkt, 9, 0, 0x01, sbc_mono,
                        (uint16_t)sizeof(sbc_mono));
        pkt[0] = 0x40; /* RTP version 1 */
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, NULL, NULL, NULL)
              == FLIP_A2DP_BAD_VERSION, "a2dp bad RTP version");
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, 10, NULL, NULL, NULL)
              == FLIP_A2DP_SHORT, "a2dp truncated header");
        n = make_packet(pkt, 9, 0, 0x00, sbc_mono,
                        (uint16_t)sizeof(sbc_mono));
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, NULL, NULL, NULL)
              == FLIP_A2DP_BAD_MEDIA_HDR, "a2dp zero frame count");
        n = make_packet(pkt, 9, 0, 0x41, sbc_mono,
                        (uint16_t)sizeof(sbc_mono));
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, NULL, NULL, NULL)
              == FLIP_A2DP_BAD_MEDIA_HDR,
              "a2dp S bit without fragmentation");
        n = make_packet(pkt, 9, 0, 0xA2, sbc_mono,
                        (uint16_t)sizeof(sbc_mono));
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, NULL, NULL, NULL)
              == FLIP_A2DP_BAD_MEDIA_HDR,
              "a2dp L bit with remaining count 2");
        n = make_packet(pkt, 9, 0, 0xC2, sbc_mono, 20);
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, NULL, NULL, NULL)
              == FLIP_A2DP_FRAGMENTED,
              "a2dp fragment refused by one-shot unpack");
    }
    /* CSRC list + header extension + RTP padding are skipped. */
    {
        uint8_t pkt[64 + sizeof(sbc_mono)];
        uint16_t n = 0;
        pkt[n++] = 0xB1; /* V2, padding, extension, 1 CSRC */
        pkt[n++] = 0xE0; /* marker + PT 96 */
        pkt[n++] = 0; pkt[n++] = 42;
        pkt[n++] = 0; pkt[n++] = 0; pkt[n++] = 0x04; pkt[n++] = 0x00;
        pkt[n++] = 0x11; pkt[n++] = 0x22; pkt[n++] = 0x33; pkt[n++] = 0x44;
        pkt[n++] = 0x55; pkt[n++] = 0x66; pkt[n++] = 0x77; pkt[n++] = 0x88;
        pkt[n++] = 0xBE; pkt[n++] = 0xDE; pkt[n++] = 0; pkt[n++] = 1;
        pkt[n++] = 1; pkt[n++] = 2; pkt[n++] = 3; pkt[n++] = 4;
        pkt[n++] = 0x01; /* media header: 1 frame */
        memcpy(pkt + n, sbc_mono, sizeof(sbc_mono));
        n = (uint16_t)(n + sizeof(sbc_mono));
        pkt[n++] = 0; pkt[n++] = 0; pkt[n++] = 3; /* padding */
        flip_a2dp_packet_t info;
        CHECK(flip_a2dp_parse_sbc_packet(pkt, n, &info) == FLIP_A2DP_OK
              && info.marker && info.sequence == 42
              && info.payload_len == sizeof(sbc_mono),
              "a2dp CSRC/extension/padding skipped");
        a2dp_reset_capture();
        CHECK(flip_a2dp_unpack_sbc_packet(pkt, n, a2dp_cb, NULL, NULL)
              == FLIP_A2DP_OK && a2dp_frames == 1,
              "a2dp padded packet unpacks");
        pkt[n - 1] = 0x7F; /* impossible padding count */
        CHECK(flip_a2dp_parse_sbc_packet(pkt, n, &info)
              == FLIP_A2DP_BAD_PADDING, "a2dp impossible padding");
    }
    /* Fragmented frame reassembly (stereo frame in 3 pieces). */
    {
        flip_a2dp_sbc_rx_t rxstate;
        flip_a2dp_sbc_rx_init(&rxstate);
        uint8_t pkt[128];
        a2dp_reset_capture();
        uint16_t n = make_packet(pkt, 10, 96000, 0xC3, sbc_stereo, 25);
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_OK && a2dp_frames == 0,
              "a2dp first fragment buffered");
        n = make_packet(pkt, 11, 96000, 0x82, sbc_stereo + 25, 25);
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_OK && a2dp_frames == 0,
              "a2dp middle fragment buffered");
        n = make_packet(pkt, 12, 96000, 0xA1, sbc_stereo + 50,
                        (uint16_t)(sizeof(sbc_stereo) - 50));
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_OK && a2dp_frames == 1
              && a2dp_reassembled[0]
              && a2dp_timestamps[0] == 96000
              && a2dp_last_len == sizeof(sbc_stereo)
              && memcmp(a2dp_last, sbc_stereo,
                        sizeof(sbc_stereo)) == 0,
              "a2dp fragmented frame reassembled byte-exact");
        CHECK(rxstate.stats.reassembled == 1
              && rxstate.stats.fragmented_packets == 3,
              "a2dp reassembly stats");
        /* Sequence gap abandons the partial frame. */
        n = make_packet(pkt, 20, 0, 0xC3, sbc_stereo, 25);
        (void)flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL);
        n = make_packet(pkt, 22, 0, 0x82, sbc_stereo + 25, 25);
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_BAD_FRAGMENT
              && rxstate.stats.seq_gaps == 1
              && rxstate.stats.dropped_fragments == 1,
              "a2dp fragment sequence gap drops partial");
        n = make_packet(pkt, 23, 0, 0xA1, sbc_stereo + 50,
                        (uint16_t)(sizeof(sbc_stereo) - 50));
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_BAD_FRAGMENT,
              "a2dp orphan last fragment rejected");
        /* Broken countdown and changed timestamp. */
        n = make_packet(pkt, 30, 100, 0xC3, sbc_stereo, 25);
        (void)flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL);
        n = make_packet(pkt, 31, 100, 0xA1, sbc_stereo + 25, 25);
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_BAD_FRAGMENT,
              "a2dp fragment countdown break rejected");
        n = make_packet(pkt, 40, 100, 0xC2, sbc_stereo, 25);
        (void)flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL);
        n = make_packet(pkt, 41, 228, 0xA1, sbc_stereo + 25,
                        (uint16_t)(sizeof(sbc_stereo) - 25));
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_BAD_FRAGMENT,
              "a2dp fragment timestamp change rejected");
        /* Unfragmented packet interrupts a partial frame. */
        a2dp_reset_capture();
        n = make_packet(pkt, 50, 0, 0xC2, sbc_stereo, 25);
        (void)flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL);
        n = make_packet(pkt, 51, 0, 0x01, sbc_mono,
                        (uint16_t)sizeof(sbc_mono));
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_OK && a2dp_frames == 1
              && !a2dp_reassembled[0],
              "a2dp whole packet after partial still delivered");
        /* Single-fragment frame (S+L, count 1). */
        a2dp_reset_capture();
        n = make_packet(pkt, 60, 0, 0xE1, sbc_joint,
                        (uint16_t)sizeof(sbc_joint));
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_OK && a2dp_frames == 1
              && a2dp_reassembled[0],
              "a2dp single-fragment frame delivered");
        /* Reassembled bytes that are not a valid frame. */
        uint8_t bad[sizeof(sbc_joint)];
        memcpy(bad, sbc_joint, sizeof(bad));
        bad[5] ^= 0x40;
        n = make_packet(pkt, 70, 0, 0xC2, bad, 10);
        (void)flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL);
        n = make_packet(pkt, 71, 0, 0xA1, bad + 10,
                        (uint16_t)(sizeof(bad) - 10));
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, pkt, n, a2dp_cb, NULL)
              == FLIP_A2DP_BAD_FRAME,
              "a2dp reassembled corrupt frame rejected");
        /* Oversize fragment. */
        static uint8_t huge[13 + FLIP_A2DP_FRAME_MAX + 16];
        static uint8_t zeros[FLIP_A2DP_FRAME_MAX + 16];
        n = make_packet(huge, 80, 0, 0xC2, zeros,
                        (uint16_t)sizeof(zeros));
        CHECK(flip_a2dp_sbc_rx_packet(&rxstate, huge, n, a2dp_cb, NULL)
              == FLIP_A2DP_TOO_LARGE, "a2dp oversize fragment refused");
    }

    printf(failures ? "RESULT: %d FAILURE(S)\n"
                    : "RESULT: ALL PASS (ble gatt + a2dp)\n",
           failures);
    return failures ? 1 : 0;
}
