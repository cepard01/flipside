#ifndef FLIP_BT_AUDIO_H
#define FLIP_BT_AUDIO_H
/*
 * flip_bt_audio.h — Bluetooth audio (A2DP/SBC) frame layer, provable half.
 *
 * What this is: an original parser/validator for SBC frame headers
 * (the mandatory A2DP codec): syncword, sampling frequency, blocks,
 * channel mode, allocation, subbands, bitpool, the frame-length
 * formula, and the CRC-8 (poly 0x1D, init 0x0F) over the header
 * bits after the syncword plus the joint-stereo join bits (joint
 * mode only) and the scale factors. These are A2DP specification
 * facts; the CRC coverage/init and the length formula were pinned
 * against real encoder output (ffmpeg SBC, mono/stereo/joint
 * streams walked frame by frame, 2026-12-23) before being coded.
 *
 * flip_sbc_unpack() below is the next provable stage: from a
 * frame flip_sbc_parse() has validated (length + CRC) it extracts
 * the joint-stereo join bits, the per-channel/per-subband scale
 * factors, and the exact bit offset/length of the audio-data
 * region. It deliberately stops there: turning audio bits into
 * PCM needs the bit-allocation procedure/tables, dequantisation,
 * joint-stereo reconstruction and the synthesis filterbank
 * coefficients, none of which are in this repo or invented here
 * (see docs/sbc-decoder-research.md for what is needed and why).
 *
 * HONEST SCOPE / UNVERIFIED: there is NO Bluetooth audio transport
 * and NO spec-exact SBC decoder here (flip_sbc_decode.h is an
 * experimental, self-consistent pipeline with FLIPSIDE's own
 * conventions, not a decoder for real SBC streams). The stock firmware, traced in the 1:1
 * emulator with a virtual BLE peer, never touches a classic-BT
 * audio path past its BLE ISR acknowledge words (see
 * emulator/docs/ble-radio.md), so how the Pocket AMP receives
 * backing-track audio (classic A2DP vs BLE, profile, SBC
 * parameters it negotiates) is UNVERIFIED, and nothing in this
 * file claims otherwise. This layer exists so a future proven
 * transport has a tested frame boundary to feed; malformed frames
 * are rejected with a reason, never guessed at.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FLIP_SBC_OK = 0,       /* header + CRC valid; frame_len known */
    FLIP_SBC_SHORT,        /* need more bytes (frame_len set if the
                              4-byte header was readable and sane) */
    FLIP_SBC_BAD_SYNC,     /* first byte is not 0x9C */
    FLIP_SBC_BAD_BITPOOL,  /* bitpool outside the spec range 2..250 */
    FLIP_SBC_BAD_CRC,      /* CRC-8 mismatch: header/scale corrupt */
    FLIP_SBC_BAD_ARG,      /* NULL output, or a length invariant
                              that cannot hold after a valid parse */
} flip_sbc_status_t;

typedef enum {
    FLIP_SBC_MONO = 0,
    FLIP_SBC_DUAL_CHANNEL = 1,
    FLIP_SBC_STEREO = 2,
    FLIP_SBC_JOINT_STEREO = 3,
} flip_sbc_channel_mode_t;

typedef struct {
    uint32_t sample_rate;   /* 16000 / 32000 / 44100 / 48000 */
    uint8_t  blocks;        /* 4 / 8 / 12 / 16 */
    uint8_t  channels;      /* 1 (mono) or 2 */
    uint8_t  subbands;      /* 4 or 8 */
    uint8_t  bitpool;       /* 2..250 */
    bool     snr_allocation;/* false = loudness, true = SNR */
    flip_sbc_channel_mode_t channel_mode;
    uint16_t frame_len;     /* total frame bytes, header included */
    uint16_t samples;       /* PCM samples per channel: blocks*subbands */
} flip_sbc_info_t;

/* Parse one SBC frame at buf[0]. len is the bytes available.
 * On FLIP_SBC_OK / FLIP_SBC_BAD_CRC / FLIP_SBC_SHORT with a sane
 * header, *info (if non-NULL) is filled. A frame is only OK when
 * the whole frame is present AND its CRC checks: a transport must
 * never hand a decoder a frame this rejected. */
flip_sbc_status_t flip_sbc_parse(const uint8_t *buf, uint16_t len,
                                 flip_sbc_info_t *info);

#define FLIP_SBC_MAX_CHANNELS 2u
#define FLIP_SBC_MAX_SUBBANDS 8u

/* The unpacked, CRC-covered prefix of one validated SBC frame,
 * plus where the (still encoded) audio data sits. Layout after
 * the 4-byte header, MSB first: join bits (joint stereo only,
 * one per subband), then scale factors (4 bits each, channel
 * major: all subbands of channel 0, then channel 1), then the
 * audio data, then 0..7 padding bits to the byte boundary.
 * Channel-major scale order is pinned by the encoder vectors in
 * the tests (the stereo frame's two scale-factor halves are
 * identical, and the joint frame's channel 0 matches them);
 * what a join bit / scale factor *means* for reconstruction is
 * decoder territory and is not asserted here.
 * Entries outside info.channels / info.subbands are zero. */
typedef struct {
    flip_sbc_info_t info;
    uint8_t  join[FLIP_SBC_MAX_SUBBANDS]; /* 0/1 per subband,
                                joint stereo only; zero otherwise.
                                Transmitted for every subband,
                                including the last (0 in the
                                known vector); its meaning for
                                the last subband is for the
                                spec/decoder stage to confirm. */
    uint8_t  scale_factor[FLIP_SBC_MAX_CHANNELS]
                         [FLIP_SBC_MAX_SUBBANDS]; /* 0..15 */
    uint16_t audio_bit_offset; /* from frame start (header incl.) */
    uint16_t audio_bit_len;    /* encoded audio bits, padding excl.:
                                  mono/dual blocks*channels*bitpool,
                                  stereo/joint blocks*bitpool */
    uint8_t  padding_bits;     /* frame_len*8 - offset - len, 0..7 */
} flip_sbc_unpacked_t;

/* Unpack one SBC frame at buf[0]. The frame must first pass
 * flip_sbc_parse() (whole frame present, CRC valid): on any
 * other status that status is returned and *out is zeroed, so a
 * caller can never act on partially trusted fields. out must be
 * non-NULL (FLIP_SBC_BAD_ARG otherwise). No bit outside
 * buf[0..info.frame_len) is ever read; the audio region is
 * reported, not decoded. */
flip_sbc_status_t flip_sbc_unpack(const uint8_t *buf, uint16_t len,
                                  flip_sbc_unpacked_t *out);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_BT_AUDIO_H */
