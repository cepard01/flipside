/*
 * flip_panel_parity_test.c — Panel-behavior parity vs the stock
 * trace (docs/stock-emulation-feasibility.md, follow-up spike).
 *
 * The stock facts used here are observed behavior only (study-only,
 * clean-room): RIGHT P01->P02, LEFT back, VOL+/- PresetVol steps of
 * 5, HOME opens the chain list, encoder moves module selection
 * (FX->DLY in 3 detents), knob push enters edit mode, volume pot
 * shows a master overlay. No stock code, UI layout or assets are
 * copied; this suite asserts the FLIPSIDE semantics that now match
 * that trace, and pins the remaining deliberate divergences, so a
 * divergence can never drift silently — changing one of these pins
 * means updating docs/parity-map.md in the same commit.
 *
 * Matches: LEFT/RIGHT preset navigation in HOME, HOME first
 * press opens the chain list, encoder moves selection in CHAIN,
 * knob PUSH enters edit mode (PARAM screen), VOL+/- steps of
 * exactly 5, edit marks the preset dirty, held buttons fire once.
 * Remaining divergences pinned below: HOME cycles 18 top modes
 * (21 screens) instead of toggling back, PARA is a legacy
 * emulator-only alias (opens MODEL in CHAIN), the encoder
 * selects a block in HOME/STAGE/CHAIN and PUSH opens MODEL, saving
 * is an explicit LEFT+RIGHT chord inside CHAIN (in PLAY the chord
 * is just navigation), VOL+/- edits the preset MASTER parameter
 * (dirty, overlay shows the preset percent) while the volume pot
 * is a separate runtime trim (overlay shows pot percent, preset
 * untouched). Stock wrap-around and volume clamping were not
 * observed; the wrap/clamp assertions are FLIPSIDE design, not
 * stock claims.
 *
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <string.h>
#include "flip_hal.h"
#include "flip_app.h"
#include "../emu/flip_emu.h"
#include "flip_battery.h"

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
static void go_home(void)
{
    for (int i = 0; i < 20 && flip_app_ui_mode() != UI_HOME; i++)
        tap(FLIP_BTN_HOME);
}
static void boot(void)
{
    flip_emu_set_headless(true);
    flip_emu_set_virtual_clock(true); /* deterministic overlay timing */
    (void)flip_hal_init();
    flip_app_init();
    /* Installed device: first-boot install choice already made
     * (dialog itself is covered by the preset audit test). */
    if (flip_app_install_pending())
        (void)flip_app_install_choose(FLIP_INSTALL_BACKUP);
    step(0, 0); /* first frame */
}

