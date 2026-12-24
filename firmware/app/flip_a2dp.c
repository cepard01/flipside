/*
 * flip_a2dp.c — A2DP media packet / RTP payload unpacking for
 * SBC (see flip_a2dp.h for scope: packet layer only, no SBC
 * decoder and no A2DP transport; the decoder gap is stated
 * there, not papered over here).
 *
 * Original implementation from the public packet-format facts:
 * RTP fixed header (RFC 3550 shape as A2DP's media packet
 * header uses it) and the SBC media payload header
 * (F/S/L + 4-bit frame/fragment count).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_a2dp.h"
#include <stddef.h>
#include <string.h>

static uint16_t get16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static uint32_t get32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
        | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

flip_a2dp_status_t flip_a2dp_parse_sbc_packet(const uint8_t *buf,
                                              uint16_t len,
                                              flip_a2dp_packet_t *pkt)
{
    if (!buf || !pkt)
        return FLIP_A2DP_SHORT;
    memset(pkt, 0, sizeof(*pkt));
    if (len < 12)
        return FLIP_A2DP_SHORT;
    if ((buf[0] >> 6) != 2)
        return FLIP_A2DP_BAD_VERSION;
    bool padding = (buf[0] & 0x20u) != 0;
    bool extension = (buf[0] & 0x10u) != 0;
    uint8_t csrc_count = (uint8_t)(buf[0] & 0x0Fu);
    pkt->marker = (buf[1] & 0x80u) != 0;
    pkt->payload_type = (uint8_t)(buf[1] & 0x7Fu);
    pkt->sequence = get16be(buf + 2);
    pkt->timestamp = get32be(buf + 4);
    pkt->ssrc = get32be(buf + 8);

    uint32_t at = 12u + 4u * csrc_count;
    if (at > len)
        return FLIP_A2DP_SHORT;
    if (extension) {
        /* Extension header: profile (2) + length in 32-bit
         * words (2) + that many words. A2DP senders are not
         * expected to set X, but skipping it is unambiguous. */
        if (at + 4u > len)
            return FLIP_A2DP_SHORT;
        at += 4u + 4u * get16be(buf + at + 2);
        if (at > len)
            return FLIP_A2DP_SHORT;
    }
    uint16_t end = len;
    if (padding) {
        uint8_t pad = buf[len - 1];
        if (pad == 0 || pad > len - at)
            return FLIP_A2DP_BAD_PADDING;
        end = (uint16_t)(len - pad);
    }
    if (at >= end)
        return FLIP_A2DP_SHORT; /* no room for media header */
    uint8_t hdr = buf[at];
    pkt->fragmented = (hdr & 0x80u) != 0;
    pkt->start = (hdr & 0x40u) != 0;
    pkt->last = (hdr & 0x20u) != 0;
    pkt->count = (uint8_t)(hdr & 0x0Fu);
    /* RFA bit (0x10) is reserved and ignored. The F/S/L/count
     * combination must be one a sender can legitimately emit:
     * unfragmented packets carry >= 1 frame with S = L = 0;
     * fragmented packets count remaining fragments down to 1,
     * with L set exactly on that last fragment. */
    if (!pkt->fragmented) {
        if (pkt->start || pkt->last || pkt->count == 0)
            return FLIP_A2DP_BAD_MEDIA_HDR;
    } else {
        if (pkt->count == 0 || pkt->last != (pkt->count == 1))
            return FLIP_A2DP_BAD_MEDIA_HDR;
    }
    pkt->payload = buf + at + 1;
    pkt->payload_len = (uint16_t)(end - at - 1u);
    if (pkt->payload_len == 0)
        return FLIP_A2DP_BAD_MEDIA_HDR; /* header but no SBC data */
    return FLIP_A2DP_OK;
}

/* Validate and deliver the frames of one unfragmented payload.
 * Exactly pkt->count frames must tile the payload. */
static flip_a2dp_status_t deliver_frames(const flip_a2dp_packet_t *pkt,
                                         flip_a2dp_frame_fn cb,
                                         void *ctx,
                                         uint16_t *frames_out)
{
    uint16_t at = 0;
    uint16_t delivered = 0;
    uint32_t timestamp = pkt->timestamp;
    flip_a2dp_status_t status = FLIP_A2DP_OK;
    for (uint8_t i = 0; i < pkt->count; i++) {
        flip_sbc_info_t info;
        if (at >= pkt->payload_len
            || flip_sbc_parse(pkt->payload + at,
                              (uint16_t)(pkt->payload_len - at),
                              &info) != FLIP_SBC_OK) {
            status = FLIP_A2DP_BAD_FRAME;
            break;
        }
        if (cb) {
            flip_a2dp_frame_t frame;
            frame.frame = pkt->payload + at;
            frame.frame_len = info.frame_len;
            frame.info = info;
            frame.timestamp = timestamp;
            frame.sequence = pkt->sequence;
            frame.reassembled = false;
            cb(ctx, &frame);
        }
        at = (uint16_t)(at + info.frame_len);
        timestamp += info.samples;
        delivered++;
    }
    if (status == FLIP_A2DP_OK && at != pkt->payload_len)
        status = FLIP_A2DP_BAD_FRAME; /* trailing bytes */
    if (frames_out)
        *frames_out = delivered;
    return status;
}

