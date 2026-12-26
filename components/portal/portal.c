#include "portal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "devcfg.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "apitest.h"
#include "fmclient.h"
#include "netlink.h"
#include "updater.h"
#include "sdkconfig.h"

static const char *TAG = "scanbridge.portal";

extern const char setup_html_start[] asm("_binary_setup_html_start");
extern const char setup_html_end[]   asm("_binary_setup_html_end");

#define AP_CHANNEL      1
#define AP_MAX_CONN     4
#define BODY_MAX        1024
#define SCAN_LIST_MAX   20
/* With WiFi configured the hotspot is a maintenance window, not a fixture. */
#define PORTAL_LIFETIME_US  (15LL * 60 * 1000 * 1000)

static portal_callbacks_t   s_cb;
static bool                 s_active;
static bool                 s_netif_made;
static httpd_handle_t       s_httpd;
static volatile bool        s_dns_run;
static esp_timer_handle_t   s_close_timer;
static esp_timer_handle_t   s_restart_timer;

/* ------------------------------------------------------------------ */
/* event log */

#define LOG_N      40
#define LOG_TEXT   160

typedef struct {
    int64_t us;
    uint8_t type;
    char    text[LOG_TEXT];
} ev_t;

static ev_t        s_log[LOG_N];
static uint32_t    s_log_count;     /* total ever written */
static portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;

void portal_event(int type, const char *fmt, ...)
{
    char buf[LOG_TEXT];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_log_mux);
    ev_t *e = &s_log[s_log_count % LOG_N];
    e->us = now;
    e->type = (uint8_t)type;
    memcpy(e->text, buf, sizeof(e->text));
    s_log_count++;
    portEXIT_CRITICAL(&s_log_mux);
}

/* ------------------------------------------------------------------ */
/* captive DNS: every name resolves to us, so a phone's "sign in to this
 * network" probe lands on the setup page. */

static void dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        s_dns_run = false;
        vTaskDelete(NULL);
        return;
    }
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    struct timeval tv = { .tv_sec = 1 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGW(TAG, "DNS bind failed; the page is still at http://192.168.4.1/");
        close(sock);
        s_dns_run = false;
        vTaskDelete(NULL);
        return;
    }

    static uint8_t buf[300];
    while (s_dns_run) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf) - 16, 0,
                         (struct sockaddr *)&from, &flen);
        if (n < 12) {
            continue;
        }
        /* Find the end of the question (one name + type + class). */
        int i = 12;
        while (i < n && buf[i] != 0) {
            i += buf[i] + 1;
        }
        int qend = i + 1 + 4;
        if (qend > n) {
            continue;
        }
        uint16_t qtype = (uint16_t)((buf[qend - 4] << 8) | buf[qend - 3]);

        buf[2] = 0x81; buf[3] = 0x80;       /* response, recursion available */
        buf[6] = 0; buf[7] = (qtype == 1) ? 1 : 0;   /* answers */
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        int len = qend;
        if (qtype == 1) {
            static const uint8_t ans[] = {
                0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1,
            };
            memcpy(buf + len, ans, sizeof(ans));
            len += sizeof(ans);
        }
        sendto(sock, buf, len, 0, (struct sockaddr *)&from, flen);
    }
    close(sock);
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* access control */

static bool ct_equal(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    unsigned char d = (unsigned char)(la ^ lb);
    for (size_t i = 0; i < la && i < lb; i++) {
        d |= (unsigned char)(a[i] ^ b[i]);
    }
    return d == 0;
}

static bool hdr_is(httpd_req_t *req, const char *name, char *out, size_t len)
{
    return httpd_req_get_hdr_value_str(req, name, out, len) == ESP_OK;
}

/*
 * Every handler starts here. Replies on its own when the request is refused.
 *
 *  - With a password set: HTTP Basic, any user name, that password.
 *  - POSTs must be JSON and, when the browser says where they came from, come
 *    from this very address. That is what stops another web page from
 *    changing the settings of a device that has no password: a cross-site
 *    form cannot send JSON, and a cross-site fetch() carries a foreign
 *    Origin.
 */
