#ifndef FLIP_IR85_H
#define FLIP_IR85_H

/*
 * flip_ir85.h — Long cab IR, up to 85 ms (original DSP).
 *
 * Hybrid partitioned convolution, mono, fixed point:
 *   - head: first 128 taps by direct convolution, zero latency;
 *   - tail: taps 128..3749 by uniform partitioned overlap-save
 *     FFT convolution (partition P = 128, FFT N = 256, up to 29
 *     partitions). The tail block latency is exactly P samples,
 *     which the tail's own 128-sample tap offset absorbs, so the
 *     whole IR has ZERO added latency: tap k sounds k samples
 *     after the input sample that excited it (proven by the
 *     impulse tests in tests/flip_ir85_test.c).
 *
 * Why mono / why an arena: the chip POOL has ~160 B free after
 * split lite (docs/ultrarig-gap-map.md), so no long-IR state can
 * live there. All state (IR spectra, frequency-domain delay
 * line, FFT scratch, queues) lives in a caller-provided arena
 * of FLIP_IR85_ARENA_BYTES (63,440 B), sized to fit the looper
 * arena (132,354 B, flip_looper_arena_claim) with room to
 * spare. That makes long IR mutually exclusive with the looper
 * and with NAM, exactly like NAM dedicated mode already is.
 * The control struct itself is 16 B and there are no statics,
 * so the module adds no POOL/BSS of its own. Stereo would need
 * a second FDL + queues (~94 KiB total, still inside the
 * arena) at twice the CPU; it is NOT implemented or claimed
 * here (docs/ir85.md).
 *
 * CPU (worst case, 3750 taps): head 128 MAC/sample + tail
 * (2 x 1024 FFT butterflies + 29 x 129 complex spectral MACs)
 * per 128-sample block = 19,060 multiplies/block = 149/sample,
 * total ~277 multiplies/sample mono, vs 3750/sample for direct
 * mono (7500 stereo). The tail block is computed in the sample
 * call that completes an input block, so that one call spikes
 * (~19k multiplies) while the other 127 are head-only; see
 * docs/ir85.md for the spike budget and the spread-compute
 * alternative (+128 samples latency, not implemented).
 *
 * Scaling (proven against a float direct-convolution reference
 * in the tests): input Q21 is quantized to Q14 saturating at
 * +-2.0 (same as the cab history in flip_fx.c), taps are int16
 * Q15 gain-staged so sum|taps| <= 2.0 (same rule as
 * flip_fx_load_ir). FFTs scale >>1 per stage; tail spectra are
 * stored int32, spectral products accumulate in int64.
 * Measured error floor vs direct convolution is about
 * -96 dBFS with a harsh decaying-noise IR (docs/ir85.md).
 *
 * This module is standalone: it is compiled into the host and
 * cross builds and fully tested, but NOT yet wired into the
 * cab slot / editor protocol / UI. The exact integration
 * blockers (arena ownership arbitration vs looper/NAM,
 * persistence slots, upload protocol) are listed in
 * docs/ir85.md. Until then the shipping user IR stays the
 * 256-tap direct one in flip_fx.c.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_IR85_SAMPLE_RATE 44118u
/* 85 ms at 44,118 Hz = 3750.03 samples. */
#define FLIP_IR85_MAX_TAPS 3750u
#define FLIP_IR85_HEAD_TAPS 128u
#define FLIP_IR85_PARTITION 128u
#define FLIP_IR85_FFT_SIZE 256u
#define FLIP_IR85_BINS (FLIP_IR85_FFT_SIZE / 2u + 1u) /* 129 */
#define FLIP_IR85_MAX_PARTITIONS \
    ((FLIP_IR85_MAX_TAPS - FLIP_IR85_HEAD_TAPS + \
      FLIP_IR85_PARTITION - 1u) / FLIP_IR85_PARTITION) /* 29 */
/* Zero added latency by construction (head direct + tail
 * offset absorbs the partition latency). */
#define FLIP_IR85_LATENCY_SAMPLES 0u

