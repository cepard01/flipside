#ifndef FLIP_PEDALBOARD_H
#define FLIP_PEDALBOARD_H
/*
 * flip_pedalboard.h — Pedalboard mode: a stompbox view over the
 * blocks that already exist (docs/pedalboard.md).
 *
 * The board is an assignment/presentation layer, NOT new DSP:
 * 16 pedal slots (FLIP_BLOCK_MAX) each hold one assignable
 * target — the 8 main-chain blocks, the pitch harmonizer, the
 * parallel split path B, its five duplicate lightweight blocks
 * (split/16) and the automation LFO. Stomping a pedal flips the
 * same enable state the CHAIN/MODEL/PITCH/AUTO screens and the
 * editor PIDs already edit, so preset/scene/morph recall sets
 * the pedal LEDs and a stomp is just a preset edit (dirty,
 * explicit-save, heard through morph side A like every edit).
 * No second delay/reverb/cab-FIR instance is faked: those
 * buffers do not fit POOL twice (docs/split16.md), so each
 * target exists exactly once on the board (slot_target is a
 * permutation, enforced by flip_pedalboard_valid).
 *
 * The layout (which pedal sits in which slot, which slot each
 * Chocolate footswitch stomps) is global player state, like a
 * real pedalboard: it persists in bank slot 122 (flip_app.c),
 * presets only change the sounds/LEDs. RAM cost is the whole
 * point: one 20 B config + 1 B cursor, zero POOL, zero audio
 * state; the 240x240 framebuffer already exists.
 *
 * Pure logic, header-only static inline so the app and the
 * host tests share one implementation without a new TU.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "flip_fx.h"
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_PEDAL_SLOTS 16
#define FLIP_PEDAL_FS_COUNT 4 /* Chocolate Plus A-D */

/* Pedal targets (stable IDs, append-only; persisted in the
 * slot-122 record and the editor payload). 0..7 are the main
 * chain modules in block_info order (GATE..REV). */
enum {
    FLIP_PEDAL_GATE = 0, FLIP_PEDAL_COMP, FLIP_PEDAL_DRIVE,
    FLIP_PEDAL_AMP, FLIP_PEDAL_MOD, FLIP_PEDAL_CAB,
    FLIP_PEDAL_DELAY, FLIP_PEDAL_REVERB,
    FLIP_PEDAL_PITCH,     /* harmonizer (pre-chain) */
    FLIP_PEDAL_SPLIT,     /* split path B drive/amp/cab */
    FLIP_PEDAL_GATE_B,    /* duplicate GATE on path B */
    FLIP_PEDAL_COMP_B,    /* duplicate COMP on path B */
    FLIP_PEDAL_DRIVE2,    /* stacked second DRIVE on path B */
    FLIP_PEDAL_EQ_B,      /* duplicate EQ mid on path B */
    FLIP_PEDAL_MOD_B,     /* lite MOD on path B (no ring) */
    FLIP_PEDAL_AUTO,      /* automation LFO on/off */
    FLIP_PEDAL_TARGET_COUNT
};
_Static_assert(FLIP_PEDAL_TARGET_COUNT == FLIP_PEDAL_SLOTS,
               "one pedal per existing block instance");
_Static_assert(FLIP_PEDAL_SLOTS == FLIP_BLOCK_MAX,
               "board shows every instance the DSP can run");

typedef struct {
    uint8_t slot_target[FLIP_PEDAL_SLOTS]; /* permutation */
    uint8_t fs_slot[FLIP_PEDAL_FS_COUNT];  /* slot each FS stomps */
} flip_pedalboard_t;
_Static_assert(sizeof(flip_pedalboard_t) == 20,
               "pedalboard config RAM budget: 20 B, no POOL");

/* Default board: signal order, split extras after the tails,
 * footswitches on the classic live stomps DRIVE/MOD/DLY/REV. */