static bool allowed(httpd_req_t *req)
{
    const char *pw = devcfg()->ui_pass;
    if (pw[0] != 0) {
        char auth[160], dec[120];
        bool ok = false;
        if (hdr_is(req, "Authorization", auth, sizeof(auth)) &&
            strncmp(auth, "Basic ", 6) == 0) {
            size_t n = 0;
            if (mbedtls_base64_decode((unsigned char *)dec, sizeof(dec) - 1, &n,
                                      (const unsigned char *)auth + 6,
                                      strlen(auth + 6)) == 0) {
                dec[n] = 0;
                const char *colon = strchr(dec, ':');
                ok = colon != NULL && ct_equal(colon + 1, pw);
            }
        }
        if (!ok) {
            httpd_resp_set_status(req, "401 Unauthorized");
            httpd_resp_set_hdr(req, "WWW-Authenticate",
                               "Basic realm=\"scanbridge setup\"");
            httpd_resp_send(req, "Password required", HTTPD_RESP_USE_STRLEN);
            return false;
        }
    }
    if (req->method == HTTP_POST) {
        char v[96], host[64];
        bool json = hdr_is(req, "Content-Type", v, sizeof(v)) &&
                    strncmp(v, "application/json", 16) == 0;
        bool same = true;
        if (hdr_is(req, "Origin", v, sizeof(v))) {
            const char *h = strstr(v, "://");
            same = h != NULL && hdr_is(req, "Host", host, sizeof(host)) &&
                   strcmp(h + 3, host) == 0;
        }
        bool bin = hdr_is(req, "Content-Type", v, sizeof(v)) &&
                   strncmp(v, "application/octet-stream", 24) == 0 &&
                   strcmp(req->uri, "/api/update") == 0;
        if (!(json || bin) || !same) {
            httpd_resp_set_status(req, "403 Forbidden");
            httpd_resp_send(req, "Refused", HTTPD_RESP_USE_STRLEN);
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* HTTP */

static esp_err_t send_json(httpd_req_t *req, cJSON *o)
{
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (s == NULL) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(req, s, HTTPD_RESP_USE_STRLEN);
    free(s);
    return e;
}

static esp_err_t h_page(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, setup_html_start,
                           setup_html_end - setup_html_start);
}

static esp_err_t h_redirect(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    if (!allowed(req)) {
        return ESP_OK;
    }
    /* Anything unknown goes to the page: that is what makes a phone's
     * "sign in to this network" probe open it. */
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, "", 0);
}

static void own_id(char *out, size_t len)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out, len, "scanbridge-%02x%02x%02x", mac[3], mac[4], mac[5]);
}

static esp_err_t h_get_config(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    const devcfg_t *c = devcfg();
    char id[24];
    own_id(id, sizeof(id));
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "chip", CONFIG_IDF_TARGET);
    cJSON_AddStringToObject(o, "version", esp_app_get_description()->version);
    cJSON_AddStringToObject(o, "ssid", c->wifi_ssid);
    cJSON_AddBoolToObject(o, "wifi_pass_set", c->wifi_pass[0] != 0);
    cJSON_AddStringToObject(o, "uri", c->mqtt_uri);
    cJSON_AddStringToObject(o, "muser", c->mqtt_user);
    cJSON_AddBoolToObject(o, "mqtt_pass_set", c->mqtt_pass[0] != 0);
    cJSON_AddNumberToObject(o, "led", c->led_gpio);
    cJSON_AddBoolToObject(o, "rgb", c->led_rgb);
    cJSON_AddNumberToObject(o, "led2", c->led2_gpio);
    cJSON_AddNumberToObject(o, "led2_count", c->led2_count);
    {
        char idc[24], def[48];
        own_id(idc, sizeof(idc));
        snprintf(def, sizeof(def), "scanbridge/%s", idc);
        cJSON_AddStringToObject(o, "topic_default", def);
        cJSON_AddStringToObject(o, "topic", c->mqtt_topic[0] ? c->mqtt_topic : def);
    }
    cJSON_AddNumberToObject(o, "led_mode", c->led_mode);
    cJSON_AddNumberToObject(o, "led_bright", c->led_bright);
    cJSON_AddNumberToObject(o, "buzzer", c->buzzer_gpio);
    cJSON_AddNumberToObject(o, "lamp", c->lamp_gpio);
    cJSON_AddBoolToObject(o, "lamp_low", c->lamp_active_low);
    cJSON_AddBoolToObject(o, "ui_pass_set", c->ui_pass[0] != 0);
    cJSON_AddBoolToObject(o, "buzzer_on", c->buzzer_on);
    /* Filametrics mode. The key itself is never sent back, not even its end. */
    cJSON_AddNumberToObject(o, "fm_mode", c->fm_mode);
    cJSON_AddBoolToObject(o, "fm_key_set", c->fm_key[0] != 0);
    cJSON_AddBoolToObject(o, "fm_live", c->fm_live);
    cJSON_AddNumberToObject(o, "fm_window", c->fm_window);
    cJSON_AddNumberToObject(o, "fm_remind", c->fm_remind);
    cJSON_AddBoolToObject(o, "fm_replace", c->fm_replace);
    cJSON_AddBoolToObject(o, "fm_refill", c->fm_refill);
    {
        cJSON *snd = cJSON_AddArrayToObject(o, "snd");
        for (int i = 0; i < DEVCFG_SND; i++) {
            cJSON_AddItemToArray(snd, cJSON_CreateNumber(c->snd[i]));
        }
    }
    cJSON_AddStringToObject(o, "rtttl", c->rtttl);
    cJSON_AddNumberToObject(o, "buzzer_max", c->buzzer_max);
    cJSON_AddNumberToObject(o, "buzzer_freq", c->buzzer_freq);
    cJSON_AddNumberToObject(o, "buzzer_vol", c->buzzer_vol);
    return send_json(req, o);
}

/*
 * Network list.
 *
 * A scan makes the radio visit every channel, and while it is away the
 * hotspot is deaf: a phone talking to it stalls or drops the page. So the
 * list is taken once *before* the hotspot opens (nobody is connected yet) and
 * kept; the Scan button asks for a fresh one, which runs in the background in
 * short slices, and the page polls for the result instead of waiting on one
 * long request.
 */
