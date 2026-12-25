#ifndef FLIP_NAM_H
#define FLIP_NAM_H

/*
 * flip_nam.h — NAM A2-Lite dedicated mode (original fixed-point
 * implementation; docs/nam-a2lite.md).
 *
 * Topology (public A2-Lite shape, format facts only — no NAM
 * code or weights are copied): 23 dilated-conv layers, 3
 * channels, kernels 6x7 + 15,15 + 6x7, dilations
 * 1,3,7,17,41,101,239 per 7-stack and 1,13 degridding,
 * LeakyReLU ~0.01, per-layer mixin from the raw input, residual
 * 1x1, head conv 3->1 k=16 times head_scale. 1,871 weights,
 * 1,731 MAC/sample, receptive field 6,347 samples.
 *
 * Dedicated means dedicated: while enabled the app bypasses the
 * whole FX chain, morph and the looper. The activation history
 * (6,354 samples x 3 ch int16 = 37.2 KiB) overlays the looper
 * buffer (flip_looper_arena_claim), because POOL headroom alone
 * (~19 KiB) cannot hold it; entering NAM clears any loop and
 * the looper stays disabled until NAM is switched off. Weights
 * (3.7 KiB int16) are resident in POOL so a loaded model
 * survives looper use; only the history is arena state.
 *
 * Compact binary ("FNM1", produced by the editor or
 * tools/nam_convert.py from a .nam JSON subset):
 *   0   magic "FNM1"
 *   4   version u8 = 1
 *   5   flags u8 (bit0: synthetic test model)
 *   6   sample_rate u32 LE (model rate, normally 48000)
 *   10  weight_count u16 LE = 1871
 *   12  input_gain_pct u16 LE (10..400, default 100)
 *   14  output_gain_pct u16 LE (10..400, loudness-derived)
 *   16  name[24] (UTF-8, NUL padded)
 *   40  exponents int8[72] (per-group weight scale, below)
 *   112 reserved[20] zero
 *   132 crc32 u32 LE over bytes [0..132) + weight bytes
 *   136 weights int16 LE[1871] in .nam stream order:
 *       rechannel[3]; per layer conv[oc][ic][tap], conv_bias[3],
 *       mixin[3], one[oc][ic], one_bias[3]; head[ic][tap],
 *       head_bias, head_scale.
 * Total FLIP_NAM_BINARY_SIZE = 3878 bytes.
 *
 * Quantization: activations are Q11 int16 clamped to +-8.0.
 * Each weight group (rechannel, per-layer conv/mixin/1x1, head,
 * head_scale = 72 groups) is normalized by its exponent e:
 * value = q / 2048 * 2^e, with |q| <= 4095 (<= 2047 for the
 * two k=15 conv groups, which keeps every int32 accumulator
 * provably in range — see flip_nam.c). Biases are plain Q11
 * int16 (+-16.0). The device runs at 44,118 Hz with no
 * resampler, so a 48 kHz model plays ~8% slow (time constants
 * shift); the status reports the model rate honestly.
 *
 * License: GPL-3.0-only (see LICENSE)
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_NAM_LAYERS 23
#define FLIP_NAM_CHANNELS 3
#define FLIP_NAM_WEIGHTS 1871
#define FLIP_NAM_GROUPS 72
#define FLIP_NAM_BINARY_HEADER 136u
#define FLIP_NAM_BINARY_SIZE \
    (FLIP_NAM_BINARY_HEADER + 2u * FLIP_NAM_WEIGHTS)
#define FLIP_NAM_NAME_LEN 24
#define FLIP_NAM_GAIN_MIN_PCT 10u
#define FLIP_NAM_GAIN_MAX_PCT 400u

typedef struct {
    bool loaded;          /* a model is resident in RAM */
    bool dedicated;       /* dedicated mode sounding now */
    bool inchain;         /* in-chain lite mode sounding now */
    bool synthetic;       /* built-in/generated test model */
    bool persisted;       /* app set: stored in the bank */
    uint32_t sample_rate; /* model rate (0 = no model) */
    uint16_t input_gain_pct;
    uint16_t output_gain_pct;
    uint16_t peak_in;     /* Q15 magnitude since last decay */
    uint16_t peak_out;
    uint32_t samples;     /* samples processed while dedicated */
    char name[FLIP_NAM_NAME_LEN + 1];
} flip_nam_status_t;

