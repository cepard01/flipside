/* flip_keys.c - KEYS FM electric piano (see flip_keys.h).
 * Two-operator FM: modulator at 14x fundamental with fast-decaying
 * index ( tine attack ) over a sine carrier, exponential amp decay,
 * release on note-off unless sustain pedal holds it. All integer;
 * phase tables generated for 44118 Hz. License: GPL-3.0-only. */
#include "flip_keys.h"
#include <string.h>
typedef struct {
    uint8_t note, vel, held, sustained;
    uint32_t phase, inc, age;
    int32_t env;      /* amplitude Q8, peak ~16000<<8 */
    int32_t index;    /* FM index Q8, decays fast */
    uint8_t releasing;
} voice_t;
static voice_t voices[FLIP_KEYS_VOICES];
static bool sustain_down;
static int32_t bend_q8; /* pitch multiplier offset, Q8 semitone-ish */
static uint32_t tick;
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
void flip_keys_init(void)
{ memset(voices,0,sizeof(voices)); sustain_down=false; bend_q8=0; tick=0; }
uint8_t flip_keys_active(void)
{ uint8_t n=0; for(int i=0;i<FLIP_KEYS_VOICES;i++) if(voices[i].env>0) n++; return n; }
void flip_keys_note_on(uint8_t note,uint8_t velocity)
{
    if(note>127||velocity==0) { if(note<=127) flip_keys_note_off(note); return; }
    voice_t *v=NULL;
    for(int i=0;i<FLIP_KEYS_VOICES;i++)
        if(voices[i].env>0&&voices[i].note==note) v=&voices[i];
    if(!v) for(int i=0;i<FLIP_KEYS_VOICES;i++)
        if(voices[i].env==0) { v=&voices[i]; break; }
    if(!v) { /* steal quietest, then oldest */
        v=&voices[0];
        for(int i=1;i<FLIP_KEYS_VOICES;i++)
            if(voices[i].env<v->env) v=&voices[i];
    }
    v->note=note; v->vel=velocity; v->held=1; v->sustained=0;
    v->releasing=0; v->phase=0; v->inc=phase_inc[note]; v->age=++tick;
    v->env=(int32_t)velocity*velocity*128; /* vel^2/2 in Q8 */
    v->index=velocity*6; /* Q8 index up to ~3.0 */
}
void flip_keys_note_off(uint8_t note)
{
    for(int i=0;i<FLIP_KEYS_VOICES;i++)
        if(voices[i].env>0&&voices[i].note==note) {
            voices[i].held=0;
            if(sustain_down) voices[i].sustained=1;
            else voices[i].releasing=1;
        }
}
void flip_keys_sustain(bool down)
{
    sustain_down=down;
    if(!down) for(int i=0;i<FLIP_KEYS_VOICES;i++)
        if(voices[i].sustained&&!voices[i].held) {
            voices[i].sustained=0; voices[i].releasing=1;
        }
}
void flip_keys_pitch_bend(int16_t bend)
{
    if(bend>8191) bend=8191;
    if(bend<-8192) bend=-8192;
    bend_q8=(int32_t)bend/16; /* +-512 = +-2 semitones in Q8 ratio approx */
}
void flip_keys_all_off(void)
{ for(int i=0;i<FLIP_KEYS_VOICES;i++) voices[i].releasing=1; sustain_down=false; }
void flip_keys_audio(int16_t *out_l,int16_t *out_r,uint32_t nframes)
{
    if(!out_l||!out_r) return;
    for(uint32_t n=0;n<nframes;n++) {
        int32_t mix=0;
        for(int i=0;i<FLIP_KEYS_VOICES;i++) {
            voice_t *v=&voices[i];
            if(v->env<=0) continue;
            uint32_t inc=v->inc;
            if(bend_q8) inc=(uint32_t)((int64_t)inc*(256+bend_q8/8)/256);
            v->phase+=inc;
            /* modulator 14x, index decays ~64 ms to a mellow body */
            int32_t mod=sine_at(v->phase*14u);
            uint32_t ph=v->phase+((uint32_t)((mod*v->index)>>8)<<16);
            mix+=(int32_t)(((int64_t)sine_at(ph)*v->env)>>23);
            v->index-=v->index>>11; if(v->index<40) v->index=40;
            if(v->releasing) {
                v->env-=v->env>>11; if(v->env<2048) v->env=0;
            } else {
                v->env-=v->env>>17; /* ~3 s EP decay while held */
            }
        }
        if(!mix) continue;
        /* Soft ceiling: dense chords compress instead of clipping. */
        if(mix>16000) mix=16000+(mix-16000)/8;
        else if(mix<-16000) mix=-16000+(mix+16000)/8;
        int32_t l=out_l[n]+mix, r=out_r[n]+mix;
        out_l[n]=(int16_t)(l>32767?32767:l<-32768?-32768:l);
        out_r[n]=(int16_t)(r>32767?32767:r<-32768?-32768:r);
    }
}
