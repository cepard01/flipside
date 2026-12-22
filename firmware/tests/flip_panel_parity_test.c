/*
 * flip_panel_parity_test.c — Panel-behavior parity vs the stock
 * trace (docs/stock-emulation-feasibility.md, follow-up spike).
 *
 * The stock facts used here are observed behavior only (study-only,
 * clean-room): RIGHT P01->P02, LEFT back, VOL+/- PresetVol steps of
 * 5, HOME opens the chain list, encoder moves module selection
 * (FX->DLY in 3 detents), knob push enters edit mode, volume pot
 * shows a master overlay. No stock code, UI layout or assets are
 * copied; this suite asserts equivalent *semantics* where the
 * FLIPSIDE design matches, and pins the current behavior where it
 * deliberately differs, so a divergence can never drift silently —
 * changing one of these pins means updating docs/parity-map.md in
 * the same commit.
 *
 * Matches: one-step preset advance/return, volume steps of exactly
 * 5, one-step selection movement, edit marks the preset dirty.
 * Divergences pinned below: preset nav is PARA/HOME (LEFT/RIGHT
 * select a parameter), HOME is previous-preset (no chain list),
 * the encoder edits immediately (no select/edit modes, no knob
 * push in the HAL mask), VOL+/- edits the MASTER parameter (dirty,
 * no overlay unless MASTER is selected), and the volume pot is
 * read by the HAL but not yet consumed by the app (no overlay).
 * Stock wrap-around and volume clamping were not observed; the
 * wrap/clamp assertions are FLIPSIDE design, not stock claims.
 *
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

/* One panel step through the real app frame, as a finger would. */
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
static void boot(void)
{
    flip_emu_set_headless(true);
    (void)flip_hal_init();
    flip_app_init();
    step(0, 0); /* first frame */
}

