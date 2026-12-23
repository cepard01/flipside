#ifndef FLIP_USB_H
#define FLIP_USB_H
/*
 * flip_usb.h — USB-MIDI editor transport (portable half).
 *
 * The chip device stack (hal/flip_usb_jieli.c, original code over
 * the JieLi/MUSB register window) enumerates as a USB Audio Class
 * MIDI-streaming device with one bulk OUT / bulk IN endpoint pair
 * (EP1). This header is the transport logic both sides share and
 * the host tests pin: descriptors, USB-MIDI event-packet dispatch
 * (CC/PC into the app handlers, SysEx into the editor protocol)
 * and reply packetization.
 *
 * SysEx carriage: MIDI data bytes are 7-bit, but flip_proto frames
 * carry raw CRC/payload bytes, so the frame body (ver..crc) is
 * 7-bit packed (groups of 7 bytes -> 1 MSB header byte + 7 low
 * bytes) inside F0 'F' 'S' ... F7. The universal identity request
 * is answered with the 0x7D development manufacturer ID.
 *
 * VID/PID 1209:4653 ("FS") is provisional: 0x1209 is the pid.codes
 * open VID and this PID is NOT registered yet; register before any
 * release that plugs into a real host. Product/manufacturer/serial
 * strings are ours; nothing impersonates the stock firmware.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_USB_VID 0x1209u
#define FLIP_USB_PID 0x4653u
#define FLIP_USB_EP_MIDI_OUT 0x01u
#define FLIP_USB_EP_MIDI_IN  0x81u

/* Descriptors (static, original). String index 0 = language IDs,
 * 1 = manufacturer, 2 = product, 3 = serial; NULL if unknown. */
const uint8_t *flip_usb_device_descriptor(uint16_t *len);
const uint8_t *flip_usb_config_descriptor(uint16_t *len);
const uint8_t *flip_usb_string_descriptor(uint8_t index, uint16_t *len);

/* Reply sink: one 4-byte USB-MIDI event packet per call. */
typedef void (*flip_usb_tx_fn)(void *ctx, const uint8_t pkt[4]);

/* Reset SysEx reassembly + counters (bus reset / reconfigure). */
void flip_usb_midi_reset(void);
/* Feed one USB-MIDI event packet from bulk OUT. CC/PC go to
 * flip_app_midi_cc/pc; complete editor SysEx goes to
 * flip_app_editor_handle and the packed response is emitted via
 * tx. Malformed packets are counted and dropped, never fatal. */
void flip_usb_midi_rx_packet(const uint8_t pkt[4],
                             flip_usb_tx_fn tx, void *tx_ctx);

typedef struct {
    uint32_t rx_packets, cc, pc, sysex_ok, sysex_bad, tx_packets;
} flip_usb_midi_stats_t;
const flip_usb_midi_stats_t *flip_usb_midi_stats(void);

#ifdef __cplusplus
}
#endif
#endif