#define NETS_MAX 20

typedef struct { char ssid[33]; int8_t rssi; } net_t;
static net_t         s_nets[NETS_MAX];
static int           s_nets_n;
static volatile bool s_scanning;
static bool          s_scan_handler;

static void collect_scan(void)
{
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n > 40) {
        n = 40;
    }
    wifi_ap_record_t *recs = calloc(n ? n : 1, sizeof(*recs));
    int count = 0;
    if (recs != NULL && esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK) {
        for (uint16_t i = 0; i < n && count < NETS_MAX; i++) {
            const char *ssid = (const char *)recs[i].ssid;
            if (ssid[0] == 0) {
                continue;
            }
            bool dup = false;
            for (int k = 0; k < count; k++) {
                if (strcmp(s_nets[k].ssid, ssid) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                strlcpy(s_nets[count].ssid, ssid, sizeof(s_nets[count].ssid));
                s_nets[count].rssi = recs[i].rssi;
                count++;
            }
        }
        s_nets_n = count;
    } else {
        esp_wifi_clear_ap_list();
    }
    free(recs);
}

static void on_scan_done(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id; (void)data;
    if (s_scanning) {
        collect_scan();
        s_scanning = false;
    }
}

static void start_async_scan(void)
{
    if (s_scanning) {
        return;
    }
    if (!s_scan_handler) {
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_SCAN_DONE,
                                   on_scan_done, NULL);
        s_scan_handler = true;
    }
    wifi_scan_config_t sc = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = { .active = { .min = 40, .max = 90 } },
    };
    s_scanning = true;
    if (esp_wifi_scan_start(&sc, false) != ESP_OK) {
        s_scanning = false;     /* busy (the join task is scanning) */
    }
}

static esp_err_t h_scan(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    char q[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        strstr(q, "rescan") != NULL) {
        start_async_scan();
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "busy", s_scanning);
    cJSON *arr = cJSON_AddArrayToObject(o, "nets");
    for (int i = 0; i < s_nets_n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "ssid", s_nets[i].ssid);
        cJSON_AddNumberToObject(e, "rssi", s_nets[i].rssi);
        cJSON_AddItemToArray(arr, e);
    }
    return send_json(req, o);
}

static cJSON *read_body(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > BODY_MAX) {
        return NULL;
    }
    char *buf = malloc(req->content_len + 1);
    if (buf == NULL) {
        return NULL;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) {
            free(buf);
            return NULL;
        }
        got += (size_t)r;
    }
    buf[got] = 0;
    cJSON *o = cJSON_Parse(buf);
    free(buf);
    return o;
}

static void restart_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static void restart_soon(void)
{
    /* Late enough for the reply to leave the radio. */
    esp_timer_start_once(s_restart_timer, 1500 * 1000);
}

static void take_str(const cJSON *o, const char *key, char *dst, size_t len)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (cJSON_IsString(v)) {
        strlcpy(dst, v->valuestring, len);
    }
}

static void take_int(const cJSON *o, const char *key, int *dst)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (cJSON_IsNumber(v)) {
        *dst = (int)v->valuedouble;
    }
}

static void take_bool(const cJSON *o, const char *key, bool *dst)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (cJSON_IsBool(v)) {
        *dst = cJSON_IsTrue(v);
    }
}

