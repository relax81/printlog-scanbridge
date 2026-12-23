/*
 * WiFi station for scanbridge.
 *
 * Three jobs, in priority order:
 *
 *   1. Join the *right* AP, not merely an AP. On a multi-AP SSID the driver's
 *      own "connect by signal" does not reliably do this (see wifi.c), and the
 *      difference between a -52 dBm and a -75 dBm association is the
 *      difference between no drops and beacon timeouts.
 *   2. Notice when the link has degraded and move before it fails, rather
 *      than after.
 *   3. Spend as little radio-on time as the latency budget allows, because
 *      the production device runs on a LiPo.
 *
 * It also exposes enough state for the BLE heartbeat to print WiFi and BLE
 * health on one line. Coexistence problems present as BLE symptoms with a
 * WiFi cause, and a log covering only one side cannot show that.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Brings up the station and returns immediately. Joining, retrying and roaming
 * all happen on a private task. Safe to call with no SSID configured, in which
 * case WiFi is left off entirely and everything below degrades quietly. */
void netlink_start(void);


/*
 * Ask for low latency for the next few seconds.
 *
 * At rest the station uses modem sleep, which parks the radio between DTIM
 * beacons and measured 561 ms average RTT on this network -- fine for a
 * heartbeat, useless for the accept/reject verdict an operator is standing
 * there waiting on. Call this the instant a scan arrives, well before there is
 * anything to send: the radio is then already awake when the verdict comes
 * back, and returns to sleeping on its own afterwards.
 *
 * Cheap and idempotent; calling it on every scan is the intended use.
 */
void netlink_boost(void);

/*
 * True once the station has an IP, false while joining, retrying, or disabled.
 *
 * netlink_status() has carried this since the beginning, but only as text for
 * the heartbeat log -- which is useless to anyone standing in front of the
 * device, and useless to everyone when the console is unreachable. The WiFi
 * lamp needs the same fact as a bool.
 *
 * Read from the esp_timer task; written from the WiFi and IP event handlers.
 * Plain bool, for the same reason main.c's readiness flags are: a torn read
 * costs one wrong blink, which the next tick corrects.
 */
bool netlink_is_up(void);

/* One line of health for the heartbeat, e.g.
 *   "wifi=up rssi=-52 ch=11 drops=0"
 * Always writes something, including when WiFi is disabled or still joining. */
void netlink_status(char *out, size_t len);

/* Lost links and roams since boot. */
void netlink_counters(uint32_t *drops, uint32_t *roams);
