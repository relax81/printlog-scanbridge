#include "fmclient.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#include "devcfg.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "netlink.h"
#include "nvs.h"

static const char *TAG = "fmclient";

#define HOST         "api.myfilametrics.com"
#define NS           "sb_fm"
#define Q_MAX        8
#define STACK_BYTES  12288
#define GET_CAP      12288      /* a spool answer (the roll's id comes early) or a printer with its rolls */
#define PATCH_CAP    3072

typedef struct {
    uint8_t kind;               /* 's' or 'f' */
    uint8_t tries;
    uint8_t parked;
    uint8_t pad;
    char    item[FM_ID_LEN];
    char    place[FM_ID_LEN];
    int64_t created;            /* epoch seconds; 0 = no clock at the time */
    char    last[16];
} job_t;

static job_t s_q[Q_MAX];
static int s_n;
static SemaphoreHandle_t s_mu;
static fmc_callbacks_t s_cb;
static bool s_running;
static bool s_time_ok;
static int64_t s_not_before_us;           /* the head waits until then */
static esp_timer_handle_t s_timer;

/* ------------------------------------------------------------------ */
/* queue storage */

static void persist(void)           /* mutex held */
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (s_n == 0) {
        nvs_erase_key(h, "q");
    } else {
        nvs_set_blob(h, "q", s_q, sizeof(job_t) * (size_t)s_n);
    }
    nvs_commit(h);
    nvs_close(h);
}

static void load(void)
{
    nvs_handle_t h;
    s_n = 0;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = 0;
    if (nvs_get_blob(h, "q", NULL, &len) == ESP_OK && len > 0 &&
        len % sizeof(job_t) == 0 && len <= sizeof(s_q)) {
        if (nvs_get_blob(h, "q", s_q, &len) == ESP_OK) {
            s_n = (int)(len / sizeof(job_t));
        }
    }
    nvs_close(h);
    /* A job parked on a refused key gets one more try after a restart: the
     * key may have been fixed in the meantime. */
    for (int i = 0; i < s_n; i++) {
        s_q[i].parked = 0;
    }
}

/* ------------------------------------------------------------------ */
/* time: certificates are only valid at the right time, and there is no RTC */

static bool ensure_time(void)
{
    if (time(NULL) > 1700000000) {
        s_time_ok = true;
        return true;
    }
    esp_sntp_config_t sc = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    if (esp_netif_sntp_init(&sc) == ESP_OK) {
        s_time_ok = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000)) == ESP_OK;
        esp_netif_sntp_deinit();
    }
    return s_time_ok && time(NULL) > 1700000000;
}

/* ------------------------------------------------------------------ */
/* the tiny JSON reader: the answers are large, only a few strings matter */

/* Finds "key" after `from` and copies the string value that follows. */
static bool json_str(const char *from, const char *key, char *out, size_t n)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = from;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + strlen(pat);
        while (*q == ' ') q++;
        if (*q != ':') { p = q; continue; }
        q++;
        while (*q == ' ') q++;
        if (*q != '"') { p = q; continue; }
        q++;
        size_t i = 0;
        while (*q != 0 && *q != '"' && i < n - 1) {
            out[i++] = *q++;
        }
        out[i] = 0;
        return true;
    }
    return false;
}

