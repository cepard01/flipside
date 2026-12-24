#ifndef FLIP_SBC_SYNTH_H
#define FLIP_SBC_SYNTH_H
/*
 * flip_sbc_synth.h — experimental polyphase analysis/synthesis
 * filterbank with SBC's shape (4 or 8 subbands, one block of M
 * subband samples <-> M PCM samples), FLIPSIDE's own coefficients.
 *
 * What this is: a pseudo-QMF cosine-modulated filterbank whose
 * prototype is derived mathematically in tools/gen_sbc_tables.py
 * (Kaiser-windowed ideal low-pass, length 20*M, cutoff
 * 1.1*pi/(2*M), beta=8; parameters chosen by a reconstruction-SNR
 * sweep of that derivation). Analysis and synthesis are a matched
 * pair: float reconstruction measured ~64 dB SNR (M=8) / ~58 dB
 * (M=4) on white noise at delay 20*M-1 samples, and the fixed
 * point code here is pinned by roundtrip tests
 * (tests/flip_sbc_decode_test.c). The polyphase form is the
 * standard one for this filterbank family: per block a cosine/
 * sine matrixing step over the subbands, then windowing against
 * a 20-block history (~36 MAC/output sample/channel, derived in
 * flip_sbc_synth.c).
 *
 * HONEST SCOPE / UNVERIFIED: these are NOT the SBC specification
 * prototype coefficients, which are not in this repo from a
 * legitimate source (docs/sbc-decoder-research.md). Nothing here
 * is spec-exact, and subband samples produced by a real SBC
 * encoder will not reconstruct to reference PCM through this
 * synthesis bank. It exists so the decoder pipeline after the
 * unpack stage (allocation, dequantisation, joint stereo,
 * synthesis state, A2DP->PCM plumbing) can be built and proven
 * self-consistent now, with the coefficient tables and matrixing
 * conventions isolated in one generated header + one .c file to
 * swap when Appendix B material is legitimately obtained. Do not
 * describe output of this module as SBC decoding.
 *
 * Scaling: PCM is int16. Subband samples are int32 in the same
 * numeric scale as PCM (a full-scale sine concentrated in one
 * subband gives subband samples of roughly full-scale magnitude);
 * synthesis clamps its input to +/-(1<<20) and its output to
 * int16. State is caller-owned, no heap, reset on stream start
 * and on any subband-count change.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_SBC_SYNTH_MAX_SUBBANDS 8u
/* Prototype length is 20*M taps; synthesis keeps 20 blocks of
 * matrixed history, analysis a 20*M-sample PCM delay line. */
#define FLIP_SBC_SYNTH_HISTORY_BLOCKS 20u
#define FLIP_SBC_SYNTH_DELAY_SAMPLES 192u /* >= 20*8 + 8 */

typedef struct {
    uint8_t subbands; /* 4 or 8; 0 = not initialised */
    uint8_t pos;      /* ring slot of the newest history block */
    /* Matrixed history, [block][m]; see flip_sbc_synth.c for the
     * C/D definitions. 2*20*8 int32 = 1280 bytes per channel. */
    int32_t hist_c[FLIP_SBC_SYNTH_HISTORY_BLOCKS]
                  [FLIP_SBC_SYNTH_MAX_SUBBANDS];
    int32_t hist_d[FLIP_SBC_SYNTH_HISTORY_BLOCKS]
                  [FLIP_SBC_SYNTH_MAX_SUBBANDS];
} flip_sbc_synth_t;

/* (Re)initialise for 4 or 8 subbands and clear all history.
 * Returns false (state zeroed) for any other subband count. */
bool flip_sbc_synth_init(flip_sbc_synth_t *synth, uint8_t subbands);

/* One block: subband[0..M) -> pcm_out[0..M). Entries at or beyond
 * M are ignored / not written. No-op if not initialised. */
void flip_sbc_synth_block(flip_sbc_synth_t *synth,
                          const int32_t *subband, int16_t *pcm_out);

typedef struct {
    uint8_t subbands; /* 4 or 8; 0 = not initialised */
    uint16_t pos;     /* ring slot of the newest PCM sample */
    int16_t delay[FLIP_SBC_SYNTH_DELAY_SAMPLES];
} flip_sbc_analysis_t;

bool flip_sbc_analysis_init(flip_sbc_analysis_t *analysis,
                            uint8_t subbands);

/* One block: pcm[0..M) -> subband_out[0..M). The block grid is
 * anchored at pcm[0] (the newest sample the analysis window
 * reaches is pcm[0]; pcm[1..M) is stored for later blocks), which
 * is what makes analysis->synthesis delay exactly 20*M-1 samples.
 * This is the encoder half used to generate roundtrip test
 * vectors; it is not a claim about any real SBC encoder. */
void flip_sbc_analysis_block(flip_sbc_analysis_t *analysis,
                             const int16_t *pcm, int32_t *subband_out);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_SBC_SYNTH_H */