static esp_err_t h_post_config(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    cJSON *in = read_body(req);
    cJSON *out = cJSON_CreateObject();
    if (in == NULL) {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "error", "unreadable request");
        cJSON_Delete(in);
        return send_json(req, out);
    }

    /* Start from what is stored: a field the page did not send, such as a
     * password left empty, stays as it was. */
    devcfg_t c = *devcfg();
    take_str(in, "ssid", c.wifi_ssid, sizeof(c.wifi_ssid));
    {
        const cJSON *tv = cJSON_GetObjectItemCaseSensitive(in, "topic");
        if (cJSON_IsString(tv)) {
            char idc[24], def[48];
            own_id(idc, sizeof(idc));
            snprintf(def, sizeof(def), "scanbridge/%s", idc);
            /* The default is stored as empty, so it keeps following the id. */
            if (strlen(tv->valuestring) >= sizeof(c.mqtt_topic)) {
                cJSON_AddBoolToObject(out, "ok", false);
                cJSON_AddStringToObject(out, "error", "topic too long");
                cJSON_Delete(in);
                return send_json(req, out);
            }
            strlcpy(c.mqtt_topic, strcmp(tv->valuestring, def) == 0 ? "" : tv->valuestring,
                    sizeof(c.mqtt_topic));
        }
    }
    take_str(in, "wifi_pass", c.wifi_pass, sizeof(c.wifi_pass));
    take_str(in, "uri", c.mqtt_uri, sizeof(c.mqtt_uri));
    take_str(in, "muser", c.mqtt_user, sizeof(c.mqtt_user));
    take_str(in, "mqtt_pass", c.mqtt_pass, sizeof(c.mqtt_pass));
    take_int(in, "led", &c.led_gpio);
    take_int(in, "led2", &c.led2_gpio);
    take_int(in, "led2_count", &c.led2_count);
    take_int(in, "led_mode", &c.led_mode);
    take_int(in, "led_bright", &c.led_bright);
    take_int(in, "buzzer", &c.buzzer_gpio);
    take_int(in, "lamp", &c.lamp_gpio);
    take_bool(in, "rgb", &c.led_rgb);
    take_bool(in, "lamp_low", &c.lamp_active_low);
    take_bool(in, "buzzer_on", &c.buzzer_on);
    {
        const cJSON *snd = cJSON_GetObjectItemCaseSensitive(in, "snd");
        for (int i = 0; i < DEVCFG_SND && cJSON_IsArray(snd); i++) {
            const cJSON *e = cJSON_GetArrayItem(snd, i);
            if (cJSON_IsNumber(e)) {
                c.snd[i] = (int)e->valuedouble;
            }
        }
    }
    take_str(in, "rtttl", c.rtttl, sizeof(c.rtttl));
    take_int(in, "fm_mode", &c.fm_mode);
    take_int(in, "fm_window", &c.fm_window);
    take_int(in, "fm_remind", &c.fm_remind);
    take_bool(in, "fm_live", &c.fm_live);
    take_bool(in, "fm_replace", &c.fm_replace);
    take_bool(in, "fm_refill", &c.fm_refill);
    take_str(in, "fm_key", c.fm_key, sizeof(c.fm_key));   /* the page sends it only when typed */
    {
        bool clear = false;
        take_bool(in, "fm_key_clear", &clear);
        if (clear) {
            c.fm_key[0] = 0;
        }
    }
    take_int(in, "buzzer_max", &c.buzzer_max);
    take_int(in, "buzzer_freq", &c.buzzer_freq);
    take_int(in, "buzzer_vol", &c.buzzer_vol);
    take_str(in, "ui_pass", c.ui_pass, sizeof(c.ui_pass));
    {
        bool clear = false;
        take_bool(in, "ui_pass_clear", &clear);
        if (clear) {
            c.ui_pass[0] = 0;
        }
    }
    cJSON_Delete(in);

    /* The Filametrics key is only kept while the page has a password: anyone on
     * the network could otherwise replace or misuse the saved key. Removing the
     * password therefore needs the key removed in the same save. */
    if (c.fm_key[0] != 0 && c.ui_pass[0] == 0) {
        cJSON_AddBoolToObject(out, "ok", false);
        cJSON_AddStringToObject(out, "error",
            "set a page password (Settings) to keep a Filametrics key; to remove the password, remove the key first");
        return send_json(req, out);
    }

    if (devcfg_save(&c)) {
        cJSON_AddBoolToObject(out, "ok", true);
        esp_err_t e = send_json(req, out);
        restart_soon();
        return e;
    }
    cJSON_AddBoolToObject(out, "ok", false);
    cJSON_AddStringToObject(out, "error",
        "check the pins (each used once, -1 to 48), the MQTT topic (no spaces, + or #), the MQTT address "
        "(mqtt://host:1883), and the Filametrics key (no spaces) and times");
    return send_json(req, out);
}

static const char *ip_text(char *out, size_t len)
{
    out[0] = 0;
    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (n != NULL && esp_netif_get_ip_info(n, &ip) == ESP_OK && ip.ip.addr != 0) {
        snprintf(out, len, IPSTR, IP2STR(&ip.ip));
    }
    return out;
}

static esp_err_t h_status(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    portal_status_t st = { .scanner_seen_s = -1, .battery_pct = -1, .release_left_s = -1 };
    if (s_cb.status) {
        s_cb.status(&st);
    }
    cJSON *o = cJSON_CreateObject();
    char id[24], ip[20];
    own_id(id, sizeof(id));
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "chip", CONFIG_IDF_TARGET);
    cJSON_AddStringToObject(o, "version", esp_app_get_description()->version);
    cJSON_AddNumberToObject(o, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(o, "heap", (double)esp_get_free_heap_size());
    cJSON_AddBoolToObject(o, "hotspot", s_active);

    cJSON *w = cJSON_AddObjectToObject(o, "wifi");
    wifi_ap_record_t ap;
    bool up = netlink_is_up() && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    cJSON_AddBoolToObject(w, "up", up);
    cJSON_AddBoolToObject(w, "configured", devcfg()->wifi_ssid[0] != 0);
    if (up) {
        cJSON_AddStringToObject(w, "ssid", (const char *)ap.ssid);
        cJSON_AddNumberToObject(w, "rssi", ap.rssi);
        cJSON_AddNumberToObject(w, "channel", ap.primary);
        cJSON_AddStringToObject(w, "ip", ip_text(ip, sizeof(ip)));
    }
    uint32_t drops, roams;
    netlink_counters(&drops, &roams);
    cJSON_AddNumberToObject(w, "drops", drops);
    cJSON_AddNumberToObject(w, "roams", roams);

    cJSON_AddNumberToObject(o, "mode", st.fm_mode ? 1 : 0);
    {
        cJSON *fm = cJSON_AddObjectToObject(o, "fm");
        cJSON_AddBoolToObject(fm, "key_set", devcfg()->fm_key[0] != 0);
        cJSON_AddBoolToObject(fm, "live", devcfg()->fm_live);
        cJSON_AddNumberToObject(fm, "queued", st.fm_queued);
        cJSON_AddNumberToObject(fm, "wait_s", st.fm_wait_s);
        cJSON_AddBoolToObject(fm, "paused", st.fm_paused);
        cJSON_AddBoolToObject(fm, "need_pass", devcfg()->fm_key[0] != 0 && devcfg()->ui_pass[0] == 0);
    }
    cJSON *m = cJSON_AddObjectToObject(o, "mqtt");
    cJSON_AddBoolToObject(m, "configured", devcfg()->mqtt_uri[0] != 0);
    cJSON_AddBoolToObject(m, "up", st.mqtt_up);
    cJSON_AddNumberToObject(m, "queued", st.mqtt_queued);

    cJSON *c = cJSON_AddObjectToObject(o, "scanner");
    cJSON_AddNumberToObject(c, "state", st.scanner_state);
    cJSON_AddNumberToObject(c, "seen_s", st.scanner_seen_s);
    cJSON_AddNumberToObject(c, "battery", st.battery_pct);
    cJSON_AddNumberToObject(c, "rssi", st.rssi_dbm);
    cJSON_AddNumberToObject(c, "scans", st.scans);
    cJSON_AddNumberToObject(c, "release_left_s", st.release_left_s);
    return send_json(req, o);
}

