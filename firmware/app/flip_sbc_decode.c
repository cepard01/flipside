/*
 * flip_sbc_decode.c — experimental SBC-shaped frame -> PCM stage.
 * See flip_sbc_decode.h for the honest scope: pipeline structure
 * with FLIPSIDE's own allocation/dequantisation/joint/synthesis
 * conventions, self-consistent and roundtrip-proven, NOT spec
 * exact (UNVERIFIED against any reference decoder; real SBC
 * frames will not reconstruct correctly through this yet).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_sbc_decode.h"
#include <stddef.h>
#include <string.h>

/* Water-filling allocation for one group of entries sharing a
 * per-block bit budget: repeatedly give one bit to the entry
 * with the largest (scale_factor - bits), i.e. the coarsest
 * current quantisation step 2^(scale_factor-bits); ties go to
 * the lowest index so the result is deterministic. Entries cap
 * at FLIP_SBC_MAX_BITS_PER_SAMPLE; unspendable budget is
 * returned as leftover. This is a generic rate-distortion
 * heuristic, not the SBC loudness/SNR procedure. */
static uint16_t allocate_group(const uint8_t *scale_factor,
                               uint8_t entries, uint16_t budget,
                               uint8_t *bits)
{
    for (uint8_t i = 0; i < entries; i++)
        bits[i] = 0;
    uint16_t spent = 0;
    while (spent < budget) {
        int best = -1;
        int best_priority = -1000;
        for (uint8_t i = 0; i < entries; i++) {
            if (bits[i] >= FLIP_SBC_MAX_BITS_PER_SAMPLE)
                continue;
            int priority = (int)scale_factor[i] - (int)bits[i];
            if (priority > best_priority) {
                best_priority = priority;
                best = (int)i;
            }
        }
        if (best < 0)
            break;
        bits[best]++;
        spent++;
    }
    return (uint16_t)(budget - spent);
}

bool flip_sbc_allocate(const flip_sbc_unpacked_t *unpacked,
                       uint8_t bits[FLIP_SBC_MAX_CHANNELS]
                                   [FLIP_SBC_MAX_SUBBANDS],
                       uint16_t *leftover_bits)
{
    if (!unpacked || !bits)
        return false;
    const flip_sbc_info_t *info = &unpacked->info;
    if (info->channels < 1 || info->channels > FLIP_SBC_MAX_CHANNELS
        || (info->subbands != 4 && info->subbands != 8))
        return false;
    memset(bits, 0,
           sizeof(uint8_t) * FLIP_SBC_MAX_CHANNELS
               * FLIP_SBC_MAX_SUBBANDS);
    uint16_t leftover = 0;
    if (info->channel_mode == FLIP_SBC_MONO
        || info->channel_mode == FLIP_SBC_DUAL_CHANNEL) {
        /* Each channel spends its own bitpool per block. Leftover
         * depends only on budget/entries/cap, so it is equal for
         * both channels. */
        for (uint8_t ch = 0; ch < info->channels; ch++) {
            uint16_t left = allocate_group(
                unpacked->scale_factor[ch], info->subbands,
                info->bitpool, bits[ch]);
            if (left > leftover)
                leftover = left;
        }
    } else {
        /* Stereo/joint share one bitpool across both channels. */
        uint8_t scale[FLIP_SBC_MAX_CHANNELS * FLIP_SBC_MAX_SUBBANDS] = {0};
        uint8_t flat[FLIP_SBC_MAX_CHANNELS * FLIP_SBC_MAX_SUBBANDS] = {0};
        uint8_t entries = 0;
        for (uint8_t ch = 0; ch < info->channels; ch++)
            for (uint8_t sb = 0; sb < info->subbands; sb++)
                scale[entries++] = unpacked->scale_factor[ch][sb];
        leftover = allocate_group(scale, entries, info->bitpool, flat);
        entries = 0;
        for (uint8_t ch = 0; ch < info->channels; ch++)
            for (uint8_t sb = 0; sb < info->subbands; sb++)
                bits[ch][sb] = flat[entries++];
    }
    if (leftover_bits)
        *leftover_bits = leftover;
    return true;
}

/* MSB-first bit reader over the validated audio region. The
 * caller guarantees reads stay inside [offset, offset+len);
 * flip_sbc_dequantize checks the total against the region
 * before reading anything. */
typedef struct {
    const uint8_t *buf;
    uint32_t pos; /* absolute bit position */
} bit_reader_t;

static uint32_t read_bits(bit_reader_t *reader, uint8_t count)
{
    uint32_t value = 0;
    for (uint8_t i = 0; i < count; i++) {
        uint32_t pos = reader->pos++;
        value = (value << 1)
                | ((reader->buf[pos >> 3] >> (7u - (pos & 7u))) & 1u);
    }
    return value;
}

