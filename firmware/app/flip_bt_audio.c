/*
 * flip_bt_audio.c — SBC frame header parser/validator and the
 * unpack stage after it (join bits, scale factors, audio-data
 * bit range; see the header for scope: spec facts only, no
 * transport, no decoder, stock BT-audio path UNVERIFIED).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_bt_audio.h"
#include <stddef.h>
#include <string.h>

#define SBC_SYNCWORD 0x9C
#define SBC_CRC_POLY 0x1D
#define SBC_CRC_INIT 0x0F

/* CRC-8 over the first `bits` bits of data, MSB first. The SBC CRC
 * covers a bit count that is not always a whole number of bytes
 * (joint-stereo join bits + 4-bit scale factors), so it is computed
 * bit by bit; frames are small and this runs once per frame. */
static uint8_t sbc_crc8_bits(const uint8_t *data, uint16_t bits)
{
    uint8_t crc = SBC_CRC_INIT;
    for (uint16_t i = 0; i < bits; i++) {
        uint8_t bit = (uint8_t)((data[i >> 3] >> (7 - (i & 7))) & 1u);
        uint8_t feedback = (uint8_t)(((crc >> 7) & 1u) ^ bit);
        crc = (uint8_t)(crc << 1);
        if (feedback)
            crc = (uint8_t)(crc ^ SBC_CRC_POLY);
    }
    return crc;
}

flip_sbc_status_t flip_sbc_parse(const uint8_t *buf, uint16_t len,
                                 flip_sbc_info_t *info)
{
    static const uint32_t rates[4] = {16000, 32000, 44100, 48000};
    if (!buf || len == 0)
        return FLIP_SBC_SHORT;
    if (buf[0] != SBC_SYNCWORD)
        return FLIP_SBC_BAD_SYNC;
    if (len < 4)
        return FLIP_SBC_SHORT;

    /* Byte 1: SF(2) BL(2) CM(2) allocation(1) subbands(1). */
    uint8_t sf = (uint8_t)(buf[1] >> 6);
    uint8_t blocks = (uint8_t)(4u * (((buf[1] >> 4) & 3u) + 1u));
    flip_sbc_channel_mode_t mode =
        (flip_sbc_channel_mode_t)((buf[1] >> 2) & 3u);
    bool snr = ((buf[1] >> 1) & 1u) != 0;
    uint8_t subbands = (buf[1] & 1u) ? 8 : 4;
    uint8_t channels = (mode == FLIP_SBC_MONO) ? 1 : 2;
    uint8_t bitpool = buf[2];
    if (bitpool < 2 || bitpool > 250)
        return FLIP_SBC_BAD_BITPOOL;

    /* A2DP frame-length formula: 4 header bytes + scale factors
     * (4 bits per subband per channel) + the audio data, whose bit
     * count depends on the channel mode (joint stereo spends one
     * join bit per subband before the scale factors' audio). */
    uint32_t audio_bits;
    switch (mode) {
    case FLIP_SBC_MONO:
    case FLIP_SBC_DUAL_CHANNEL:
        audio_bits = (uint32_t)blocks * channels * bitpool;
        break;
    case FLIP_SBC_STEREO:
        audio_bits = (uint32_t)blocks * bitpool;
        break;
    default: /* joint stereo */
        audio_bits = (uint32_t)subbands + (uint32_t)blocks * bitpool;
        break;
    }
    uint16_t frame_len = (uint16_t)(4u + (4u * subbands * channels) / 8u
                                    + (audio_bits + 7u) / 8u);
    if (info) {
        info->sample_rate = rates[sf];
        info->blocks = blocks;
        info->channels = channels;
        info->subbands = subbands;
        info->bitpool = bitpool;
        info->snr_allocation = snr;
        info->channel_mode = mode;
        info->frame_len = frame_len;
        info->samples = (uint16_t)(blocks * subbands);
    }
    if (len < frame_len)
        return FLIP_SBC_SHORT;

    /* CRC-8 over: header bytes 1..2 (16 bits), then in the frame
     * body the join bits (joint stereo only, one per subband) and
     * the scale factors (4 bits per subband per channel). The body
     * bits are not byte-aligned after the join bits, so gather the
     * covered bits into a small scratch: 16 + 8 + 64 = 88 bits. */
    uint8_t covered[11] = {0};
    covered[0] = buf[1];
    covered[1] = buf[2];
    uint16_t body_bits = (uint16_t)((mode == FLIP_SBC_JOINT_STEREO
                                         ? subbands : 0)
                                    + 4u * subbands * channels);
    for (uint16_t i = 0; i < body_bits; i++) {
        uint8_t bit = (uint8_t)((buf[4 + (i >> 3)] >> (7 - (i & 7))) & 1u);
        uint16_t at = (uint16_t)(16 + i);
        if (bit)
            covered[at >> 3] = (uint8_t)(covered[at >> 3]
                                         | (1u << (7 - (at & 7))));
    }
    if (sbc_crc8_bits(covered, (uint16_t)(16 + body_bits)) != buf[3])
        return FLIP_SBC_BAD_CRC;
    return FLIP_SBC_OK;
}