static bool is_uuid(const char *s)
{
    if (strlen(s) != 36) {
        return false;
    }
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else if (!isxdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* one HTTPS request: a new connection each time, closed afterwards */

typedef struct {
    int  status;                /* 0 = no answer */
    int  retry_after_s;
    int  err;                   /* 0, or a negative transport error */
} http_t;

static void http_do_locked(const char *method, const char *path, const char *body,
                           char *resp, size_t cap, http_t *h)
{
    memset(h, 0, sizeof(*h));
    resp[0] = 0;
    esp_tls_cfg_t cfg = {
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
    };
    esp_tls_t *tls = esp_tls_init();
    if (tls == NULL) {
        h->err = -1;
        return;
    }
    if (esp_tls_conn_new_sync(HOST, strlen(HOST), 443, &cfg, tls) != 1) {
        h->err = -2;
        esp_tls_conn_destroy(tls);
        return;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(tls, &fd) == ESP_OK && fd >= 0) {
        struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    size_t blen = body ? strlen(body) : 0;
    char *req = malloc(512 + blen);
    if (req == NULL) {
        h->err = -1;
        esp_tls_conn_destroy(tls);
        return;
    }
    int n;
    if (body != NULL) {
        n = snprintf(req, 512 + blen,
                     "%s %s HTTP/1.1\r\nHost: " HOST "\r\nAccept: application/json\r\n"
                     "User-Agent: scanbridge\r\nConnection: close\r\n"
                     "Authorization: Bearer %s\r\n"
                     "Content-Type: application/json\r\nContent-Length: %u\r\n\r\n%s",
                     method, path, devcfg()->fm_key, (unsigned)blen, body);
    } else {
        n = snprintf(req, 512 + blen,
                     "%s %s HTTP/1.1\r\nHost: " HOST "\r\nAccept: application/json\r\n"
                     "User-Agent: scanbridge\r\nConnection: close\r\n"
                     "Authorization: Bearer %s\r\n\r\n",
                     method, path, devcfg()->fm_key);
    }
    size_t sent = 0;
    while (n > 0 && sent < (size_t)n) {
        ssize_t w = esp_tls_conn_write(tls, req + sent, (size_t)n - sent);
        if (w == ESP_TLS_ERR_SSL_WANT_READ || w == ESP_TLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        if (w <= 0) {
            h->err = -3;
            break;
        }
        sent += (size_t)w;
    }
    memset(req, 0, 512 + blen);         /* the key was in there */
    free(req);

    size_t len = 0;
    int64_t t0 = esp_timer_get_time();
    while (h->err == 0 && len < cap - 1) {
        ssize_t g = esp_tls_conn_read(tls, resp + len, cap - 1 - len);
        if (g == ESP_TLS_ERR_SSL_WANT_READ || g == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (esp_timer_get_time() - t0 > 20 * 1000000LL) {
                h->err = -4;
            }
            continue;
        }
        if (g <= 0) {
            break;                      /* closed by the server: that is the end */
        }
        len += (size_t)g;
    }
    resp[len] = 0;
    esp_tls_conn_destroy(tls);

    if (len > 12 && strncmp(resp, "HTTP/", 5) == 0) {
        h->status = atoi(resp + 9);
        const char *ra = strcasestr(resp, "\r\nretry-after:");
        if (ra != NULL) {
            h->retry_after_s = atoi(ra + 14);
        }
    } else if (h->err == 0) {
        h->err = -5;
    }
}

/* One connection at a time: two TLS sessions would double the memory peak. */
static SemaphoreHandle_t s_tls_mu;

static void http_do(const char *method, const char *path, const char *body,
                    char *resp, size_t cap, http_t *h)
{
    xSemaphoreTake(s_tls_mu, portMAX_DELAY);
    http_do_locked(method, path, body, resp, cap, h);
    xSemaphoreGive(s_tls_mu);
}

/* ------------------------------------------------------------------ */
/* one booking */

static void set_reason(fmc_result_t *r, const char *s)
{
    strlcpy(r->reason, s, sizeof(r->reason));
}

static void error_detail(const char *resp, fmc_result_t *r)
{
    const char *body = strstr(resp, "\r\n\r\n");
    char code[32] = "";
    if (body != NULL) {
        body += 4;
        char d[96] = "";
        json_str(body, "code", code, sizeof(code));
        if (json_str(body, "detail", d, sizeof(d)) || json_str(body, "message", d, sizeof(d))) {
            strlcpy(r->detail, d, sizeof(r->detail));
        }
    }
    if (strcmp(code, "UPGRADE_REQUIRED") == 0) {
        set_reason(r, "pro");
    }
}

/* Maps an HTTP answer to what to do with the booking. */
static void classify(const http_t *h, const char *resp, fmc_result_t *r)
{
    if (h->err != 0 || h->status == 0) {
        set_reason(r, "net");
        r->queued = true;
        return;
    }
    if (h->status == 401) {
        set_reason(r, "auth");
        r->queued = true;
        return;
    }
    error_detail(resp, r);
    if (h->status == 403) {
        if (strcmp(r->reason, "pro") != 0) {
            set_reason(r, "auth");
        }
        r->queued = true;
        return;
    }
    if (h->status == 404) {
        set_reason(r, "notfound");
        r->refused = true;
        return;
    }
    if (h->status == 429) {
        set_reason(r, "rate");
        r->queued = true;
        return;
    }
    if (h->status >= 500) {
        set_reason(r, "server");
        r->queued = true;
        return;
    }
    set_reason(r, "refused");           /* 400, 409, 422 ...: not going to work */
    r->refused = true;
}

/* The same three conditions before any request. false = r says why. */
static bool precheck(fmc_result_t *r)
{
    if (devcfg()->fm_key[0] != 0 && devcfg()->ui_pass[0] == 0) {
        /* The key is only kept on a device whose page is protected. */
        set_reason(r, "auth");
        r->queued = true;
        strlcpy(r->detail, "set a setup page password first", sizeof(r->detail));
        return false;
    }
    if (devcfg()->fm_key[0] == 0) {
        set_reason(r, "auth");
        r->queued = true;
        strlcpy(r->detail, "no API key saved", sizeof(r->detail));
        return false;
    }
    if (!netlink_is_up()) {
        set_reason(r, "net");
        r->queued = true;
        return false;
    }
    if (!ensure_time()) {
        set_reason(r, "time");
        r->queued = true;
        return false;
    }
    return true;
}

/* A printer has a fixed number of slots. Counts the objects of the "filaments"
 * array of a printer answer, and says whether `roll` is already one of them. */
static int printer_load(const char *body, const char *roll, bool *has_roll)
{
    const char *a = strstr(body, "\"filaments\"");
    *has_roll = false;
    if (a == NULL) {
        return -1;
    }
    a = strchr(a, '[');
    if (a == NULL) {
        return -1;
    }
    int depth = 0, n = 0;
    bool in_str = false;
    for (const char *q = a; *q != 0; q++) {
        char c = *q;
        if (in_str) {
            if (c == '\\' && q[1] != 0) q++;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') {
            in_str = true;
            if (depth == 2 && strncmp(q + 1, roll, strlen(roll)) == 0) {
                *has_roll = true;
            }
        } else if (c == '[' || c == '{') {
            if (c == '{' && depth == 1) n++;
            depth++;
        } else if (c == ']' || c == '}') {
            depth--;
            if (depth == 0) {
                return n;               /* closed: the count is complete */
            }
        }
    }
    return -1;                          /* cut off: do not trust it */
}

/* Refuses a move into a printer whose slots are all taken: that is nearly
 * always a mistake somewhere, and Filametrics would simply accept it. Anything
 * unclear (no slot count, an answer that does not parse, a failed call) lets the
 * move through. Returns true when the move must not happen. */
static bool printer_full(const char *place, const char *roll, char *resp, fmc_result_t *r)
{
    http_t h;
    char path[72];
    snprintf(path, sizeof(path), "/api/locations/%s", place);
    http_do("GET", path, NULL, resp, GET_CAP, &h);
    if (h.status != 200) {
        return false;
    }
    const char *b = strstr(resp, "\r\n\r\n");
    const char *pr = b ? strstr(b, "\"printer\"") : NULL;
    if (pr == NULL) {
        return false;
    }
    const char *q = pr + strlen("\"printer\"");
    while (*q == ' ' || *q == ':') q++;
    if (*q != '{') {
        return false;                   /* null: an ordinary storage location */
    }
    const char *sl = strstr(q, "\"slots\"");
    int slots = 0;
    if (sl != NULL) {
        sl += strlen("\"slots\"");
        while (*sl == ' ' || *sl == ':') sl++;
        slots = atoi(sl);
    }
    char pid[FM_ID_LEN] = "";
    char name[sizeof(r->place)] = "";
    json_str(b, "name", name, sizeof(name));
    /* the printer's own id is the last "id" of the printer object */
    const char *e = strstr(q, "\"location_id\"");
    if (e != NULL) {
        json_str(e, "id", pid, sizeof(pid));
    }
    if (slots <= 0 || !is_uuid(pid)) {
        return false;                   /* no slot count entered: do not block */
    }
    snprintf(path, sizeof(path), "/api/printers/%s", pid);
    http_do("GET", path, NULL, resp, GET_CAP, &h);
    if (h.status != 200) {
        return false;
    }
    b = strstr(resp, "\r\n\r\n");
    bool has = false;
    int n = b ? printer_load(b, roll, &has) : -1;
    if (n < 0 || has || n < slots) {
        return false;
    }
    set_reason(r, "full");
    r->refused = true;
    strlcpy(r->place, name, sizeof(r->place));
    snprintf(r->detail, sizeof(r->detail), "printer full: %d of %d slots taken", n, slots);
    return true;
}

static void process(const job_t *j, fmc_result_t *r, int *retry_after_s)
{
    memset(r, 0, sizeof(*r));
    strlcpy(r->item, j->item, sizeof(r->item));
    *retry_after_s = 0;

    if (!precheck(r)) {
        return;
    }

    char *resp = malloc(GET_CAP);
    if (resp == NULL) {
        set_reason(r, "net");
        r->queued = true;
        return;
    }
    http_t h;
    char roll[FM_ID_LEN];
    strlcpy(roll, j->item, sizeof(roll));

    if (j->kind == 's') {
        char path[64];
        snprintf(path, sizeof(path), "/api/spools/%s", j->item);
        http_do("GET", path, NULL, resp, GET_CAP, &h);
        *retry_after_s = h.retry_after_s;
        if (h.status != 200) {
            classify(&h, resp, r);
            free(resp);
            return;
        }
        const char *body = strstr(resp, "\r\n\r\n");
        const char *f = body ? strstr(body, "\"filament\"") : NULL;
        roll[0] = 0;
        if (f != NULL) {
            const char *q = f + strlen("\"filament\"");
            while (*q == ' ' || *q == ':') q++;
            if (*q == '{') {
                json_str(q, "id", roll, sizeof(roll));
            }
        }
        if (!is_uuid(roll)) {
            set_reason(r, "empty");
            r->refused = true;
            strlcpy(r->detail, "no roll on this spool", sizeof(r->detail));
            free(resp);
            return;
        }
    }

    if (printer_full(j->place, roll, resp, r)) {
        free(resp);
        return;
    }

    if (!devcfg()->fm_live) {
        r->ok = true;
        r->dry = true;
        set_reason(r, "dry");
        free(resp);
        return;
    }

    char path[64], body[80];
    snprintf(path, sizeof(path), "/api/filaments/%s", roll);
    snprintf(body, sizeof(body), "{\"location_id\":\"%s\"}", j->place);
    http_do("PATCH", path, body, resp, PATCH_CAP, &h);
    *retry_after_s = h.retry_after_s;
    if (h.status == 200) {
        r->ok = true;
        set_reason(r, "moved");
        const char *b = strstr(resp, "\r\n\r\n");
        const char *loc = b ? strstr(b, "\"location\":") : NULL;
        if (loc != NULL) {
            json_str(loc, "name", r->place, sizeof(r->place));
        }
    } else {
        classify(&h, resp, r);
    }
    free(resp);
}

/* ------------------------------------------------------------------ */
/* what a .../qrcodes/<uuid> label points to, remembered per label */

#define QC_MAX 32

typedef struct {
    char    qr[FM_ID_LEN];
    uint8_t kind;               /* fm_kind_t */
    char    id[FM_ID_LEN];
} qc_t;

static qc_t s_qc[QC_MAX];
static int s_qc_n, s_qc_next;

static void qc_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t len = 0;
    if (nvs_get_blob(h, "qc", NULL, &len) == ESP_OK && len > 0 &&
        len % sizeof(qc_t) == 0 && len <= sizeof(s_qc) &&
        nvs_get_blob(h, "qc", s_qc, &len) == ESP_OK) {
        s_qc_n = (int)(len / sizeof(qc_t));
        s_qc_next = s_qc_n % QC_MAX;
    }
    nvs_close(h);
}

static void qc_save(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "qc", s_qc, sizeof(qc_t) * (size_t)s_qc_n);
        nvs_commit(h);
        nvs_close(h);
    }
}

static const qc_t *qc_find(const char *qr)
{
    for (int i = 0; i < s_qc_n; i++) {
        if (strcmp(s_qc[i].qr, qr) == 0) {
            return &s_qc[i];
        }
    }
    return NULL;
}

bool fmclient_resolve(const char *qr, fm_code_t *out, fmc_result_t *err)
{
    memset(err, 0, sizeof(*err));
    strlcpy(err->item, qr, sizeof(err->item));
    const qc_t *hit = qc_find(qr);
    if (hit != NULL) {
        out->kind = (fm_kind_t)hit->kind;
        strlcpy(out->id, hit->id, sizeof(out->id));
        return true;
    }
    if (!precheck(err)) {
        return false;
    }
    char *resp = malloc(2048);
    if (resp == NULL) {
        set_reason(err, "net");
        err->queued = true;
        return false;
    }
    char path[64];
    snprintf(path, sizeof(path), "/api/qr-codes/%s", qr);
    http_t h;
    http_do("GET", path, NULL, resp, 2048, &h);
    bool ok = false;
    if (h.status == 200) {
        const char *body = strstr(resp, "\r\n\r\n");
        char type[24] = "", did[FM_ID_LEN] = "";
        if (body != NULL && json_str(body, "data_type", type, sizeof(type)) &&
            json_str(body, "data_id", did, sizeof(did)) && is_uuid(did)) {
            fm_kind_t k = FM_KIND_NONE;       /* anything else counts as a wrong code */
            if (strcmp(type, "filaments") == 0) k = FM_KIND_FILAMENT;
            else if (strcmp(type, "spools") == 0) k = FM_KIND_SPOOL;
            else if (strcmp(type, "locations") == 0) k = FM_KIND_LOCATION;
            out->kind = k;
            strlcpy(out->id, did, sizeof(out->id));
            ok = true;
            if (k != FM_KIND_NONE) {
                qc_t *e = &s_qc[s_qc_next];
                memset(e, 0, sizeof(*e));
                strlcpy(e->qr, qr, sizeof(e->qr));
                e->kind = (uint8_t)k;
                strlcpy(e->id, did, sizeof(e->id));
                s_qc_next = (s_qc_next + 1) % QC_MAX;
                if (s_qc_n < QC_MAX) s_qc_n++;
                qc_save();
            }
        } else {
            set_reason(err, "refused");
            strlcpy(err->detail, "unexpected answer for this label", sizeof(err->detail));
        }
    } else {
        classify(&h, resp, err);
    }
    free(resp);
    return ok;
}

/* ------------------------------------------------------------------ */
/* worker */

static void kick(void);

static void timer_cb(void *arg)
{
    (void)arg;
    kick();
}

static int backoff_s(int tries)
{
    static const int steps[] = { 5, 15, 30, 60, 120, 300 };
    int i = tries - 1;
    if (i < 0) i = 0;
    if (i > 5) i = 5;
    return steps[i];
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        job_t j;
        xSemaphoreTake(s_mu, portMAX_DELAY);
        int64_t now = esp_timer_get_time();
        if (s_n == 0 || s_q[0].parked) {
            s_running = false;
            xSemaphoreGive(s_mu);
            break;
        }
        if (now < s_not_before_us) {
            esp_timer_stop(s_timer);
            esp_timer_start_once(s_timer, (uint64_t)(s_not_before_us - now));
            s_running = false;
            xSemaphoreGive(s_mu);
            break;
        }
        j = s_q[0];
        xSemaphoreGive(s_mu);

        fmc_result_t r;
        int ra = 0;
        process(&j, &r, &ra);

        bool notify = true;
        xSemaphoreTake(s_mu, portMAX_DELAY);
        if (s_n > 0 && strcmp(s_q[0].item, j.item) == 0 && strcmp(s_q[0].place, j.place) == 0) {
            if (r.ok || r.refused) {
                memmove(&s_q[0], &s_q[1], sizeof(job_t) * (size_t)(s_n - 1));
                s_n--;
                s_not_before_us = 0;
            } else {
                job_t *q = &s_q[0];
                notify = q->tries == 0;     /* say it once; the retries are silent */
                if (q->tries < 250) q->tries++;
                strlcpy(q->last, r.reason, sizeof(q->last));
                if (strcmp(r.reason, "auth") == 0 || strcmp(r.reason, "pro") == 0) {
                    q->parked = 1;          /* retrying cannot fix a key or a plan */
                    notify = true;
                } else {
                    int wait = strcmp(r.reason, "rate") == 0 && ra > 0 ? ra : backoff_s(q->tries);
                    s_not_before_us = esp_timer_get_time() + (int64_t)wait * 1000000;
                }
            }
            persist();
        }
        xSemaphoreGive(s_mu);
        if (notify && s_cb.on_result != NULL) {
            s_cb.on_result(&r);
        }
    }
    vTaskDelete(NULL);
}

