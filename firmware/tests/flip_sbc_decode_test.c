/*
 * flip_sbc_decode_test.c — offline tests for the experimental
 * SBC-shaped decoder pipeline (flip_sbc_synth + flip_sbc_decode)
 * and its A2DP->PCM integration through the real flip_a2dp
 * receiver.
 *
 * Provenance / honesty: the encoder below is this test's own,
 * built from the same documented FLIPSIDE conventions as the
 * decoder (analysis filterbank, water-filling allocation,
 * midpoint quantisation, (L+R)/2/(L-R)/2 joint stereo). Roundtrip
 * SNR therefore proves self-consistency of the pipeline, NOT
 * SBC specification exactness, which remains UNVERIFIED (see
 * docs/sbc-decoder-research.md). The three ffmpeg frames are the
 * verbatim encoder vectors already pinned in flip_test.c; here
 * they only prove the pipeline consumes real-shaped frames and
 * emits bounded PCM of the right length — the audio is not
 * claimed to be correct.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_sbc_decode.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); \
        failures++; \
    } \
} while (0)

/* Deterministic noise (LCG), no rand() seed dependence. */
static uint32_t lcg_state = 0x12345678u;
static int32_t noise_sample(int32_t amplitude)
{
    lcg_state = lcg_state * 1664525u + 1013904223u;
    return (int32_t)((lcg_state >> 9) % (uint32_t)(2 * amplitude))
           - amplitude;
}

static double snr_db(const int16_t *ref, const int16_t *got,
                     int count, int channels, int channel)
{
    double signal = 0.0;
    double error = 0.0;
    for (int i = 0; i < count; i++) {
        double r = ref[i * channels + channel];
        double e = r - got[i * channels + channel];
        signal += r * r;
        error += e * e;
    }
    if (error == 0.0)
        return 999.0;
    return 10.0 * log10(signal / error);
}

/* ================= test-only encoder ================= */

typedef struct {
    uint8_t buf[1024];
    uint32_t pos; /* bit position */
} bit_writer_t;

static void write_bits(bit_writer_t *writer, uint32_t value,
                       uint8_t count)
{
    for (int i = (int)count - 1; i >= 0; i--) {
        if ((value >> i) & 1u)
            writer->buf[writer->pos >> 3] |=
                (uint8_t)(1u << (7u - (writer->pos & 7u)));
        writer->pos++;
    }
}

/* CRC-8 (poly 0x1D, init 0x0F) over frame bits [start, start+count),
 * the coverage flip_sbc_parse pins; reimplemented here so the
 * encoder is independent of decoder internals. */
static uint8_t crc8_bits(uint8_t crc, const uint8_t *buf,
                         uint32_t start, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        uint32_t pos = start + i;
        uint8_t bit = (uint8_t)((buf[pos >> 3] >> (7u - (pos & 7u)))
                                & 1u);
        uint8_t feedback = (uint8_t)(((crc >> 7) & 1u) ^ bit);
        crc = (uint8_t)(crc << 1);
        if (feedback)
            crc = (uint8_t)(crc ^ 0x1D);
    }
    return crc;
}

typedef struct {
    uint8_t blocks;
    uint8_t subbands;
    uint8_t bitpool;
    flip_sbc_channel_mode_t mode;
} enc_params_t;

/* Pack coded subband samples [block][ch][sb] into one SBC frame
 * using the decoder's documented conventions. join[] is used in
 * joint mode only. Returns frame length in bytes. */
