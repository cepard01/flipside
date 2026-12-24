/* flip_keys.c - KEYS FM synth module (see flip_keys.h).
 * Two-operator FM per voice: modulator at a per-timbre ratio
 * with decaying index over a sine carrier, plus optional 2nd/
 * 3rd harmonic and detuned-carrier layers for organ/pad/
 * strings/lead voicings. Per-timbre attack/decay-to-sustain/
 * release envelopes. All integer; phase tables generated for
 * 44118 Hz. License: GPL-3.0-only. */
#include "flip_keys.h"
#include <string.h>

#define KEYS_FS 44118u
#define KEYS_HELD_MAX 32 /* arp pool cap (lowest/as-played first) */

typedef struct {
    const char *name;
    uint8_t mod_num, mod_den; /* modulator ratio num/den */
    uint8_t index_pct;        /* FM index scale vs velocity */
    uint8_t index_decay;      /* index one-pole shift */
    uint8_t index_floor;      /* resting index Q8 */
    uint8_t env_decay;        /* held decay shift (to sustain) */
    uint8_t sustain_pct;      /* 0 = decay to silence */
    uint16_t attack;          /* attack length, samples */
    uint8_t release;          /* release one-pole shift */
    int16_t harm2_q8, harm3_q8, detune_q8; /* layer gains */
    uint8_t gain_pct;
} timbre_t;
static const timbre_t timbres[FLIP_KEYS_TIMBRE_COUNT] = {
    /* EP TINE: the original KEYS voice (14x tine attack). */
    { "EP TINE", 14,1, 100, 11, 40, 17, 0, 0, 11, 20, 0, 0, 100 },
    { "EP SOFT", 3,1, 55, 13, 24, 18, 0, 0, 12, 36, 0, 40, 105 },
    { "DX BELL", 7,2, 150, 12, 8, 16, 0, 0, 12, 12, 24, 0, 90 },
    { "ORGAN", 1,1, 4, 10, 6, 11, 88, 220, 10, 96, 48, 0, 82 },
    { "PAD", 2,1, 14, 14, 30, 13, 72, 12000, 13, 28, 0, 120, 92 },
    { "STRINGS", 1,1, 20, 13, 36, 13, 76, 6000, 13, 74, 42, 84, 86 },
    { "BASS", 1,1, 34, 11, 16, 15, 0, 0, 11, 64, 0, 0, 115 },
    { "PLUCK", 2,1, 110, 10, 10, 14, 0, 0, 11, 30, 12, 0, 100 },
    { "LEAD", 1,1, 10, 12, 20, 12, 90, 96, 11, 0, 72, 36, 88 },
    /* GRAND: bright hammer attack (1:1 FM + harmonics) with a
     * long two-stage-feel decay; velocity drives the index, so
     * soft playing is mellow and hard playing bites. */
    { "GRAND", 1,1, 85, 12, 10, 19, 0, 0, 12, 88, 36, 24, 108 },
    /* UPRIGHT: boxier, faster decay, stronger 2nd harmonic. */
    { "UPRIGHT", 2,1, 60, 11, 14, 17, 0, 0, 11, 110, 20, 0, 104 },
    /* MARIMBA: hollow 4:1 partial, short woody decay. */
    { "MARIMBA", 4,1, 70, 10, 6, 15, 0, 0, 11, 16, 0, 0, 112 },
    /* FLUTE: near-sine, breath attack, sustained. */
    { "FLUTE", 1,1, 6, 13, 4, 12, 82, 1800, 12, 18, 0, 0, 92 },
    /* CHOIR: slow detuned vowel-ish pad, softer than PAD. */
    { "CHOIR", 1,1, 12, 14, 26, 13, 78, 16000, 13, 44, 30, 110, 88 },
};

