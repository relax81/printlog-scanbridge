#include "updater.h"

#include <string.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_https_ota.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
/* PSA, not mbedtls/sha256.h: ESP-IDF v6 ships mbedTLS 4, which removed the
 * legacy hash headers in favour of the PSA crypto API. The old include
 * fails with a bare "No such file or directory" and no hint that the
 * replacement is psa_hash_setup()/update()/finish(). */
#include "psa/crypto.h"
#include "sdkconfig.h"

static const char *TAG = "scanbridge.ota";

#define URL_MAX     256
#define SHA_HEX_LEN 64

/* Measured on nothing yet -- unlike every other stack size in this project,
 * which is why it says so. esp_https_ota with TLS off plus a 4 kB read buffer
 * fits comfortably in this; re-measure with uxTaskGetSystemState() before
 * trusting it on a floor. */
#define UPDATER_STACK 8192

static updater_callbacks_t s_cb;
static volatile bool       s_busy;
static volatile int        s_percent = -1;

static char s_url[URL_MAX];
static char s_sha[SHA_HEX_LEN + 1];
static bool s_have_sha;

static void report_done(bool ok, const char *detail)
{
    s_busy = false;
    s_percent = -1;
    if (ok) {
        ESP_LOGI(TAG, "update ready: %s", detail);
    } else {
        ESP_LOGE(TAG, "update failed: %s", detail);
    }
    if (s_cb.on_done) {
        s_cb.on_done(ok, detail);
    }
}

/*
 * Hash what actually landed in flash, not what we think we sent.
 *
 * Reading the partition back catches a truncated download, a proxy that served
 * something else, and a write that did not stick -- none of which a hash
 * computed over the bytes in transit would notice.
 */
static bool partition_sha_matches(const esp_partition_t *part, size_t len,
                                  const char *want_hex)
{
    static uint8_t buf[2048];
    uint8_t digest[32];
    size_t digest_len = 0;

    if (psa_crypto_init() != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_crypto_init failed");
        return false;
    }

    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        return false;
    }

    for (size_t off = 0; off < len; ) {
        size_t n = len - off;
        if (n > sizeof(buf)) {
            n = sizeof(buf);
        }
        if (esp_partition_read(part, off, buf, n) != ESP_OK ||
            psa_hash_update(&op, buf, n) != PSA_SUCCESS) {
            psa_hash_abort(&op);
            return false;
        }
        off += n;
    }

    if (psa_hash_finish(&op, digest, sizeof(digest), &digest_len) != PSA_SUCCESS
        || digest_len != sizeof(digest)) {
        psa_hash_abort(&op);
        return false;
    }

    char got[SHA_HEX_LEN + 1];
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        got[i * 2]     = hex[digest[i] >> 4];
        got[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    got[SHA_HEX_LEN] = '\0';

    if (strcasecmp(got, want_hex) != 0) {
        ESP_LOGE(TAG, "sha256 mismatch\n  want %s\n  got  %s", want_hex, got);
        return false;
    }
    return true;
}

