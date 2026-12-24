#ifndef FLIP_AUTO_H
#define FLIP_AUTO_H
/* Automation: assignable LFO + input-envelope modulation of
 * preset parameters (docs/automation.md). Per-preset config
 * (PIDs 31..42, "AU" record extension); the engine runs at
 * audio-block control rate in the app: it reads the morph-live
 * parameter set, offsets the assigned target parameters, and
 * the app pushes the modulated set into the DSP only when a
 * target value actually changed (quantized to parameter
 * units, so a slow LFO costs no coefficient recomputes).
 *
 * LFO: sine/triangle/square/saw/random(S&H), free rate
 * 0.05..12 Hz or tempo-synced divisions, bipolar depth
 * (depth 100 = +-50% of the target span around its base).
 * Envelope: input peak follower with attack/release/sens,
 * signed depth (negative ducks the target as you play
 * harder). Targets are any morphable (continuous) PID;
 * discrete/model params are refused by sanitize.
 * License: GPL-3.0-only. */
#include <stdint.h>
#include <stdbool.h>

enum {
    FLIP_AUTO_SINE = 0, FLIP_AUTO_TRI, FLIP_AUTO_SQUARE,
    FLIP_AUTO_SAW, FLIP_AUTO_RANDOM, FLIP_AUTO_SHAPE_COUNT
};
enum { /* LFO sync: cycles per beat in flip_auto.c */
    FLIP_AUTO_SYNC_OFF = 0, FLIP_AUTO_SYNC_2BAR, FLIP_AUTO_SYNC_1BAR,
    FLIP_AUTO_SYNC_HALF, FLIP_AUTO_SYNC_QUARTER,
    FLIP_AUTO_SYNC_EIGHTH, FLIP_AUTO_SYNC_SIXTEENTH,
    FLIP_AUTO_SYNC_COUNT
};

typedef struct {
    uint8_t lfo_on;
    uint8_t lfo_shape;   /* FLIP_AUTO_* shape */
    uint8_t lfo_rate;    /* 0..100 -> 0.05..12 Hz (free) */
    uint8_t lfo_sync;    /* FLIP_AUTO_SYNC_* */
    uint8_t lfo_depth;   /* 0..100 bipolar amount */
    uint8_t lfo_target;  /* assignable PID */
    uint8_t env_on;
    uint8_t env_depth;   /* stored 0..200, PID exposes -100..100 */
    uint8_t env_target;  /* assignable PID */
    uint8_t env_attack;  /* 0..100 -> ~1..200 ms */
    uint8_t env_release; /* 0..100 -> ~30..2000 ms */
    uint8_t env_sens;    /* 0..100 input sensitivity */
} flip_auto_params_t;

typedef struct {
    uint32_t phase;      /* LFO phase, turns Q32 */
    int32_t random_q15;  /* S&H value held for the cycle */
    uint32_t rng;
    int32_t env_q15;     /* envelope follower level 0..32767 */
    int32_t lfo_q15;     /* last LFO output -32767..32767 */
    int32_t env_norm_q15;/* last normalized envelope 0..32767 */
} flip_auto_state_t;

void flip_auto_init(flip_auto_state_t *st);
void flip_auto_params_default(flip_auto_params_t *p);
/* Clamp every field; invalid targets fall back to defaults
 * (LFO -> delay_mix, envelope -> drive). */
void flip_auto_sanitize(flip_auto_params_t *p);
bool flip_auto_target_valid(uint16_t pid);
/* Next/prev assignable PID (UI cycling), dir +1/-1. */
uint8_t flip_auto_target_step(uint8_t pid, int dir);
const char *flip_auto_shape_name(uint8_t shape);
const char *flip_auto_sync_name(uint8_t sync);
/* Free-running LFO rate for a rate value, milli-Hz. */
uint32_t flip_auto_rate_millihz(uint8_t rate);
/* Advance LFO + envelope by one audio block. in_peak is the
 * block input peak 0..32768; bpm is the app tempo for sync.
 * No-op (outputs decay to 0) when both sources are off. */
void flip_auto_advance(flip_auto_state_t *st,
                       const flip_auto_params_t *cfg,
                       int32_t in_peak, uint32_t nframes,
                       uint16_t bpm);
/* Parameter-unit offset a source applies to a target with the
 * given span (max-min): LFO bipolar +-depth/2 % of span,
 * envelope signed depth % of span at full envelope. */
int32_t flip_auto_lfo_offset(const flip_auto_state_t *st,
                             const flip_auto_params_t *cfg,
                             int32_t span);
int32_t flip_auto_env_offset(const flip_auto_state_t *st,
                             const flip_auto_params_t *cfg,
                             int32_t span);
/* True when either source can move a parameter. */
bool flip_auto_active(const flip_auto_params_t *cfg);
#endif
