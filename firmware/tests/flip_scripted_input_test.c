/*
 * flip_scripted_input_test.c — Scripted-input determinism: drive the
 * real app through the emulator HAL with injected buttons/encoder,
 * assert preset navigation, edge detection, parameter editing and
 * frame identity across two identical runs.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <string.h>
#include "flip_hal.h"
#include "flip_app.h"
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
    int values[FLIP_PARAM_COUNT];
    uint32_t master;
    uint32_t frame_hash;
} snapshot_t;

static snapshot_t run_script(void)
{
    flip_emu_set_headless(true);
    (void)flip_hal_init();
    flip_app_init();
    step(0, 0);                              /* first frame */
    tap(FLIP_BTN_PARA);                      /* preset 1 */
    tap(FLIP_BTN_PARA);                      /* preset 2 */
    tap(FLIP_BTN_HOME);                      /* back to preset 1 */
    tap(FLIP_BTN_RIGHT);                     /* select next param */
    step(0, 7);                              /* encoder edit +7 */
    step(0, -3);                             /* encoder edit -3 */
    tap(FLIP_BTN_PLUS);                      /* master +5 */
    tap(FLIP_BTN_MINUS);                     /* master -5 */
    tap(FLIP_BTN_LEFT);                      /* select prev param */
    step(0, 100000);                         /* clamp at max */
    step(0, -200000);                        /* clamp at min */
    step(0, 25);
    snapshot_t snap;
    snap.slot = flip_preset_slot;
    snap.param = flip_app_selected_param();
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++)
        snap.values[i] = flip_app_param_value(i);
    snap.master = flip_master_volume;
    snap.frame_hash = flip_emu_frame_hash();
    flip_hal_deinit();
    return snap;
}

int main(void)
{
    printf("scripted-input determinism\n");
    snapshot_t a = run_script();
    CHECK(a.slot == 1, "PARA/PARA/HOME lands on preset 1");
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
    for (int i = 0; i < FLIP_FACTORY_PRESET_COUNT; i++)
        tap(FLIP_BTN_PARA);
    CHECK(flip_preset_slot == (uint8_t)(before + 1),
          "PARA wraps around the preset bank");
    for (int i = 0; i < FLIP_FACTORY_PRESET_COUNT; i++)
        tap(FLIP_BTN_HOME);
    CHECK(flip_preset_slot == (uint8_t)(before + 1),
          "HOME wraps around the preset bank");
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
    printf(failures ? "RESULT: %d FAILURES\n"
                    : "RESULT: ALL SCRIPTED-INPUT TESTS PASS\n", failures);
    return failures ? 1 : 0;
}
