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
#include "flip_ui.h"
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
    for (int i = 0; i < 20 && flip_app_ui_mode() != UI_HOME; i++)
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
    int rail_blocks = 0;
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
            /* Saturation rails are legal; stuck-at-rail is not.
             * Extreme random gain staging (drive+feedback+master)
             * can rail one 32-frame block transiently (seen at
             * i=8280 after SETLIST joined the cycle and shifted
             * the walk); a latch rails many checked blocks in a
             * row, so require 10 consecutive full-rail blocks. */
            int rails = 0;
            for (uint32_t k = 0; k < FLIP_BLOCK_SIZE; k++)
                if (out_l[k] == 32767 || out_l[k] == -32768) rails++;
            rail_blocks = rails == FLIP_BLOCK_SIZE ? rail_blocks + 1 : 0;
            if (rail_blocks >= 10) *invariants_ok = false;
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
 * states. Regen 2026-12-24: preset set v3 live/worship names
 * (SUNDAY CLEAN..DOTTED GRACE) + live-arc setlist + preset-set
 * version on SYSTEM. System regen 2026-12-24: VERSION row
 * shows v0.9.0-alpha.1 with build hash as sublabel.
 * states. Connect regenerated in block G: CONNECT now shows
 * the real BLE endpoint state (RF UNVERIF, bonds/CSA/PHY/DLE,
 * WAIT PEER/no-RNG) instead of the static UNVERIFIED/READY
 * rows. Earlier regenerated for the battery estimate label (status
 * bar "~95% EST" at the emulator's full-zone default instead
 * of "--%", SETTINGS/SYSTEM battery rows likewise).
 * Any intentional UI change must regenerate them:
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

/* Framebuffer pixel as the emulator converts RGB565 -> 0xRRGGBB
 * (flip_emu.c rgb565_to_xpixel), for exact UI-token probes. */