typedef struct {
    uint8_t note, vel, held, sustained, layer, arp, timbre;
    uint8_t releasing;
    uint32_t phase, inc, age;
    uint32_t gate_left; /* arp voices: samples until release */
    int32_t env;        /* amplitude Q8, peak ~16000<<8 */
    int32_t env_peak, env_sustain, attack_step;
    int32_t index;      /* FM index Q8, decays to floor */
    int32_t gain_q8;    /* routing balance x timbre gain */
} voice_t;
static voice_t voices[FLIP_KEYS_VOICES];
static flip_keys_config_t cfg;
static bool sustain_down;
static uint32_t bend_mult_q16; /* 65536 = no bend */
static uint32_t tick;
static int32_t level_q8;
static bool dedicated_render;
/* Held-note pool (arp source + sustain bookkeeping). */
static uint8_t held_vel[128];
static uint8_t held_sustained[128];
static uint8_t held_order[KEYS_HELD_MAX]; /* as-played order */
static uint8_t held_count;
static uint16_t tempo_bpm;
static uint32_t arp_step_len, arp_counter;
static uint32_t arp_seq_pos; /* next sequence index (up/down) */
static int32_t arp_dir;
static int16_t arp_last_note;
static uint8_t arp_last_step;
static uint32_t arp_rng;

static const uint16_t div_spb_x100[FLIP_KEYS_DIV_COUNT] = {
    100, 200, 300, 400, 600, 800 /* 1/4 1/8 1/8T 1/16 1/16T 1/32 */
};

static const uint32_t phase_inc[128] = {
    795929u,843257u,893400u,946524u,1002808u,1062438u,
    1125613u,1192546u,1263458u,1338587u,1418184u,1502514u,
    1591858u,1686514u,1786800u,1893049u,2005615u,2124875u,
    2251227u,2385092u,2526917u,2677175u,2836368u,3005027u,
    3183715u,3373029u,3573600u,3786097u,4011230u,4249750u,
    4502453u,4770183u,5053833u,5354350u,5672736u,6010054u,
    6367431u,6746058u,7147199u,7572194u,8022460u,8499500u,
    9004907u,9540367u,10107666u,10708699u,11345472u,12020109u,
    12734862u,13492116u,14294399u,15144388u,16044920u,16999001u,
    18009814u,19080733u,20215333u,21417399u,22690944u,24040217u,
    25469723u,26984232u,28588798u,30288776u,32089840u,33998002u,
    36019628u,38161466u,40430665u,42834798u,45381887u,48080435u,
    50939446u,53968463u,57177595u,60577552u,64179681u,67996003u,
    72039256u,76322933u,80861331u,85669596u,90763775u,96160870u,
    101878893u,107936927u,114355191u,121155104u,128359361u,135992006u,
    144078512u,152645866u,161722661u,171339191u,181527550u,192321740u,
    203757785u,215873854u,228710381u,242310208u,256718723u,271984012u,
    288157023u,305291732u,323445323u,342678383u,363055100u,384643479u,
    407515571u,431747708u,457420762u,484620416u,513437446u,543968025u,
    576314047u,610583464u,646890646u,685356765u,726110199u,769286958u,
    815031141u,863495415u,914841524u,969240832u,1026874891u,1087936050u,
    1152628094u,1221166927u,
};
static const int16_t sine_tab[256] = {
    0,804,1608,2410,3212,4011,
    4808,5602,6393,7179,7962,8739,
    9512,10278,11039,11793,12539,13279,
    14010,14732,15446,16151,16846,17530,
    18204,18868,19519,20159,20787,21403,
    22005,22594,23170,23731,24279,24811,
    25329,25832,26319,26790,27245,27683,
    28105,28510,28898,29268,29621,29956,
    30273,30571,30852,31113,31356,31580,
    31785,31971,32137,32285,32412,32521,
    32609,32678,32728,32757,32767,32757,
    32728,32678,32609,32521,32412,32285,
    32137,31971,31785,31580,31356,31113,
    30852,30571,30273,29956,29621,29268,
    28898,28510,28105,27683,27245,26790,
    26319,25832,25329,24811,24279,23731,
    23170,22594,22005,21403,20787,20159,
    19519,18868,18204,17530,16846,16151,
    15446,14732,14010,13279,12539,11793,
    11039,10278,9512,8739,7962,7179,
    6393,5602,4808,4011,3212,2410,
    1608,804,0,-804,-1608,-2410,
    -3212,-4011,-4808,-5602,-6393,-7179,
    -7962,-8739,-9512,-10278,-11039,-11793,
    -12539,-13279,-14010,-14732,-15446,-16151,
    -16846,-17530,-18204,-18868,-19519,-20159,
    -20787,-21403,-22005,-22594,-23170,-23731,
    -24279,-24811,-25329,-25832,-26319,-26790,
    -27245,-27683,-28105,-28510,-28898,-29268,
    -29621,-29956,-30273,-30571,-30852,-31113,
    -31356,-31580,-31785,-31971,-32137,-32285,
    -32412,-32521,-32609,-32678,-32728,-32757,
    -32767,-32757,-32728,-32678,-32609,-32521,
    -32412,-32285,-32137,-31971,-31785,-31580,
    -31356,-31113,-30852,-30571,-30273,-29956,
    -29621,-29268,-28898,-28510,-28105,-27683,
    -27245,-26790,-26319,-25832,-25329,-24811,
    -24279,-23731,-23170,-22594,-22005,-21403,
    -20787,-20159,-19519,-18868,-18204,-17530,
    -16846,-16151,-15446,-14732,-14010,-13279,
    -12539,-11793,-11039,-10278,-9512,-8739,
    -7962,-7179,-6393,-5602,-4808,-4011,
    -3212,-2410,-1608,-804,
};
static int16_t sine_at(uint32_t phase)
{
    uint32_t i = phase >> 24;
    uint32_t f = (phase >> 16) & 0xFFu;
    int32_t a = sine_tab[i], b = sine_tab[(i + 1u) & 0xFFu];
    return (int16_t)(a + ((b - a) * (int32_t)f >> 8));
}

