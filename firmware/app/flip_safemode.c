/* flip_safemode.c — see flip_safemode.h. License: GPL-3.0-only */
#include "flip_safemode.h"
#include <string.h>

bool flip_safemode_boot(flip_safemode_t *st, uint8_t persisted_streak,
                        bool prev_boot_faulted)
{
    if (!st) return false;
    memset(st, 0, sizeof(*st));
    if (prev_boot_faulted) {
        uint32_t n = (uint32_t)persisted_streak + 1u;
        if (n > FLIP_SAFEMODE_FAIL_LIMIT) n = FLIP_SAFEMODE_FAIL_LIMIT;
        st->fail_streak = (uint8_t)n;
    } else {
        st->fail_streak = 0; /* clean previous boot: streak over */
    }
    st->safe = st->fail_streak >= FLIP_SAFEMODE_FAIL_LIMIT;
    return st->safe;
}

void flip_safemode_clear(flip_safemode_t *st)
{
    if (!st) return;
    st->fail_streak = 0;
    st->safe = false;
}

void flip_safemode_wdt_arm(flip_safemode_t *st, uint32_t now_ms)
{
    if (!st) return;
    st->wdt_armed = true;
    st->wdt_last_feed_ms = now_ms;
}

void flip_safemode_wdt_feed(flip_safemode_t *st, uint32_t now_ms)
{
    if (!st || !st->wdt_armed) return;
    st->wdt_last_feed_ms = now_ms;
}

bool flip_safemode_wdt_expired(flip_safemode_t *st, uint32_t now_ms)
{
    if (!st || !st->wdt_armed) return false;
    if (now_ms - st->wdt_last_feed_ms <= FLIP_SAFEMODE_WDT_TIMEOUT_MS)
        return false;
    st->wdt_missed++;
    st->wdt_last_feed_ms = now_ms; /* count once per expiry */
    return true;
}
