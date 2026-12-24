#ifndef FLIP_PROTO_H
#define FLIP_PROTO_H
/*
 * flip_proto.h — Editor/control protocol base (transport-agnostic:
 * USB-MIDI SysEx, BLE-MIDI or UART carry the same frames).
 * Frame: F0 'F' 'S' ver cmd len_lo len_hi payload[len] crc16_lo crc16_hi F7
 * CRC16-CCITT over ver..payload. Payload max 256 B. Parser is a bounded
 * state machine: garbage resyncs, oversize/bad-CRC frames are dropped
 * with an error counter, never a crash (fuzz-tested).
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
#define FLIP_PROTO_VERSION 1
#define FLIP_PROTO_MAX_PAYLOAD 256
enum {
    FLIP_CMD_PING = 0x01, FLIP_CMD_GET_PARAM = 0x10, FLIP_CMD_SET_PARAM,
    FLIP_CMD_GET_PRESET = 0x20,
    /* SET_PRESET: chunked whole-record write, sub-ops documented
     * at editor_set_preset in flip_app.c. */
    FLIP_CMD_SET_PRESET, FLIP_CMD_SELECT_PRESET,
    FLIP_CMD_BACKUP = 0x30, FLIP_CMD_RESTORE,
    /* IR_CHUNK stages taps, IR_COMMIT persists them to spare
     * bank slot 124 (total 0 clears); see flip_app.h. */
    FLIP_CMD_IR_CHUNK = 0x40, FLIP_CMD_IR_COMMIT,
    /* Global (non-preset) state. Payloads documented in
     * flip_app.h: GET/SET_GLOBAL_EQ = [enabled, gain_x2 x5]. */
    FLIP_CMD_GET_GLOBAL_EQ = 0x50, FLIP_CMD_SET_GLOBAL_EQ,
    /* Setlist: GET = [count, pos, active, entries...];
     * SET = [count, entries...]; STEP = [int8 dir]. */
    FLIP_CMD_GET_SETLIST = 0x52, FLIP_CMD_SET_SETLIST,
    FLIP_CMD_SETLIST_STEP,
    /* Chocolate Plus footswitch/expression assignment:
     * GET/SET payload = [action A..D, expr_cc, expr_pid u16 LE]
     * (action enum + defaults in flip_app.h). */
    FLIP_CMD_GET_FOOTSWITCH = 0x55, FLIP_CMD_SET_FOOTSWITCH,
    /* Telemetry/debug (block J, flip_telemetry.h): read-only
     * log ring, counters, allowlisted RAM dump, curated
     * register reads, fault record. No write command exists. */
    FLIP_CMD_TLM_INFO = 0x60, FLIP_CMD_TLM_LOG,
    FLIP_CMD_TLM_COUNTERS, FLIP_CMD_TLM_MEM_READ,
    FLIP_CMD_TLM_REG_LIST, FLIP_CMD_TLM_REG_READ,
    FLIP_CMD_TLM_FAULT, FLIP_CMD_TLM_REGION_LIST,
    FLIP_CMD_RESPONSE = 0x7E,
    FLIP_CMD_ERROR = 0x7F
};
typedef struct {
    uint8_t cmd;
    uint16_t len;
    uint8_t payload[FLIP_PROTO_MAX_PAYLOAD];
} flip_proto_msg_t;
typedef struct {
    uint8_t state;
    uint8_t cmd;
    uint16_t len, pos;
    uint8_t payload[FLIP_PROTO_MAX_PAYLOAD];
    uint16_t crc_rx;
    uint32_t frames_ok, frames_bad;
} flip_proto_parser_t;
void flip_proto_init(flip_proto_parser_t *p);
/* Feed one byte; returns true when a complete valid message is ready. */
bool flip_proto_feed(flip_proto_parser_t *p, uint8_t byte,
                     flip_proto_msg_t *out);
/* Encode a frame. Returns frame length or -1. */
int flip_proto_encode(uint8_t cmd, const uint8_t *payload, uint16_t len,
                      uint8_t *out, uint32_t out_cap);
uint16_t flip_proto_crc16(const uint8_t *data, uint32_t len);
/* 7-bit packing for SysEx carriage (USB/BLE-MIDI): groups of 7 raw
 * bytes -> 1 MSB header byte + 7 low bytes, so flip_proto frames
 * (raw CRC/payload bytes) survive 7-bit MIDI data bytes. pack7
 * returns packed length or 0 if dst too small; unpack7 is its
 * inverse, 0 on malformed input (MSB set / truncated / overflow).
 * unpack7 may run in place (dst == src): writes never pass reads. */
uint16_t flip_proto_pack7(const uint8_t *src, uint16_t len,
                          uint8_t *dst, uint16_t cap);
uint16_t flip_proto_unpack7(const uint8_t *src, uint16_t len,
                            uint8_t *dst, uint16_t cap);
#ifdef __cplusplus
}
#endif
#endif