static uint8_t clamp_u8(int v, int lo, int hi)
{ return (uint8_t)(v < lo ? lo : v > hi ? hi : v); }

static void arp_recalc(void)
{
    uint32_t spb = div_spb_x100[cfg.arp_div];
    arp_step_len = (KEYS_FS * 60u * 100u) / ((uint32_t)tempo_bpm * spb);
    if (arp_step_len < 64u) arp_step_len = 64u;
    if (arp_counter > arp_step_len) arp_counter = arp_step_len;
}

void flip_keys_config_default(flip_keys_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->timbre_a = FLIP_KEYS_EP_TINE;
    c->timbre_b = FLIP_KEYS_BASS;
    c->mode = FLIP_KEYS_SINGLE;
    c->split_note = 60;
    c->balance = 80;
    c->level = 100;
    c->arp_mode = FLIP_KEYS_ARP_UP;
    c->arp_div = FLIP_KEYS_DIV_1_16;
    c->arp_gate = 70;
    c->arp_oct = 1;
    c->auto_enter = 1;
}
static void config_sanitize(flip_keys_config_t *c)
{
    c->timbre_a = clamp_u8(c->timbre_a, 0, FLIP_KEYS_TIMBRE_COUNT - 1);
    c->timbre_b = clamp_u8(c->timbre_b, 0, FLIP_KEYS_TIMBRE_COUNT - 1);
    c->mode = clamp_u8(c->mode, 0, FLIP_KEYS_MODE_COUNT - 1);
    c->split_note = clamp_u8(c->split_note, 0, 127);
    c->balance = clamp_u8(c->balance, 0, 100);
    c->level = clamp_u8(c->level, 0, 100);
    c->arp_on = c->arp_on ? 1 : 0;
    c->arp_mode = clamp_u8(c->arp_mode, 0, FLIP_KEYS_ARP_MODE_COUNT - 1);
    c->arp_div = clamp_u8(c->arp_div, 0, FLIP_KEYS_DIV_COUNT - 1);
    c->arp_gate = clamp_u8(c->arp_gate, 5, 100);
    c->arp_oct = clamp_u8(c->arp_oct, 1, 3);
    c->auto_enter = c->auto_enter ? 1 : 0;
}

