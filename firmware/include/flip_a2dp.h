#ifndef FLIP_A2DP_H
#define FLIP_A2DP_H
/*
 * flip_a2dp.h — A2DP media packet / RTP payload unpacking for SBC.
 *
 * What this is: an original unpacker for the packet layer that
 * carries SBC audio in A2DP — an RTP-style media packet header
 * (version/padding/extension/CSRC count, marker, payload type,
 * sequence number, timestamp, SSRC) followed by the one-byte
 * SBC media payload header (F/S/L bits + 4-bit count: number of
 * frames when unfragmented, number of remaining fragments
 * including the current one when fragmented) and then either an
 * integral number of complete SBC frames or one fragment of a
 * single SBC frame. Complete frames are boundary-checked with
 * the existing flip_sbc_parse (sync, length formula, CRC-8) and
 * handed to a callback with their RTP timestamp; fragmented
 * frames are reassembled across packets (sequence, remaining-
 * fragment countdown and timestamp all validated) before the
 * same check. Malformed packets are rejected with a named
 * status and deliver nothing.
 *
 * HONEST SCOPE / GAP: there is still NO spec-exact SBC decoder
 * here (flip_sbc_decode's experimental pipeline + A2DP->PCM sink
 * is self-consistent only, UNVERIFIED on real streams), and
 * no A2DP transport either (no AVDTP signalling, SDP, L2CAP,
 * AVRCP, or SCMS-T content-protection header handling — a
 * caller negotiating content protection must strip that header
 * itself). Decoding SBC to PCM needs the full inverse path —
 * bit-allocation tables, dequantisation, joint-stereo handling
 * and the 4/8-subband polyphase synthesis filterbank with its
 * specification coefficient tables, for every block count,
 * channel mode and allocation method. Those tables cannot be
 * reproduced from memory or derived from encoder output, and
 * copying them (or a decoder) from an existing implementation
 * is not this project's to do; a decoder that cannot be proven
 * against reference vectors (e.g. ffmpeg SBC decode) across
 * all modes would be a guess wearing a codec's clothes. So the
 * provable half stops at validated frame boundaries: when a
 * proven transport and a properly sourced/tested decoder land,
 * this layer feeds them frame by frame. How the stock Pocket
 * AMP receives backing-track audio remains UNVERIFIED (see
 * flip_bt_audio.h).
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_bt_audio.h"
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FLIP_A2DP_OK = 0,        /* packet(s) unpacked, frames delivered */
    FLIP_A2DP_SHORT,         /* truncated RTP/payload header */
    FLIP_A2DP_BAD_VERSION,   /* RTP version != 2 */
    FLIP_A2DP_BAD_PADDING,   /* padding bit set, count impossible */
    FLIP_A2DP_BAD_MEDIA_HDR, /* F/S/L/count combination impossible */
    FLIP_A2DP_FRAGMENTED,    /* unpack called on a fragment packet */
    FLIP_A2DP_BAD_FRAME,     /* SBC frame failed flip_sbc_parse, or
                                frame count / trailing bytes disagree */
    FLIP_A2DP_BAD_FRAGMENT,  /* fragment sequence/count/ts broken */
    FLIP_A2DP_TOO_LARGE,     /* reassembled frame exceeds buffer */
} flip_a2dp_status_t;

/* One parsed media packet. payload points into the caller's
 * buffer at the SBC data (after RTP header, any CSRC list /
 * header extension, and the media payload header byte), with
 * RTP padding already trimmed from payload_len. */
typedef struct {
    bool marker;
    uint8_t payload_type;    /* dynamic; negotiated by signalling */
    uint16_t sequence;
    uint32_t timestamp;      /* sample clock of the first frame */
    uint32_t ssrc;
    bool fragmented;         /* F bit */
    bool start;              /* S bit (fragmented only) */
    bool last;               /* L bit (fragmented only) */
    uint8_t count;           /* frames in packet, or remaining
                                fragments including this one */
    const uint8_t *payload;
    uint16_t payload_len;
} flip_a2dp_packet_t;

