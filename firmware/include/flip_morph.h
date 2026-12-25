#ifndef FLIP_MORPH_H
#define FLIP_MORPH_H
/*
 * flip_morph.h — A<->B morph engine (the FLIPSIDE differentiator).
 *
 * Every preset carries two timbres: side A is the active scene's
 * live parameter set, side B is the preset record's fx_b set.
 * Morph position is a permille 0..1000 (0 = pure A, 1000 = pure
 * B). Parameters whose flip_param metadata says morphable are
 * linearly interpolated; discrete parameters (models, output
 * profile), the block-enable mask, dither and the slot order
 * switch at the midpoint (>= 500 permille takes side B's value),
 * because there is no meaningful halfway amp model.
 *
 * The engine owns only position/mode state, never the sides: the
 * app interpolates its resident A/B into a separate live DSP
 * parameter set, so morphing can never destroy stored A or B.
 * Commanded position is smoothed in the audio path (one-pole,
 * ~25 ms) so knob/expression/CC steps do not zipper.
 *
 * Per-block morph (block 3): each of the 9 user blocks
 * (GATE COMP DRIVE AMP MOD CAB DLY REV MASTER; EQ params belong
 * to AMP, input gain/output profile/dither to MASTER) has a mask
 * bit and an amount 0..200%. A block's effective position is
 * permille * amount / 100 (clamped to 1000) when its mask bit is
 * set, else 0: a masked block stays on side A at every position,
 * amount 50 reaches halfway at full sweep, amount 200 reaches B
 * at half sweep. Discrete fields of a block flip to B when that
 * block's effective position reaches 500. The slot order flips
 * only when every reorderable block (GATE..CAB) is at >= 500, so
 * masking a block also pins the order. Scenes A-D may each carry
 * a morph target (percent + enable bit): selecting such a scene
 * ramps morph to its target instead of resetting to A; scenes
 * without a target keep the legacy reset. The config is preset
 * state (flip_preset_data_t.morph, docs/morph.md).
 *
 * Controls (wired in flip_app.c): SCENE-screen encoder,
 * expression pedal assigned to morph, dedicated MIDI CC
 * (default CC24; CC20-23 are the Chocolate Plus switches and
 * CC11 is the default expression CC, so 24 is free), footswitch
 * ramp-toggle / hold-to-ramp / auto actions, and the editor
 * protocol. Auto-morph is tempo-synced: one raised-cosine
 * A->B->A cycle per N bars (default 1 bar = 4 beats) at the
 * current metronome/MIDI-clock BPM.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_fx.h"
#ifdef __cplusplus
extern "C" {
#endif

enum {
    FLIP_MORPH_MANUAL = 0, /* position commanded directly */
    FLIP_MORPH_RAMP,       /* ramping to the opposite side */
    FLIP_MORPH_HOLD,       /* ramping while a switch is held */
    FLIP_MORPH_AUTO        /* tempo-synced A->B->A cycle */
};

#define FLIP_MORPH_CC_DEFAULT 24
#define FLIP_MORPH_RAMP_MS_DEFAULT 1500u
#define FLIP_MORPH_RAMP_MS_MIN 100u
#define FLIP_MORPH_RAMP_MS_MAX 10000u
#define FLIP_MORPH_AUTO_BARS_DEFAULT 1u
#define FLIP_MORPH_AUTO_BARS_MAX 8u

/* Morph blocks (stable IDs, append-only). Order matches the
 * CHAIN screen blocks plus MASTER. */
enum {
    FLIP_MORPH_BLOCK_GATE = 0, FLIP_MORPH_BLOCK_COMP,
    FLIP_MORPH_BLOCK_DRIVE, FLIP_MORPH_BLOCK_AMP,
    FLIP_MORPH_BLOCK_MOD, FLIP_MORPH_BLOCK_CAB,
    FLIP_MORPH_BLOCK_DLY, FLIP_MORPH_BLOCK_REV,
    FLIP_MORPH_BLOCK_MASTER, FLIP_MORPH_BLOCK_COUNT
};
#define FLIP_MORPH_BLOCK_MASK_ALL \
    ((uint16_t)((1u << FLIP_MORPH_BLOCK_COUNT) - 1u))
#define FLIP_MORPH_AMOUNT_MAX 200u /* percent; 100 = full sweep */
#define FLIP_MORPH_SCENE_COUNT 4

/* Per-preset morph configuration. The all-zero value means
 * "unset" (legacy memset construction) and serializes as the
 * default; an explicit all-masked config keeps amount[] = 100
 * so it never collides with the unset sentinel. */
typedef struct {
    uint16_t block_mask;   /* bit per FLIP_MORPH_BLOCK_* */
    uint8_t amount[FLIP_MORPH_BLOCK_COUNT]; /* 0..200 percent */
    uint8_t scene_target_pct[FLIP_MORPH_SCENE_COUNT]; /* 0..100 */
    uint8_t scene_target_enabled; /* bit per scene A-D */
} flip_morph_config_t;

void flip_morph_config_default(flip_morph_config_t *cfg);
/* Clamp mask/amount/target ranges in place. */
void flip_morph_config_sanitize(flip_morph_config_t *cfg);
bool flip_morph_config_is_unset(const flip_morph_config_t *cfg);
const char *flip_morph_block_name(uint8_t block); /* GATE..MASTER */

