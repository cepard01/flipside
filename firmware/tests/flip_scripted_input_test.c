/*
 * flip_scripted_input_test.c — Scripted-input determinism: drive the
 * real app through the emulator HAL with injected buttons/encoder,
 * assert preset navigation, edge detection, parameter editing and
 * frame identity across two identical runs.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "flip_hal.h"
#include "flip_app.h"
#include "flip_control.h"
#include "../emu/flip_emu.h"

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failures++; } \
    else printf("  ok: %s\n", msg); \
} while (0)

/* One scripted step: set buttons, queue encoder, run one app frame. */
static void step(uint32_t buttons, int32_t encoder)
{
    flip_emu_inject_buttons(buttons);
    flip_emu_inject_encoder(encoder);
    (void)flip_app_main_iter();
}
static void tap(uint32_t button)
{
    step(button, 0);
    step(0, 0);
}

typedef struct {
    uint8_t slot;
    uint8_t param;
    uint8_t screen;
    uint8_t mode;
    int values[FLIP_PARAM_COUNT];
    uint32_t master;
    uint32_t frame_hash;
} snapshot_t;

static snapshot_t run_script(void)
{
    flip_emu_set_headless(true);
    flip_emu_set_virtual_clock(true); /* overlay timing deterministic */
    (void)flip_hal_init();
    flip_app_init();
    step(0, 0);                              /* first frame */
    tap(FLIP_BTN_RIGHT);                     /* preset 1 */
    tap(FLIP_BTN_PARA);                      /* preset 2 (alias) */
    tap(FLIP_BTN_LEFT);                      /* back to preset 1 */
    tap(FLIP_BTN_HOME);                      /* CHAIN SELECT */
    step(0, 1);                              /* select BASS */
    tap(FLIP_BTN_PUSH);                      /* EDIT */
    step(0, 7);                              /* encoder edit +7 */
    step(0, -3);                             /* encoder edit -3 */
    tap(FLIP_BTN_PLUS);                      /* master +5 */
    tap(FLIP_BTN_MINUS);                     /* master -5 */
    tap(FLIP_BTN_LEFT);                      /* select DRIVE, PARAM */
    tap(FLIP_BTN_PUSH);                      /* back to CHAIN */
    for (int i = 0; i < 9 && flip_app_ui_mode() != UI_HOME; i++)
        tap(FLIP_BTN_HOME);                  /* cycle to HOME */
    step(0, 100000);                         /* clamp at max */
    step(0, -200000);                        /* clamp at min */
    step(0, 25);
    snapshot_t snap;
    snap.slot = flip_preset_slot;
    snap.param = flip_app_selected_param();
    snap.screen = (uint8_t)flip_app_screen();
    snap.mode = (uint8_t)flip_app_edit_mode();
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++)
        snap.values[i] = flip_app_param_value(i);
    snap.master = flip_master_volume;
    snap.frame_hash = flip_emu_frame_hash();
    flip_hal_deinit();
    return snap;
}

/* Deterministic soak: 20000 pseudo-random control steps (fixed LCG
 * seed) through the real app, audio block every 10 steps. Invariants
 * checked throughout; final state must match across two runs. */
