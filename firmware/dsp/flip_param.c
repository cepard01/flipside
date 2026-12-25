/*
 * flip_param.c — Module/parameter system + preset schema (base).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_param.h"
#include <string.h>
#include <stddef.h>

static const flip_param_meta_t param_table[FLIP_PID_COUNT] = {
    { FLIP_PID_INPUT_GAIN, FLIP_MOD_MASTER, "input_gain", 0, 100, 50, FLIP_CURVE_LINEAR, 10, 0xFF, true },
    { FLIP_PID_GATE, FLIP_MOD_GATE, "gate", 0, 100, 20, FLIP_CURVE_LINEAR, 20, 0xFF, true },
    { FLIP_PID_COMP, FLIP_MOD_COMP, "comp", 0, 100, 20, FLIP_CURVE_LINEAR, 20, 0xFF, true },
    { FLIP_PID_DRIVE, FLIP_MOD_DRIVE, "drive", 0, 100, 40, FLIP_CURVE_EXP, 15, 0xFF, true },
    { FLIP_PID_DRIVE_MODEL, FLIP_MOD_DRIVE, "drive_model", 0, FLIP_DRIVE_MODEL_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_BASS, FLIP_MOD_TONE, "bass", 0, 100, 50, FLIP_CURVE_LINEAR, 15, 0xFF, true },
    { FLIP_PID_MID, FLIP_MOD_TONE, "mid", 0, 100, 50, FLIP_CURVE_LINEAR, 15, 0xFF, true },
    { FLIP_PID_TREBLE, FLIP_MOD_TONE, "treble", 0, 100, 50, FLIP_CURVE_LINEAR, 15, 0xFF, true },
    { FLIP_PID_EQ_LOW, FLIP_MOD_EQ, "eq_low", 0, 100, 50, FLIP_CURVE_LINEAR, 15, 0xFF, true },
    { FLIP_PID_EQ_MID, FLIP_MOD_EQ, "eq_mid", 0, 100, 50, FLIP_CURVE_LINEAR, 15, 0xFF, true },
    { FLIP_PID_EQ_HIGH, FLIP_MOD_EQ, "eq_high", 0, 100, 50, FLIP_CURVE_LINEAR, 15, 0xFF, true },
    { FLIP_PID_DELAY_MS, FLIP_MOD_DELAY, "delay_ms", 30, 900, 380, FLIP_CURVE_LOG, 30, 0xFF, true },
    { FLIP_PID_DELAY_FB, FLIP_MOD_DELAY, "delay_fb", 0, 95, 35, FLIP_CURVE_LINEAR, 20, 0xFF, true },
    { FLIP_PID_DELAY_MIX, FLIP_MOD_DELAY, "delay_mix", 0, 100, 15, FLIP_CURVE_LINEAR, 20, 21, true },
    { FLIP_PID_REVERB_MIX, FLIP_MOD_REVERB, "reverb_mix", 0, 100, 25, FLIP_CURVE_LINEAR, 20, 22, true },
    { FLIP_PID_REVERB_DECAY, FLIP_MOD_REVERB, "reverb_decay", 0, 100, 50, FLIP_CURVE_LINEAR, 30, 0xFF, true },
    { FLIP_PID_MASTER, FLIP_MOD_MASTER, "master", 0, 100, 80, FLIP_CURVE_EXP, 10, 7, true },
    { FLIP_PID_OUTPUT_PROFILE, FLIP_MOD_MASTER, "output_profile", 0, 2, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_DELAY_MODEL, FLIP_MOD_DELAY, "delay_model", 0, FLIP_DELAY_MODEL_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_REVERB_MODEL, FLIP_MOD_REVERB, "reverb_model", 0, FLIP_REVERB_MODEL_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_AMP_MODEL, FLIP_MOD_TONE, "amp_model", 0, FLIP_AMP_MODEL_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_MOD_MODEL, FLIP_MOD_MOD, "mod_model", 0, FLIP_MOD_MODEL_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_MOD_RATE, FLIP_MOD_MOD, "mod_rate", 0, 100, 35, FLIP_CURVE_LOG, 20, 0xFF, true },
    { FLIP_PID_MOD_DEPTH, FLIP_MOD_MOD, "mod_depth", 0, 100, 50, FLIP_CURVE_LINEAR, 20, 0xFF, true },
    { FLIP_PID_MOD_MIX, FLIP_MOD_MOD, "mod_mix", 0, 100, 40, FLIP_CURVE_LINEAR, 20, 23, true },
    { FLIP_PID_CAB_MODEL, FLIP_MOD_CAB, "cab_model", 0, FLIP_CAB_MODEL_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_PITCH_ON, FLIP_MOD_PITCH, "pitch_on", 0, 1, 0, FLIP_CURVE_STEP, 0, 26, false },
    { FLIP_PID_PITCH_MODE, FLIP_MOD_PITCH, "pitch_mode", 0, FLIP_PITCH_MODE_COUNT - 1, 1, FLIP_CURVE_STEP /* def OCT_UP */, 0, 0xFF, false },
    { FLIP_PID_PITCH_MIX, FLIP_MOD_PITCH, "pitch_mix", 0, 100, 50, FLIP_CURVE_LINEAR, 20, 25, true },
    { FLIP_PID_PITCH_KEY, FLIP_MOD_PITCH, "pitch_key", 0, 11, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_PITCH_SCALE, FLIP_MOD_PITCH, "pitch_scale", 0, FLIP_PITCH_SCALE_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_AUTO_LFO_ON, FLIP_MOD_AUTO, "auto_lfo_on", 0, 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_AUTO_LFO_SHAPE, FLIP_MOD_AUTO, "auto_lfo_shape", 0, FLIP_AUTO_SHAPE_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_AUTO_LFO_RATE, FLIP_MOD_AUTO, "auto_lfo_rate", 0, 100, 35, FLIP_CURVE_LOG, 20, 0xFF, false },
    { FLIP_PID_AUTO_LFO_SYNC, FLIP_MOD_AUTO, "auto_lfo_sync", 0, FLIP_AUTO_SYNC_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_AUTO_LFO_DEPTH, FLIP_MOD_AUTO, "auto_lfo_depth", 0, 100, 50, FLIP_CURVE_LINEAR, 20, 0xFF, false },
    { FLIP_PID_AUTO_LFO_TARGET, FLIP_MOD_AUTO, "auto_lfo_target", 0, FLIP_PID_COUNT - 1, FLIP_PID_DELAY_MIX, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_AUTO_ENV_ON, FLIP_MOD_AUTO, "auto_env_on", 0, 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_AUTO_ENV_DEPTH, FLIP_MOD_AUTO, "auto_env_depth", -100, 100, 50, FLIP_CURVE_LINEAR, 20, 0xFF, false },
    { FLIP_PID_AUTO_ENV_TARGET, FLIP_MOD_AUTO, "auto_env_target", 0, FLIP_PID_COUNT - 1, FLIP_PID_DRIVE, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_AUTO_ENV_ATTACK, FLIP_MOD_AUTO, "auto_env_attack", 0, 100, 20, FLIP_CURVE_LOG, 20, 0xFF, false },
    { FLIP_PID_AUTO_ENV_RELEASE, FLIP_MOD_AUTO, "auto_env_release", 0, 100, 40, FLIP_CURVE_LOG, 20, 0xFF, false },
    { FLIP_PID_AUTO_ENV_SENS, FLIP_MOD_AUTO, "auto_env_sens", 0, 100, 60, FLIP_CURVE_LINEAR, 20, 0xFF, false },
    { FLIP_PID_PITCH_BEND, FLIP_MOD_PITCH, "pitch_bend", 0, 100, 0, FLIP_CURVE_LINEAR, 5, 29, true },
    { FLIP_PID_PITCH_RETUNE, FLIP_MOD_PITCH, "pitch_retune", -12, 12, -2, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_MODE, FLIP_MOD_SPLIT, "split_mode", 0, 3, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_MIX, FLIP_MOD_SPLIT, "split_mix", 0, 100, 50, FLIP_CURVE_LINEAR, 15, 0xFF, true },
    { FLIP_PID_SPLIT_DRIVE_MODEL, FLIP_MOD_SPLIT, "split_drive_model", 0, FLIP_DRIVE_MODEL_COUNT - 1, 1, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_DRIVE, FLIP_MOD_SPLIT, "split_drive", 0, 100, 40, FLIP_CURVE_EXP, 15, 0xFF, true },
    { FLIP_PID_SPLIT_AMP_MODEL, FLIP_MOD_SPLIT, "split_amp_model", 0, FLIP_AMP_MODEL_COUNT - 1, 2, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_CAB_MODEL, FLIP_MOD_SPLIT, "split_cab_model", 0, FLIP_CAB_BUILTIN_COUNT - 1, 2, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_GATE_ON, FLIP_MOD_SPLIT, "split_gate_on", 0, 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_GATE, FLIP_MOD_SPLIT, "split_gate", 0, 100, 20, FLIP_CURVE_LINEAR, 20, 0xFF, true },
    { FLIP_PID_SPLIT_COMP_ON, FLIP_MOD_SPLIT, "split_comp_on", 0, 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_COMP, FLIP_MOD_SPLIT, "split_comp", 0, 100, 20, FLIP_CURVE_LINEAR, 20, 0xFF, true },
    { FLIP_PID_SPLIT_DRIVE2_ON, FLIP_MOD_SPLIT, "split_drive2_on", 0, 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_DRIVE2_MODEL, FLIP_MOD_SPLIT, "split_drive2_model", 0, FLIP_DRIVE_MODEL_COUNT - 1, 1, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_DRIVE2, FLIP_MOD_SPLIT, "split_drive2", 0, 100, 40, FLIP_CURVE_EXP, 15, 0xFF, true },
    { FLIP_PID_SPLIT_EQ_MID, FLIP_MOD_SPLIT, "split_eq_mid", 0, 100, 50, FLIP_CURVE_LINEAR, 15, 0xFF, true },
    { FLIP_PID_SPLIT_MOD_MODEL, FLIP_MOD_SPLIT, "split_mod_model", 0, FLIP_SPLIT_MOD_COUNT - 1, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
    { FLIP_PID_SPLIT_MOD_RATE, FLIP_MOD_SPLIT, "split_mod_rate", 0, 100, 35, FLIP_CURVE_LOG, 20, 0xFF, true },
    { FLIP_PID_SPLIT_MOD_DEPTH, FLIP_MOD_SPLIT, "split_mod_depth", 0, 100, 50, FLIP_CURVE_LINEAR, 20, 0xFF, true },
};

