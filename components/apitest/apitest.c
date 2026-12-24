#include "apitest.h"

#include <ctype.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "devcfg.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "apitest";

#define DEFAULT_HOST "api.myfilametrics.com"
#define STACK_BYTES 12288
#define RESP_MAX    3072

static volatile int s_state;            /* 0 idle, 1 running, 2 done */
static char *s_json;
static char *s_key;
static int s_runs;
static uint32_t s_heap_idle, s_largest_idle, s_min_before;
static volatile uint32_t s_low;         /* lowest free internal heap seen while testing */
static esp_timer_handle_t s_sampler;
static char s_host[64];

/* ESP-IDF explains a TLS failure only in its log, and the bridge's log is on a
 * serial port nobody has plugged in. While a test runs, log lines that look
 * like TLS or certificate messages are copied into the result as well. */
#define LOGCAP 1024
static char s_log[LOGCAP];
static size_t s_loglen;
static volatile bool s_capture;
static vprintf_like_t s_orig_vprintf;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static bool tlsish(const char *l)
{
    static const char *const w[] = { "x509", "tls", "ssl", "cert", "crt", "psa" };
    char low[160];
    size_t i = 0;
    for (; l[i] != 0 && i < sizeof(low) - 1; i++) {
        low[i] = (char)tolower((unsigned char)l[i]);
    }
    low[i] = 0;
    for (size_t k = 0; k < sizeof(w) / sizeof(w[0]); k++) {
        if (strstr(low, w[k]) != NULL) {
            return true;
        }
    }
    return false;
}