flip_a2dp_status_t flip_a2dp_unpack_sbc_packet(const uint8_t *buf,
                                               uint16_t len,
                                               flip_a2dp_frame_fn cb,
                                               void *ctx,
                                               uint16_t *frames_out)
{
    flip_a2dp_packet_t pkt;
    if (frames_out)
        *frames_out = 0;
    flip_a2dp_status_t status =
        flip_a2dp_parse_sbc_packet(buf, len, &pkt);
    if (status != FLIP_A2DP_OK)
        return status;
    if (pkt.fragmented)
        return FLIP_A2DP_FRAGMENTED;
    return deliver_frames(&pkt, cb, ctx, frames_out);
}

void flip_a2dp_sbc_rx_init(flip_a2dp_sbc_rx_t *rx)
{
    if (rx)
        memset(rx, 0, sizeof(*rx));
}

static void abandon_partial(flip_a2dp_sbc_rx_t *rx)
{
    if (rx->active)
        rx->stats.dropped_fragments++;
    rx->active = false;
    rx->len = 0;
    rx->remaining = 0;
}

flip_a2dp_status_t flip_a2dp_sbc_rx_packet(flip_a2dp_sbc_rx_t *rx,
                                           const uint8_t *buf,
                                           uint16_t len,
                                           flip_a2dp_frame_fn cb,
                                           void *ctx)
{
    if (!rx)
        return FLIP_A2DP_SHORT;
    flip_a2dp_packet_t pkt;
    flip_a2dp_status_t status =
        flip_a2dp_parse_sbc_packet(buf, len, &pkt);
    rx->stats.packets++;
    if (status != FLIP_A2DP_OK) {
        rx->stats.errors++;
        return status;
    }
    if (!pkt.fragmented) {
        /* A whole packet while a fragment is pending means the
         * rest of that frame is gone; drop it, keep streaming. */
        abandon_partial(rx);
        uint16_t delivered = 0;
        status = deliver_frames(&pkt, cb, ctx, &delivered);
        rx->stats.frames += delivered;
        if (status != FLIP_A2DP_OK)
            rx->stats.errors++;
        return status;
    }
    rx->stats.fragmented_packets++;
    if (pkt.start) {
        abandon_partial(rx); /* previous frame never completed */
        if (pkt.payload_len > FLIP_A2DP_FRAME_MAX) {
            rx->stats.errors++;
            return FLIP_A2DP_TOO_LARGE;
        }
        memcpy(rx->buf, pkt.payload, pkt.payload_len);
        rx->len = pkt.payload_len;
        rx->active = true;
        rx->remaining = (uint8_t)(pkt.count - 1u);
        rx->next_sequence = (uint16_t)(pkt.sequence + 1u);
        rx->timestamp = pkt.timestamp;
    } else {
        if (!rx->active) {
            rx->stats.errors++;
            return FLIP_A2DP_BAD_FRAGMENT;
        }
        if (pkt.sequence != rx->next_sequence) {
            rx->stats.seq_gaps++;
            abandon_partial(rx);
            rx->stats.errors++;
            return FLIP_A2DP_BAD_FRAGMENT;
        }
        /* Countdown and timestamp are part of the frame's
         * identity: every fragment of one frame carries the
         * same timestamp and counts down by one. */
        if (pkt.count != rx->remaining
            || pkt.timestamp != rx->timestamp) {
            abandon_partial(rx);
            rx->stats.errors++;
            return FLIP_A2DP_BAD_FRAGMENT;
        }
        if ((uint32_t)rx->len + pkt.payload_len
            > FLIP_A2DP_FRAME_MAX) {
            abandon_partial(rx);
            rx->stats.errors++;
            return FLIP_A2DP_TOO_LARGE;
        }
        memcpy(rx->buf + rx->len, pkt.payload, pkt.payload_len);
        rx->len = (uint16_t)(rx->len + pkt.payload_len);
        rx->remaining = (uint8_t)(pkt.count - 1u);
        rx->next_sequence = (uint16_t)(pkt.sequence + 1u);
    }
    if (!pkt.last)
        return FLIP_A2DP_OK; /* consumed, frame not complete yet */
    /* Last fragment: the buffer must be exactly one valid SBC
     * frame — no more, no less. */
    flip_sbc_info_t info;
    uint16_t frame_len = rx->len;
    rx->active = false;
    rx->len = 0;
    rx->remaining = 0;
    if (flip_sbc_parse(rx->buf, frame_len, &info) != FLIP_SBC_OK
        || info.frame_len != frame_len) {
        rx->stats.errors++;
        return FLIP_A2DP_BAD_FRAME;
    }
    if (cb) {
        flip_a2dp_frame_t frame;
        frame.frame = rx->buf;
        frame.frame_len = frame_len;
        frame.info = info;
        frame.timestamp = pkt.timestamp;
        frame.sequence = pkt.sequence;
        frame.reassembled = true;
        cb(ctx, &frame);
    }
    rx->stats.frames++;
    rx->stats.reassembled++;
    return FLIP_A2DP_OK;
}