typedef struct {
    int32_t target_q16;   /* commanded position, 0..65536 */
    int32_t smooth_q16;   /* smoothed position actually heard */
    int32_t applied_q16;  /* last position the app applied */
    uint8_t mode;         /* FLIP_MORPH_* */
    bool    hold_active;  /* hold switch currently down */
    int8_t  ramp_dir;     /* +1 toward B, -1 toward A */
    int32_t ramp_end_q16; /* ramp destination (scene targets) */
    uint16_t ramp_ms;     /* full A->B ramp time */
    uint8_t auto_bars;    /* bars per A->B->A auto cycle */
    uint32_t auto_phase;  /* samples into the auto cycle */
    bool    auto_anchor;  /* auto_phase holds permille, convert once */
    /* Apply rate limit + cached fixed-point coefficients (the
     * audio path must not divide per block: advance() runs in
     * the ISR, and a morph apply redesigns DSP coefficients).
     * Coefficients recompute only when their key changes. */
    uint16_t apply_wait;    /* frames since the last apply */
    uint32_t smooth_nframes; /* key for smooth_k_q16 (0 = unset) */
    int32_t smooth_k_q16;   /* nframes/(nframes+1100) in Q16 */
    uint16_t ramp_key_ms;   /* key for ramp_step (with nframes) */
    uint32_t ramp_key_frames;
    int32_t ramp_step;      /* Q16 position step per block */
    uint32_t auto_cycle;    /* keyed by bpm/bars below */
    uint16_t auto_key_bpm;
    uint8_t auto_key_bars;
    int32_t auto_recip_q24; /* Q16_ONE<<24 / (cycle/2), Q24 */
} flip_morph_t;

void flip_morph_init(flip_morph_t *m);
/* Back to pure A, manual (preset/scene load). Keeps ramp/auto
 * settings, which are global, not per-preset. */
void flip_morph_reset(flip_morph_t *m);
/* Direct position command (encoder/expression/CC/editor).
 * Cancels ramp/hold/auto: the newest control wins. */
void flip_morph_set_permille(flip_morph_t *m, uint32_t permille);
uint32_t flip_morph_permille(const flip_morph_t *m);        /* heard */
uint32_t flip_morph_target_permille(const flip_morph_t *m); /* commanded */
/* Footswitch tap: ramp to the opposite side over ramp_ms;
 * tapping again mid-ramp reverses. */
void flip_morph_toggle_ramp(flip_morph_t *m);
/* Ramp to an arbitrary permille over ramp_ms scaled by the
 * distance (scene morph targets). Arriving returns to manual;
 * a direct position command cancels it like any ramp. */
void flip_morph_ramp_to(flip_morph_t *m, uint32_t permille);
/* Hold switch: press ramps toward the opposite side, release
 * stops where it is (the in-between tone is a feature). */
void flip_morph_hold(flip_morph_t *m, bool held);
/* Tempo-synced auto-morph on/off. Enabling anchors the cycle
 * at the current position heading toward B; disabling freezes
 * the position where it is. */
void flip_morph_set_auto(flip_morph_t *m, bool enabled);
void flip_morph_set_ramp_ms(flip_morph_t *m, uint32_t ms); /* clamped */
void flip_morph_set_auto_bars(flip_morph_t *m, uint32_t bars); /* clamped */
/* Advance by nframes of audio at the given tempo (BPM, clamped
 * 30..300; only auto mode reads it). Returns true when the
 * smoothed position moved enough (>= ~5 permille, an endpoint,
 * or across the discrete midpoint) that the app should
 * re-interpolate and re-apply DSP parameters. Applies are
 * rate-limited to one per 128 frames (~2.9 ms; endpoints and
 * the first apply bypass): re-applying on every 32-frame block
 * while smoothing starved the DMA halves (CC24 sweep measured
 * 42% starved), and 5 permille is below one integer step of
 * every 0..100 parameter, so nothing audible is quantized away.
 * Fixed-point throughout: no division per block (cached
 * coefficients), no int64 division anywhere in the path. */
bool flip_morph_advance(flip_morph_t *m, uint32_t nframes, uint16_t bpm);
/* Pure interpolation at a permille position (see header rules).
 * Endpoints are exact copies of A/B. */
void flip_morph_interpolate(const flip_fx_params_t *a,
                            const flip_fx_params_t *b,
                            uint32_t permille,
                            flip_fx_params_t *out);
/* Per-block interpolation under a morph config (NULL or unset
 * config = default: every block amount 100, identical to
 * flip_morph_interpolate). At permille 0 the result is exact A;
 * at 1000 masked / amount<100 blocks stay partway to B by
 * design. Pure and allocation-free: safe in the audio path. */
void flip_morph_interpolate_cfg(const flip_fx_params_t *a,
                                const flip_fx_params_t *b,
                                uint32_t permille,
                                const flip_morph_config_t *cfg,
                                flip_fx_params_t *out);
const char *flip_morph_mode_name(uint8_t mode); /* MAN/RAMP/HOLD/AUTO */

#ifdef __cplusplus
}
#endif
#endif
