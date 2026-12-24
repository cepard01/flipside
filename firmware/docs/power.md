# Battery / power states (block H)

Portable model: `include/flip_power.h` + `app/flip_power.c`,
wired into `flip_app_main_iter` on the 250 ms battery tick,
pinned by `tests/flip_power_test.c` (scripted battery/USB/time
inputs). The gauge itself (`flip_battery.h`) is unchanged: ch9
stock scale traced, divider UNVERIFIED, estimate never drives
a decision.

## Charging detection model

No charge-status pin, VBUS sense line or divider calibration
is known on this board (the chip USB stack has no VBUS input
wired; presence is probed from the SIE, `hal/flip_usb_jieli.c`).
Charging is therefore inferred from two observables only:

1. **USB link state.** A host on the cable (ATTACHED or
   CONFIGURED) means external power is present. It does not
   prove the cell is charging, and USB OFF does not prove
   external power is absent: a dumb charger may never answer
   the SIE.
2. **ch9 raw trend.** `raw_filtered` sampled at 1 Hz into a
   ring, compared over a 2 min window (span >= 60 s before
   the trend means anything). +12 counts (12-bit scale) over
   the window is rising, -12 is falling. Thresholds are
   coarse on purpose: the whole stock icon scale spans ~300
   counts, load changes move the raw count, and no divider
   is measured.

States: `UNKNOWN` (no reading/span), `DISCHARGING` (no host,
trend falling or flat), `EXT POWER` (host present, trend
flat/unknown: powered, charge not claimed), `CHARGING`
(trend rising; with USB OFF this is a dumb charger inferred
from the trend and flagged `charge_inferred`), `CHARGED`
(host + full zone + trend valid and not falling). Every
change is confirmed over 3 evaluations so a load step does
not flap the icon. Status bar shows `CHG` while CHARGING and
`LOW` during a low episode; SYSTEM gains a POWER row
(charge state, or DIMMED/SLEEP while in those states).

What would replace the model with measurement, at hardware
bring-up: a charge-status GPIO or VBUS divider if the board
has one, and raw counts at known cell voltages on USB power
vs battery (the Pendel notes record PC10 reading 617/1023 on
USB power, provisional; `reverse-engineering/notes/
01-pendel-platform.md`). Until then CHARGING means "the raw
count is rising", nothing more.

## Idle dim / sleep / wake

Defaults: dim after 90 s idle (backlight 15%), sleep after
10 min. Activity is panel input or real input signal
(`peak_in` above ~-30 dBFS), so playing never sleeps.
Streaming USB audio inhibits sleep; a configured host
(editor session) inhibits idle sleep unless `sleep_on_usb`
is set. USB attach and any panel input wake; the waking
press is consumed, it does not also change preset or edit.

SLEEP is a **firmware state**, not a claimed chip power
mode: no AC791N sleep/clock-gating register is documented
in this repo, so sleep mutes the output, blanks the
backlight and stops rendering while the main loop keeps
polling input for wake. The DSP chain keeps running so wake
has no cold-start pop. Whether the HAL can later drop
clocks or enter a real low-power mode is UNVERIFIED and
stays a HAL decision behind the same events
(`FLIP_POWER_EV_SLEEP_ENTER`/`WAKE`).

## Low-battery preset save

Low uses only what the gauge may honestly report: the stock
RED zone (unverified calibration) or verified LOW/CRITICAL,
confirmed for 10 s. On the low edge a dirty preset is saved
once; editing again during the episode re-saves at most
once a minute (each save is journal-atomic, so this never
tears the old record). RED alone never forces sleep: stock
shows no shutdown state even at raw 0. A verified CRITICAL
with no external power saves, then sleeps even if the panel
is active; with a host attached it stays awake.

Pre-sleep save handshake: `SAVE_PRESET` is emitted before
`SLEEP_ENTER`, and sleep is withheld until the preset is
clean. A failed save retries 3 times, then sleep proceeds
anyway (a flat battery loses the edit either way; staying
awake only hastens it). If the app never answers, sleep
proceeds after 15 s. Activity cancels a pending sleep.

## Still UNVERIFIED / absent

Divider and true state-of-charge, charge pin/VBUS sense,
real chip sleep current, backlight driver on hardware
(emulator `flip_lcd_backlight` is a no-op), stock idle/
auto-off behavior (never traced), battery behavior under
load vs the trend thresholds above.
