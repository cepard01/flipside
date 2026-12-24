/*
 * flip_power.c — power-state model. See flip_power.h for the
 * honesty contract (no charge pin/VBUS sense/divider known:
 * charging is inferred from USB presence + ch9 raw trend,
 * sleep is a firmware state, low uses RED zone or verified
 * states only, never the estimate).
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_power.h"
#include <string.h>

const flip_power_config_t flip_power_default_config = {
    90000u,   /* dim after 90 s idle */
    600000u,  /* sleep after 10 min idle */
    120000u,  /* trend window 2 min */
    60000u,   /* trend needs >= 60 s span */
    12,       /* rising: +12 counts over the window */
    12,       /* falling: -12 counts */
    10000u,   /* low confirmed after 10 s */
    3u,       /* charge change: 3 evaluations */
    false     /* no idle sleep during an editor session */
};

#define TREND_RING 256u /* 1 Hz samples: window caps at 255 s */
#define SAVE_RETRY_BUDGET 3u
#define SAVE_PENDING_TIMEOUT_MS 15000u
#define LOW_RESAVE_MIN_MS 60000u

static flip_power_config_t cfg;
static flip_power_status_t status;
static bool have_time;
static uint32_t last_activity_ms;
static flip_power_usb_t prev_usb;

/* Trend ring of (t, raw_filtered), oldest at trend_head. */
static struct { uint32_t t; uint16_t raw; } trend[TREND_RING];
static uint32_t trend_head, trend_count;
static uint32_t last_sample_ms;
static bool have_sample;

/* Charge-state confirmation. */
static flip_power_charge_t charge_candidate;
static uint32_t charge_candidate_count;

/* Low-episode bookkeeping. */
static bool low_timing;
static uint32_t low_since_ms;
static bool crit_timing;
static uint32_t crit_since_ms;
static bool low_save_asked;      /* this episode, dirty at edge */
static uint32_t last_low_save_ms;
static bool have_low_save;

/* Pre-sleep save handshake. */
static bool pending_sleep;
static uint32_t pending_sleep_since_ms;
static bool save_outstanding;
static uint32_t save_retries;
static bool save_failed_retry;   /* re-ask on the next tick */

static void clamp_config(void)
{
    if (cfg.trend_min_span_ms < 1000u)
        cfg.trend_min_span_ms = 1000u;
    if (cfg.trend_window_ms < cfg.trend_min_span_ms)
        cfg.trend_window_ms = cfg.trend_min_span_ms;
    if (cfg.trend_window_ms > (TREND_RING - 1u) * 1000u)
        cfg.trend_window_ms = (TREND_RING - 1u) * 1000u;
    if (cfg.trend_rise_counts < 1) cfg.trend_rise_counts = 1;
    if (cfg.trend_fall_counts < 1) cfg.trend_fall_counts = 1;
    if (cfg.charge_confirm < 1u) cfg.charge_confirm = 1u;
    if (cfg.sleep_after_ms && cfg.dim_after_ms >= cfg.sleep_after_ms)
        cfg.dim_after_ms = 0; /* dim would never be seen */
}

void flip_power_reset(void)
{
    cfg = flip_power_default_config;
    memset(&status, 0, sizeof(status));
    status.state = FLIP_POWER_ACTIVE;
    status.charge = FLIP_POWER_CHARGE_UNKNOWN;
    have_time = false;
    last_activity_ms = 0;
    prev_usb = FLIP_POWER_USB_OFF;
    trend_head = trend_count = 0;
    have_sample = false;
    last_sample_ms = 0;
    charge_candidate = FLIP_POWER_CHARGE_UNKNOWN;
    charge_candidate_count = 0;
    low_timing = crit_timing = false;
    low_since_ms = crit_since_ms = 0;
    low_save_asked = false;
    have_low_save = false;
    last_low_save_ms = 0;
    pending_sleep = false;
    pending_sleep_since_ms = 0;
    save_outstanding = false;
    save_retries = 0;
    save_failed_retry = false;
}

void flip_power_set_config(const flip_power_config_t *c)
{
    flip_power_reset();
    if (c) {
        cfg = *c;
        clamp_config();
    }
}

void flip_power_save_done(bool ok)
{
    if (!save_outstanding)
        return;
    save_outstanding = false;
    if (ok)
        return;
    if (pending_sleep && save_retries < SAVE_RETRY_BUDGET)
        save_failed_retry = true;
    /* Budget exhausted: the next tick sleeps anyway (see
     * flip_power.h); a low-episode save failure is simply
     * re-asked under the LOW_RESAVE_MIN_MS rule. */
}

/* ---- trend -------------------------------------------------- */

