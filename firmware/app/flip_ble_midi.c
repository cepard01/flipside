/*
 * flip_ble_midi.c — BLE-MIDI packet decoder + editor dispatch.
 * Original implementation of the public BLE-MIDI packet format
 * (header/timestamp bytes, running status, SysEx continuation).
 * Packet layer only: no radio stack (see flip_ble_midi.h).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_ble_midi.h"
#include "flip_app.h"
#include "flip_proto.h"
#include <string.h>

/* Packed editor SysEx bound, same as USB-MIDI: proto frame body
 * <= 4+256+2 = 262 bytes, packed 262 + ceil(262/7) = 300, plus
 * F0 'F' 'S' F7. Editor replies are capped at 144 B payload
 * (largest today: a 128 B backup chunk + 4 B header). */
#define FLIP_BLE_SYSEX_MAX 320u
#define FLIP_BLE_RESP_MAX 144u
static uint8_t sysex_buf[FLIP_BLE_SYSEX_MAX];
static uint16_t sysex_len;
static bool sysex_active;
static uint8_t running_status; /* 0 = none */
static flip_ble_midi_stats_t stats;
static flip_proto_msg_t msg;
static uint8_t resp_payload[FLIP_BLE_RESP_MAX];

void flip_ble_midi_reset(void)
{
    sysex_len = 0;
    sysex_active = false;
    running_status = 0;
    memset(&stats, 0, sizeof(stats));
}
const flip_ble_midi_stats_t *flip_ble_midi_stats(void)
{ return &stats; }

int flip_ble_midi_encode_cc(uint8_t cc, uint8_t value,
                            uint8_t *out, uint16_t cap)
{
    if (!out || cap < 5 || cc > 127 || value > 127) return -1;
    out[0] = 0x80; /* header: timestamp high bits 0 */
    out[1] = 0x80; /* timestamp low 0 */
    out[2] = 0xB0; out[3] = cc; out[4] = value;
    return 5;
}
int flip_ble_midi_encode_pc(uint8_t program, uint8_t *out, uint16_t cap)
{
    if (!out || cap < 4 || program > 127) return -1;
    out[0] = 0x80; out[1] = 0x80; out[2] = 0xC0; out[3] = program;
    return 4;
}

/* Emit a complete SysEx message as BLE-MIDI packets: header +
 * timestamp-low, then data; the timestamp-low before F7 is part
 * of the format, so the final packet carries it explicitly. */
static void send_sysex(const uint8_t *data, uint16_t len,
                       flip_ble_tx_fn tx, void *ctx)
{
    uint16_t pos = 0;
    while (pos < len) {
        uint8_t pkt[20];
        uint16_t n = 0;
        pkt[n++] = 0x80; /* header */
        pkt[n++] = 0x80; /* timestamp low */
        while (pos < len && n < sizeof(pkt)) {
            if (data[pos] == 0xF7 && n + 2 > (uint16_t)sizeof(pkt))
                break; /* F7 + its timestamp go in the next packet */
            if (data[pos] == 0xF7)
                pkt[n++] = 0x80; /* timestamp before F7 */
            pkt[n++] = data[pos++];
        }
        if (tx) tx(ctx, pkt, n);
        stats.tx_packets++;
    }
}

static void handle_sysex(flip_ble_tx_fn tx, void *ctx)
{
    /* Universal identity request: F0 7E <dev> 06 01 F7. */
    if (sysex_len == 6 && sysex_buf[1] == 0x7E &&
        sysex_buf[3] == 0x06 && sysex_buf[4] == 0x01) {
        static const uint8_t identity[] = {
            0xF0, 0x7E, 0x00, 0x06, 0x02, 0x7D, /* development ID */
            0x01, 0x00,                         /* family: FLIPSIDE */
            0x01, 0x00,                         /* model: Pocket AMP */
            0x01, 0x00, 0x00, 0x00,             /* version 1.0.0.0 */
            0xF7
        };
        send_sysex(identity, (uint16_t)sizeof(identity), tx, ctx);
        stats.sysex_ok++;
        return;
    }
    /* Editor frame: F0 'F' 'S' <packed ver..crc> F7. Unpack in
     * place over the packed body (writes never pass reads). */
    if (sysex_len < 5 || sysex_buf[1] != 'F' || sysex_buf[2] != 'S') {
        stats.sysex_bad++;
        return;
    }
    uint16_t body = flip_proto_unpack7(sysex_buf + 3,
                                       (uint16_t)(sysex_len - 4),
                                       sysex_buf + 3,
                                       (uint16_t)(sizeof(sysex_buf) - 4));
    if (body == 0) { stats.sysex_bad++; return; }
    sysex_buf[3 + body] = 0xF7;
    flip_proto_parser_t parser;
    flip_proto_init(&parser);
    bool ready = false;
    for (uint16_t i = 0; i < body + 4; i++)
        ready = flip_proto_feed(&parser, sysex_buf[i], &msg);
    if (!ready) { stats.sysex_bad++; return; }
    uint8_t resp_cmd = FLIP_CMD_ERROR;
    int rlen = flip_app_editor_handle(&msg, &resp_cmd, resp_payload,
                                      (uint32_t)sizeof(resp_payload));
    if (rlen < 0) { stats.sysex_bad++; return; }
    /* Reuse sysex_buf for the reply frame and msg.payload as the
     * packed wire scratch: both are dead once the editor ran,
     * which keeps portable BSS inside budget. */
    int flen = flip_proto_encode(resp_cmd, resp_payload,
                                 (uint16_t)rlen, sysex_buf,
                                 (uint32_t)sizeof(sysex_buf));
    if (flen < 0) { stats.sysex_bad++; return; }
    uint8_t *wire = msg.payload;
    wire[0] = 0xF0; wire[1] = 'F'; wire[2] = 'S';
    uint16_t packed = flip_proto_pack7(sysex_buf + 3,
                                       (uint16_t)(flen - 4),
                                       wire + 3,
                                       (uint16_t)(sizeof(msg.payload) - 4));
    if (packed == 0) { stats.sysex_bad++; return; }
    wire[3 + packed] = 0xF7;
    send_sysex(wire, (uint16_t)(packed + 4), tx, ctx);
    stats.sysex_ok++;
}

