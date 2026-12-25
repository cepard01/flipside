/*
 * flip_bank_app_test.c — Preset bank wired into the app, end to end:
 * real app + emulator HAL flash. Empty bank loads factory presets,
 * edit -> LEFT+RIGHT chord save in CHAIN -> navigation and reboot
 * (flash image survives deinit/init) load the stored values, unsaved
 * edits are discarded, corrupt records fall back to factory, and a
 * save interrupted by power loss at sampled byte cuts leaves the old
 * or the new preset, never a torn one.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdio.h>
#include <string.h>
#include "flip_hal.h"
#include "flip_app.h"
#include "flip_param.h"
#include "../emu/flip_emu.h"

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); failures++; } \
    else printf("  ok: %s\n", msg); \
} while (0)

/* Fresh erased flash + app boot. */
static void boot_fresh(void)
{
    flip_emu_set_headless(true);
    flip_emu_set_flash_persistent(false);
    flip_hal_deinit();
    (void)flip_hal_init();
    flip_app_init();
}

/* Simulated reboot: HAL down/up with the flash image kept, app boot. */
static void reboot(void)
{
    flip_emu_set_flash_persistent(true);
    flip_hal_deinit();
    (void)flip_hal_init();
    flip_app_init();
}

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

typedef struct {
    char name[FLIP_PRESET_NAME_LEN];
    int values[FLIP_PARAM_COUNT];
    uint32_t master;
} snap_t;

static snap_t snap_current(void)
{
    snap_t s;
    memcpy(s.name, flip_app_current_preset()->name, sizeof(s.name));
    for (uint8_t i = 0; i < FLIP_PARAM_COUNT; i++)
        s.values[i] = flip_app_param_value(i);
    s.master = flip_master_volume;
    return s;
}

