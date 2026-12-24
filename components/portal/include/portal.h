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
#include <stddef.h>

typedef struct {
    bool     mqtt_up;
    uint32_t mqtt_queued;     /* scans waiting for the broker */
    int      scanner_state;   /* 0 never found, 1 connected, 2 asleep or away */
    int      scanner_seen_s;  /* seconds since last seen, -1 never */
    int      battery_pct;     /* the scanner's, -1 unknown */
    int      rssi_dbm;        /* Bluetooth link, 0 unknown (last value while asleep) */
    uint32_t scans;           /* since boot */
    int      release_left_s;  /* scanner released for a phone: seconds left, -1 = not released */
    bool     fm_mode;         /* running in Filametrics mode (else MQTT) */
    int      fm_queued;       /* bookings waiting for Filametrics */
    bool     fm_paused;       /* queue stopped on a refused key, the free plan or a missing password */
    int      fm_wait_s;       /* seconds left for the place, -1 = none held */
} portal_status_t;

/* Phone-app handover (see docs/handover.md). */
enum { HO_STATUS, HO_RELEASE, HO_KEEPALIVE, HO_TAKE };
enum { HO_CONNECTED, HO_CONNECTING, HO_RELEASING, HO_RELEASED };
typedef struct {
    int      state;          /* HO_CONNECTED .. HO_RELEASED */
    int      by;             /* released by: 0 nobody, 1 app, 2 button, 3 barcode */
    int      lease_left_s;   /* this client's lease, -1 none */
    int      battery;        /* -1 unknown */
    uint32_t boot;           /* changes at every restart of the bridge */
} portal_handover_t;

enum { PORTAL_EV_INFO, PORTAL_EV_SCAN, PORTAL_EV_OK, PORTAL_EV_WARN, PORTAL_EV_ERROR };

typedef struct {
    /* Called on the HTTP server task. Both must return quickly. */
    /* sound < 0: the volume comparison (see buzzer_compare()). */
    void (*test_beep)(int sound, int freq, int vol, int max_pct, const char *rtttl);
    /* bright 0 = the saved brightness, else a preview at that percent. */
    void (*test_led)(uint8_t r, uint8_t g, uint8_t b, int bright);
    void (*status)(portal_status_t *out);
    /* Settings pushed to the scanner itself; see ble_scanner_set(). */
    int  (*scanner_set)(const char *slot, const char *value);
    bool (*scanner_get)(int idx, const char **name, char *value, size_t len, int *state);
    /* minutes 1..240 lets go of the scanner for that long, 999 until taken back, 0 takes it back. */
    void (*scanner_release)(int minutes);
    /* Returns 0, or 409 when a keepalive names a lease that does not exist. */
    int  (*handover)(int act, const char *client, bool lease, portal_handover_t *out);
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

/* Adds a line to the event log shown on the page: the last few dozen events,
 * kept in RAM. Cheap, thread-safe, and fine to call before portal_init(). */
void portal_event(int type, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