static inline void flip_pedalboard_default(flip_pedalboard_t *pb)
{
    for (uint8_t i = 0; i < FLIP_PEDAL_SLOTS; i++)
        pb->slot_target[i] = i;
    pb->fs_slot[0] = FLIP_PEDAL_DRIVE;
    pb->fs_slot[1] = FLIP_PEDAL_MOD;
    pb->fs_slot[2] = FLIP_PEDAL_DELAY;
    pb->fs_slot[3] = FLIP_PEDAL_REVERB;
}

/* Valid = slot_target is a permutation of the targets and
 * every footswitch points at a real slot. Anything else
 * (corrupt record, hostile editor payload) is rejected whole,
 * never partially applied. */
static inline bool flip_pedalboard_valid(const flip_pedalboard_t *pb)
{
    if (!pb) return false;
    uint32_t seen = 0;
    for (int i = 0; i < FLIP_PEDAL_SLOTS; i++) {
        uint8_t t = pb->slot_target[i];
        if (t >= FLIP_PEDAL_TARGET_COUNT || (seen & (1u << t)))
            return false;
        seen |= 1u << t;
    }
    for (int i = 0; i < FLIP_PEDAL_FS_COUNT; i++)
        if (pb->fs_slot[i] >= FLIP_PEDAL_SLOTS) return false;
    return true;
}

/* Swap two slots (reorder the board). Footswitch assignments
 * follow the pedal, not the position: a switch assigned to
 * DRIVE keeps stomping DRIVE wherever it moves. */
static inline bool flip_pedalboard_swap(flip_pedalboard_t *pb,
                                        uint8_t a, uint8_t b)
{
    if (!pb || a >= FLIP_PEDAL_SLOTS || b >= FLIP_PEDAL_SLOTS)
        return false;
    if (a == b) return true;
    uint8_t tmp = pb->slot_target[a];
    pb->slot_target[a] = pb->slot_target[b];
    pb->slot_target[b] = tmp;
    for (int i = 0; i < FLIP_PEDAL_FS_COUNT; i++) {
        if (pb->fs_slot[i] == a) pb->fs_slot[i] = b;
        else if (pb->fs_slot[i] == b) pb->fs_slot[i] = a;
    }
    return true;
}

/* Short stompbox label (<= 7 chars, fits a 51 px box at 9 px). */
static inline const char *flip_pedalboard_name(uint8_t target)
{
    static const char *names[FLIP_PEDAL_TARGET_COUNT] = {
        "GATE", "COMP", "DRIVE", "AMP", "MOD", "CAB", "DLY",
        "REV", "PITCH", "SPLIT B", "GATE B", "COMP B",
        "DRIVE2", "EQ B", "MOD B", "AUTO"
    };
    return target < FLIP_PEDAL_TARGET_COUNT ? names[target] : "?";
}

static inline bool flip_pedalboard_target_on(
    const flip_fx_params_t *p, uint8_t target)
{
    if (!p || target >= FLIP_PEDAL_TARGET_COUNT) return false;
    if (target < 8) return (p->enabled & (1u << target)) != 0;
    switch (target) {
    case FLIP_PEDAL_PITCH: return p->pitch.on != 0;
    case FLIP_PEDAL_SPLIT: return p->split.mode != 0;
    case FLIP_PEDAL_GATE_B: return p->split.gate_on != 0;
    case FLIP_PEDAL_COMP_B: return p->split.comp_on != 0;
    case FLIP_PEDAL_DRIVE2: return p->split.drive2_on != 0;
    case FLIP_PEDAL_EQ_B: return p->split.eq_mid != 50;
    case FLIP_PEDAL_MOD_B: return p->split.mod_model != 0;
    default: return p->auto_cfg.lfo_on != 0; /* AUTO */
    }
}

/* Audible = on AND its path is live. Split extras can be
 * armed while path B is off (preset state); the UI shows
 * those amber instead of pretending they sound. */
static inline bool flip_pedalboard_target_audible(
    const flip_fx_params_t *p, uint8_t target)
{
    if (!flip_pedalboard_target_on(p, target)) return false;
    if (target >= FLIP_PEDAL_GATE_B && target <= FLIP_PEDAL_MOD_B)
        return p->split.mode != 0;
    return true;
}