static void trend_sample(uint32_t now, const flip_battery_status_t *b)
{
    if (!b || b->zone == FLIP_BATTERY_ZONE_UNKNOWN ||
        b->raw_filtered == 0)
        return;
    if (have_sample && (uint32_t)(now - last_sample_ms) < 1000u)
        return;
    have_sample = true;
    last_sample_ms = now;
    uint32_t idx = (trend_head + trend_count) % TREND_RING;
    trend[idx].t = now;
    trend[idx].raw = b->raw_filtered;
    if (trend_count < TREND_RING)
        trend_count++;
    else
        trend_head = (trend_head + 1u) % TREND_RING;
    /* Drop samples older than the window (keep the newest). */
    while (trend_count > 1u &&
           (uint32_t)(now - trend[trend_head].t) >
               cfg.trend_window_ms) {
        trend_head = (trend_head + 1u) % TREND_RING;
        trend_count--;
    }
    status.trend_valid = false;
    status.trend_delta = 0;
    if (trend_count >= 2u) {
        uint32_t newest = (trend_head + trend_count - 1u) %
                          TREND_RING;
        uint32_t span = (uint32_t)(trend[newest].t -
                                   trend[trend_head].t);
        if (span >= cfg.trend_min_span_ms) {
            status.trend_valid = true;
            status.trend_delta = (int32_t)trend[newest].raw -
                                 (int32_t)trend[trend_head].raw;
        }
    }
}

/* ---- charge state ------------------------------------------- */

static flip_power_charge_t charge_desired(
    const flip_battery_status_t *b, bool ext)
{
    if (!b || b->zone == FLIP_BATTERY_ZONE_UNKNOWN)
        return FLIP_POWER_CHARGE_UNKNOWN;
    bool rising = status.trend_valid &&
                  status.trend_delta >= cfg.trend_rise_counts;
    bool falling = status.trend_valid &&
                   status.trend_delta <= -cfg.trend_fall_counts;
    bool full = b->zone == FLIP_BATTERY_ZONE_FULL ||
                (b->verified && b->state == FLIP_BATTERY_FULL);
    if (rising)
        return FLIP_POWER_CHARGING;
    if (ext) {
        if (full && status.trend_valid && !falling)
            return FLIP_POWER_CHARGED;
        return FLIP_POWER_EXT_POWER;
    }
    if (status.trend_valid)
        return FLIP_POWER_DISCHARGING; /* falling or flat: the
                                          cell is the only source
                                          the model can see */
    return FLIP_POWER_CHARGE_UNKNOWN;
}

static uint32_t charge_update(const flip_battery_status_t *b,
                              bool ext)
{
    flip_power_charge_t want = charge_desired(b, ext);
    if (want == status.charge) {
        charge_candidate_count = 0;
        return FLIP_POWER_EV_NONE;
    }
    if (want == charge_candidate)
        charge_candidate_count++;
    else {
        charge_candidate = want;
        charge_candidate_count = 1;
    }
    if (charge_candidate_count < cfg.charge_confirm)
        return FLIP_POWER_EV_NONE;
    status.charge = want;
    charge_candidate_count = 0;
    status.charge_inferred =
        want == FLIP_POWER_CHARGING && !ext;
    return FLIP_POWER_EV_CHARGE;
}

/* ---- sleep entry -------------------------------------------- */

static uint32_t enter_sleep(void)
{
    pending_sleep = false;
    save_outstanding = false;
    save_failed_retry = false;
    save_retries = 0;
    status.state = FLIP_POWER_SLEEP;
    status.sleeps++;
    return FLIP_POWER_EV_SLEEP_ENTER;
}

/* Request sleep, saving a dirty preset first. Returns events;
 * SLEEP_ENTER may be deferred to a later tick. */
static uint32_t request_sleep(uint32_t now, bool dirty)
{
    if (!pending_sleep) {
        pending_sleep = true;
        pending_sleep_since_ms = now;
        save_retries = 0;
    }
    if (!dirty)
        return enter_sleep();
    if (save_failed_retry) {
        save_failed_retry = false;
        save_retries++;
        save_outstanding = true;
        status.saves_asked++;
        return FLIP_POWER_EV_SAVE_PRESET;
    }
    if (save_outstanding)
        return FLIP_POWER_EV_NONE; /* app is saving */
    if (save_retries >= SAVE_RETRY_BUDGET)
        return enter_sleep(); /* documented give-up */
    if ((uint32_t)(now - pending_sleep_since_ms) >=
        SAVE_PENDING_TIMEOUT_MS)
        return enter_sleep(); /* app never answered */
    save_outstanding = true;
    status.saves_asked++;
    return FLIP_POWER_EV_SAVE_PRESET;
}

/* ---- main tick ---------------------------------------------- */

