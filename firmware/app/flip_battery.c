/*
 * flip_battery.c — battery gauge logic. See flip_battery.h for
 * the honesty contract (ch9 stock-traced, divider unknown: the
 * stock-equivalent zone/fill plus a low-confidence, interval-
 * carrying estimate are reported, never an unlabelled percent,
 * until a verified calibration is installed).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_battery.h"
#include <stdio.h>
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
    status.zone = FLIP_BATTERY_ZONE_UNKNOWN;
    status.fill_permille = -1;
    status.est_percent = -1;
    status.est_lo = -1;
    status.est_hi = -1;
    status.confidence = FLIP_BATTERY_CONF_NONE;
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

/* Stock-equivalent zone/fill from the filtered raw count
 * (anchors measured against the stock icon, flip_battery.h).
 * Fill is linear between (2200, 222 permille) and (2500,
 * 1000): at raw 2400 (10-bit 600) that is 740 permille, inside
 * the stock icon's measured 13/18..14/18 width bin. The red
 * zone has no fill, exactly like stock. This is a fill, not a
 * percent: no empty-count is claimed. */
static void stock_zone_fill(uint16_t raw)
{
    if (raw < FLIP_BATTERY_STOCK_RED_BELOW_12) {
        status.zone = FLIP_BATTERY_ZONE_RED;
        status.fill_permille = 0;
    } else if (raw >= FLIP_BATTERY_STOCK_FULL_12) {
        status.zone = FLIP_BATTERY_ZONE_FULL;
        status.fill_permille = 1000;
    } else {
        int32_t num = (int32_t)(raw - FLIP_BATTERY_STOCK_RED_BELOW_12) *
                      (1000 - FLIP_BATTERY_STOCK_FILL_START_PERMILLE);
        int32_t den = (int32_t)(FLIP_BATTERY_STOCK_FULL_12 -
                                FLIP_BATTERY_STOCK_RED_BELOW_12);
        status.zone = FLIP_BATTERY_ZONE_NORMAL;
        status.fill_permille =
            FLIP_BATTERY_STOCK_FILL_START_PERMILLE + (int)(num / den);
    }
}

/* Stock-scale estimate with interval (model in flip_battery.h).
 * Integer permille throughout so the outward rounding to
 * multiples of 5 is exact, with no float on the chip path.
 * Only the NORMAL zone gets a point estimate; RED is censored
 * below the lowest anchor (upper bound only) and FULL is
 * saturated (95 cap, interval 95..100). */
static int est_permille_of(uint16_t raw, uint16_t empty)
{
    int32_t span = (int32_t)FLIP_BATTERY_STOCK_FULL_12 - empty;
    int32_t num = ((int32_t)raw - empty) * 1000;
    return (int)(num / span);
}

static void stock_estimate(uint16_t raw)
{
    if (status.zone == FLIP_BATTERY_ZONE_RED) {
        status.est_percent = -1;
        status.est_lo = 0;
        status.est_hi = 25; /* bound at the 550 anchor, rounded up */
        status.confidence = FLIP_BATTERY_CONF_NONE;
        return;
    }
    if (status.zone == FLIP_BATTERY_ZONE_FULL) {
        status.est_percent = 95; /* saturated: never "~100% EST" */
        status.est_lo = 95;
        status.est_hi = 100;
        status.confidence = FLIP_BATTERY_CONF_LOW;
        return;
    }
    /* NORMAL: both pixel-consistent empty ends, widened by
     * half an icon pixel (1000/36 = 27 permille, applied as
     * 30), clamped, then rounded outward to multiples of 5%. */
    int a = est_permille_of(raw, FLIP_BATTERY_EST_EMPTY_LO_12);
    int b = est_permille_of(raw, FLIP_BATTERY_EST_EMPTY_HI_12);
    int lo = (a < b ? a : b) - 30;
    int hi = (a > b ? a : b) + 30;
    if (lo < 0) lo = 0;
    if (hi > 1000) hi = 1000;
    status.est_lo = (lo / 50) * 5;
    status.est_hi = ((hi + 49) / 50) * 5;
    /* Centre from the empty-range midpoint, floored to 5% so
     * the point estimate never overclaims its interval. */
    int centre = est_permille_of(
        raw, (FLIP_BATTERY_EST_EMPTY_LO_12 +
              FLIP_BATTERY_EST_EMPTY_HI_12) / 2);
    int est = (centre / 50) * 5;
    if (est > 95) est = 95;
    if (est < 0) est = 0;
    status.est_percent = est;
    status.confidence = FLIP_BATTERY_CONF_LOW;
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
    stock_zone_fill(status.raw_filtered);
    if (!cal.verified) {
        /* Stock zone/fill + estimate + raw; percent/state stay
         * unknown so nothing downstream acts on the estimate. */
        status.state = FLIP_BATTERY_UNKNOWN;
        status.percent = -1;
        stock_estimate(status.raw_filtered);
        return;
    }
    status.percent = percent_of(status.raw_filtered);
    status.state = classify(status.percent, status.state);
    status.fill_permille = status.percent * 10;
    /* A verified percent replaces the estimate outright. */
    status.est_percent = -1;
    status.est_lo = -1;
    status.est_hi = -1;
    status.confidence = FLIP_BATTERY_CONF_VERIFIED;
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

const char *flip_battery_zone_name(flip_battery_zone_t zone)
{
    switch (zone) {
    case FLIP_BATTERY_ZONE_RED:    return "RED";
    case FLIP_BATTERY_ZONE_NORMAL: return "NORMAL";
    case FLIP_BATTERY_ZONE_FULL:   return "FULL";
    default:                       return "UNKNOWN";
    }
}

const char *flip_battery_confidence_name(
    flip_battery_confidence_t confidence)
{
    switch (confidence) {
    case FLIP_BATTERY_CONF_LOW:      return "LOW";
    case FLIP_BATTERY_CONF_VERIFIED: return "VERIFIED";
    default:                         return "NONE";
    }
}

void flip_battery_format_value(const flip_battery_status_t *b,
                               char *buf, uint32_t cap)
{
    if (!buf || cap == 0)
        return;
    if (b && b->verified && b->percent >= 0)
        snprintf(buf, cap, "%d%%", b->percent);
    else if (b && b->est_percent >= 0 &&
             b->confidence == FLIP_BATTERY_CONF_LOW)
        snprintf(buf, cap, "~%d%% EST", b->est_percent);
    else
        snprintf(buf, cap, "--%%");
}

void flip_battery_format_sub(const flip_battery_status_t *b,
                             char *buf, uint32_t cap)
{
    if (!buf || cap == 0)
        return;
    if (!b) {
        snprintf(buf, cap, "ch9 raw 0 UNKNOWN");
    } else if (b->verified && b->percent >= 0) {
        snprintf(buf, cap, "%s", flip_battery_state_name(b->state));
    } else if (b->est_percent >= 0 &&
               b->confidence == FLIP_BATTERY_CONF_LOW) {
        snprintf(buf, cap, "EST %d-%d%% low conf ch9 %u",
                 b->est_lo, b->est_hi, (unsigned)b->raw_filtered);
    } else if (b->zone == FLIP_BATTERY_ZONE_RED) {
        snprintf(buf, cap, "EST <%d%% low conf ch9 %u",
                 b->est_hi, (unsigned)b->raw_filtered);
    } else {
        snprintf(buf, cap, "ch9 raw %u %s",
                 (unsigned)b->raw_filtered,
                 flip_battery_zone_name(b->zone));
    }
}