static uint16_t encode_frame(
    const enc_params_t *params,
    int32_t coded[FLIP_SBC_MAX_BLOCKS][FLIP_SBC_MAX_CHANNELS]
                 [FLIP_SBC_MAX_SUBBANDS],
    const uint8_t *join, uint8_t *frame_out)
{
    uint8_t channels = params->mode == FLIP_SBC_MONO ? 1 : 2;
    flip_sbc_unpacked_t unpacked;
    memset(&unpacked, 0, sizeof(unpacked));
    unpacked.info.sample_rate = 44100;
    unpacked.info.blocks = params->blocks;
    unpacked.info.channels = channels;
    unpacked.info.subbands = params->subbands;
    unpacked.info.bitpool = params->bitpool;
    unpacked.info.channel_mode = params->mode;
    for (uint8_t ch = 0; ch < channels; ch++) {
        for (uint8_t sb = 0; sb < params->subbands; sb++) {
            int32_t peak = 0;
            for (uint8_t b = 0; b < params->blocks; b++) {
                int32_t v = coded[b][ch][sb];
                if (v < 0)
                    v = -v;
                if (v > peak)
                    peak = v;
            }
            uint8_t sf = 0;
            while (sf < 15 && peak >= (1 << sf))
                sf++;
            unpacked.scale_factor[ch][sb] = sf;
        }
    }
    uint8_t bits[FLIP_SBC_MAX_CHANNELS][FLIP_SBC_MAX_SUBBANDS];
    uint16_t leftover = 0;
    (void)flip_sbc_allocate(&unpacked, bits, &leftover);

    bit_writer_t writer;
    memset(&writer, 0, sizeof(writer));
    write_bits(&writer, 0x9C, 8);
    uint8_t byte1 = (uint8_t)((2u << 6) /* 44100 Hz */
                              | ((uint32_t)(params->blocks / 4 - 1)
                                 << 4)
                              | ((uint32_t)params->mode << 2)
                              | (params->subbands == 8 ? 1u : 0u));
    write_bits(&writer, byte1, 8);
    write_bits(&writer, params->bitpool, 8);
    write_bits(&writer, 0, 8); /* CRC placeholder */
    if (params->mode == FLIP_SBC_JOINT_STEREO)
        for (uint8_t sb = 0; sb < params->subbands; sb++)
            write_bits(&writer, join[sb] & 1u, 1);
    for (uint8_t ch = 0; ch < channels; ch++)
        for (uint8_t sb = 0; sb < params->subbands; sb++)
            write_bits(&writer, unpacked.scale_factor[ch][sb], 4);
    for (uint8_t b = 0; b < params->blocks; b++) {
        for (uint8_t ch = 0; ch < channels; ch++) {
            for (uint8_t sb = 0; sb < params->subbands; sb++) {
                uint8_t width = bits[ch][sb];
                if (width == 0)
                    continue;
                uint8_t sf = unpacked.scale_factor[ch][sb];
                int32_t x = coded[b][ch][sb];
                int32_t range = 1 << sf;
                if (x > range - 1)
                    x = range - 1;
                else if (x < -range)
                    x = -range;
                uint32_t value =
                    (uint32_t)(((int64_t)(x + range) << width)
                               >> (sf + 1));
                if (value >= (1u << width))
                    value = (1u << width) - 1u;
                write_bits(&writer, value, width);
            }
            if (params->mode == FLIP_SBC_MONO
                || params->mode == FLIP_SBC_DUAL_CHANNEL)
                write_bits(&writer, 0, (uint8_t)leftover);
        }
        if (params->mode == FLIP_SBC_STEREO
            || params->mode == FLIP_SBC_JOINT_STEREO)
            write_bits(&writer, 0, (uint8_t)leftover);
    }
    uint16_t frame_len = (uint16_t)((writer.pos + 7u) / 8u);
    uint32_t join_bits = params->mode == FLIP_SBC_JOINT_STEREO
                             ? params->subbands
                             : 0;
    /* Coverage: header bytes 1..2, then (skipping the CRC byte
     * itself) join bits + scale factors in the body. */
    uint8_t crc = crc8_bits(0x0F, writer.buf, 8, 16);
    crc = crc8_bits(crc, writer.buf, 32,
                    join_bits + 4u * params->subbands * channels);
    writer.buf[3] = crc;
    memcpy(frame_out, writer.buf, frame_len);
    return frame_len;
}

/* Full PCM -> frames -> PCM roundtrip through analysis, the
 * test encoder, and the real decoder. Returns worst-channel SNR
 * at the filterbank delay (20*M-1), measured over the middle of
 * the signal; also verifies every frame parses/decodes. */
#define RT_FRAMES 16384
static int16_t rt_in[RT_FRAMES * 2];
static int16_t rt_out[RT_FRAMES * 2];
static uint8_t rt_frames[512][192];
static uint16_t rt_frame_lens[512];