static uint32_t ui_px888(uint16_t c565)
{
    uint32_t r = ((c565 >> 11) & 0x1Fu) * 255u / 31u;
    uint32_t g = ((c565 >> 5) & 0x3Fu) * 255u / 63u;
    uint32_t b = (c565 & 0x1Fu) * 255u / 31u;
    return (r << 16) | (g << 8) | b;
}
static bool px_is(int x, int y, uint16_t c565)
{
    return flip_emu_lcd_pixel((uint16_t)x, (uint16_t)y) ==
           ui_px888(c565);
}
static int px_count(int x0, int y0, int x1, int y1, uint16_t c565)
{
    int n = 0;
    for (int y = y0; y <= y1; y++)
        for (int x = x0; x <= x1; x++)
            if (px_is(x, y, c565)) n++;
    return n;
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
    t0 = flip_hal_ms();
    CHECK(flip_emu_gesture_encoder(5) == 0 &&
          flip_app_ui_stub()->chain_sel == 7,
          "encoder gesture: +5 detents selects REV block");
    CHECK(flip_hal_ms() - t0 == 5u * FLIP_EMU_GESTURE_STEP_MS,
          "encoder detents one frame each on virtual clock");
    CHECK(flip_emu_gesture_encoder(-3) == 0 &&
          flip_app_ui_stub()->chain_sel == 4,
          "encoder gesture: -3 detents selects MOD block");
    CHECK(flip_emu_gesture_encoder(0) < 0 &&
          flip_emu_gesture_encoder(10001) < 0,
          "encoder gesture rejects zero/runaway detents");
    CHECK(flip_emu_gesture_tap(FLIP_BTN_PUSH) == 0 &&
          flip_app_ui_mode() == UI_MODEL,
          "gesture tap PUSH opens MODEL of selected block");
    CHECK(flip_emu_gesture_tap(FLIP_BTN_HOME) == 0 &&
          flip_app_ui_mode() == UI_CHAIN,
          "gesture tap HOME in MODEL returns to CHAIN");
    /* Other held buttons survive a gesture on a different button.
     * (VOL+ held + VOL- tap is the panel PARA chord now, so use
     * PUSH: CHAIN -> PARAM, master untouched, VOL+ still held.) */
    step(FLIP_BTN_PLUS, 0);
    uint32_t master_held = flip_master_volume;
    CHECK(flip_emu_gesture_tap(FLIP_BTN_PUSH) == 0 &&
          flip_hal_read_buttons() == FLIP_BTN_PLUS &&
          flip_master_volume == master_held &&
          flip_app_ui_mode() == UI_PARAM,
          "gesture preserves other held buttons, no re-fire");
    step(0, 0);
    tap(FLIP_BTN_PUSH); /* PARAM -> CHAIN for the sections below */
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
    if (flip_app_install_pending())
        (void)flip_app_install_choose(FLIP_INSTALL_BACKUP);
    step(0, 0);
    /* Goldens regen 2026-12-23: CAB model label 2X12 (was FIR),
     * CHAIN footer hold-to-move, PARAM EXP assignment name.
     * Earlier regen 2026-12-22: font5x7 glyphs replaced
     * (old table was degenerate/scrambled); text now readable. */
    /* Regen block F: factory loudness compensation changed the
     * displayed master values; PRESETS sub now reads 80 SLOTS. */
    check_golden("preset0-sunday-clean", 0xefb3d5b8u);
    tap(FLIP_BTN_RIGHT);
    check_golden("preset1-praise-drive", 0xc53a6691u);
    tap(FLIP_BTN_RIGHT);
    check_golden("preset2-celebration", 0xc4fab040u);
    tap(FLIP_BTN_RIGHT);
    check_golden("preset3-glory-lead", 0xdea8f663u);
    tap(FLIP_BTN_RIGHT); /* P05: empty slot, factory preset */
    CHECK(flip_preset_slot == 4 &&
          strcmp(flip_app_current_preset()->name, "DOTTED GRACE") == 0,
          "P05 empty slot: DOTTED GRACE factory preset");
    /* Regen 2026-12-23: P05 is the DOTTED GRACE factory preset
     * (80 factory presets), PRESETS list shows factory names. */
    check_golden("preset4-dotted-grace", 0x1c6fc5ceu); /* set v2 master */
    for (int i = 0; i < 4; i++) tap(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == 0, "LEFT x4 returns P05 -> P01");
    check_golden("preset0-wrapped", 0xefb3d5b8u);
    flip_app_edit_param(1); step(0, 0); /* edit: UNSAVED appears */
    CHECK(flip_app_preset_dirty(), "edit marks preset dirty");
    check_golden("preset0-dirty", 0x89445740u);
    tap(FLIP_BTN_HOME); /* CHAIN block list (stage A goldens regen
     * 2026-12-23: CHAIN/SETTINGS faithful lists, PRESETS added) */
    check_golden("chain-select-dirty", 0x1b4b5d0bu); /* pedalboard hint footer */
    step(0, 1); /* select BASS */
    check_golden("chain-select-bass", 0x85420623u);
    tap(FLIP_BTN_PUSH); /* EDIT */
    check_golden("chain-edit-bass", 0x58f11289u);
    step(0, 5);
    check_golden("param-edit-bass", 0x5c1dd665u);
    tap(FLIP_BTN_HOME); /* PARAM -> CHAIN, BASS selected + dirty */
    check_golden("chain-after-param", 0x5c15dd9fu);
    /* Reorder: long PUSH in CHAIN enters move mode, encoder
     * swaps AMP (row 3) with MOD; short PUSH exits. */
    step(FLIP_BTN_PUSH, 0);
    flip_emu_advance_ms(700);
    step(FLIP_BTN_PUSH, 0);
    step(0, 0);
    CHECK(flip_app_ui_stub()->chain_move &&
          flip_app_ui_mode() == UI_CHAIN,
          "long PUSH in CHAIN enters reorder mode");
    step(0, 1);
    CHECK(flip_app_current_preset()->fx.order[3] == 4 &&
          flip_app_current_preset()->fx.order[4] == 3 &&
          flip_app_ui_stub()->chain_sel == 4,
          "encoder in move mode swaps AMP/MOD in preset order");
    tap(FLIP_BTN_PUSH);
    CHECK(!flip_app_ui_stub()->chain_move &&
          flip_app_ui_mode() == UI_CHAIN,
          "short PUSH exits reorder mode");
    /* TUNER/METRO/LOOPER real DSP (flip_tools); stage C faithful
     * bodies 2026-12-23, goldens regen. SCENE snapshots and
     * morph A<->B real. */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_TUNER, "HOME cycles to TUNER");
    check_golden("tuner", 0x865fb929u);
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_stub()->tuner_mute, "tuner mute toggles");
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_METRO, "HOME cycles to METRO");
    step(0, 10);
    CHECK(flip_app_ui_stub()->metro_bpm == 130,
          "encoder sets metronome BPM");
    check_golden("metro", 0x62030366u); /* drum grid rows */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_LOOPER, "HOME cycles to LOOPER");
    tap(FLIP_BTN_PUSH);
    step(0, 5); /* SPEED chip is the default selection */
    CHECK(flip_app_ui_stub()->looper_state == 1 &&
          flip_app_ui_stub()->looper_speed == 105,
          "looper transport/speed");
    tap(FLIP_BTN_LEFT); /* QUANT chip */
    step(0, 1);
    CHECK(flip_app_ui_stub()->looper_quant == 1,
          "looper L/R+encoder sets quantize BEAT");
    tap(FLIP_BTN_LEFT); /* MODE chip: rejected while recording */
    step(0, 1);
    CHECK(flip_app_ui_stub()->looper_mode == 0,
          "looper mode locked while recording");
    tap(FLIP_BTN_RIGHT);
    tap(FLIP_BTN_RIGHT); /* back to SPEED chip */
    step(0, -5); /* restore 100% for later screens */
    tap(FLIP_BTN_LEFT);
    step(0, -1); /* quantize back OFF */
    tap(FLIP_BTN_RIGHT);
    check_golden("looper-rec", 0x880dce4eu); /* block 2: MODE/QUANT/SPEED/REV chips */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_SCENE, "HOME cycles to SCENE");
    tap(FLIP_BTN_RIGHT); /* apply scene B (clones live) */
    step(0, 25);         /* encoder commands morph 25% */
    CHECK(flip_app_ui_stub()->scene == 1 &&
          flip_app_scene_active() == 1 &&
          flip_app_scene_enabled(1) &&
          flip_app_ui_stub()->morph_pct == 25 &&
          flip_app_morph_target_permille() == 250,
          "scene B applied, morph commanded 25%");
    /* Regen morph: live morph bar (A/B labels, heard % + mode,
     * midpoint tick), capture/auto footer hints. Heard % is 0
     * here: no audio blocks ran to smooth toward the target. */
    check_golden("scene-shell", 0xf40cf06du); /* factory scenes A-D */
    tap(FLIP_BTN_LEFT); /* back to scene A for later screens */
    CHECK(flip_app_scene_active() == 0, "scene A re-applied");
    /* Block 3: MORPH screen joined the cycle after SCENE
     * (per-block mask/amount + scene targets). */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_MORPH, "HOME cycles to MORPH");
    tap(FLIP_BTN_RIGHT); tap(FLIP_BTN_RIGHT); /* DRIVE row */
    step(0, -10);        /* DRIVE amount 90% */
    CHECK(flip_app_morph_config()->amount[FLIP_MORPH_BLOCK_DRIVE] == 90,
          "MORPH encoder edits DRIVE amount");
    check_golden("morph-blocks", 0xf3ff25e5u) /* block 3: new screen */;
    tap(FLIP_BTN_PARA);  /* reset config for later screens */
    CHECK(flip_app_morph_config()->amount[FLIP_MORPH_BLOCK_DRIVE] == 100,
          "MORPH PARA resets config");
    /* Pitch block: PITCH screen joined the cycle after MORPH
     * (harmonizer ON/MODE/MIX/KEY/SCALE rows). */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_PITCH, "HOME cycles to PITCH");
    tap(FLIP_BTN_PUSH); /* harmony on */
    CHECK(flip_app_current_preset()->fx.pitch.on == 1,
          "PITCH PUSH toggles harmony on");
    tap(FLIP_BTN_PARA); /* next interval: FIFTH UP */
    CHECK(flip_app_current_preset()->fx.pitch.mode ==
          FLIP_PITCH_FIFTH_UP, "PITCH PARA cycles interval");
    check_golden("pitch-harmonizer", 0xaa2a70fcu) /* whammy/retune rows added */;
    tap(FLIP_BTN_PUSH); /* harmony back off for later screens */
    /* KEYS block: KEYS screen joined the cycle after PITCH
     * (timbre/mode/split/arp rows). Config reset first so the
     * golden frame does not depend on earlier soak edits. */
    {
        flip_keys_config_t kc;
        flip_keys_config_default(&kc);
        flip_app_keys_set_config(&kc);
    }
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_KEYS, "HOME cycles to KEYS");
    step(0, 1); /* encoder: timbre A EP TINE -> EP SOFT */
    CHECK(flip_keys_config()->timbre_a == FLIP_KEYS_EP_SOFT,
          "KEYS encoder edits timbre A");
    tap(FLIP_BTN_PUSH); /* arp on */
    CHECK(flip_keys_config()->arp_on == 1,
          "KEYS PUSH toggles arp on");
    tap(FLIP_BTN_PARA); /* next timbre A: DX BELL */
    CHECK(flip_keys_config()->timbre_a == FLIP_KEYS_DX_BELL,
          "KEYS PARA cycles timbre A");
    check_golden("keys-synth", 0xe73cb6ddu) /* dedicated/auto rows + footer */;
    {
        flip_keys_config_t kc;
        flip_keys_config_default(&kc);
        flip_app_keys_set_config(&kc); /* restore for later screens */
    }
    /* AUTO block: AUTO screen joined the cycle after KEYS
     * (LFO/envelope assignable automation rows). */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_AUTO, "HOME cycles to AUTO");
    tap(FLIP_BTN_PUSH); /* LFO on */
    CHECK(flip_app_current_preset()->fx.auto_cfg.lfo_on == 1,
          "AUTO PUSH toggles LFO on");
    tap(FLIP_BTN_PARA); /* envelope on */
    CHECK(flip_app_current_preset()->fx.auto_cfg.env_on == 1,
          "AUTO PARA toggles envelope on");
    tap(FLIP_BTN_RIGHT); tap(FLIP_BTN_RIGHT); /* RATE row */
    step(0, 5);
    CHECK(flip_app_current_preset()->fx.auto_cfg.lfo_rate == 40,
          "AUTO encoder edits LFO rate");
    check_golden("auto-automation", 0x099e0efau) /* auto block: new screen */;
    tap(FLIP_BTN_PUSH); /* LFO back off */
    tap(FLIP_BTN_PARA); /* envelope back off */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_SETTINGS,
          "HOME cycles to SETTINGS");
    tap(FLIP_BTN_PUSH); /* edit OUTPUT */
    step(0, 1);
    CHECK(flip_app_current_preset()->fx.output_profile == 1 &&
          flip_app_preset_dirty(),
          "settings OUTPUT edit is real preset state");
    check_golden("settings-edit", 0x682a6842u);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_STAGE, "HOME cycles to STAGE");
    /* Regen overnight-e: scene A re-applied (was stub B). */
    check_golden("stage", 0x7dce2991u);
    /* Stage A: PRESETS joined the cycle after STAGE. */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_PRESETS,
          "HOME cycles STAGE -> PRESETS");
    check_golden("presets", 0x992f0704u);
    step(0, 1);
    CHECK(flip_app_ui_stub()->presets_sel == 1,
          "PRESETS encoder moves slot cursor");
    tap(FLIP_BTN_PUSH); /* dirty from SETTINGS: unsaved dialog */
    CHECK(flip_app_ui_stub()->dialog == 1,
          "PRESETS load with edits opens unsaved dialog");
    step(0, 1); /* Discard */
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_mode() == UI_HOME && flip_preset_slot == 1,
          "dialog discard loads slot and returns HOME");
    tap(FLIP_BTN_LEFT); /* back to P01 for the wrap check */
    for (int i = 0; i < 12 && flip_app_ui_mode() != UI_PRESETS; i++)
        tap(FLIP_BTN_HOME);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_GLOBAL_EQ,
          "HOME cycles PRESETS -> GLOBAL EQ");
    check_golden("global-eq", 0x386f28deu);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_SETLIST,
          "HOME cycles GLOBAL EQ -> SETLIST");
    check_golden("setlist", 0xc3b4c888u);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_CONNECT,
          "HOME cycles SETLIST -> CONNECT");
    /* Regen block L: CONNECT gains HOLD A-D + EXP CAL/CURVE rows. */
    check_golden("connect", 0x27c7e8ebu);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_SYSTEM,
          "HOME cycles CONNECT -> SYSTEM");
    /* Golden regen 2026-12-23: battery shell fills on the
     * measured stock ch9 scale (host-emu default raw 3600 =
     * stock full zone, teal fill, still --%; SYSTEM sub-line
     * "ch9 raw 3600 FULL"). All frames carry the status bar,
     * so all hashes moved. */
    /* Regen block H: SYSTEM gains the POWER row (charge/state). */
    check_golden("system", 0x5c2b8295u);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_NAM,
          "HOME cycles SYSTEM -> NAM");
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_HOME, "HOME cycle wraps to HOME");

    /* Dedicated KEYS panel rows (after the golden tour so the
     * extra taps cannot shift hint-pill timing in goldens). */
    for (int i = 0; i < 8; i++) tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_KEYS, "cycle HOME -> KEYS");
    for (int i = 0; i < 11; i++) tap(FLIP_BTN_RIGHT);
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_keys_dedicated(),
          "KEYS DEDICATED row PUSH enters dedicated mode");
    tap(FLIP_BTN_PUSH);
    CHECK(!flip_app_keys_dedicated() &&
          flip_app_ui_mode() == UI_KEYS,
          "KEYS DEDICATED row PUSH exits, stays on KEYS");
    tap(FLIP_BTN_RIGHT); /* AUTO ENTER row */
    tap(FLIP_BTN_PUSH);
    CHECK(flip_keys_config()->auto_enter == 0,
          "KEYS AUTO ENTER row PUSH toggles auto off");
    {
        flip_keys_config_t kc;
        flip_keys_config_default(&kc);
        flip_app_keys_set_config(&kc);
    }
    for (int i = 0; i < 10; i++) tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_HOME, "cycle KEYS -> HOME");

    /* Audit fixes 2026-12-24: same-slot dirty load dialogs,
     * VOL-+VOL+ is the physical PARA (chip has no PARA pin),
     * tuner mute clears on exit, METRO encoder BPM retimes
     * the delay like tap/clock. */
    tap(FLIP_BTN_PLUS); /* master edit: dirty */
    CHECK(flip_app_preset_dirty(), "VOL+ edit marks dirty");
    for (int i = 0; i < 12; i++) tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_PRESETS, "cycle HOME -> PRESETS");
    tap(FLIP_BTN_PUSH); /* cursor is on the current slot */
    CHECK(flip_app_ui_stub()->dialog == 1,
          "same-slot load with edits opens unsaved dialog");
    tap(FLIP_BTN_HOME); /* cancel dialog */
    CHECK(flip_app_ui_stub()->dialog == 0 &&
          flip_app_preset_dirty(),
          "dialog cancel keeps edits");
    tap(FLIP_BTN_HOME); /* GLOBAL_EQ */
    tap(FLIP_BTN_HOME); /* SETLIST */
    {
        uint8_t count_before = flip_app_setlist()->count;
        uint32_t master_before = flip_master_volume;
        step(FLIP_BTN_MINUS | FLIP_BTN_PLUS, 0);
        step(0, 0);
        CHECK(flip_app_setlist()->count == count_before + 1 &&
              flip_master_volume == master_before,
              "VOL-+VOL+ chord appends setlist (panel PARA), "
              "master untouched");
    }
    for (int i = 0; i < 6; i++) tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_TUNER, "cycle SETLIST -> TUNER");
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_stub()->tuner_mute, "tuner mute on");
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_METRO &&
          !flip_app_ui_stub()->tuner_mute,
          "leaving TUNER clears mute");
    step(0, 10);
    CHECK(flip_app_ui_stub()->metro_bpm == 140 &&
          flip_app_current_preset()->fx.delay_ms == 60000 / 140,
          "METRO encoder BPM retimes delay (tempo_apply)");
    for (int i = 0; i < 8; i++) tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_STAGE, "cycle METRO -> STAGE");
    CHECK(flip_emu_gesture_hold(FLIP_BTN_PUSH, 700) == 0 &&
          flip_app_ui_mode() == UI_RENAME,
          "long PUSH on STAGE opens RENAME");
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_mode() == UI_STAGE,
          "rename done returns to STAGE");
    for (int i = 0; i < 4; i++) tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_CONNECT, "cycle STAGE -> CONNECT");
    step(FLIP_BTN_MINUS | FLIP_BTN_PLUS, 0); step(0, 0);
    CHECK(flip_app_ui_stub()->dialog == 3 &&
          flip_app_ui_stub()->dialog_sel == 1,
          "CONNECT defaults asks, default Cancel");
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_stub()->dialog == 0, "CONNECT reset cancelled");
    step(FLIP_BTN_MINUS | FLIP_BTN_PLUS, 0); step(0, 0);
    tap(FLIP_BTN_LEFT);
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_stub()->dialog == 0, "CONNECT reset confirmed");
    for (int i = 0; i < 3; i++) tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_HOME, "cycle CONNECT -> HOME");
    for (int i = 0; i < 9 && flip_app_ui_stub()->chain_sel != 8; i++)
        step(0, 1);
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_mode() == UI_PARAM &&
          flip_app_selected_param() == FLIP_PARAM_MASTER,
          "MASTER PUSH opens PARAM level edit");
    flip_hal_deinit();

    /* NAM in-chain explicit UI: DRIVE/AMP grey/faint with an
     * amber edge (never red) on HOME/CHAIN/PEDALBOARD/MODEL,
     * and a bottom popup pill persistent while the cursor is
     * on DRIVE or AMP (past the 2.6 s hint deadline). */
    flip_emu_set_headless(true);
    flip_emu_set_virtual_clock(true);
    (void)flip_hal_init();
    flip_app_init();
    if (flip_app_install_pending())
        (void)flip_app_install_choose(FLIP_INSTALL_BACKUP);
    step(0, 0);
    CHECK(flip_app_ui_mode() == UI_HOME &&
          flip_app_ui_stub()->chain_sel == 2,
          "NAM UI boot: HOME, cursor on DRIVE");
    CHECK(px_is(156, 56, UI_COL_CYAN),
          "NAM off: DRIVE outline is the cyan cursor");
    CHECK(flip_nam_load_synthetic() == 0 &&
          flip_nam_set_inchain(true) == 0 &&
          flip_app_nam_status()->inchain,
          "NAM synthetic in-chain on");
    step(0, 0);
    /* DRIVE position now IS the NAM block: panel fill, teal
     * edge bar, cyan cursor outline -- and no warning popup,
     * the capture is the sounding block. */
    CHECK(px_is(156, 56, UI_COL_CYAN) &&
          px_is(137, 61, UI_COL_TEAL) &&
          !px_is(156, 61, UI_COL_BG),
          "HOME in-chain: NAM block at DRIVE position, active");
    CHECK(px_is(207, 56, UI_COL_AMBER) && px_is(192, 61, UI_COL_BG),
          "HOME in-chain: AMP amber edge, ghosted fill");
    CHECK(px_is(54, 56, UI_COL_LINE),
          "HOME in-chain: GATE outline untouched");
    CHECK(px_is(120, 214, UI_COL_LINE),
          "HOME in-chain: no popup on the NAM block itself");
    check_golden("nam-inchain-home-drive", 0x78dfc0b7u); /* NAM in-chain UI */
    flip_emu_advance_ms(10000); /* past the hint deadline */
    step(0, 0);
    CHECK(!px_is(120, 214, UI_COL_AMBER),
          "no popup while NAM block stays focused");
    step(0, -2); /* cursor DRIVE -> GATE */
    CHECK(flip_app_ui_stub()->chain_sel == 0 &&
          px_is(120, 214, UI_COL_LINE),
          "popup gone on GATE, timed hint pill back");
    step(0, 3); /* cursor GATE -> AMP */
    CHECK(px_is(120, 214, UI_COL_AMBER),
          "popup back on AMP");
    tap(FLIP_BTN_HOME); /* CHAIN, AMP row selected */
    CHECK(flip_app_ui_mode() == UI_CHAIN &&
          px_is(12, 117, UI_COL_AMBER) &&
          px_is(14, 117, UI_COL_CYAN) &&
          !px_is(12, 99, UI_COL_AMBER) &&
          !px_is(12, 63, UI_COL_AMBER),
          "CHAIN in-chain: NAM row plain, AMP ghost amber, GATE plain");
    CHECK(px_count(190, 108, 228, 125, UI_COL_AMBER) > 0 &&
          px_is(120, 214, UI_COL_AMBER),
          "CHAIN in-chain: NAM pill on AMP row + popup");
    check_golden("nam-inchain-chain-amp", 0xa475a79cu); /* NAM in-chain UI */
    tap(FLIP_BTN_PARA); /* MODEL list for AMP */
    CHECK(flip_app_ui_mode() == UI_MODEL &&
          px_is(12, 66, UI_COL_AMBER) &&
          px_count(180, 54, 228, 78, UI_COL_AMBER) > 0 &&
          px_is(120, 214, UI_COL_AMBER),
          "MODEL AMP in-chain: dimmed rows, amber edge/ACTIVE, popup");
    check_golden("nam-inchain-model-amp", 0x8187af22u); /* NAM in-chain UI */
    tap(FLIP_BTN_PUSH); /* apply, back to CHAIN */
    CHECK(flip_app_ui_mode() == UI_CHAIN, "MODEL PUSH returns");
    flip_app_pedalboard_show(true);
    step(0, 2); /* pedal cursor GATE -> DRIVE slot = NAM pedal */
    CHECK(flip_app_ui_mode() == UI_PEDALBOARD &&
          flip_app_ui_stub()->pedal_sel == 2 &&
          px_is(147, 56, UI_COL_CYAN) &&
          px_is(202, 56, UI_COL_AMBER) &&
          px_is(165, 61, UI_COL_TEAL) &&
          px_is(220, 61, UI_COL_AMBER) &&
          !px_is(120, 214, UI_COL_AMBER),
          "PEDALBOARD in-chain: NAM pedal active teal LED, AMP ghost");
    check_golden("nam-inchain-pedalboard-drive", 0xa4415516u); /* NAM in-chain UI */
    step(0, 1); /* pedal cursor NAM -> AMP ghost */
    CHECK(px_is(120, 214, UI_COL_AMBER),
          "PEDALBOARD popup on ghost AMP pedal");
    step(0, -1); /* back to NAM pedal for the MOD step below */
    step(0, 2); /* pedal cursor DRIVE -> MOD */
    CHECK(px_is(120, 214, UI_COL_LINE),
          "PEDALBOARD popup gone on MOD");
    CHECK(flip_nam_set_inchain(false) == 0, "NAM in-chain off");
    step(0, 0);
    CHECK(px_is(147, 56, UI_COL_TEAL),
          "in-chain off: DRIVE pedal audible teal again");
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