static snapshot_t run_soak(bool *invariants_ok)
{
    flip_emu_set_headless(true);
    flip_emu_set_virtual_clock(true); /* overlay expiry deterministic */
    (void)flip_hal_init();
    flip_app_init();
    uint32_t rng = 0x12345678u;
    *invariants_ok = true;
    static int16_t in_l[FLIP_BLOCK_SIZE], in_r[FLIP_BLOCK_SIZE];
    static int16_t out_l[FLIP_BLOCK_SIZE], out_r[FLIP_BLOCK_SIZE];
    for (int i = 0; i < 20000; i++) {
        rng = rng * 1664525u + 1013904223u;
        uint32_t buttons = (rng >> 16) & FLIP_BTN_ALL; /* all 7, incl PUSH */
        int32_t encoder = (int32_t)((rng >> 24) & 0x1Fu) - 16;
        if ((rng & 0xF0u) == 0) encoder *= 1000; /* occasional slam */
        step(buttons, encoder);
        if (i % 10 == 0) {
            for (uint32_t k = 0; k < FLIP_BLOCK_SIZE; k++) {
                in_l[k] = (int16_t)((i * 37 + k * 101) & 0x3FFF) - 8192;
                in_r[k] = in_l[k];
            }
            flip_app_process_block(in_l, in_r, out_l, out_r,
                                   FLIP_BLOCK_SIZE);
            /* Saturation rails are legal; stuck-at-rail is not. */
            int rails = 0;
            for (uint32_t k = 0; k < FLIP_BLOCK_SIZE; k++)
                if (out_l[k] == 32767 || out_l[k] == -32768) rails++;
            if (rails == FLIP_BLOCK_SIZE) *invariants_ok = false;
        }
        if (flip_preset_slot >= FLIP_USER_PRESET_COUNT ||
            flip_app_selected_param() >= FLIP_PARAM_COUNT ||
            flip_master_volume > 1000 ||
            flip_app_screen() > FLIP_SCREEN_CHAIN ||
            flip_app_edit_mode() > FLIP_MODE_EDIT ||
            (flip_app_screen() == FLIP_SCREEN_PLAY &&
             flip_app_edit_mode() != FLIP_MODE_SELECT))
            *invariants_ok = false;
    }
    step(0, 0);
    snapshot_t snap;
    snap.slot = flip_preset_slot;
    snap.param = flip_app_selected_param();
    snap.screen = (uint8_t)flip_app_screen();
    snap.mode = (uint8_t)flip_app_edit_mode();
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++)
        snap.values[i] = flip_app_param_value(i);
    snap.master = flip_master_volume;
    snap.frame_hash = flip_emu_frame_hash();
    flip_hal_deinit();
    return snap;
}

/* Golden frame hashes: exact UI regression pins for the key
 * states. Any intentional UI change must regenerate them:
 *   FLIP_PRINT_GOLDEN=1 ./build/flip_scripted_input_test | grep golden
 * then paste the printed values below and say why in the commit.
 * A hash change without a UI change is a rendering regression. */
static void check_golden(const char *name, uint32_t expected)
{
    uint32_t got = flip_emu_frame_hash();
    if (getenv("FLIP_PRINT_GOLDEN"))
        printf("  golden %s 0x%08xu\n", name, got);
    char msg[64];
    snprintf(msg, sizeof(msg), "golden frame: %s", name);
    CHECK(got == expected, msg);
}