static void kick(void)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (!s_running && s_n > 0 && !s_q[0].parked) {
        s_running = true;
        if (xTaskCreate(worker, "fmclient", STACK_BYTES, NULL, 4, NULL) != pdPASS) {
            s_running = false;
            ESP_LOGE(TAG, "no memory for the booking task, trying again in 30 s");
            esp_timer_stop(s_timer);
            esp_timer_start_once(s_timer, 30 * 1000000ULL);
        }
    }
    xSemaphoreGive(s_mu);
}

/* ------------------------------------------------------------------ */

void fmclient_init(const fmc_callbacks_t *cb)
{
    if (s_mu != NULL) {
        return;
    }
    s_mu = xSemaphoreCreateMutex();
    s_tls_mu = xSemaphoreCreateMutex();
    qc_load();
    if (cb != NULL) {
        s_cb = *cb;
    }
    const esp_timer_create_args_t ta = { .callback = timer_cb, .name = "fm_retry" };
    esp_timer_create(&ta, &s_timer);
    load();
    ESP_LOGI(TAG, "%d booking(s) waiting from before", s_n);
    /* Give WiFi a moment to come up before the first try. */
    s_not_before_us = esp_timer_get_time() + 10 * 1000000LL;
    if (s_n > 0) {
        esp_timer_start_once(s_timer, 10 * 1000000ULL);
    }
}

