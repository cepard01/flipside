#ifndef FLIP_SBC_DECODE_H
#define FLIP_SBC_DECODE_H
/*
 * flip_sbc_decode.h — experimental SBC-shaped frame -> PCM stage
 * after flip_sbc_unpack(): bit allocation, dequantisation,
 * joint-stereo reconstruction, synthesis filterbank.
 *
 * HONEST SCOPE / UNVERIFIED — read before use: the SBC
 * specification's bit-allocation procedure/tables, dequantisation
 * scaling, joint-stereo rules and synthesis prototype are NOT in
 * this repo from a legitimate source (docs/sbc-decoder-research.md
 * records what is needed and the clean-room route). This module
 * therefore implements the pipeline *structure* with FLIPSIDE's
 * own, documented conventions:
 *
 *   - Allocation: water-filling by scale factor (each next bit
 *     goes to the entry with the largest scale_factor - bits,
 *     cap 16 bits/sample), consuming exactly the frame's audio
 *     bit budget per block. NOT the spec loudness/SNR procedure.
 *   - Dequantisation: midpoint reconstruction
 *     ((2v+1)/2^bits - 1) * 2^scale_factor, zero bits -> zero,
 *     samples read in block/channel/subband order.
 *   - Joint stereo: joined subbands carry (L+R)/2 on channel 0
 *     and (L-R)/2 on channel 1, each with its own transmitted
 *     scale factor. (Real encoder vectors show channel-1 scale
 *     factors of zero on joined subbands, which this convention
 *     would starve of bits — one concrete proof this is not the
 *     spec rule.)
 *   - Synthesis: flip_sbc_synth (derived prototype, not spec).
 *
 * What is proven: the pipeline is self-consistent end to end.
 * Frames packed by the test suite's own encoder (analysis
 * filterbank + the allocation/dequantisation conventions above)
 * roundtrip to PCM at measured SNR, and A2DP packets carrying
 * them decode through the real flip_a2dp receiver. What is NOT
 * proven: anything about real SBC streams. Feeding a real
 * encoder's frame yields deterministic, bounded, non-silent PCM
 * of the right length — and almost certainly wrong audio. Do not
 * wire this to a speaker or describe it as SBC decoding until
 * Appendix B tables/vectors land and this module is re-pinned
 * against them; the stage boundaries here are where they swap in.
 *
 * No heap. Decoder state (synthesis history x2 + subband scratch)
 * is ~3.6 KiB caller-owned; keep it out of POOL (see the RAM
 * estimate in docs/sbc-decoder-research.md). Synthesis state
 * resets automatically when subbands/channels/sample rate change
 * between frames, and on flip_sbc_decoder_reset().
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_bt_audio.h"
#include "flip_a2dp.h"
#include "flip_sbc_synth.h"
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_SBC_MAX_BLOCKS 16u
#define FLIP_SBC_MAX_BITS_PER_SAMPLE 16u

/* Bit allocation for one unpacked frame (convention above).
 * bits[ch][sb] is the width of every block's sample for that
 * entry. *leftover_bits (if non-NULL) receives bits per block
 * (per channel for mono/dual, shared for stereo/joint) that no
 * entry could take because all hit the 16-bit cap; the decoder
 * skips them after each block's samples so the audio region is
 * consumed exactly. Returns false on NULL arguments or an
 * unpacked struct whose channels/subbands are out of range. */
bool flip_sbc_allocate(const flip_sbc_unpacked_t *unpacked,
                       uint8_t bits[FLIP_SBC_MAX_CHANNELS]
                                   [FLIP_SBC_MAX_SUBBANDS],
                       uint16_t *leftover_bits);

/* Dequantise one validated frame into subband samples
 * [block][channel][subband], joint stereo already reconstructed
 * to L/R (mono: channel 1 zero). This is the checkable stage
 * boundary before synthesis. Returns the flip_sbc_parse status
 * for invalid frames (output zeroed), FLIP_SBC_BAD_ARG on NULL. */
flip_sbc_status_t flip_sbc_dequantize(
    const uint8_t *frame, uint16_t len,
    int32_t subband[FLIP_SBC_MAX_BLOCKS][FLIP_SBC_MAX_CHANNELS]
                   [FLIP_SBC_MAX_SUBBANDS],
    flip_sbc_info_t *info_out);

typedef struct {
    flip_sbc_synth_t synth[FLIP_SBC_MAX_CHANNELS];
    uint32_t sample_rate; /* 0 = no frame decoded yet */
    uint8_t channels;
    uint8_t subbands;
    uint32_t frames_decoded;
    uint32_t frames_rejected;
    /* Scratch, in the struct so no function here needs a large
     * stack frame: 16*2*8 int32 = 1 KiB. */
    int32_t subband[FLIP_SBC_MAX_BLOCKS][FLIP_SBC_MAX_CHANNELS]
                   [FLIP_SBC_MAX_SUBBANDS];
} flip_sbc_decoder_t;

void flip_sbc_decoder_reset(flip_sbc_decoder_t *decoder);

/* Decode one SBC frame to interleaved int16 PCM. pcm_cap_frames
 * is capacity in frames (samples per channel); a frame needs
 * info.samples frames. On FLIP_SBC_OK, *frames_out (if non-NULL)
 * is info.samples and *info_out (if non-NULL) the frame info.
 * Invalid frames return the parse status, write nothing, and do
 * not disturb synthesis state. FLIP_SBC_BAD_ARG on NULL decoder
 * or insufficient pcm capacity. pcm may be NULL with capacity 0
 * to decode-and-discard (state advances, nothing written). */
flip_sbc_status_t flip_sbc_decode_frame(flip_sbc_decoder_t *decoder,
                                        const uint8_t *frame,
                                        uint16_t len, int16_t *pcm,
                                        uint16_t pcm_cap_frames,
                                        uint16_t *frames_out,
                                        flip_sbc_info_t *info_out);

/* A2DP -> PCM sink: a flip_a2dp_frame_fn callback context that
 * decodes every delivered frame into a caller PCM buffer,
 * appending until it fills (further frames counted in
 * frames_dropped, not written). This is the integration seam a
 * proven transport would feed; today only tests drive it. */
typedef struct {
    flip_sbc_decoder_t *decoder;
    int16_t *pcm;            /* interleaved, caller-owned */
    uint16_t pcm_cap_frames; /* capacity in frames per channel */
    uint8_t channels;        /* set from the first decoded frame */
    uint16_t frames_written; /* PCM frames appended so far */
    uint32_t frames_decoded; /* SBC frames decoded into pcm */
    uint32_t frames_dropped; /* decoded nowhere: buffer full,
                                channel-count change, or rejected */
    flip_sbc_status_t last_status;
} flip_sbc_a2dp_sink_t;

void flip_sbc_a2dp_sink_init(flip_sbc_a2dp_sink_t *sink,
                             flip_sbc_decoder_t *decoder,
                             int16_t *pcm, uint16_t pcm_cap_frames);
void flip_sbc_a2dp_sink_cb(void *ctx, const flip_a2dp_frame_t *frame);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_SBC_DECODE_H */
