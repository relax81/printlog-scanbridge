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

/* Starts the client and its publisher task. Returns immediately; the
 * connection is established in the background and retried forever. Safe to
 * call with no broker configured, in which case MQTT is left off. */
void mqtt_start(void);

/* Queue one scan for publication. Safe to call from the NimBLE host task --
 * it copies and returns, and never waits on the network. Returns false if the
 * queue is full, which is the caller's cue that scans are being lost. */
bool mqtt_publish_scan(const char *code, size_t len);

/* True when connected to the broker. */
bool mqtt_is_up(void);

/* One line of health for the heartbeat, e.g.
 *   "mqtt=up sent=12 queued=0" */
void mqtt_status(char *out, size_t len);

/* This device's identity, derived from its MAC: "scanbridge-a1b2c3". Stable across
 * reboots and reflashes, and it is what the topics are named after. */
const char *mqtt_device_id(void);