int main(void)
{
    printf("panel parity vs stock trace\n");

    /* --- Preset navigation in PLAY: stock RIGHT P01->P02, LEFT
     * back. PARA is the legacy emulator alias for next. */
    boot();
    CHECK(flip_preset_slot == 0 && !flip_app_preset_dirty() &&
          flip_app_screen() == FLIP_SCREEN_PLAY &&
          flip_app_edit_mode() == FLIP_MODE_SELECT,
          "boot: PLAY screen, preset 1, clean");
    uint32_t frame_p1 = flip_emu_frame_hash();
    tap(FLIP_BTN_RIGHT);
    CHECK(flip_preset_slot == 1, "RIGHT advances exactly one preset");
    CHECK(flip_emu_frame_hash() != frame_p1,
          "frame changes on preset advance");
    tap(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == 0, "LEFT returns exactly one preset");
    CHECK(flip_emu_frame_hash() == frame_p1,
          "returning restores the preset-1 frame");
    tap(FLIP_BTN_PARA);
    CHECK(flip_preset_slot == 1,
          "DIVERGENCE: PARA alias also advances (emulator only)");
    tap(FLIP_BTN_LEFT);
    /* Held next-preset fires once (rising edge), like one tap. */
    for (int i = 0; i < 30; i++) step(FLIP_BTN_RIGHT, 0);
    step(0, 0);
    CHECK(flip_preset_slot == 1, "held RIGHT fires once");
    /* Wrap both ways (FLIPSIDE design; stock wrap unobserved). */
    tap(FLIP_BTN_LEFT);
    tap(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == FLIP_USER_PRESET_COUNT - 1,
          "LEFT wraps P01 -> P80 (80 user slots)");
    tap(FLIP_BTN_RIGHT);
    CHECK(flip_preset_slot == 0, "RIGHT wraps last -> first");
    /* Navigation discards unsaved edits and clears dirty, and
     * stays on PLAY. */
    int drive_clean = flip_app_param_value(FLIP_PARAM_DRIVE);
    flip_app_edit_param(3); step(0, 0);
    CHECK(flip_app_preset_dirty() &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == drive_clean + 3,
          "edit applies and marks dirty");
    tap(FLIP_BTN_RIGHT); /* unsaved dialog, not silent discard */
    CHECK(flip_app_ui_stub()->dialog == 1 && flip_preset_slot == 0,
          "DIVERGENCE: unsaved dialog guards navigation");
    step(0, 1); /* Discard */
    tap(FLIP_BTN_PUSH);
    tap(FLIP_BTN_LEFT);
    CHECK(!flip_app_preset_dirty() &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == drive_clean &&
          flip_app_screen() == FLIP_SCREEN_PLAY,
          "dialog discard drops edit, stays in PLAY");
    /* HOME toggles the chain list, never navigates; PARA and
     * LEFT/RIGHT do not navigate inside CHAIN. */
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_screen() == FLIP_SCREEN_CHAIN &&
          flip_app_edit_mode() == FLIP_MODE_SELECT &&
          flip_preset_slot == 0,
          "HOME opens chain list in SELECT, no preset change");
    uint32_t frame_chain = flip_emu_frame_hash();
    CHECK(frame_chain != frame_p1, "chain frame differs from PLAY");
    /* Stage A: PARA in CHAIN opens the MODEL list (mockup);
     * PUSH applies and returns. Still never navigates presets. */
    tap(FLIP_BTN_PARA);
    CHECK(flip_preset_slot == 0 &&
          flip_app_ui_mode() == UI_MODEL,
          "DIVERGENCE: PARA in CHAIN opens MODEL list");
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_mode() == UI_CHAIN,
          "MODEL PUSH applies and returns to CHAIN");
    tap(FLIP_BTN_RIGHT);
    CHECK(flip_preset_slot == 0 &&
          flip_app_selected_param() == FLIP_PARAM_DRIVE + 1,
          "RIGHT in CHAIN moves selection, never navigates");
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_ui_mode() == UI_TUNER,
          "DIVERGENCE: HOME cycles top modes (CHAIN -> TUNER)");
    go_home();
    CHECK(flip_app_screen() == FLIP_SCREEN_PLAY &&
          flip_app_edit_mode() == FLIP_MODE_SELECT,
          "HOME cycle returns to HOME screen");
    flip_hal_deinit();

    /* --- Volume: stock VOL+ PresetVol 60->65, VOL- 65->60.
     * FLIPSIDE: PLUS/MINUS step the MASTER parameter by exactly 5
     * (0..100 scale, flip_master_volume mirrors it x10), on both
     * screens. */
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
          "DIVERGENCE: VOL+ is a preset edit (dirty) with overlay");
    tap(FLIP_BTN_MINUS);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == master0,
          "VOL- steps volume by exactly -5, back to start");
    tap(FLIP_BTN_HOME); /* CHAIN SELECT: VOL still master */
    tap(FLIP_BTN_PLUS);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == master0 + 5 &&
          flip_app_screen() == FLIP_SCREEN_CHAIN,
          "VOL+ works in CHAIN too");
    go_home();
    /* Held VOL+ fires once, no auto-repeat. */
    int before_hold = flip_app_param_value(FLIP_PARAM_MASTER);
    for (int i = 0; i < 30; i++) step(FLIP_BTN_PLUS, 0);
    step(0, 0);
    /* +5 once, clamped at the 100 rail (factory master is
     * near it after loudness compensation). */
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) ==
              (before_hold + 5 > 100 ? 100 : before_hold + 5),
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
    /* VOL overlay: shown even when MASTER is not selected, for
     * exactly 1200 ms of virtual time, then the frame returns. */
    CHECK(flip_app_selected_param() != FLIP_PARAM_MASTER,
          "setup: MASTER not selected for overlay check");
    flip_emu_advance_ms(1200);
    step(0, 0); /* expire any earlier VOL overlay */
    CHECK(!flip_app_overlay_visible(), "overlay expires after 1200 ms");
    uint32_t frame_before_vol = flip_emu_frame_hash();
    tap(FLIP_BTN_PLUS);
    CHECK(flip_app_param_value(FLIP_PARAM_MASTER) == 5 &&
          flip_app_overlay_visible() &&
          flip_emu_frame_hash() != frame_before_vol,
          "VOL+ shows overlay when MASTER unselected");
    flip_emu_advance_ms(1199);
    step(0, 0);
    CHECK(flip_app_overlay_visible(),
          "overlay still visible at +1199 ms");
    uint32_t frame_overlay = flip_emu_frame_hash();
    flip_emu_advance_ms(1);
    step(0, 0);
    /* Frame differs from frame_before_vol only by the HOME
     * info-strip VOL readout (master 0 -> 5); overlay is gone. */
    CHECK(!flip_app_overlay_visible() &&
          flip_emu_frame_hash() != frame_overlay &&
          flip_emu_frame_hash() != frame_before_vol,
          "overlay hidden at +1200 ms");
    /* Overlay also draws over CHAIN. */
    go_home();
    tap(FLIP_BTN_HOME); /* HOME -> CHAIN */
    uint32_t frame_chain_vol = flip_emu_frame_hash();
    tap(FLIP_BTN_PLUS);
    CHECK(flip_app_overlay_visible() &&
          flip_emu_frame_hash() != frame_chain_vol,
          "VOL overlay draws over CHAIN too");
    flip_emu_advance_ms(1200);
    step(0, 0);
    flip_hal_deinit();

    /* --- Selection in CHAIN SELECT: stock encoder +3 moves
     * FX->DLY (one module per detent). LEFT/RIGHT move the same
     * selection one entry per tap; everything wraps. */
    boot();
    tap(FLIP_BTN_HOME);
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE,
          "chain selection starts at the first parameter");
    int values0[FLIP_PARAM_COUNT];
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++)
        values0[i] = flip_app_param_value(i);
    /* Stage A (mockup semantics): the CHAIN encoder moves the
     * BLOCK row (DRIVE row 2 -> CAB row 5); CAB has no editable
     * param, so selection stays; MOD primary is MOD MIX. L/R
     * still moves the parameter one entry per tap. */
    step(0, 3);
    CHECK(flip_app_ui_stub()->chain_sel == 5 &&
          flip_app_selected_param() == FLIP_PARAM_DRIVE,
          "encoder +3 moves block row exactly three entries");
    step(0, -1);
    CHECK(flip_app_ui_stub()->chain_sel == 4,
          "encoder -1 moves block row back exactly one entry");
    CHECK(flip_app_selected_param() == FLIP_PARAM_MOD_MIX,
          "encoder to MOD selects its primary (MOD MIX)");
    tap(FLIP_BTN_RIGHT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE &&
          flip_app_ui_stub()->chain_sel == 2,
          "RIGHT moves parameter, block row follows");
    tap(FLIP_BTN_LEFT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_MOD_MIX,
          "LEFT/RIGHT move parameter one entry per tap");
    bool values_kept = true;
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++)
        if (flip_app_param_value(i) != values0[i]) values_kept = false;
    CHECK(values_kept && !flip_app_preset_dirty(),
          "selection alone changes no value, stays clean");
    /* Full block cycle (9 rows) wraps; LEFT param wraps. */
    step(0, 9);
    CHECK(flip_app_ui_stub()->chain_sel == 4 &&
          flip_app_selected_param() == FLIP_PARAM_MOD_MIX,
          "block row wraps after a full encoder cycle");
    tap(FLIP_BTN_RIGHT); /* MOD MIX -> DRIVE (wrap) */
    tap(FLIP_BTN_LEFT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_COUNT - 1 &&
          flip_app_ui_stub()->chain_sel == 4,
          "parameter selection wraps first -> last (MOD row)");
    /* Extreme encoder deltas clamp to +-1000 steps, then wrap
     * over 9 rows (1000 % 9 == 1) and can never overflow. */
    step(0, INT32_MAX); /* row 4 + 1 (1000 % 9) = CAB, sel stays */
    CHECK(flip_app_ui_stub()->chain_sel == 5 &&
          flip_app_selected_param() == FLIP_PARAM_MOD_MIX &&
          !flip_app_preset_dirty(),
          "encoder slam in SELECT clamps/wraps safely, no edit");
    step(0, INT32_MIN);
    CHECK(flip_app_ui_stub()->chain_sel == 4 &&
          flip_app_selected_param() == FLIP_PARAM_MOD_MIX,
          "negative encoder slam in SELECT clamps/wraps safely");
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
     * PUSH in PLAY opens CHAIN EDIT on the selected parameter;
     * PUSH in CHAIN toggles SELECT <-> EDIT; held PUSH fires
     * once. PLAY keeps quick-edit (divergence). */
    boot();
    int drive0 = flip_app_param_value(FLIP_PARAM_DRIVE);
    uint32_t frame_clean = flip_emu_frame_hash();
    step(0, 1); /* HOME encoder selects next block (mockup) */
    CHECK(flip_app_ui_stub()->chain_sel == 3 &&
          flip_app_screen() == FLIP_SCREEN_PLAY,
          "DIVERGENCE: PLAY encoder selects block");
    step(0, -1);
    flip_app_edit_param(1); step(0, 0);
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE,
          "block select returns to DRIVE param");
    CHECK(flip_app_preset_dirty() &&
          flip_emu_frame_hash() != frame_clean,
          "dirty marker appears on first edit");
    flip_app_edit_param(-1); step(0, 0);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == drive0 &&
          flip_app_preset_dirty(),
          "editing back to the original value stays dirty until save");
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_ui_mode() == UI_MODEL,
          "DIVERGENCE: PUSH in PLAY opens MODEL of selected block");
    tap(FLIP_BTN_HOME); /* MODEL -> CHAIN */
    tap(FLIP_BTN_PUSH); /* CHAIN -> PARAM */
    CHECK(flip_app_screen() == FLIP_SCREEN_CHAIN &&
          flip_app_edit_mode() == FLIP_MODE_EDIT &&
          flip_app_selected_param() == FLIP_PARAM_DRIVE,
          "PUSH in CHAIN opens PARAM EDIT on selected parameter");
    step(0, 5);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == drive0 + 5 &&
          flip_app_selected_param() == FLIP_PARAM_DRIVE,
          "encoder edits in EDIT, selection kept");
    tap(FLIP_BTN_RIGHT);
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE + 1 &&
          flip_app_edit_mode() == FLIP_MODE_EDIT,
          "LEFT/RIGHT move selection staying in EDIT");
    tap(FLIP_BTN_LEFT);
    tap(FLIP_BTN_PUSH);
    CHECK(flip_app_edit_mode() == FLIP_MODE_SELECT &&
          flip_app_screen() == FLIP_SCREEN_CHAIN,
          "PUSH in CHAIN EDIT returns to SELECT");
    /* Held PUSH toggles once. */
    for (int i = 0; i < 30; i++) step(FLIP_BTN_PUSH, 0);
    step(0, 0);
    CHECK(flip_app_edit_mode() == FLIP_MODE_EDIT,
          "held PUSH fires once");
    tap(FLIP_BTN_PUSH); /* back to SELECT */
    /* Same-frame PUSH+encoder: the mode transition applies first,
     * then the encoder acts in the new mode. SELECT + PUSH + 2
     * edits the value (not selection +2)... */
    int drive_before = flip_app_param_value(FLIP_PARAM_DRIVE);
    uint8_t sel_before = flip_app_selected_param();
    step(FLIP_BTN_PUSH, 2);
    step(0, 0);
    CHECK(flip_app_edit_mode() == FLIP_MODE_EDIT &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == drive_before + 2 &&
          flip_app_selected_param() == sel_before,
          "same-frame PUSH+encoder edits in the new EDIT mode");
    /* ...and EDIT + PUSH + 2 moves selection (not the value). */
    drive_before = flip_app_param_value(FLIP_PARAM_DRIVE);
    step(FLIP_BTN_PUSH, 2);
    step(0, 0);
    /* Stage A: encoder in SELECT moves block rows (DRIVE row 2
     * -> MOD row 4); MOD primary MOD MIX becomes selected. */
    CHECK(flip_app_edit_mode() == FLIP_MODE_SELECT &&
          flip_app_ui_stub()->chain_sel == 4 &&
          flip_app_selected_param() == FLIP_PARAM_MOD_MIX &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == drive_before,
          "same-frame PUSH+encoder selects block in SELECT mode");
    /* Same-frame HOME+encoder acts on the new screen: CHAIN
     * SELECT + HOME + 1 lands in TUNER, encoder inert there. */
    while (flip_app_selected_param() != FLIP_PARAM_DRIVE)
        tap(FLIP_BTN_LEFT);
    drive_before = flip_app_param_value(FLIP_PARAM_DRIVE);
    step(FLIP_BTN_HOME, 1);
    step(0, 0);
    CHECK(flip_app_ui_mode() == UI_TUNER &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == drive_before,
          "DIVERGENCE: HOME cycles to TUNER, encoder inert");
    go_home();
    tap(FLIP_BTN_HOME); /* CHAIN */
    /* Deferred HOME + encoder moved DRIVE -> AMP; reselect. */
    while (flip_app_selected_param() != FLIP_PARAM_DRIVE)
        tap(FLIP_BTN_LEFT);
    tap(FLIP_BTN_PUSH); /* PARAM on DRIVE */
    /* Edit clamps at the parameter rails, neighbours untouched. */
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
          "delay edits 10 ms per detent in EDIT");
    step(0, 100000);
    CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == 900,
          "delay clamps at 900 ms");
    step(0, -200000);
    CHECK(flip_app_param_value(FLIP_PARAM_DELAY_MS) == 30,
          "delay clamps at 30 ms");
    /* Unknown bits above FLIP_BTN_ALL are masked and inert. */
    uint8_t slot0 = flip_preset_slot;
    uint8_t sel1 = flip_app_selected_param();
    int delay1 = flip_app_param_value(FLIP_PARAM_DELAY_MS);
    step(1u << 7, 0);
    step(1u << 9, 0);
    step(0, 0);
    CHECK(flip_preset_slot == slot0 &&
          flip_app_selected_param() == sel1 &&
          flip_app_param_value(FLIP_PARAM_DELAY_MS) == delay1 &&
          flip_app_screen() == FLIP_SCREEN_CHAIN,
          "unknown button bits are inert");
    flip_hal_deinit();

    /* --- Volume pot: stock SARADC ch2 drives a master overlay
     * (900/1023 -> 88, 100/1023 -> 10). FLIPSIDE consumes the pot
     * as a runtime trim separate from the preset MASTER: first
     * sample after init is the baseline (adopted, no overlay),
     * moves of more than 12 permille from the accepted gain update
     * it and show the overlay (percent = permille/10) for 1200 ms;
     * smaller moves are stored silently and accumulate. */
    flip_emu_set_headless(true);
    flip_emu_set_virtual_clock(true);
    (void)flip_hal_init();
    flip_emu_inject_volume_pct(880);
    flip_app_init();
    if (flip_app_install_pending())
        (void)flip_app_install_choose(FLIP_INSTALL_BACKUP);
    step(0, 0); /* baseline sample */
    CHECK(flip_app_pot_permille() == 880 &&
          !flip_app_overlay_visible() && !flip_app_preset_dirty(),
          "first pot sample is baseline: adopted, no overlay");
    uint32_t frame_pot = flip_emu_frame_hash();
    int master_pot = flip_app_param_value(FLIP_PARAM_MASTER);
    flip_emu_inject_volume_pct(892); /* +12: inside deadband */
    step(0, 0);
    CHECK(flip_app_pot_permille() == 880 &&
          !flip_app_overlay_visible() &&
          flip_emu_frame_hash() == frame_pot,
          "pot move of exactly 12 permille is silent");
    flip_emu_inject_volume_pct(893); /* +13 from accepted gain */
    step(0, 0);
    CHECK(flip_app_pot_permille() == 893 &&
          flip_app_overlay_visible() &&
          flip_emu_frame_hash() != frame_pot &&
          flip_app_param_value(FLIP_PARAM_MASTER) == master_pot &&
          !flip_app_preset_dirty(),
          "DIVERGENCE: pot is runtime trim, preset MASTER untouched");
    flip_emu_advance_ms(1199);
    step(0, 0);
    CHECK(flip_app_overlay_visible(), "pot overlay visible +1199 ms");
    flip_emu_advance_ms(1);
    step(0, 0);
    CHECK(!flip_app_overlay_visible() &&
          flip_emu_frame_hash() == frame_pot,
          "pot overlay hidden at +1200 ms, frame restored");
    /* Slow drift accumulates against the accepted gain. */
    flip_emu_inject_volume_pct(898);
    step(0, 0);
    flip_emu_inject_volume_pct(903);
    step(0, 0);
    CHECK(flip_app_pot_permille() == 893 &&
          !flip_app_overlay_visible(),
          "slow drift inside deadband stays silent");
    flip_emu_inject_volume_pct(908);
    step(0, 0);
    CHECK(flip_app_pot_permille() == 908 &&
          flip_app_overlay_visible(),
          "cumulative drift past deadband triggers overlay");
    flip_emu_advance_ms(1200);
    step(0, 0);
    /* Large sweep: gain follows, overlay percent follows pot. */
    flip_emu_inject_volume_pct(100);
    step(0, 0);
    CHECK(flip_hal_read_volume_pct() == 100 &&
          flip_app_pot_permille() == 100 &&
          flip_app_overlay_visible() &&
          flip_app_param_value(FLIP_PARAM_MASTER) == master_pot,
          "pot sweep to 100 updates runtime trim only");
    flip_emu_inject_volume_pct(5000);
    CHECK(flip_hal_read_volume_pct() == 1000,
          "pot reading clamps to 0..1000");
    step(0, 0);
    CHECK(flip_app_pot_permille() == 1000,
          "clamped pot sample becomes unity trim");
    flip_hal_deinit();

    /* --- Save chord: explicit save inside CHAIN (both modes),
     * latched once, selection suppressed while held. In PLAY the
     * chord is just navigation; entering CHAIN with the chord
     * already held does not save. */
    boot();
    flip_app_edit_param(4); step(0, 0);
    CHECK(flip_app_preset_dirty(), "edit before save is dirty");
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0); /* PLAY: nav edge */
    step(0, 0);
    CHECK(flip_preset_slot == 0 && flip_app_ui_stub()->dialog == 1 &&
          flip_app_preset_dirty(),
          "DIVERGENCE: PLAY chord opens unsaved dialog, never saves");
    tap(FLIP_BTN_HOME); /* cancel dialog, edits kept */
    tap(FLIP_BTN_HOME); /* CHAIN SELECT */
    uint8_t sel_chord = flip_app_selected_param();
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    CHECK(!flip_app_preset_dirty() &&
          flip_app_selected_param() == sel_chord,
          "CHAIN chord saves, selection suppressed");
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 5); /* held: no re-save,
                                                encoder suppressed */
    CHECK(flip_app_selected_param() == sel_chord &&
          !flip_app_preset_dirty(),
          "held chord latched once, SELECT encoder suppressed");
    step(0, 0);
    int saved_drive = flip_app_param_value(FLIP_PARAM_DRIVE);
    go_home();
    tap(FLIP_BTN_RIGHT);
    tap(FLIP_BTN_LEFT);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == saved_drive &&
          !flip_app_preset_dirty(),
          "saved edit survives navigation round-trip");
    /* Chord also saves in PARAM (the EDIT screen). */
    tap(FLIP_BTN_HOME); /* CHAIN */
    tap(FLIP_BTN_PUSH); /* PARAM */
    step(0, 2);
    CHECK(flip_app_preset_dirty(), "edit in PARAM is dirty");
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    step(0, 0);
    CHECK(!flip_app_preset_dirty(), "chord saves in PARAM too");
    /* Entering CHAIN with the chord already held must not save:
     * hold the chord, cycle HOME modes back to the HOME screen,
     * quick-edit there still holding it, enter CHAIN still
     * holding it -- release and press again inside CHAIN. */
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0); /* chord held in PARAM */
    for (int i = 0; i < 20 && flip_app_ui_mode() != UI_HOME; i++) {
        step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT | FLIP_BTN_HOME, 0);
        step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    }
    CHECK(flip_app_ui_mode() == UI_HOME,
          "HOME cycle with chord held reaches HOME screen");
    flip_app_edit_param(3); /* edit while chord held */
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    CHECK(flip_app_preset_dirty(), "edit with chord held in HOME");
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT | FLIP_BTN_HOME, 0);
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0); /* still held in CHAIN */
    CHECK(flip_app_ui_mode() == UI_CHAIN && flip_app_preset_dirty(),
          "chord held entering CHAIN does not save");
    step(0, 0);
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    step(0, 0);
    CHECK(!flip_app_preset_dirty(),
          "re-pressed chord inside CHAIN saves");
    flip_hal_deinit();

    /* --- Replay of the stock trace order, twice: RIGHT, LEFT,
     * VOL+, VOL-, HOME (chain), encoder +3, encoder -1, PUSH
     * (edit), encoder +2. Final state and frame identical. */
    uint32_t replay_hash[2];
    int replay_master[2], replay_drive[2];
    uint8_t replay_slot[2], replay_sel[2];
    flip_screen_t replay_screen[2];
    flip_edit_mode_t replay_mode[2];
    for (int run = 0; run < 2; run++) {
        boot();
        tap(FLIP_BTN_RIGHT);  /* stock: RIGHT  P01->P02 */
        tap(FLIP_BTN_LEFT);   /* stock: LEFT   P02->P01 */
        tap(FLIP_BTN_PLUS);   /* stock: VOL+   60->65   */
        tap(FLIP_BTN_MINUS);  /* stock: VOL-   65->60   */
        tap(FLIP_BTN_HOME);   /* stock: HOME chain list */
        step(0, 3);           /* stock: encoder +3      */
        step(0, -1);          /* stock: encoder back    */
        tap(FLIP_BTN_PUSH);   /* stock: knob push edit  */
        step(0, 2);           /* stock: encoder edit    */
        replay_hash[run] = flip_emu_frame_hash();
        replay_master[run] = flip_app_param_value(FLIP_PARAM_MASTER);
        replay_drive[run] = flip_app_param_value(FLIP_PARAM_DRIVE);
        replay_slot[run] = flip_preset_slot;
        replay_sel[run] = flip_app_selected_param();
        replay_screen[run] = flip_app_screen();
        replay_mode[run] = flip_app_edit_mode();
        flip_hal_deinit();
    }
    CHECK(replay_hash[0] == replay_hash[1] &&
          replay_master[0] == replay_master[1] &&
          replay_drive[0] == replay_drive[1] &&
          replay_slot[0] == replay_slot[1] &&
          replay_sel[0] == replay_sel[1] &&
          replay_screen[0] == replay_screen[1] &&
          replay_mode[0] == replay_mode[1],
          "stock-trace replay is deterministic");
    /* Stage A divergence: encoder moves blocks, so +3/-1 from
     * DRIVE lands on MOD and PUSH opens PARAM on MOD MIX,
     * encoder +2 edits it (CHAIN EDIT, not MODEL). */
    CHECK(replay_slot[0] == 0 &&
          replay_sel[0] == FLIP_PARAM_MOD_MIX &&
          replay_screen[0] == FLIP_SCREEN_CHAIN &&
          replay_mode[0] == FLIP_MODE_EDIT,
          "replay lands in MOD PARAM edit (block semantics)");

    /* --- Battery UI states via simulated ADC (host emulator):
     * shipped calibration renders --% (percent unknown,
     * divider unmeasured) with the stock-equivalent zone/fill
     * whatever counts are injected; a simulated verified
     * calibration lights the percent through the real
     * main-iter sampling path. */
    boot();
    flip_emu_inject_adc(3, 2000);
    for (int i = 0; i < 40; i++) { /* EMA settles from 3600 */
        flip_emu_advance_ms(300); /* past the sample throttle */
        step(0, 0);
    }
    CHECK(flip_battery_status()->percent == -1 &&
          flip_battery_status()->raw_filtered == 2000 &&
          flip_battery_status()->zone == FLIP_BATTERY_ZONE_RED &&
          flip_battery_status()->fill_permille == 0,
          "battery stock red zone in emulator: raw tracked, --%");
    flip_emu_inject_adc(3, 2400);
    for (int i = 0; i < 40; i++) {
        flip_emu_advance_ms(300);
        step(0, 0);
    }
    CHECK(flip_battery_status()->percent == -1 &&
          flip_battery_status()->zone == FLIP_BATTERY_ZONE_NORMAL &&
          flip_battery_status()->fill_permille >= 730 &&
          flip_battery_status()->fill_permille <= 750,
          "battery stock-scale fill at raw 2400 in emulator, --%");
    flip_emu_inject_adc(3, 2000);
    for (int i = 0; i < 40; i++) {
        flip_emu_advance_ms(300);
        step(0, 0);
    }
    {
        flip_battery_cal_t sim = {1000, 3000, true};
        flip_battery_set_calibration(&sim);
    }
    flip_emu_advance_ms(300); /* past the 250 ms sample throttle */
    step(0, 0);
    CHECK(flip_battery_status()->percent == 50 &&
          flip_battery_status()->state == FLIP_BATTERY_NORMAL,
          "battery simulated ADC 2000 -> 50% NORMAL in emulator");
    flip_emu_inject_adc(3, 1100);
    for (int i = 0; i < 40; i++) {
        flip_emu_advance_ms(300);
        step(0, 0);
    }
    CHECK(flip_battery_status()->state == FLIP_BATTERY_CRITICAL,
          "battery simulated ADC sag -> CRITICAL in emulator");
    flip_hal_deinit();

    flip_emu_set_virtual_clock(false);
    printf(failures ? "RESULT: %d FAILURES\n"
                    : "RESULT: ALL PANEL-PARITY TESTS PASS\n", failures);
    return failures ? 1 : 0;
}
