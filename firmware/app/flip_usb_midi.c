/*
 * flip_usb_midi.c — USB-MIDI descriptors + event-packet dispatch.
 * Original implementation; descriptor layout follows the USB Audio
 * Class / MIDI streaming class structure (public spec shapes).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_usb.h"
#include "flip_app.h"
#include "flip_proto.h"
#include <string.h>

/* ---- Descriptors ------------------------------------------------- */

static const uint8_t device_desc[18] = {
    18, 1,              /* bLength, DEVICE */
    0x10, 0x01,         /* bcdUSB 1.10 (full-speed MIDI) */
    0, 0, 0,            /* class/subclass/protocol: per-interface */
    64,                 /* bMaxPacketSize0 */
    (uint8_t)FLIP_USB_VID, (uint8_t)(FLIP_USB_VID >> 8),
    (uint8_t)FLIP_USB_PID, (uint8_t)(FLIP_USB_PID >> 8),
    0x00, 0x01,         /* bcdDevice 1.00 */
    1, 2, 3,            /* iManufacturer, iProduct, iSerialNumber */
    1                   /* bNumConfigurations */
};

/* Configuration (320 bytes): IF0 audio control, IF1 audio
 * streaming capture (alt 1: isochronous IN EP2, processed
 * stereo out to the host), IF2 audio streaming playback
 * (alt 1: isochronous OUT EP3, host backing track in), IF3
 * MIDI streaming (bulk EP1 pair). UAC1 stereo both ways:
 * alt 1 = 44.1 kHz/16-bit (legacy), alt 2 = 48 kHz/24-bit
 * container (cubic resampler in flip_usb_audio.c; source is
 * int16 << 8, no invented resolution). No sampling-frequency
 * control advertised; format follows the alt setting.
 * Terminal topology: IT1 (microphone-type source, the guitar
 * chain output) -> OT2 (USB streaming) for capture; IT3 (USB
 * streaming) -> OT4 (speaker) for playback. Descriptor shapes
 * follow the public USB Audio Class 1.0 spec; the layout and
 * strings are original FLIPSIDE work (clean-room). */
