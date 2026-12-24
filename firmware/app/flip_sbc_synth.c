/*
 * flip_sbc_synth.c — experimental polyphase analysis/synthesis
 * filterbank (see flip_sbc_synth.h for scope: FLIPSIDE-derived
 * coefficients, NOT the SBC specification prototype, spec
 * exactness UNVERIFIED).
 *
 * Derivation (original; standard cosine-modulated filterbank
 * algebra, worked out for this prototype, not transcribed):
 *
 *   Prototype p[n] = M*h[n], n = 0..20M-1, h the Kaiser-windowed
 *   low-pass from tools/gen_sbc_tables.py, centre c = 10M - 1/2.
 *   With e_k = (-1)^k and phi_k = e_k*pi/4, the direct forms are
 *
 *     analysis:  s_k[t] = sum_n (2/M) p[n]
 *                  cos((2k+1)pi/(2M) (n-c) + phi_k) x[tM-n]
 *     synthesis: y[tM+m] = -2 sum_k sum_j p[jM+m]
 *                  cos((2k+1)pi/(2M) (jM+m-c) - phi_k) s_k[t-j]
 *
 *   (the -2 and 2/M are the pair of scale factors that makes the
 *   cascade unity-gain at delay 20M-1; verified numerically in
 *   the generator's sweep and by the roundtrip tests).
 *
 *   Polyphase form: write n = jM + m and
 *   theta(k,m) = (2k+1)pi(m+1/2)/(2M). The angle collapses to
 *   (2k+1)pi*j/2 + theta(k,m) + pi (+/- phi_k), and the j parity
 *   turns the cosine into +/-cos or -/+e_k*sin of theta +/- phi_k.
 *   Expanding cos/sin(theta +/- e_k pi/4) over sqrt(2) gives, for
 *   synthesis, with U[m] = sum_k s_k cos(theta(k,m)) and
 *   V[m] = sum_k e_k s_k sin(theta(k,m)):
 *
 *     C[m] = (U[m] + V[m]) / sqrt(2)
 *     D[m] = (V[m] - U[m]) / sqrt(2)
 *     y[tM+m] = -2 sum_j p[jM+m] T_j[m],
 *       T_j = (-1)^(j/2) C_{t-j}[m]        (j even)
 *             -(-1)^((j-1)/2) D_{t-j}[m]   (j odd)
 *
 *   and symmetrically for analysis, with windowed input
 *   w[j][m] = (2/(M sqrt(2))) p[jM+m] x[(t-j)M-m] accumulated
 *   into P[m]/Q[m] with the sign pattern in the code below, then
 *   s_k = sum_m P[m] cos(theta(k,m)) + e_k Q[m] sin(theta(k,m)).
 *
 *   Cost per block and channel: matrixing 2*M*M MAC plus
 *   windowing 20*M MAC = 288 MAC at M=8, i.e. 36 MAC/output
 *   sample. State: 20 blocks of C/D history (synthesis) or a
 *   20M-sample delay line (analysis). Fixed point throughout;
 *   int64 accumulators where the Q15 tables meet int32 subband
 *   samples. Cycle cost on pi32v2 is UNVERIFIED (not measured).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_sbc_synth.h"
#include "flip_sbc_tables.h"
#include <stddef.h>
#include <string.h>

#define SUBBAND_CLAMP (1 << 20)

/* Round-to-nearest arithmetic shift for possibly negative v. */
static int64_t round_shift_i64(int64_t v, unsigned shift)
{
    int64_t half = (int64_t)1 << (shift - 1u);
    if (v >= 0)
        return (v + half) >> shift;
    return -((-v + half) >> shift);
}

static const int16_t *proto_table(uint8_t subbands)
{
    return subbands == 4 ? flip_sbc_proto4_q15 : flip_sbc_proto8_q15;
}
static const int16_t *cos_table(uint8_t subbands)
{
    return subbands == 4 ? flip_sbc_cos4_q15 : flip_sbc_cos8_q15;
}
static const int16_t *sin_table(uint8_t subbands)
{
    return subbands == 4 ? flip_sbc_sin4_q15 : flip_sbc_sin8_q15;
}

bool flip_sbc_synth_init(flip_sbc_synth_t *synth, uint8_t subbands)
{
    if (!synth)
        return false;
    memset(synth, 0, sizeof(*synth));
    if (subbands != 4 && subbands != 8)
        return false;
    synth->subbands = subbands;
    return true;
}