/* Midpoint dequantisation: ((2v+1)/2^bits - 1) * 2^scale_factor,
 * rounded to nearest, clamped to the synthesis input range. */
static int32_t dequant_sample(uint32_t value, uint8_t bits,
                              uint8_t scale_factor)
{
    if (bits == 0)
        return 0;
    int64_t levels = (int64_t)1 << bits;
    int64_t centred = (int64_t)(2u * value + 1u) - levels;
    int64_t scaled = centred * ((int64_t)1 << scale_factor);
    int64_t rec;
    if (scaled >= 0)
        rec = (scaled + levels / 2) / levels;
    else
        rec = -((-scaled + levels / 2) / levels);
    if (rec > (1 << 20))
        rec = 1 << 20;
    else if (rec < -(1 << 20))
        rec = -(1 << 20);
    return (int32_t)rec;
}

flip_sbc_status_t flip_sbc_dequantize(
    const uint8_t *frame, uint16_t len,
    int32_t subband[FLIP_SBC_MAX_BLOCKS][FLIP_SBC_MAX_CHANNELS]
                   [FLIP_SBC_MAX_SUBBANDS],
    flip_sbc_info_t *info_out)
{
    if (!subband)
        return FLIP_SBC_BAD_ARG;
    memset(subband, 0,
           sizeof(int32_t) * FLIP_SBC_MAX_BLOCKS
               * FLIP_SBC_MAX_CHANNELS * FLIP_SBC_MAX_SUBBANDS);
    flip_sbc_unpacked_t unpacked;
    flip_sbc_status_t status = flip_sbc_unpack(frame, len, &unpacked);
    if (status != FLIP_SBC_OK)
        return status;
    const flip_sbc_info_t *info = &unpacked.info;

    uint8_t bits[FLIP_SBC_MAX_CHANNELS][FLIP_SBC_MAX_SUBBANDS];
    uint16_t leftover = 0;
    if (!flip_sbc_allocate(&unpacked, bits, &leftover))
        return FLIP_SBC_BAD_ARG;

    /* The allocation must consume the audio region exactly:
     * per block, sum(bits) + leftover == bitpool (times channels
     * for mono/dual, whose leftover is per channel and equal for
     * both by construction of the cap). Verify before reading;
     * a mismatch is a bug here, never a reason to read on. */
    uint32_t per_block = 0;
    for (uint8_t ch = 0; ch < info->channels; ch++)
        for (uint8_t sb = 0; sb < info->subbands; sb++)
            per_block += bits[ch][sb];
    if (info->channel_mode == FLIP_SBC_MONO
        || info->channel_mode == FLIP_SBC_DUAL_CHANNEL)
        per_block += (uint32_t)leftover * info->channels;
    else
        per_block += leftover;
    if (per_block * info->blocks != unpacked.audio_bit_len) {
        memset(subband, 0,
               sizeof(int32_t) * FLIP_SBC_MAX_BLOCKS
                   * FLIP_SBC_MAX_CHANNELS * FLIP_SBC_MAX_SUBBANDS);
        return FLIP_SBC_BAD_ARG;
    }

    bit_reader_t reader = {frame, unpacked.audio_bit_offset};
    for (uint8_t block = 0; block < info->blocks; block++) {
        for (uint8_t ch = 0; ch < info->channels; ch++) {
            for (uint8_t sb = 0; sb < info->subbands; sb++) {
                uint8_t width = bits[ch][sb];
                uint32_t value = read_bits(&reader, width);
                subband[block][ch][sb] = dequant_sample(
                    value, width, unpacked.scale_factor[ch][sb]);
            }
            if (info->channel_mode == FLIP_SBC_MONO
                || info->channel_mode == FLIP_SBC_DUAL_CHANNEL)
                reader.pos += leftover; /* unspendable budget */
        }
        if (info->channel_mode == FLIP_SBC_STEREO
            || info->channel_mode == FLIP_SBC_JOINT_STEREO)
            reader.pos += leftover;
    }

    /* Joint-stereo reconstruction (our convention, see header):
     * joined subbands carry (L+R)/2 and (L-R)/2. */
    if (info->channel_mode == FLIP_SBC_JOINT_STEREO) {
        for (uint8_t block = 0; block < info->blocks; block++) {
            for (uint8_t sb = 0; sb < info->subbands; sb++) {
                if (!unpacked.join[sb])
                    continue;
                int32_t sum = subband[block][0][sb];
                int32_t diff = subband[block][1][sb];
                subband[block][0][sb] = sum + diff;
                subband[block][1][sb] = sum - diff;
            }
        }
    }
    if (info_out)
        *info_out = *info;
    return FLIP_SBC_OK;
}