static double roundtrip(const enc_params_t *params, int *frames_out)
{
    uint8_t channels = params->mode == FLIP_SBC_MONO ? 1 : 2;
    uint16_t samples_per_frame =
        (uint16_t)(params->blocks * params->subbands);
    int frame_count = RT_FRAMES / samples_per_frame;
    flip_sbc_analysis_t analysis[2];
    flip_sbc_decoder_t decoder;
    flip_sbc_decoder_reset(&decoder);
    for (int ch = 0; ch < 2; ch++)
        (void)flip_sbc_analysis_init(&analysis[ch], params->subbands);
    memset(rt_out, 0, sizeof(rt_out));

    for (int f = 0; f < frame_count; f++) {
        static int32_t sub[FLIP_SBC_MAX_BLOCKS]
                          [FLIP_SBC_MAX_CHANNELS]
                          [FLIP_SBC_MAX_SUBBANDS];
        memset(sub, 0, sizeof(sub));
        for (uint8_t b = 0; b < params->blocks; b++) {
            int32_t block_sub[2][FLIP_SBC_MAX_SUBBANDS] = {{0}};
            for (uint8_t ch = 0; ch < channels; ch++) {
                int16_t pcm[FLIP_SBC_MAX_SUBBANDS];
                for (uint8_t m = 0; m < params->subbands; m++)
                    pcm[m] = rt_in[((f * samples_per_frame
                                     + b * params->subbands + m)
                                    * channels)
                                   + ch];
                flip_sbc_analysis_block(&analysis[ch], pcm,
                                        block_sub[ch]);
            }
            for (uint8_t sb = 0; sb < params->subbands; sb++) {
                if (params->mode == FLIP_SBC_JOINT_STEREO
                    && sb + 1 < params->subbands) {
                    sub[b][0][sb] =
                        (block_sub[0][sb] + block_sub[1][sb]) / 2;
                    sub[b][1][sb] =
                        (block_sub[0][sb] - block_sub[1][sb]) / 2;
                } else {
                    for (uint8_t ch = 0; ch < channels && ch < 2; ch++)
                        sub[b][ch][sb] = block_sub[ch][sb];
                }
            }
        }
        uint8_t join[FLIP_SBC_MAX_SUBBANDS] = {0};
        if (params->mode == FLIP_SBC_JOINT_STEREO)
            for (uint8_t sb = 0; sb + 1 < params->subbands; sb++)
                join[sb] = 1;
        uint16_t len = encode_frame(params, sub, join, rt_frames[f]);
        rt_frame_lens[f] = len;
        uint16_t got = 0;
        flip_sbc_status_t status = flip_sbc_decode_frame(
            &decoder, rt_frames[f], len,
            rt_out + (uint32_t)f * samples_per_frame * channels,
            samples_per_frame, &got, NULL);
        CHECK(status == FLIP_SBC_OK && got == samples_per_frame,
              "roundtrip frame decodes");
        if (status != FLIP_SBC_OK)
            break;
    }
    if (frames_out)
        *frames_out = frame_count;
    int delay = 20 * params->subbands - 1;
    double worst = 999.0;
    for (uint8_t ch = 0; ch < channels; ch++) {
        double snr = snr_db(rt_in + 2000 * channels,
                            rt_out + (2000 + delay) * channels,
                            RT_FRAMES - 4000, channels, ch);
        if (snr < worst)
            worst = snr;
    }
    return worst;
}

static void fill_tones(uint8_t channels)
{
    for (int i = 0; i < RT_FRAMES; i++) {
        double t = (double)i / 44100.0;
        double left = 0.45 * sin(2.0 * 3.141592653589793 * 440.0 * t)
                      + 0.25 * sin(2.0 * 3.141592653589793 * 1320.0 * t)
                      + 0.12 * sin(2.0 * 3.141592653589793 * 5230.0 * t);
        double right =
            0.40 * sin(2.0 * 3.141592653589793 * 554.0 * t + 0.7)
            + 0.20 * sin(2.0 * 3.141592653589793 * 2210.0 * t)
            + 0.10 * sin(2.0 * 3.141592653589793 * 7400.0 * t);
        rt_in[i * channels] = (int16_t)(left * 30000.0);
        if (channels == 2)
            rt_in[i * channels + 1] = (int16_t)(right * 30000.0);
    }
}

