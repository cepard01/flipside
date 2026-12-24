/*
 * flip_battery.c — battery gauge logic. See flip_battery.h for
 * the honesty contract (ch9 UNVERIFIED: no percent is reported
 * until a verified calibration is installed).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_battery.h"
#include <string.h>

/* Shipped default: placeholder span, explicitly unverified. The
 * numbers are NOT a measured divider; they exist only so the
 * struct is well-formed. verified=false is what matters. */
static const flip_battery_cal_t default_cal = { 0, 4095, false };

static flip_battery_cal_t cal;
static flip_battery_status_t status;
static int32_t ema_q8;          /* filtered raw, Q8 */
static bool ema_seeded;
static uint32_t invalid_streak;

static void clear_reading(void)
{
    status.state = FLIP_BATTERY_UNKNOWN;
    status.percent = -1;
    status.raw_filtered = 0;
    ema_q8 = 0;
    ema_seeded = false;
    invalid_streak = 0;
}

void flip_battery_reset(void)
{
    cal = default_cal;
    memset(&status, 0, sizeof(status));
    status.verified = false;
    clear_reading();
}

void flip_battery_set_calibration(const flip_battery_cal_t *c)
{
    flip_battery_reset();
    if (!c || c->raw_full <= c->raw_empty)
        return; /* degenerate: stay on the unverified default */
    cal = *c;
    status.verified = cal.verified;
}

/* Percent from the filtered raw count, clamped to 0..100.
 * Only called with a verified, non-degenerate calibration. */
static int percent_of(uint16_t raw)
{
    int32_t span = (int32_t)cal.raw_full - (int32_t)cal.raw_empty;
    int32_t num = ((int32_t)raw - (int32_t)cal.raw_empty) * 100;
    int32_t pct = num / span;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return (int)pct;
}

/* Classify with hysteresis against the previous state, so a
 * reading parked on a threshold does not flap the icon. */
static flip_battery_state_t classify(int pct,
                                     flip_battery_state_t prev)
{
    if (pct <= 10 || (prev == FLIP_BATTERY_CRITICAL && pct <= 13))
        return FLIP_BATTERY_CRITICAL;
    if (pct <= 20 || (prev == FLIP_BATTERY_LOW && pct <= 23))
        return FLIP_BATTERY_LOW;
    if (pct >= 98 || (prev == FLIP_BATTERY_FULL && pct >= 95))
        return FLIP_BATTERY_FULL;
    return FLIP_BATTERY_NORMAL;
}

void flip_battery_feed(int32_t raw)
{
    if (raw <= 0 || raw >= 4095) {
        /* Out of range or railed: open/short/wrong channel. */
        status.invalid++;
        if (++invalid_streak >= 3) {
            /* Sustained nonsense: stop believing the last
             * reading. The next valid sample reseeds. */
            clear_reading();
            invalid_streak = 3; /* stay UNKNOWN until valid */
        }
        return;
    }
    invalid_streak = 0;
    status.samples++;
    if (!ema_seeded) {
        ema_q8 = raw << 8;
        ema_seeded = true;
    } else {
        ema_q8 += ((raw << 8) - ema_q8) / 4;
    }
    status.raw_filtered = (uint16_t)((ema_q8 + 128) >> 8);
    if (!cal.verified) {
        /* Tracked for bring-up diagnostics only. */
        status.state = FLIP_BATTERY_UNKNOWN;
        status.percent = -1;
        return;
    }
    status.percent = percent_of(status.raw_filtered);
    status.state = classify(status.percent, status.state);
}

const flip_battery_status_t *flip_battery_status(void)
{
    return &status;
}

const char *flip_battery_state_name(flip_battery_state_t state)
{
    switch (state) {
    case FLIP_BATTERY_CRITICAL: return "CRITICAL";
    case FLIP_BATTERY_LOW:      return "LOW";
    case FLIP_BATTERY_NORMAL:   return "NORMAL";
    case FLIP_BATTERY_FULL:     return "FULL";
    default:                    return "UNKNOWN";
    }
}
