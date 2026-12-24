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
    { FLIP_PID_DRIVE_MODEL, FLIP_MOD_DRIVE, "drive_model", 0, 3, 0, FLIP_CURVE_STEP, 0, 0xFF, false },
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
    default: return NULL;
    }
}

int flip_param_get(const flip_fx_params_t *p, uint16_t id, int32_t *out)
{
    if (!p || !out || !flip_param_meta(id)) return -1;
    if (id == FLIP_PID_DELAY_MS) { *out = p->delay_ms; return 0; }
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
/* Schema v3 compact params: enabled, dither, order[8], every
 * PID as u8 in ID order (delay_ms as u16). 37 B per set.
 * v2 wrote 25 PIDs (36 B); its reader uses that fixed count so
 * old records migrate (new PIDs keep defaults). */
#define FLIP_PID_COUNT_V2 25
static int write_params_v2(const flip_fx_params_t *p, uint8_t *out,
                           uint32_t cap, uint32_t *pos)
{
    if (*pos + 10 + FLIP_PID_COUNT + 1 > cap) return -1;
    out[(*pos)++] = p->enabled;
    out[(*pos)++] = ((const uint8_t *)p)[offsetof(flip_fx_params_t, dither)] ? 1 : 0;
    memcpy(out + *pos, p->order, 8);
    *pos += 8;
    for (uint16_t id = 0; id < FLIP_PID_COUNT; id++) {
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
    compact_pid_count = version >= 3 ? FLIP_PID_COUNT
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