static const uint8_t config_desc[] = {
    /* CONFIGURATION: 4 interfaces, bus-powered 100 mA */
    9, 2, 64, 1, 4, 1, 0, 0x80, 50, /* wTotalLength 320 */
    /* IF0: audio control */
    9, 4, 0, 0, 0, 1, 1, 0, 0,
    /* CS AC header: bcdADC 1.00, class total 53, collection
     * IF1+IF2+IF3 */
    11, 0x24, 1, 0x00, 0x01, 53, 0, 3, 1, 2, 3,
    /* IT1: capture source (microphone type), 2ch L/R */
    12, 0x24, 2, 1, 0x01, 0x02, 0, 2, 0x03, 0x00, 0, 0,
    /* OT2: USB streaming, source IT1 */
    9, 0x24, 3, 2, 0x01, 0x01, 0, 1, 0,
    /* IT3: USB streaming (playback in), 2ch L/R */
    12, 0x24, 2, 3, 0x01, 0x01, 0, 2, 0x03, 0x00, 0, 0,
    /* OT4: speaker, source IT3 */
    9, 0x24, 3, 4, 0x01, 0x03, 0, 3, 0,
    /* IF1 alt 0: capture idle, no endpoints */
    9, 4, 1, 0, 0, 1, 2, 0, 0,
    /* IF1 alt 1: capture streaming, 1 isochronous IN endpoint */
    9, 4, 1, 1, 1, 1, 2, 0, 0,
    /* CS AS general: terminal OT2, delay 1, PCM format tag */
    7, 0x24, 1, 2, 1, 0x01, 0x00,
    /* CS format type I: 2ch, 2-byte subframes, 16-bit, one
     * discrete rate 44100 Hz */
    11, 0x24, 2, 1, 2, 2, 16, 1, 0x44, 0xAC, 0x00,
    /* EP2 IN isochronous asynchronous, max 192 B, 1 ms */
    9, 5, FLIP_USB_EP_AUDIO_IN, 0x05, 192, 0, 1, 0, 0,
    /* CS EP general: no sampling-frequency control */
    7, 0x25, 1, 0, 0, 0, 0,
    /* IF1 alt 2: capture 48 kHz / 24-bit container */
    9, 4, 1, 2, 1, 1, 2, 0, 0,
    7, 0x24, 1, 2, 1, 0x01, 0x00,
    /* CS format type I: 2ch, 3-byte subframes, 24-bit, 48000 */
    11, 0x24, 2, 1, 2, 3, 24, 1, 0x80, 0xBB, 0x00,
    /* EP2 IN isochronous, max 288 B (48 x 6), 1 ms */
    9, 5, FLIP_USB_EP_AUDIO_IN, 0x05, 32, 1, 1, 0, 0,
    7, 0x25, 1, 0, 0, 0, 0,
    /* IF2 alt 0: playback idle, no endpoints */
    9, 4, 2, 0, 0, 1, 2, 0, 0,
    /* IF2 alt 1: playback streaming, 1 isochronous OUT endpoint */
    9, 4, 2, 1, 1, 1, 2, 0, 0,
    /* CS AS general: terminal IT3, delay 1, PCM format tag */
    7, 0x24, 1, 3, 1, 0x01, 0x00,
    /* CS format type I: as capture */
    11, 0x24, 2, 1, 2, 2, 16, 1, 0x44, 0xAC, 0x00,
    /* EP3 OUT isochronous asynchronous, max 192 B, 1 ms */
    9, 5, FLIP_USB_EP_AUDIO_OUT, 0x05, 192, 0, 1, 0, 0,
    /* CS EP general: no sampling-frequency control */
    7, 0x25, 1, 0, 0, 0, 0,
    /* IF2 alt 2: playback 48 kHz / 24-bit container */
    9, 4, 2, 2, 1, 1, 2, 0, 0,
    7, 0x24, 1, 3, 1, 0x01, 0x00,
    11, 0x24, 2, 1, 2, 3, 24, 1, 0x80, 0xBB, 0x00,
    /* EP3 OUT isochronous, max 288 B (48 x 6), 1 ms */
    9, 5, FLIP_USB_EP_AUDIO_OUT, 0x05, 32, 1, 1, 0, 0,
    7, 0x25, 1, 0, 0, 0, 0,
    /* IF3: MIDI streaming, 2 bulk endpoints */
    9, 4, 3, 0, 2, 1, 3, 0, 0,
    /* CS MIDI-streaming header: bcdMSC 1.00, class total 50 */
    7, 0x24, 1, 0x00, 0x01, 50, 0,
    /* MIDI IN jack (embedded, id 1): host -> device */
    6, 0x24, 2, 1, 1, 0,
    /* MIDI OUT jack (embedded, id 2): device -> host, source jack 1 */
    9, 0x24, 3, 1, 2, 1, 1, 1, 0,
    /* EP1 OUT bulk 64 + CS endpoint (associated jack 1) */
    9, 5, FLIP_USB_EP_MIDI_OUT, 2, 64, 0, 0, 0, 0,
    5, 0x25, 1, 1, 1,
    /* EP1 IN bulk 64 + CS endpoint (associated jack 2) */
    9, 5, FLIP_USB_EP_MIDI_IN, 2, 64, 0, 0, 0, 0,
    5, 0x25, 1, 1, 2
};
_Static_assert(sizeof(config_desc) == 320, "config wTotalLength");

static const uint8_t string_lang[] = { 4, 3, 0x09, 0x04 }; /* en-US */
static const uint8_t string_manufacturer[] = {
    18, 3, 'F',0,'L',0,'I',0,'P',0,'S',0,'I',0,'D',0,'E',0
};
static const uint8_t string_product[] = {
    40, 3, 'F',0,'L',0,'I',0,'P',0,'S',0,'I',0,'D',0,'E',0,' ',0,
    'P',0,'o',0,'c',0,'k',0,'e',0,'t',0,' ',0,'A',0,'M',0,'P',0
};
static const uint8_t string_serial[] = {
    18, 3, 'F',0,'L',0,'I',0,'P',0,'0',0,'0',0,'0',0,'1',0
};