/* Arena layout (bytes): IR spectra + FDL (int32 complex,
 * half spectrum), FFT scratch, head taps/history, prev/in
 * blocks (int16 Q14), tail output block (int32 Q21). */
#define FLIP_IR85_SPECTRA_BYTES \
    (FLIP_IR85_MAX_PARTITIONS * FLIP_IR85_BINS * 2u * 4u)
#define FLIP_IR85_ARENA_BYTES \
    (2u * FLIP_IR85_SPECTRA_BYTES + \
     FLIP_IR85_FFT_SIZE * 2u * 4u + \
     2u * FLIP_IR85_HEAD_TAPS * 2u + \
     2u * FLIP_IR85_PARTITION * 2u + \
     FLIP_IR85_PARTITION * 4u) /* 63,440 */

/* Worst-case multiplies per sample (mono, full 3750 taps):
 * head MACs + tail block multiplies amortized over a partition.
 * Tail block: 2 FFTs x 1024 butterflies x 2 mul + partitions x
 * bins x 4 mul (complex MAC). */
#define FLIP_IR85_TAIL_MULS_PER_BLOCK \
    (2u * (FLIP_IR85_FFT_SIZE / 2u) * 8u * 2u + \
     FLIP_IR85_MAX_PARTITIONS * FLIP_IR85_BINS * 4u) /* 19,060 */
#define FLIP_IR85_MULS_PER_SAMPLE \
    (FLIP_IR85_HEAD_TAPS + \
     (FLIP_IR85_TAIL_MULS_PER_BLOCK + FLIP_IR85_PARTITION - 1u) / \
         FLIP_IR85_PARTITION) /* 277 */

typedef struct {
    uint8_t *arena;       /* caller-owned, FLIP_IR85_ARENA_BYTES */
    uint16_t taps;        /* loaded IR length, 0 = none */
    uint8_t partitions;   /* tail partitions in use, 0..29 */
    uint8_t head_len;     /* direct head taps, 0..128 */
    uint8_t fdl_pos;      /* newest FDL slot */
    uint8_t head_pos;     /* head history ring write head */
    uint8_t in_pos;       /* samples collected in current block */
    uint8_t out_pos;      /* tail output queue read head */
    bool loaded;
} flip_ir85_t;

/* Bind state to an arena. arena must be 4-byte aligned and at
 * least FLIP_IR85_ARENA_BYTES; it is zeroed. The caller owns
 * the arena lifetime (on chip: the looper arena claim, which
 * excludes looper + NAM while long IR is active).
 * Returns 0 ok, -1 rejected (state untouched on reject). */
int flip_ir85_init(flip_ir85_t *st, uint8_t *arena, uint32_t cap);

/* Load an IR (int16 Q15 taps, 1..FLIP_IR85_MAX_TAPS). Validates
 * (non-NULL, non-silent) before touching the arena, so a
 * rejected load keeps the previous IR. Gain-stages so
 * sum|taps| <= 2.0, computes tail partition spectra and clears
 * all convolution state (history/FDL/queues), so the new IR
 * starts clean. Main-loop only (29 FFTs), never in the ISR.
 * Returns 0 ok, -1 rejected. */
int flip_ir85_load(flip_ir85_t *st, const int16_t *taps, uint32_t len);

/* Drop the IR: process() returns 0 until the next load. The
 * caller decides the fallback voicing, like flip_fx_clear_ir. */
void flip_ir85_clear(flip_ir85_t *st);
bool flip_ir85_active(const flip_ir85_t *st);
uint16_t flip_ir85_taps(const flip_ir85_t *st);
/* Arena bytes required (constant; partitions scale with length
 * but the arena is sized once for the maximum). */
uint32_t flip_ir85_arena_bytes(void);

/* Process one mono sample, Q21 in -> Q21 out, zero latency.
 * With no IR loaded returns 0. The call that completes a
 * 128-sample input block also computes the next tail block
 * (the documented spike); all other calls are head-only. */
int32_t flip_ir85_process(flip_ir85_t *st, int32_t x_q21);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_IR85_H */
