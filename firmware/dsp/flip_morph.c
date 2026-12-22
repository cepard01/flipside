/*
 * flip_morph.c — A<->B morph implementation (original).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_morph.h"
#include <string.h>
#define FS 44118u
#define Q16_ONE 65536

static int32_t clamp_pos(int64_t v){
    if (v < 0) return 0;
    if (v > Q16_ONE) return Q16_ONE;
    return (int32_t)v;
}
void flip_morph_init(flip_morph_t *m,const flip_fx_params_t *a,const flip_fx_params_t *b){
    memset(m,0,sizeof(*m)); m->a=*a; m->b=*b;
    m->ramp_ms=1200; m->auto_bpm=120; m->midi_cc=0xFF; m->ramp_dir=1;
    m->last_applied_q16=-1;
}
void flip_morph_set_sides(flip_morph_t *m,const flip_fx_params_t *a,const flip_fx_params_t *b){
    m->a=*a; m->b=*b; m->last_applied_q16=-1;
}
void flip_morph_set_knob(flip_morph_t *m,uint32_t permille){
    if(permille>1000) permille=1000;
    m->mode=FLIP_MORPH_MANUAL; m->hold_active=false;
    m->pos_q16=(int32_t)((permille*Q16_ONE)/1000);
}
void flip_morph_hold(flip_morph_t *m,bool held){
    if(held && !m->hold_active){
        m->mode=FLIP_MORPH_RAMP;
        m->ramp_dir=(m->pos_q16<Q16_ONE/2)?1:-1; /* head to opposite side */
    }
    m->hold_active=held;
}
void flip_morph_set_ramp_ms(flip_morph_t *m,uint32_t ms){
    if (ms < 50) ms = 50;
    if (ms > 10000) ms = 10000;
    m->ramp_ms = ms;
}
void flip_morph_set_auto(flip_morph_t *m,bool enabled,uint16_t bpm){
    if (bpm < 30) bpm = 30;
    if (bpm > 300) bpm = 300;
    m->auto_bpm = bpm;
    m->mode=enabled?FLIP_MORPH_AUTO:FLIP_MORPH_MANUAL;
    if(enabled) m->auto_phase=0;
}
void flip_morph_midi_learn(flip_morph_t *m,bool learn){ m->midi_learn=learn; }
bool flip_morph_midi_cc(flip_morph_t *m,uint8_t cc,uint8_t value){
    if(m->midi_learn){ m->midi_cc=cc; m->midi_learn=false; }
    if(cc!=m->midi_cc) return false;
    if(value>127) value=127;
    m->mode=FLIP_MORPH_MANUAL; m->hold_active=false;
    m->pos_q16=(int32_t)(((uint32_t)value*Q16_ONE)/127);
    return true;
}
bool flip_morph_advance(flip_morph_t *m,uint32_t nframes){
    if(m->mode==FLIP_MORPH_RAMP && m->hold_active){
        int64_t step=((int64_t)Q16_ONE*nframes*1000)/((int64_t)m->ramp_ms*FS);
        if(step<1) step=1;
        m->pos_q16=clamp_pos((int64_t)m->pos_q16+m->ramp_dir*step);
        if(m->pos_q16==0||m->pos_q16==Q16_ONE) m->hold_active=false;
    } else if(m->mode==FLIP_MORPH_AUTO){
        /* One full A->B->A cycle per 4 beats (one bar). */
        uint32_t cycle=(FS*60u*4u)/m->auto_bpm;
        m->auto_phase=(m->auto_phase+nframes)%cycle;
        uint32_t half=cycle/2;
        uint32_t ph=m->auto_phase;
        /* Smooth triangle (raised edges via quadratic ease). */
        uint32_t tri=(ph<half)?(ph*Q16_ONE)/half:((cycle-ph)*Q16_ONE)/half;
        /* ease: t*t*(3-2t) in Q16 */
        int64_t t=tri;
        m->pos_q16=(int32_t)((t*t*(3*Q16_ONE-2*t))>>32);
    }
    /* Smoothing: ~12 ms time constant at block rate, no zipper noise.
     * coeff per frame approx 1/512; scale by block length. */
    int32_t diff=m->pos_q16-m->smooth_q16;
    int32_t step=(int32_t)(((int64_t)diff*(int64_t)nframes)/512);
    if(step==0 && diff!=0) step=(diff>0)?1:-1;
    m->smooth_q16=clamp_pos((int64_t)m->smooth_q16+step);
    if(m->smooth_q16!=m->last_applied_q16){
        /* Re-apply when moved >= ~0.4% or reached an endpoint. */
        int32_t d=m->smooth_q16-m->last_applied_q16; if(d<0)d=-d;
        if(d>=256||m->smooth_q16==0||m->smooth_q16==Q16_ONE||m->last_applied_q16<0){
            m->last_applied_q16=m->smooth_q16; return true;
        }
    }
    return false;
}
static uint8_t lerp_u8(uint8_t a,uint8_t b,int32_t t_q16){
    return (uint8_t)(((int32_t)a*(Q16_ONE-t_q16)+(int32_t)b*t_q16)>>16);
}
void flip_morph_current_params(const flip_morph_t *m,flip_fx_params_t *out){
    int32_t t=m->smooth_q16;
    const flip_fx_params_t *a=&m->a,*b=&m->b;
    if(t<=0){ *out=*a; return; }
    if(t>=Q16_ONE){ *out=*b; return; }
    *out=*a;
    /* Discrete fields switch at the midpoint. */
    const flip_fx_params_t *disc=(t>=Q16_ONE/2)?b:a;
    out->enabled=disc->enabled; out->drive_model=disc->drive_model;
    out->dither=disc->dither;
    out->input_gain=lerp_u8(a->input_gain,b->input_gain,t);
    out->gate=lerp_u8(a->gate,b->gate,t);
    out->comp=lerp_u8(a->comp,b->comp,t);
    out->drive=lerp_u8(a->drive,b->drive,t);
    out->bass=lerp_u8(a->bass,b->bass,t);
    out->mid=lerp_u8(a->mid,b->mid,t);
    out->treble=lerp_u8(a->treble,b->treble,t);
    out->eq_low=lerp_u8(a->eq_low,b->eq_low,t);
    out->eq_mid=lerp_u8(a->eq_mid,b->eq_mid,t);
    out->eq_high=lerp_u8(a->eq_high,b->eq_high,t);
    out->delay_ms=(uint16_t)(((int32_t)a->delay_ms*(Q16_ONE-t)+
                              (int32_t)b->delay_ms*t)>>16);
    out->delay_fb=lerp_u8(a->delay_fb,b->delay_fb,t);
    out->delay_mix=lerp_u8(a->delay_mix,b->delay_mix,t);
    out->reverb_mix=lerp_u8(a->reverb_mix,b->reverb_mix,t);
    out->reverb_decay=lerp_u8(a->reverb_decay,b->reverb_decay,t);
    out->master=lerp_u8(a->master,b->master,t);
}
uint32_t flip_morph_permille(const flip_morph_t *m){
    return (uint32_t)((m->smooth_q16*1000)/Q16_ONE);
}