static void trigger_note(uint8_t note, uint8_t vel, bool arp);
void flip_keys_set_config(const flip_keys_config_t *c)
{
    if (!c) return;
    flip_keys_config_t next = *c;
    config_sanitize(&next);
    bool arp_was = cfg.arp_on != 0;
    cfg = next;
    level_q8 = (int32_t)cfg.level * 256 / 100;
    arp_recalc();
    if (cfg.arp_on && !arp_was) {
        /* Held notes stop sounding directly; arp takes over
         * from the next sample (first step immediate). */
        for (int i = 0; i < FLIP_KEYS_VOICES; i++)
            if (voices[i].env > 0 && !voices[i].arp)
                voices[i].releasing = 1;
        arp_counter = 0;
        arp_seq_pos = 0;
        arp_dir = 1;
    } else if (!cfg.arp_on && arp_was) {
        for (int i = 0; i < FLIP_KEYS_VOICES; i++)
            if (voices[i].env > 0 && voices[i].arp)
                voices[i].releasing = 1;
        arp_last_note = -1;
        /* Still-held notes sound directly again. */
        for (int i = 0; i < held_count; i++) {
            uint8_t n = held_order[i];
            if (held_vel[n]) trigger_note(n, held_vel[n], false);
        }
    }
}
const flip_keys_config_t *flip_keys_config(void) { return &cfg; }
const char *flip_keys_timbre_name(uint8_t t)
{ return t < FLIP_KEYS_TIMBRE_COUNT ? timbres[t].name : "?"; }
const char *flip_keys_mode_name(uint8_t m)
{
    static const char *names[FLIP_KEYS_MODE_COUNT] = {
        "SINGLE", "SPLIT", "LAYER"
    };
    return m < FLIP_KEYS_MODE_COUNT ? names[m] : "?";
}
const char *flip_keys_arp_mode_name(uint8_t m)
{
    static const char *names[FLIP_KEYS_ARP_MODE_COUNT] = {
        "UP", "DOWN", "UP-DN", "RAND", "PLAYED"
    };
    return m < FLIP_KEYS_ARP_MODE_COUNT ? names[m] : "?";
}
const char *flip_keys_div_name(uint8_t d)
{
    static const char *names[FLIP_KEYS_DIV_COUNT] = {
        "1/4", "1/8", "1/8T", "1/16", "1/16T", "1/32"
    };
    return d < FLIP_KEYS_DIV_COUNT ? names[d] : "?";
}
void flip_keys_set_tempo(uint16_t bpm)
{
    if (bpm < 40) bpm = 40;
    if (bpm > 240) bpm = 240;
    if (bpm == tempo_bpm) return; /* per-block app feed */
    tempo_bpm = bpm;
    arp_recalc();
}
void flip_keys_init(void)
{
    memset(voices, 0, sizeof(voices));
    memset(held_vel, 0, sizeof(held_vel));
    memset(held_sustained, 0, sizeof(held_sustained));
    held_count = 0;
    sustain_down = false;
    bend_mult_q16 = 65536u;
    tick = 0;
    tempo_bpm = 120;
    arp_counter = 0;
    arp_seq_pos = 0;
    arp_dir = 1;
    arp_last_note = -1;
    arp_last_step = 0;
    arp_rng = 0x4B455953u; /* "KEYS" */
    flip_keys_config_default(&cfg);
    dedicated_render = false;
    level_q8 = 256;
    arp_recalc();
}
void flip_keys_set_dedicated(bool on) { dedicated_render = on; }
bool flip_keys_dedicated(void) { return dedicated_render; }
uint8_t flip_keys_active(void)
{ uint8_t n = 0; for (int i = 0; i < FLIP_KEYS_VOICES; i++) if (voices[i].env > 0) n++; return n; }
void flip_keys_status(flip_keys_status_t *out)
{
    if (!out) return;
    out->active = flip_keys_active();
    out->held = held_count;
    out->arp_note = arp_last_note;
    out->arp_step = arp_last_step;
    out->arp_steps = (uint8_t)(held_count * cfg.arp_oct);
    out->bpm = tempo_bpm;
    out->step_samples = arp_step_len;
}