/* Stomp: flip the target's enable state in the preset params.
 * Turning a split extra ON also opens path B (MIX) when it was
 * off, so the stomp is always audible; turning it off leaves
 * path B as the preset had it. EQ B stomps flat <-> +mid
 * (65). MOD B stomps off <-> TREMOLO (PARA cycles the lite
 * models). Returns true when params changed. */
static inline bool flip_pedalboard_toggle(flip_fx_params_t *p,
                                          uint8_t target)
{
    if (!p || target >= FLIP_PEDAL_TARGET_COUNT) return false;
    if (target < 8) {
        p->enabled ^= (uint8_t)(1u << target);
        return true;
    }
    switch (target) {
    case FLIP_PEDAL_PITCH:
        p->pitch.on = p->pitch.on ? 0 : 1;
        return true;
    case FLIP_PEDAL_SPLIT:
        p->split.mode = p->split.mode ? 0 : 1; /* MIX */
        return true;
    case FLIP_PEDAL_GATE_B:
        p->split.gate_on = p->split.gate_on ? 0 : 1;
        if (p->split.gate_on && !p->split.mode) p->split.mode = 1;
        return true;
    case FLIP_PEDAL_COMP_B:
        p->split.comp_on = p->split.comp_on ? 0 : 1;
        if (p->split.comp_on && !p->split.mode) p->split.mode = 1;
        return true;
    case FLIP_PEDAL_DRIVE2:
        p->split.drive2_on = p->split.drive2_on ? 0 : 1;
        if (p->split.drive2_on && !p->split.mode) p->split.mode = 1;
        return true;
    case FLIP_PEDAL_EQ_B:
        p->split.eq_mid = p->split.eq_mid != 50 ? 50 : 65;
        if (p->split.eq_mid != 50 && !p->split.mode)
            p->split.mode = 1;
        return true;
    case FLIP_PEDAL_MOD_B:
        p->split.mod_model = p->split.mod_model
                                 ? FLIP_SPLIT_MOD_OFF
                                 : FLIP_SPLIT_MOD_TREMOLO;
        if (p->split.mod_model && !p->split.mode) p->split.mode = 1;
        return true;
    default: /* AUTO */
        p->auto_cfg.lfo_on = p->auto_cfg.lfo_on ? 0 : 1;
        return true;
    }
}

/* Model ID a pedal currently carries (for the box sublabel /
 * editor), 0 for model-less pedals. SPLIT B shows its amp
 * voicing; MOD B the lite model; PITCH the interval mode. */
static inline uint8_t flip_pedalboard_model_id(
    const flip_fx_params_t *p, uint8_t target)
{
    if (!p) return 0;
    switch (target) {
    case FLIP_PEDAL_DRIVE: return p->drive_model;
    case FLIP_PEDAL_AMP: return p->amp_model;
    case FLIP_PEDAL_MOD: return p->mod_model;
    case FLIP_PEDAL_CAB: return p->cab_model;
    case FLIP_PEDAL_DELAY: return p->delay_model;
    case FLIP_PEDAL_REVERB: return p->reverb_model;
    case FLIP_PEDAL_PITCH: return p->pitch.mode;
    case FLIP_PEDAL_SPLIT: return p->split.amp_model;
    case FLIP_PEDAL_DRIVE2: return p->split.drive2_model;
    case FLIP_PEDAL_MOD_B: return p->split.mod_model;
    default: return 0;
    }
}

/* PARA on a pedal: next model of the existing block (same
 * model sets as the MODEL screen / editor PIDs). Model-less
 * pedals return false and change nothing. Cycling MOD B from
 * off lands on TREMOLO and opens path B, like a stomp. */
