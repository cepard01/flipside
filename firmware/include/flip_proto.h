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
     * bank slot 123 (total 0 clears); see flip_app.h. */
    FLIP_CMD_IR_CHUNK = 0x40, FLIP_CMD_IR_COMMIT,
    /* NAM A2-Lite capture library (flip_nam.h, flip_app.h):
     * NAM_CHUNK stages FNM1 binary bytes [offset u16, count
     * u8, bytes...], NAM_COMMIT [total u16, crc32 u32, index
     * u8?] validates, persists to that library capture (6
     * journal records; omitted index = active or 0) and loads
     * RAM (dedicated stays off until SET_NAM). GET_NAM/SET_NAM
     * reply with the 44 B status payload documented in
     * flip_app.h; SET payload is [subop, value u16] (subops
     * 8/9/10 = select/clear/next capture). GET_NAM_LIB
     * [index] replies with the 36 B library-entry payload. */
    FLIP_CMD_NAM_CHUNK = 0x42, FLIP_CMD_NAM_COMMIT,
    FLIP_CMD_GET_NAM, FLIP_CMD_SET_NAM, FLIP_CMD_GET_NAM_LIB,
    /* Global (non-preset) state. Payloads documented in
     * flip_app.h: GET/SET_GLOBAL_EQ = [enabled, gain_x2 x5]. */
    FLIP_CMD_GET_GLOBAL_EQ = 0x50, FLIP_CMD_SET_GLOBAL_EQ,
    /* Setlist: GET = [count, pos, active, entries...];
     * SET = [count, entries...]; STEP = [int8 dir]. */
    FLIP_CMD_GET_SETLIST = 0x52, FLIP_CMD_SET_SETLIST,
    FLIP_CMD_SETLIST_STEP,
    /* Chocolate Plus footswitch/expression assignment:
     * GET/SET payload = [action A..D, expr_cc, expr_pid u16 LE,
     * hold A..D, expr_min, expr_max, expr_curve, rsvd,
     * morph_cc, morph_ramp_ms u16 LE, morph_auto_bars, rsvd,
     * double_action A..D, switch_cc A..D,
     * learn 8 x (cc, pid u16 LE)] (51 B current)
     * (appends are length-gated; legacy 7/15/19 B forms accepted)
     * (action enum + defaults in flip_app.h). */
    FLIP_CMD_GET_FOOTSWITCH = 0x55, FLIP_CMD_SET_FOOTSWITCH,
    /* A<->B morph: GET -> [permille u16, target u16, mode,
     * morph_cc, ramp_ms u16, auto_bars, bpm u16, then block-3
     * appends: block_mask u16, amount[9], scene_target_pct[4],
     * scene_target_enabled, active_scene] (28 B; older editors
     * read the first 11). SET payload [subop, value u16]:
     * 0 set permille, 1 capture B, 2 ramp toggle, 3 auto on/off,
     * 4 hold on/off, 5 set block amount (value = block |
     * amount<<8), 6 set block enabled (block | enabled<<8),
     * 7 set scene target (scene | pct<<4 | enabled<<11),
     * 8 reset morph config. Reply is the GET payload.
     * See docs/morph.md. */
    FLIP_CMD_GET_MORPH = 0x57, FLIP_CMD_SET_MORPH,
    /* Looper (flip_tools.h, docs/looper.md): GET_LOOP -> 32 B
     * status; SET_LOOP [subop, value u32] transport/undo/redo/
     * config/import; LOOP_CHUNK downloads/uploads the stored
     * mu-law bytes in <=240 B chunks (audio persists as an
     * editor .flloop file, not in flash). Payload layouts at
     * looper_status_payload in flip_app.c. */
    FLIP_CMD_GET_LOOP = 0x59, FLIP_CMD_SET_LOOP,
    FLIP_CMD_LOOP_CHUNK = 0x5B,
    /* Drum/backing machine (flip_tools.h, docs/drums.md):
     * GET_DRUM -> 16 B status; SET_DRUM [subop, value u16]
     * toggle/play/pattern/level/swing/fill/bpm/sig. Payload
     * layout at drum_status_payload in flip_app.c. */
    FLIP_CMD_GET_DRUM = 0x5C, FLIP_CMD_SET_DRUM,
    /* KEYS synth module (flip_keys.h, docs/keys.md):
     * GET_KEYS -> 22 B status; SET_KEYS [subop, value u16]
     * timbre A/B, mode, split, balance, level, arp on/mode/
     * div/gate/oct, bpm, arp toggle, next timbre. Payload
     * layout at keys_status_payload in flip_app.c. */
    FLIP_CMD_GET_KEYS = 0x5E, FLIP_CMD_SET_KEYS,
    /* Telemetry/debug (block J, flip_telemetry.h): read-only
     * log ring, counters, allowlisted RAM dump, curated
     * register reads, fault record. No write command exists. */
    FLIP_CMD_TLM_INFO = 0x60, FLIP_CMD_TLM_LOG,
    FLIP_CMD_TLM_COUNTERS, FLIP_CMD_TLM_MEM_READ,
    FLIP_CMD_TLM_REG_LIST, FLIP_CMD_TLM_REG_READ,
    FLIP_CMD_TLM_FAULT, FLIP_CMD_TLM_REGION_LIST,
    /* Device status for editor diagnostics/battery display:
     * [percent i16 (-1 unknown), est_percent i16, zone,
     *  confidence, state, safe_mode, preset_slot,
     *  boot_fail_streak, usb_capture_mode, rsvd,
     *  cpu_permille u16, cpu_peak u16, battery_raw u16,
     *  fill_permille i16] (20 B). Read-only. Percent is -1
     *  until calibration is verified; est is the labelled
     *  stock-scale estimate (flip_battery.h honesty rules). */
    FLIP_CMD_GET_DEVICE_STATUS = 0x68,
    /* Install choice: GET -> [choice, pending,
     * factory_preset_set_version, stored_preset_count];
     * SET [choice] (1 = write FLIPSIDE stock set to all 80
     * slots, destructive; 2 = keep slots for backup restore)
     * replies with the GET payload. See flip_app.h. */
    FLIP_CMD_GET_INSTALL = 0x69, FLIP_CMD_SET_INSTALL,
    /* Pedalboard (flip_pedalboard.h, docs/pedalboard.md):
     * GET -> [slot_target[16], fs_slot[4], on_mask u16 LE,
     * audible_mask u16 LE, model_id[16]] (40 B); SET
     * [subop, a, b, config[20] for subop 0] (subops at
     * flip_app_pedalboard in flip_app.h), reply is GET. */
    FLIP_CMD_GET_PEDALBOARD = 0x6B, FLIP_CMD_SET_PEDALBOARD,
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