/* Data bytes a status byte carries, -1 = not a channel/system
 * message this decoder frames (SysEx/realtime handled apart). */
static int status_data_len(uint8_t status)
{
    if (status < 0xF0) {
        uint8_t hi = (uint8_t)(status & 0xF0u);
        return (hi == 0xC0 || hi == 0xD0) ? 1 : 2;
    }
    if (status == 0xF1 || status == 0xF3) return 1;
    if (status == 0xF2) return 2;
    if (status == 0xF6) return 0;
    return -1; /* F4/F5 undefined, F7 stray, realtime handled apart */
}

static void dispatch(uint8_t status, const uint8_t *data)
{
    stats.messages++;
    if ((status & 0xF0u) == 0xB0u) {
        flip_app_midi_cc(data[0], data[1]);
        stats.cc++;
    } else if ((status & 0xF0u) == 0xC0u) {
        flip_app_midi_pc(data[0]);
        stats.pc++;
    } else if ((status & 0xF0u) == 0x90u) {
        flip_app_midi_note_from(FLIP_KEYS_SRC_BLE,
                                data[1] != 0, data[0], data[1]);
    } else if ((status & 0xF0u) == 0x80u) {
        flip_app_midi_note_from(FLIP_KEYS_SRC_BLE, false,
                                data[0], 0);
    } else if ((status & 0xF0u) == 0xE0u) {
        flip_app_midi_pitch_bend((int16_t)(((uint16_t)data[1] << 7) |
                                           data[0]) - 8192);
    }
    /* System-common: framed and counted only. */
}

void flip_ble_midi_rx_packet(const uint8_t *pkt, uint16_t len,
                             flip_ble_tx_fn tx, void *tx_ctx)
{
    if (!pkt || len < 2) { stats.malformed++; return; }
    /* Header: bits 7-6 set, timestamp high in bits 5-0. */
    if ((pkt[0] & 0xC0u) != 0x80u) { stats.malformed++; return; }
    stats.rx_packets++;
    uint16_t i = 1;
    bool expect_ts = true; /* timestamp-low precedes each message */
    while (i < len) {
        uint8_t b = pkt[i];
        if (expect_ts) {
            if (!(b & 0x80u)) { stats.malformed++; return; }
            i++; /* timestamp low: value not needed for control */
            expect_ts = false;
            continue;
        }
        if (sysex_active) {
            if (b == 0xF7) {
                if (sysex_len >= FLIP_BLE_SYSEX_MAX) {
                    stats.sysex_bad++;
                } else {
                    sysex_buf[sysex_len++] = b;
                    handle_sysex(tx, tx_ctx);
                }
                sysex_active = false;
                sysex_len = 0;
                i++;
                expect_ts = true;
            } else if (b & 0x80u) {
                /* Timestamp-low before F7 (or a real-time byte
                 * inside SysEx): consume it and look at the next
                 * byte on the next pass. Anything else with the
                 * MSB set aborts the SysEx. */
                if (i + 1 < len &&
                    (pkt[i + 1] == 0xF7 || pkt[i + 1] >= 0xF8)) {
                    i++;
                    if (pkt[i] >= 0xF8) { /* real-time: clock
                        sync, SysEx continues */
                        flip_app_midi_realtime(pkt[i], flip_hal_ms());
                        stats.messages++;
                        i++;
                    }
                    /* F7 falls through to the branch above */
                } else {
                    stats.sysex_bad++;
                    sysex_active = false;
                    sysex_len = 0;
                    i++;
                    expect_ts = true;
                }
            } else {
                if (sysex_len >= FLIP_BLE_SYSEX_MAX) {
                    stats.sysex_bad++;
                    sysex_active = false;
                    sysex_len = 0;
                    return;
                }
                sysex_buf[sysex_len++] = b;
                i++;
            }
            continue;
        }
        if (b >= 0xF8) { /* real-time: running status survives */
            flip_app_midi_realtime(b, flip_hal_ms());
            stats.messages++;
            i++;
            expect_ts = true;
            continue;
        }
        if (b == 0xF0) { /* SysEx start */
            sysex_active = true;
            sysex_len = 0;
            sysex_buf[sysex_len++] = b;
            running_status = 0;
            i++;
            continue; /* data bytes follow without a timestamp */
        }
        uint8_t status;
        if (b & 0x80u) {
            status = b;
            i++;
            if (status < 0xF0) running_status = status;
            else running_status = 0; /* system common clears it */
        } else if (running_status) {
            status = running_status; /* data byte stays at pkt[i] */
        } else {
            stats.malformed++; /* data with no running status */
            return; /* resync on the next packet header */
        }
        int need = status_data_len(status);
        if (need < 0) {
            stats.malformed++;
            expect_ts = true;
            continue;
        }
        uint8_t data[2] = { 0, 0 };
        bool truncated = false;
        for (int d = 0; d < need; d++) {
            if (i >= len || (pkt[i] & 0x80u)) {
                truncated = true; /* split messages: not framed */
                break;
            }
            data[d] = pkt[i++];
        }
        if (truncated) {
            stats.malformed++;
            return; /* resync on the next packet header */
        }
        dispatch(status, data);
        expect_ts = true;
    }
}