const uint8_t *flip_usb_device_descriptor(uint16_t *len)
{
    if (len) *len = (uint16_t)sizeof(device_desc);
    return device_desc;
}
const uint8_t *flip_usb_config_descriptor(uint16_t *len)
{
    if (len) *len = (uint16_t)sizeof(config_desc);
    return config_desc;
}
const uint8_t *flip_usb_string_descriptor(uint8_t index, uint16_t *len)
{
    const uint8_t *s;
    uint16_t n;
    switch (index) {
    case 0: s = string_lang; n = (uint16_t)sizeof(string_lang); break;
    case 1: s = string_manufacturer;
            n = (uint16_t)sizeof(string_manufacturer); break;
    case 2: s = string_product; n = (uint16_t)sizeof(string_product); break;
    case 3: s = string_serial; n = (uint16_t)sizeof(string_serial); break;
    default: return NULL;
    }
    if (len) *len = n;
    return s;
}

/* ---- SysEx reassembly + editor dispatch -------------------------- */

/* Packed wire size bound: proto frame body <= 4+256+2 = 262 bytes,
 * packed 262 + ceil(262/7) = 300, plus F0 'F' 'S' F7. */
#define FLIP_USB_SYSEX_MAX 320u
static uint8_t sysex_buf[FLIP_USB_SYSEX_MAX];
static uint16_t sysex_len;
static bool sysex_active;
static flip_usb_midi_stats_t stats;
static flip_proto_msg_t msg;
/* Static scratch: stack budget (check_base) forbids these on stack.
 * Editor replies are capped at 144 B payload (largest today: a
 * 128 B backup chunk + 4 B header); the parser itself lives on
 * the stack in handle_sysex to keep portable BSS inside budget. */
static uint8_t resp_payload[144];
static uint8_t resp_frame[7 + 144 + 3];
static uint8_t unpacked[7 + FLIP_PROTO_MAX_PAYLOAD + 3];

void flip_usb_midi_reset(void)
{
    sysex_len = 0;
    sysex_active = false;
    memset(&stats, 0, sizeof(stats));
}
const flip_usb_midi_stats_t *flip_usb_midi_stats(void) { return &stats; }

/* Emit a complete SysEx message as USB-MIDI event packets. */
static void send_sysex(const uint8_t *data, uint16_t len,
                       flip_usb_tx_fn tx, void *ctx)
{
    uint16_t pos = 0;
    while (pos < len) {
        uint16_t remain = (uint16_t)(len - pos);
        uint8_t pkt[4] = { 0, 0, 0, 0 };
        if (remain > 3) {
            pkt[0] = 0x04; /* SysEx start/continue, 3 bytes */
            pkt[1] = data[pos]; pkt[2] = data[pos + 1];
            pkt[3] = data[pos + 2];
            pos = (uint16_t)(pos + 3);
        } else {
            pkt[0] = (uint8_t)(0x04 + remain); /* end with 1..3 */
            pkt[1] = data[pos];
            if (remain > 1) pkt[2] = data[pos + 1];
            if (remain > 2) pkt[3] = data[pos + 2];
            pos = len;
        }
        tx(ctx, pkt);
        stats.tx_packets++;
    }
}

