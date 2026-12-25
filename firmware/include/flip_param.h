#ifndef FLIP_PARAM_H
#define FLIP_PARAM_H
/*
 * flip_param.h — Module/parameter system (base architecture).
 * Stable IDs are forever: never reuse or renumber, only append. Every
 * parameter carries metadata (range, curve, smoothing, default MIDI CC,
 * morphability) so UI, editor protocol, MIDI learn and morph all read
 * one source of truth instead of hard-coding knobs.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_fx.h"
#include "flip_morph.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Module IDs (stable). Slot graph order references these. */
enum {
    FLIP_MOD_GATE = 0, FLIP_MOD_COMP, FLIP_MOD_DRIVE, FLIP_MOD_TONE,
    FLIP_MOD_EQ, FLIP_MOD_CAB, FLIP_MOD_MOD, FLIP_MOD_DELAY,
    FLIP_MOD_REVERB, FLIP_MOD_MASTER,
    FLIP_MOD_PITCH, /* appended: harmonizer (flip_pitch.h) */
    FLIP_MOD_AUTO,  /* appended: automation (flip_auto.h) */
    FLIP_MOD_SPLIT, /* appended: parallel split A/B lite */
    FLIP_MOD_COUNT
};

/* Parameter IDs (stable, append-only). */
enum {
    FLIP_PID_INPUT_GAIN = 0, FLIP_PID_GATE, FLIP_PID_COMP, FLIP_PID_DRIVE,
    FLIP_PID_DRIVE_MODEL, FLIP_PID_BASS, FLIP_PID_MID, FLIP_PID_TREBLE,
    FLIP_PID_EQ_LOW, FLIP_PID_EQ_MID, FLIP_PID_EQ_HIGH, FLIP_PID_DELAY_MS,
    FLIP_PID_DELAY_FB, FLIP_PID_DELAY_MIX, FLIP_PID_REVERB_MIX,
    FLIP_PID_REVERB_DECAY, FLIP_PID_MASTER, FLIP_PID_OUTPUT_PROFILE,
    FLIP_PID_DELAY_MODEL, FLIP_PID_REVERB_MODEL,
    FLIP_PID_AMP_MODEL, FLIP_PID_MOD_MODEL, FLIP_PID_MOD_RATE,
    FLIP_PID_MOD_DEPTH, FLIP_PID_MOD_MIX, FLIP_PID_CAB_MODEL,
    /* Appended pitch/harmonizer PIDs (26..30). They are NOT in
     * the schema-v3 compact param set (that layout is frozen at
     * 26 PIDs); they persist in the "PH" record extension
     * below, so old records load with pitch defaults and old
     * firmware loads new records ignoring the extension. */
    FLIP_PID_PITCH_ON, FLIP_PID_PITCH_MODE, FLIP_PID_PITCH_MIX,
    FLIP_PID_PITCH_KEY, FLIP_PID_PITCH_SCALE,
    /* Appended automation PIDs (31..42), same extension rules
     * as pitch: persisted in the "AU" record extension below,
     * never in the frozen compact set. env_depth is signed
     * (-100..100) at the PID layer, stored +100 in the
     * params struct / record byte. Targets hold a PID number
     * (morphable params only; sanitize on load/apply). */
    FLIP_PID_AUTO_LFO_ON, FLIP_PID_AUTO_LFO_SHAPE,
    FLIP_PID_AUTO_LFO_RATE, FLIP_PID_AUTO_LFO_SYNC,
    FLIP_PID_AUTO_LFO_DEPTH, FLIP_PID_AUTO_LFO_TARGET,
    FLIP_PID_AUTO_ENV_ON, FLIP_PID_AUTO_ENV_DEPTH,
    FLIP_PID_AUTO_ENV_TARGET, FLIP_PID_AUTO_ENV_ATTACK,
    FLIP_PID_AUTO_ENV_RELEASE, FLIP_PID_AUTO_ENV_SENS,
    /* Appended whammy/retune PIDs (43..44), persisted in the
     * "PW" record extension at offset 400 (6 x [bend,
     * retune+12]); absent = bend 0, retune -2. */
    FLIP_PID_PITCH_BEND, FLIP_PID_PITCH_RETUNE,
    /* Appended parallel-split PIDs (45..50), persisted in
     * the "SP" record extension at offset 416 (6 x 6 bytes);
     * absent = split off. */
    FLIP_PID_SPLIT_MODE, FLIP_PID_SPLIT_MIX,
    FLIP_PID_SPLIT_DRIVE_MODEL, FLIP_PID_SPLIT_DRIVE,
    FLIP_PID_SPLIT_AMP_MODEL, FLIP_PID_SPLIT_CAB_MODEL,
    /* Appended split duplicate-block PIDs (51..61, split/16),
     * persisted in the "S2" record extension at offset 456
     * (6 x 11 bytes); absent = all extras off. */
    FLIP_PID_SPLIT_GATE_ON, FLIP_PID_SPLIT_GATE,
    FLIP_PID_SPLIT_COMP_ON, FLIP_PID_SPLIT_COMP,
    FLIP_PID_SPLIT_DRIVE2_ON, FLIP_PID_SPLIT_DRIVE2_MODEL,
    FLIP_PID_SPLIT_DRIVE2, FLIP_PID_SPLIT_EQ_MID,
    FLIP_PID_SPLIT_MOD_MODEL, FLIP_PID_SPLIT_MOD_RATE,
    FLIP_PID_SPLIT_MOD_DEPTH,
    FLIP_PID_COUNT
};