static esp_err_t h_log(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    /* Copy out under the lock, build JSON outside it. */
    static ev_t snap[LOG_N];
    uint32_t count;
    portENTER_CRITICAL(&s_log_mux);
    memcpy(snap, s_log, sizeof(snap));
    count = s_log_count;
    portEXIT_CRITICAL(&s_log_mux);
    int64_t now = esp_timer_get_time();
    cJSON *arr = cJSON_CreateArray();
    uint32_t n = count < LOG_N ? count : LOG_N;
    for (uint32_t i = 0; i < n; i++) {        /* newest first */
        const ev_t *e = &snap[(count - 1 - i) % LOG_N];
        cJSON *j = cJSON_CreateObject();
        cJSON_AddNumberToObject(j, "age_s", (double)((now - e->us) / 1000000));
        cJSON_AddNumberToObject(j, "type", e->type);
        cJSON_AddStringToObject(j, "text", e->text);
        cJSON_AddItemToArray(arr, j);
    }
    return send_json(req, arr);
}

static esp_err_t h_scanner_get(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(o, "items");
    bool can = false;
    for (int i = 0; s_cb.scanner_get != NULL; i++) {
        const char *name = NULL;
        char val[4];
        int st = 0;
        if (!s_cb.scanner_get(i, &name, val, sizeof(val), &st)) {
            break;
        }
        can = true;
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "slot", name);
        cJSON_AddStringToObject(it, "value", val);
        cJSON_AddNumberToObject(it, "state", st);
        cJSON_AddItemToArray(items, it);
    }
    cJSON_AddBoolToObject(o, "can", can);
    return send_json(req, o);
}

static esp_err_t h_scanner_post(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    cJSON *in = read_body(req);
    cJSON *o = cJSON_CreateObject();
    int r = -1;
    if (in != NULL && s_cb.scanner_set != NULL) {
        const cJSON *sl = cJSON_GetObjectItemCaseSensitive(in, "slot");
        const cJSON *va = cJSON_GetObjectItemCaseSensitive(in, "value");
        if (cJSON_IsString(sl) && cJSON_IsString(va)) {
            r = s_cb.scanner_set(sl->valuestring, va->valuestring);
        }
    }
    cJSON_Delete(in);
    cJSON_AddBoolToObject(o, "ok", r >= 0);
    cJSON_AddNumberToObject(o, "state", r);   /* 0 sent, 1 waits for the scanner */
    return send_json(req, o);
}