static void handle_sysex(flip_usb_tx_fn tx, void *ctx)
{
    /* Universal identity request: F0 7E <dev> 06 01 F7. */
    if (sysex_len == 6 && sysex_buf[1] == 0x7E && sysex_buf[3] == 0x06 &&
        sysex_buf[4] == 0x01) {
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
    /* Editor frame: F0 'F' 'S' <packed ver..crc> F7. */
    if (sysex_len < 5 || sysex_buf[1] != 'F' || sysex_buf[2] != 'S') {
        stats.sysex_bad++;
        return;
    }
    uint16_t body = flip_proto_unpack7(
        sysex_buf + 3, (uint16_t)(sysex_len - 4), unpacked + 3,
        (uint16_t)(sizeof(unpacked) - 4));
    if (body == 0) { stats.sysex_bad++; return; }
    unpacked[0] = 0xF0; unpacked[1] = 'F'; unpacked[2] = 'S';
    unpacked[3 + body] = 0xF7;
    flip_proto_parser_t parser;
    flip_proto_init(&parser);
    bool ready = false;
    for (uint16_t i = 0; i < body + 4; i++)
        ready = flip_proto_feed(&parser, unpacked[i], &msg);
    if (!ready) { stats.sysex_bad++; return; }
    uint8_t resp_cmd = FLIP_CMD_ERROR;
    int rlen = flip_app_editor_handle(&msg, &resp_cmd, resp_payload,
                                      (uint32_t)sizeof(resp_payload));
    if (rlen < 0) { stats.sysex_bad++; return; }
    int flen = flip_proto_encode(resp_cmd, resp_payload, (uint16_t)rlen,
                                 resp_frame, (uint32_t)sizeof(resp_frame));
    if (flen < 0) { stats.sysex_bad++; return; }
    /* Pack the frame body (ver..crc) back onto the wire. */
    static uint8_t wire[184]; /* packed reply: payload cap 144 B */
    wire[0] = 0xF0; wire[1] = 'F'; wire[2] = 'S';
    uint16_t packed = flip_proto_pack7(
        resp_frame + 3, (uint16_t)(flen - 4), wire + 3,
        (uint16_t)(sizeof(wire) - 4));
    if (packed == 0) { stats.sysex_bad++; return; }
    wire[3 + packed] = 0xF7;
    send_sysex(wire, (uint16_t)(packed + 4), tx, ctx);
    stats.sysex_ok++;
}

void flip_usb_midi_rx_packet(const uint8_t pkt[4],
                             flip_usb_tx_fn tx, void *tx_ctx)
{
    if (!pkt || !tx) return;
    stats.rx_packets++;
    uint8_t cin = (uint8_t)(pkt[0] & 0x0Fu);
    switch (cin) {
    case 0x04: /* SysEx start/continue: 3 bytes */
        if (!sysex_active && pkt[1] != 0xF0) { stats.sysex_bad++; return; }
        sysex_active = true;
        for (int i = 1; i < 4; i++) {
            if (sysex_len >= FLIP_USB_SYSEX_MAX) {
                sysex_active = false; sysex_len = 0;
                stats.sysex_bad++;
                return;
            }
            sysex_buf[sysex_len++] = pkt[i];
        }
        return;
    case 0x05: case 0x06: case 0x07: { /* SysEx end: 1..3 bytes */
        uint8_t n = (uint8_t)(cin - 0x04);
        if (!sysex_active && pkt[1] != 0xF0) {
            /* Single-packet SysEx must start with F0. */
            if (n < 2 || pkt[1] != 0xF0) { stats.sysex_bad++; return; }
        }
        sysex_active = true;
        for (uint8_t i = 0; i < n; i++) {
            if (sysex_len >= FLIP_USB_SYSEX_MAX) {
                sysex_active = false; sysex_len = 0;
                stats.sysex_bad++;
                return;
            }
            sysex_buf[sysex_len++] = pkt[1 + i];
        }
        sysex_active = false;
        if (sysex_len == 0 || sysex_buf[sysex_len - 1] != 0xF7) {
            stats.sysex_bad++;
            sysex_len = 0;
            return;
        }
        handle_sysex(tx, tx_ctx);
        sysex_len = 0;
        return;
    }
    case 0x0B: /* control change */
        if ((pkt[1] & 0xF0u) == 0xB0u && pkt[2] < 0x80u &&
            pkt[3] < 0x80u) {
            flip_app_midi_cc(pkt[2], pkt[3]);
            stats.cc++;
        }
        return;
    case 0x0C: /* program change */
        if ((pkt[1] & 0xF0u) == 0xC0u && pkt[2] < 0x80u) {
            flip_app_midi_pc(pkt[2]);
            stats.pc++;
        }
        return;
    case 0x08: case 0x09: /* note off/on -> KEYS synth */
        if (pkt[2] < 0x80u && pkt[3] < 0x80u)
            flip_app_midi_note_from(FLIP_KEYS_SRC_USB,
                                    cin == 0x09 && pkt[3] != 0,
                                    pkt[2], pkt[3]);
        return;
    case 0x0F: /* single-byte real-time: clock/start/stop */
        if (pkt[1] >= 0xF8u)
            flip_app_midi_realtime(pkt[1], flip_hal_ms());
        return;
    case 0x0E: /* pitch bend -> KEYS */
        if (pkt[2] < 0x80u && pkt[3] < 0x80u)
            flip_app_midi_pitch_bend(
                (int16_t)(((uint16_t)pkt[3] << 7) | pkt[2]) - 8192);
        return;
    default:
        return;
    }
}
