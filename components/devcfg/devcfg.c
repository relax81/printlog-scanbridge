#include "devcfg.h"

#include <string.h>

#include "esp_log.h"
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
    c->buzzer_on = true;
    c->buzzer_pattern = 2;
    c->buzzer_freq = 1000;
    c->buzzer_vol = 100;
    c->buzzer_undelivered = true;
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
    get_int(h, "led", &s_cfg.led_gpio);
    get_int(h, "bpat", &s_cfg.buzzer_pattern);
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
    v = s_cfg.buzzer_undelivered; get_int(h, "bund", &v); s_cfg.buzzer_undelivered = v != 0;
    get_int(h, "led2", &s_cfg.led2_gpio);
    get_int(h, "ledm", &s_cfg.led_mode);
    get_int(h, "ledb", &s_cfg.led_bright);
    if (s_cfg.led_mode < 0 || s_cfg.led_mode > 2) s_cfg.led_mode = 1;
    if (s_cfg.led_bright < 5 || s_cfg.led_bright > 100) s_cfg.led_bright = 100;
    get_int(h, "buzzer", &s_cfg.buzzer_gpio);
    get_int(h, "lamp", &s_cfg.lamp_gpio);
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
    if (c->buzzer_pattern < 0 || c->buzzer_pattern > 3 || c->buzzer_vol < 1 ||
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
        nvs_set_i32(h, "led", c->led_gpio) == ESP_OK &&
        nvs_set_i32(h, "bpat", c->buzzer_pattern) == ESP_OK &&
        nvs_set_i32(h, "bfreq", c->buzzer_freq) == ESP_OK &&
        nvs_set_i32(h, "bvp", c->buzzer_vol) == ESP_OK &&
        nvs_set_i32(h, "bon", c->buzzer_on) == ESP_OK &&
        nvs_set_i32(h, "bund", c->buzzer_undelivered) == ESP_OK &&
        nvs_set_i32(h, "led2", c->led2_gpio) == ESP_OK &&
        nvs_set_i32(h, "ledm", c->led_mode) == ESP_OK &&
        nvs_set_i32(h, "ledb", c->led_bright) == ESP_OK &&
        nvs_set_i32(h, "buzzer", c->buzzer_gpio) == ESP_OK &&
        nvs_set_i32(h, "lamp", c->lamp_gpio) == ESP_OK &&
        nvs_set_i32(h, "rgb", c->led_rgb) == ESP_OK &&
        nvs_set_i32(h, "lamplow", c->lamp_active_low) == ESP_OK &&
        nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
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
