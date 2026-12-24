#ifndef FLIP_POWER_H
#define FLIP_POWER_H
/*
 * flip_power.h — power states: charging detection, idle
 * dim/sleep/wake, low-battery preset save (portable, host-
 * testable; block H).
 *
 * Honesty contract, same as flip_battery.h: there is no
 * verified charge-status pin, VBUS sense line or divider
 * calibration on this board (the chip USB stack has no VBUS
 * input wired; presence is probed from the SIE). So charging
 * is a *model* over two observables only:
 *
 *   1. USB link state (OFF / ATTACHED / CONFIGURED). A host
 *      on the cable means external power is present; it does
 *      not by itself prove the cell is charging. A dumb
 *      charger may not answer the SIE at all, so USB OFF does
 *      not prove external power is absent either.
 *   2. The ch9 raw-count trend (flip_battery_status), sampled
 *      at 1 Hz into a ring and compared over a window. A
 *      sustained rise is the only charging evidence available;
 *      a sustained fall is discharge. Flat/unknown trend with
 *      a host attached reports EXT_POWER, never CHARGING.
 *
 * Trend thresholds are in 12-bit counts over the window and
 * are deliberately coarse: the stock icon scale spans only
 * ~300 counts from red to full, load changes move the raw
 * count, and no divider is measured. The model therefore
 * needs a minimum span before it says anything and confirms
 * every charge-state change over several evaluations.
 *
 * Sleep is a firmware state, not a claimed chip power mode:
 * no AC791N sleep register is documented in this repo, so
 * entering SLEEP means the app mutes audio, blanks the
 * backlight and stops rendering while still polling input
 * for wake. Whether the chip HAL can later drop clocks or
 * enter a real low-power mode is UNVERIFIED and stays a HAL
 * decision behind the same events.
 *
 * Low battery uses only what the gauge may honestly report:
 * the stock RED zone (unverified calibration) or the
 * verified LOW/CRITICAL states. The estimate percent never
 * drives a save or a sleep. On the low edge the model asks
 * the app to save a dirty preset once per low episode; on a
 * verified CRITICAL edge with no external power it asks for
 * sleep after the save. RED alone never forces sleep: stock
 * shows no shutdown state even at raw 0 (flip_battery.h).
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#include "flip_battery.h"
#ifdef __cplusplus
extern "C" {
#endif

/* USB link as the power model sees it (mirrors flip_hal.h
 * without depending on the HAL, so the model stays portable
 * and unit-testable with scripted inputs). */
typedef enum {
    FLIP_POWER_USB_OFF = 0,      /* no answering SIE/host */
    FLIP_POWER_USB_ATTACHED,     /* pull-up/SIE, unconfigured */
    FLIP_POWER_USB_CONFIGURED    /* host configured endpoints */
} flip_power_usb_t;

typedef enum {
    FLIP_POWER_ACTIVE = 0,
    FLIP_POWER_DIMMED,   /* idle: backlight low, still playing */
    FLIP_POWER_SLEEP     /* idle/low: muted, blank, wake-poll */
} flip_power_state_t;

typedef enum {
    FLIP_POWER_CHARGE_UNKNOWN = 0, /* no reading / no span yet */
    FLIP_POWER_DISCHARGING,        /* trend falling, no host */
    FLIP_POWER_EXT_POWER,          /* host present, trend flat
                                      or unknown: powered, charge
                                      state not claimed */
    FLIP_POWER_CHARGING,           /* trend rising (host, or a
                                      dumb charger the SIE
                                      cannot see: inferred) */
    FLIP_POWER_CHARGED             /* host present, full zone,
                                      trend not rising */
} flip_power_charge_t;

/* Events returned by flip_power_tick (bitmask). The app owns
 * the actions; the model owns the decisions and their order:
 * SAVE_PRESET is always emitted before SLEEP_ENTER for the
 * same transition, and SLEEP_ENTER is withheld until the
 * preset is no longer dirty (or the save is reported failed
 * and the retry budget runs out: see flip_power_save_done). */
