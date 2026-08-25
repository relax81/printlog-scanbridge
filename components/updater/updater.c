#include "updater.h"

#include <string.h>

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
