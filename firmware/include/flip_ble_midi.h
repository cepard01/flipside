#ifndef FLIP_BLE_MIDI_H
#define FLIP_BLE_MIDI_H
/*
 * flip_ble_midi.h — BLE-MIDI packet decoder (portable half).
 *
 * Decodes BLE-MIDI characteristic packets (header byte with the
 * timestamp high bits, timestamp-low byte before each message,
 * running status, multi-packet SysEx) and dispatches CC/PC into
 * the app handlers (Chocolate Plus footswitch CC20-23 and the
 * expression CC live there) and editor SysEx (F0 'F' 'S' packed
 * flip_proto frame F7, same carriage as USB-MIDI) into
 * flip_app_editor_handle, emitting the packed response as
 * BLE-MIDI packets through the caller's TX sink.
 *
 * HONEST SCOPE: this is the packet layer only. There is NO chip
 * radio stack yet — the AC791N BLE controller/HAL path is
 * UNVERIFIED and nothing here advertises, pairs or connects.
 * Packets arrive from a virtual peer: the host emulator check
 * (flipside_emu --ble-check), the offline tests, and one day a
 * proven radio HAL feeding the same entry point. The CONNECT
 * screen says exactly that; it never fakes a connection.
 * Malformed packets are counted and dropped, never fatal.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Reply sink: one BLE-MIDI packet per call (<= 20 bytes, the
 * default ATT MTU payload, so a future radio HAL needs no
 * re-chunking for small MTUs). */
typedef void (*flip_ble_tx_fn)(void *ctx, const uint8_t *pkt,
                               uint16_t len);

/* Reset decoder state (running status, SysEx reassembly) and
 * counters. Call on (virtual) disconnect. */
void flip_ble_midi_reset(void);
/* Feed one BLE-MIDI packet from the peer. CC/PC go to
 * flip_app_midi_cc/pc; complete editor SysEx goes to
 * flip_app_editor_handle and the packed response is emitted via
 * tx (tx may be NULL for a receive-only peer; responses are then
 * counted but dropped). */
void flip_ble_midi_rx_packet(const uint8_t *pkt, uint16_t len,
                             flip_ble_tx_fn tx, void *tx_ctx);
/* Encode one CC / PC as a single BLE-MIDI packet (virtual-peer
 * injection for the emulator check and tests; timestamp 0).
 * Returns packet length (5 / 4) or -1 on bad args/small cap. */
int flip_ble_midi_encode_cc(uint8_t cc, uint8_t value,
                            uint8_t *out, uint16_t cap);
int flip_ble_midi_encode_pc(uint8_t program,
                            uint8_t *out, uint16_t cap);

typedef struct {
    uint32_t rx_packets, messages, cc, pc;
    uint32_t sysex_ok, sysex_bad, malformed, tx_packets;
} flip_ble_midi_stats_t;
const flip_ble_midi_stats_t *flip_ble_midi_stats(void);

#ifdef __cplusplus
}
#endif
#endif