enum {
    FLIP_POWER_EV_NONE        = 0,
    FLIP_POWER_EV_SAVE_PRESET = 1u << 0, /* low edge / pre-sleep */
    FLIP_POWER_EV_DIM         = 1u << 1, /* backlight low */
    FLIP_POWER_EV_UNDIM       = 1u << 2, /* backlight restore */
    FLIP_POWER_EV_SLEEP_ENTER = 1u << 3, /* mute + blank */
    FLIP_POWER_EV_WAKE        = 1u << 4, /* activity/USB wake */
    FLIP_POWER_EV_LOW_WARN    = 1u << 5, /* low episode started */
    FLIP_POWER_EV_CHARGE      = 1u << 6  /* charge state changed */
};

typedef struct {
    uint32_t dim_after_ms;      /* idle -> DIMMED (0 = never) */
    uint32_t sleep_after_ms;    /* idle -> SLEEP (0 = never) */
    uint32_t trend_window_ms;   /* raw-trend comparison window */
    uint32_t trend_min_span_ms; /* span needed before trend */
    int32_t  trend_rise_counts; /* delta >= this: rising */
    int32_t  trend_fall_counts; /* delta <= -this: falling */
    uint32_t low_confirm_ms;    /* low must persist this long */
    uint32_t charge_confirm;    /* evaluations to confirm a
                                   charge-state change */
    bool     sleep_on_usb;      /* allow idle sleep while a
                                   host is configured (editor
                                   sessions default to no) */
} flip_power_config_t;

/* Shipped defaults: dim 90 s, sleep 10 min, trend over
 * 2 min (span >= 60 s, +/-12 counts), low confirmed after
 * 10 s, charge changes confirmed over 3 evaluations. */
extern const flip_power_config_t flip_power_default_config;

typedef struct {
    uint32_t now_ms;
    const flip_battery_status_t *battery; /* may be NULL */
    flip_power_usb_t usb;
    bool activity;        /* buttons/encoder/audio/MIDI now */
    bool preset_dirty;    /* unsaved edits exist */
    bool streaming;       /* USB audio streaming: no sleep */
} flip_power_input_t;

typedef struct {
    flip_power_state_t state;
    flip_power_charge_t charge;
    bool ext_power;       /* host on the cable (USB != OFF) */
    bool charge_inferred; /* CHARGING with USB OFF: dumb
                             charger inferred from trend */
    bool low;             /* confirmed low episode active */
    bool critical;        /* verified CRITICAL (never from
                             the estimate or the red zone) */
    int32_t trend_delta;  /* counts over the window, valid
                             only when trend_valid */
    bool trend_valid;
    uint32_t idle_ms;     /* time since last activity */
    uint32_t saves_asked; /* SAVE_PRESET events emitted */
    uint32_t sleeps;      /* SLEEP_ENTER events emitted */
    uint32_t wakes;       /* WAKE events emitted */
} flip_power_status_t;

/* Reset to ACTIVE/UNKNOWN with the default config. Called
 * from flip_app_init. */
void flip_power_reset(void);
/* Install a config (tests, future settings) and reset.
 * NULL restores the defaults. Degenerate values are clamped
 * to safe minimums rather than trusted. */
void flip_power_set_config(const flip_power_config_t *cfg);

/* Advance the model. Call at a steady cadence (the app uses
 * its 250 ms battery tick; trend sampling throttles itself
 * to 1 Hz). Returns the event bitmask for this tick. All
 * time math is wrap-safe unsigned delta. */
uint32_t flip_power_tick(const flip_power_input_t *in);

/* Report the outcome of a SAVE_PRESET the app performed.
 * A failed save before sleep is retried on later ticks up
 * to a small budget, then sleep proceeds anyway (a flat
 * battery loses the edit either way; staying awake only
 * hastens it) and the failure stays counted in the status
 * via saves_asked vs the app's own bookkeeping. */
void flip_power_save_done(bool ok);

const flip_power_status_t *flip_power_status(void);
const char *flip_power_state_name(flip_power_state_t state);
const char *flip_power_charge_name(flip_power_charge_t charge);

#ifdef __cplusplus
}
#endif
#endif