uint32_t flip_power_tick(const flip_power_input_t *in)
{
    if (!in)
        return FLIP_POWER_EV_NONE;
    uint32_t now = in->now_ms;
    uint32_t ev = FLIP_POWER_EV_NONE;
    if (!have_time) {
        have_time = true;
        last_activity_ms = now; /* boot is activity */
        prev_usb = in->usb;
    }
    bool ext = in->usb != FLIP_POWER_USB_OFF;
    status.ext_power = ext;
    bool usb_attach_edge = prev_usb == FLIP_POWER_USB_OFF && ext;
    prev_usb = in->usb;

    trend_sample(now, in->battery);
    ev |= charge_update(in->battery, ext);
    if (status.charge != FLIP_POWER_CHARGING)
        status.charge_inferred = false;
    else if (ext)
        status.charge_inferred = false;

    /* Low / critical confirmation (RED zone or verified
     * states only; the estimate never drives this). */
    const flip_battery_status_t *b = in->battery;
    bool low_raw = b && (b->zone == FLIP_BATTERY_ZONE_RED ||
                   (b->verified &&
                    (b->state == FLIP_BATTERY_LOW ||
                     b->state == FLIP_BATTERY_CRITICAL)));
    bool crit_raw = b && b->verified &&
                    b->state == FLIP_BATTERY_CRITICAL;
    if (low_raw) {
        if (!low_timing) {
            low_timing = true;
            low_since_ms = now;
        }
        if (!status.low &&
            (uint32_t)(now - low_since_ms) >= cfg.low_confirm_ms) {
            status.low = true;
            low_save_asked = false;
            ev |= FLIP_POWER_EV_LOW_WARN;
        }
    } else {
        low_timing = false;
        status.low = false;
        low_save_asked = false;
    }
    if (crit_raw) {
        if (!crit_timing) {
            crit_timing = true;
            crit_since_ms = now;
        }
        status.critical =
            (uint32_t)(now - crit_since_ms) >= cfg.low_confirm_ms;
    } else {
        crit_timing = false;
        status.critical = false;
    }
    /* Low-episode preset save: once at the edge if dirty,
     * then at most once a minute while dirty persists (the
     * user may keep editing on a dying battery; each save is
     * journal-atomic, so this never tears the old record). */
    if (status.low && in->preset_dirty && !save_outstanding &&
        status.state != FLIP_POWER_SLEEP &&
        (!low_save_asked ||
         (have_low_save &&
          (uint32_t)(now - last_low_save_ms) >=
              LOW_RESAVE_MIN_MS))) {
        low_save_asked = true;
        have_low_save = true;
        last_low_save_ms = now;
        save_outstanding = true;
        status.saves_asked++;
        ev |= FLIP_POWER_EV_SAVE_PRESET;
    }

    /* Activity / wake. */
    if (in->activity || usb_attach_edge) {
        last_activity_ms = now;
        pending_sleep = false;
        save_failed_retry = false;
        if (status.state == FLIP_POWER_SLEEP) {
            status.state = FLIP_POWER_ACTIVE;
            status.wakes++;
            ev |= FLIP_POWER_EV_WAKE;
        } else if (status.state == FLIP_POWER_DIMMED &&
                   in->activity) {
            status.state = FLIP_POWER_ACTIVE;
            ev |= FLIP_POWER_EV_UNDIM;
        }
    }
    status.idle_ms = (uint32_t)(now - last_activity_ms);

    if (status.state != FLIP_POWER_SLEEP) {
        bool crit_sleep = status.critical && !ext;
        bool idle_sleep = cfg.sleep_after_ms &&
                          status.idle_ms >= cfg.sleep_after_ms &&
                          !in->streaming &&
                          (cfg.sleep_on_usb ||
                           in->usb != FLIP_POWER_USB_CONFIGURED);
        if (crit_sleep || idle_sleep || pending_sleep) {
            /* pending_sleep alone (activity cleared it above)
             * means a save handshake is still in flight. */
            ev |= request_sleep(now, in->preset_dirty);
        } else if (cfg.dim_after_ms &&
                   status.state == FLIP_POWER_ACTIVE &&
                   status.idle_ms >= cfg.dim_after_ms) {
            status.state = FLIP_POWER_DIMMED;
            ev |= FLIP_POWER_EV_DIM;
        }
    }
    return ev;
}

const flip_power_status_t *flip_power_status(void)
{
    return &status;
}

const char *flip_power_state_name(flip_power_state_t state)
{
    switch (state) {
    case FLIP_POWER_DIMMED: return "DIMMED";
    case FLIP_POWER_SLEEP:  return "SLEEP";
    default:                return "ACTIVE";
    }
}

const char *flip_power_charge_name(flip_power_charge_t charge)
{
    switch (charge) {
    case FLIP_POWER_DISCHARGING: return "DISCHARGING";
    case FLIP_POWER_EXT_POWER:   return "EXT POWER";
    case FLIP_POWER_CHARGING:    return "CHARGING";
    case FLIP_POWER_CHARGED:     return "CHARGED";
    default:                     return "UNKNOWN";
    }
}