enum { FLIP_CURVE_LINEAR = 0, FLIP_CURVE_LOG, FLIP_CURVE_EXP, FLIP_CURVE_STEP };

typedef struct {
    uint16_t id;
    uint8_t  module;
    const char *name;        /* stable ASCII identifier */
    int32_t  min, max, def;
    uint8_t  curve;
    uint16_t smoothing_ms;   /* 0 = instant (discrete params) */
    uint8_t  midi_cc;        /* default CC, 0xFF = unmapped */
    bool     morphable;      /* continuous morph may interpolate it */
} flip_param_meta_t;

const flip_param_meta_t *flip_param_meta(uint16_t id); /* NULL if unknown */
uint16_t flip_param_count(void);
/* Get/set by stable ID with clamping. Return 0 ok, -1 unknown ID/NULL. */
int flip_param_get(const flip_fx_params_t *p, uint16_t id, int32_t *out);
int flip_param_set(flip_fx_params_t *p, uint16_t id, int32_t value);
/* MIDI CC 0..127 -> parameter value through its curve. */
int32_t flip_param_from_cc(const flip_param_meta_t *m, uint8_t cc);

/* ---- Preset schema (versioned serialization) ---- */
#define FLIP_PRESET_SCHEMA_VERSION 3
#define FLIP_PRESET_NAME_LEN 16
#define FLIP_SCENE_COUNT 4

/* In-RAM preset: side A params + morph side B (fx_b) + 4 scene
 * snapshots (full param sets; switching scenes preserves
 * delay/reverb tails by design). Morph interpolates the active
 * scene (side A) toward fx_b; see docs/morph.md. */
typedef struct {
    char name[FLIP_PRESET_NAME_LEN];
    flip_fx_params_t fx;
    flip_fx_params_t fx_b;
    flip_fx_params_t scenes[FLIP_SCENE_COUNT];
    uint8_t scene_enabled[FLIP_SCENE_COUNT];
    /* Per-block morph mask/amount + scene morph targets
     * (block 3). All-zero = unset, serializes as default. */
    flip_morph_config_t morph;
} flip_preset_data_t;

/* Serialized size is fixed (768 B) for every schema version so
 * bank geometry never changes. v3 is a compact fixed layout
 * (all params incl. AMP/MOD/CAB); v2 (25 PIDs) and v1 records
 * still load and migrate with CAB=2X12 defaults. Old firmware
 * rejects newer versions by version number. The per-block
 * morph config (block 3) lives in a magic-tagged extension in
 * the record padding at offset 256 ("MB" v1: mask u16 LE,
 * amount[9], scene_target_pct[4], scene_target_enabled),
 * inside the CRC span: records without it (every pre-block-3
 * record) migrate to the default config, and older firmware
 * loads the preset ignoring the extension (its next save drops
 * it, preset intact) instead of rejecting the whole record.
 * The pitch/harmonizer config (PIDs 26..30 for all 6 param
 * sets) lives in a second magic-tagged extension at offset
 * 288 ("PH" v1: 6 x [on, mode, mix, key, scale] in fx, fx_b,
 * scene A-D order), same rules: absent = defaults (off, OCT
 * UP, mix 50, C major), unknown version = defaults, values
 * clamped on load, older firmware ignores it.
 * The automation config (PIDs 31..42 for all 6 param sets)
 * lives in a third magic-tagged extension at offset 324
 * ("AU" v1: 6 x 12 bytes in PID order, env_depth stored
 * +100), same rules: absent = defaults (both sources off),
 * unknown version = defaults, values clamped/sanitized on
 * load, older firmware ignores it.
 * The 20-amp /
 * 20-cab+IR expansion needs no schema bump: amp_model and
 * cab_model are the same u8 fields with wider value ranges
 * (IDs append-only), and older firmware clamps unknown model
 * IDs to its last model on load instead of failing. */
#define FLIP_PRESET_SERIAL_SIZE 768 /* 6 param sets x 104 B + header + CRC */
/* Serialize with magic/version/CRC32. Returns bytes written or -1. */
int flip_preset_serialize(const flip_preset_data_t *preset,
                          uint8_t *out, uint32_t out_cap);
/* Parse + validate (magic, version, CRC, field ranges). Older schema
 * versions migrate forward; newer-than-known is rejected, never guessed.
 * Returns 0 ok, -1 invalid/corrupt, -2 unsupported version. */
int flip_preset_deserialize(flip_preset_data_t *preset,
                            const uint8_t *in, uint32_t len);
uint32_t flip_crc32(const uint8_t *data, uint32_t len);
#ifdef __cplusplus
}
#endif
#endif