const flip_param_meta_t *flip_param_meta(uint16_t id)
{
    if (id >= FLIP_PID_COUNT) return NULL;
    return &param_table[id];
}
uint16_t flip_param_count(void) { return FLIP_PID_COUNT; }

static uint8_t *param_field(flip_fx_params_t *p, uint16_t id)
{
    switch (id) {
    case FLIP_PID_INPUT_GAIN: return &p->input_gain;
    case FLIP_PID_GATE: return &p->gate;
    case FLIP_PID_COMP: return &p->comp;
    case FLIP_PID_DRIVE: return &p->drive;
    case FLIP_PID_DRIVE_MODEL: return &p->drive_model;
    case FLIP_PID_BASS: return &p->bass;
    case FLIP_PID_MID: return &p->mid;
    case FLIP_PID_TREBLE: return &p->treble;
    case FLIP_PID_EQ_LOW: return &p->eq_low;
    case FLIP_PID_EQ_MID: return &p->eq_mid;
    case FLIP_PID_EQ_HIGH: return &p->eq_high;
    case FLIP_PID_DELAY_FB: return &p->delay_fb;
    case FLIP_PID_DELAY_MIX: return &p->delay_mix;
    case FLIP_PID_REVERB_MIX: return &p->reverb_mix;
    case FLIP_PID_REVERB_DECAY: return &p->reverb_decay;
    case FLIP_PID_MASTER: return &p->master;
    case FLIP_PID_OUTPUT_PROFILE: return &p->output_profile;
    case FLIP_PID_DELAY_MODEL: return &p->delay_model;
    case FLIP_PID_REVERB_MODEL: return &p->reverb_model;
    case FLIP_PID_AMP_MODEL: return &p->amp_model;
    case FLIP_PID_MOD_MODEL: return &p->mod_model;
    case FLIP_PID_MOD_RATE: return &p->mod_rate;
    case FLIP_PID_MOD_DEPTH: return &p->mod_depth;
    case FLIP_PID_MOD_MIX: return &p->mod_mix;
    case FLIP_PID_CAB_MODEL: return &p->cab_model;
    case FLIP_PID_PITCH_ON: return &p->pitch.on;
    case FLIP_PID_PITCH_MODE: return &p->pitch.mode;
    case FLIP_PID_PITCH_MIX: return &p->pitch.mix;
    case FLIP_PID_PITCH_KEY: return &p->pitch.key;
    case FLIP_PID_PITCH_SCALE: return &p->pitch.scale;
    case FLIP_PID_PITCH_BEND: return &p->pitch.bend;
    /* pitch_retune is signed: handled in get/set like env_depth */
    case FLIP_PID_AUTO_LFO_ON: return &p->auto_cfg.lfo_on;
    case FLIP_PID_AUTO_LFO_SHAPE: return &p->auto_cfg.lfo_shape;
    case FLIP_PID_AUTO_LFO_RATE: return &p->auto_cfg.lfo_rate;
    case FLIP_PID_AUTO_LFO_SYNC: return &p->auto_cfg.lfo_sync;
    case FLIP_PID_AUTO_LFO_DEPTH: return &p->auto_cfg.lfo_depth;
    case FLIP_PID_AUTO_LFO_TARGET: return &p->auto_cfg.lfo_target;
    case FLIP_PID_AUTO_ENV_ON: return &p->auto_cfg.env_on;
    /* env_depth stored +100: handled in get/set, no raw field */
    case FLIP_PID_AUTO_ENV_TARGET: return &p->auto_cfg.env_target;
    case FLIP_PID_AUTO_ENV_ATTACK: return &p->auto_cfg.env_attack;
    case FLIP_PID_AUTO_ENV_RELEASE: return &p->auto_cfg.env_release;
    case FLIP_PID_AUTO_ENV_SENS: return &p->auto_cfg.env_sens;
    case FLIP_PID_SPLIT_MODE: return &p->split.mode;
    case FLIP_PID_SPLIT_MIX: return &p->split.mix;
    case FLIP_PID_SPLIT_DRIVE_MODEL: return &p->split.drive_model;
    case FLIP_PID_SPLIT_DRIVE: return &p->split.drive;
    case FLIP_PID_SPLIT_AMP_MODEL: return &p->split.amp_model;
    case FLIP_PID_SPLIT_CAB_MODEL: return &p->split.cab_model;
    case FLIP_PID_SPLIT_GATE_ON: return &p->split.gate_on;
    case FLIP_PID_SPLIT_GATE: return &p->split.gate;
    case FLIP_PID_SPLIT_COMP_ON: return &p->split.comp_on;
    case FLIP_PID_SPLIT_COMP: return &p->split.comp;
    case FLIP_PID_SPLIT_DRIVE2_ON: return &p->split.drive2_on;
    case FLIP_PID_SPLIT_DRIVE2_MODEL: return &p->split.drive2_model;
    case FLIP_PID_SPLIT_DRIVE2: return &p->split.drive2;
    case FLIP_PID_SPLIT_EQ_MID: return &p->split.eq_mid;
    case FLIP_PID_SPLIT_MOD_MODEL: return &p->split.mod_model;
    case FLIP_PID_SPLIT_MOD_RATE: return &p->split.mod_rate;
    case FLIP_PID_SPLIT_MOD_DEPTH: return &p->split.mod_depth;
    default: return NULL;
    }
}

