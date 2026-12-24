#ifndef FLIP_SAFEMODE_H
#define FLIP_SAFEMODE_H
/*
 * flip_safemode.h — failed-boot counter + watchdog deadline
 * model (portable, host-testable).
 *
 * Boot accounting: a boot that ends in a fatal fault (the
 * .noinit crash record the HAL imports) counts as failed.
 * FLIP_SAFEMODE_FAIL_LIMIT consecutive faulted boots put the
 * next boot in safe mode: the app skips the optional module
 * loads (NAM/IR/KEYS/looper/drums), lands on a factory
 * preset and flags SAFE on the SYSTEM screen, so a corrupt
 * record or a crashing module cannot boot-loop the pedal.
 * A boot with no preceding fault clears the streak. The
 * counter persists in bank slot 95 (own magic/CRC record,
 * written only when it changes: no per-boot flash wear).
 *
 * Honest limit: a hang that neither faults nor trips the
 * hardware watchdog reset is invisible to this counter; the
 * watchdog model below is the deadline the main loop must
 * feed, and the chip HAL arms/feeds the real watchdog. The
 * model itself never resets anything.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

#define FLIP_SAFEMODE_FAIL_LIMIT 3u
#define FLIP_SAFEMODE_WDT_TIMEOUT_MS 2000u

typedef struct {
    uint8_t fail_streak; /* consecutive faulted boots, capped */
    bool safe;           /* this boot is a safe-mode boot */
    uint32_t wdt_last_feed_ms;
    bool wdt_armed;
    uint32_t wdt_missed; /* deadline expiries observed */
} flip_safemode_t;

/* Decide this boot from the persisted streak and whether the
 * previous boot faulted. Returns true when safe mode applies
 * (streak reached the limit). Pure: the caller persists
 * state->fail_streak when it changed. */
bool flip_safemode_boot(flip_safemode_t *st, uint8_t persisted_streak,
                        bool prev_boot_faulted);
/* User acknowledged safe mode (or a clean boot completed):
 * streak back to zero, safe flag cleared for the next boot. */
void flip_safemode_clear(flip_safemode_t *st);

/* Watchdog deadline model: arm/feed from the main loop;
 * flip_safemode_wdt_expired reports (and counts, once per
 * expiry) a feed gap beyond the timeout. Wrap-safe. */
void flip_safemode_wdt_arm(flip_safemode_t *st, uint32_t now_ms);
void flip_safemode_wdt_feed(flip_safemode_t *st, uint32_t now_ms);
bool flip_safemode_wdt_expired(flip_safemode_t *st, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
#endif