static esp_err_t h_release(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    cJSON *in = read_body(req);
    int minutes = -1;
    if (in != NULL) {
        take_int(in, "minutes", &minutes);
    }
    cJSON_Delete(in);
    bool ok = (minutes == 999 || (minutes >= 0 && minutes <= 240)) && s_cb.scanner_release != NULL;
    if (ok) {
        s_cb.scanner_release(minutes);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", ok);
    return send_json(req, o);
}

/* ------------------------------------------------------------------ */
/* phone-app handover: its own key instead of the page password         */

static int64_t s_ho_lock_until_us;
static int     s_ho_fails;

static const char *const HO_STATE[] = { "connected", "connecting", "releasing", "released" };
static const char *const HO_BY[] = { "none", "app", "button", "barcode" };

static esp_err_t ho_reply(httpd_req_t *req, const char *status, bool ok, const char *err,
                          const portal_handover_t *h)
{
    if (strcmp(status, "200 OK") != 0) {
        httpd_resp_set_status(req, status);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", ok);
    if (err != NULL) {
        cJSON_AddStringToObject(o, "error", err);
    }
    cJSON_AddNumberToObject(o, "v", 1);
    if (h != NULL) {
        char id[24];
        own_id(id, sizeof(id));
        cJSON_AddStringToObject(o, "id", id);
        cJSON_AddStringToObject(o, "state", HO_STATE[h->state]);
        cJSON_AddStringToObject(o, "by", HO_BY[h->by]);
        cJSON_AddNumberToObject(o, "lease_left_s", h->lease_left_s);
        cJSON_AddNumberToObject(o, "battery", h->battery);
        cJSON_AddNumberToObject(o, "boot", (double)h->boot);
    }
    return send_json(req, o);
}

static bool ho_key_ok(httpd_req_t *req)
{
    char auth[96];
    const char *key = devcfg()->handover_key;
    bool ok = false;
    if (key[0] != 0 && hdr_is(req, "Authorization", auth, sizeof(auth)) &&
        strncmp(auth, "Bearer ", 7) == 0) {
        ok = ct_equal(auth + 7, key);
    }
    if (ok) {
        s_ho_fails = 0;
    } else if (++s_ho_fails >= 10) {
        s_ho_lock_until_us = esp_timer_get_time() + 60 * 1000000LL;
        s_ho_fails = 0;
    }
    return ok;
}

static esp_err_t h_handover(httpd_req_t *req)
{
    if (s_ho_lock_until_us > esp_timer_get_time()) {
        return ho_reply(req, "429 Too Many Requests", false, "too_many_attempts", NULL);
    }
    if (!ho_key_ok(req)) {
        return ho_reply(req, "401 Unauthorized", false, "bad_key", NULL);
    }
    if (s_cb.handover == NULL) {
        return ho_reply(req, "400 Bad Request", false, "bad_request", NULL);
    }
    int act = HO_STATUS;
    char client[25] = "";
    bool lease = false;
    if (req->method == HTTP_POST) {
        char v[40];
        cJSON *in = hdr_is(req, "Content-Type", v, sizeof(v)) &&
                    strncmp(v, "application/json", 16) == 0 ? read_body(req) : NULL;
        const cJSON *a = in ? cJSON_GetObjectItemCaseSensitive(in, "action") : NULL;
        if (!cJSON_IsString(a)) {
            cJSON_Delete(in);
            return ho_reply(req, "400 Bad Request", false, "bad_request", NULL);
        }
        if (strcmp(a->valuestring, "release") == 0) act = HO_RELEASE;
        else if (strcmp(a->valuestring, "keepalive") == 0) act = HO_KEEPALIVE;
        else if (strcmp(a->valuestring, "take") == 0) act = HO_TAKE;
        else {
            cJSON_Delete(in);
            return ho_reply(req, "400 Bad Request", false, "bad_request", NULL);
        }
        take_str(in, "client", client, sizeof(client));
        take_bool(in, "lease", &lease);
        cJSON_Delete(in);
        for (const char *c = client; *c; c++) {
            if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') ||
                  (*c >= 'A' && *c <= 'Z') || *c == '-' || *c == '_')) {
                return ho_reply(req, "400 Bad Request", false, "bad_request", NULL);
            }
        }
        if (act == HO_KEEPALIVE && client[0] == 0) {
            return ho_reply(req, "400 Bad Request", false, "bad_request", NULL);
        }
        if (lease && client[0] == 0) {
            return ho_reply(req, "400 Bad Request", false, "bad_request", NULL);
        }
    }
    portal_handover_t h = { 0 };
    int r = s_cb.handover(act, client, lease, &h);
    if (act == HO_RELEASE) {
        /* Answer once the link is really down, but never later than 1.5 s:
         * "releasing" tells the app it is not quite free yet. */
        for (int i = 0; i < 15 && h.state == HO_RELEASING; i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
            s_cb.handover(HO_STATUS, client, false, &h);
        }
    }
    if (r == 409) {
        return ho_reply(req, "409 Conflict", false, "no_lease", &h);
    }
    return ho_reply(req, "200 OK", true, NULL, &h);
}

/* Setup page: the pairing text for the QR code, and a new key. */
static esp_err_t h_ho_pair(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    char id[24], ip[20];
    own_id(id, sizeof(id));
    cJSON *o = cJSON_CreateObject();
    char host[40];
    snprintf(host, sizeof(host), "%s", id);
    char uri[200];
    snprintf(uri, sizeof(uri), "scanbridge://pair?v=1&id=%s&host=%s&ip=%s&port=80&key=%s",
             id, host, ip_text(ip, sizeof(ip)), devcfg()->handover_key);
    cJSON_AddStringToObject(o, "uri", uri);
    return send_json(req, o);
}

static esp_err_t h_ho_newkey(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    devcfg_handover_key(true);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    return send_json(req, o);
}