int main(void)
{
    printf("panel parity vs stock trace\n");

    /* --- Preset navigation: stock RIGHT P01->P02, LEFT back.
     * FLIPSIDE equivalent outcome on PARA (next) / HOME (prev). */
    boot();
    CHECK(flip_preset_slot == 0 && !flip_app_preset_dirty(),
          "boot: preset 1, clean");
    uint32_t frame_p1 = flip_emu_frame_hash();
    tap(FLIP_BTN_PARA);
    CHECK(flip_preset_slot == 1, "next-preset advances exactly one");
    CHECK(flip_emu_frame_hash() != frame_p1,
          "frame changes on preset advance");
    tap(FLIP_BTN_HOME);
    CHECK(flip_preset_slot == 0, "prev-preset returns exactly one");
    CHECK(flip_emu_frame_hash() == frame_p1,
          "returning restores the preset-1 frame");
    /* Divergence pin: LEFT/RIGHT do not navigate presets here;
     * they move parameter selection (see selection section). */
    tap(FLIP_BTN_RIGHT);
    tap(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == 0,
          "DIVERGENCE: LEFT/RIGHT select, never navigate presets");
    /* Held next-preset fires once (rising edge), like one tap. */
    for (int i = 0; i < 30; i++) step(FLIP_BTN_PARA, 0);
    step(0, 0);
    CHECK(flip_preset_slot == 1, "held next-preset fires once");
    /* Wrap both ways (FLIPSIDE design; stock wrap unobserved). */
    tap(FLIP_BTN_HOME);
    tap(FLIP_BTN_HOME);
    CHECK(flip_preset_slot == FLIP_FACTORY_PRESET_COUNT - 1,
          "prev-preset wraps first -> last");
    tap(FLIP_BTN_PARA);
    CHECK(flip_preset_slot == 0, "next-preset wraps last -> first");
    /* Navigation discards unsaved edits and clears dirty. */
    int drive_clean = flip_app_param_value(FLIP_PARAM_DRIVE);
    step(0, 3);
    CHECK(flip_app_preset_dirty() &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == drive_clean + 3,
          "edit applies and marks dirty");
    tap(FLIP_BTN_PARA);
    tap(FLIP_BTN_HOME);
    CHECK(!flip_app_preset_dirty() &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == drive_clean,
          "navigation discards unsaved edit, clears dirty");
    flip_hal_deinit();

    /* --- Volume: stock VOL+ PresetVol 60->65, VOL- 65->60.
     * FLIPSIDE: PLUS/MINUS step the MASTER parameter by exactly 5
     * (0..100 scale, flip_master_volume mirrors it x10). */
    boot();
    int master0 = flip_app_param_value(FLIP_PARAM_MASTER);
    uint8_t sel0 = flip_app_selected_param();
    tap(FLIP_BTN_PLUS);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == master0 + 5,
          "VOL+ steps volume by exactly +5");
    CHECK(flip_master_volume == (uint32_t)(master0 + 5) * 10u,
          "master volume mirror follows the +5 step");
    CHECK(flip_app_selected_param() == sel0,
          "VOL+ preserves the selected parameter");
    CHECK(flip_app_preset_dirty(),
          "DIVERGENCE: VOL+ is a preset edit (dirty), not an overlay");
    tap(FLIP_BTN_MINUS);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == master0,
          "VOL- steps volume by exactly -5, back to start");
    tap(FLIP_BTN_PLUS);
    tap(FLIP_BTN_PLUS);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == master0 + 10,
          "repeated VOL+ taps accumulate 5 per tap");
    /* Held VOL+ fires once, no auto-repeat. */
    int before_hold = flip_app_param_value(FLIP_PARAM_MASTER);
    for (int i = 0; i < 30; i++) step(FLIP_BTN_PLUS, 0);
    step(0, 0);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == before_hold + 5,
          "held VOL+ fires once");
    /* Clamp at both rails, never wrap (stock rails unobserved). */
    for (int i = 0; i < 30; i++) tap(FLIP_BTN_PLUS);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == 100 &&
          flip_master_volume == 1000,
          "VOL+ clamps at 100, no wrap");
    for (int i = 0; i < 30; i++) tap(FLIP_BTN_MINUS);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == 0 &&
          flip_master_volume == 0,
          "VOL- clamps at 0, no wrap");
    /* No volume overlay: with MASTER not selected and the preset
     * already dirty, a VOL step changes no pixel. Feedback exists
     * only when MASTER itself is the selected parameter. */
    CHECK(flip_app_selected_param() != FLIP_PARAM_MASTER,
          "setup: MASTER not selected for overlay pin");
    uint32_t frame_before_vol = flip_emu_frame_hash();
    tap(FLIP_BTN_PLUS);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == 5 &&
          flip_emu_frame_hash() == frame_before_vol,
          "DIVERGENCE: no volume overlay when MASTER unselected");
    while (flip_app_selected_param() != FLIP_PARAM_MASTER)
        tap(FLIP_BTN_RIGHT);
    frame_before_vol = flip_emu_frame_hash();
    tap(FLIP_BTN_PLUS);
    CHECK(flip_emu_frame_hash() != frame_before_vol,
          "volume feedback visible when MASTER is selected");
    flip_hal_deinit();

    /* --- Selection: stock encoder +3 moves FX->DLY (one module
     * per detent). FLIPSIDE equivalent one-step movement is
     * RIGHT/LEFT over the parameter list, wrapping. */
    boot();
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE,
          "boot selection is the first parameter");
    int values0[FLIP_PARAM_COUNT];
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++)
        values0[i] = flip_app_param_value(i);
    tap(FLIP_BTN_RIGHT);
    tap(FLIP_BTN_RIGHT);
    tap(FLIP_BTN_RIGHT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE + 3,
          "three selection steps move exactly three entries");
    tap(FLIP_BTN_LEFT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE + 2,
          "selection step back moves exactly one entry");
    bool values_kept = true;
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++)
        if (flip_app_param_value(i) != values0[i]) values_kept = false;
    CHECK(values_kept && !flip_app_preset_dirty(),
          "selection alone changes no value, stays clean");
    /* Full cycle wraps to the start; LEFT from first wraps to last. */
    for (int i = 0; i < FLIP_PARAM_COUNT; i++) tap(FLIP_BTN_RIGHT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE + 2,
          "selection wraps after a full cycle");
    while (flip_app_selected_param() != FLIP_PARAM_DRIVE)
        tap(FLIP_BTN_LEFT);
    tap(FLIP_BTN_LEFT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_COUNT - 1,
          "selection wraps first -> last");
    /* Every selectable entry has a distinct non-empty label. */
    bool labels_ok = true;
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++) {
        const char *n = flip_app_param_name(i);
        if (!n || !n[0]) labels_ok = false;
        for (uint8_t j = 0; j < i; j++)
            if (strcmp(n, flip_app_param_name(j)) == 0) labels_ok = false;
    }
    CHECK(labels_ok, "every selection entry is labeled distinctly");
    flip_hal_deinit();

    /* --- Edit mode: stock knob push enters a modal edit state.
     * FLIPSIDE has no modes: the encoder edits the selected
     * parameter immediately, and there is no knob-push button. */
    boot();
    int drive0 = flip_app_param_value(FLIP_PARAM_DRIVE);
    uint32_t frame_clean = flip_emu_frame_hash();
    step(0, 1);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == drive0 + 1,
          "DIVERGENCE: encoder edits immediately, no edit mode");
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE,
          "encoder never moves selection");
    CHECK(flip_app_preset_dirty() &&
          flip_emu_frame_hash() != frame_clean,
          "dirty marker appears on first edit");
    step(0, -1);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == drive0 &&
          flip_app_preset_dirty(),
          "editing back to the original value stays dirty until save");
    /* Edit clamps at the parameter rails, other params untouched. */
    int bass0 = flip_app_param_value(FLIP_PARAM_BASS);
    step(0, 100000);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == 100 &&
          flip_app_param_value(FLIP_PARAM_BASS) == bass0,
          "encoder slam clamps at 100, neighbours untouched");
    step(0, -200000);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == 0,
          "encoder slam clamps at 0");
    /* DELAY MS edits in 10 ms detents, clamped 30..900. */
    while (flip_app_selected_param() != FLIP_PARAM_DELAY_MS)
        tap(FLIP_BTN_RIGHT);
    int delay0 = flip_app_param_value(FLIP_PARAM_DELAY_MS);
    step(0, 2);
    CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == delay0 + 20,
          "delay edits 10 ms per detent");
    step(0, 100000);
    CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == 900,
          "delay clamps at 900 ms");
    step(0, -200000);
    CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == 30,
          "delay clamps at 30 ms");
    /* No knob push exists in the HAL mask: unknown bits (where a
     * push would live) are masked and change nothing. */
    uint8_t slot0 = flip_preset_slot;
    uint8_t sel1 = flip_app_selected_param();
    int delay1 = flip_app_param_value(FLIP_PARAM_DELAY_MS);
    step(1u << 6, 0);
    step(1u << 9, 0);
    step(0, 0);
    CHECK(flip_preset_slot == slot0 &&
          flip_app_selected_param() == sel1 &&
          flip_app_param_value(FLIP_PARAM_DELAY_MS) == delay1,
          "DIVERGENCE: no knob-push input; unknown bits are inert");
    /* HOME is previous-preset here, never a chain list. */
    tap(FLIP_BTN_HOME);
    CHECK(flip_preset_slot == FLIP_FACTORY_PRESET_COUNT - 1,
          "DIVERGENCE: HOME goes to previous preset, no chain list");
    flip_hal_deinit();

    /* --- Volume pot: stock SARADC ch2 drives a master overlay
     * (900/1023 -> 88, 100/1023 -> 10). The FLIPSIDE HAL reads
     * the pot (0..1000, clamped) but the app does not consume it
     * yet: no overlay, no state change. Pin that honestly. */
    boot();
    uint32_t frame_pot = flip_emu_frame_hash();
    int master_pot = flip_app_param_value(FLIP_PARAM_MASTER);
    flip_emu_inject_volume_pct(880);
    step(0, 0);
    CHECK(flip_hal_read_volume_pct() == 880,
          "HAL reads the volume pot exactly");
    CHECK(flip_emu_frame_hash() == frame_pot &&
          flip_app_param_value(FLIP_PARAM_MASTER) == master_pot &&
          !flip_app_preset_dirty(),
          "DIVERGENCE: pot not consumed by app, no overlay yet");
    flip_emu_inject_volume_pct(100);
    step(0, 0);
    CHECK(flip_hal_read_volume_pct() == 100 &&
          flip_emu_frame_hash() == frame_pot,
          "pot sweep leaves frame and state untouched");
    flip_emu_inject_volume_pct(5000);
    CHECK(flip_hal_read_volume_pct() == 1000,
          "pot reading clamps to 0..1000");
    flip_hal_deinit();

    /* --- Save clears dirty (explicit-save design): the chord is
     * the FLIPSIDE counterpart of leaving edit mode committed. */
    boot();
    step(0, 4);
    CHECK(flip_app_preset_dirty(), "edit before save is dirty");
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    step(0, 0);
    CHECK(!flip_app_preset_dirty(), "save chord clears dirty");
    int saved_drive = flip_app_param_value(FLIP_PARAM_DRIVE);
    tap(FLIP_BTN_PARA);
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == saved_drive &&
          !flip_app_preset_dirty(),
          "saved edit survives navigation round-trip");
    flip_hal_deinit();

    /* --- Mapped replay of the stock trace order, twice: next,
     * prev, VOL+, VOL-, HOME, selection +3, selection -1, edit.
     * Final state and frame must be identical across runs. */
    uint32_t replay_hash[2];
    int replay_master[2];
    uint8_t replay_slot[2], replay_sel[2];
    for (int run = 0; run < 2; run++) {
        boot();
        tap(FLIP_BTN_PARA);   /* stock: RIGHT  P01->P02 */
        tap(FLIP_BTN_HOME);   /* stock: LEFT   P02->P01 */
        tap(FLIP_BTN_PLUS);   /* stock: VOL+   60->65   */
        tap(FLIP_BTN_MINUS);  /* stock: VOL-   65->60   */
        tap(FLIP_BTN_HOME);   /* stock: HOME chain list;
                                 here: prev preset (wrap) */
        tap(FLIP_BTN_RIGHT);  /* stock: encoder +3      */
        tap(FLIP_BTN_RIGHT);
        tap(FLIP_BTN_RIGHT);
        tap(FLIP_BTN_LEFT);   /* stock: encoder back    */
        step(0, 2);           /* stock: push + edit     */
        replay_hash[run] = flip_emu_frame_hash();
        replay_master[run] = flip_app_param_value(FLIP_PARAM_MASTER);
        replay_slot[run] = flip_preset_slot;
        replay_sel[run] = flip_app_selected_param();
        flip_hal_deinit();
    }
    CHECK(replay_hash[0] == replay_hash[1] &&
          replay_master[0] == replay_master[1] &&
          replay_slot[0] == replay_slot[1] &&
          replay_sel[0] == replay_sel[1],
          "mapped stock-trace replay is deterministic");
    CHECK(replay_slot[0] == FLIP_FACTORY_PRESET_COUNT - 1 &&
          replay_sel[0] == FLIP_PARAM_DRIVE + 2,
          "replay lands on pinned FLIPSIDE state (HOME divergence)");

    printf(failures ? "RESULT: %d FAILURES\n"
                    : "RESULT: ALL PANEL-PARITY TESTS PASS\n", failures);
    return failures ? 1 : 0;
}