int flip_param_get(const flip_fx_params_t *p, uint16_t id, int32_t *out)
{
    if (!p || !out || !flip_param_meta(id)) return -1;
    if (id == FLIP_PID_DELAY_MS) { *out = p->delay_ms; return 0; }
    if (id == FLIP_PID_AUTO_ENV_DEPTH) {
        *out = (int32_t)p->auto_cfg.env_depth - 100;
        return 0;
    }
    if (id == FLIP_PID_PITCH_RETUNE) { *out = p->pitch.retune; return 0; }
    uint8_t *f = param_field((flip_fx_params_t *)p, id);
    if (!f) return -1;
    *out = *f;
    return 0;
}

int flip_param_set(flip_fx_params_t *p, uint16_t id, int32_t value)
{
    const flip_param_meta_t *m = flip_param_meta(id);
    if (!p || !m) return -1;
    if (value < m->min) value = m->min;
    if (value > m->max) value = m->max;
    if (id == FLIP_PID_DELAY_MS) { p->delay_ms = (uint16_t)value; return 0; }
    if (id == FLIP_PID_AUTO_ENV_DEPTH) {
        p->auto_cfg.env_depth = (uint8_t)(value + 100);
        return 0;
    }
    if (id == FLIP_PID_PITCH_RETUNE) {
        p->pitch.retune = (int8_t)value;
        return 0;
    }
    uint8_t *f = param_field(p, id);
    if (!f) return -1;
    *f = (uint8_t)value;
    return 0;
}

