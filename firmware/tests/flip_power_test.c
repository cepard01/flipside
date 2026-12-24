/*
 * flip_power_test.c — offline tests for the power-state model
 * (flip_power: charging detection, idle dim/sleep/wake,
 * low-battery preset save). Scripted inputs only: battery
 * status structs are built by hand (the gauge itself is
 * pinned in flip_test.c), time is explicit, so every
 * transition is deterministic.
 * License: GPL-3.0-only (see LICENSE)
 */
#include "flip_power.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("FAIL %s:%d %s\n", __FILE__, __LINE__, name); \
        failures++; \
    } \
} while (0)

/* Fast config: dim 5 s, sleep 20 s, trend 10 s window /
 * 4 s span / +-10 counts, low confirm 2 s, charge confirm 2. */
static flip_power_config_t fast_cfg(void)
{
    flip_power_config_t c = flip_power_default_config;
    c.dim_after_ms = 5000;
    c.sleep_after_ms = 20000;
    c.trend_window_ms = 10000;
    c.trend_min_span_ms = 4000;
    c.trend_rise_counts = 10;
    c.trend_fall_counts = 10;
    c.low_confirm_ms = 2000;
    c.charge_confirm = 2;
    c.sleep_on_usb = false;
    return c;
}

static flip_battery_status_t batt(flip_battery_zone_t zone,
                                  uint16_t raw)
{
    flip_battery_status_t b;
    memset(&b, 0, sizeof(b));
    b.state = FLIP_BATTERY_UNKNOWN;
    b.percent = -1;
    b.zone = zone;
    b.raw_filtered = raw;
    return b;
}

static uint32_t tick(uint32_t now, const flip_battery_status_t *b,
                     flip_power_usb_t usb, bool activity,
                     bool dirty, bool streaming)
{
    flip_power_input_t in;
    in.now_ms = now;
    in.battery = b;
    in.usb = usb;
    in.activity = activity;
    in.preset_dirty = dirty;
    in.streaming = streaming;
    return flip_power_tick(&in);
}

/* Feed 1 Hz samples raw0 -> raw1 linearly over secs, USB as
 * given; returns the OR of all events. */
static uint32_t feed_trend(uint32_t t0, int secs, int raw0, int raw1,
                           flip_power_usb_t usb)
{
    uint32_t ev = 0;
    for (int i = 0; i <= secs; i++) {
        int raw = raw0 + (raw1 - raw0) * i / (secs ? secs : 1);
        flip_battery_status_t b = batt(
            raw >= 2500 ? FLIP_BATTERY_ZONE_FULL
                        : raw >= 2200 ? FLIP_BATTERY_ZONE_NORMAL
                                      : FLIP_BATTERY_ZONE_RED,
            (uint16_t)raw);
        ev |= tick(t0 + (uint32_t)i * 1000u, &b, usb, true,
                   false, false);
    }
    return ev;
}