/* ffmpeg SBC vectors, verbatim from flip_test.c (provenance
 * there). Used here only as real-shaped frame input. */
static const uint8_t sbc_joint[] = {
    0x9c,0xbd,0x05,0xe6,0xfe,0xb5,0x43,0x23,0x22,0x00,0x00,
    0x00,0x02,0x7b,0xdf,0x09,0x5f,0x59,0xb4,0x98,0x72,0x90,0xeb};
static const uint8_t sbc_mono[] = {
    0x9c,0xb1,0x13,0x3d,0xb6,0x53,0x33,0x23,0x7f,0x76,0xb0,
    0x0e,0xd6,0x09,0xda,0xc4,0xc3,0x1a,0x39,0xb1,0xc0,0x72,
    0x3f,0x61,0xaf,0xc3,0xb5,0xd6,0x76,0xb3,0xce,0xd5,0x7d,
    0xda,0x94,0x3b,0x50,0x67,0x6a,0x04,0xed,0x47,0x5d,0xaa,
    0x83,0xb5};
static const uint8_t sbc_stereo[] = {
    0x9c,0xb9,0x1d,0x88,0xb5,0x43,0x23,0x22,0xb5,0x43,0x23,
    0x22,0x7f,0xb6,0xfe,0xdc,0x01,0xb7,0xf6,0xe0,0x8d,0xc0,
    0xb7,0x0d,0x8e,0x1a,0x39,0x8c,0xd3,0x13,0x62,0x04,0xc4,
    0x13,0x63,0x1e,0xc4,0x7a,0xb6,0xf5,0x5b,0xbd,0x37,0x78,
    0xdc,0xad,0xb9,0x56,0xda,0x4d,0xb4,0x36,0x83,0x6d,0x05,
    0xb2,0x9b,0x65,0x2d,0x93,0x9b,0x26,0x6c,0xe8,0xd9,0xcb,
    0x6b,0xc6,0xd7,0x9b};

static uint16_t make_packet(uint8_t *out, uint16_t seq, uint32_t ts,
                            uint8_t media_hdr, const uint8_t *payload,
                            uint16_t payload_len)
{
    out[0] = 0x80;
    out[1] = 0x60;
    out[2] = (uint8_t)(seq >> 8);
    out[3] = (uint8_t)seq;
    out[4] = (uint8_t)(ts >> 24);
    out[5] = (uint8_t)(ts >> 16);
    out[6] = (uint8_t)(ts >> 8);
    out[7] = (uint8_t)ts;
    out[8] = 0x11; out[9] = 0x22; out[10] = 0x33; out[11] = 0x44;
    out[12] = media_hdr;
    memcpy(out + 13, payload, payload_len);
    return (uint16_t)(13u + payload_len);
}

