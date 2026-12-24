/*
 * flip_auto_test.c — Automation: assignable LFO (shapes, free
 * rate, tempo sync) + input envelope follower, target
 * validation, record "AU" extension roundtrip/migration.
 * Standalone against dsp/flip_auto.c + flip_param.c + morph
 * (same source as chip).
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flip_auto.h"
#include "flip_param.h"

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failures++; } \
    else printf("  ok: %s\n", msg); \
} while (0)

#define FS 44118u
/* Advance in 64-sample blocks for `samples` at bpm. */
static void run(flip_auto_state_t *st, const flip_auto_params_t *cfg,
                int32_t peak, uint32_t samples, uint16_t bpm)
{
    for (uint32_t done = 0; done < samples; done += 64)
        flip_auto_advance(st, cfg, peak, 64, bpm);
}

int main(void)
{
    printf("flip_auto_test\n");
    flip_auto_state_t st;
    flip_auto_params_t cfg;

    /* Defaults: both off, valid targets, inactive. */
    flip_auto_params_default(&cfg);
    CHECK(!cfg.lfo_on && !cfg.env_on && !flip_auto_active(&cfg),
          "defaults off/inactive");
    CHECK(flip_auto_target_valid(cfg.lfo_target) &&
          flip_auto_target_valid(cfg.env_target),
          "default targets assignable");
    CHECK(!flip_auto_target_valid(FLIP_PID_DRIVE_MODEL) &&
          !flip_auto_target_valid(FLIP_PID_AUTO_LFO_ON) &&
          !flip_auto_target_valid(999),
          "discrete/auto/unknown targets refused");
    CHECK(flip_auto_target_valid(FLIP_PID_PITCH_MIX) &&
          flip_auto_target_valid(FLIP_PID_DELAY_MS),
          "pitch mix + delay ms assignable");
    /* Target cycling visits only assignable PIDs, wraps. */
    {
        uint8_t pid = FLIP_PID_MASTER;
        bool ok = true;
        for (int i = 0; i < 40; i++) {
            pid = flip_auto_target_step(pid, 1);
            if (!flip_auto_target_valid(pid)) ok = false;
        }
        CHECK(ok, "target step cycles assignable only");
        CHECK(flip_auto_target_step(FLIP_PID_INPUT_GAIN, -1) ==
              FLIP_PID_PITCH_MIX,
              "target step wraps to last assignable");
    }
    /* Sanitize clamps + repairs targets. */
    flip_auto_params_default(&cfg);
    cfg.lfo_shape = 99; cfg.lfo_rate = 250; cfg.lfo_target = 4;
    cfg.env_depth = 255; cfg.env_target = 31; cfg.env_sens = 200;
    flip_auto_sanitize(&cfg);
    CHECK(cfg.lfo_shape == FLIP_AUTO_SHAPE_COUNT - 1 &&
          cfg.lfo_rate == 100 &&
          cfg.lfo_target == FLIP_PID_DELAY_MIX &&
          cfg.env_depth == 200 &&
          cfg.env_target == FLIP_PID_DRIVE &&
          cfg.env_sens == 100,
          "sanitize clamps and repairs targets");

    /* Rate table endpoints + monotonic. */
    CHECK(flip_auto_rate_millihz(0) == 50 &&
          flip_auto_rate_millihz(100) == 12000,
          "rate endpoints 0.05..12 Hz");
    bool mono = true;
    for (int r = 1; r <= 100; r++)
        if (flip_auto_rate_millihz((uint8_t)r) <
            flip_auto_rate_millihz((uint8_t)(r - 1)))
            mono = false;
    CHECK(mono, "rate monotonic");

    /* LFO sine: quarter period ~ +full, half ~0, 3/4 ~ -full.
     * Rate 100 = 12 Hz, period 3676 samples. */
    flip_auto_init(&st);
    flip_auto_params_default(&cfg);
    cfg.lfo_on = 1; cfg.lfo_rate = 100; cfg.lfo_depth = 100;
    run(&st, &cfg, 0, 919, 120);
    CHECK(st.lfo_q15 > 30000, "sine quarter period near +full");
    run(&st, &cfg, 0, 919, 120);
    CHECK(st.lfo_q15 > -6000 && st.lfo_q15 < 6000,
          "sine half period near zero");
    run(&st, &cfg, 0, 919, 120);
    CHECK(st.lfo_q15 < -30000, "sine 3/4 period near -full");
    /* Offset math: depth 100, span 100 -> +-50. */
    CHECK(flip_auto_lfo_offset(&st, &cfg, 100) <= -45,
          "lfo offset depth100 span100 near -50");
    cfg.lfo_depth = 50;
    int32_t off50 = flip_auto_lfo_offset(&st, &cfg, 100);
    CHECK(off50 <= -22 && off50 >= -28,
          "lfo offset depth50 near -25");
    /* Shapes: square/saw/tri bounds + random changes per cycle. */
    flip_auto_init(&st);
    flip_auto_params_default(&cfg);
    cfg.lfo_on = 1; cfg.lfo_rate = 100;
    cfg.lfo_shape = FLIP_AUTO_SQUARE;
    run(&st, &cfg, 0, 512, 120);
    CHECK(st.lfo_q15 == 32767, "square first half +full");
    run(&st, &cfg, 0, 2048, 120);
    CHECK(st.lfo_q15 == -32767, "square second half -full");
    cfg.lfo_shape = FLIP_AUTO_SAW;
    flip_auto_init(&st);
    run(&st, &cfg, 0, 64, 120);
    int32_t saw0 = st.lfo_q15;
    run(&st, &cfg, 0, 1792, 120);
    CHECK(saw0 < -30000 && st.lfo_q15 > 0,
          "saw ramps -full to +");
    cfg.lfo_shape = FLIP_AUTO_RANDOM;
    flip_auto_init(&st);
    int32_t seen[6];
    for (int i = 0; i < 6; i++) {
        run(&st, &cfg, 0, 3677, 120); /* one 12 Hz cycle */
        seen[i] = st.lfo_q15;
    }
    bool varied = false;
    for (int i = 1; i < 6; i++)
        if (seen[i] != seen[0]) varied = true;
    CHECK(varied, "random S&H changes per cycle");
    /* Tempo sync: 1/4 at 120 BPM = 2 Hz, period 22059.
     * Quarter period -> sine peak regardless of free rate. */
    flip_auto_init(&st);
    flip_auto_params_default(&cfg);
    cfg.lfo_on = 1; cfg.lfo_rate = 0;
    cfg.lfo_sync = FLIP_AUTO_SYNC_QUARTER;
    run(&st, &cfg, 0, 5515, 120);
    CHECK(st.lfo_q15 > 30000, "sync 1/4 at 120 BPM = 2 Hz");
    flip_auto_init(&st);
    cfg.lfo_sync = FLIP_AUTO_SYNC_1BAR; /* 0.5 Hz at 120 */
    run(&st, &cfg, 0, 22059, 120);
    CHECK(st.lfo_q15 > 30000, "sync 1BAR at 120 BPM = 0.5 Hz");

    /* Envelope: attack rises, release falls, sens gates,
     * signed depth offsets. */
    flip_auto_init(&st);
    flip_auto_params_default(&cfg);
    cfg.env_on = 1; cfg.env_sens = 100;
    cfg.env_attack = 0; cfg.env_release = 0;
    run(&st, &cfg, 30000, FS / 2, 120);
    CHECK(st.env_norm_q15 > 28000, "envelope attacks to input");
    int32_t eoff = flip_auto_env_offset(&st, &cfg, 100);
    CHECK(eoff >= 40 && eoff <= 50,
          "env offset +50 depth near +50 at full");
    cfg.env_depth = 0; /* -100 */
    CHECK(flip_auto_env_offset(&st, &cfg, 100) <= -85,
          "env offset -100 depth ducks");
    cfg.env_depth = 150;
    run(&st, &cfg, 0, FS, 120);
    CHECK(st.env_norm_q15 < 4000, "envelope releases to silence");
    /* Low sens: quiet input below threshold stays 0. */
    flip_auto_init(&st);
    cfg.env_sens = 0;
    run(&st, &cfg, 8000, FS / 2, 120);
    CHECK(st.env_norm_q15 == 0, "sens 0 gates quiet input");
    cfg.env_sens = 100;
    run(&st, &cfg, 8000, FS / 2, 120);
    CHECK(st.env_norm_q15 > 6000, "sens 100 hears quiet input");
    /* Slow attack rises slower than fast attack. */
    flip_auto_state_t fast, slow;
    flip_auto_init(&fast); flip_auto_init(&slow);
    flip_auto_params_default(&cfg);
    cfg.env_on = 1; cfg.env_sens = 100; cfg.env_attack = 0;
    run(&fast, &cfg, 30000, 2048, 120);
    cfg.env_attack = 100;
    run(&slow, &cfg, 30000, 2048, 120);
    CHECK(fast.env_norm_q15 > slow.env_norm_q15 * 2,
          "attack knob controls rise time");
    /* Off sources output zero. */
    flip_auto_params_default(&cfg);
    run(&st, &cfg, 30000, 4096, 120);
    CHECK(st.lfo_q15 == 0 && st.env_norm_q15 == 0,
          "off sources output zero");

    /* Record AU extension: roundtrip all 6 sets, signed env
     * depth, migration (absent extension = defaults), clamp. */
    {
        static flip_preset_data_t preset, back;
        static uint8_t rec[FLIP_PRESET_SERIAL_SIZE];
        memset(&preset, 0, sizeof(preset));
        memcpy(preset.name, "AUTO", 5);
        flip_fx_params_t *sets[6] = {
            &preset.fx, &preset.fx_b, &preset.scenes[0],
            &preset.scenes[1], &preset.scenes[2],
            &preset.scenes[3]
        };
        for (int i = 0; i < 6; i++) {
            flip_auto_params_default(&sets[i]->auto_cfg);
            sets[i]->auto_cfg.lfo_on = (uint8_t)(i & 1);
            sets[i]->auto_cfg.lfo_shape = (uint8_t)(i % 5);
            sets[i]->auto_cfg.lfo_target = FLIP_PID_REVERB_MIX;
            sets[i]->auto_cfg.env_on = 1;
            sets[i]->auto_cfg.env_depth =
                (uint8_t)(100 - 20 * i); /* +100..0 signed */
            sets[i]->auto_cfg.env_target = FLIP_PID_MASTER;
        }
        CHECK(flip_preset_serialize(&preset, rec, sizeof(rec)) ==
              FLIP_PRESET_SERIAL_SIZE &&
              rec[324] == 'A' && rec[325] == 'U' && rec[326] == 1,
              "AU extension written at 324");
        CHECK(flip_preset_deserialize(&back, rec, sizeof(rec)) == 0 &&
              back.fx.auto_cfg.env_depth == 100 &&
              back.scenes[3].auto_cfg.env_depth == 0 &&
              back.fx_b.auto_cfg.lfo_on == 1 &&
              back.scenes[1].auto_cfg.lfo_shape == 3 &&
              back.fx.auto_cfg.lfo_target == FLIP_PID_REVERB_MIX &&
              back.fx.auto_cfg.env_target == FLIP_PID_MASTER,
              "AU roundtrip 6 sets + signed depth");
        /* PID layer sees signed env depth. */
        int32_t v = 0;
        CHECK(flip_param_get(&back.scenes[3], FLIP_PID_AUTO_ENV_DEPTH,
                             &v) == 0 && v == -100,
              "env depth PID signed");
        CHECK(flip_param_set(&back.fx, FLIP_PID_AUTO_ENV_DEPTH,
                             -100) == 0 &&
              back.fx.auto_cfg.env_depth == 0,
              "env depth PID set stores +100");
        /* Migration: zero the extension + fix CRC = old record. */
        memset(rec + 324, 0, 80);
        uint32_t crc = flip_crc32(rec, FLIP_PRESET_SERIAL_SIZE - 4);
        uint32_t pos = FLIP_PRESET_SERIAL_SIZE - 4;
        for (int i = 0; i < 4; i++)
            rec[pos++] = (uint8_t)(crc >> (8 * i));
        CHECK(flip_preset_deserialize(&back, rec, sizeof(rec)) == 0 &&
              back.fx.auto_cfg.lfo_on == 0 &&
              back.fx.auto_cfg.lfo_target == FLIP_PID_DELAY_MIX &&
              back.fx.auto_cfg.env_depth == 150,
              "pre-AU record loads automation defaults");
        /* Corrupt target byte sanitizes, preset still loads. */
        CHECK(flip_preset_serialize(&preset, rec, sizeof(rec)) ==
              FLIP_PRESET_SERIAL_SIZE, "re-serialize for corrupt test");
        rec[327 + 5] = 4; /* fx lfo_target = drive_model */
        rec[327 + 2] = 250; /* fx lfo_rate over range */
        crc = flip_crc32(rec, FLIP_PRESET_SERIAL_SIZE - 4);
        pos = FLIP_PRESET_SERIAL_SIZE - 4;
        for (int i = 0; i < 4; i++)
            rec[pos++] = (uint8_t)(crc >> (8 * i));
        CHECK(flip_preset_deserialize(&back, rec, sizeof(rec)) == 0 &&
              back.fx.auto_cfg.lfo_target == FLIP_PID_DELAY_MIX &&
              back.fx.auto_cfg.lfo_rate == 100,
              "corrupt AU values clamp/sanitize");
    }

    printf(failures ? "AUTO FAIL (%d)\n" : "AUTO PASS\n", failures);
    return failures ? 1 : 0;
}
