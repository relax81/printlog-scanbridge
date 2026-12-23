/*
 * Setup page: the bridge opens its own WiFi network and serves a small web
 * page on it, so WiFi, MQTT and pin assignments can be entered from a phone
 * or laptop instead of being compiled in.
 *
 * It is a plain open access point, because the page is where the WiFi
 * password gets typed -- there is nothing to pre-share. For that reason it is
 * only up when asked for: on a device with no WiFi configured, when the BOOT
 * button is held, or when the configured WiFi cannot be joined for a while.
 * With WiFi configured it closes itself after a quarter of an hour.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    /* Called on the HTTP server task. Both must return quickly. */
    void (*test_beep)(void);
    void (*test_led)(uint8_t r, uint8_t g, uint8_t b);
} portal_callbacks_t;

/* Opens the hotspot and the page. Idempotent. The WiFi driver must already
 * be started (netlink_start() does that, even with no SSID). */
void portal_start(const portal_callbacks_t *cb);

bool portal_active(void);