static voice_t *alloc_voice(uint8_t note, uint8_t layer, bool arp)
{
    voice_t *v = NULL;
    for (int i = 0; i < FLIP_KEYS_VOICES; i++)
        if (voices[i].env > 0 && voices[i].note == note &&
            voices[i].layer == layer && voices[i].arp == (arp ? 1 : 0))
            v = &voices[i];
    if (!v) for (int i = 0; i < FLIP_KEYS_VOICES; i++)
        if (voices[i].env == 0) { v = &voices[i]; break; }
    if (!v) { /* steal quietest */
        v = &voices[0];
        for (int i = 1; i < FLIP_KEYS_VOICES; i++)
            if (voices[i].env < v->env) v = &voices[i];
    }
    return v;
}
static void start_voice(uint8_t note, uint8_t vel, uint8_t timbre,
                        uint8_t layer, int32_t gain_pct, bool arp)
{
    const timbre_t *t = &timbres[timbre];
    voice_t *v = alloc_voice(note, layer, arp);
    v->note = note; v->vel = vel; v->held = 1; v->sustained = 0;
    v->layer = layer; v->arp = arp ? 1 : 0; v->timbre = timbre;
    v->releasing = 0; v->phase = 0; v->inc = phase_inc[note];
    v->age = ++tick;
    v->env_peak = (int32_t)vel * vel * 128; /* vel^2/2 in Q8 */
    v->env_sustain = v->env_peak * t->sustain_pct / 100;
    v->attack_step = t->attack
        ? (v->env_peak / t->attack + 1) : 0;
    v->env = t->attack ? 0 : v->env_peak;
    if (t->attack && v->env == 0) v->env = 1; /* active marker */
    v->index = (int32_t)vel * 6 * t->index_pct / 100;
    v->gain_q8 = gain_pct * (int32_t)t->gain_pct * 256 / 10000;
    v->gate_left = arp
        ? (arp_step_len * (uint32_t)cfg.arp_gate) / 100u : 0;
    if (arp && v->gate_left < 128u) v->gate_left = 128u;
}
/* Route one note through SINGLE/SPLIT/LAYER. */
static void trigger_note(uint8_t note, uint8_t vel, bool arp)
{
    if (cfg.mode == FLIP_KEYS_LAYER) {
        start_voice(note, vel, cfg.timbre_a, 0, 100, arp);
        if (cfg.balance > 0)
            start_voice(note, vel, cfg.timbre_b, 1, cfg.balance, arp);
    } else if (cfg.mode == FLIP_KEYS_SPLIT && note < cfg.split_note) {
        start_voice(note, vel, cfg.timbre_b, 1, cfg.balance, arp);
    } else {
        start_voice(note, vel, cfg.timbre_a, 0, 100, arp);
    }
}
static void release_note(uint8_t note, bool arp_only)
{
    for (int i = 0; i < FLIP_KEYS_VOICES; i++)
        if (voices[i].env > 0 && voices[i].note == note &&
            (!arp_only || voices[i].arp)) {
            voices[i].held = 0;
            if (sustain_down && !voices[i].arp)
                voices[i].sustained = 1;
            else
                voices[i].releasing = 1;
        }
}
void flip_keys_note_on(uint8_t note, uint8_t velocity)
{
    if (note > 127 || velocity == 0) {
        if (note <= 127) flip_keys_note_off(note);
        return;
    }
    if (!held_vel[note]) {
        if (held_count < KEYS_HELD_MAX)
            held_order[held_count++] = note;
        if (cfg.arp_on && held_count == 1) {
            arp_counter = 0; /* first step immediate */
            arp_seq_pos = 0;
            arp_dir = 1;
        }
    }
    held_vel[note] = velocity;
    held_sustained[note] = 0;
    if (!cfg.arp_on) trigger_note(note, velocity, false);
}
void flip_keys_note_off(uint8_t note)
{
    if (note > 127) return;
    if (sustain_down) {
        held_sustained[note] = 1;
    } else {
        held_vel[note] = 0;
        for (int i = 0; i < held_count; i++)
            if (held_order[i] == note) {
                memmove(&held_order[i], &held_order[i + 1],
                        (size_t)(held_count - i - 1));
                held_count--;
                break;
            }
        if (held_count == 0) arp_last_note = -1;
    }
    if (!cfg.arp_on) release_note(note, false);
}
void flip_keys_sustain(bool down)
{
    sustain_down = down;
    if (down) return;
    for (int n = 0; n < 128; n++)
        if (held_sustained[n]) {
            held_sustained[n] = 0;
            held_vel[n] = 0;
            for (int i = 0; i < held_count; i++)
                if (held_order[i] == n) {
                    memmove(&held_order[i], &held_order[i + 1],
                            (size_t)(held_count - i - 1));
                    held_count--;
                    break;
                }
            if (!cfg.arp_on) release_note((uint8_t)n, false);
        }
    if (held_count == 0) arp_last_note = -1;
    for (int i = 0; i < FLIP_KEYS_VOICES; i++)
        if (voices[i].sustained && !voices[i].held) {
            voices[i].sustained = 0;
            voices[i].releasing = 1;
        }
}
void flip_keys_pitch_bend(int16_t bend)
{
    if (bend > 8191) bend = 8191;
    if (bend < -8192) bend = -8192;
    /* +-2 semitones: ratio = 2^(bend/49152). Integer exp via
     * series on x = bend*ln2/49152 in Q16 (|x| <= 0.116):
     * 1 + x + x^2/2 + x^3/6 is exact to <1e-6 here. */
    int32_t x = (int32_t)(((int64_t)bend * 45426) / 49152);
    int64_t x2 = ((int64_t)x * x) >> 16;
    int64_t x3 = (x2 * x) >> 16;
    bend_mult_q16 = (uint32_t)(65536 + x + x2 / 2 + x3 / 6);
}
void flip_keys_all_off(void)
{
    for (int i = 0; i < FLIP_KEYS_VOICES; i++)
        voices[i].releasing = 1;
    memset(held_vel, 0, sizeof(held_vel));
    memset(held_sustained, 0, sizeof(held_sustained));
    held_count = 0;
    sustain_down = false;
    arp_last_note = -1;
}