/* One validated SBC frame. frame points into the packet buffer
 * (unfragmented) or the reassembler's buffer (fragmented) and
 * is only valid for the duration of the callback. timestamp is
 * the frame's RTP timestamp: packet timestamp plus the samples
 * of the frames before it in the same packet. */
typedef struct {
    const uint8_t *frame;
    uint16_t frame_len;
    flip_sbc_info_t info;
    uint32_t timestamp;
    uint16_t sequence;       /* sequence of the carrying packet;
                                of the last fragment when reassembled */
    bool reassembled;
} flip_a2dp_frame_t;

typedef void (*flip_a2dp_frame_fn)(void *ctx,
                                   const flip_a2dp_frame_t *frame);

/* Parse only the headers of one media packet. On FLIP_A2DP_OK
 * *pkt is filled; SBC frame contents are not checked yet. */
flip_a2dp_status_t flip_a2dp_parse_sbc_packet(const uint8_t *buf,
                                              uint16_t len,
                                              flip_a2dp_packet_t *pkt);

/* Unpack one unfragmented packet: validate and deliver each of
 * its SBC frames in order (cb may be NULL to validate/count
 * only). The packet must contain exactly the declared number
 * of frames and nothing else. Fragment packets return
 * FLIP_A2DP_FRAGMENTED and deliver nothing — use the stateful
 * receiver below for streams that may fragment. frames_out
 * (if non-NULL) receives the delivered count, also on error
 * (frames before the bad one were already delivered). */
flip_a2dp_status_t flip_a2dp_unpack_sbc_packet(const uint8_t *buf,
                                               uint16_t len,
                                               flip_a2dp_frame_fn cb,
                                               void *ctx,
                                               uint16_t *frames_out);

/* Largest SBC frame flip_sbc_parse can accept: dual channel,
 * 16 blocks, 8 subbands, bitpool 250 ->
 * 4 + 8 + 16*2*250/8 = 1012 bytes. The reassembly buffer
 * covers it; spec-conforming A2DP streams (bitpool bounded per
 * channel mode) stay well under half of that. */
#define FLIP_A2DP_FRAME_MAX 1024u

typedef struct {
    uint32_t packets;
    uint32_t frames;            /* validated frames delivered */
    uint32_t fragmented_packets;
    uint32_t reassembled;       /* frames completed from fragments */
    uint32_t dropped_fragments; /* partial frames abandoned */
    uint32_t seq_gaps;          /* sequence discontinuities seen */
    uint32_t errors;            /* packets rejected with a status */
} flip_a2dp_stats_t;

/* Stateful stream receiver: unfragmented packets pass straight
 * through, fragmented frames are reassembled. A partial frame
 * is abandoned (counted) when a new start fragment, an
 * unfragmented packet, a sequence gap, or a broken countdown
 * shows the rest will never arrive intact. No heap. */
typedef struct {
    uint8_t buf[FLIP_A2DP_FRAME_MAX];
    uint16_t len;            /* bytes buffered of the partial frame */
    bool active;             /* a fragmented frame is in progress */
    uint8_t remaining;       /* fragments still expected, incl. next */
    uint16_t next_sequence;  /* expected sequence of next fragment */
    uint32_t timestamp;      /* timestamp of the partial frame */
    flip_a2dp_stats_t stats;
} flip_a2dp_sbc_rx_t;

void flip_a2dp_sbc_rx_init(flip_a2dp_sbc_rx_t *rx);
/* Feed one media packet. Returns FLIP_A2DP_OK when the packet
 * was consumed (including a non-final fragment that delivered
 * nothing yet), otherwise the rejection reason. */
flip_a2dp_status_t flip_a2dp_sbc_rx_packet(flip_a2dp_sbc_rx_t *rx,
                                           const uint8_t *buf,
                                           uint16_t len,
                                           flip_a2dp_frame_fn cb,
                                           void *ctx);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_A2DP_H */
