#ifndef FLIP_BATTERY_H
#define FLIP_BATTERY_H
/*
 * flip_battery.h — battery gauge logic (portable, host-testable).
 *
 * Honesty contract: the Pocket AMP battery sense channel is
 * SARADC ch9 / PC10, stock-traced in the chip emulator (stock
 * firmware starts ch9 conversions at the volume pot's rate:
 * ch9=1690 vs ch2=1688 in 4 s, plus ch15=114; report line
 * `saradc conversions:`). What is NOT known is the divider
 * ratio / ADC reference, so raw counts cannot be turned into
 * cell volts or a true state-of-charge percent. The UI
 * therefore never shows an unlabelled percent from raw counts:
 * only a coarse "~NN% EST" where the stock scale below supports
 * an estimate (see the estimate model), "--%" where it does
 * not, and a plain "NN%" only with a verified calibration.
 *
 * What the stock firmware itself does with ch9 was measured
 * black-box (emulator/tools/battery-scale-check.py, stock
 * package, adc9 injected from t=0, FM1_ADC_QUIET, LCD icon
 * fill measured in pixels; anchors re-checked on a 12 s run):
 *
 *   10-bit ch9   stock icon
 *   ----------   ------------------------------------------
 *   0..549       red outline, no fill (also at 0: no shutdown
 *                or extra warning state observed)
 *   550          white, fill 4/18 px wide
 *   600          white, fill 13/18
 *   624          white, fill 17/18
 *   625..1023    white, fill 18/18 (full, saturates)
 *
 * Fill width grows ~1 px per 5.4 counts between 550 and 625,
 * i.e. linear in raw counts between those anchors within the
 * 18 px quantization. A percent is NOT uniquely derivable
 * from that icon (any empty/full pair near ~526..529 / 625
 * fits the pixels), so no exact percent is claimed; the
 * estimate model below carries that non-uniqueness as an
 * explicit interval instead of hiding it. ch15 (bandgap)
 * does not move the icon: ch9=600 with ch15 injected at
 * 128..1023 gives the identical fill, at 4 s and at 12 s,
 * even though stock's ch15 rate rises after ~5 s
 * (114 conversions in 4 s, 2882 in 12 s). The stock icon also
 * lags step changes by seconds (900->500 at 2.5 s still full
 * at 6.9 s, red by 7.9 s): heavy averaging or a slow update
 * period. FLIPSIDE's EMA is deliberately faster; the anchors
 * above are steady-state.
 *
 * Estimate model (stock scale only, NOT state of charge):
 * in the NORMAL/FULL zones the centre is the linear map with
 * empty at the midpoint of the pixel-consistent empty range
 * (10-bit 526..529, i.e. 12-bit 2104..2116) and full at 625
 * (2500); the interval evaluates both empty ends and widens
 * by half an icon pixel (1/36 of full scale, ~2.8 points,
 * applied as 3), clamped to 0..100 and rounded outward to a
 * multiple of 5. The displayed estimate is the centre floored
 * to a multiple of 5 and capped at 95, so it never overclaims
 * and carries no fake 1% precision: raw 2400 (10-bit 600,
 * stock 13/18) is "~70% EST", interval 70..80. Confidence is
 * always LOW: the interval covers only the icon-fit ambiguity
 * above, not cell-voltage nonlinearity, load, charging,
 * temperature or divider tolerance, none of which is measured.
 * The RED zone is censored (stock shows no gradient below
 * 550, and extrapolating the line below the lowest anchor is
 * unverified), so it reports no estimate, only an upper bound
 * (est_hi 25) and the UI shows "--%"; FULL is censored above
 * (saturated), hence the 95 cap with interval 95..100. The
 * estimate never drives percent/state (percent stays -1,
 * state UNKNOWN) until a verified calibration exists. When
 * hardware bring-up measures the divider (raw counts at known
 * cell voltages), flip_battery_set_calibration() with
 * verified=true is the only change needed for a real percent.
 *
 * Raw counts are the HAL's 12-bit-scaled SARADC values
 * (flip_hal_read_adc(3) = 10-bit result << 2, 0..4092). Rail
 * values (0 and 4095) are treated as invalid: a real divider
 * output sits strictly inside the rails, so a rail means
 * open/short/wrong channel, not a believable empty/full cell.
 * License: GPL-3.0-only (see LICENSE)
 */
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Stock-scale anchors, 12-bit scale (10-bit count << 2).
 * Below RED_BELOW the stock icon is red with no fill; at
 * RED_BELOW it jumps to 4/18 fill; at FULL it saturates. */
#define FLIP_BATTERY_STOCK_RED_BELOW_12  (550u << 2)  /* 2200 */
#define FLIP_BATTERY_STOCK_FULL_12       (625u << 2)  /* 2500 */
/* Fill at RED_BELOW: 4 of 18 px, in permille. */
#define FLIP_BATTERY_STOCK_FILL_START_PERMILLE 222
/* Pixel-consistent empty-count range for the estimate model
 * (10-bit 526..529, 12-bit scale here); full is STOCK_FULL_12.
 * See the estimate model in the header comment. */