/* One arp step: pick the sequence note and trigger it. The
 * sequence is held notes (sorted, or as-played) repeated over
 * arp_oct octaves; notes past 127 wrap down an octave instead
 * of vanishing (documented in docs/keys.md). */
static void arp_trigger(void)
{
    if (held_count == 0) return;
    uint8_t sorted[KEYS_HELD_MAX];
    uint8_t n = held_count;
    if (cfg.arp_mode == FLIP_KEYS_ARP_PLAYED) {
        memcpy(sorted, held_order, n);
    } else {
        memcpy(sorted, held_order, n);
        for (int i = 1; i < n; i++) { /* insertion sort */
            uint8_t v = sorted[i];
            int j = i - 1;
            while (j >= 0 && sorted[j] > v) {
                sorted[j + 1] = sorted[j];
                j--;
            }
            sorted[j + 1] = v;
        }
    }
    uint32_t total = (uint32_t)n * cfg.arp_oct;
    uint32_t pos;
    switch (cfg.arp_mode) {
    case FLIP_KEYS_ARP_DOWN:
        pos = total - 1u - (arp_seq_pos % total);
        arp_seq_pos++;
        break;
    case FLIP_KEYS_ARP_UPDOWN:
        if (total == 1) { pos = 0; break; }
        pos = arp_seq_pos;
        arp_seq_pos = (uint32_t)((int32_t)arp_seq_pos + arp_dir);
        if (arp_seq_pos >= total - 1u) arp_dir = -1;
        if (arp_seq_pos == 0) arp_dir = 1;
        if (pos >= total) pos = total - 1u;
        break;
    case FLIP_KEYS_ARP_RANDOM:
        arp_rng = arp_rng * 1664525u + 1013904223u;
        pos = (arp_rng >> 16) % total;
        break;
    default: /* UP / PLAYED */
        pos = arp_seq_pos % total;
        arp_seq_pos++;
        break;
    }
    uint8_t base = sorted[pos % n];
    int note = (int)base + 12 * (int)(pos / n);
    while (note > 127) note -= 12;
    arp_last_note = (int16_t)note;
    arp_last_step = (uint8_t)pos;
    trigger_note((uint8_t)note, held_vel[base], true);
}