bool fmclient_book(fm_kind_t item_kind, const char *item_id, const char *place_id)
{
    if (s_mu == NULL) {
        return false;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (s_n >= Q_MAX) {
        xSemaphoreGive(s_mu);
        return false;
    }
    job_t *j = &s_q[s_n++];
    memset(j, 0, sizeof(*j));
    j->kind = item_kind == FM_KIND_SPOOL ? 's' : 'f';
    strlcpy(j->item, item_id, sizeof(j->item));
    strlcpy(j->place, place_id, sizeof(j->place));
    time_t now = time(NULL);
    j->created = now > 1700000000 ? (int64_t)now : 0;
    bool head_parked = s_q[0].parked;
    fmc_result_t r;
    memset(&r, 0, sizeof(r));
    if (head_parked) {
        r.queued = true;
        strlcpy(r.reason, s_q[0].last[0] ? s_q[0].last : "auth", sizeof(r.reason));
        strlcpy(r.item, item_id, sizeof(r.item));
    }
    persist();
    xSemaphoreGive(s_mu);
    if (head_parked && s_cb.on_result != NULL) {
        s_cb.on_result(&r);             /* it waits behind the parked one */
    }
    kick();
    return true;
}

int fmclient_queued(void)
{
    return s_n;
}

int fmclient_list(fmc_entry_t *out, int max)
{
    if (s_mu == NULL) {
        return 0;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    int n = s_n < max ? s_n : max;
    time_t now = time(NULL);
    for (int i = 0; i < n; i++) {
        out[i].kind = (char)s_q[i].kind;
        strlcpy(out[i].item, s_q[i].item, sizeof(out[i].item));
        strlcpy(out[i].place, s_q[i].place, sizeof(out[i].place));
        out[i].tries = s_q[i].tries;
        out[i].parked = s_q[i].parked != 0;
        strlcpy(out[i].last, s_q[i].last, sizeof(out[i].last));
        out[i].age_s = (s_q[i].created > 0 && now > 1700000000) ? (int64_t)now - s_q[i].created : -1;
    }
    xSemaphoreGive(s_mu);
    return n;
}

void fmclient_discard(int index)
{
    if (s_mu == NULL) {
        return;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (index < 0) {
        s_n = 0;
    } else if (index < s_n) {
        memmove(&s_q[index], &s_q[index + 1], sizeof(job_t) * (size_t)(s_n - index - 1));
        s_n--;
    }
    s_not_before_us = 0;
    persist();
    xSemaphoreGive(s_mu);
    kick();
}

void fmclient_retry_now(void)
{
    if (s_mu == NULL) {
        return;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    for (int i = 0; i < s_n; i++) {
        s_q[i].parked = 0;
    }
    s_not_before_us = 0;
    xSemaphoreGive(s_mu);
    kick();
}

bool fmclient_paused(void)
{
    if (s_mu == NULL) {
        return false;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    bool p = s_n > 0 && s_q[0].parked;
    xSemaphoreGive(s_mu);
    return p;
}