static esp_err_t h_test(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    cJSON *in = read_body(req);
    if (in != NULL) {
        const cJSON *w = cJSON_GetObjectItemCaseSensitive(in, "what");
        const cJSON *col = cJSON_GetObjectItemCaseSensitive(in, "color");
        if (cJSON_IsString(w) && strcmp(w->valuestring, "beep") == 0 &&
            s_cb.test_beep) {
            int snd = 1, freq = 1000, vol = 100, mx = 16;
            char rt[sizeof(((devcfg_t *)0)->rtttl)] = "";
            take_int(in, "sound", &snd);
            take_int(in, "freq", &freq);
            take_int(in, "vol", &vol);
            take_int(in, "max", &mx);
            take_str(in, "rtttl", rt, sizeof(rt));
            if (snd >= -1 && snd <= 10 && freq >= 200 && freq <= 8000 &&
                vol >= 1 && vol <= 100 && mx >= 5 && mx <= 50) {
                s_cb.test_beep(snd, freq, vol, mx, rt);
            }
        } else if (cJSON_IsString(w) && strcmp(w->valuestring, "led") == 0 &&
                   cJSON_IsString(col) && s_cb.test_led) {
            const char *n = col->valuestring;
            if (strcmp(n, "red") == 0) {
                s_cb.test_led(80, 0, 0, 0);
            } else if (strcmp(n, "green") == 0) {
                s_cb.test_led(0, 80, 0, 0);
            } else if (strcmp(n, "white") == 0) {
                int br = 100;
                take_int(in, "bright", &br);
                if (br >= 5 && br <= 100) {
                    s_cb.test_led(80, 80, 80, br);
                }
            } else {
                s_cb.test_led(0, 0, 80, 0);
            }
        }
        cJSON_Delete(in);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    return send_json(req, o);
}

/* Firmware pushed from the browser. The page downloads the image from the
 * project's GitHub Pages and posts it here, so the bridge needs no TLS. Same
 * password and same-origin rules as everything else; the updater refuses
 * anything that is not scanbridge firmware for this chip. */
static esp_err_t h_update(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    const char *why = updater_upload_begin(req->content_len);
    const bool began = why == NULL;
    uint8_t *buf = why ? NULL : malloc(4096);
    if (!why && buf == NULL) {
        updater_upload_abort();
        why = "out of memory";
    }
    size_t left = req->content_len;
    while (why == NULL && left > 0) {
        size_t n = 0;
        size_t want = left < 4096 ? left : 4096;
        while (n < want && n < 4096) {      /* fill the chunk: the first one carries the header */
            int r = httpd_req_recv(req, (char *)buf + n, want - n);
            if (r == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            if (r <= 0) {
                why = "connection lost";
                break;
            }
            n += (size_t)r;
        }
        if (why == NULL) {
            why = updater_upload_write(buf, n);
            left -= n;
        }
    }
    free(buf);
    if (why == NULL) {
        why = updater_upload_finish();
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", why == NULL);
    if (why != NULL) {
        if (began) {
            updater_upload_abort();
        }
        cJSON_AddStringToObject(o, "error", why);
        httpd_resp_set_status(req, "400 Bad Request");
        return send_json(req, o);
    }
    esp_err_t e = send_json(req, o);
    vTaskDelay(pdMS_TO_TICKS(800));   /* let the reply leave before the reboot */
    updater_upload_done(true, "uploaded from the setup page");   /* drains, then reboots */
    return e;
}

static esp_err_t h_reset(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    devcfg_erase();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", true);
    esp_err_t e = send_json(req, o);
    restart_soon();
    return e;
}

static esp_err_t h_apitest_post(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    char key[160] = "";
    char host[64] = "";
    int runs = 2;
    cJSON *in = read_body(req);
    if (in != NULL) {
        take_str(in, "key", key, sizeof(key));
        take_str(in, "host", host, sizeof(host));
        for (char *c = host; *c != 0; c++) {
            if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') ||
                  (*c >= '0' && *c <= '9') || *c == '.' || *c == '-')) {
                host[0] = 0;
                break;
            }
        }
        take_int(in, "runs", &runs);
        cJSON_Delete(in);
    }
    bool ok = apitest_start(key, host, runs);
    memset(key, 0, sizeof(key));
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", ok);
    return send_json(req, o);
}

static esp_err_t h_apitest_get(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    char *txt = NULL;
    int st = apitest_result(&txt);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "state", st);
    if (txt != NULL) {
        cJSON *r = cJSON_Parse(txt);
        free(txt);
        if (r != NULL) {
            cJSON_AddItemToObject(o, "result", r);
        }
    }
    return send_json(req, o);
}

static esp_err_t h_fm_get(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    fmc_entry_t e[8];
    int n = fmclient_list(e, 8);
    cJSON *o = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(o, "queue");
    for (int i = 0; i < n; i++) {
        cJSON *x = cJSON_CreateObject();
        char k[2] = { e[i].kind, 0 };
        cJSON_AddStringToObject(x, "kind", k);
        cJSON_AddStringToObject(x, "item", e[i].item);
        cJSON_AddStringToObject(x, "place", e[i].place);
        cJSON_AddNumberToObject(x, "tries", e[i].tries);
        cJSON_AddBoolToObject(x, "parked", e[i].parked);
        cJSON_AddStringToObject(x, "last", e[i].last);
        cJSON_AddNumberToObject(x, "age_s", (double)e[i].age_s);
        cJSON_AddItemToArray(a, x);
    }
    return send_json(req, o);
}