/* Read `count` (1..8) MSB-first bits at absolute bit offset `at`.
 * The caller bounds-checks [at, at+count) against the frame
 * before calling; this helper never reads past the byte holding
 * the last requested bit. */
static uint8_t sbc_read_bits(const uint8_t *buf, uint16_t at,
                             uint8_t count)
{
    uint8_t value = 0;
    for (uint8_t i = 0; i < count; i++) {
        uint16_t pos = (uint16_t)(at + i);
        value = (uint8_t)((value << 1)
                          | ((buf[pos >> 3] >> (7 - (pos & 7))) & 1u));
    }
    return value;
}

flip_sbc_status_t flip_sbc_unpack(const uint8_t *buf, uint16_t len,
                                  flip_sbc_unpacked_t *out)
{
    if (!out)
        return FLIP_SBC_BAD_ARG;
    memset(out, 0, sizeof(*out));

    /* Only a fully validated frame (present + CRC) is unpacked;
     * anything else propagates its status with *out left zeroed. */
    flip_sbc_info_t info;
    flip_sbc_status_t status = flip_sbc_parse(buf, len, &info);
    if (status != FLIP_SBC_OK)
        return status;

    uint16_t join_bits = (info.channel_mode == FLIP_SBC_JOINT_STEREO)
                             ? info.subbands : 0;
    uint16_t scale_bits = (uint16_t)(4u * info.subbands
                                     * info.channels);
    uint16_t audio_bit_offset = (uint16_t)(32u + join_bits
                                           + scale_bits);
    uint32_t audio_bit_len;
    switch (info.channel_mode) {
    case FLIP_SBC_MONO:
    case FLIP_SBC_DUAL_CHANNEL:
        audio_bit_len = (uint32_t)info.blocks * info.channels
                        * info.bitpool;
        break;
    default: /* stereo / joint stereo share one bitpool */
        audio_bit_len = (uint32_t)info.blocks * info.bitpool;
        break;
    }

    /* Strict bounds, re-derived here rather than trusted from the
     * parse: the whole audio region plus 0..7 padding bits must
     * exactly fill the validated frame, which itself must fit in
     * the caller's buffer. These hold by construction after a
     * valid parse; if they ever did not, refuse instead of
     * reading or reporting out of range. */
    uint32_t frame_bits = (uint32_t)info.frame_len * 8u;
    uint32_t audio_end = (uint32_t)audio_bit_offset + audio_bit_len;
    if (info.frame_len > len || audio_end > frame_bits
        || frame_bits - audio_end > 7u
        || info.channels > FLIP_SBC_MAX_CHANNELS
        || info.subbands > FLIP_SBC_MAX_SUBBANDS)
        return FLIP_SBC_BAD_ARG;

    out->info = info;
    uint16_t at = 32; /* first body bit, after the 4-byte header */
    for (uint16_t sb = 0; sb < join_bits; sb++)
        out->join[sb] = sbc_read_bits(buf, (uint16_t)(at + sb), 1);
    at = (uint16_t)(at + join_bits);
    for (uint8_t ch = 0; ch < info.channels; ch++) {
        for (uint8_t sb = 0; sb < info.subbands; sb++) {
            out->scale_factor[ch][sb] = sbc_read_bits(buf, at, 4);
            at = (uint16_t)(at + 4u);
        }
    }
    /* at == audio_bit_offset by construction. */
    out->audio_bit_offset = audio_bit_offset;
    out->audio_bit_len = (uint16_t)audio_bit_len;
    out->padding_bits = (uint8_t)(frame_bits - audio_end);
    return FLIP_SBC_OK;
}
