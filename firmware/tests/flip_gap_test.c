/*
 * flip_gap_test.c — UltraRig gap-map equivalents
 * (docs/ultrarig-gap-map.md): freeze pad, doubler MOD model,
 * relieve (drive 1x), USB capture dry/wet/split, safe-mode
 * boot counter + watchdog deadline model. Standalone: DSP
 * chain + USB rings + safemode model, no app/UI.
 * License: GPL-3.0-only
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "flip_fx.h"
#include "flip_usb.h"
#include "flip_safemode.h"
#include "flip_param.h"

static int failures;
#define CHECK(cond, msg) do { \
    if (cond) { printf("  ok: %s\n", msg); } \
    else { printf("  FAIL: %s\n", msg); failures++; } \
} while (0)

static flip_fx_chain_t fx;
static flip_fx_params_t base_params(void)
{
    flip_fx_params_t p;
    memset(&p, 0, sizeof(p));
    p.enabled = FLIP_FX_DRIVE | FLIP_FX_AMP | FLIP_FX_CAB;
    p.input_gain = 50; p.drive = 60; p.drive_model = FLIP_DRIVE_OD;
    p.bass = p.mid = p.treble = 50;
    p.eq_low = p.eq_mid = p.eq_high = 50;
    p.delay_ms = 300; p.master = 80;
    p.mod_rate = 40; p.mod_depth = 70; p.mod_mix = 80;
    for (int i = 0; i < 8; i++) p.order[i] = (uint8_t)i;
    return p;
}
static void run_sine(uint32_t frames, double freq, double amp,
                     int16_t *ol, int16_t *or_)
{
    static uint32_t phase;
    for (uint32_t base = 0; base < frames; base += 32) {
        int16_t il[32], ir[32], xl[32], xr[32];
        for (int i = 0; i < 32; i++) {
            double t = (double)(phase + base + i) / 44118.0;
            il[i] = ir[i] = (int16_t)(sin(2.0 * 3.141592653589793 *
                                          freq * t) * amp);
        }
        flip_fx_process(&fx, il, ir, xl, xr, 32);
        if (ol) memcpy(ol + base, xl, 32 * sizeof(int16_t));
        if (or_) memcpy(or_ + base, xr, 32 * sizeof(int16_t));
    }
    phase += frames;
}
static double rms(const int16_t *x, uint32_t n)
{
    double acc = 0;
    for (uint32_t i = 0; i < n; i++) acc += (double)x[i] * x[i];
    return sqrt(acc / n);
}

static void run_sine_fixed(uint32_t frames, int16_t *ol, int16_t *or_)
{
    for (uint32_t base = 0; base < frames; base += 32) {
        int16_t il[32], ir[32], xl[32], xr[32];
        for (int i = 0; i < 32; i++) {
            double t = (double)(base + i) / 44118.0;
            il[i] = ir[i] = (int16_t)(sin(2.0 * 3.141592653589793 *
                                          220.0 * t) * 12000.0);
        }
        flip_fx_process(&fx, il, ir, xl, xr, 32);
        memcpy(ol + base, xl, 32 * sizeof(int16_t));
        memcpy(or_ + base, xr, 32 * sizeof(int16_t));
    }
}

static double goertzel(const int16_t *x, uint32_t n, double freq)
{
    double w = 2.0 * 3.141592653589793 * freq / 44118.0;
    double cw = cos(w), coeff = 2.0 * cw;
    double s0 = 0, s1 = 0, s2 = 0;
    for (uint32_t i = 0; i < n; i++) {
        s0 = x[i] + coeff * s1 - s2;
        s2 = s1; s1 = s0;
    }
    double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    return sqrt(power > 0 ? power : 0) / (n / 2.0);
}
/* Fresh chain + explicit-phase sine probe (deterministic). */
static void render_probe(const flip_fx_params_t *p, double freq,
                         double amp, uint32_t frames,
                         int16_t *ol, int16_t *or_)
{
    flip_fx_init(&fx, p);
    for (uint32_t base = 0; base < frames; base += 32) {
        int16_t il[32], xl[32], xr[32];
        for (int i = 0; i < 32; i++)
            il[i] = (int16_t)(sin(2.0 * 3.141592653589793 *
                freq * (base + i) / 44118.0) * amp);
        flip_fx_process(&fx, il, il, xl, xr, 32);
        memcpy(ol + base, xl, 32 * sizeof(int16_t));
        if (or_) memcpy(or_ + base, xr, 32 * sizeof(int16_t));
    }
}

