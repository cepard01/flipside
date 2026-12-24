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
#ifdef __cplusplus
extern "C" {
#endif

/* Module IDs (stable). Slot graph order references these. */
enum {
    FLIP_MOD_GATE = 0, FLIP_MOD_COMP, FLIP_MOD_DRIVE, FLIP_MOD_TONE,
    FLIP_MOD_EQ, FLIP_MOD_CAB, FLIP_MOD_MOD, FLIP_MOD_DELAY,
    FLIP_MOD_REVERB, FLIP_MOD_MASTER, FLIP_MOD_COUNT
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

/* In-RAM preset: side A params + 4 scene snapshots (full param sets;
 * switching scenes preserves delay/reverb tails by design). Side B is
 * reserved in the schema for morph; it is data, not a feature yet. */
typedef struct {
    char name[FLIP_PRESET_NAME_LEN];
    flip_fx_params_t fx;
    flip_fx_params_t fx_b;
    flip_fx_params_t scenes[FLIP_SCENE_COUNT];
    uint8_t scene_enabled[FLIP_SCENE_COUNT];
} flip_preset_data_t;

/* Serialized size is fixed (768 B) for every schema version so
 * bank geometry never changes. v3 is a compact fixed layout
 * (all params incl. AMP/MOD/CAB); v2 (25 PIDs) and v1 records
 * still load and migrate with CAB=2X12 defaults. Old firmware
 * rejects newer versions by version number. The 20-amp /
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