static void updater_task(void *arg)
{
    (void)arg;

    if (s_cb.on_begin) {
        s_cb.on_begin();
    }
    ESP_LOGI(TAG, "fetching %s", s_url);

    esp_http_client_config_t http = {
        .url = s_url,
        .timeout_ms = 20000,
        .keep_alive_enable = true,
    };
    esp_https_ota_config_t cfg = {
        .http_config = &http,
    };

    esp_https_ota_handle_t h = NULL;
    esp_err_t err = esp_https_ota_begin(&cfg, &h);
    if (err != ESP_OK || h == NULL) {
        report_done(false, esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    int total = esp_https_ota_get_image_size(h);
    s_percent = 0;

    while ((err = esp_https_ota_perform(h)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        int got = esp_https_ota_get_image_len_read(h);
        int pct = (total > 0) ? (int)((int64_t)got * 100 / total) : -1;
        if (pct != s_percent) {
            s_percent = pct;
            if (s_cb.on_progress) {
                s_cb.on_progress(pct);
            }
        }
    }

    if (err != ESP_OK) {
        esp_https_ota_abort(h);
        report_done(false, esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }
    if (!esp_https_ota_is_complete_data_received(h)) {
        esp_https_ota_abort(h);
        report_done(false, "truncated download");
        vTaskDelete(NULL);
        return;
    }

    /* Verify before finish(), because finish() is what makes the slot bootable.
     * A bad image that never becomes bootable costs nothing; one that does
     * costs a reboot and a rollback in front of whoever is standing there. */
    if (s_have_sha) {
        int len = esp_https_ota_get_image_len_read(h);
        const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
        if (next == NULL || len <= 0 ||
            !partition_sha_matches(next, (size_t)len, s_sha)) {
            esp_https_ota_abort(h);
            report_done(false, "sha256 mismatch");
            vTaskDelete(NULL);
            return;
        }
        ESP_LOGI(TAG, "sha256 ok over %d bytes", len);
    }

    err = esp_https_ota_finish(h);
    if (err != ESP_OK) {
        report_done(false, esp_err_to_name(err));
        vTaskDelete(NULL);
        return;
    }

    report_done(true, "reboot to run it");
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* upload from the setup page                                          */

static esp_ota_handle_t s_up_h;
static const esp_partition_t *s_up_part;
static size_t s_up_got;
static bool s_up_open;

const char *updater_upload_begin(size_t total)
{
    if (s_busy || s_up_open) {
        return "an update is already running";
    }
    s_up_part = esp_ota_get_next_update_partition(NULL);
    if (s_up_part == NULL) {
        return "no update slot";
    }
    if (total < 100 * 1024 || total > s_up_part->size) {
        return "wrong file size";
    }
    s_busy = true;
    s_percent = 0;
    s_up_got = 0;
    s_up_open = false;
    return NULL;
}

const char *updater_upload_write(const void *buf, size_t len)
{
    if (!s_busy) {
        return "no update running";
    }
    if (s_up_got == 0) {
        /* Header: magic, chip id, and the app descriptor that follows the
         * first segment header. Wrong chip or another project: refuse. */
        const esp_image_header_t *h = buf;
        const esp_app_desc_t *d = (const esp_app_desc_t *)
            ((const uint8_t *)buf + sizeof(esp_image_header_t) +
             sizeof(esp_image_segment_header_t));
        const esp_app_desc_t *me = esp_app_get_description();
        if (len < sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) +
                  sizeof(esp_app_desc_t) || h->magic != ESP_IMAGE_HEADER_MAGIC) {
            return "not a firmware image";
        }
        if (h->chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) {
            return "image is for another chip";
        }
        if (d->magic_word != ESP_APP_DESC_MAGIC_WORD ||
            strncmp(d->project_name, me->project_name, sizeof(d->project_name)) != 0) {
            return "image is not scanbridge firmware";
        }
        if (esp_ota_begin(s_up_part, OTA_WITH_SEQUENTIAL_WRITES, &s_up_h) != ESP_OK) {
            return "cannot open the update slot";
        }
        s_up_open = true;
        if (s_cb.on_begin) {
            s_cb.on_begin();
        }
    }
    if (esp_ota_write(s_up_h, buf, len) != ESP_OK) {
        return "flash write failed";
    }
    s_up_got += len;
    return NULL;
}

const char *updater_upload_finish(void)
{
    if (!s_up_open) {
        return "no data";
    }
    s_up_open = false;
    if (esp_ota_end(s_up_h) != ESP_OK) {
        return "image check failed (damaged or truncated)";
    }
    if (esp_ota_set_boot_partition(s_up_part) != ESP_OK) {
        return "cannot select the new image";
    }
    return NULL;
}

void updater_upload_abort(void)
{
    if (s_up_open) {
        esp_ota_abort(s_up_h);
        s_up_open = false;
    }
    s_busy = false;
    s_percent = -1;
}

void updater_upload_done(bool ok, const char *detail)
{
    report_done(ok, detail);
}

void updater_init(const updater_callbacks_t *cb)
{
    if (cb) {
        s_cb = *cb;
    }
}

bool updater_start(const char *url, const char *sha256_hex)
{
    if (s_busy) {
        ESP_LOGW(TAG, "update already running; ignoring");
        return false;
    }
    if (url == NULL || url[0] == '\0' || strlen(url) >= URL_MAX) {
        ESP_LOGE(TAG, "unusable url");
        return false;
    }

    s_have_sha = false;
    if (sha256_hex != NULL && sha256_hex[0] != '\0') {
        if (strlen(sha256_hex) != SHA_HEX_LEN) {
            ESP_LOGE(TAG, "sha256 must be %d hex chars", SHA_HEX_LEN);
            return false;
        }
        strlcpy(s_sha, sha256_hex, sizeof(s_sha));
        s_have_sha = true;
    }
    strlcpy(s_url, url, sizeof(s_url));

    s_busy = true;
    s_percent = 0;
    /* Priority 3: above the heartbeat, below the radios. An update must never
     * delay a connection event or a verdict. */
    if (xTaskCreate(updater_task, "updater", UPDATER_STACK, NULL, 3, NULL)
        != pdPASS) {
        s_busy = false;
        ESP_LOGE(TAG, "no memory for the updater task");
        return false;
    }
    return true;
}

bool updater_busy(void)
{
    return s_busy;
}

void updater_mark_valid(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == NULL) {
        return;
    }
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(running, &state) != ESP_OK) {
        return;
    }
    if (state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;   /* already valid, or not an OTA boot at all */
    }
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGW(TAG, "new image confirmed: it reached the broker, "
                      "so rollback is cancelled");
    }
}

void updater_status(char *out, size_t len)
{
    if (s_busy) {
        if (s_percent >= 0) {
            snprintf(out, len, "ota=%d%%", s_percent);
        } else {
            snprintf(out, len, "ota=downloading");
        }
        return;
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        snprintf(out, len, "ota=unconfirmed");
        return;
    }
    snprintf(out, len, "ota=idle");
}