int32_t flip_param_from_cc(const flip_param_meta_t *m, uint8_t cc)
{
    if (!m) return 0;
    if (cc > 127) cc = 127;
    int32_t span = m->max - m->min;
    int32_t v;
    switch (m->curve) {
    case FLIP_CURVE_EXP: /* cc^2 curve for gain-like params */
        v = m->min + (span * cc * cc) / (127 * 127);
        break;
    case FLIP_CURVE_LOG: /* sqrt-ish via integer approximation */
        v = m->min + (span * cc) / 127;
        v = m->min + (int32_t)(((int64_t)(v - m->min) * 2) -
                               ((int64_t)(v - m->min) * (v - m->min)) /
                               (span > 0 ? span : 1));
        break;
    case FLIP_CURVE_STEP:
        v = m->min + (span * cc + 63) / 127;
        break;
    default:
        v = m->min + (span * cc) / 127;
        break;
    }
    if (v < m->min) v = m->min;
    if (v > m->max) v = m->max;
    return v;
}

/* ---- CRC32 (IEEE, table-free) ---- */
uint32_t flip_crc32(const uint8_t *data, uint32_t len)
{
    if (!data) return 0;
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

/* ---- Preset serialization ----
 * Layout: magic "FLPR" | u16 version | u16 header_len | name[16] |
 * fx | fx_b | 4 scenes (enabled u8 + params) | u32 CRC32.
 * v3/v2 params are compact fixed layout; v1 (PID records + M2
 * padding) still loads. Old firmware rejects v2 by version. */
#define PRESET_MAGIC0 'F'
static void put_u16(uint8_t *o, uint32_t *pos, uint16_t v)
{
    o[(*pos)++] = (uint8_t)v; o[(*pos)++] = (uint8_t)(v >> 8);
}
static void put_u32(uint8_t *o, uint32_t *pos, uint32_t v)
{
    for (int i = 0; i < 4; i++) o[(*pos)++] = (uint8_t)(v >> (8 * i));
}
/* Schema v3 compact params: enabled, dither, order[8], PIDs
 * 0..25 as u8 in ID order (delay_ms as u16). 37 B per set.
 * The count is FROZEN at 26: appending PIDs to the compact
 * set would shift every following set and corrupt stored
 * records, so later params (pitch, PIDs 26..30) persist in
 * record extensions instead. v2 wrote 25 PIDs (36 B); its
 * reader uses that fixed count so old records migrate. */
#define FLIP_PID_COUNT_V2 25
#define FLIP_PID_COUNT_V3 26
static int write_params_v2(const flip_fx_params_t *p, uint8_t *out,
                           uint32_t cap, uint32_t *pos)
{
    if (*pos + 10 + FLIP_PID_COUNT_V3 + 1 > cap) return -1;
    out[(*pos)++] = p->enabled;
    out[(*pos)++] = ((const uint8_t *)p)[offsetof(flip_fx_params_t, dither)] ? 1 : 0;
    memcpy(out + *pos, p->order, 8);
    *pos += 8;
    for (uint16_t id = 0; id < FLIP_PID_COUNT_V3; id++) {
        int32_t v = 0;
        if (flip_param_get(p, id, &v) != 0) return -1;
        if (id == FLIP_PID_DELAY_MS) put_u16(out, pos, (uint16_t)v);
        else out[(*pos)++] = (uint8_t)v;
    }
    return 0;
}
static uint16_t compact_pid_count; /* set by deserialize per version */
static int read_params_v2(flip_fx_params_t *p, const uint8_t *in,
                          uint32_t len, uint32_t *pos)
{
    if (*pos + 10 + compact_pid_count + 1 > len) return -1;
    memset(p, 0, sizeof(*p));
    for (uint16_t id = 0; id < FLIP_PID_COUNT; id++)
        flip_param_set(p, id, flip_param_meta(id)->def);
    p->enabled = in[(*pos)++] & FLIP_FX_ALL;
    p->dither = in[(*pos)++] != 0;
    memcpy(p->order, in + *pos, 8);
    *pos += 8;
    for (uint16_t id = 0; id < compact_pid_count; id++) {
        int32_t v;
        if (id == FLIP_PID_DELAY_MS) {
            v = in[*pos] | (in[*pos + 1] << 8);
            *pos += 2;
        } else v = in[(*pos)++];
        flip_param_set(p, id, v); /* clamps */
    }
    return 0;
}

int flip_preset_serialize(const flip_preset_data_t *preset,
                          uint8_t *out, uint32_t out_cap)
{
    if (!preset || !out || out_cap < FLIP_PRESET_SERIAL_SIZE) return -1;
    memset(out, 0, FLIP_PRESET_SERIAL_SIZE);
    uint32_t pos = 0;
    out[pos++] = PRESET_MAGIC0; out[pos++] = 'L';
    out[pos++] = 'P'; out[pos++] = 'R';
    put_u16(out, &pos, FLIP_PRESET_SCHEMA_VERSION);
    put_u16(out, &pos, 8); /* header len */
    memcpy(out + pos, preset->name, FLIP_PRESET_NAME_LEN);
    pos += FLIP_PRESET_NAME_LEN;
    if (write_params_v2(&preset->fx, out, FLIP_PRESET_SERIAL_SIZE - 4, &pos) != 0)
        return -1;
    if (write_params_v2(&preset->fx_b, out, FLIP_PRESET_SERIAL_SIZE - 4, &pos) != 0)
        return -1;
    for (int s = 0; s < FLIP_SCENE_COUNT; s++) {
        if (pos + 1 > FLIP_PRESET_SERIAL_SIZE - 4) return -1;
        out[pos++] = preset->scene_enabled[s] ? 1 : 0;
        if (write_params_v2(&preset->scenes[s], out,
                         FLIP_PRESET_SERIAL_SIZE - 4, &pos) != 0)
            return -1;
    }
    /* Morph config extension in the padding (offset 256, see
     * flip_param.h). An unset (all-zero) config writes the
     * default, so legacy memset construction keeps full morph. */
    {
        flip_morph_config_t cfg = preset->morph;
        if (flip_morph_config_is_unset(&cfg))
            flip_morph_config_default(&cfg);
        flip_morph_config_sanitize(&cfg);
        uint32_t e = 256;
        out[e++] = 'M'; out[e++] = 'B'; out[e++] = 1; /* ext v1 */
        put_u16(out, &e, cfg.block_mask);
        memcpy(out + e, cfg.amount, FLIP_MORPH_BLOCK_COUNT);
        e += FLIP_MORPH_BLOCK_COUNT;
        memcpy(out + e, cfg.scene_target_pct, FLIP_SCENE_COUNT);
        e += FLIP_SCENE_COUNT;
        out[e++] = cfg.scene_target_enabled;
    }
    /* Pitch extension in the padding (offset 288, see
     * flip_param.h): 6 param sets x 5 bytes, fx/fx_b/scenes. */
    {
        const flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 288;
        out[e++] = 'P'; out[e++] = 'H'; out[e++] = 1; /* ext v1 */
        for (int i = 0; i < 6; i++) {
            out[e++] = sets[i]->pitch.on ? 1 : 0;
            out[e++] = sets[i]->pitch.mode;
            out[e++] = sets[i]->pitch.mix;
            out[e++] = sets[i]->pitch.key;
            out[e++] = sets[i]->pitch.scale;
        }
    }
    /* Automation extension in the padding (offset 324, see
     * flip_param.h): 6 param sets x 12 bytes in PID order,
     * env_depth byte = signed value + 100. Sanitized copies
     * are written so a corrupt in-RAM target never persists. */
    {
        const flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 324;
        out[e++] = 'A'; out[e++] = 'U'; out[e++] = 1; /* ext v1 */
        for (int i = 0; i < 6; i++) {
            flip_auto_params_t ac = sets[i]->auto_cfg;
            flip_auto_sanitize(&ac);
            out[e++] = ac.lfo_on;
            out[e++] = ac.lfo_shape;
            out[e++] = ac.lfo_rate;
            out[e++] = ac.lfo_sync;
            out[e++] = ac.lfo_depth;
            out[e++] = ac.lfo_target;
            out[e++] = ac.env_on;
            out[e++] = ac.env_depth; /* already +100 stored */
            out[e++] = ac.env_target;
            out[e++] = ac.env_attack;
            out[e++] = ac.env_release;
            out[e++] = ac.env_sens;
        }
    }
    /* Whammy/retune extension in the padding (offset 400, see
     * flip_param.h): 6 param sets x [bend, retune+12]. Older
     * firmware ignores it; absent = bend 0 / retune -2. */
    {
        const flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 400;
        out[e++] = 'P'; out[e++] = 'W'; out[e++] = 1; /* ext v1 */
        for (int i = 0; i < 6; i++) {
            int rt = sets[i]->pitch.retune;
            if (rt > 12) rt = 12;
            if (rt < -12) rt = -12;
            out[e++] = sets[i]->pitch.bend > 100u
                           ? 100u : sets[i]->pitch.bend;
            out[e++] = (uint8_t)(rt + 12);
        }
    }
    /* Parallel-split extension in the padding (offset 416):
     * 6 param sets x [mode, mix, drive_model, drive,
     * amp_model, cab_model]. Older firmware ignores it;
     * absent = split off (PID defaults). */
    {
        const flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 416;
        out[e++] = 'S'; out[e++] = 'P'; out[e++] = 1; /* ext v1 */
        for (int i = 0; i < 6; i++) {
            out[e++] = sets[i]->split.mode;
            out[e++] = sets[i]->split.mix;
            out[e++] = sets[i]->split.drive_model;
            out[e++] = sets[i]->split.drive;
            out[e++] = sets[i]->split.amp_model;
            out[e++] = sets[i]->split.cab_model;
        }
    }
    /* Split duplicate-block extension (offset 456, "S2" v1):
     * 6 param sets x PIDs 51..61 in ID order. Older firmware
     * ignores it; absent = extras off (PID defaults). */
    {
        const flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 456;
        out[e++] = 'S'; out[e++] = '2'; out[e++] = 1; /* ext v1 */
        for (int i = 0; i < 6; i++)
            for (uint16_t pid = FLIP_PID_SPLIT_GATE_ON;
                 pid <= FLIP_PID_SPLIT_MOD_DEPTH; pid++) {
                int32_t v = 0;
                flip_param_get(sets[i], pid, &v);
                out[e++] = (uint8_t)v;
            }
    }
    uint32_t crc = flip_crc32(out, FLIP_PRESET_SERIAL_SIZE - 4);
    uint32_t crc_pos = FLIP_PRESET_SERIAL_SIZE - 4;
    put_u32(out, &crc_pos, crc);
    return FLIP_PRESET_SERIAL_SIZE;
}

static int read_params(flip_fx_params_t *p, const uint8_t *in,
                       uint32_t len, uint32_t *pos)
{
    if (*pos + 2 > len) return -1;
    memset(p, 0, sizeof(*p));
    /* Defaults first: records present override, missing keep default
     * (forward migration when new PIDs are appended). */
    for (uint16_t id = 0; id < FLIP_PID_COUNT; id++)
        flip_param_set(p, id, flip_param_meta(id)->def);
    if (*pos + 10 > len) return -1;
    p->enabled = in[(*pos)++] & FLIP_FX_ALL & (uint8_t)~FLIP_FX_MOD;
    /* v1 bit4 was EQ enable; EQ now lives in AMP, MOD starts off. */
    p->dither = in[(*pos)++] != 0;
    memcpy(p->order, in + *pos, 8);
    *pos += 8;
    for (uint16_t n = 0; n <= FLIP_PID_OUTPUT_PROFILE; n++) {
        if (*pos + 6 > len) return -1;
        uint16_t id = (uint16_t)(in[*pos] | (in[*pos + 1] << 8));
        uint32_t raw = (uint32_t)in[*pos + 2] |
                       ((uint32_t)in[*pos + 3] << 8) |
                       ((uint32_t)in[*pos + 4] << 16) |
                       ((uint32_t)in[*pos + 5] << 24);
        *pos += 6;
        if (id >= FLIP_PID_COUNT) continue; /* future PID: skip record */
        flip_param_set(p, id, (int32_t)raw); /* clamps to metadata range */
    }
    return 0;
}

int flip_preset_deserialize(flip_preset_data_t *preset,
                            const uint8_t *in, uint32_t len)
{
    if (!preset || !in || len < FLIP_PRESET_SERIAL_SIZE) return -1;
    if (in[0] != PRESET_MAGIC0 || in[1] != 'L' || in[2] != 'P' || in[3] != 'R')
        return -1;
    uint16_t version = (uint16_t)(in[4] | (in[5] << 8));
    if (version > FLIP_PRESET_SCHEMA_VERSION) return -2;
    if (version == 0) return -1;
    uint32_t stored = (uint32_t)in[FLIP_PRESET_SERIAL_SIZE - 4] |
                      ((uint32_t)in[FLIP_PRESET_SERIAL_SIZE - 3] << 8) |
                      ((uint32_t)in[FLIP_PRESET_SERIAL_SIZE - 2] << 16) |
                      ((uint32_t)in[FLIP_PRESET_SERIAL_SIZE - 1] << 24);
    if (stored != flip_crc32(in, FLIP_PRESET_SERIAL_SIZE - 4)) return -1;
    memset(preset, 0, sizeof(*preset));
    memcpy(preset->name, in + 8, FLIP_PRESET_NAME_LEN);
    preset->name[FLIP_PRESET_NAME_LEN - 1] = '\0';
    uint32_t pos = 8 + FLIP_PRESET_NAME_LEN;
    uint32_t body_len = FLIP_PRESET_SERIAL_SIZE - 4;
    compact_pid_count = version >= 3 ? FLIP_PID_COUNT_V3
                                     : FLIP_PID_COUNT_V2;
    int (*reader)(flip_fx_params_t *, const uint8_t *, uint32_t,
                  uint32_t *) = version >= 2 ? read_params_v2 : read_params;
    if (reader(&preset->fx, in, body_len, &pos) != 0) return -1;
    if (reader(&preset->fx_b, in, body_len, &pos) != 0) return -1;
    for (int s = 0; s < FLIP_SCENE_COUNT; s++) {
        if (pos + 1 > body_len) return -1;
        preset->scene_enabled[s] = in[pos++] ? 1 : 0;
        if (reader(&preset->scenes[s], in, body_len, &pos) != 0)
            return -1;
    }
    flip_morph_config_default(&preset->morph);
    if (in[256] == 'M' && in[257] == 'B' && in[258] == 1) {
        /* Morph extension v1 (block 3). Unknown extension
         * versions keep the default config rather than losing
         * the preset; the record CRC already vouched for the
         * bytes. Values are sanitized, never trusted raw. */
        preset->morph.block_mask =
            (uint16_t)(in[259] | (in[260] << 8));
        memcpy(preset->morph.amount, in + 261,
               FLIP_MORPH_BLOCK_COUNT);
        memcpy(preset->morph.scene_target_pct,
               in + 261 + FLIP_MORPH_BLOCK_COUNT, FLIP_SCENE_COUNT);
        preset->morph.scene_target_enabled =
            in[261 + FLIP_MORPH_BLOCK_COUNT + FLIP_SCENE_COUNT];
        flip_morph_config_sanitize(&preset->morph);
    }
    if (in[288] == 'P' && in[289] == 'H' && in[290] == 1) {
        /* Pitch extension v1. Absent/unknown version keeps the
         * defaults the readers already installed; values go
         * through flip_param_set so corrupt bytes clamp. */
        flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 291;
        for (int i = 0; i < 6; i++) {
            flip_param_set(sets[i], FLIP_PID_PITCH_ON, in[e++]);
            flip_param_set(sets[i], FLIP_PID_PITCH_MODE, in[e++]);
            flip_param_set(sets[i], FLIP_PID_PITCH_MIX, in[e++]);
            flip_param_set(sets[i], FLIP_PID_PITCH_KEY, in[e++]);
            flip_param_set(sets[i], FLIP_PID_PITCH_SCALE, in[e++]);
        }
    }
    if (in[324] == 'A' && in[325] == 'U' && in[326] == 1) {
        /* Automation extension v1. Absent/unknown version
         * keeps the defaults the readers already installed;
         * values go through flip_param_set (clamps) and the
         * target PIDs are sanitized to assignable params. */
        flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 327;
        for (int i = 0; i < 6; i++) {
            for (uint16_t pid = FLIP_PID_AUTO_LFO_ON;
                 pid <= FLIP_PID_AUTO_ENV_SENS; pid++) {
                int32_t v = in[e++];
                if (pid == FLIP_PID_AUTO_ENV_DEPTH) v -= 100;
                flip_param_set(sets[i], pid, v);
            }
            flip_auto_sanitize(&sets[i]->auto_cfg);
        }
    }
    if (in[400] == 'P' && in[401] == 'W' && in[402] == 1) {
        flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 403;
        for (int i = 0; i < 6; i++) {
            flip_param_set(sets[i], FLIP_PID_PITCH_BEND, in[e++]);
            flip_param_set(sets[i], FLIP_PID_PITCH_RETUNE,
                           (int32_t)in[e++] - 12);
        }
    }
    if (in[416] == 'S' && in[417] == 'P' && in[418] == 1) {
        flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 419;
        for (int i = 0; i < 6; i++)
            for (uint16_t pid = FLIP_PID_SPLIT_MODE;
                 pid <= FLIP_PID_SPLIT_CAB_MODEL; pid++)
                flip_param_set(sets[i], pid, in[e++]);
    }
    if (in[456] == 'S' && in[457] == '2' && in[458] == 1) {
        flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2],
            &preset->scenes[3]
        };
        uint32_t e = 459;
        for (int i = 0; i < 6; i++)
            for (uint16_t pid = FLIP_PID_SPLIT_GATE_ON;
                 pid <= FLIP_PID_SPLIT_MOD_DEPTH; pid++)
                flip_param_set(sets[i], pid, in[e++]);
    }
    if (version == 1 && in[736] == 'M' && in[737] == '2') {
        flip_fx_params_t *sets[6] = {
            &preset->fx, &preset->fx_b, &preset->scenes[0],
            &preset->scenes[1], &preset->scenes[2], &preset->scenes[3]
        };
        for (int i = 0; i < 6; i++) {
            sets[i]->delay_model = in[738 + i * 2] & 3u;
            sets[i]->reverb_model = in[739 + i * 2] & 3u;
        }
    }
    return 0;
}