static esp_err_t h_fm_post(httpd_req_t *req)
{
    if (!allowed(req)) {
        return ESP_OK;
    }
    cJSON *in = read_body(req);
    char cmd[16] = "";
    int idx = -1;
    if (in != NULL) {
        take_str(in, "cmd", cmd, sizeof(cmd));
        take_int(in, "index", &idx);
        cJSON_Delete(in);
    }
    bool ok = true;
    if (strcmp(cmd, "retry") == 0) {
        fmclient_retry_now();
    } else if (strcmp(cmd, "discard") == 0) {
        fmclient_discard(idx);
    } else {
        ok = false;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", ok);
    return send_json(req, o);
}

static void register_uri(const char *uri, httpd_method_t m,
                         esp_err_t (*fn)(httpd_req_t *))
{
    httpd_uri_t u = { .uri = uri, .method = m, .handler = fn };
    httpd_register_uri_handler(s_httpd, &u);
}

/* ------------------------------------------------------------------ */

static void close_portal(void *arg)
{
    (void)arg;
    if (!s_active || strlen(devcfg()->wifi_ssid) == 0) {
        return;     /* nothing else to fall back to: stay open */
    }
    ESP_LOGI(TAG, "setup window over, closing the hotspot");
    s_dns_run = false;
    /* The page stays: it is also served on the home network. */
    esp_wifi_set_mode(WIFI_MODE_STA);
#if !CONFIG_NETLINK_PS_NONE
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
#endif
    s_active = false;
}

bool portal_active(void)
{
    return s_active;
}

void portal_init(const portal_callbacks_t *cb)
{
    if (s_httpd != NULL) {
        return;
    }
    if (cb != NULL) {
        s_cb = *cb;
    }
    const esp_timer_create_args_t ra = { .callback = restart_cb, .name = "portal_rst" };
    const esp_timer_create_args_t ca = { .callback = close_portal, .name = "portal_close" };
    esp_timer_create(&ra, &s_restart_timer);
    esp_timer_create(&ca, &s_close_timer);

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.stack_size = 6144;
    hc.max_uri_handlers = 28;
    hc.lru_purge_enable = true;
    if (httpd_start(&s_httpd, &hc) != ESP_OK) {
        ESP_LOGE(TAG, "http server failed to start");
        s_httpd = NULL;
        return;
    }
    register_uri("/", HTTP_GET, h_page);
    register_uri("/api/config", HTTP_GET, h_get_config);
    register_uri("/api/status", HTTP_GET, h_status);
    register_uri("/api/log", HTTP_GET, h_log);
    register_uri("/api/scan", HTTP_GET, h_scan);
    register_uri("/api/config", HTTP_POST, h_post_config);
    register_uri("/api/test", HTTP_POST, h_test);
    register_uri("/api/scanner", HTTP_GET, h_scanner_get);
    register_uri("/api/scanner", HTTP_POST, h_scanner_post);
    register_uri("/api/release", HTTP_POST, h_release);
    register_uri("/api/handover", HTTP_GET, h_handover);
    register_uri("/api/handover", HTTP_POST, h_handover);
    register_uri("/api/handover/pair", HTTP_GET, h_ho_pair);
    register_uri("/api/handover/newkey", HTTP_POST, h_ho_newkey);
    register_uri("/api/update", HTTP_POST, h_update);
    register_uri("/api/reset", HTTP_POST, h_reset);
    register_uri("/api/fm", HTTP_GET, h_fm_get);
    register_uri("/api/fm", HTTP_POST, h_fm_post);
    register_uri("/api/apitest", HTTP_POST, h_apitest_post);
    register_uri("/api/apitest", HTTP_GET, h_apitest_get);
    httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, h_redirect);
    ESP_LOGI(TAG, "setup page served on port 80%s",
             devcfg()->ui_pass[0] ? " (password protected)" : "");
}

void portal_start(void)
{
    if (s_active || s_httpd == NULL) {
        return;
    }

    /* Nobody can be connected yet, so a full blocking scan costs nothing. */
    {
        wifi_scan_config_t sc = {
            .scan_type = WIFI_SCAN_TYPE_ACTIVE,
            .scan_time = { .active = { .min = 100, .max = 200 } },
        };
        if (esp_wifi_scan_start(&sc, true) == ESP_OK) {
            collect_scan();
        }
    }

    if (!s_netif_made) {
        esp_netif_create_default_wifi_ap();
        s_netif_made = true;
    }

    char id[24];
    own_id(id, sizeof(id));
    wifi_config_t ap = { 0 };
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "%s-setup", id);
    ap.ap.ssid_len = (uint8_t)strlen((char *)ap.ap.ssid);
    ap.ap.channel = AP_CHANNEL;
    ap.ap.max_connection = AP_MAX_CONN;
    ap.ap.authmode = WIFI_AUTH_OPEN;

    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK) {
        ESP_LOGE(TAG, "could not start the hotspot");
        return;
    }
    /* A sleeping radio makes the page crawl and drops the first DNS query. */
    esp_wifi_set_ps(WIFI_PS_NONE);

    s_dns_run = true;
    xTaskCreate(dns_task, "portal_dns", 3072, NULL, 3, NULL);

    s_active = true;
    esp_timer_start_once(s_close_timer, PORTAL_LIFETIME_US);
    ESP_LOGW(TAG, "hotspot open: join WiFi \"%s\", then browse to "
                  "http://192.168.4.1/", ap.ap.ssid);
}
