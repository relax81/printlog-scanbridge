/*
 * Firmware updates over the air.
 *
 * The device is meant to live on a floor with nothing plugged into it, and
 * serial flashing on this board needs someone standing at it holding two
 * buttons (see the C5 notes in the README). So OTA is not a convenience here;
 * it is the only update path that scales past one device on one bench.
 *
 * Two rules shape this, both inherited from the premise that every scan owes
 * an answer:
 *
 *   1. An update must not silently cost a scan. Downloading happens on its own
 *      task and never touches the BLE or MQTT paths; the reboot is the caller's
 *      decision, so it can wait for the queue to drain.
 *   2. An image that cannot answer is not a valid image. The bootloader keeps
 *      the previous slot until updater_mark_valid() says otherwise, and that
 *      call is deliberately gated on reaching the broker rather than on
 *      reaching app_main -- see main.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/*
 * Reported from the updater task. Do not block in them.
 *
 * on_done(false, ...) means the running image is untouched and still bootable;
 * a failed download is not a broken device. on_done(true, ...) means the next
 * boot will use the new image, and the caller decides when that boot happens.
 */
typedef struct {
    void (*on_begin)(void);
    void (*on_progress)(int percent);      /* -1 when the length is unknown */
    void (*on_done)(bool ok, const char *detail);
} updater_callbacks_t;

void updater_init(const updater_callbacks_t *cb);

/*
 * Begin an update from `url`. `sha256_hex` may be NULL.
 *
 * Returns false if an update is already running or the arguments are unusable.
 * True only means the download started -- success arrives via on_done.
 *
 * The hash is belt and braces: ESP-IDF already embeds a SHA256 in the image
 * and the bootloader checks it, so a corrupted download fails to boot anyway.
 * Checking here fails it *before* the reboot instead of after, which is the
 * difference between a device that ignored a bad update and one that rebooted
 * into a rollback in front of an operator.
 */
bool updater_start(const char *url, const char *sha256_hex);

bool updater_busy(void);

/*
 * Cancel rollback for the running image.
 *
 * Idempotent, and a no-op unless the running image is still PENDING_VERIFY.
 * Call it when the device has demonstrated it can do its job, not when it has
 * demonstrated it can boot.
 */
void updater_mark_valid(void);

/* One line of health for the heartbeat, e.g. "ota=idle" or "ota=42%". */
void updater_status(char *out, size_t len);