int main(void)
{
    printf("scripted-input determinism\n");
    snapshot_t a = run_script();
    CHECK(a.slot == 1 && a.screen == FLIP_SCREEN_PLAY,
          "RIGHT/PARA/LEFT lands on preset 1 in PLAY");
    snapshot_t b = run_script();
    CHECK(memcmp(&a, &b, sizeof(a)) == 0,
          "identical script -> identical state and frame hash");
    printf("  frame hash %08x slot %u param %u master %u\n",
           a.frame_hash, a.slot, a.param, a.master);

    /* Edge detection: holding PARA for many frames moves once. */
    flip_emu_set_headless(true);
    (void)flip_hal_init();
    flip_app_init();
    step(0, 0);
    uint8_t before = flip_preset_slot;
    for (int i = 0; i < 30; i++) step(FLIP_BTN_PARA, 0);
    CHECK(flip_preset_slot == (uint8_t)(before + 1),
          "held button fires once (rising edge only)");
    step(0, 0);
    /* Wrap-around both directions. */
    for (int i = 0; i < FLIP_USER_PRESET_COUNT; i++)
        tap(FLIP_BTN_PARA);
    CHECK(flip_preset_slot == (uint8_t)(before + 1),
          "PARA wraps around the preset bank");
    for (int i = 0; i < FLIP_USER_PRESET_COUNT; i++)
        tap(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == (uint8_t)(before + 1),
          "LEFT wraps around the preset bank");
    /* Encoder delta accumulates until read, then clears. */
    flip_emu_inject_encoder(5);
    flip_emu_inject_encoder(-2);
    CHECK(flip_hal_read_encoder_delta() == 3, "encoder deltas accumulate");
    CHECK(flip_hal_read_encoder_delta() == 0, "encoder read clears delta");
    /* Frame actually changes with preset (UI is not blank/static). */
    step(0, 0);
    uint32_t h1 = flip_emu_frame_hash();
    tap(FLIP_BTN_PARA);
    CHECK(flip_emu_frame_hash() != h1, "frame changes on preset change");
    flip_hal_deinit();

    /* Scripted gestures: tap/hold/encoder on the virtual clock. */
    flip_emu_set_headless(true);
    (void)flip_hal_init();
    flip_app_init();
    flip_emu_set_virtual_clock(true);
    step(0, 0);
    uint32_t t0 = flip_hal_ms();
    CHECK(flip_emu_gesture_tap(FLIP_BTN_PARA) == 0, "gesture tap runs");
    CHECK(flip_preset_slot == 1, "gesture tap PARA advances preset");
    CHECK(flip_hal_read_buttons() == 0, "gesture tap releases button");
    CHECK(flip_hal_ms() - t0 == 2u * FLIP_EMU_GESTURE_TAP_MS,
          "gesture tap advances virtual clock exactly");
    t0 = flip_hal_ms();
    CHECK(flip_emu_gesture_tap(0) < 0 &&
          flip_emu_gesture_tap(FLIP_BTN_HOME | FLIP_BTN_PARA) < 0 &&
          flip_emu_gesture_tap(1u << 9) < 0,
          "gesture tap rejects zero/chord/unknown buttons");
    CHECK(flip_preset_slot == 1 && flip_hal_ms() == t0,
          "rejected gesture injects nothing, clock untouched");
    CHECK(flip_emu_gesture_hold(FLIP_BTN_PARA, 600) == 0,
          "gesture hold runs");
    CHECK(flip_preset_slot == 2,
          "600 ms hold fires rising edge once, no repeat");
    CHECK(flip_hal_ms() - t0 == 600 && flip_hal_read_buttons() == 0,
          "hold duration exact on virtual clock, released after");
    CHECK(flip_emu_gesture_hold(FLIP_BTN_PARA, 0) < 0 &&
          flip_emu_gesture_hold(FLIP_BTN_PARA, 60001) < 0 &&
          flip_preset_slot == 2,
          "hold rejects out-of-range durations");
    int drive_before = flip_app_param_value(flip_app_selected_param());
    t0 = flip_hal_ms();
    CHECK(flip_emu_gesture_encoder(5) == 0 &&
          flip_app_param_value(flip_app_selected_param()) ==
              drive_before + 5,
          "encoder gesture: +5 detents edits +5");
    CHECK(flip_hal_ms() - t0 == 5u * FLIP_EMU_GESTURE_STEP_MS,
          "encoder detents one frame each on virtual clock");
    CHECK(flip_emu_gesture_encoder(-3) == 0 &&
          flip_app_param_value(flip_app_selected_param()) ==
              drive_before + 2,
          "encoder gesture: -3 detents edits back");
    CHECK(flip_emu_gesture_encoder(0) < 0 &&
          flip_emu_gesture_encoder(10001) < 0,
          "encoder gesture rejects zero/runaway detents");
    CHECK(flip_emu_gesture_tap(FLIP_BTN_PUSH) == 0 &&
          flip_app_screen() == FLIP_SCREEN_CHAIN &&
          flip_app_edit_mode() == FLIP_MODE_EDIT,
          "gesture tap PUSH opens CHAIN EDIT");
    CHECK(flip_emu_gesture_tap(FLIP_BTN_HOME) == 0 &&
          flip_app_ui_mode() == UI_CHAIN,
          "gesture tap HOME in PARAM returns to CHAIN");
    /* Other held buttons survive a gesture on a different button. */
    step(FLIP_BTN_PLUS, 0);
    uint32_t master_held = flip_master_volume;
    CHECK(flip_emu_gesture_tap(FLIP_BTN_MINUS) == 0 &&
          flip_hal_read_buttons() == FLIP_BTN_PLUS &&
          flip_master_volume == master_held - 50,
          "gesture preserves other held buttons, no re-fire");
    step(0, 0);
    flip_hal_deinit();
    CHECK(flip_emu_gesture_tap(FLIP_BTN_PARA) < 0,
          "gesture before init rejected");

    /* Long-press path: mirror the gesture frame schedule into the
     * control plane (debounce 20 ms, long-press 500 ms). A 600 ms
     * hold must yield PRESS + exactly one LONG_PRESS; a tap yields
     * PRESS + RELEASE and never LONG_PRESS. */
    {
        flip_control_t ctl;
        flip_event_t ev;
        int presses = 0, longs = 0, releases = 0;
        flip_control_init(&ctl);
        for (uint32_t t = 0; t <= 600; t += FLIP_EMU_GESTURE_STEP_MS) {
            flip_control_button(&ctl, 1, true, t);
            while (flip_control_poll(&ctl, &ev)) {
                if (ev.type == FLIP_EV_PRESS) presses++;
                if (ev.type == FLIP_EV_LONG_PRESS) longs++;
                if (ev.type == FLIP_EV_RELEASE) releases++;
            }
        }
        flip_control_button(&ctl, 1, false, 600);
        flip_control_button(&ctl, 1, false, 620);
        while (flip_control_poll(&ctl, &ev))
            if (ev.type == FLIP_EV_RELEASE) releases++;
        CHECK(presses == 1 && longs == 1 && releases == 1,
              "hold schedule: PRESS + one LONG_PRESS + RELEASE");
        presses = longs = releases = 0;
        flip_control_init(&ctl);
        flip_control_button(&ctl, 1, true, 0);
        flip_control_button(&ctl, 1, true, FLIP_EMU_GESTURE_TAP_MS);
        flip_control_button(&ctl, 1, false, FLIP_EMU_GESTURE_TAP_MS);
        flip_control_button(&ctl, 1, false,
                            FLIP_EMU_GESTURE_TAP_MS + 20u);
        while (flip_control_poll(&ctl, &ev)) {
            if (ev.type == FLIP_EV_PRESS) presses++;
            if (ev.type == FLIP_EV_LONG_PRESS) longs++;
            if (ev.type == FLIP_EV_RELEASE) releases++;
        }
        CHECK(presses == 1 && longs == 0 && releases == 1,
              "tap schedule: PRESS + RELEASE, no LONG_PRESS");
    }
    flip_emu_set_virtual_clock(false);

    /* Golden frames: each preset, dirty marker, chain SELECT/EDIT,
     * param edit. Regenerated for the 9-screen UI (design
     * tokens, HOME/CHAIN 6-row window/PARAM screens);
     * see docs/emulator.md. */
    flip_emu_set_headless(true);
    flip_emu_set_virtual_clock(true);
    (void)flip_hal_init();
    flip_app_init();
    step(0, 0);
    /* Goldens regenerated 2026-12-22: font5x7 glyphs replaced
     * (old table was degenerate/scrambled); text now readable. */
    check_golden("preset0-clean", 0x5631c818u);
    tap(FLIP_BTN_RIGHT);
    check_golden("preset1-crunch", 0xe2acca60u);
    tap(FLIP_BTN_RIGHT);
    check_golden("preset2-highgain", 0x93c30732u);
    tap(FLIP_BTN_RIGHT);
    check_golden("preset3-lead", 0xf08b4c80u);
    tap(FLIP_BTN_RIGHT); /* P05: empty user slot, CLEAN voicing */
    CHECK(flip_preset_slot == 4 &&
          strcmp(flip_app_current_preset()->name, "USER 05") == 0,
          "P05 empty slot: USER 05 name, factory voicing cycles");
    check_golden("preset4-user05", 0x08fcda30u);
    for (int i = 0; i < 4; i++) tap(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == 0, "LEFT x4 returns P05 -> P01");
    check_golden("preset0-wrapped", 0x5631c818u);
    step(0, 1); /* quick-edit: dirty "*" appears */
    CHECK(flip_app_preset_dirty(), "edit marks preset dirty");
    check_golden("preset0-dirty", 0xc5bf064cu);
    tap(FLIP_BTN_HOME); /* CHAIN block list (stage A goldens regen
     * 2026-12-23: CHAIN/SETTINGS faithful lists, PRESETS added) */
    check_golden("chain-select-dirty", 0x446570eau);
    step(0, 1); /* select BASS */
    check_golden("chain-select-bass", 0x99262d5fu);
    tap(FLIP_BTN_PUSH); /* EDIT */
    check_golden("chain-edit-bass", 0xef3d34f3u);
    step(0, 5);
    check_golden("param-edit-bass", 0x56ddc0c1u);
    tap(FLIP_BTN_HOME); /* PARAM -> CHAIN, BASS selected + dirty */
    check_golden("chain-after-param", 0x73943c37u);
    /* TUNER/METRO are real DSP now (flip_tools; goldens regen
     * 2026-12-23, SHELL labels gone); SCENE still shell, LOOPER real. */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_TUNER, "HOME cycles to TUNER");
    check_golden("tuner", 0xb60f17b6u);
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_stub()->tuner_mute, "tuner mute toggles");
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_METRO, "HOME cycles to METRO");
    step(0, 10);
    CHECK(flip_app_ui_stub()->metro_bpm == 130,
          "encoder sets metronome BPM");
    check_golden("metro", 0x9fefb64au);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_LOOPER, "HOME cycles to LOOPER");
    tap(FLIP_BTN_PUSH);
    tap(FLIP_BTN_RIGHT);
    CHECK(flip_app_ui_stub()->looper_state == 1 &&
          flip_app_ui_stub()->looper_speed == 105,
          "looper transport/speed");
    check_golden("looper-rec", 0x204fcc84u);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_SCENE, "HOME cycles to SCENE");
    tap(FLIP_BTN_RIGHT);
    step(0, 25);
    CHECK(flip_app_ui_stub()->scene == 1 &&
          flip_app_ui_stub()->morph_pct == 25,
          "scene/morph stubs");
    check_golden("scene-shell", 0x9ed3fee7u);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_SETTINGS,
          "HOME cycles to SETTINGS");
    tap(FLIP_BTN_PUSH); /* edit OUTPUT */
    step(0, 1);
    CHECK(flip_app_current_preset()->fx.output_profile == 1 &&
          flip_app_preset_dirty(),
          "settings OUTPUT edit is real preset state");
    check_golden("settings-edit", 0x8cc1f55eu);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_STAGE, "HOME cycles to STAGE");
    check_golden("stage", 0x7c0f4e25u);
    /* Stage A: PRESETS joined the cycle after STAGE. */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_PRESETS,
          "HOME cycles STAGE -> PRESETS");
    check_golden("presets", 0xa9bac4eeu);
    step(0, 1);
    CHECK(flip_app_ui_stub()->presets_sel == 1,
          "PRESETS encoder moves slot cursor");
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_mode() == UI_HOME && flip_preset_slot == 1,
          "PRESETS PUSH loads slot and returns HOME");
    tap(FLIP_BTN_LEFT); /* back to P01 for the wrap check */
    for (int i = 0; i < 9 && flip_app_ui_mode() != UI_PRESETS; i++)
        tap(FLIP_BTN_HOME);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_HOME, "HOME cycle wraps to HOME");
    flip_hal_deinit();

    bool inv_a = false, inv_b = false;
    snapshot_t soak_a = run_soak(&inv_a);
    snapshot_t soak_b = run_soak(&inv_b);
    CHECK(inv_a && inv_b,
          "soak invariants: slot/param/master/screen/mode in range");
    CHECK(memcmp(&soak_a, &soak_b, sizeof(soak_a)) == 0,
          "20000-step random soak is deterministic");
    flip_emu_set_virtual_clock(false);
    printf("  soak frame hash %08x slot %u master %u\n",
           soak_a.frame_hash, soak_a.slot, soak_a.master);
    printf(failures ? "RESULT: %d FAILURES\n"
                    : "RESULT: ALL SCRIPTED-INPUT TESTS PASS\n", failures);
    return failures ? 1 : 0;
}