static int capture_vprintf(const char *fmt, va_list ap)
{
    if (s_capture) {
        char line[200];
        va_list cp;
        va_copy(cp, ap);
        int n = vsnprintf(line, sizeof(line), fmt, cp);
        va_end(cp);
        if (n > 0 && tlsish(line)) {
            /* drop colour codes and the trailing newline */
            char *a = line;
            if (a[0] == 0x1b) {
                char *m = strchr(a, 'm');
                a = m ? m + 1 : a;
            }
            size_t l = strlen(a);
            while (l > 0 && (a[l - 1] == '\n' || a[l - 1] == '\r' || a[l - 1] == 0x1b ||
                             a[l - 1] == '[' || a[l - 1] == '0' || a[l - 1] == 'm')) {
                if (a[l - 1] == '0' || a[l - 1] == 'm' || a[l - 1] == '[') {
                    /* only strip the reset sequence ESC[0m, not digits in text */
                    if (!(l >= 4 && a[l - 4] == 0x1b)) {
                        break;
                    }
                    l -= 4;
                    continue;
                }
                l--;
            }
            portENTER_CRITICAL(&s_lock);
            if (s_loglen + l + 2 < LOGCAP) {
                memcpy(s_log + s_loglen, a, l);
                s_loglen += l;
                s_log[s_loglen++] = '\n';
                s_log[s_loglen] = 0;
            }
            portEXIT_CRITICAL(&s_lock);
        }
    }
    return s_orig_vprintf ? s_orig_vprintf(fmt, ap) : vprintf(fmt, ap);
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static uint32_t free_int(void)
{
    return (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
}

static void sample_cb(void *arg)
{
    (void)arg;
    uint32_t f = free_int();
    if (f < s_low) {
        s_low = f;
    }
}

static void wipe_key(void)
{
    if (s_key != NULL) {
        memset(s_key, 0, strlen(s_key));
        free(s_key);
        s_key = NULL;
    }
}

/* One connection: DNS, TLS handshake, GET /api/usage/, read the answer. */
static cJSON *one_run(void)
{
    cJSON *r = cJSON_CreateObject();
    int64_t t0 = now_ms();

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *ai = NULL;
    int rc = getaddrinfo(s_host, "443", &hints, &ai);
    cJSON_AddNumberToObject(r, "dns_ms", (double)(now_ms() - t0));
    if (rc != 0 || ai == NULL) {
        cJSON_AddStringToObject(r, "error", "dns");
        return r;
    }
    freeaddrinfo(ai);

    s_low = free_int();
    uint32_t before = free_int();

    esp_tls_cfg_t cfg = {
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
    };
    esp_tls_t *tls = esp_tls_init();
    if (tls == NULL) {
        cJSON_AddStringToObject(r, "error", "tls_init");
        return r;
    }
    int64_t t1 = now_ms();
    int ok = esp_tls_conn_new_sync(s_host, strlen(s_host), 443, &cfg, tls);
    cJSON_AddNumberToObject(r, "connect_ms", (double)(now_ms() - t1));
    cJSON_AddNumberToObject(r, "heap_cost_connected",
                            (double)before - (double)free_int());
    if (ok != 1) {
        int code = 0, flags = 0;
        esp_tls_error_handle_t eh = NULL;
        if (esp_tls_get_error_handle(tls, &eh) == ESP_OK && eh != NULL) {
            esp_tls_get_and_clear_last_error(eh, &code, &flags);
        }
        cJSON_AddStringToObject(r, "error", "tls_connect");
        cJSON_AddNumberToObject(r, "tls_code", code);
        cJSON_AddNumberToObject(r, "tls_flags", flags);
        cJSON_AddNumberToObject(r, "heap_peak_cost",
                                (double)before - (double)s_low);
        esp_tls_conn_destroy(tls);
        return r;
    }

    char req[384];
    int n = snprintf(req, sizeof(req),
                     "GET /api/usage/ HTTP/1.1\r\nHost: %s\r\n"
                     "Accept: application/json\r\nConnection: close\r\n"
                     "%s%s%s\r\n",
                     s_host,
                     s_key[0] ? "Authorization: Bearer " : "",
                     s_key[0] ? s_key : "", s_key[0] ? "\r\n" : "");
    int64_t t2 = now_ms();
    size_t sent = 0;
    while (sent < (size_t)n) {
        ssize_t w = esp_tls_conn_write(tls, req + sent, n - sent);
        if (w == ESP_TLS_ERR_SSL_WANT_READ || w == ESP_TLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        if (w <= 0) {
            break;
        }
        sent += (size_t)w;
    }
    memset(req, 0, sizeof(req));        /* the key was in there */

    char *buf = malloc(RESP_MAX + 1);
    size_t len = 0;
    int64_t ttfb = -1;
    while (buf != NULL && len < RESP_MAX) {
        ssize_t g = esp_tls_conn_read(tls, buf + len, RESP_MAX - len);
        if (g == ESP_TLS_ERR_SSL_WANT_READ || g == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (now_ms() - t2 > 15000) {
                break;
            }
            continue;
        }
        if (g <= 0) {
            break;
        }
        if (ttfb < 0) {
            ttfb = now_ms() - t2;
        }
        len += (size_t)g;
    }
    cJSON_AddNumberToObject(r, "first_byte_ms", (double)ttfb);
    cJSON_AddNumberToObject(r, "total_ms", (double)(now_ms() - t0));
    cJSON_AddNumberToObject(r, "bytes", (double)len);
    cJSON_AddNumberToObject(r, "heap_peak_cost", (double)before - (double)s_low);
    if (buf != NULL) {
        buf[len] = 0;
        int status = 0;
        if (len > 12 && strncmp(buf, "HTTP/", 5) == 0) {
            status = atoi(buf + 9);
        }
        cJSON_AddNumberToObject(r, "status", status);
        const char *body = strstr(buf, "\r\n\r\n");
        if (body != NULL) {
            body += 4;
            char ex[321];
            size_t i = 0;
            for (; body[i] != 0 && i < sizeof(ex) - 1; i++) {
                ex[i] = (body[i] >= 32 && body[i] < 127) ? body[i] : ' ';
            }
            ex[i] = 0;
            cJSON_AddStringToObject(r, "body", ex);
        }
        free(buf);
    }
    esp_tls_conn_destroy(tls);
    return r;
}

static void task(void *arg)
{
    (void)arg;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "key_given", s_key != NULL && s_key[0] != 0);
    cJSON_AddStringToObject(o, "host", s_host);
    cJSON_AddNumberToObject(o, "task_stack", STACK_BYTES);
    cJSON_AddNumberToObject(o, "heap_idle", s_heap_idle);
    cJSON_AddNumberToObject(o, "largest_block_idle", s_largest_idle);
    cJSON_AddNumberToObject(o, "heap_min_ever_before", s_min_before);

    /* Certificates are only valid at the right time, and there is no RTC. */
    cJSON *sn = cJSON_AddObjectToObject(o, "sntp");
    time_t now = time(NULL);
    bool timed = now > 1700000000;
    int64_t ts = now_ms();
    if (!timed) {
        esp_sntp_config_t sc = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        if (esp_netif_sntp_init(&sc) == ESP_OK) {
            timed = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000)) == ESP_OK;
            esp_netif_sntp_deinit();
        }
        now = time(NULL);
    }
    cJSON_AddBoolToObject(sn, "ok", timed);
    cJSON_AddNumberToObject(sn, "ms", (double)(now_ms() - ts));
    cJSON_AddNumberToObject(sn, "epoch", (double)now);

    s_loglen = 0;
    s_log[0] = 0;
    s_capture = true;
    cJSON *runs = cJSON_AddArrayToObject(o, "runs");
    if (timed) {
        esp_timer_start_periodic(s_sampler, 5000);
        for (int i = 0; i < s_runs; i++) {
            cJSON_AddItemToArray(runs, one_run());
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        esp_timer_stop(s_sampler);
    }
    s_capture = false;
    cJSON_AddStringToObject(o, "tls_log", s_log);
    /* The task still holds its own stack here, so this reads about 14 KB
     * below heap_idle even when nothing leaks; the next run's heap_idle is
     * the real comparison. */
    cJSON_AddNumberToObject(o, "heap_after", free_int());
    cJSON_AddNumberToObject(o, "heap_min_ever_after",
                            (double)esp_get_minimum_free_heap_size());
    wipe_key();

    char *txt = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    free(s_json);
    s_json = txt;
    s_state = 2;
    ESP_LOGI(TAG, "done: %s", txt ? txt : "(no memory)");
    vTaskDelete(NULL);
}

bool apitest_start(const char *key, const char *host, int runs)
{
    if (s_state == 1) {
        return false;
    }
    if (s_sampler == NULL) {
        const esp_timer_create_args_t a = { .callback = sample_cb, .name = "apitest" };
        if (esp_timer_create(&a, &s_sampler) != ESP_OK) {
            return false;
        }
    }
    if (s_orig_vprintf == NULL) {
        s_orig_vprintf = esp_log_set_vprintf(capture_vprintf);
    }
    snprintf(s_host, sizeof(s_host), "%s", host != NULL && host[0] ? host : DEFAULT_HOST);
    wipe_key();
    /* No key typed: use the saved one, so the test checks what the mode will use. */
    s_key = strdup(key != NULL && key[0] ? key : devcfg()->fm_key);
    if (s_key == NULL) {
        return false;
    }
    s_runs = runs < 1 ? 1 : (runs > 3 ? 3 : runs);
    s_heap_idle = free_int();
    s_largest_idle = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    s_min_before = (uint32_t)esp_get_minimum_free_heap_size();
    s_state = 1;
    if (xTaskCreate(task, "apitest", STACK_BYTES, NULL, 5, NULL) != pdPASS) {
        s_state = 0;
        wipe_key();
        return false;
    }
    return true;
}

int apitest_result(char **json)
{
    *json = NULL;
    if (s_state == 2 && s_json != NULL) {
        *json = strdup(s_json);
    }
    return s_state;
}
