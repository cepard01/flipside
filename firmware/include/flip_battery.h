#ifndef FLIP_BATTERY_H
#define FLIP_BATTERY_H
/*
 * flip_battery.h — battery gauge logic (portable, host-testable).
 *
 * Honesty contract: the Pocket AMP battery sense channel (SARADC
 * ch9 / PC10) is UNVERIFIED — RE notes only, and driving ch9 in
 * the stock-firmware emulator spike produced no visible battery
 * change (docs/hal-status.md). The divider ratio and therefore
 * the raw-count -> percent mapping are unknown. So the default
 * calibration is explicitly unverified and the gauge reports
 * UNKNOWN / percent -1 no matter what raw counts arrive; the UI
 * shows "--%" and an empty shell, never an invented percent.
 *
 * The logic itself (filtering, percent mapping, low/critical/
 * full states with hysteresis, invalid-sample handling) is real
 * and fully exercised with simulated ADC samples plus a simulated
 * verified calibration in the host tests. When hardware bring-up
 * confirms the channel and measures the divider (raw counts at
 * known cell voltages), flip_battery_set_calibration() with
 * verified=true is the only change needed for the UI to light up.
 *
 * Raw counts are the HAL's 12-bit-scaled SARADC values
 * (flip_hal_read_adc(3), 0..4095). Rail values (0 and 4095) are
 * treated as invalid: a real divider output sits strictly inside
 * the rails, so a rail means open/short/wrong channel, not a
 * believable empty/full cell.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FLIP_BATTERY_UNKNOWN = 0, /* unverified cal, no/invalid samples */
    FLIP_BATTERY_CRITICAL,    /* <= 10% */
    FLIP_BATTERY_LOW,         /* <= 20% */
    FLIP_BATTERY_NORMAL,
    FLIP_BATTERY_FULL         /* >= 98% */
} flip_battery_state_t;

/* Raw counts (12-bit scale) at empty (0%) and full (100%).
 * verified=false: counts are tracked for diagnostics only and
 * no percent/state is ever reported. */
typedef struct {
    uint16_t raw_empty;
    uint16_t raw_full;
    bool verified;
} flip_battery_cal_t;

typedef struct {
    flip_battery_state_t state;
    int percent;            /* 0..100, or -1 when UNKNOWN */
    uint16_t raw_filtered;  /* EMA of valid raw counts, 0 if none */
    uint32_t samples;       /* valid samples fed */
    uint32_t invalid;       /* invalid samples fed (total) */
    bool verified;          /* calibration in force is verified */
} flip_battery_status_t;

/* Back to the shipped default: unverified calibration, UNKNOWN.
 * Called from flip_app_init. */
void flip_battery_reset(void);

/* Install a calibration and reset the filter/state. A degenerate
 * calibration (raw_full <= raw_empty) is refused: the gauge falls
 * back to the unverified default rather than dividing by a
 * non-positive span. */
void flip_battery_set_calibration(const flip_battery_cal_t *cal);

/* Feed one raw sample (0..4095; anything else, and the rails
 * 0/4095, count as invalid). Filtering is an EMA (alpha 1/4);
 * the first valid sample seeds it so a fresh gauge classifies
 * immediately. Three consecutive invalid samples drop the gauge
 * to UNKNOWN (percent -1) until the next valid sample reseeds.
 * State transitions carry hysteresis (LOW exits above 23%,
 * CRITICAL above 13%, FULL below 95%) so the icon does not flap
 * on a threshold. With an unverified calibration the sample is
 * still filtered/counted (raw_filtered is the bring-up
 * diagnostic the SYSTEM screen shows) but state stays UNKNOWN. */
void flip_battery_feed(int32_t raw);

const flip_battery_status_t *flip_battery_status(void);
/* "UNKNOWN"/"CRITICAL"/"LOW"/"NORMAL"/"FULL" for UI rows. */
const char *flip_battery_state_name(flip_battery_state_t state);

#ifdef __cplusplus
}
#endif
#endif