static inline bool flip_pedalboard_cycle_model(
    flip_fx_params_t *p, uint8_t target)
{
    if (!p || target >= FLIP_PEDAL_TARGET_COUNT) return false;
    switch (target) {
    case FLIP_PEDAL_DRIVE:
        p->drive_model = (uint8_t)((p->drive_model + 1u) %
                                   FLIP_DRIVE_MODEL_COUNT);
        return true;
    case FLIP_PEDAL_AMP:
        p->amp_model = (uint8_t)((p->amp_model + 1u) %
                                 FLIP_AMP_MODEL_COUNT);
        return true;
    case FLIP_PEDAL_MOD:
        p->mod_model = (uint8_t)((p->mod_model + 1u) %
                                 FLIP_MOD_MODEL_COUNT);
        return true;
    case FLIP_PEDAL_CAB:
        p->cab_model = (uint8_t)((p->cab_model + 1u) %
                                 FLIP_CAB_MODEL_COUNT);
        return true;
    case FLIP_PEDAL_DELAY:
        p->delay_model = (uint8_t)((p->delay_model + 1u) %
                                   FLIP_DELAY_MODEL_COUNT);
        return true;
    case FLIP_PEDAL_REVERB:
        p->reverb_model = (uint8_t)((p->reverb_model + 1u) %
                                    FLIP_REVERB_MODEL_COUNT);
        return true;
    case FLIP_PEDAL_PITCH:
        p->pitch.mode = (uint8_t)((p->pitch.mode + 1u) %
                                  FLIP_PITCH_MODE_COUNT);
        p->pitch.on = 1; /* like PITCH PARA: next mode = on */
        return true;
    case FLIP_PEDAL_SPLIT:
        p->split.amp_model = (uint8_t)((p->split.amp_model + 1u) %
                                       FLIP_AMP_MODEL_COUNT);
        return true;
    case FLIP_PEDAL_DRIVE2:
        p->split.drive2_model =
            (uint8_t)((p->split.drive2_model + 1u) %
                      FLIP_DRIVE_MODEL_COUNT);
        return true;
    case FLIP_PEDAL_MOD_B:
        p->split.mod_model = (uint8_t)(
            p->split.mod_model % (FLIP_SPLIT_MOD_COUNT - 1) + 1);
        if (!p->split.mode) p->split.mode = 1;
        return true;
    default:
        return false;
    }
}

/* LED masks over slots (bit i = slot i), from heard params. */
static inline uint16_t flip_pedalboard_on_mask(
    const flip_pedalboard_t *pb, const flip_fx_params_t *p)
{
    uint16_t mask = 0;
    if (!pb) return 0;
    for (int i = 0; i < FLIP_PEDAL_SLOTS; i++)
        if (flip_pedalboard_target_on(p, pb->slot_target[i]))
            mask |= (uint16_t)(1u << i);
    return mask;
}
static inline uint16_t flip_pedalboard_audible_mask(
    const flip_pedalboard_t *pb, const flip_fx_params_t *p)
{
    uint16_t mask = 0;
    if (!pb) return 0;
    for (int i = 0; i < FLIP_PEDAL_SLOTS; i++)
        if (flip_pedalboard_target_audible(p, pb->slot_target[i]))
            mask |= (uint16_t)(1u << i);
    return mask;
}

/* 240x240 layout: 4x4 stompboxes under the topbar, serpentine
 * signal flow (row 0 L->R, row 1 R->L, ...) like a wired
 * board / the HOME chain. Box 51x36, gaps 4, board area
 * x 12..228, y 56..212; footer hint overlays below. */
#define FLIP_PEDAL_BOX_W 51
#define FLIP_PEDAL_BOX_H 36
#define FLIP_PEDAL_BOARD_X 12
#define FLIP_PEDAL_BOARD_Y 56
static inline void flip_pedalboard_rect(uint8_t slot, int *x,
                                        int *y, int *w, int *h)
{
    int row = (slot & 15) / 4, col = (slot & 15) % 4;
    if (row & 1) col = 3 - col; /* serpentine */
    *x = FLIP_PEDAL_BOARD_X + col * (FLIP_PEDAL_BOX_W + 4);
    *y = FLIP_PEDAL_BOARD_Y + row * (FLIP_PEDAL_BOX_H + 4);
    *w = FLIP_PEDAL_BOX_W;
    *h = FLIP_PEDAL_BOX_H;
}
#ifdef __cplusplus
}
#endif
#endif /* FLIP_PEDALBOARD_H */
