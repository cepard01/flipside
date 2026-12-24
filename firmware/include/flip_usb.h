#ifndef FLIP_USB_H
#define FLIP_USB_H
/*
 * flip_usb.h — USB-MIDI editor transport + USB Audio (UAC1)
 * data path (portable half).
 *
 * The chip device stack (hal/flip_usb_jieli.c, original code over
 * the JieLi/MUSB register window) enumerates as a composite USB
 * Audio Class device: audio control (IF0), audio streaming
 * capture (IF1, isochronous IN EP2), audio streaming playback
 * (IF2, isochronous OUT EP3) and MIDI streaming (IF3, bulk
 * EP1 pair). This header is the transport logic both sides share
 * and the host tests pin: descriptors, USB-MIDI event-packet
 * dispatch (CC/PC into the app handlers, SysEx into the editor
 * protocol), reply packetization, and the UAC sample rings.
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
#define FLIP_USB_EP_AUDIO_IN  0x82u /* capture: device -> host */
#define FLIP_USB_EP_AUDIO_OUT 0x03u /* playback: host -> device */
#define FLIP_USB_IF_AUDIO_CONTROL 0u
#define FLIP_USB_IF_CAPTURE       1u
#define FLIP_USB_IF_PLAYBACK      2u
#define FLIP_USB_IF_MIDI          3u
#define FLIP_USB_INTERFACE_COUNT  4u

/* UAC1 stream format, both directions: stereo 16-bit PCM at a
 * fixed 44.1 kHz (no sampling-frequency control is advertised,
 * so hosts stream at the descriptor rate; SET_CUR is honestly
 * stalled). The chip audio clock runs at FLIP_SAMPLE_RATE
 * (44118 Hz), 0.04% fast against the USB rate: the rings below
 * absorb the drift and the over/underrun counters account for
 * the occasional dropped/silence frame instead of hiding it.
 * One isochronous packet per 1 ms frame carries 44 or 45 frames
 * (44100/1000 pattern: nine 44s, one 45), so wMaxPacketSize
 * is 45*4 rounded up. */
#define FLIP_USB_AUDIO_RATE        44100u
#define FLIP_USB_AUDIO_CHANNELS    2u
#define FLIP_USB_AUDIO_FRAME_BYTES 4u /* 2ch * 16-bit */
#define FLIP_USB_AUDIO_MAX_PACKET  288u /* alt2: 48 frames x 6 B */
/* Alt setting 2 (both streaming interfaces): 48 kHz / 24-bit
 * container stereo. The device clock stays 44118 Hz; a cubic
 * resampler in the USB poll converts 44118 <-> 48000. The
 * 24-bit container carries the int16 source << 8 (honest:
 * no extra resolution is invented). 3-channel capture is
 * not advertised: SPLIT mode already gives wet+dry in 2ch. */
enum {
    FLIP_USB_AUDIO_FMT_44K16 = 0, /* alt 1, legacy */
    FLIP_USB_AUDIO_FMT_48K24 = 1  /* alt 2 */
};
void flip_usb_audio_set_format(bool capture, uint8_t fmt);
uint8_t flip_usb_audio_format(bool capture);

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

/* ---- UAC1 audio data path (app/flip_usb_audio.c) ----------------
 *
 * Two single-producer/single-consumer rings of interleaved
 * stereo frames. Capture: the audio path (ISR on chip) pushes
 * the processed output; the USB poll packs one isochronous
 * packet per frame for the host. Playback: the USB poll pushes
 * host packets; the audio path mixes them into the output
 * (before master mute / volume-pot trim, so both still govern
 * the backing track). Streaming follows the alternate settings:
 * alt 0 = no endpoint, no data; alt 1 = streaming. Disabling a
 * direction clears its ring so a restart never replays stale
 * audio. Overflow drops the incoming frames (counted); a short
 * capture packet is silence-padded to the 44/45-frame pattern
 * (counted) so the host timeline never slips. */
void flip_usb_audio_reset(void);
void flip_usb_audio_set_streaming(bool capture, bool playback);
bool flip_usb_audio_capture_streaming(void);
bool flip_usb_audio_playback_streaming(void);

/* Capture source mode (runtime, default WET = the historical
 * behaviour). DRY sends the raw input for reamping; SPLIT
 * sends wet on L and dry on R in the same 2-channel stream
 * (the honest subset of a 3-channel layout within UAC1
 * 44.1 kHz/16-bit; 48 kHz/24-bit needs descriptor + clock
 * work unverified on hardware). */
enum {
    FLIP_USB_CAPTURE_WET = 0,   /* processed stereo */
    FLIP_USB_CAPTURE_DRY = 1,   /* raw input stereo (reamp) */
    FLIP_USB_CAPTURE_SPLIT = 2  /* L wet, R dry */
};
void flip_usb_audio_set_capture_mode(uint8_t mode);
uint8_t flip_usb_audio_capture_mode(void);

/* Audio-path side (ISR-safe: bounded, no locks, no allocation).
 * Both are no-ops while their direction is not streaming, so the
 * app calls them unconditionally every block. capture_push is
 * the wet-only form (dry treated as silence in DRY/SPLIT);
 * capture_push2 carries both signals and applies the mode. */
void flip_usb_audio_capture_push(const int16_t *l, const int16_t *r,
                                 uint32_t nframes);
void flip_usb_audio_capture_push2(const int16_t *wet_l,
                                  const int16_t *wet_r,
                                  const int16_t *dry_l,
                                  const int16_t *dry_r,
                                  uint32_t nframes);
void flip_usb_audio_playback_mix(int16_t *l, int16_t *r,
                                 uint32_t nframes);

/* USB-poll side. capture_packet fills buf (cap >=
 * FLIP_USB_AUDIO_MAX_PACKET) with one frame's packet and returns
 * its byte length; 0 when capture is not streaming.
 * playback_packet consumes one host packet; a length that is not
 * a whole number of stereo frames (or exceeds the advertised
 * maximum) is dropped and counted, never partially played. */
uint16_t flip_usb_audio_capture_packet(uint8_t *buf, uint16_t cap);
void flip_usb_audio_playback_packet(const uint8_t *buf, uint16_t len);

typedef struct {
    uint32_t capture_packets, capture_underrun_frames,
             capture_overrun_frames;
    uint32_t playback_packets, playback_underrun_frames,
             playback_overrun_frames, playback_bad_packets;
} flip_usb_audio_stats_t;
const flip_usb_audio_stats_t *flip_usb_audio_stats(void);

#ifdef __cplusplus
}
#endif
#endif
