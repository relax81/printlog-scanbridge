#include "devcfg.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "scanbridge.cfg";

#define NS "sb_cfg"

static devcfg_t s_cfg;

void devcfg_defaults(devcfg_t *c)
{
    memset(c, 0, sizeof(*c));
    strlcpy(c->wifi_ssid, CONFIG_NETLINK_SSID, sizeof(c->wifi_ssid));
    strlcpy(c->wifi_pass, CONFIG_NETLINK_PASS, sizeof(c->wifi_pass));
    strlcpy(c->mqtt_uri, CONFIG_UPLINK_URI, sizeof(c->mqtt_uri));
    c->led_gpio = CONFIG_SCANBRIDGE_LED_GPIO;
#if CONFIG_SCANBRIDGE_LED_ORDER_RGB
    c->led_rgb = true;
#endif
    c->led2_gpio = -1;
    c->led2_count = 1;
    c->buzzer_on = true;
    /* ready: happy, scanner: off, error: triple, undelivered: triple,
     * net lost: sad, net back: off */
    c->snd[0] = 5; c->snd[1] = 0; c->snd[2] = 3; c->snd[3] = 3; c->snd[4] = 6; c->snd[5] = 0;
    /* Filametrics mode: roll seen: off (the scanner confirms), reminder:
     * short, booked: happy, wrong order: triple, wrong code: triple,
     * window over: sad, queued: double, API refused: triple */
    c->snd[6] = 0; c->snd[7] = 1; c->snd[8] = 5; c->snd[9] = 3;
    c->snd[10] = 3; c->snd[11] = 6; c->snd[12] = 2; c->snd[13] = 3;
    c->fm_window = 30;
    c->fm_replace = true;
    c->fm_refill = true;
    c->snd[14] = 7;     /* empty spool read: chime, so it is heard apart from the rest */
    c->buzzer_max = 16;
    c->buzzer_freq = 1000;
    c->buzzer_vol = 100;
    c->led_mode = 1;
    c->led_bright = 100;
    c->buzzer_gpio = CONFIG_SCANBRIDGE_BUZZER_GPIO;
#if CONFIG_SCANBRIDGE_WIFI_LAMP
    c->lamp_gpio = CONFIG_SCANBRIDGE_WIFI_LAMP_GPIO;
#else
    c->lamp_gpio = -1;
#endif
#if CONFIG_SCANBRIDGE_WIFI_LAMP_ACTIVE_LOW
    c->lamp_active_low = true;
#endif
}

static void get_str(nvs_handle_t h, const char *key, char *dst, size_t len)
{
    size_t n = len;
    char tmp[130];
    if (len > sizeof(tmp)) {
        return;
    }
    n = len;
    if (nvs_get_str(h, key, tmp, &n) == ESP_OK) {
        strlcpy(dst, tmp, len);
    }
}

static void get_int(nvs_handle_t h, const char *key, int *dst)
{
    int32_t v;
    if (nvs_get_i32(h, key, &v) == ESP_OK) {
        *dst = (int)v;
    }
}

