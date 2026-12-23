/*
 * Passive piezo buzzer, driven by LEDC PWM.
 *
 * Like the LED, the buzzer has no opinion: the backend decides when a beep is
 * warranted and what it sounds like, the device plays it. Playback runs on its
 * own task so a beep never delays a scan or a verdict.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Sets up the pin and the playback task. A no-op when no GPIO is configured. */
void buzzer_init(void);

/*
 * Queue `count` beeps of `freq_hz`, each `on_ms` long with `off_ms` between.
 * Returns immediately. Values are clamped here as well as by the parser; a
 * request that would play for more than a few seconds is cut short. Requests
 * are played in order; if the queue is full the new one is dropped, since an
 * old error tone is more useful than a flood of new ones.
 */
void buzzer_play(uint16_t freq_hz, uint16_t on_ms, uint16_t off_ms,
                 uint8_t count);

/* True if a GPIO was configured and the driver came up. */
bool buzzer_available(void);