int main(void)
{
    /* ---- filterbank alone: analysis -> synthesis PR ---- */
    for (uint8_t m = 4; m <= 8; m = (uint8_t)(m * 2)) {
        static int16_t in[8192];
        static int16_t out[8192];
        lcg_state = 0x0BADF00Du + m;
        for (int i = 0; i < 8192; i++)
            in[i] = (int16_t)noise_sample(12000);
        flip_sbc_analysis_t analysis;
        flip_sbc_synth_t synth;
        CHECK(flip_sbc_analysis_init(&analysis, m), "analysis init");
        CHECK(flip_sbc_synth_init(&synth, m), "synth init");
        for (int base = 0; base < 8192; base += m) {
            int32_t sub[FLIP_SBC_MAX_SUBBANDS] = {0};
            flip_sbc_analysis_block(&analysis, in + base, sub);
            flip_sbc_synth_block(&synth, sub, out + base);
        }
        int delay = 20 * m - 1;
        double snr = snr_db(in + 1000, out + 1000 + delay,
                            8192 - 2000, 1, 0);
        printf("filterbank M=%u noise PR SNR %.1f dB (delay %d)\n",
               m, snr, delay);
        CHECK(snr > 50.0, "filterbank PR SNR > 50 dB");
        /* Silence in, silence out. */
        (void)flip_sbc_analysis_init(&analysis, m);
        (void)flip_sbc_synth_init(&synth, m);
        int16_t zeros[8] = {0};
        int16_t zout[8] = {1, 1, 1, 1, 1, 1, 1, 1};
        int32_t zsub[FLIP_SBC_MAX_SUBBANDS] = {1};
        flip_sbc_analysis_block(&analysis, zeros, zsub);
        flip_sbc_synth_block(&synth, zsub, zout);
        bool silent = true;
        for (uint8_t i = 0; i < m; i++)
            silent = silent && zsub[i] == 0 && zout[i] == 0;
        CHECK(silent, "silence through filterbank");
    }
    CHECK(!flip_sbc_synth_init(NULL, 8), "synth init NULL");
    {
        flip_sbc_synth_t synth;
        CHECK(!flip_sbc_synth_init(&synth, 5), "synth init bad M");
        int32_t sub[8] = {0};
        int16_t pcm[8] = {9, 9, 9, 9, 9, 9, 9, 9};
        flip_sbc_synth_block(&synth, sub, pcm);
        CHECK(pcm[0] == 9, "uninitialised synth is a no-op");
    }

    /* ---- allocation consumes the budget exactly ---- */
    {
        const struct {
            flip_sbc_channel_mode_t mode;
            uint8_t subbands;
            uint8_t bitpool;
        } cases[] = {
            {FLIP_SBC_MONO, 8, 2},   {FLIP_SBC_MONO, 8, 32},
            {FLIP_SBC_MONO, 4, 250}, {FLIP_SBC_DUAL_CHANNEL, 8, 53},
            {FLIP_SBC_STEREO, 8, 53}, {FLIP_SBC_JOINT_STEREO, 8, 5},
            {FLIP_SBC_JOINT_STEREO, 4, 250},
            {FLIP_SBC_STEREO, 4, 2},
        };
        lcg_state = 0xFEEDu;
        for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]);
             c++) {
            flip_sbc_unpacked_t unpacked;
            memset(&unpacked, 0, sizeof(unpacked));
            unpacked.info.channel_mode = cases[c].mode;
            unpacked.info.channels =
                cases[c].mode == FLIP_SBC_MONO ? 1 : 2;
            unpacked.info.subbands = cases[c].subbands;
            unpacked.info.bitpool = cases[c].bitpool;
            for (int ch = 0; ch < 2; ch++)
                for (int sb = 0; sb < 8; sb++)
                    unpacked.scale_factor[ch][sb] =
                        (uint8_t)(noise_sample(8) + 8);
            uint8_t bits[2][8];
            uint16_t leftover = 0xFFFF;
            CHECK(flip_sbc_allocate(&unpacked, bits, &leftover),
                  "allocate ok");
            if (cases[c].mode == FLIP_SBC_MONO
                || cases[c].mode == FLIP_SBC_DUAL_CHANNEL) {
                for (uint8_t ch = 0; ch < unpacked.info.channels;
                     ch++) {
                    uint32_t sum = leftover;
                    for (uint8_t sb = 0; sb < cases[c].subbands; sb++)
                        sum += bits[ch][sb];
                    CHECK(sum == cases[c].bitpool,
                          "mono/dual allocation exact per channel");
                }
            } else {
                uint32_t sum = leftover;
                for (int ch = 0; ch < 2; ch++)
                    for (uint8_t sb = 0; sb < cases[c].subbands; sb++)
                        sum += bits[ch][sb];
                CHECK(sum == cases[c].bitpool,
                      "stereo/joint allocation exact shared");
            }
            for (int ch = 0; ch < 2; ch++)
                for (int sb = 0; sb < 8; sb++)
                    CHECK(bits[ch][sb]
                              <= FLIP_SBC_MAX_BITS_PER_SAMPLE,
                          "allocation cap respected");
        }
        CHECK(!flip_sbc_allocate(NULL, (uint8_t (*)[8])NULL, NULL),
              "allocate NULL refused");
        flip_sbc_unpacked_t bogus;
        memset(&bogus, 0, sizeof(bogus));
        bogus.info.channels = 2;
        bogus.info.subbands = 7;
        uint8_t bits[2][8];
        CHECK(!flip_sbc_allocate(&bogus, bits, NULL),
              "allocate bogus subbands refused");
    }

    /* ---- own-encoder roundtrips (self-consistency) ---- */
    {
        const struct {
            enc_params_t params;
            double min_snr;
            const char *name;
        } cases[] = {
            {{16, 8, 32, FLIP_SBC_MONO}, 48.0, "mono 8sb bp32"},
            {{16, 8, 19, FLIP_SBC_MONO}, 36.0, "mono 8sb bp19"},
            {{16, 8, 53, FLIP_SBC_STEREO}, 47.0, "stereo 8sb bp53"},
            {{16, 8, 53, FLIP_SBC_JOINT_STEREO}, 46.0,
             "joint 8sb bp53"},
            {{16, 8, 32, FLIP_SBC_DUAL_CHANNEL}, 48.0,
             "dual 8sb bp32"},
            {{8, 4, 40, FLIP_SBC_STEREO}, 45.0, "stereo 4sb bp40"},
            {{4, 8, 53, FLIP_SBC_JOINT_STEREO}, 46.0,
             "joint 8sb 4blk bp53"},
        };
        for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]);
             c++) {
            uint8_t channels =
                cases[c].params.mode == FLIP_SBC_MONO ? 1 : 2;
            fill_tones(channels);
            double snr = roundtrip(&cases[c].params, NULL);
            printf("roundtrip %-20s SNR %.1f dB\n", cases[c].name,
                   snr);
            CHECK(snr > cases[c].min_snr, "roundtrip SNR floor");
        }
    }

    /* Noise is the hard case for allocation (energy in every
     * subband); tones alone would flatter it. */
    {
        lcg_state = 0x5EEDu;
        for (int i = 0; i < RT_FRAMES * 2; i++)
            rt_in[i] = (int16_t)noise_sample(10000);
        enc_params_t params = {16, 8, 53, FLIP_SBC_STEREO};
        double snr = roundtrip(&params, NULL);
        printf("roundtrip stereo 8sb bp53 noise SNR %.1f dB\n", snr);
        CHECK(snr > 10.0, "noise roundtrip SNR floor");
    }

    /* ---- A2DP packets -> PCM, identical to direct decode ---- */
    {
        enc_params_t params = {16, 8, 53, FLIP_SBC_JOINT_STEREO};
        fill_tones(2);
        int frame_count = 0;
        double snr = roundtrip(&params, &frame_count);
        CHECK(snr > 46.0, "a2dp source roundtrip sane");
        static int16_t direct[RT_FRAMES * 2];
        memcpy(direct, rt_out, sizeof(direct));

        static int16_t via_a2dp[RT_FRAMES * 2];
        flip_sbc_decoder_t decoder;
        flip_sbc_decoder_reset(&decoder);
        flip_sbc_a2dp_sink_t sink;
        flip_sbc_a2dp_sink_init(&sink, &decoder, via_a2dp, RT_FRAMES);
        flip_a2dp_sbc_rx_t rx;
        flip_a2dp_sbc_rx_init(&rx);
        uint16_t seq = 100;
        /* Two frames per packet, then one fragmented frame. */
        int f = 0;
        for (; f + 1 < frame_count - 1; f += 2) {
            uint8_t payload[2048];
            memcpy(payload, rt_frames[f], rt_frame_lens[f]);
            memcpy(payload + rt_frame_lens[f], rt_frames[f + 1],
                   rt_frame_lens[f + 1]);
            uint8_t pkt[2100];
            uint16_t n = make_packet(
                pkt, seq++, (uint32_t)(f * 128), 0x02, payload,
                (uint16_t)(rt_frame_lens[f] + rt_frame_lens[f + 1]));
            CHECK(flip_a2dp_sbc_rx_packet(&rx, pkt, n,
                                          flip_sbc_a2dp_sink_cb,
                                          &sink)
                      == FLIP_A2DP_OK,
                  "a2dp packet accepted");
        }
        for (; f < frame_count; f++) {
            uint16_t len = rt_frame_lens[f];
            uint16_t third = (uint16_t)(len / 3);
            const struct {
                uint8_t hdr;
                uint16_t off;
                uint16_t len;
            } frags[3] = {
                {0xC3, 0, third},
                {0x82, third, third},
                {0xA1, (uint16_t)(2 * third),
                 (uint16_t)(len - 2 * third)},
            };
            for (int i = 0; i < 3; i++) {
                uint8_t pkt[1100];
                uint16_t n = make_packet(pkt, seq++,
                                         (uint32_t)(f * 128),
                                         frags[i].hdr,
                                         rt_frames[f] + frags[i].off,
                                         frags[i].len);
                CHECK(flip_a2dp_sbc_rx_packet(&rx, pkt, n,
                                              flip_sbc_a2dp_sink_cb,
                                              &sink)
                          == FLIP_A2DP_OK,
                      "a2dp fragment accepted");
            }
        }
        printf("a2dp->pcm: %u sbc frames, %u pcm frames, "
               "%u dropped\n",
               sink.frames_decoded, sink.frames_written,
               sink.frames_dropped);
        CHECK(sink.frames_decoded == (uint32_t)frame_count
                  && sink.frames_written == RT_FRAMES
                  && sink.frames_dropped == 0
                  && sink.channels == 2,
              "a2dp sink counts");
        CHECK(memcmp(direct, via_a2dp, sizeof(direct)) == 0,
              "a2dp pcm identical to direct decode");

        /* Sink overflow: whole frames drop, state advances. */
        int16_t small[128 * 2];
        flip_sbc_decoder_reset(&decoder);
        flip_sbc_a2dp_sink_init(&sink, &decoder, small, 128);
        flip_a2dp_sbc_rx_init(&rx);
        for (int i = 0; i < 3; i++) {
            uint8_t pkt[1100];
            uint16_t n = make_packet(pkt, (uint16_t)(200 + i),
                                     (uint32_t)(i * 128), 0x01,
                                     rt_frames[i], rt_frame_lens[i]);
            (void)flip_a2dp_sbc_rx_packet(&rx, pkt, n,
                                          flip_sbc_a2dp_sink_cb,
                                          &sink);
        }
        CHECK(sink.frames_written == 128 && sink.frames_decoded == 1
                  && sink.frames_dropped == 2,
              "a2dp sink overflow drops whole frames");
    }

    /* ---- real-shaped ffmpeg frames: bounded PCM only ---- */
    {
        const struct {
            const uint8_t *frame;
            uint16_t len;
            uint8_t channels;
            const char *name;
        } vectors[] = {
            {sbc_joint, (uint16_t)sizeof(sbc_joint), 2, "joint"},
            {sbc_mono, (uint16_t)sizeof(sbc_mono), 1, "mono"},
            {sbc_stereo, (uint16_t)sizeof(sbc_stereo), 2, "stereo"},
        };
        for (unsigned v = 0; v < sizeof(vectors) / sizeof(vectors[0]);
             v++) {
            flip_sbc_decoder_t decoder;
            flip_sbc_decoder_reset(&decoder);
            int16_t pcm[128 * 2];
            bool any_nonzero = false;
            for (int rep = 0; rep < 8; rep++) {
                uint16_t got = 0;
                flip_sbc_info_t info;
                flip_sbc_status_t status = flip_sbc_decode_frame(
                    &decoder, vectors[v].frame, vectors[v].len, pcm,
                    128, &got, &info);
                CHECK(status == FLIP_SBC_OK && got == 128
                          && info.channels == vectors[v].channels,
                      "ffmpeg vector decodes to 128 frames");
                for (int i = 0; i < got * info.channels; i++)
                    any_nonzero = any_nonzero || pcm[i] != 0;
            }
            printf("ffmpeg %-6s vector -> bounded PCM, nonzero=%d "
                   "(audio correctness NOT claimed)\n",
                   vectors[v].name, (int)any_nonzero);
            CHECK(any_nonzero, "ffmpeg vector PCM non-silent");
            CHECK(decoder.frames_decoded == 8
                      && decoder.frames_rejected == 0,
                  "decoder counters");
        }
    }

    /* ---- rejection, state preservation, param change ---- */
    {
        flip_sbc_decoder_t decoder;
        flip_sbc_decoder_t reference;
        flip_sbc_decoder_reset(&decoder);
        flip_sbc_decoder_reset(&reference);
        int16_t pcm_a[128 * 2];
        int16_t pcm_b[128 * 2];
        (void)flip_sbc_decode_frame(&decoder, sbc_stereo,
                                    (uint16_t)sizeof(sbc_stereo),
                                    pcm_a, 128, NULL, NULL);
        (void)flip_sbc_decode_frame(&reference, sbc_stereo,
                                    (uint16_t)sizeof(sbc_stereo),
                                    pcm_b, 128, NULL, NULL);
        uint8_t bad[sizeof(sbc_stereo)];
        memcpy(bad, sbc_stereo, sizeof(bad));
        bad[5] ^= 0x40; /* scale-factor bit: CRC must catch it */
        CHECK(flip_sbc_decode_frame(&decoder, bad,
                                    (uint16_t)sizeof(bad), pcm_a,
                                    128, NULL, NULL)
                  == FLIP_SBC_BAD_CRC,
              "corrupt frame rejected");
        CHECK(flip_sbc_decode_frame(&decoder, sbc_stereo, 20, pcm_a,
                                    128, NULL, NULL)
                  == FLIP_SBC_SHORT,
              "truncated frame rejected");
        CHECK(flip_sbc_decode_frame(&decoder, sbc_stereo,
                                    (uint16_t)sizeof(sbc_stereo),
                                    pcm_a, 64, NULL, NULL)
                  == FLIP_SBC_BAD_ARG,
              "small pcm buffer refused");
        CHECK(flip_sbc_decode_frame(NULL, sbc_stereo,
                                    (uint16_t)sizeof(sbc_stereo),
                                    pcm_a, 128, NULL, NULL)
                  == FLIP_SBC_BAD_ARG,
              "NULL decoder refused");
        /* Next good frame must match the uninterrupted reference:
         * rejections did not disturb synthesis state. */
        (void)flip_sbc_decode_frame(&decoder, sbc_stereo,
                                    (uint16_t)sizeof(sbc_stereo),
                                    pcm_a, 128, NULL, NULL);
        (void)flip_sbc_decode_frame(&reference, sbc_stereo,
                                    (uint16_t)sizeof(sbc_stereo),
                                    pcm_b, 128, NULL, NULL);
        CHECK(memcmp(pcm_a, pcm_b, sizeof(pcm_a)) == 0,
              "rejection preserves synthesis state");
        /* Decode-and-discard advances state identically. */
        CHECK(flip_sbc_decode_frame(&decoder, sbc_stereo,
                                    (uint16_t)sizeof(sbc_stereo),
                                    NULL, 0, NULL, NULL)
                  == FLIP_SBC_OK,
              "decode-and-discard ok");
        /* Parameter change (stereo 8sb -> mono 8sb) resets and
         * still decodes; then back. */
        uint16_t got = 0;
        CHECK(flip_sbc_decode_frame(&decoder, sbc_mono,
                                    (uint16_t)sizeof(sbc_mono),
                                    pcm_a, 128, &got, NULL)
                      == FLIP_SBC_OK
                  && got == 128 && decoder.channels == 1,
              "param change to mono");
        CHECK(flip_sbc_decode_frame(&decoder, sbc_joint,
                                    (uint16_t)sizeof(sbc_joint),
                                    pcm_a, 128, &got, NULL)
                      == FLIP_SBC_OK
                  && decoder.channels == 2,
              "param change back to stereo");
        /* Dequantize stage boundary: NULL + zeroed-on-error. */
        static int32_t sub[FLIP_SBC_MAX_BLOCKS][2][8];
        sub[0][0][0] = 12345;
        CHECK(flip_sbc_dequantize(bad, (uint16_t)sizeof(bad), sub,
                                  NULL)
                      == FLIP_SBC_BAD_CRC
                  && sub[0][0][0] == 0,
              "dequantize zeroes output on error");
        CHECK(flip_sbc_dequantize(sbc_stereo,
                                  (uint16_t)sizeof(sbc_stereo),
                                  NULL, NULL)
                  == FLIP_SBC_BAD_ARG,
              "dequantize NULL refused");
    }

    if (failures) {
        printf("flip_sbc_decode_test: %d FAILURES\n", failures);
        return 1;
    }
    printf("flip_sbc_decode_test: all ok\n");
    return 0;
}