#define FLIP_BATTERY_EST_EMPTY_LO_12  (526u << 2)  /* 2104 */
#define FLIP_BATTERY_EST_EMPTY_HI_12  (529u << 2)  /* 2116 */

typedef enum {
    FLIP_BATTERY_UNKNOWN = 0, /* unverified cal, no/invalid samples */
    FLIP_BATTERY_CRITICAL,    /* <= 10% (verified cal only) */
    FLIP_BATTERY_LOW,         /* <= 20% (verified cal only) */
    FLIP_BATTERY_NORMAL,
    FLIP_BATTERY_FULL         /* >= 98% (verified cal only) */
} flip_battery_state_t;

/* Stock-equivalent zone from the raw count alone. This is
 * what the stock icon shows; it is not a percent. */
typedef enum {
    FLIP_BATTERY_ZONE_UNKNOWN = 0, /* no/invalid samples */
    FLIP_BATTERY_ZONE_RED,         /* raw < 2200: stock red, no fill */
    FLIP_BATTERY_ZONE_NORMAL,      /* 2200..2499: partial fill */
    FLIP_BATTERY_ZONE_FULL         /* raw >= 2500: stock full */
} flip_battery_zone_t;

/* How much the reported percent/estimate may be trusted. */
typedef enum {
    FLIP_BATTERY_CONF_NONE = 0, /* no/invalid samples, or the
                                 * censored red zone: "--%" */
    FLIP_BATTERY_CONF_LOW,      /* stock-scale estimate only:
                                 * "~NN% EST", interval in
                                 * est_lo..est_hi, not SoC */
    FLIP_BATTERY_CONF_VERIFIED  /* verified calibration:
                                 * plain "NN%" */
} flip_battery_confidence_t;

/* Raw counts (12-bit scale) at empty (0%) and full (100%).
 * verified=false: counts are tracked for diagnostics and the
 * stock zone/fill only; no percent/state is ever reported. */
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
    flip_battery_zone_t zone; /* stock-equivalent zone (raw-based) */
    int fill_permille;      /* shell fill 0..1000, -1 if unknown:
                             * verified cal -> percent*10, else the
                             * stock-scale fill (0 in the red zone,
                             * 222 at raw 2200, 1000 at raw >= 2500) */
    int est_percent;        /* stock-scale estimate, floored to a
                             * multiple of 5 and capped at 95, or
                             * -1 when none may be shown (unknown,
                             * red zone, or verified cal: use
                             * percent instead). Never a SoC. */
    int est_lo;             /* estimate interval low, multiple
                             * of 5, outward-rounded; -1 when no
                             * reading, 0 in the red zone */
    int est_hi;             /* estimate interval high, multiple
                             * of 5; -1 when no reading, 25 in
                             * the red zone (upper bound only),
                             * 100 in the saturated full zone */
    flip_battery_confidence_t confidence;
} flip_battery_status_t;

/* Back to the shipped default: unverified calibration, UNKNOWN
 * percent, stock zone/fill from raw counts. Called from
 * flip_app_init. */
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
 * to UNKNOWN (percent -1, zone UNKNOWN, fill -1) until the next
 * valid sample reseeds. Percent state transitions carry
 * hysteresis (LOW exits above 23%, CRITICAL above 13%, FULL
 * below 95%) so the icon does not flap on a threshold. With an
 * unverified calibration the sample is still filtered/counted,
 * the stock zone/fill and the low-confidence estimate follow
 * the raw count, but percent/state stay UNKNOWN/-1. */
void flip_battery_feed(int32_t raw);

const flip_battery_status_t *flip_battery_status(void);
/* "UNKNOWN"/"CRITICAL"/"LOW"/"NORMAL"/"FULL" for UI rows. */
const char *flip_battery_state_name(flip_battery_state_t state);
/* "UNKNOWN"/"RED"/"NORMAL"/"FULL" (stock zone) for UI rows. */
const char *flip_battery_zone_name(flip_battery_zone_t zone);
/* "NONE"/"LOW"/"VERIFIED" for UI rows. */
const char *flip_battery_confidence_name(
    flip_battery_confidence_t confidence);
/* UI value with the honesty label baked in, so no caller can
 * render an estimate as a plain percent: verified cal ->
 * "NN%", stock estimate -> "~NN% EST", otherwise "--%".
 * Writes at most cap bytes including the NUL; cap >= 9 fits
 * every form. A NULL status renders "--%". */
void flip_battery_format_value(const flip_battery_status_t *b,
                               char *buf, uint32_t cap);
/* UI sub-line: verified -> state name; estimate ->
 * "EST lo-hi% low conf ch9 RAW"; red zone ->
 * "EST <25% low conf ch9 RAW"; no reading ->
 * "ch9 raw RAW UNKNOWN". cap >= 32 fits every form. */
void flip_battery_format_sub(const flip_battery_status_t *b,
                             char *buf, uint32_t cap);

#ifdef __cplusplus
}
#endif
#endif