void flip_sbc_decoder_reset(flip_sbc_decoder_t *decoder)
{
    if (!decoder)
        return;
    memset(decoder, 0, sizeof(*decoder));
}

flip_sbc_status_t flip_sbc_decode_frame(flip_sbc_decoder_t *decoder,
                                        const uint8_t *frame,
                                        uint16_t len, int16_t *pcm,
                                        uint16_t pcm_cap_frames,
                                        uint16_t *frames_out,
                                        flip_sbc_info_t *info_out)
{
    if (!decoder || (!pcm && pcm_cap_frames != 0))
        return FLIP_SBC_BAD_ARG;
    flip_sbc_info_t info;
    flip_sbc_status_t status =
        flip_sbc_dequantize(frame, len, decoder->subband, &info);
    if (status != FLIP_SBC_OK) {
        decoder->frames_rejected++;
        return status;
    }
    if (pcm && pcm_cap_frames < info.samples) {
        decoder->frames_rejected++;
        return FLIP_SBC_BAD_ARG;
    }
    /* Parameter change mid-stream: synthesis history from the
     * old configuration is meaningless, reset it (documented
     * behaviour; what a spec decoder must do here is part of
     * the Appendix B material still to obtain). */
    if (decoder->sample_rate != info.sample_rate
        || decoder->channels != info.channels
        || decoder->subbands != info.subbands) {
        for (uint8_t ch = 0; ch < FLIP_SBC_MAX_CHANNELS; ch++)
            (void)flip_sbc_synth_init(&decoder->synth[ch],
                                      info.subbands);
        decoder->sample_rate = info.sample_rate;
        decoder->channels = info.channels;
        decoder->subbands = info.subbands;
    }
    for (uint8_t block = 0; block < info.blocks; block++) {
        int16_t block_pcm[FLIP_SBC_MAX_CHANNELS]
                         [FLIP_SBC_MAX_SUBBANDS];
        for (uint8_t ch = 0; ch < info.channels; ch++)
            flip_sbc_synth_block(&decoder->synth[ch],
                                 decoder->subband[block][ch],
                                 block_pcm[ch]);
        if (pcm)
            for (uint8_t m = 0; m < info.subbands; m++)
                for (uint8_t ch = 0; ch < info.channels; ch++)
                    pcm[((uint16_t)block * info.subbands + m)
                            * info.channels
                        + ch] = block_pcm[ch][m];
    }
    decoder->frames_decoded++;
    if (frames_out)
        *frames_out = info.samples;
    if (info_out)
        *info_out = info;
    return FLIP_SBC_OK;
}

void flip_sbc_a2dp_sink_init(flip_sbc_a2dp_sink_t *sink,
                             flip_sbc_decoder_t *decoder,
                             int16_t *pcm, uint16_t pcm_cap_frames)
{
    if (!sink)
        return;
    memset(sink, 0, sizeof(*sink));
    sink->decoder = decoder;
    sink->pcm = pcm;
    sink->pcm_cap_frames = pcm_cap_frames;
    sink->last_status = FLIP_SBC_OK;
}

void flip_sbc_a2dp_sink_cb(void *ctx, const flip_a2dp_frame_t *frame)
{
    flip_sbc_a2dp_sink_t *sink = (flip_sbc_a2dp_sink_t *)ctx;
    if (!sink || !frame || !sink->decoder || !sink->pcm) {
        if (sink)
            sink->frames_dropped++;
        return;
    }
    uint16_t room = (uint16_t)(sink->pcm_cap_frames
                               - sink->frames_written);
    /* A frame that would not fit is decoded-and-discarded
     * (pcm NULL, capacity 0) so synthesis state still advances
     * and whole frames drop, never partial ones. */
    bool fits = room >= frame->info.samples
                && (sink->channels == 0
                    || sink->channels == frame->info.channels);
    int16_t *dst = fits
                       ? sink->pcm
                             + (uint32_t)sink->frames_written
                                   * frame->info.channels
                       : NULL;
    uint16_t frames = 0;
    flip_sbc_status_t status = flip_sbc_decode_frame(
        sink->decoder, frame->frame, frame->frame_len, dst,
        fits ? frame->info.samples : 0, &frames, NULL);
    sink->last_status = status;
    if (status != FLIP_SBC_OK || !fits) {
        sink->frames_dropped++;
        return;
    }
    if (sink->channels == 0)
        sink->channels = frame->info.channels;
    sink->frames_written = (uint16_t)(sink->frames_written + frames);
    sink->frames_decoded++;
}
