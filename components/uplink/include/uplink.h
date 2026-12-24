/*
 * MQTT uplink for scanbridge.
 *
 * Publishes every scan to the backend and keeps a retained status topic so a
 * dead bridge is visible rather than silent. Three rules shape the design:
 *
 *   1. Never block the BLE path. A scan is handed to a queue and the caller
 *      returns immediately; publishing happens on its own task. The brief is
 *      explicit about this and the single-core C5 makes it mandatory.
 *   2. Scans outlive the connection. Losing scans when WiFi drops would make
 *      this worse than the phone it replaces, which is the one outcome the
 *      whole project exists to avoid.
 *   3. Sequence numbers are monotonic across reboots, so the backend can
 *      dedupe replays without trusting the device's clock.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * What the backend wants the device to show.
 *
 * Deliberately a rendering instruction, not a judgement. The firmware used to
 * receive `{"ok": bool}` and decide for itself that acceptance was a green
 * pulse and rejection a latched red -- which put the policy in the one place
 * that needs a reflash to change. Whoever judges the scan now says what it
 * should look like, and the device just does it.
 *
 * Everything here is clamped by the parser: a backend must not be able to
 * drive the LED into a state the firmware cannot leave.
 */
typedef struct {
    uint8_t  r, g, b;      /* already scaled by brightness */
    uint8_t  blink;        /* on/off pulses before settling; 0 = none */
    uint32_t sustain_ms;   /* hold after blinking; 0 = until the next scan */
    bool     pulse;        /* blink continuously; sustain_ms is then the duration */
    uint16_t period_ms;    /* one full on/off cycle of a pulse, 200..5000; 0 = default */
    char     reason[64];   /* optional "reason" from the verdict, shown in the log only */
} uplink_feedback_t;

/*
 * A tone the backend wants played: `count` beeps of `freq_hz`, each `on_ms`
 * long, `off_ms` apart. Like the LED verdict it is a rendering instruction;
 * what a given sound means is the backend's business. Clamped by the parser.
 */
typedef struct {
    uint16_t freq_hz;
    uint16_t on_ms;
    uint16_t off_ms;
    uint8_t  count;
    uint8_t  preset;     /* 0 = the numbers above, 1 = the device's own error sound */
    char     melody[101]; /* a melody name ("happy", "sad", ...) or RTTTL text; wins over the rest */
} uplink_beep_t;

/*
 * Reported on the esp-mqtt event task. Do not block in them.
 *
 * on_feedback is the reason this device exists: the answer for a scan, in the
 * form the backend wants shown.
 *
 * on_up / on_down exist because readiness is end-to-end. A bridge with a
 * scanner attached and no broker cannot answer anything, and the operator
 * needs to know that before scanning rather than after.
 */
typedef struct {
    void (*on_feedback)(const uplink_feedback_t *fb);
    void (*on_up)(void);
    void (*on_down)(void);
    /*
     * A firmware update was asked for on the config topic. `sha256` is NULL if
     * the request did not carry one.
     *
     * uplink parses the request and does not act on it, for the same reason
     * ble_scanner reports scans rather than publishing them: what the device
     * does about an update is policy, and policy lives in main.c. uplink knows
     * about MQTT and must not learn about firmware.
     */
    void (*on_ota)(const char *url, const char *sha256);
    /*
     * The backend asked for a sound: either a "beep" in a verdict or a
     * {"cmd":"beep"} on the config topic (for problems that are not an answer
     * to a scan). Never called for a good scan -- the scanner confirms those.
     */
    void (*on_beep)(const uplink_beep_t *beep);
} uplink_callbacks_t;

/* Starts the client and its publisher task. Returns immediately; the
 * connection is established in the background and retried forever. Safe to
 * call with no broker configured, in which case MQTT is left off. */
void uplink_start(const uplink_callbacks_t *cb);

/*
 * What happened to a scan handed over for publication.
 *
 * The distinction matters because this device is not a data logger. Every
 * scan needs an answer, and an answer requires a link -- so a scan accepted
 * while offline is not "captured", it is a scan whose verdict is not coming.
 * Telling the operator otherwise is the failure mode, not losing the bytes.
 */
typedef enum {
    UPLINK_SENT,      /* on its way; expect a verdict */
    UPLINK_HELD,      /* queued, but there is no link -- no verdict yet */
    UPLINK_DROPPED,   /* gone: queue full or no uplink configured */
} uplink_result_t;

/* Queue one scan for publication. Safe to call from the NimBLE host task --
 * it copies and returns, and never waits on the network. The return value is
 * the caller's cue for what to tell the operator. */
uplink_result_t uplink_publish_scan(const char *code, size_t len);


/* One line of health for the heartbeat, e.g.
 *   "mqtt=up sent=12 queued=0" */
void uplink_status(char *out, size_t len);

/*
 * Scans queued but not yet published.
 *
 * Exposed so a reboot can wait for them. Rebooting into a new image with scans
 * still in a RAM queue loses them silently, and a lost scan is the one failure
 * this device is not allowed to have -- an update is never worth an unanswered
 * item.
 */
uint32_t uplink_queued(void);

/*
 * Publish one health sample to scanbridge/<id>/health.
 *
 * The heartbeat carries the only copy of several numbers that matter -- the
 * verdict round trip among them -- and until now it existed solely as a log
 * line. That is a console-shaped assumption in a device designed to live on a
 * floor with nothing plugged into it, and it stopped being theoretical the
 * first time the console went quiet with the device otherwise healthy.
 *
 * QoS 0 and NOT retained, deliberately. status/ is the presence topic and is
 * retained precisely so a late subscriber learns the device exists; health is
 * the opposite kind of fact -- true for twenty seconds -- and a retained copy
 * of it would keep asserting a round trip measured hours ago. A dropped
 * sample costs nothing because another is along shortly.
 *
 * Caller supplies the other components' status lines, because uplink does not
 * know about them and should not start now. battery_pct (the scanner's) and
 * bridge_mv (this board's cell) are -1 when unknown and published as null,
 * so a consumer never mistakes "no reading" for "flat".
 */
void uplink_publish_health(const char *ble, const char *net,
                           const char *ota, int battery_pct, int scanner_rssi,
                           int bridge_mv, const char *bridge_bat);
