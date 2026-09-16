/*
 * The bridge's own battery, read through the board's divider.
 *
 * This is the reading that matters on a floor: the scanner's battery is on
 * the scanner's display, the bridge's is on nothing. A bridge whose cell is
 * going flat is one that will quietly vanish from the broker with every scan
 * after it unanswered, and health is the only place that can be seen coming.
 */
#pragma once

/* Sets up the ADC, its calibration, and the divider's enable pin. Safe to
 * call when the feature is configured out; battery_read_mv() then returns -1. */
void battery_init(void);

/*
 * One reading in millivolts at the cell, or -1 if unavailable.
 *
 * Enables the divider, waits for it to settle, averages BATTERY_SAMPLES
 * calibrated conversions, disables the divider, scales by the ratio. Takes
 * a few milliseconds and blocks for them; call it from the heartbeat, not
 * from anything latency-sensitive.
 */
int battery_read_mv(void);

/* A short word for health: "ok", "raw:no-efuse-cal", "adc-unit", "off", ...
 * Never NULL. Says why a reading is null or uncalibrated. */
const char *battery_status(void);