int main(void)
{
    printf("flip_gap_test\n");

    /* ---- Freeze: capture, sustain over silence, release ---- */
    {
        flip_fx_params_t p = base_params();
        flip_fx_init(&fx, &p);
        run_sine(44118 / 4, 220.0, 12000.0, NULL, NULL);
        flip_fx_freeze_set(&fx, true);
        CHECK(flip_fx_freeze_active(&fx), "freeze active on press");
        run_sine(FLIP_FX_FREEZE_FRAMES + 4096, 220.0, 12000.0,
                 NULL, NULL);
        /* Input stops; the pad must keep sounding. */
        static int16_t ol[8192], orr[8192];
        int16_t sil[32] = {0};
        for (uint32_t base = 0; base < 8192; base += 32)
            flip_fx_process(&fx, sil, sil, ol + base, orr + base, 32);
        double pad = rms(ol + 4096, 4096);
        CHECK(pad > 300.0, "freeze pad sustains over silence");
        flip_fx_freeze_set(&fx, false);
        for (uint32_t base = 0; base < 8192; base += 32)
            flip_fx_process(&fx, sil, sil, ol + base, orr + base, 32);
        double after = rms(ol + 4096, 4096);
        CHECK(after < pad * 0.2, "freeze release fades the pad out");
        CHECK(!flip_fx_freeze_active(&fx),
              "freeze inactive after release fade");
    }

    /* ---- Doubler: widens (L != R), adds energy, bounded ---- */
    {
        flip_fx_params_t p = base_params();
        p.enabled |= FLIP_FX_MOD;
        p.mod_model = FLIP_MOD_DOUBLER;
        flip_fx_init(&fx, &p);
        static int16_t ol[16384], orr[16384];
        run_sine(16384, 330.0, 10000.0, ol, orr);
        double diff = 0;
        for (int i = 8192; i < 16384; i++)
            diff += fabs((double)ol[i] - orr[i]);
        diff /= 8192;
        CHECK(FLIP_MOD_MODEL_COUNT == 13, "MOD models now 13 (SFX set)");
        CHECK(diff > 50.0, "doubler decorrelates L/R (stereo width)");
        CHECK(rms(ol + 8192, 8192) > 500.0, "doubler passes signal");
        /* Rotary/vibrato/shimmer pre-exist: still render. */
        const uint8_t models[2] = { FLIP_MOD_ROTARY, FLIP_MOD_VIBRATO };
        for (int m = 0; m < 2; m++) {
            p.mod_model = models[m];
            flip_fx_init(&fx, &p);
            run_sine(8192, 330.0, 10000.0, ol, orr);
            CHECK(rms(ol + 4096, 4096) > 200.0,
                  m == 0 ? "rotary still renders"
                         : "vibrato still renders");
        }
        p.enabled |= FLIP_FX_REVERB;
        p.reverb_model = FLIP_REVERB_SHIMMER;
        p.reverb_mix = 60; p.reverb_decay = 70;
        flip_fx_init(&fx, &p);
        run_sine(16384, 330.0, 10000.0, ol, orr);
        CHECK(rms(ol + 8192, 8192) > 200.0, "shimmer still renders");
    }

    /* ---- Relieve: 1x drive differs, stays bounded/similar ---- */
    {
        flip_fx_params_t p = base_params();
        p.drive = 85;
        static int16_t a[8192], b[8192], tmp[8192];
        flip_fx_init(&fx, &p);
        run_sine(8192, 196.0, 14000.0, a, tmp);
        flip_fx_init(&fx, &p);
        flip_fx_set_relieve(&fx, true);
        CHECK(flip_fx_relieve(&fx), "relieve flag set");
        run_sine(8192, 196.0, 14000.0, b, tmp);
        double d = 0;
        for (int i = 4096; i < 8192; i++)
            d += fabs((double)a[i] - b[i]);
        d /= 4096;
        CHECK(d > 1.0, "relieve changes the drive path (1x)");
        double ra = rms(a + 4096, 4096), rb = rms(b + 4096, 4096);
        CHECK(rb > ra * 0.5 && rb < ra * 2.0,
              "relieve level stays in the same ballpark");
    }

    /* ---- USB capture modes: wet / dry / split ---- */
    {
        int16_t wet_l[64], wet_r[64], dry_l[64], dry_r[64];
        for (int i = 0; i < 64; i++) {
            wet_l[i] = 1000; wet_r[i] = 2000;
            dry_l[i] = 300; dry_r[i] = 400;
        }
        uint8_t pkt[FLIP_USB_AUDIO_MAX_PACKET];
        flip_usb_audio_reset();
        flip_usb_audio_set_streaming(true, false);
        CHECK(flip_usb_audio_capture_mode() == FLIP_USB_CAPTURE_WET,
              "USB capture defaults to wet");
        flip_usb_audio_capture_push2(wet_l, wet_r, dry_l, dry_r, 64);
        uint16_t n = flip_usb_audio_capture_packet(
            pkt, sizeof(pkt));
        CHECK(n >= 44 * 4 && pkt[0] == (1000 & 0xFF) &&
              pkt[2] == (2000 & 0xFF), "wet mode sends processed");
        flip_usb_audio_set_capture_mode(FLIP_USB_CAPTURE_DRY);
        flip_usb_audio_capture_push2(wet_l, wet_r, dry_l, dry_r, 64);
        /* Drain the wet remainder first. */
        while (flip_usb_audio_capture_packet(pkt, sizeof(pkt)) &&
               pkt[0] == (1000 & 0xFF))
            ;
        CHECK(pkt[0] == (300 & 0xFF) && pkt[2] == (400 & 0xFF),
              "dry mode sends raw input (reamp)");
        flip_usb_audio_reset();
        flip_usb_audio_set_streaming(true, false);
        flip_usb_audio_set_capture_mode(FLIP_USB_CAPTURE_SPLIT);
        flip_usb_audio_capture_push2(wet_l, wet_r, dry_l, dry_r, 64);
        n = flip_usb_audio_capture_packet(pkt, sizeof(pkt));
        CHECK(n >= 44 * 4 && pkt[0] == (1000 & 0xFF) &&
              pkt[2] == (300 & 0xFF), "split mode: L wet, R dry");
        flip_usb_audio_set_capture_mode(99);
        CHECK(flip_usb_audio_capture_mode() == FLIP_USB_CAPTURE_SPLIT,
              "invalid capture mode rejected");
    }

    /* ---- Safe mode + watchdog model ---- */
    {
        flip_safemode_t st;
        CHECK(!flip_safemode_boot(&st, 0, true) &&
              st.fail_streak == 1, "1st faulted boot: streak 1");
        CHECK(!flip_safemode_boot(&st, 1, true) &&
              st.fail_streak == 2, "2nd faulted boot: streak 2");
        CHECK(flip_safemode_boot(&st, 2, true) && st.safe &&
              st.fail_streak == 3, "3rd faulted boot: safe mode");
        CHECK(flip_safemode_boot(&st, 3, true) &&
              st.fail_streak == 3, "streak caps at the limit");
        CHECK(!flip_safemode_boot(&st, 3, false) &&
              st.fail_streak == 0 && !st.safe,
              "clean boot clears the streak");
        flip_safemode_boot(&st, 2, true);
        flip_safemode_clear(&st);
        CHECK(!st.safe && st.fail_streak == 0, "clear resets safe");
        flip_safemode_wdt_arm(&st, 1000);
        flip_safemode_wdt_feed(&st, 1500);
        CHECK(!flip_safemode_wdt_expired(&st, 3400),
              "watchdog fed in time: no expiry");
        CHECK(flip_safemode_wdt_expired(&st, 3600) &&
              st.wdt_missed == 1, "watchdog gap counts one expiry");
        CHECK(!flip_safemode_wdt_expired(&st, 3700),
              "expiry counted once, not per poll");
    }

    /* ---- Whammy + retune (continuous pitch, dry replaced) ---- */
    {
        flip_pitch_params_t pc = {1, FLIP_PITCH_WHAMMY, 100, 0, 0,
                                  50, -2};
        static flip_pitch_t pt;
        flip_pitch_init(&pt, &pc);
        CHECK(pt.semitones_x100 == 600,
              "whammy bend 50 = +6.00 semitones");
        pc.bend = 100;
        flip_pitch_set_params(&pt, &pc);
        CHECK(pt.semitones_x100 == 1200 && pt.semitones == 12,
              "whammy bend 100 = +12 semitones");
        CHECK(flip_pitch_replaces_dry(FLIP_PITCH_WHAMMY) &&
              flip_pitch_replaces_dry(FLIP_PITCH_RETUNE) &&
              !flip_pitch_replaces_dry(FLIP_PITCH_OCT_UP),
              "whammy/retune replace dry, harmony does not");
        for (int i = 0; i < 8192; i++)
            (void)flip_pitch_process(&pt, FLIP_Q21_ONE / 2);
        CHECK(flip_pitch_dry_gain_q21(&pt) < FLIP_Q21_ONE / 16,
              "whammy mix 100 suppresses dry");
        pc.mode = FLIP_PITCH_RETUNE; pc.retune = -2;
        flip_pitch_set_params(&pt, &pc);
        CHECK(pt.semitones_x100 == -200,
              "retune -2 semitones (whole step down)");
        /* Through the chain: retuned output sounds, bounded. */
        flip_fx_params_t p = base_params();
        p.pitch = pc;
        flip_fx_init(&fx, &p);
        static int16_t ol[16384], orr[16384];
        run_sine(16384, 220.0, 10000.0, ol, orr);
        CHECK(rms(ol + 8192, 8192) > 300.0,
              "retune renders through chain");
        /* PW extension round-trip via preset record. */
        static flip_preset_data_t pd, pd2;
        static uint8_t rec[FLIP_PRESET_SERIAL_SIZE];
        memset(&pd, 0, sizeof(pd));
        memcpy(pd.name, "WHAM", 5);
        pd.fx = p; pd.fx_b = p;
        for (int i = 0; i < FLIP_SCENE_COUNT; i++)
            pd.scenes[i] = p;
        pd.fx.pitch.bend = 37; pd.fx.pitch.retune = -4;
        CHECK(flip_preset_serialize(&pd, rec, sizeof(rec)) ==
                  FLIP_PRESET_SERIAL_SIZE &&
              rec[400] == 'P' && rec[401] == 'W' &&
              flip_preset_deserialize(&pd2, rec, sizeof(rec)) == 0 &&
              pd2.fx.pitch.bend == 37 &&
              pd2.fx.pitch.retune == -4,
              "bend/retune persist in PW extension");
    }

    /* ---- Obi wah: random jump per LFO cycle, deterministic ---- */
    {
        flip_fx_params_t p = base_params();
        p.enabled |= FLIP_FX_MOD;
        p.mod_model = FLIP_MOD_OBI_WAH;
        p.mod_rate = 90; /* ~4.8 Hz jumps */
        static int16_t a[32768], b[32768], tmp[32768];
        /* Identical input both runs (run_sine phase is
         * continuous, so generate the probe explicitly) and
         * sample the jump target along the way. */
        int32_t targets[8]; int ntargets = 0;
        for (int run = 0; run < 2; run++) {
            flip_fx_init(&fx, &p);
            for (uint32_t base = 0; base < 32768; base += 32) {
                int16_t il[32], xl[32], xr[32];
                for (int i = 0; i < 32; i++)
                    il[i] = (int16_t)(sin(2.0 * 3.141592653589793 *
                        440.0 * (base + i) / 44118.0) * 10000.0);
                flip_fx_process(&fx, il, il, xl, xr, 32);
                memcpy((run ? b : a) + base, xl,
                       32 * sizeof(int16_t));
                if (run == 0 && base % 4096 == 0 && ntargets < 8)
                    targets[ntargets++] = fx.obi_f_target;
            }
        }
        (void)tmp;
        CHECK(memcmp(a, b, sizeof(a)) == 0,
              "obi wah deterministic (seeded LCG)");
        CHECK(rms(a + 8192, 8192) > 200.0, "obi wah renders");
        int distinct = 0;
        for (int i = 0; i < ntargets; i++) {
            bool seen = false;
            for (int j = 0; j < i; j++)
                if (targets[j] == targets[i]) seen = true;
            if (!seen) distinct++;
        }
        CHECK(distinct >= 3,
              "obi wah jumps to random steps per cycle");
    }

    /* ---- SFX set: ring mod / bitcrusher / slicer / lo-fi ----
     * Appended MOD IDs 9..12 (docs/openpocket-gap-map.md),
     * original DSP on RATE/DEPTH/MIX, no new chain state. */
    {
        CHECK(FLIP_MOD_RING_MOD == 9 &&
              FLIP_MOD_BITCRUSHER == 10 &&
              FLIP_MOD_SLICER == 11 &&
              FLIP_MOD_LOFI_RADIO == 12,
              "SFX model IDs appended 9..12");
        static int16_t ol[100352], orr[100352];
        flip_fx_params_t p = base_params();
        p.enabled = FLIP_FX_MOD; /* isolate the MOD block */
        p.mod_mix = 100;

        /* Ring mod: RATE 75 -> carrier ~216 Hz; 440 Hz input
         * must move energy to ~224/656 Hz sidebands and
         * suppress the fundamental at full depth. */
        p.mod_model = FLIP_MOD_RING_MOD;
        p.mod_rate = 75; p.mod_depth = 100;
        render_probe(&p, 440.0, 12000.0, 32768, ol, orr);
        double fund = goertzel(ol + 16384, 16384, 440.0);
        double lo_sb = goertzel(ol + 16384, 16384, 224.0);
        double hi_sb = goertzel(ol + 16384, 16384, 656.0);
        printf("  info: ring fund %.0f sidebands %.0f/%.0f\n",
               fund, lo_sb, hi_sb);
        CHECK(lo_sb > fund * 2.0 && hi_sb > fund * 2.0,
              "ring mod sidebands dominate fundamental");
        CHECK(rms(ol + 16384, 16384) > 500.0 &&
              rms(ol + 16384, 16384) < 20000.0,
              "ring mod audible and bounded");

        /* Bitcrusher: RATE 90 (hold ~52) + DEPTH 100 (2 bits)
         * on 220 Hz: most sample diffs are the slow DC-blocker
         * decay inside a hold (staircase), and odd harmonics
         * jump vs the clean (rate/depth 0) render. */
        p.mod_model = FLIP_MOD_BITCRUSHER;
        p.mod_rate = 90; p.mod_depth = 100;
        render_probe(&p, 220.0, 12000.0, 32768, ol, orr);
        int small = 0;
        for (int i = 16385; i < 32768; i++)
            if (abs((int)ol[i] - ol[i - 1]) < 25) small++;
        double harm = goertzel(ol + 16384, 16384, 660.0) +
                      goertzel(ol + 16384, 16384, 1100.0);
        double cfund = goertzel(ol + 16384, 16384, 220.0);
        p.mod_rate = 0; p.mod_depth = 0;
        render_probe(&p, 220.0, 12000.0, 32768, ol, orr);
        double clean_harm = goertzel(ol + 16384, 16384, 660.0) +
                            goertzel(ol + 16384, 16384, 1100.0);
        printf("  info: crush small-diff %.2f harm/fund %.2f "
               "clean harm %.0f\n",
               small / 16383.0, harm / (cfund + 1.0), clean_harm);
        CHECK(small > 16383 * 3 / 4,
              "bitcrusher holds samples (staircase)");
        CHECK(harm > clean_harm * 4.0 + 100.0,
              "bitcrusher adds quantization harmonics");

        /* Slicer: RATE 59 -> ~1 Hz pattern cycle, 8 steps;
         * second cycle step 0 open vs step 1 closed. */
        p.mod_model = FLIP_MOD_SLICER;
        p.mod_rate = 59; p.mod_depth = 100;
        render_probe(&p, 440.0, 12000.0, 100352, ol, orr);
        double open_rms = rms(ol + 44184 + 512, 4096);
        double shut_rms = rms(ol + 44184 + 5523 + 512, 4096);
        printf("  info: slicer open %.0f shut %.0f\n",
               open_rms, shut_rms);
        CHECK(open_rms > 1000.0 && shut_rms < open_rms * 0.25,
              "slicer chops closed steps");

        /* Lo-fi radio: RATE 50 band ~210 Hz..1.1 kHz; 1 kHz
         * must pass well above 100 Hz and 8 kHz. */
        p.mod_model = FLIP_MOD_LOFI_RADIO;
        p.mod_rate = 50; p.mod_depth = 20;
        double band_rms[3];
        const double probe_f[3] = { 100.0, 1000.0, 8000.0 };
        for (int f = 0; f < 3; f++) {
            render_probe(&p, probe_f[f], 12000.0, 16384, ol, orr);
            band_rms[f] = rms(ol + 8192, 8192);
        }
        printf("  info: lo-fi rms 100Hz %.0f 1k %.0f 8k %.0f\n",
               band_rms[0], band_rms[1], band_rms[2]);
        CHECK(band_rms[1] > band_rms[0] * 1.25 &&
              band_rms[1] > band_rms[2] * 2.0,
              "lo-fi radio is a mid band-pass");

        /* All four: silence after signal decays (no hiss, no
         * runaway), PID clamps, schema round-trips new IDs. */
        const uint8_t sfx[4] = { FLIP_MOD_RING_MOD,
            FLIP_MOD_BITCRUSHER, FLIP_MOD_SLICER,
            FLIP_MOD_LOFI_RADIO };
        bool decays = true;
        for (int m = 0; m < 4; m++) {
            p.mod_model = sfx[m];
            p.mod_rate = 70; p.mod_depth = 90;
            render_probe(&p, 330.0, 12000.0, 16384, ol, orr);
            int16_t sil[32] = {0};
            int peak = 0;
            for (uint32_t base = 0; base < 32768; base += 32) {
                int16_t xl[32], xr[32];
                flip_fx_process(&fx, sil, sil, xl, xr, 32);
                if (base >= 28672)
                    for (int i = 0; i < 32; i++)
                        if (abs((int)xl[i]) > peak)
                            peak = abs((int)xl[i]);
            }
            if (peak > 50) decays = false;
        }
        CHECK(decays, "SFX models decay to silence (no hiss)");
        flip_fx_params_t q = base_params();
        flip_param_set(&q, FLIP_PID_MOD_MODEL, 99);
        CHECK(q.mod_model == FLIP_MOD_MODEL_COUNT - 1,
              "mod model PID clamps at SFX top");
        static flip_preset_data_t pd, back;
        static uint8_t rec[FLIP_PRESET_SERIAL_SIZE];
        memset(&pd, 0, sizeof(pd));
        memcpy(pd.name, "SFX", 4);
        pd.fx = base_params();
        pd.fx.mod_model = FLIP_MOD_LOFI_RADIO;
        pd.fx_b = pd.fx;
        for (int i = 0; i < FLIP_SCENE_COUNT; i++)
            pd.scenes[i] = pd.fx;
        pd.scenes[1].mod_model = FLIP_MOD_RING_MOD;
        CHECK(flip_preset_serialize(&pd, rec, sizeof(rec)) ==
                  FLIP_PRESET_SERIAL_SIZE &&
              flip_preset_deserialize(&back, rec, sizeof(rec)) == 0 &&
              back.fx.mod_model == FLIP_MOD_LOFI_RADIO &&
              back.scenes[1].mod_model == FLIP_MOD_RING_MOD,
              "schema v3 round-trips SFX model IDs");
    }

    /* ---- Tape / treble / preamp drive voicings ---- */
    {
        static int16_t ol[16384], orr[16384];
        double lo_rms[3], hi_rms[3];
        const uint8_t models[3] = {FLIP_DRIVE_TAPE_BOOST,
                                   FLIP_DRIVE_TREBLE_BOOST,
                                   FLIP_DRIVE_PREAMP};
        for (int m = 0; m < 3; m++) {
            flip_fx_params_t p = base_params();
            p.drive_model = models[m]; p.drive = 60;
            flip_fx_init(&fx, &p);
            run_sine(16384, 80.0, 10000.0, ol, orr);
            lo_rms[m] = rms(ol + 8192, 8192);
            flip_fx_init(&fx, &p);
            run_sine(16384, 2000.0, 10000.0, ol, orr);
            hi_rms[m] = rms(ol + 8192, 8192);
            CHECK(lo_rms[m] > 100.0 && hi_rms[m] > 100.0,
                  m == 0 ? "tape boost renders" :
                  m == 1 ? "treble booster renders" :
                           "preamp drive renders");
        }
        CHECK(hi_rms[1] / lo_rms[1] > hi_rms[0] / lo_rms[0],
              "treble booster is brighter than tape boost");
        CHECK(FLIP_DRIVE_MODEL_COUNT == 7,
              "drive models now 7 (tape/treble/preamp)");
    }

    /* ---- Drip spring: attack ping over spring tail ---- */
    {
        flip_fx_params_t p = base_params();
        p.enabled |= FLIP_FX_REVERB;
        p.reverb_mix = 70; p.reverb_decay = 60;
        static int16_t a[32768], b[32768], tmp[32768];
        p.reverb_model = FLIP_REVERB_SPRING;
        flip_fx_init(&fx, &p);
        run_sine(32768, 330.0, 12000.0, a, tmp);
        p.reverb_model = FLIP_REVERB_DRIP_SPRING;
        flip_fx_init(&fx, &p);
        run_sine(32768, 330.0, 12000.0, b, tmp);
        double d = 0;
        for (int i = 8192; i < 24576; i++)
            d += fabs((double)a[i] - b[i]);
        d /= 16384;
        CHECK(FLIP_REVERB_MODEL_COUNT == 8,
              "reverb models now 8 (drip spring)");
        CHECK(d > 20.0, "drip spring differs from plain spring");
        CHECK(rms(b + 8192, 8192) > 200.0, "drip spring renders");
    }

    /* ---- Parallel split A/B lite ---- */
    {
        flip_fx_params_t p = base_params();
        static int16_t off_l[16384], off_r[16384];
        static int16_t mix_l[16384], mix_r[16384];
        static int16_t lr_l[16384], lr_r[16384];
        static int16_t wd_l[16384], wd_r[16384];
        flip_fx_init(&fx, &p);
        run_sine_fixed(16384, off_l, off_r);
        /* Off again from a fresh init: bit-identical legacy. */
        flip_fx_init(&fx, &p);
        run_sine_fixed(16384, mix_l, mix_r);
        CHECK(memcmp(off_l, mix_l, sizeof(off_l)) == 0 &&
              memcmp(off_r, mix_r, sizeof(off_r)) == 0,
              "split off renders bit-identical");
        p.split.mode = 1; p.split.mix = 70;
        p.split.drive_model = FLIP_DRIVE_DIST; p.split.drive = 80;
        p.split.amp_model = FLIP_AMP_RECTO; p.split.cab_model = FLIP_CAB_4X12;
        flip_fx_init(&fx, &p);
        run_sine_fixed(16384, mix_l, mix_r);
        double d = 0;
        for (int i = 8192; i < 16384; i++)
            d += fabs((double)mix_l[i] - off_l[i]);
        CHECK(d / 8192 > 100.0, "split MIX adds parallel path B");
        CHECK(rms(mix_l + 8192, 8192) < 30000.0,
              "split MIX stays bounded");
        p.split.mode = 2; /* LR */
        flip_fx_init(&fx, &p);
        run_sine_fixed(16384, lr_l, lr_r);
        CHECK(memcmp(off_l, lr_l, sizeof(off_l)) == 0,
              "split LR leaves left = main chain");
        d = 0;
        for (int i = 8192; i < 16384; i++)
            d += fabs((double)lr_r[i] - off_r[i]);
        CHECK(d / 8192 > 100.0, "split LR puts path B on right");
        p.split.mode = 3; /* WIDE */
        flip_fx_init(&fx, &p);
        run_sine_fixed(16384, wd_l, wd_r);
        d = 0;
        for (int i = 8192; i < 16384; i++)
            d += fabs((double)wd_l[i] - wd_r[i]);
        CHECK(d / 8192 > 100.0, "split WIDE decorrelates L/R");
        /* Persistence: SP extension roundtrip + PID clamp. */
        static flip_preset_data_t preset, back;
        memset(&preset, 0, sizeof(preset));
        preset.fx = p;
        preset.scenes[2].split.mode = 2;
        preset.scenes[2].split.mix = 33;
        static uint8_t rec[FLIP_PRESET_SERIAL_SIZE];
        CHECK(flip_preset_serialize(&preset, rec, sizeof(rec)) ==
              FLIP_PRESET_SERIAL_SIZE, "split preset serializes");
        CHECK(flip_preset_deserialize(&back, rec, sizeof(rec)) == 0,
              "split preset deserializes");
        CHECK(back.fx.split.mode == 3 && back.fx.split.mix == 70 &&
              back.fx.split.drive_model == FLIP_DRIVE_DIST &&
              back.fx.split.amp_model == FLIP_AMP_RECTO &&
              back.scenes[2].split.mode == 2 &&
              back.scenes[2].split.mix == 33,
              "split config survives SP extension roundtrip");
        flip_fx_params_t q = base_params();
        flip_param_set(&q, FLIP_PID_SPLIT_MODE, 99);
        CHECK(q.split.mode == 3, "split mode PID clamps");
    }

    /* ---- Split/16: duplicate lightweight blocks on path B ---- */
    {
        flip_fx_params_t p = base_params();
        p.enabled = FLIP_FX_ALL; /* all 8 main blocks */
        p.split.mode = 1; p.split.mix = 70;
        p.split.drive_model = FLIP_DRIVE_OD; p.split.drive = 40;
        p.split.amp_model = FLIP_AMP_LEAD;
        p.split.cab_model = FLIP_CAB_4X12;
        p.split.eq_mid = 50; /* flat = EQ extra off */
        static int16_t lite_l[16384], lite_r[16384];
        static int16_t x_l[16384], x_r[16384];
        flip_fx_init(&fx, &p);
        run_sine_fixed(16384, lite_l, lite_r);
        CHECK(flip_fx_block_count(&p) == 11,
              "split lite counts 8 main + 3 path B = 11 blocks");
        /* Extras explicitly off: bit-identical to split lite. */
        p.split.gate_on = 0; p.split.comp_on = 0;
        p.split.drive2_on = 0; p.split.mod_model = 0;
        flip_fx_init(&fx, &p);
        run_sine_fixed(16384, x_l, x_r);
        CHECK(memcmp(lite_l, x_l, sizeof(lite_l)) == 0 &&
              memcmp(lite_r, x_r, sizeof(lite_r)) == 0,
              "split extras off renders bit-identical to split lite");
        /* Each duplicate block alone changes the render. */
        struct { const char *name; int which; } extras[7] = {
            { "split duplicate GATE changes render", 0 },
            { "split duplicate COMP changes render", 1 },
            { "split stacked DRIVE2 changes render", 2 },
            { "split duplicate EQ mid changes render", 3 },
            { "split lite MOD tremolo changes render", 4 },
            { "split lite MOD phaser changes render", 5 },
            { "split lite MOD wah changes render", 6 },
        };
        /* Quiet reference for the GATE case: at full level the
         * gate is simply open (correctly inaudible); below
         * threshold it must close path B. */
        static int16_t liteq_l[16384], liteq_r[16384];
        flip_fx_init(&fx, &p);
        run_sine(16384, 220.0, 600.0, liteq_l, liteq_r);
        for (int e = 0; e < 7; e++) {
            flip_fx_params_t q = p;
            switch (extras[e].which) {
            case 0: q.split.gate_on = 1; q.split.gate = 100; break;
            case 1: q.split.comp_on = 1; q.split.comp = 90; break;
            case 2: q.split.drive2_on = 1;
                    q.split.drive2_model = FLIP_DRIVE_DIST;
                    q.split.drive2 = 80; break;
            case 3: q.split.eq_mid = 95; break;
            case 4: q.split.mod_model = FLIP_SPLIT_MOD_TREMOLO;
                    q.split.mod_rate = 60; q.split.mod_depth = 90;
                    break;
            case 5: q.split.mod_model = FLIP_SPLIT_MOD_PHASER;
                    q.split.mod_rate = 60; q.split.mod_depth = 90;
                    break;
            default: q.split.mod_model = FLIP_SPLIT_MOD_WAH;
                     q.split.mod_rate = 60; q.split.mod_depth = 90;
                     break;
            }
            flip_fx_init(&fx, &q);
            if (extras[e].which == 0)
                run_sine(16384, 220.0, 600.0, x_l, x_r);
            else
                run_sine_fixed(16384, x_l, x_r);
            const int16_t *ref = extras[e].which == 0
                                     ? liteq_l : lite_l;
            double d = 0;
            for (int i = 8192; i < 16384; i++)
                d += fabs((double)x_l[i] - ref[i]);
            CHECK(d / 8192 > 20.0, extras[e].name);
            CHECK(rms(x_l + 8192, 8192) < 30000.0,
                  "split extra render stays bounded");
        }
        /* All extras on: 16 instances, bounded, deterministic. */
        p.split.gate_on = 1; p.split.gate = 30;
        p.split.comp_on = 1; p.split.comp = 60;
        p.split.drive2_on = 1; p.split.drive2_model = FLIP_DRIVE_OD;
        p.split.drive2 = 60; p.split.eq_mid = 70;
        p.split.mod_model = FLIP_SPLIT_MOD_PHASER;
        p.split.mod_rate = 50; p.split.mod_depth = 70;
        CHECK(flip_fx_block_count(&p) == FLIP_BLOCK_MAX,
              "all extras on counts 16 block instances");
        flip_fx_params_t off = p; off.split.mode = 0;
        CHECK(flip_fx_block_count(&off) == 8,
              "split off counts main blocks only");
        CHECK(flip_fx_block_count(NULL) == 0,
              "block count NULL is 0");
        flip_fx_init(&fx, &p);
        run_sine_fixed(16384, x_l, x_r);
        static int16_t y_l[16384], y_r[16384];
        flip_fx_init(&fx, &p);
        run_sine_fixed(16384, y_l, y_r);
        CHECK(memcmp(x_l, y_l, sizeof(x_l)) == 0,
              "16-block render deterministic");
        CHECK(rms(x_l + 8192, 8192) > 100.0 &&
              rms(x_l + 8192, 8192) < 30000.0,
              "16-block render audible and bounded");
        /* RAM accounting: chain grew by the documented 116 B
         * over split lite (107148 B), inside the ~160 B POOL
         * headroom (docs/split16.md). */
        printf("  info: sizeof(flip_fx_chain_t) = %zu B\n",
               sizeof(flip_fx_chain_t));
        CHECK(sizeof(flip_fx_chain_t) <= 107148 + 128,
              "split/16 chain state within POOL headroom budget");
        /* Persistence: S2 extension roundtrip + PID clamps. */
        static flip_preset_data_t preset, back;
        memset(&preset, 0, sizeof(preset));
        preset.fx = p;
        preset.scenes[1].split.drive2_on = 1;
        preset.scenes[1].split.eq_mid = 25;
        preset.scenes[1].split.mod_model = FLIP_SPLIT_MOD_WAH;
        static uint8_t rec[FLIP_PRESET_SERIAL_SIZE];
        CHECK(flip_preset_serialize(&preset, rec, sizeof(rec)) ==
              FLIP_PRESET_SERIAL_SIZE, "split16 preset serializes");
        CHECK(rec[456] == 'S' && rec[457] == '2' && rec[458] == 1,
              "S2 extension written at offset 456");
        CHECK(flip_preset_deserialize(&back, rec, sizeof(rec)) == 0,
              "split16 preset deserializes");
        CHECK(back.fx.split.gate_on == 1 &&
              back.fx.split.comp == 60 &&
              back.fx.split.drive2_on == 1 &&
              back.fx.split.eq_mid == 70 &&
              back.fx.split.mod_model == FLIP_SPLIT_MOD_PHASER &&
              back.scenes[1].split.drive2_on == 1 &&
              back.scenes[1].split.eq_mid == 25 &&
              back.scenes[1].split.mod_model == FLIP_SPLIT_MOD_WAH,
              "split extras survive S2 extension roundtrip");
        /* Absent S2 (pre-split16 record): extras default off.
         * Zero the extension and repair the CRC. */
        memset(rec + 456, 0, 69);
        uint32_t crc = flip_crc32(rec, FLIP_PRESET_SERIAL_SIZE - 4);
        for (int i = 0; i < 4; i++)
            rec[FLIP_PRESET_SERIAL_SIZE - 4 + i] =
                (uint8_t)(crc >> (8 * i));
        CHECK(flip_preset_deserialize(&back, rec, sizeof(rec)) == 0 &&
              back.fx.split.gate_on == 0 &&
              back.fx.split.drive2_on == 0 &&
              back.fx.split.eq_mid == 50 &&
              back.fx.split.mod_model == 0,
              "absent S2 loads extras off (migration)");
        flip_fx_params_t q = base_params();
        flip_param_set(&q, FLIP_PID_SPLIT_MOD_MODEL, 99);
        CHECK(q.split.mod_model == FLIP_SPLIT_MOD_COUNT - 1,
              "split mod model PID clamps");
        flip_param_set(&q, FLIP_PID_SPLIT_EQ_MID, -5);
        CHECK(q.split.eq_mid == 0, "split eq PID clamps low");
        CHECK(FLIP_PID_COUNT == 62, "PID count now 62");
    }

    /* ---- User IR 256 taps direct ---- */
    {
        flip_fx_params_t p = base_params();
        p.cab_model = FLIP_CAB_IR;
        static int16_t taps[256];
        for (int i = 0; i < 256; i++)
            taps[i] = (int16_t)(12000.0 * exp(-i / 40.0) *
                                ((i % 7 == 0) ? -0.4 : 1.0));
        flip_fx_init(&fx, &p);
        CHECK(flip_fx_load_ir(&fx, taps, 256) == 0,
              "256-tap IR loads");
        CHECK(flip_fx_ir_len(&fx) == 256, "IR len reports 256");
        static int16_t ol[16384], orr[16384];
        run_sine_fixed(16384, ol, orr);
        CHECK(rms(ol + 8192, 8192) > 100.0, "256-tap IR renders");
        CHECK(flip_fx_load_ir(&fx, taps, 257) != 0,
              "257-tap IR rejected, old kept");
        CHECK(flip_fx_ir_len(&fx) == 256, "old IR kept after reject");
        /* Tail beyond 128 taps is audible: impulse at tap 200
         * only must produce output ~200 samples later. */
        static int16_t tail_taps[256];
        memset(tail_taps, 0, sizeof(tail_taps));
        tail_taps[200] = 30000;
        flip_fx_init(&fx, &p);
        CHECK(flip_fx_load_ir(&fx, tail_taps, 256) == 0,
              "tail-only IR loads");
        int16_t imp_l[32] = {0}, imp_r[32] = {0};
        int16_t out_l[32], out_r[32];
        imp_l[0] = imp_r[0] = 20000;
        double early = 0, late = 0;
        for (int blk = 0; blk < 16; blk++) {
            flip_fx_process(&fx, imp_l, imp_r, out_l, out_r, 32);
            for (int i = 0; i < 32; i++) {
                int idx = blk * 32 + i;
                if (idx < 150) early += fabs((double)out_l[i]);
                if (idx >= 190 && idx < 230)
                    late += fabs((double)out_l[i]);
            }
            memset(imp_l, 0, sizeof(imp_l));
            memset(imp_r, 0, sizeof(imp_r));
        }
        CHECK(late > early, "IR tail past 128 taps sounds");
    }

    /* ---- USB audio alt2: 48 kHz / 24-bit container ---- */
    {
        flip_usb_audio_reset();
        flip_usb_audio_set_format(true, FLIP_USB_AUDIO_FMT_48K24);
        flip_usb_audio_set_format(false, FLIP_USB_AUDIO_FMT_48K24);
        flip_usb_audio_set_streaming(true, true);
        /* Capture: push 44118 Hz sine, pull 10 packets of
         * 48 frames; each must be 288 B of 24-bit samples
         * whose >>8 values track a 440 Hz sine at 48 kHz. */
        static int16_t sl[4412], sr[4412];
        for (int i = 0; i < 4412; i++)
            sl[i] = sr[i] = (int16_t)(10000.0 *
                sin(2.0 * 3.141592653589793 * 440.0 * i / 44118.0));
        flip_usb_audio_capture_push(sl, sr, 4412);
        static uint8_t pkt[288];
        double err = 0; int nerr = 0; bool lens = true;
        for (int pk = 0; pk < 10; pk++) {
            if (flip_usb_audio_capture_packet(pkt, sizeof(pkt)) != 288)
                lens = false;
            for (int i = 0; i < 48; i++) {
                const uint8_t *b = pkt + i * 6;
                int32_t v = b[0] | (b[1] << 8) | (b[2] << 16);
                if (v & 0x800000) v -= 0x1000000;
                double want = 10000.0 * sin(2.0 * 3.141592653589793 *
                    440.0 * (pk * 48 + i) / 48000.0);
                if (pk > 0) { err += fabs(v / 256.0 - want); nerr++; }
            }
        }
        CHECK(lens, "usb 48k capture packets are 288 B");
        CHECK(nerr && err / nerr < 600.0,
              "usb 48k capture resamples 44118->48000");
        /* Playback: feed 10 packets of 48k sine, mix out at
         * device rate; RMS must be sine-like, not silence. */
        for (int pk = 0; pk < 10; pk++) {
            for (int i = 0; i < 48; i++) {
                int32_t v = (int32_t)(10000.0 * sin(
                    2.0 * 3.141592653589793 * 440.0 *
                    (pk * 48 + i) / 48000.0)) * 256;
                for (int c = 0; c < 2; c++) {
                    pkt[i * 6 + c * 3] = (uint8_t)v;
                    pkt[i * 6 + c * 3 + 1] = (uint8_t)(v >> 8);
                    pkt[i * 6 + c * 3 + 2] = (uint8_t)(v >> 16);
                }
            }
            flip_usb_audio_playback_packet(pkt, 288);
        }
        static int16_t ml[4096], mr[4096];
        memset(ml, 0, sizeof(ml)); memset(mr, 0, sizeof(mr));
        flip_usb_audio_playback_mix(ml, mr, 4096);
        double prms = rms(ml + 32, 384);
        CHECK(prms > 4000.0 && prms < 9000.0,
              "usb 48k playback resamples 48000->44118");
        flip_usb_audio_reset();
    }

    printf(failures ? "RESULT: %d FAILURE(S)\n"
                    : "RESULT: ALL PASS\n", failures);
    return failures ? 1 : 0;
}