void devcfg_load(void)
{
    devcfg_defaults(&s_cfg);

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;     /* never configured: the defaults stand */
    }
    int v;
    get_str(h, "ssid", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid));
    get_str(h, "wpass", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
    get_str(h, "uri", s_cfg.mqtt_uri, sizeof(s_cfg.mqtt_uri));
    get_str(h, "muser", s_cfg.mqtt_user, sizeof(s_cfg.mqtt_user));
    get_str(h, "mtopic", s_cfg.mqtt_topic, sizeof(s_cfg.mqtt_topic));
    get_str(h, "mpass", s_cfg.mqtt_pass, sizeof(s_cfg.mqtt_pass));
    get_str(h, "uipass", s_cfg.ui_pass, sizeof(s_cfg.ui_pass));
    get_str(h, "hokey", s_cfg.handover_key, sizeof(s_cfg.handover_key));
    get_int(h, "led", &s_cfg.led_gpio);
    get_int(h, "bmax", &s_cfg.buzzer_max);
    if (s_cfg.buzzer_max < 5 || s_cfg.buzzer_max > 50) s_cfg.buzzer_max = 16;
    {
        /* Older firmware: one pattern for errors, one switch for undelivered. */
        int32_t pat;
        if (nvs_get_i32(h, "bpat", &pat) == ESP_OK && pat >= 0 && pat <= 3) {
            s_cfg.snd[2] = (int)pat + 1;
            s_cfg.snd[3] = (int)pat + 1;
        }
        int32_t und;
        if (nvs_get_i32(h, "bund", &und) == ESP_OK && und == 0) {
            s_cfg.snd[3] = 0;
        }
        for (int i = 0; i < DEVCFG_SND; i++) {
            char key[8];
            snprintf(key, sizeof(key), "snd%d", i);
            get_int(h, key, &s_cfg.snd[i]);
            if (s_cfg.snd[i] < 0 || s_cfg.snd[i] > 10) s_cfg.snd[i] = 0;
        }
        get_str(h, "rtttl", s_cfg.rtttl, sizeof(s_cfg.rtttl));
    }
    get_int(h, "bfreq", &s_cfg.buzzer_freq);
    {
        int32_t pv, ov;
        if (nvs_get_i32(h, "bvp", &pv) == ESP_OK) {
            s_cfg.buzzer_vol = (int)pv;
        } else if (nvs_get_i32(h, "bvol", &ov) == ESP_OK) {
            /* Older firmware stored three levels; carry them over. */
            s_cfg.buzzer_vol = ov <= 0 ? 20 : (ov == 1 ? 50 : 100);
        }
        if (s_cfg.buzzer_vol < 1 || s_cfg.buzzer_vol > 100) {
            s_cfg.buzzer_vol = 100;
        }
    }
    v = s_cfg.buzzer_on; get_int(h, "bon", &v); s_cfg.buzzer_on = v != 0;
    get_int(h, "led2", &s_cfg.led2_gpio);
    get_int(h, "led2n", &s_cfg.led2_count);
    if (s_cfg.led2_count < 1 || s_cfg.led2_count > 60) s_cfg.led2_count = 1;
    get_int(h, "ledm", &s_cfg.led_mode);
    get_int(h, "ledb", &s_cfg.led_bright);
    if (s_cfg.led_mode < 0 || s_cfg.led_mode > 2) s_cfg.led_mode = 1;
    if (s_cfg.led_bright < 5 || s_cfg.led_bright > 100) s_cfg.led_bright = 100;
    get_int(h, "buzzer", &s_cfg.buzzer_gpio);
    get_int(h, "lamp", &s_cfg.lamp_gpio);
    get_str(h, "fmkey", s_cfg.fm_key, sizeof(s_cfg.fm_key));
    get_int(h, "fmmode", &s_cfg.fm_mode);
    get_int(h, "fmwin", &s_cfg.fm_window);
    get_int(h, "fmrem", &s_cfg.fm_remind);
    v = s_cfg.fm_live;        get_int(h, "fmlive", &v); s_cfg.fm_live = v != 0;
    v = s_cfg.fm_replace;     get_int(h, "fmrepl", &v); s_cfg.fm_replace = v != 0;
    v = s_cfg.fm_refill;      get_int(h, "fmrefill", &v); s_cfg.fm_refill = v != 0;
    if (s_cfg.fm_mode < 0 || s_cfg.fm_mode > 1) s_cfg.fm_mode = 0;
    if (s_cfg.fm_window < 5 || s_cfg.fm_window > 300) s_cfg.fm_window = 30;
    if (s_cfg.fm_remind < 0 || s_cfg.fm_remind > 120) s_cfg.fm_remind = 0;
    v = s_cfg.led_rgb;        get_int(h, "rgb", &v);  s_cfg.led_rgb = v != 0;
    v = s_cfg.lamp_active_low; get_int(h, "lamplow", &v); s_cfg.lamp_active_low = v != 0;
    nvs_close(h);
    ESP_LOGI(TAG, "settings loaded (led=%d led2=%d buzzer=%d lamp=%d)",
             s_cfg.led_gpio, s_cfg.led2_gpio, s_cfg.buzzer_gpio,
             s_cfg.lamp_gpio);
}

const devcfg_t *devcfg(void)
{
    return &s_cfg;
}

static bool pin_ok(int p)
{
    return p >= -1 && p <= 48;
}

static bool save_snd(nvs_handle_t h, const devcfg_t *c)
{
    for (int i = 0; i < DEVCFG_SND; i++) {
        char key[8];
        snprintf(key, sizeof(key), "snd%d", i);
        if (nvs_set_i32(h, key, c->snd[i]) != ESP_OK) {
            return false;
        }
    }
    return true;
}