int main(void)
{
    flip_power_config_t cfg = fast_cfg();
    flip_battery_status_t b;

    /* ---- charging: host + rising trend ---- */
    flip_power_set_config(&cfg);
    b = batt(FLIP_BATTERY_ZONE_NORMAL, 2300);
    tick(0, &b, FLIP_POWER_USB_CONFIGURED, true, false, false);
    CHECK(flip_power_status()->ext_power, "host means ext power");
    CHECK(flip_power_status()->charge != FLIP_POWER_CHARGING,
          "host alone never claims charging");
    uint32_t ev = feed_trend(1000, 10, 2300, 2400,
                             FLIP_POWER_USB_CONFIGURED);
    CHECK(ev & FLIP_POWER_EV_CHARGE, "charge change event");
    CHECK(flip_power_status()->charge == FLIP_POWER_CHARGING,
          "rising trend + host = CHARGING");
    CHECK(!flip_power_status()->charge_inferred,
          "host charging is not marked inferred");
    CHECK(flip_power_status()->trend_valid &&
          flip_power_status()->trend_delta >= 10,
          "trend delta reported");

    /* Full zone + host + flat trend = CHARGED. */
    flip_power_set_config(&cfg);
    feed_trend(0, 10, 2600, 2600, FLIP_POWER_USB_ATTACHED);
    CHECK(flip_power_status()->charge == FLIP_POWER_CHARGED,
          "full + host + flat = CHARGED");

    /* Full zone + host but no trend span yet = EXT_POWER. */
    flip_power_set_config(&cfg);
    b = batt(FLIP_BATTERY_ZONE_FULL, 2600);
    tick(0, &b, FLIP_POWER_USB_ATTACHED, true, false, false);
    tick(250, &b, FLIP_POWER_USB_ATTACHED, true, false, false);
    tick(500, &b, FLIP_POWER_USB_ATTACHED, true, false, false);
    CHECK(flip_power_status()->charge == FLIP_POWER_EXT_POWER,
          "full + host, no span = EXT POWER not CHARGED");

    /* Dumb charger: USB OFF, rising trend = CHARGING inferred. */
    flip_power_set_config(&cfg);
    feed_trend(0, 10, 2250, 2380, FLIP_POWER_USB_OFF);
    CHECK(flip_power_status()->charge == FLIP_POWER_CHARGING &&
          flip_power_status()->charge_inferred &&
          !flip_power_status()->ext_power,
          "rising trend, no host = inferred charging");

    /* Falling trend, no host = DISCHARGING. */
    flip_power_set_config(&cfg);
    feed_trend(0, 10, 2400, 2280, FLIP_POWER_USB_OFF);
    CHECK(flip_power_status()->charge == FLIP_POWER_DISCHARGING,
          "falling trend = DISCHARGING");

    /* No reading: UNKNOWN even with a host; ext still shown. */
    flip_power_set_config(&cfg);
    b = batt(FLIP_BATTERY_ZONE_UNKNOWN, 0);
    tick(0, &b, FLIP_POWER_USB_CONFIGURED, true, false, false);
    tick(250, &b, FLIP_POWER_USB_CONFIGURED, true, false, false);
    tick(500, &b, FLIP_POWER_USB_CONFIGURED, true, false, false);
    CHECK(flip_power_status()->charge ==
              FLIP_POWER_CHARGE_UNKNOWN &&
          flip_power_status()->ext_power,
          "no reading = UNKNOWN charge, ext power shown");
    /* NULL battery is equally safe. */
    tick(750, NULL, FLIP_POWER_USB_OFF, true, false, false);
    CHECK(flip_power_status()->charge ==
              FLIP_POWER_CHARGE_UNKNOWN,
          "NULL battery safe");

    /* ---- idle dim / sleep / wake ---- */
    flip_power_set_config(&cfg);
    b = batt(FLIP_BATTERY_ZONE_NORMAL, 2400);
    ev = tick(0, &b, FLIP_POWER_USB_OFF, true, false, false);
    CHECK(ev == FLIP_POWER_EV_NONE, "boot tick quiet");
    ev = tick(4999, &b, FLIP_POWER_USB_OFF, false, false, false);
    CHECK(!(ev & FLIP_POWER_EV_DIM), "no dim before timeout");
    ev = tick(5000, &b, FLIP_POWER_USB_OFF, false, false, false);
    CHECK(ev & FLIP_POWER_EV_DIM &&
          flip_power_status()->state == FLIP_POWER_DIMMED,
          "dim at timeout");
    ev = tick(6000, &b, FLIP_POWER_USB_OFF, true, false, false);
    CHECK(ev & FLIP_POWER_EV_UNDIM &&
          flip_power_status()->state == FLIP_POWER_ACTIVE,
          "activity undims");
    /* Idle to sleep (activity was at 6000). */
    tick(11000, &b, FLIP_POWER_USB_OFF, false, false, false);
    ev = tick(26000, &b, FLIP_POWER_USB_OFF, false, false, false);
    CHECK(ev & FLIP_POWER_EV_SLEEP_ENTER &&
          flip_power_status()->state == FLIP_POWER_SLEEP &&
          flip_power_status()->sleeps == 1,
          "sleep at idle timeout, clean preset needs no save");
    ev = tick(27000, &b, FLIP_POWER_USB_OFF, false, false, false);
    CHECK(!(ev & (FLIP_POWER_EV_SLEEP_ENTER | FLIP_POWER_EV_DIM |
                  FLIP_POWER_EV_WAKE)) &&
          flip_power_status()->state == FLIP_POWER_SLEEP,
          "sleep stays asleep (charge events aside)");
    ev = tick(28000, &b, FLIP_POWER_USB_OFF, true, false, false);
    CHECK(ev & FLIP_POWER_EV_WAKE &&
          flip_power_status()->state == FLIP_POWER_ACTIVE &&
          flip_power_status()->wakes == 1,
          "activity wakes");
    /* USB attach edge wakes too. */
    tick(48000, &b, FLIP_POWER_USB_OFF, false, false, false);
    CHECK(flip_power_status()->state == FLIP_POWER_SLEEP,
          "sleeps again");
    ev = tick(49000, &b, FLIP_POWER_USB_ATTACHED, false,
              false, false);
    CHECK(ev & FLIP_POWER_EV_WAKE, "USB attach wakes");

    /* Streaming and configured-host inhibit idle sleep. */
    flip_power_set_config(&cfg);
    tick(0, &b, FLIP_POWER_USB_CONFIGURED, true, false, true);
    ev = tick(60000, &b, FLIP_POWER_USB_CONFIGURED, false,
              false, true);
    CHECK(!(ev & FLIP_POWER_EV_SLEEP_ENTER) &&
          flip_power_status()->state != FLIP_POWER_SLEEP,
          "no sleep while streaming/configured");
    /* ...unless sleep_on_usb allows it (streaming still no). */
    cfg.sleep_on_usb = true;
    flip_power_set_config(&cfg);
    tick(0, &b, FLIP_POWER_USB_CONFIGURED, true, false, false);
    ev = tick(60000, &b, FLIP_POWER_USB_CONFIGURED, false,
              false, false);
    CHECK(ev & FLIP_POWER_EV_SLEEP_ENTER,
          "sleep_on_usb allows configured sleep");
    cfg.sleep_on_usb = false;

    /* ---- pre-sleep save handshake ---- */
    flip_power_set_config(&cfg);
    tick(0, &b, FLIP_POWER_USB_OFF, true, true, false);
    ev = tick(20000, &b, FLIP_POWER_USB_OFF, false, true, false);
    CHECK((ev & FLIP_POWER_EV_SAVE_PRESET) &&
          !(ev & FLIP_POWER_EV_SLEEP_ENTER),
          "dirty preset: save asked before sleep");
    flip_power_save_done(true);
    ev = tick(20250, &b, FLIP_POWER_USB_OFF, false, false, false);
    CHECK(ev & FLIP_POWER_EV_SLEEP_ENTER,
          "sleep after successful save");
    /* Failed saves retry, then sleep anyway (budget 3). */
    flip_power_set_config(&cfg);
    tick(0, &b, FLIP_POWER_USB_OFF, true, true, false);
    int asks = 0;
    uint32_t t = 20000;
    for (int i = 0; i < 12; i++) {
        ev = tick(t, &b, FLIP_POWER_USB_OFF, false, true, false);
        t += 250;
        if (ev & FLIP_POWER_EV_SAVE_PRESET) {
            asks++;
            flip_power_save_done(false);
        }
        if (ev & FLIP_POWER_EV_SLEEP_ENTER)
            break;
    }
    CHECK(asks == 4 && /* first ask + 3 retries */
          flip_power_status()->state == FLIP_POWER_SLEEP,
          "failed save retries then sleeps anyway");
    /* Activity cancels a pending sleep. */
    flip_power_set_config(&cfg);
    tick(0, &b, FLIP_POWER_USB_OFF, true, true, false);
    tick(20000, &b, FLIP_POWER_USB_OFF, false, true, false);
    ev = tick(20250, &b, FLIP_POWER_USB_OFF, true, true, false);
    CHECK(!(ev & FLIP_POWER_EV_SLEEP_ENTER) &&
          flip_power_status()->state == FLIP_POWER_ACTIVE,
          "activity cancels pending sleep");
    flip_power_save_done(true);

    /* ---- low battery: RED zone save, no forced sleep ---- */
    flip_power_set_config(&cfg);
    flip_battery_status_t red = batt(FLIP_BATTERY_ZONE_RED, 2000);
    tick(0, &red, FLIP_POWER_USB_OFF, true, true, false);
    ev = tick(1999, &red, FLIP_POWER_USB_OFF, true, true, false);
    CHECK(!flip_power_status()->low, "low needs confirmation");
    ev = tick(2000, &red, FLIP_POWER_USB_OFF, true, true, false);
    CHECK((ev & FLIP_POWER_EV_LOW_WARN) &&
          (ev & FLIP_POWER_EV_SAVE_PRESET) &&
          flip_power_status()->low &&
          !flip_power_status()->critical,
          "RED confirmed: warn + save dirty preset");
    flip_power_save_done(true);
    /* Clean now: no repeated asks inside the episode. */
    ev = tick(2250, &red, FLIP_POWER_USB_OFF, true, false, false);
    CHECK(!(ev & FLIP_POWER_EV_SAVE_PRESET),
          "no save spam when clean");
    /* Editing again on low battery re-saves after a minute. */
    ev = tick(30000, &red, FLIP_POWER_USB_OFF, true, true, false);
    CHECK(!(ev & FLIP_POWER_EV_SAVE_PRESET),
          "re-save throttled inside a minute");
    ev = tick(62500, &red, FLIP_POWER_USB_OFF, true, true, false);
    CHECK(ev & FLIP_POWER_EV_SAVE_PRESET,
          "re-save after a minute while still low+dirty");
    flip_power_save_done(true);
    /* RED never forces sleep by itself (idle sleep aside,
     * activity keeps it awake well past low confirm). */
    CHECK(flip_power_status()->state == FLIP_POWER_ACTIVE,
          "RED alone does not force sleep");
    /* Recovery clears the episode. */
    ev = tick(63000, &b, FLIP_POWER_USB_OFF, true, false, false);
    CHECK(!flip_power_status()->low, "recovery clears low");

    /* Estimate never drives low: NORMAL zone, est low. */
    flip_power_set_config(&cfg);
    flip_battery_status_t est = batt(FLIP_BATTERY_ZONE_NORMAL, 2210);
    est.est_percent = 25;
    est.confidence = FLIP_BATTERY_CONF_LOW;
    tick(0, &est, FLIP_POWER_USB_OFF, true, true, false);
    ev = tick(10000, &est, FLIP_POWER_USB_OFF, true, true, false);
    CHECK(!flip_power_status()->low &&
          !(ev & FLIP_POWER_EV_SAVE_PRESET),
          "estimate percent never triggers low save");

    /* ---- verified CRITICAL: save then sleep, ext saves us -- */
    flip_power_set_config(&cfg);
    flip_battery_status_t crit = batt(FLIP_BATTERY_ZONE_RED, 1900);
    crit.verified = true;
    crit.state = FLIP_BATTERY_CRITICAL;
    crit.percent = 5;
    tick(0, &crit, FLIP_POWER_USB_OFF, true, true, false);
    ev = tick(2000, &crit, FLIP_POWER_USB_OFF, true, true, false);
    CHECK(flip_power_status()->critical &&
          (ev & FLIP_POWER_EV_SAVE_PRESET),
          "critical confirmed: save asked");
    flip_power_save_done(true);
    ev = tick(2250, &crit, FLIP_POWER_USB_OFF, true, false, false);
    CHECK(ev & FLIP_POWER_EV_SLEEP_ENTER,
          "critical + no ext power: sleep after save");
    /* With a host attached, critical does not sleep. */
    flip_power_set_config(&cfg);
    tick(0, &crit, FLIP_POWER_USB_CONFIGURED, true, false, false);
    ev = tick(10000, &crit, FLIP_POWER_USB_CONFIGURED, true,
              false, false);
    CHECK(flip_power_status()->critical &&
          flip_power_status()->state == FLIP_POWER_ACTIVE,
          "critical on ext power stays awake");

    /* ---- wrap-safe time ---- */
    flip_power_set_config(&cfg);
    tick(0xFFFFF000u, &b, FLIP_POWER_USB_OFF, true, false, false);
    ev = tick(0xFFFFF000u + 5000u, &b, FLIP_POWER_USB_OFF,
              false, false, false);
    CHECK(ev & FLIP_POWER_EV_DIM, "idle math wraps safely");

    /* Degenerate config is clamped, not trusted. */
    flip_power_config_t bad;
    memset(&bad, 0, sizeof(bad));
    flip_power_set_config(&bad);
    tick(0, &b, FLIP_POWER_USB_OFF, true, false, false);
    ev = tick(100000, &b, FLIP_POWER_USB_OFF, false, false, false);
    CHECK(!(ev & FLIP_POWER_EV_SLEEP_ENTER),
          "zero timeouts mean never dim/sleep");
    flip_power_set_config(NULL);
    CHECK(flip_power_status()->state == FLIP_POWER_ACTIVE,
          "NULL config restores defaults");

    printf(failures ? "flip_power_test: %d FAILURES\n"
                    : "flip_power_test: ALL PASS\n", failures);
    return failures ? 1 : 0;
}