int main(void)
{
    printf("preset bank app wiring\n");

    /* Empty bank: factory defaults on every slot. */
    boot_fresh();
    CHECK(flip_app_bank() != NULL, "bank opens on blank flash");
    static const int factory_drive[4] = { 25, 55, 70, 80 };
    bool factory_ok = true;
    for (uint8_t slot = 0; slot < 4; slot++) {
        flip_app_load_preset(slot);
        if (flip_app_param_value(FLIP_PARAM_DRIVE) !=
                factory_drive[slot] ||
            flip_app_preset_dirty())
            factory_ok = false;
    }
    CHECK(factory_ok, "empty bank loads factory defaults, clean");

    /* Edit slot 0, save via the LEFT+RIGHT chord in CHAIN,
     * navigate away and back: stored values load, not factory. */
    flip_app_load_preset(0);
    flip_app_edit_param(+20); /* DRIVE 25 -> 45 (selected at boot) */
    CHECK(flip_app_preset_dirty(), "edit marks preset dirty");
    tap(FLIP_BTN_HOME); /* CHAIN: chord saves only here */
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0); /* chord: save */
    step(0, 0);
    CHECK(!flip_app_preset_dirty(), "chord save clears dirty");
    CHECK(flip_app_selected_param() == FLIP_PARAM_DRIVE,
          "chord does not move parameter selection");
    go_home(); /* cycle back to HOME */
    tap(FLIP_BTN_PARA);
    CHECK(flip_preset_slot == 1 &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == 55,
          "navigation loads next slot (factory)");
    tap(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == 0 &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == 45,
          "navigation back loads stored values");

    /* Unsaved protection: navigation opens the dialog; only an
     * explicit Discard drops the edits. */
    flip_app_edit_param(+10); /* 45 -> 55, not saved */
    tap(FLIP_BTN_PARA);
    CHECK(flip_app_ui_stub()->dialog == 1 && flip_preset_slot == 0,
          "unsaved dialog blocks navigation");
    step(0, +1); /* Discard */
    tap(FLIP_BTN_PUSH);
    tap(FLIP_BTN_LEFT);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == 45 &&
          !flip_app_preset_dirty(),
          "dialog discard drops unsaved edit");

    /* Edit several params, save via API, reboot: identical params. */
    flip_app_edit_param(+5);                    /* DRIVE 50 */
    tap(FLIP_BTN_HOME);                         /* CHAIN */
    tap(FLIP_BTN_PUSH);                         /* PARAM EDIT */
    tap(FLIP_BTN_RIGHT);                        /* BASS, stays EDIT */
    step(0, -15);                               /* BASS 55 -> 40 */
    tap(FLIP_BTN_PLUS);                         /* master +5 */
    CHECK(flip_app_save_preset() == 0, "explicit save succeeds");
    snap_t before = snap_current();
    reboot();
    CHECK(flip_preset_slot == 0, "boot loads slot 0");
    snap_t after = snap_current();
    CHECK(memcmp(&before, &after, sizeof(before)) == 0,
          "edit->save->reboot->load identical params");
    CHECK(!flip_app_preset_dirty(), "clean after reboot load");

    /* 80 user slots: every empty slot loads its own factory
     * preset (unique names, all 20 amps + 20 built-in cabs
     * covered, never the user IR), navigation wraps
     * P80 <-> P01, and a saved high slot survives reboot. */
    boot_fresh();
    bool cycle_ok = flip_app_preset_count() == FLIP_USER_PRESET_COUNT &&
                    FLIP_FACTORY_PRESET_COUNT == FLIP_USER_PRESET_COUNT;
    bool amp_seen[FLIP_AMP_MODEL_COUNT] = { false };
    bool cab_seen[FLIP_CAB_MODEL_COUNT] = { false };
    char names[FLIP_USER_PRESET_COUNT][FLIP_PRESET_NAME_LEN];
    for (uint8_t slot = 0; slot < FLIP_USER_PRESET_COUNT; slot++) {
        flip_app_load_preset(slot);
        memcpy(names[slot], flip_app_current_preset()->name,
               FLIP_PRESET_NAME_LEN);
        amp_seen[flip_app_current_preset()->fx.amp_model] = true;
        cab_seen[flip_app_current_preset()->fx.cab_model] = true;
        if (flip_preset_slot != slot || flip_app_preset_dirty())
            cycle_ok = false;
    }
    for (int a = 0; a < FLIP_USER_PRESET_COUNT; a++)
        for (int b = a + 1; b < FLIP_USER_PRESET_COUNT; b++)
            if (strcmp(names[a], names[b]) == 0) cycle_ok = false;
    for (int m = 0; m < FLIP_AMP_MODEL_COUNT; m++)
        if (!amp_seen[m]) cycle_ok = false;
    for (int m = 0; m < FLIP_CAB_MODEL_COUNT; m++)
        if (m != FLIP_CAB_IR && !cab_seen[m]) cycle_ok = false;
    if (cab_seen[FLIP_CAB_IR]) cycle_ok = false;
    CHECK(cycle_ok,
          "all 80 empty slots: unique factory presets, 20/20 cover");
    CHECK(strcmp(flip_app_current_preset()->name, "FLIPSIDE LIVE") == 0 &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == 70,
          "empty P80 is FLIPSIDE factory preset, drive 70");
    tap(FLIP_BTN_RIGHT); /* PLAY: P80 -> P01 wrap */
    CHECK(flip_preset_slot == 0, "RIGHT wraps P80 -> P01");
    tap(FLIP_BTN_LEFT);
    CHECK(flip_preset_slot == FLIP_USER_PRESET_COUNT - 1,
          "LEFT wraps P01 -> P80");
    flip_app_edit_param(+7); /* DRIVE (FLIPSIDE 70) -> 77 */
    CHECK(flip_app_preset_dirty() &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == 77,
          "edit on P80 marks dirty");
    tap(FLIP_BTN_HOME); /* CHAIN: chord saves high slot */
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0);
    step(0, 0);
    CHECK(!flip_app_preset_dirty(), "chord saves P80");
    go_home(); /* cycle back to HOME */
    tap(FLIP_BTN_RIGHT); /* wrap to P01 */
    tap(FLIP_BTN_LEFT);  /* back to P80: stored, not fallback */
    CHECK(flip_preset_slot == FLIP_USER_PRESET_COUNT - 1 &&
          flip_app_param_value(FLIP_PARAM_DRIVE) == 77 &&
          strcmp(flip_app_current_preset()->name, "FLIPSIDE LIVE") == 0,
          "navigation reloads stored P80");
    reboot();
    flip_app_load_preset(FLIP_USER_PRESET_COUNT - 1);
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == 77 &&
          !flip_app_preset_dirty(),
          "stored P80 survives reboot");
    flip_app_load_preset(FLIP_USER_PRESET_COUNT); /* wraps mod 80 */
    CHECK(flip_preset_slot == 0, "load_preset(80) wraps to P01");

    /* Reserved globals (bank 125/126/127) coexist with P80 and
     * survive reboot + power-cut saves of the high slot: the
     * 80-preset expansion must not collide with them. */
    {
        flip_global_eq_t eq = { .enabled = true,
                                .gain_x2 = { 2, -4, 6, 0, -2 } };
        flip_app_set_global_eq(&eq, true);
        const uint8_t entries[2] = { 79, 0 };
        CHECK(flip_app_setlist_set(entries, 2, true) == 0,
              "setlist accepts P80 entry");
        flip_footswitch_t cfg = *flip_app_footswitch();
        cfg.action[2] = FLIP_FS_MUTE;
        CHECK(flip_app_footswitch_set(&cfg, true) == 0,
              "footswitch config saves beside P80");
        reboot();
        flip_app_load_preset(79);
        CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == 77 &&
              flip_app_global_eq()->gain_x2[2] == 6 &&
              flip_app_setlist()->entries[0] == 79 &&
              flip_app_footswitch()->action[2] == FLIP_FS_MUTE,
              "P80 + EQ/setlist/footswitch survive reboot");
        static const uint32_t high_cuts[] = { 0, 16, 128, 512, 784 };
        bool high_atomic = true;
        for (size_t i = 0; i < sizeof(high_cuts) / sizeof(high_cuts[0]);
             i++) {
            flip_app_load_preset(79);
            flip_app_edit_param(+3); /* 77 -> 80 = new */
            flip_bank_inject_fault(flip_app_bank(), high_cuts[i]);
            (void)flip_app_save_preset();
            reboot();
            flip_app_load_preset(79);
            int drive = flip_app_param_value(FLIP_PARAM_DRIVE);
            if ((drive != 77 && drive != 80) ||
                flip_app_global_eq()->gain_x2[2] != 6 ||
                flip_app_setlist()->entries[0] != 79 ||
                flip_app_footswitch()->action[2] != FLIP_FS_MUTE)
                high_atomic = false;
            /* Restore the old value cleanly for the next cut. */
            if (drive == 87) {
                flip_app_edit_param(-3);
                if (flip_app_save_preset() != 0) high_atomic = false;
            }
        }
        CHECK(high_atomic,
              "P80 power-cut saves: old/new, reserved intact");
    }

    /* Scenes + IR + SET_PRESET through the emulator flash:
     * snapshot edits persist in the preset record, the IR in
     * spare slot 124, and a chunked SET_PRESET lands in its
     * slot; all survive reboot. */
    boot_fresh();
    CHECK(flip_app_scene_select(1) == 0, "scene B factory rhythm");
    flip_app_edit_param(+51); /* B drive 7 -> 58 */
    CHECK(flip_app_save_preset() == 0, "save with scene B");
    {
        flip_proto_msg_t msg; uint8_t rc, out[160];
        memset(&msg, 0, sizeof(msg));
        static const int16_t taps[4] = { 10000, 5000, 2500, 1200 };
        msg.cmd = FLIP_CMD_IR_CHUNK; msg.len = 3 + 8;
        msg.payload[0] = 0; msg.payload[1] = 0; msg.payload[2] = 4;
        memcpy(msg.payload + 3, taps, 8);
        (void)flip_app_editor_handle(&msg, &rc, out, sizeof(out));
        msg.cmd = FLIP_CMD_IR_COMMIT; msg.len = 2;
        msg.payload[0] = 4; msg.payload[1] = 0;
        CHECK(flip_app_editor_handle(&msg, &rc, out,
                                     sizeof(out)) == 3 &&
              out[2] == 1 && flip_app_ir_len() == 4,
              "IR commit persists via emulator flash");
        flip_preset_data_t pd;
        memset(&pd, 0, sizeof(pd));
        memcpy(pd.name, "EMUSET", 7);
        pd.fx = flip_app_current_preset()->fx;
        pd.fx.drive = 63;
        pd.fx_b = pd.fx;
        for (int i = 0; i < FLIP_SCENE_COUNT; i++)
            pd.scenes[i] = pd.fx;
        pd.scene_enabled[0] = 1;
        static uint8_t record[FLIP_PRESET_SERIAL_SIZE];
        bool sp = flip_preset_serialize(&pd, record,
                                        sizeof(record)) ==
                  FLIP_PRESET_SERIAL_SIZE;
        uint32_t crc = flip_crc32(record, sizeof(record));
        msg.cmd = FLIP_CMD_SET_PRESET;
        msg.payload[0] = 0; msg.payload[1] = 7;
        memcpy(msg.payload + 2, &crc, 4);
        msg.len = 6;
        sp = sp && flip_app_editor_handle(&msg, &rc, out,
                                          sizeof(out)) == 2;
        for (int c = 0; c < 6; c++) {
            msg.payload[0] = 1; msg.payload[1] = 7;
            msg.payload[2] = (uint8_t)c;
            memcpy(msg.payload + 3, record + c * 128, 128);
            msg.len = 131;
            if (flip_app_editor_handle(&msg, &rc, out,
                                       sizeof(out)) != 4)
                sp = false;
        }
        msg.payload[0] = 2; msg.payload[1] = 7; msg.len = 2;
        sp = sp && flip_app_editor_handle(&msg, &rc, out,
                                          sizeof(out)) == 3;
        CHECK(sp, "SET_PRESET chunked commit via emulator");
    }
    reboot();
    CHECK(flip_app_ir_len() == 4 &&
          flip_app_scene_active() == 0 &&
          flip_app_current_preset()->fx.drive == 25 &&
          flip_app_scene_params(1)->drive == 58,
          "IR + scenes survive reboot, load on scene A");
    flip_app_load_preset(7);
    CHECK(strcmp(flip_app_current_preset()->name, "EMUSET") == 0 &&
          flip_app_current_preset()->fx.drive == 63,
          "SET_PRESET slot survives reboot");

    /* Corrupt the only record's payload (NOR AND a byte to 0x00):
     * bank CRC rejects it, app falls back to factory. */
    boot_fresh();
    flip_app_edit_param(+20);
    CHECK(flip_app_save_preset() == 0, "save before corruption");
    uint8_t zero = 0x00;
    uint32_t payload = FLIP_BANK_REGION_BASE + FLIP_STORE_SECTOR +
                       16u /* record header */ + 8u /* name "CLEAN" */;
    CHECK(flip_flash_write(payload, &zero, 1) == 0,
          "corrupt payload byte in flash");
    reboot();
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == 25 &&
          strcmp(flip_app_current_preset()->name, "SUNDAY CLEAN") == 0,
          "corrupt CRC record falls back to factory");

    /* Power loss during save at sampled byte cuts: old or new. */
    static const uint32_t cuts[] = {
        0, 1, 15, 16, 17, 64, 128, 256, 400, 512, 700, 783, 784,
        785, 786, 1000
    };
    bool atomic = true;
    for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); i++) {
        boot_fresh();
        flip_app_edit_param(+5); /* DRIVE 30 = old */
        if (flip_app_save_preset() != 0) { atomic = false; break; }
        flip_app_edit_param(+60); /* DRIVE 90 = new */
        flip_bank_inject_fault(flip_app_bank(), cuts[i]);
        (void)flip_app_save_preset(); /* may die mid-write */
        reboot();
        int drive = flip_app_param_value(FLIP_PARAM_DRIVE);
        if (drive != 30 && drive != 90) atomic = false;
        if (flip_app_bank() == NULL) atomic = false;
        /* Bank must still accept saves after the interrupted one. */
        flip_app_edit_param(+1);
        if (flip_app_save_preset() != 0) atomic = false;
    }
    CHECK(atomic, "power-loss cuts leave old or new, bank usable");

    /* Both bank headers garbage (non-blank): bank stays closed,
     * factory presets load, save fails cleanly, nothing erased. */
    boot_fresh();
    uint8_t garbage[16];
    memset(garbage, 0x00, sizeof(garbage));
    (void)flip_flash_write(FLIP_BANK_REGION_BASE, garbage,
                           sizeof(garbage));
    (void)flip_flash_write(FLIP_BANK_REGION_BASE +
                           FLIP_BANK_HALF_SECTORS * FLIP_STORE_SECTOR,
                           garbage, sizeof(garbage));
    reboot();
    CHECK(flip_app_bank() == NULL, "corrupt bank stays closed");
    CHECK(flip_app_param_value(FLIP_PARAM_DRIVE) == 25,
          "closed bank still loads factory");
    flip_app_edit_param(+10);
    CHECK(flip_app_save_preset() != 0 && flip_app_preset_dirty(),
          "save with closed bank fails, edit kept dirty");
    tap(FLIP_BTN_HOME); /* CHAIN */
    step(FLIP_BTN_LEFT | FLIP_BTN_RIGHT, 0); /* chord: no crash */
    step(0, 0);
    CHECK(flip_app_preset_dirty(), "chord with closed bank is safe");

    flip_emu_set_flash_persistent(false);
    flip_hal_deinit();
    printf(failures ? "RESULT: %d FAILURES\n"
                    : "RESULT: ALL BANK-APP TESTS PASS\n", failures);
    return failures ? 1 : 0;
}