void flip_keys_audio(int16_t *out_l, int16_t *out_r, uint32_t nframes)
{
    if (!out_l || !out_r) return;
    /* Idle fast path: no sounding voice and no arp pool means
     * silence; skip the per-sample voice scan entirely (the
     * common case while playing guitar). */
    if (held_count == 0 && flip_keys_active() == 0) return;
    for (uint32_t n = 0; n < nframes; n++) {
        if (cfg.arp_on && held_count > 0) {
            if (arp_counter == 0) {
                arp_trigger();
                arp_counter = arp_step_len;
            }
            arp_counter--;
        }
        int32_t mix = 0, mix_l = 0, mix_r = 0;
        for (int i = 0; i < FLIP_KEYS_VOICES; i++) {
            voice_t *v = &voices[i];
            if (v->env <= 0) continue;
            const timbre_t *t = &timbres[v->timbre];
            uint32_t inc = v->inc;
            if (bend_mult_q16 != 65536u)
                inc = (uint32_t)(((uint64_t)inc * bend_mult_q16) >> 16);
            v->phase += inc;
            uint32_t mod_phase = (uint32_t)(((uint64_t)v->phase *
                t->mod_num) / t->mod_den);
            int32_t mod = sine_at(mod_phase);
            uint32_t ph = v->phase +
                ((uint32_t)((mod * v->index) >> 8) << 16);
            int32_t s = sine_at(ph);
            if (t->harm2_q8)
                s += (sine_at(ph * 2u) * t->harm2_q8) >> 8;
            if (t->harm3_q8)
                s += (sine_at(ph * 3u) * t->harm3_q8) >> 8;
            if (t->detune_q8) {
                uint32_t dph = (uint32_t)(((uint64_t)ph * 257u) >> 8);
                s += (sine_at(dph) * t->detune_q8) >> 8;
            }
            int32_t norm = 256 + (t->harm2_q8 > 0 ? t->harm2_q8 : 0) +
                           (t->harm3_q8 > 0 ? t->harm3_q8 : 0) +
                           t->detune_q8;
            s = (s * 256) / norm; /* s may be negative */
            int32_t vs = (int32_t)(((int64_t)s * v->env >> 23) *
                                   v->gain_q8 >> 8);
            mix += vs;
            if (dedicated_render) {
                /* Keyboard pan: +-96/256 around middle C. */
                int32_t pan = ((int32_t)v->note - 60) * 4;
                if (pan > 96) pan = 96;
                if (pan < -96) pan = -96;
                mix_l += vs * (256 - pan) >> 8;
                mix_r += vs * (256 + pan) >> 8;
            }
            if (v->index > t->index_floor) {
                v->index -= v->index >> t->index_decay;
                if (v->index < t->index_floor)
                    v->index = t->index_floor;
            }
            if (v->arp && !v->releasing && v->gate_left > 0 &&
                --v->gate_left == 0)
                v->releasing = 1;
            if (v->releasing) {
                int32_t d = v->env >> t->release;
                v->env -= d ? d : 1; /* shift>=12 would stall */
                if (v->env < 2048) v->env = 0;
            } else if (v->attack_step) {
                v->env += v->attack_step;
                if (v->env >= v->env_peak) {
                    v->env = v->env_peak;
                    v->attack_step = 0;
                }
            } else if (v->env > v->env_sustain) {
                int32_t d = (v->env - v->env_sustain) >> t->env_decay;
                v->env -= d ? d : 1;
                if (v->env_sustain == 0 && v->env < 8192)
                    v->env = 0;
            }
        }
        if (!mix) continue;
        if (!dedicated_render) { mix_l = mix; mix_r = mix; }
        mix_l = mix_l * level_q8 >> 8;
        mix_r = mix_r * level_q8 >> 8;
        /* Soft ceiling: dense chords compress instead of clipping. */
        if (mix_l > 16000) mix_l = 16000 + (mix_l - 16000) / 8;
        else if (mix_l < -16000) mix_l = -16000 + (mix_l + 16000) / 8;
        if (mix_r > 16000) mix_r = 16000 + (mix_r - 16000) / 8;
        else if (mix_r < -16000) mix_r = -16000 + (mix_r + 16000) / 8;
        int32_t l = out_l[n] + mix_l, r = out_r[n] + mix_r;
        out_l[n] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
        out_r[n] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
}