bool devcfg_save(const devcfg_t *c)
{
    if (!pin_ok(c->led_gpio) || !pin_ok(c->led2_gpio) ||
        !pin_ok(c->buzzer_gpio) || !pin_ok(c->lamp_gpio)) {
        return false;
    }
    /* Two parts on one pin is never what anyone meant. */
    int pins[4] = { c->led_gpio, c->led2_gpio, c->buzzer_gpio, c->lamp_gpio };
    for (int i = 0; i < 4; i++) {
        for (int j = i + 1; j < 4; j++) {
            if (pins[i] >= 0 && pins[i] == pins[j]) {
                return false;
            }
        }
    }
    for (int i = 0; i < DEVCFG_SND; i++) {
        if (c->snd[i] < 0 || c->snd[i] > 10) {
            return false;
        }
    }
    if (c->fm_mode < 0 || c->fm_mode > 1 || c->fm_window < 5 || c->fm_window > 300 ||
        c->fm_remind < 0 || c->fm_remind > 120) {
        return false;
    }
    for (const char *k = c->fm_key; *k != 0; k++) {
        if ((unsigned char)*k <= ' ' || (unsigned char)*k > '~' || *k == '"' || *k == '\\') {
            return false;
        }
    }
    if (c->led2_count < 1 || c->led2_count > 60) {
        return false;
    }
    if (c->buzzer_max < 5 || c->buzzer_max > 50 || strlen(c->rtttl) > 100) {
        return false;
    }
    if (c->buzzer_vol < 1 ||
        c->buzzer_vol > 100 || c->led_mode < 0 || c->led_mode > 2 ||
        c->led_bright < 5 || c->led_bright > 100 || c->buzzer_freq < 200 || c->buzzer_freq > 8000) {
        return false;
    }
    /* Base topic: no wildcards, no empty levels, no spaces. */
    const char *t = c->mqtt_topic;
    size_t tl = strlen(t);
    if (tl > 0) {
        if (t[0] == '/' || t[tl - 1] == '/' || strstr(t, "//") != NULL) {
            return false;
        }
        for (size_t i = 0; i < tl; i++) {
            if ((unsigned char)t[i] <= ' ' || (unsigned char)t[i] > '~' ||
                t[i] == '+' || t[i] == '#' || t[i] == '$') {
                return false;
            }
        }
    }
    if (strlen(c->mqtt_uri) > 0 && strstr(c->mqtt_uri, "://") == NULL) {
        return false;
    }

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    bool ok =
        nvs_set_str(h, "ssid", c->wifi_ssid) == ESP_OK &&
        nvs_set_str(h, "wpass", c->wifi_pass) == ESP_OK &&
        nvs_set_str(h, "uri", c->mqtt_uri) == ESP_OK &&
        nvs_set_str(h, "muser", c->mqtt_user) == ESP_OK &&
        nvs_set_str(h, "mtopic", c->mqtt_topic) == ESP_OK &&
        nvs_set_str(h, "mpass", c->mqtt_pass) == ESP_OK &&
        nvs_set_str(h, "uipass", c->ui_pass) == ESP_OK &&
        nvs_set_str(h, "hokey", c->handover_key) == ESP_OK &&
        nvs_set_i32(h, "led", c->led_gpio) == ESP_OK &&
        nvs_set_i32(h, "bmax", c->buzzer_max) == ESP_OK &&
        nvs_set_str(h, "rtttl", c->rtttl) == ESP_OK &&
        save_snd(h, c) &&
        nvs_set_i32(h, "bfreq", c->buzzer_freq) == ESP_OK &&
        nvs_set_i32(h, "bvp", c->buzzer_vol) == ESP_OK &&
        nvs_set_i32(h, "bon", c->buzzer_on) == ESP_OK &&
        nvs_set_i32(h, "led2", c->led2_gpio) == ESP_OK &&
        nvs_set_i32(h, "led2n", c->led2_count) == ESP_OK &&
        nvs_set_i32(h, "ledm", c->led_mode) == ESP_OK &&
        nvs_set_i32(h, "ledb", c->led_bright) == ESP_OK &&
        nvs_set_i32(h, "buzzer", c->buzzer_gpio) == ESP_OK &&
        nvs_set_i32(h, "lamp", c->lamp_gpio) == ESP_OK &&
        nvs_set_i32(h, "rgb", c->led_rgb) == ESP_OK &&
        nvs_set_i32(h, "lamplow", c->lamp_active_low) == ESP_OK &&
        nvs_set_str(h, "fmkey", c->fm_key) == ESP_OK &&
        nvs_set_i32(h, "fmmode", c->fm_mode) == ESP_OK &&
        nvs_set_i32(h, "fmwin", c->fm_window) == ESP_OK &&
        nvs_set_i32(h, "fmrem", c->fm_remind) == ESP_OK &&
        nvs_set_i32(h, "fmlive", c->fm_live) == ESP_OK &&
        nvs_set_i32(h, "fmrepl", c->fm_replace) == ESP_OK &&
        nvs_set_i32(h, "fmrefill", c->fm_refill) == ESP_OK &&
        nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

void devcfg_handover_key(bool renew)
{
    if (s_cfg.handover_key[0] != 0 && !renew) {
        return;
    }
    uint8_t r[16];
    esp_fill_random(r, sizeof(r));
    char k[33];
    for (int i = 0; i < 16; i++) {
        snprintf(k + 2 * i, 3, "%02x", r[i]);
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_str(h, "hokey", k) == ESP_OK && nvs_commit(h) == ESP_OK) {
            strlcpy(s_cfg.handover_key, k, sizeof(s_cfg.handover_key));
        }
        nvs_close(h);
    }
}

void devcfg_erase(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}