void flip_sbc_synth_block(flip_sbc_synth_t *synth,
                          const int32_t *subband, int16_t *pcm_out)
{
    if (!synth || !subband || !pcm_out || synth->subbands == 0)
        return;
    const uint8_t m_count = synth->subbands;
    const int16_t *proto = proto_table(m_count);
    const int16_t *cos_t = cos_table(m_count);
    const int16_t *sin_t = sin_table(m_count);

    int32_t s[FLIP_SBC_SYNTH_MAX_SUBBANDS];
    for (uint8_t k = 0; k < m_count; k++) {
        int32_t v = subband[k];
        if (v > SUBBAND_CLAMP)
            v = SUBBAND_CLAMP;
        else if (v < -SUBBAND_CLAMP)
            v = -SUBBAND_CLAMP;
        s[k] = v;
    }

    /* Matrixing: U/V in Q15-table scale, then C/D stored at
     * subband-sample scale: C = (U+V)/(sqrt(2)*32768), computed
     * as ((U+V)*181) >> 23 (181/2^23 = 1/(sqrt(2)*32768) to
     * 5 significant figures; the residual gain error is ~1e-5,
     * far under the filterbank's own reconstruction error). */
    synth->pos = (uint8_t)((synth->pos + 1u)
                           % FLIP_SBC_SYNTH_HISTORY_BLOCKS);
    for (uint8_t m = 0; m < m_count; m++) {
        int64_t u = 0;
        int64_t v = 0;
        for (uint8_t k = 0; k < m_count; k++) {
            u += (int64_t)s[k] * cos_t[k * m_count + m];
            int64_t term = (int64_t)s[k] * sin_t[k * m_count + m];
            v += (k & 1u) ? -term : term;
        }
        synth->hist_c[synth->pos][m] =
            (int32_t)round_shift_i64((u + v) * 181, 23);
        synth->hist_d[synth->pos][m] =
            (int32_t)round_shift_i64((v - u) * 181, 23);
    }

    /* Windowing against the 20-block history. */
    for (uint8_t m = 0; m < m_count; m++) {
        int64_t acc = 0;
        for (uint8_t j = 0; j < FLIP_SBC_SYNTH_HISTORY_BLOCKS; j++) {
            uint8_t slot = (uint8_t)(
                (synth->pos + FLIP_SBC_SYNTH_HISTORY_BLOCKS - j)
                % FLIP_SBC_SYNTH_HISTORY_BLOCKS);
            int32_t t;
            if ((j & 1u) == 0) {
                t = synth->hist_c[slot][m];
                if ((j >> 1) & 1u)
                    t = -t;
            } else {
                t = -synth->hist_d[slot][m];
                if (((j - 1u) >> 1) & 1u)
                    t = -t;
            }
            acc += (int64_t)proto[j * m_count + m] * t;
        }
        /* y = -2 * acc / 32768 = -acc / 16384. */
        int64_t y = -round_shift_i64(acc, 14);
        if (y > 32767)
            y = 32767;
        else if (y < -32768)
            y = -32768;
        pcm_out[m] = (int16_t)y;
    }
}

bool flip_sbc_analysis_init(flip_sbc_analysis_t *analysis,
                            uint8_t subbands)
{
    if (!analysis)
        return false;
    memset(analysis, 0, sizeof(*analysis));
    if (subbands != 4 && subbands != 8)
        return false;
    analysis->subbands = subbands;
    return true;
}

void flip_sbc_analysis_block(flip_sbc_analysis_t *analysis,
                             const int16_t *pcm, int32_t *subband_out)
{
    if (!analysis || !pcm || !subband_out || analysis->subbands == 0)
        return;
    const uint8_t m_count = analysis->subbands;
    const int16_t *proto = proto_table(m_count);
    const int16_t *cos_t = cos_table(m_count);
    const int16_t *sin_t = sin_table(m_count);

    for (uint8_t i = 0; i < m_count; i++) {
        analysis->pos = (uint16_t)((analysis->pos + 1u)
                                   % FLIP_SBC_SYNTH_DELAY_SAMPLES);
        analysis->delay[analysis->pos] = pcm[i];
    }
    /* Reference sample x[tM] is pcm[0], stored M-1 slots back;
     * x[(t-j)M-m] is a further j*M+m slots back. */
    const uint16_t ref = (uint16_t)(
        (analysis->pos + FLIP_SBC_SYNTH_DELAY_SAMPLES - (m_count - 1u))
        % FLIP_SBC_SYNTH_DELAY_SAMPLES);

    /* Windowed accumulation into P/Q (Q15-prototype scale; the
     * 2/(M sqrt(2)) factor is applied once at the end). Sign
     * pattern from the derivation in the file header:
     *   j even: P -= (-1)^(j/2) w,  Q += (-1)^(j/2) w
     *   j odd:  P += (-1)^((j-1)/2) w, Q += (-1)^((j-1)/2) w
     * with w = p[jM+m] * x[(t-j)M-m] here (scale deferred). */
    int64_t p_acc[FLIP_SBC_SYNTH_MAX_SUBBANDS] = {0};
    int64_t q_acc[FLIP_SBC_SYNTH_MAX_SUBBANDS] = {0};
    for (uint8_t j = 0; j < FLIP_SBC_SYNTH_HISTORY_BLOCKS; j++) {
        for (uint8_t m = 0; m < m_count; m++) {
            uint16_t back = (uint16_t)(j * m_count + m);
            uint16_t slot = (uint16_t)(
                (ref + FLIP_SBC_SYNTH_DELAY_SAMPLES - back)
                % FLIP_SBC_SYNTH_DELAY_SAMPLES);
            int64_t w = (int64_t)proto[j * m_count + m]
                        * analysis->delay[slot];
            bool negate = ((j >> 1) & 1u) != 0;
            if ((j & 1u) == 0) {
                p_acc[m] += negate ? w : -w;
                q_acc[m] += negate ? -w : w;
            } else {
                p_acc[m] += negate ? -w : w;
                q_acc[m] += negate ? -w : w;
            }
        }
    }

    /* s_k = (2/(M sqrt(2))) * sum_m (P cos + e_k Q sin) / 32768^2.
     * Folded constant: ((acc >> 8) * K) >> 32 with
     * K = round(2/(M sqrt(2)) * 1024) = 181 (M=8) / 362 (M=4). */
    const int64_t gain_k = (m_count == 8) ? 181 : 362;
    for (uint8_t k = 0; k < m_count; k++) {
        int64_t acc = 0;
        for (uint8_t m = 0; m < m_count; m++) {
            acc += p_acc[m] * cos_t[k * m_count + m];
            int64_t term = q_acc[m] * sin_t[k * m_count + m];
            acc += (k & 1u) ? -term : term;
        }
        subband_out[k] =
            (int32_t)round_shift_i64(round_shift_i64(acc, 8) * gain_k,
                                     32);
    }
}