/* Theoretical MACs per sample for the fixed topology. */
uint32_t flip_nam_macs_per_sample(void);
/* Activation-history bytes claimed from the looper arena. */
uint32_t flip_nam_arena_bytes(void);

void flip_nam_init(void);
const flip_nam_status_t *flip_nam_status(void);
void flip_nam_set_persisted(bool persisted);
void flip_nam_decay_peaks(void);

/* Validate an FNM1 binary (magic/version/count/exponents/CRC).
 * 0 ok, -1 invalid. Pure: touches no state. */
int flip_nam_validate_binary(const uint8_t *buf, uint32_t len);
/* Load (transpose weights into RAM). Dedicated mode is switched
 * off first; the caller re-enables explicitly. 0 ok, -1 invalid
 * (previous model kept). */
int flip_nam_load_binary(const uint8_t *buf, uint32_t len);
/* Built-in synthetic test model (deterministic, original
 * weights; same recipe as tools/nam_convert.py --synthetic).
 * Loads RAM-only; persisted flag cleared. */
int flip_nam_load_synthetic(void);
/* Drop the resident model and switch dedicated off. */
void flip_nam_clear(void);

/* Dedicated on/off. Enabling claims + zeroes the looper arena
 * (any loop is lost) and requires a loaded model. Disabling
 * releases the arena back to the looper. 0 ok, -1 no model. */
int flip_nam_set_dedicated(bool on);
bool flip_nam_dedicated(void);
/* In-chain lite: NAM replaces DRIVE+AMP in the FX chain
 * (gate/comp before it in slot order is NOT applied to the
 * NAM input -- the app feeds NAM first, then the chain with
 * drive/amp/split skipped; MOD/CAB/DELAY/REVERB tails run).
 * Same arena claim as dedicated (looper disabled). CPU:
 * NAM 1731 MAC/sample + tails; full stereo MOD + 256-tap IR
 * + delay + reverb together exceed the estimated budget
 * (~113-136%), so in-chain is a lite mode, not 15 captures
 * in a 16-block chain (6 stored / 1 active library lives in
 * the app layer, flip_app.h; proof in docs/nam-a2lite.md).
 * Mutually exclusive with dedicated. */
int flip_nam_set_inchain(bool on);
bool flip_nam_inchain(void);

/* Runtime trims (percent, clamped 10..400). Not persisted by
 * themselves; the binary header carries the upload defaults. */
void flip_nam_set_gains(uint16_t input_pct, uint16_t output_pct);

/* Upload staging in the arena tail (offset 64 KiB, clear of the
 * history area): stage_begin switches dedicated off and claims
 * the arena, so staging never races the audio path. The app
 * validates + persists from the staged bytes, then calls
 * flip_nam_load_binary on them and flip_nam_stage_end. */
void flip_nam_stage_begin(void);
int flip_nam_stage_write(uint32_t offset, const uint8_t *data,
                         uint32_t len);
const uint8_t *flip_nam_stage_data(uint32_t *len_out);
void flip_nam_stage_end(void);

/* Audio: mono model, stereo in/out (input averaged, output
 * duplicated). Passthrough copy when not dedicated. ISR-safe:
 * no division, no libm, bounded loops. */
void flip_nam_process(const int16_t *in_l, const int16_t *in_r,
                      int16_t *out_l, int16_t *out_r,
                      uint32_t nframes);

uint32_t flip_nam_crc32(const uint8_t *data, uint32_t len);

#ifdef __cplusplus
}
#endif
#endif /* FLIP_NAM_H */
