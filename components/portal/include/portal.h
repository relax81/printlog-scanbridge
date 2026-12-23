/*
 * Setup page: the bridge opens its own WiFi network and serves a small web
 * page on it, so WiFi, MQTT and pin assignments can be entered from a phone
 * or laptop instead of being compiled in.
 *
 * The hotspot is a plain open access point, because the page is where the
 * WiFi password gets typed -- there is nothing to pre-share. For that reason
 * it is only up when asked for: on a device with no WiFi configured, when the
 * BOOT button is held, or when the configured WiFi cannot be joined for a
 * while. With WiFi configured it closes itself after a quarter of an hour.
 * The page itself is also served on the home network, optionally behind a
 * password.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    /* Called on the HTTP server task. Both must return quickly. */
    void (*test_beep)(void);
    void (*test_led)(uint8_t r, uint8_t g, uint8_t b);
    /* One line each, as the heartbeat prints them. */
    void (*status)(char *wifi, char *mqtt, char *scanner, size_t len);
} portal_callbacks_t;

/* Starts the web server for the setup page. It stays up for the life of the
 * boot and answers on whatever address the bridge has, so it is reachable on
 * the home network as well as on the hotspot. With a password set (on the
 * page itself) every request needs it. The WiFi driver must already be
 * started (netlink_start() does that, even with no SSID). */
void portal_init(const portal_callbacks_t *cb);

/* Opens the hotspot (and its captive DNS) next to the page. Idempotent. Only
 * the hotspot is temporary; the page itself is not. */
void portal_start(void);

bool portal_active(void);
