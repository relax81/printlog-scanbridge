/*
 * Settings that used to be compiled in: WiFi, MQTT and the pins.
 *
 * The values live in NVS and are edited on the setup page (see portal.h), so
 * a firmware image is the same for every site and can be flashed from a
 * browser. What the build still decides are the *defaults*: the CONFIG_*
 * options seed a device that has never been configured, which keeps the old
 * sdkconfig.defaults.local workflow working.
 *
 * A pin is -1 when the part is not fitted.
 */
#pragma once

#include <stdbool.h>

typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];
    char mqtt_uri[128];
    char mqtt_topic[49]; /* base topic; empty = scanbridge/<id> (printlog) */
    char mqtt_user[65];
    char mqtt_pass[65];
    int  led_gpio;       /* status WS2812 (onboard or external) */
    bool led_rgb;        /* colour order: false = GRB, true = RGB */
    int  led2_gpio;      /* optional second WS2812B (or strip), mirrors the first */
    int  led2_count;     /* pixels on it, 1..60 */
    int  buzzer_gpio;
    int  lamp_gpio;      /* plain WiFi lamp LED */
    bool lamp_active_low;
    bool buzzer_on;          /* false = silent, whatever asks for a beep */
    int  snd[6];             /* sound per event, see buzzer.h (0 = off) */
    char rtttl[101];         /* custom melody (sound 10), RTTTL text */
    int  buzzer_max;         /* duty percent at volume 100, 5..50 */
    int  buzzer_freq;        /* Hz, 200..8000 */
    int  buzzer_vol;         /* 1..100, squared into the PWM duty (100 = buzzer_max %) */
    int  led_mode;       /* 0 always on, 1 only when needed (default), 2 off */
    int  led_bright;     /* status LED brightness, 5..100 percent */
    char ui_pass[65];    /* setup page password; empty = no password */
} devcfg_t;

/* Reads NVS over the compiled-in defaults. Call once, after nvs_flash_init(). */
void devcfg_load(void);

/* The live settings. Never NULL; fixed for the life of the boot. */
const devcfg_t *devcfg(void);

/* The compiled-in defaults, for showing "reset" in the UI. */
void devcfg_defaults(devcfg_t *out);

/* Validates and writes everything. Takes effect after a restart. */
bool devcfg_save(const devcfg_t *c);

/* Forgets everything stored; the defaults apply again after a restart. */
void devcfg_erase(void);
