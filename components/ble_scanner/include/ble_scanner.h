/*
 * BLE central link to a ScanAvenger SA1100 barcode scanner.
 *
 * Owns every BLE call in the firmware: scanning, connecting, GATT discovery,
 * subscribing, and reassembling the notification stream into whole barcodes.
 * Nothing outside this component includes a NimBLE header.
 *
 * It reports through callbacks rather than acting: it does not drive the LED,
 * publish anything, or know that MQTT exists. That separation is the point --
 * the scanner link and what the application does about it change for
 * unrelated reasons.
 *
 * The scanner's GATT layout is undocumented by the vendor and was recovered by
 * enumeration:
 *
 *   service 0xFEEA          vendor UART-over-GATT bridge (16-bit, advertised)
 *     char 0x2AA1  notify   scanner -> host, barcode bytes + CR
 *     char 0x2AA2  write    host -> scanner (accepts writes, does nothing)
 *
 * Both characteristic UUIDs are SIG-assigned values reused for vendor
 * purposes -- 0x2AA1 is officially "Magnetic Flux Density - 3D" -- so tools
 * that pretty-print SIG names will mislabel them.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * All three run on the NimBLE host task.
 *
 * That is a contract, not an implementation detail: do not block in them, and
 * do not call anything that writes flash. A scan handler that blocks stalls
 * connection events for every other peer, and on the single-core production
 * target it stalls the radio scheduler too. Copy what you need and return.
 */
typedef struct {
    /* One complete barcode, terminator already stripped. `code` is NUL
     * terminated and valid only for the duration of the call. */
    void (*on_scan)(const char *code, size_t len);
    /* Connected, discovered, and subscribed -- data can now arrive. */
    void (*on_link_up)(void);
    /* Link lost or setup abandoned; scanning has restarted. */
    void (*on_link_down)(void);
} ble_scanner_callbacks_t;

/* Brings up NimBLE and starts scanning. Returns immediately; everything
 * afterwards happens on the host task. `cb` must outlive the call (a pointer
 * to a static struct is the intent) and may have null members. */
void ble_scanner_start(const ble_scanner_callbacks_t *cb);

/* True while connected and subscribed. */
bool ble_scanner_is_linked(void);

/* One line of link health for a heartbeat, e.g.
 *   "ble=up itvl=20.00ms scans=3"
 * Always writes something. Safe from any task. */
void ble_scanner_status(char *out, size_t len);

/* Link state as numbers: state 0 = never found since start, 1 = connected,
 * 2 = asleep or away, 3 = released for a phone; seen_s = seconds since it was last seen (-1 never). */
void ble_scanner_info(int *state, int *seen_s, uint32_t *scans);

/* Lets go of the scanner for `minutes` (0 = no time limit) and does not look
 * for it again until the time is up, ble_scanner_resume() is called or the
 * bridge restarts. For
 * using the scanner with a phone. Safe from any task. */
void ble_scanner_release(uint32_t minutes);

/* Ends a release early; scanning starts again at once. */
void ble_scanner_resume(void);

/* Seconds left of a release; -1 when not released, -2 when it has no end. */
int ble_scanner_release_left_s(void);

/* Human-readable state for a person: connected, never found, or asleep and
 * last seen N minutes ago. Safe from any task. */
void ble_scanner_summary(char *out, size_t len);

/* Settings the C750 accepts over its command characteristic. `slot` is one of
 * "volume", "pitch", "vibration", "sleep"; `value` one of a fixed list (see
 * ble_scanner.c). Returns 0 when it is being sent now, 1 when it waits for the
 * scanner to wake, -1 when slot/value is not allowed or the profile cannot do
 * it. The scanner never reports these back, so only what was sent since boot
 * is known. */
int ble_scanner_set(const char *slot, const char *value);

/* idx 0..3: name, last value sent or waiting ("" if none), state 0 nothing,
 * 1 waiting for the scanner, 2 sent. Returns false past the end, or when the
 * profile has no settings channel. */
bool ble_scanner_setting(int idx, const char **name, char *value, size_t len, int *state);

/* Last battery reading, if the scanner reports one. Returns false when
 * nothing has been received yet or the profile does not ask. `mv` is the
 * cell voltage in millivolts, `pct` the scanner's own percentage. */
bool ble_scanner_battery(int *pct, int *mv);

/* Signal strength of the Bluetooth link in dBm (about -40 close, -90 weak).
 * Measured every few seconds while connected; the last value is kept while
 * the scanner sleeps. False until the first sample. */
bool ble_scanner_rssi(int *dbm);
