/*
 * scanbridge -- application wiring.
 *
 * Three components do the work and none of them know about each other:
 *
 *   ble_scanner  the link to a ScanAvenger SA1100: scan, connect, discover,
 *                subscribe, reassemble notifications into whole barcodes
 *   netlink      the WiFi station: pick an AP deliberately, stay on it, roam
 *   uplink       MQTT 5: publish scans, carry verdicts back, report presence
 *
 * This file is what joins them: it owns the status LED, decides that a scan
 * should wake the radio and be published, and prints one heartbeat covering
 * all three. Everything here is policy; the components are mechanism.
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "buzzer.h"
#include "nvs_flash.h"

#include "battery.h"
#include "devcfg.h"
#include "fmmode.h"
#include "portal.h"
#include "ble_scanner.h"
#include "netlink.h"
#include "updater.h"
#include "uplink.h"

static const char *TAG = "scanbridge";

/* ------------------------------------------------------------------ */
/* status LED                                                          */
/*
 * Onboard WS2812 on the S3 SuperMini (GPIO 48, RGB-ordered on this board,
 * not the usual GRB). The colour encodes link state so the bench does not
 * need a serial monitor attached:
 *
 *   amber        scanning, no scanner found
 *   dim blue     connected and subscribed, idle
 *   green flash  barcode received
 *
 * Idle is a dim blue rather than off, deliberately: dark has to mean broken,
 * or a dead board and a working idle one look identical.
 */
/* GPIO and colour order are configurable: the bench S3 devkit had an onboard
 * WS2812 on GPIO48 in RGB order, the production C5 has no addressable LED at
 * all and drives an external one. See main/Kconfig.projbuild. */
#define LED_PULSE_US  120000
#define LED_COUNT     2     /* the status pixel and an optional external one */

static led_strip_handle_t s_leds[LED_COUNT];
static int s_led_n[LED_COUNT] = { 1, 1 };   /* pixels per strip; all show the same */
static bool s_led_any;
static esp_timer_handle_t s_led_off_timer;
/* Pulses fire from the NimBLE host task, the return-to-base from the
 * esp_timer task; the led_strip RMT backend is not safe against overlap. */
static SemaphoreHandle_t s_led_lock;
static uint8_t s_base_r, s_base_g, s_base_b;
/* Brightness preview from the setup page: while set, it replaces the saved
 * brightness until the LED returns to its resting state. */
static volatile int s_bright_override;

static void led_show(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_led_any) {
        return;
    }
    const int br = s_bright_override > 0 ? s_bright_override : devcfg()->led_bright;
    r = (uint8_t)((r * br + 99) / 100 * (r > 0));
    g = (uint8_t)((g * br + 99) / 100 * (g > 0));
    b = (uint8_t)((b * br + 99) / 100 * (b > 0));
    xSemaphoreTake(s_led_lock, portMAX_DELAY);
    for (int i = 0; i < LED_COUNT; i++) {
        if (s_leds[i] != NULL) {
            for (int k = 0; k < s_led_n[i]; k++) {
                led_strip_set_pixel(s_leds[i], k, r, g, b);
            }
            led_strip_refresh(s_leds[i]);
        }
    }
    xSemaphoreGive(s_led_lock);
}

/* The resting colour. Only mode 0 (always on) shows it; otherwise the LED is
 * dark between events. Feedback pulses and flashes use led_flash/led_fb. */
static void led_base(uint8_t r, uint8_t g, uint8_t b)
{
    s_base_r = r; s_base_g = g; s_base_b = b;
    led_show(r, g, b);
}

static void led_return(void *arg)
{
    (void)arg;
    s_bright_override = 0;
    led_show(s_base_r, s_base_g, s_base_b);
}

static void led_flash_us(uint8_t r, uint8_t g, uint8_t b, uint64_t us)
{
    if (!s_led_any) {
        return;     /* no pixel, and so no timer either */
    }
    led_show(r, g, b);
    esp_timer_stop(s_led_off_timer);
    esp_timer_start_once(s_led_off_timer, us);
}

/* Event flash (scan sent/held/lost): hidden only when the LED is off. */
static void led_flash(uint8_t r, uint8_t g, uint8_t b)
{
    if (devcfg()->led_mode == 2) {
        return;
    }
    led_flash_us(r, g, b, LED_PULSE_US);
}

static void led_ready_base(uint8_t r, uint8_t g, uint8_t b)
{
    if (devcfg()->led_mode != 0) {
        r = g = b = 0;
    }
    led_base(r, g, b);
}

/* Verdict colours from the backend: shown unless the LED is off. */
static void led_fb(uint8_t r, uint8_t g, uint8_t b)
{
    if (devcfg()->led_mode == 2) {
        r = g = b = 0;
    }
    led_base(r, g, b);
}

#define LED_READY()      led_ready_base(0, 0, 10)    /* dim blue: can answer */
#define LED_NOTREADY()   led_ready_base(24, 10, 0)   /* amber: cannot answer */

/* No LED_ACCEPTED / LED_REJECTED. What a verdict looks like is the backend's
 * decision now, arriving as colour, blink and sustain -- see feedback_show().
 * Those macros were the last piece of judgement left in the firmware, and
 * changing them meant a reflash. */
#define LED_SCAN()       led_flash(0, 60, 0)   /* green: sent, answer coming */
#define LED_HELD()       led_flash(70, 30, 0)  /* amber: no link, no answer */
#define LED_LOST()       led_flash(80, 0, 0)   /* red: gone */

static void led_open(int idx, int gpio, int count)
{
    if (gpio < 0) {
        return;
    }
    led_strip_config_t cfg = {
        .strip_gpio_num = gpio,
        .max_leds = count,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = devcfg()->led_rgb
            ? LED_STRIP_COLOR_COMPONENT_FMT_RGB
            : LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    led_strip_rmt_config_t rmt = { .resolution_hz = 10 * 1000 * 1000 };
    if (led_strip_new_rmt_device(&cfg, &rmt, &s_leds[idx]) != ESP_OK) {
        /* Loud, not incidental: with no pixel the device is dark, and dark is
         * supposed to mean broken. A silent success here would make a
         * miswired LED indistinguishable from a dead board. */
        ESP_LOGE(TAG, "LED init failed on GPIO%d -- that pixel stays DARK",
                 gpio);
        s_leds[idx] = NULL;
        return;
    }
    s_led_n[idx] = count;
}

static void led_init(void)
{
    led_open(0, devcfg()->led_gpio, 1);
    led_open(1, devcfg()->led2_gpio, devcfg()->led2_count);
    s_led_any = s_leds[0] != NULL || s_leds[1] != NULL;
    if (!s_led_any) {
        ESP_LOGE(TAG, "no LED could be started -- running DARK, all visual "
                      "feedback is gone");
        return;
    }
    const esp_timer_create_args_t targs = {
        .callback = led_return, .name = "led_return",
    };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_led_off_timer));
    s_led_lock = xSemaphoreCreateMutex();
    if (s_led_lock == NULL) {
        /* led_show() would take a null mutex on every state change. */
        ESP_LOGW(TAG, "LED mutex alloc failed; disabling the LED");
        s_led_any = false;
        return;
    }
    LED_NOTREADY();
}

/* ------------------------------------------------------------------ */
/* verdict feedback                                                    */
/*
 * Renders one uplink_feedback_t: blink N times, then hold, then revert.
 *
 * A periodic timer walks the phases rather than a task, because the whole
 * sequence is a handful of state changes at human timescales and a task would
 * be 3 kB of stack to sleep in. Every step runs on the esp_timer task and
 * touches only s_fb_* plus the LED, which takes its own lock.
 *
 * A new verdict supersedes one in flight. Operators scan faster than they read
 * lights, and finishing the previous item's answer over the top of this one's
 * would be worse than dropping it.
 */
#define FB_BLINK_HALF_MS  140

static esp_timer_handle_t s_fb_timer;
static uint8_t  s_fb_r, s_fb_g, s_fb_b;
static uint8_t  s_fb_phases_left;   /* blink half-cycles still to run */
static uint32_t s_fb_sustain_ms;
static bool     s_fb_on;
/* Continuous blinking ("pulse" in the verdict): until sustain ms have passed,
 * or until the next scan when sustain is 0. */
static bool     s_fb_pulse;
static uint32_t s_fb_half_ms = FB_BLINK_HALF_MS;
static int64_t  s_fb_end_us;
/* True while a colour is being held indefinitely (sustain 0). Cleared by the
 * next scan -- a red left over from the previous item would otherwise read as
 * a verdict on this one. */
static volatile bool s_latched;

static void refresh_ready_led(void);
static bool fm_rewait(void);

static void fb_step(void *arg)
{
    (void)arg;

    if (s_fb_pulse) {
        uint64_t next = (uint64_t)s_fb_half_ms * 1000;
        if (s_fb_end_us != 0) {
            int64_t left = s_fb_end_us - esp_timer_get_time();
            if (left <= 0) {
                s_fb_pulse = false;
                s_latched = false;
                if (!fm_rewait()) {
                    refresh_ready_led();
                }
                return;
            }
            if ((uint64_t)left < next) {
                next = (uint64_t)left;
            }
        }
        s_fb_on = !s_fb_on;
        led_fb(s_fb_on ? s_fb_r : 0, s_fb_on ? s_fb_g : 0, s_fb_on ? s_fb_b : 0);
        esp_timer_start_once(s_fb_timer, next);
        return;
    }

    if (s_fb_phases_left > 0) {
        s_fb_phases_left--;
        s_fb_on = !s_fb_on;
        led_fb(s_fb_on ? s_fb_r : 0, s_fb_on ? s_fb_g : 0,
               s_fb_on ? s_fb_b : 0);
        esp_timer_start_once(s_fb_timer, FB_BLINK_HALF_MS * 1000);
        return;
    }

    if (s_fb_sustain_ms > 0) {
        /* Blinking done; hold the colour for the requested time. */
        uint32_t hold = s_fb_sustain_ms;
        s_fb_sustain_ms = 0;
        led_fb(s_fb_r, s_fb_g, s_fb_b);
        esp_timer_start_once(s_fb_timer, (uint64_t)hold * 1000);
        return;
    }

    /* Done. Back to whatever the link state says -- or, in Filametrics mode with
     * a roll still held, back to the violet "waiting for the place". */
    s_latched = false;
    if (!fm_rewait()) {
        refresh_ready_led();
    }
}

static void feedback_show(const uplink_feedback_t *fb)
{
    esp_timer_stop(s_fb_timer);
    s_fb_pulse = false;

    s_fb_r = fb->r;
    s_fb_g = fb->g;
    s_fb_b = fb->b;
    s_fb_sustain_ms = fb->sustain_ms;
    /* Two half-cycles per pulse: on, then off. */
    s_fb_phases_left = fb->blink * 2;
    s_fb_on = false;

    if (fb->pulse) {
        s_fb_pulse = true;
        s_fb_half_ms = (uint32_t)(fb->period_ms < 200 ? 280 : fb->period_ms) / 2;
        s_fb_end_us = fb->sustain_ms ? esp_timer_get_time() + (int64_t)fb->sustain_ms * 1000 : 0;
        s_latched = (fb->sustain_ms == 0);
        fb_step(NULL);
        return;
    }

    if (fb->blink == 0 && fb->sustain_ms == 0) {
        /* Solid, held until the next scan. */
        s_latched = true;
        led_fb(s_fb_r, s_fb_g, s_fb_b);
        return;
    }
    /* sustain 0 with blinking still latches -- the colour stays after the
     * last pulse rather than the device going quiet mid-answer. */
    s_latched = (fb->sustain_ms == 0);
    fb_step(NULL);
}

/* ------------------------------------------------------------------ */
/* WiFi lamp                                                           */
/*
 * The onboard LED, answering one question: is the network up?
 *
 * The WS2812 above cannot answer it. Its amber means "cannot answer a scan",
 * which covers a missing scanner, a WiFi station that never associated, and a
 * broker that is not there -- three failures, three different people to go and
 * find, one colour. Splitting them across more colours would grow the
 * operator's vocabulary to carry information only a technician wants.
 *
 * So it goes on a second lamp instead, where it costs the operator nothing.
 * That also makes it the only indicator a bare C5 has: with no pixel wired to
 * D10 the whole colour vocabulary renders to nobody.
 *
 * Off is deliberately not a WiFi state. A board with WiFi down and a board
 * that is not running must not look alike -- the same reason idle is dim blue
 * rather than off -- so "down" blinks and off means dead.
 */
#if CONFIG_SCANBRIDGE_WIFI_LAMP

#define LAMP_GPIO       (devcfg()->lamp_gpio)
#define LAMP_PERIOD_MS  500

static esp_timer_handle_t s_lamp_timer;
static bool s_lamp_lit;

static void lamp_write(bool lit)
{
    if (devcfg()->lamp_active_low) {
        gpio_set_level(LAMP_GPIO, lit ? 0 : 1);
    } else {
        gpio_set_level(LAMP_GPIO, lit ? 1 : 0);
    }
}

/* Polled rather than event-driven: the lamp has to blink anyway, so it needs
 * a periodic tick regardless, and one that reads the current state cannot
 * drift out of sync with it the way a missed event would. */
static void lamp_tick(void *arg)
{
    (void)arg;
    s_lamp_lit = netlink_is_up() ? true : !s_lamp_lit;
    lamp_write(s_lamp_lit);
}

static void wifi_lamp_init(void)
{
    if (LAMP_GPIO < 0) {
        return;
    }
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << (unsigned)LAMP_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&io) != ESP_OK) {
        ESP_LOGE(TAG, "WiFi lamp init failed on GPIO%d", LAMP_GPIO);
        return;
    }
    /* Lit immediately, before the first tick: the lamp coming on at all is
     * the earliest proof the firmware reached app_main, which on a board with
     * no pixel wired is the only proof available. */
    s_lamp_lit = true;
    lamp_write(true);

    const esp_timer_create_args_t args = {
        .callback = lamp_tick, .name = "wifi_lamp",
    };
    ESP_ERROR_CHECK(esp_timer_create(&args, &s_lamp_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_lamp_timer,
                                             LAMP_PERIOD_MS * 1000));
}

#else  /* !CONFIG_SCANBRIDGE_WIFI_LAMP */
static void wifi_lamp_init(void) { }
#endif

/* ------------------------------------------------------------------ */
/* policy                                                              */

/*
 * Readiness is end-to-end, not per-subsystem.
 *
 * This device owes an answer for every scan, so "ready" means the scanner is
 * attached AND the broker is reachable. A blue LED with the uplink down would
 * promise something the device cannot deliver, in the same way a green flash
 * for a scan queued offline did. The operator needs to know before pulling
 * the trigger, not after.
 *
 * Written from the NimBLE host task and the esp-mqtt event task, read by
 * both. Plain bools: a torn read costs one wrong LED update, which the next
 * event corrects, and a mutex here would put two subsystems' callbacks in
 * each other's way for no gain.
 */
static volatile bool s_scanner_up;
/* The scanner sleeps after a minute or so and drops the link: that is normal,
 * not a fault. Once it has been connected since boot, asleep counts as fine. */
static volatile bool s_scanner_seen;
static volatile bool s_uplink_up;
/* Filametrics mode (see fmmode.h): scans are handled here, not sent to MQTT. */
static bool s_fm;
/* An update in flight ends in a reboot, so the device cannot promise an answer
 * to anything scanned now. Amber is the honest colour for that -- it already
 * means "cannot answer", and this is one more reason to be unable to. */
static volatile bool s_updating;
/* Sound events (setup page, "Sounds"). "Ready" plays once per boot: the C750
 * sleeps and reconnects on every trigger pull, and a jingle per wake-up would
 * be unbearable. */
static bool s_ready_played;
static int64_t s_scanner_snd_us;
static bool s_netlost_played;
static int s_down_ticks;

/* Mode 1 ("only when needed"): dark while the scanner sleeps, dim blue while
 * it is connected. A real problem, WiFi or broker gone, is a short RED blink
 * every few seconds (an update running: amber), on top of whatever the LED
 * shows. It is deliberately not the held red of an error answer, which is
 * solid. A sleeping scanner is not a problem. */
static void led_problem_tick(void *arg)
{
    (void)arg;
    if (s_fm) {
        /* No broker here: "ready" means the network is up. */
        bool up = netlink_is_up();
        if (up != s_uplink_up) {
            s_uplink_up = up;
            if (up) {
                updater_mark_valid();       /* the rollback gate, as MQTT up is in the other mode */
            }
            refresh_ready_led();
        }
    }
    if (!s_uplink_up && !s_updating) {
        if (++s_down_ticks == 3 && !s_netlost_played) {      /* ~15 s */
            s_netlost_played = true;
            buzzer_event(BEV_NETLOST);
        }
    } else if (s_uplink_up) {
        s_down_ticks = 0;
        if (s_netlost_played) {
            s_netlost_played = false;
            buzzer_event(BEV_NETBACK);
        }
    }
    if (devcfg()->led_mode == 1 && !s_latched && (!s_uplink_up || s_updating)) {
        if (!s_uplink_up) {
            led_flash_us(90, 0, 0, 250 * 1000);        /* red: cannot answer */
        } else {
            led_flash_us(70, 30, 0, 150 * 1000);       /* amber: updating */
        }
    }
}

static void refresh_ready_led(void)
{
    if (s_latched) {
        return;   /* a held verdict outranks readiness */
    }
    if (devcfg()->led_mode == 1) {
        /* Dim blue while the scanner is connected, dark when it sleeps. Any
         * problem is the red blink above. */
        if (s_scanner_up && s_uplink_up && !s_ready_played) {
            s_ready_played = true;
            buzzer_event(BEV_READY);
        }
        led_base(0, 0, s_scanner_up ? 30 : 0);
        return;
    }
    if ((s_scanner_up || s_scanner_seen) && s_uplink_up && !s_updating) {
        if (!s_ready_played) {
            s_ready_played = true;
            buzzer_event(BEV_READY);
        }
        LED_READY();
    } else {
        LED_NOTREADY();
    }
}

/* After any error light, a roll that is still held shows violet again for the
 * time that is left. */
static bool fm_rewait(void)
{
    if (!s_fm) {
        return false;
    }
    int left = fmmode_wait_left_s();
    if (left <= 0) {
        return false;
    }
    uplink_feedback_t fb = { .r = 60, .g = 0, .b = 120, .blink = 0,
                             .sustain_ms = (uint32_t)left * 1000 };
    feedback_show(&fb);
    return true;
}

static void fm_light(uint8_t r, uint8_t g, uint8_t b, uint8_t blink, uint32_t sustain_ms,
                     bool pulse)
{
    uplink_feedback_t fb = { .r = r, .g = g, .b = b, .blink = blink,
                             .sustain_ms = sustain_ms, .pulse = pulse,
                             .period_ms = pulse ? 700 : 0 };
    feedback_show(&fb);
}

/* Runs on the scan, timer or booking task. Sound and light for each event: the
 * scanner already confirms every read, so a good read is silent by default and
 * the sounds are for what the scanner cannot know. */
static void on_fm_event(fmm_event_t ev, const char *text, const fmc_result_t *r,
                        unsigned window_ms)
{
    int type = PORTAL_EV_INFO;
    switch (ev) {
    case FMM_READING:
        fm_light(0, 40, 50, 0, 1500, false);
        break;
    case FMM_ITEM:
    case FMM_REPLACED:
        type = PORTAL_EV_OK;
        buzzer_event(BEV_ITEM);
        fm_light(60, 0, 120, 1, window_ms, false);          /* violet: waiting for the place */
        break;
    case FMM_EMPTY:
        type = PORTAL_EV_OK;
        buzzer_event(BEV_EMPTY);                            /* its own sound: an empty spool */
        fm_light(90, 40, 0, 1, window_ms, false);           /* orange: waiting for the refill roll */
        break;
    case FMM_BOOKING:
        fm_light(70, 50, 0, 0, 30000, true);                /* yellow, pulsing: working */
        break;
    case FMM_REMIND:
        buzzer_event(BEV_REMIND);
        return;
    case FMM_EXPIRED:
        type = PORTAL_EV_WARN;
        buzzer_event(BEV_EXPIRED);
        fm_light(90, 0, 0, 0, 2000, false);
        break;
    case FMM_ORDER:
        type = PORTAL_EV_ERROR;
        buzzer_event(BEV_ORDER);
        fm_light(90, 0, 0, 3, 2500, false);
        break;
    case FMM_WRONG:
    case FMM_SECOND:
        type = PORTAL_EV_ERROR;
        buzzer_event(ev == FMM_WRONG ? BEV_WRONG : BEV_ORDER);
        fm_light(90, 0, 0, 3, 2500, false);
        break;
    case FMM_LOOKUP_FAILED:
        type = PORTAL_EV_ERROR;
        buzzer_event(BEV_APIERR);
        fm_light(90, 0, 0, 3, 4000, false);
        break;
    case FMM_RESULT:
        if (r != NULL && r->ok) {
            type = PORTAL_EV_OK;
            buzzer_event(BEV_DONE);                         /* the second confirmation */
            fm_light(0, 70, 0, 2, 3000, false);
        } else if (r != NULL && r->queued && strcmp(r->reason, "auth") != 0 &&
                   strcmp(r->reason, "pro") != 0) {
            type = PORTAL_EV_WARN;
            buzzer_event(BEV_QUEUED);                       /* saved, will be retried */
            fm_light(70, 30, 0, 0, 3000, false);
        } else {
            type = PORTAL_EV_ERROR;
            buzzer_event(BEV_APIERR);
            fm_light(90, 0, 0, 3, 0, false);                /* stays red until the next scan */
        }
        break;
    }
    portal_event(type, "%s", text);
}

/*
 * Bridge commands: scanned like any code, but handled here and never sent on
 * to MQTT or Filametrics, in either mode. SB-RELEASE-<minutes> lets go of the
 * scanner so a phone can use it; the bridge takes it back by itself afterwards.
 */
/*
 * Handing the scanner to a phone. Who wants it released:
 *  - a manual hold (setup page button or barcode), optionally with an end time;
 *  - leases of phone apps, each kept alive by that app and gone after
 *    HO_LEASE_S without a keepalive (Android may freeze an app).
 * The scanner is released while at least one of them exists. A take without a
 * client name clears everything, so a forgotten tablet can never block it.
 * Nothing here is saved: after a restart the bridge simply searches again.
 */
static int s_release_min;
static esp_timer_handle_t s_release_cmd_timer;

#define HO_LEASES   4
#define HO_LEASE_S  150

typedef struct {
    char    id[25];
    int64_t until_us;
} lease_t;

static lease_t           s_leases[HO_LEASES];
static bool              s_manual;
static int64_t           s_manual_until_us;   /* 0 = no end */
static int               s_manual_by;         /* 2 button, 3 barcode */
static bool              s_hold_app;          /* app released without a lease */
static uint32_t          s_boot_id;
static SemaphoreHandle_t s_ho_mux;
static esp_timer_handle_t s_ho_tick;

static bool ho_any(void)
{
    if (s_manual || s_hold_app) {
        return true;
    }
    for (int i = 0; i < HO_LEASES; i++) {
        if (s_leases[i].id[0] != 0) {
            return true;
        }
    }
    return false;
}

static void ho_apply(void)     /* call with the lock held */
{
    bool want = ho_any();
    bool is = ble_scanner_release_left_s() != -1;
    if (want && !is) {
        ble_scanner_release(0);
    } else if (!want && is) {
        ble_scanner_resume();
        portal_event(PORTAL_EV_INFO, "scanner taken back");
    }
}

static void ho_tick(void *arg)
{
    (void)arg;
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_ho_mux, portMAX_DELAY);
    for (int i = 0; i < HO_LEASES; i++) {
        if (s_leases[i].id[0] != 0 && s_leases[i].until_us < now) {
            portal_event(PORTAL_EV_WARN, "phone app %.8s stopped answering, lease ended", s_leases[i].id);
            s_leases[i].id[0] = 0;
        }
    }
    if (s_manual && s_manual_until_us != 0 && s_manual_until_us < now) {
        s_manual = false;
    }
    ho_apply();
    xSemaphoreGive(s_ho_mux);
}

static void ho_manual(int minutes, int by)
{
    xSemaphoreTake(s_ho_mux, portMAX_DELAY);
    if (minutes > 0) {
        s_manual = true;
        s_manual_by = by;
        s_manual_until_us = minutes == 999 ? 0 : esp_timer_get_time() + (int64_t)minutes * 60 * 1000000;
        portal_event(PORTAL_EV_INFO, "scanner released for a phone (%s)%s", by == 3 ? "barcode" : "setup page",
                     minutes == 999 ? ", until taken back" : "");
    } else {            /* take back: clears every hold, also the apps' */
        s_manual = false;
        s_hold_app = false;
        memset(s_leases, 0, sizeof(s_leases));
    }
    ho_apply();
    xSemaphoreGive(s_ho_mux);
}

static void release_cmd_cb(void *arg)
{
    (void)arg;
    ho_manual(s_release_min, 3);
}

static void setup_release(int minutes)
{
    ho_manual(minutes, 2);
}

static int ho_left_s(void)      /* for the setup page: -1 not released, -2 no end */
{
    if (ble_scanner_release_left_s() == -1) {
        return -1;
    }
    if (s_manual && s_manual_until_us != 0 && !s_hold_app) {
        int64_t l = (s_manual_until_us - esp_timer_get_time()) / 1000000;
        return l < 0 ? 0 : (int)l;
    }
    return -2;
}

static int setup_handover(int act, const char *client, bool lease, portal_handover_t *out)
{
    int r = 0;
    xSemaphoreTake(s_ho_mux, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    lease_t *mine = NULL, *free_slot = NULL, *oldest = &s_leases[0];
    for (int i = 0; i < HO_LEASES; i++) {
        if (s_leases[i].id[0] != 0 && client[0] != 0 && strcmp(s_leases[i].id, client) == 0) {
            mine = &s_leases[i];
        }
        if (s_leases[i].id[0] == 0 && free_slot == NULL) {
            free_slot = &s_leases[i];
        }
        if (s_leases[i].until_us < oldest->until_us) {
            oldest = &s_leases[i];
        }
    }
    switch (act) {
    case HO_RELEASE:
        if (lease) {
            lease_t *l = mine != NULL ? mine : free_slot != NULL ? free_slot : oldest;
            strlcpy(l->id, client, sizeof(l->id));
            l->until_us = now + (int64_t)HO_LEASE_S * 1000000;
            if (mine == NULL) {
                portal_event(PORTAL_EV_INFO, "scanner released for a phone app");
            }
        } else {
            s_hold_app = true;
            portal_event(PORTAL_EV_INFO, "scanner released by a phone app, until taken back");
        }
        break;
    case HO_KEEPALIVE:
        if (mine == NULL) {
            r = 409;        /* ended by hand, expired or the bridge restarted: the app decides */
        } else {
            mine->until_us = now + (int64_t)HO_LEASE_S * 1000000;
        }
        break;
    case HO_TAKE:
        if (client[0] == 0) {
            s_manual = false;
            s_hold_app = false;
            memset(s_leases, 0, sizeof(s_leases));
        } else {
            if (mine != NULL) {
                mine->id[0] = 0;
            }
            s_hold_app = false;
        }
        break;
    default:
        break;
    }
    ho_apply();
    bool released = ble_scanner_release_left_s() != -1;
    bool linked = ble_scanner_is_linked();
    out->state = released ? (linked ? HO_RELEASING : HO_RELEASED) : (linked ? HO_CONNECTED : HO_CONNECTING);
    out->by = !released ? 0 : s_manual ? s_manual_by : 1;
    out->lease_left_s = -1;
    if (mine != NULL && mine->id[0] != 0) {
        int64_t l = (mine->until_us - now) / 1000000;
        out->lease_left_s = l < 0 ? 0 : (int)l;
    }
    out->battery = -1;
    ble_scanner_battery(&out->battery, NULL);
    out->boot = s_boot_id;
    xSemaphoreGive(s_ho_mux);
    return r;
}

/*
 * Bridge commands: scanned like any code, but handled here and never sent on
 * to MQTT or Filametrics, in either mode.
 *   SB-RELEASE-15 / SB-RELEASE-60   release for that many minutes
 *   SB-RELEASE-HOLD                 release until taken back
 */
static bool bridge_command(const char *code, size_t len)
{
    static const char pre[] = "SB-RELEASE-";
    if (len <= sizeof(pre) - 1 || strncmp(code, pre, sizeof(pre) - 1) != 0) {
        return false;
    }
    const char *arg = code + sizeof(pre) - 1;
    int min = strcmp(arg, "HOLD") == 0 ? 999 : atoi(arg);
    if (min < 1 || (min > 240 && min != 999)) {
        return false;
    }
    buzzer_event(BEV_SCANNER);
    /* Not from the host task: terminating the link from inside its own
     * notification is asking for trouble. A short timer does it. */
    s_release_min = min;
    esp_timer_start_once(s_release_cmd_timer, 300 * 1000);
    return true;
}

static void on_scan(const char *code, size_t len)
{
    if (bridge_command(code, len)) {
        return;
    }
    /* A new scan clears the previous answer: the operator has moved on to the
     * next item, and a colour left over from the last one would be read as a
     * verdict on this one. */
    if (s_latched || s_fb_pulse) {
        esp_timer_stop(s_fb_timer);
        s_fb_pulse = false;
        s_latched = false;
        refresh_ready_led();
    }

    /* Wake the radio before queueing, not after: the point is to have it
     * awake by the time a verdict comes back, and modem sleep otherwise
     * parks it until the next beacon. */
    netlink_boost();

    if (s_fm) {
        LED_SCAN();
        if (fmmode_scan(code, len)) {
            portal_event(PORTAL_EV_SCAN, "%.120s", code);
        } else {
            portal_event(PORTAL_EV_ERROR, "scan dropped: busy, scan it again");
            LED_LOST();
            buzzer_event(BEV_UNDELIVERED);
        }
        return;
    }

    /*
     * Three outcomes, three colours, because this device owes an answer for
     * every scan rather than merely recording it.
     *
     * Green is a promise that a verdict is coming. Flashing it for a scan
     * queued with no link would be a lie the operator acts on: they carry on
     * working while nothing they scan can be accepted or rejected. Amber says
     * the scan is held but unanswered, which is the truth and is what should
     * send someone to look at the network. Red says it is gone entirely.
     */
    uplink_result_t res = uplink_publish_scan(code, len);
    portal_event(PORTAL_EV_SCAN, "%s%.120s", res == UPLINK_SENT ? "" :
                 res == UPLINK_HELD ? "(held, no link) " : "(LOST) ", code);
    switch (res) {
    case UPLINK_SENT:
        LED_SCAN();
        break;
    case UPLINK_HELD:
        ESP_LOGW(TAG, "scan held -- no uplink, no verdict until it returns");
        LED_HELD();
        buzzer_event(BEV_UNDELIVERED);
        break;
    case UPLINK_DROPPED:
        ESP_LOGE(TAG, "SCAN LOST -- rescan it");
        LED_LOST();
        buzzer_event(BEV_UNDELIVERED);
        break;
    }
}

static void on_link_up(void)
{
    const bool first = !s_ready_played;
    s_scanner_up = true;
    s_scanner_seen = true;
    portal_event(PORTAL_EV_OK, "scanner connected");
    refresh_ready_led();
    const int64_t now = esp_timer_get_time();
    if (!first && now - s_scanner_snd_us > 5 * 1000 * 1000) {
        buzzer_event(BEV_SCANNER);
    }
    s_scanner_snd_us = now;
}

static void on_link_down(void)
{
    s_scanner_up = false;
    portal_event(PORTAL_EV_INFO, "scanner disconnected (asleep or away)");
    refresh_ready_led();
}

static const ble_scanner_callbacks_t s_scanner_cb = {
    .on_scan = on_scan,
    .on_link_up = on_link_up,
    .on_link_down = on_link_down,
};

/*
 * The verdict is the product. Everything else exists to carry it.
 *
 * Two tiers, deliberately: the scan already flashed when it went out, which is
 * the immediate "captured" cue an operator needs so they do not double-scan
 * while waiting. This is the second tier -- the answer -- arriving 40 ms to
 * 400 ms later depending on the network.
 *
 * The firmware has no opinion about what any of it means. Green for good and
 * latched red for bad are conventions the backend chooses and can change
 * without a reflash.
 */
static void on_feedback(const uplink_feedback_t *fb)
{
    ESP_LOGI(TAG, "verdict: #%02x%02x%02x blink=%u sustain=%" PRIu32 "ms",
             fb->r, fb->g, fb->b, fb->blink, fb->sustain_ms);
    portal_event(fb->r > fb->g ? PORTAL_EV_ERROR : PORTAL_EV_OK, "answer: %s%s%s",
                 fb->r > fb->g ? "rejected" : (fb->g > fb->r ? "accepted" : "shown"),
                 fb->reason[0] ? ": " : "", fb->reason);
    feedback_show(fb);
}

static void on_uplink_up(void)
{
    s_uplink_up = true;
    portal_event(PORTAL_EV_OK, "MQTT connected");

    /*
     * This is the rollback gate, and it is deliberately here rather than in
     * app_main.
     *
     * The bootloader will revert to the previous image unless this image says
     * it works. "It works" cannot mean "it reached app_main" for this device:
     * an image that boots, joins WiFi and cannot reach the broker is a device
     * that answers nothing, which is the exact failure the whole design exists
     * to prevent. So the confirmation waits until the broker is actually
     * there, and a bad update un-does itself on the next reboot with nobody
     * standing over it.
     */
    updater_mark_valid();

    refresh_ready_led();
}

static void on_uplink_down(void)
{
    s_uplink_up = false;
    portal_event(PORTAL_EV_WARN, "MQTT connection lost");
    refresh_ready_led();
}

/* ------------------------------------------------------------------ */
/* updates                                                             */

static void on_ota_begin(void)
{
    s_updating = true;
    refresh_ready_led();
}

static void on_ota_progress(int percent)
{
    ESP_LOGI(TAG, "update %d%%", percent);
}

/*
 * Runs on the updater task, which is allowed to block -- and does, on purpose.
 *
 * A reboot with scans still in the queue loses them, and they are in RAM. The
 * device owes an answer for every one of them, so the update waits for the
 * queue to drain before taking the reboot. The wait is bounded: if the uplink
 * is wedged the queue will never empty, and refusing to ever reboot would turn
 * a recoverable update into a device stuck one version behind forever.
 */
#define OTA_DRAIN_TIMEOUT_MS 15000

static void on_ota_done(bool ok, const char *detail)
{
    s_updating = false;
    refresh_ready_led();

    if (!ok) {
        ESP_LOGE(TAG, "update failed (%s); staying on this image", detail);
        return;
    }

    uint32_t waited = 0;
    while (uplink_queued() > 0 && waited < OTA_DRAIN_TIMEOUT_MS) {
        ESP_LOGI(TAG, "update ready; waiting for %" PRIu32 " queued scan(s)",
                 uplink_queued());
        vTaskDelay(pdMS_TO_TICKS(500));
        waited += 500;
    }
    if (uplink_queued() > 0) {
        ESP_LOGW(TAG, "rebooting with %" PRIu32 " scan(s) still queued -- they "
                      "are lost", uplink_queued());
    }

    ESP_LOGW(TAG, "rebooting into the new image");
    esp_restart();
}

static const updater_callbacks_t s_updater_cb = {
    .on_begin = on_ota_begin,
    .on_progress = on_ota_progress,
    .on_done = on_ota_done,
};

/* Runs on the esp-mqtt event task: hand off and return. updater_start()
 * creates its own task and does not block here. */
static void on_ota_request(const char *url, const char *sha256)
{
    ESP_LOGW(TAG, "update requested: %s", url);
    if (!updater_start(url, sha256)) {
        ESP_LOGE(TAG, "update refused");
    }
}

/* esp-mqtt event task: buzzer_play() only queues and returns. */
static void on_beep_request(const uplink_beep_t *b)
{
    if (b->melody[0] != '\0') {
        if (strchr(b->melody, ':') != NULL) {
            buzzer_sound(SND_CUSTOM, b->melody);
        } else {
            int id = buzzer_sound_by_name(b->melody);
            if (id > SND_OFF) {
                buzzer_sound(id, devcfg()->rtttl);
            }
        }
    } else if (b->preset == 1) {
        buzzer_play_error();    /* "error" = whatever was chosen on the page */
    } else {
        buzzer_play(b->freq_hz, b->on_ms, b->off_ms, b->count);
    }
}

static const uplink_callbacks_t s_uplink_cb = {
    .on_feedback = on_feedback,
    .on_up = on_uplink_up,
    .on_down = on_uplink_down,
    .on_ota = on_ota_request,
    .on_beep = on_beep_request,
};

/* ------------------------------------------------------------------ */
/* setup page                                                          */

/*
 * The setup hotspot opens when it is needed and not otherwise: with no WiFi
 * configured, when BOOT is held, or when the configured WiFi has not come up
 * for two minutes (moved house, new router, typo). It is an open network, so
 * it is not left running on a device that works.
 */
#define SETUP_HOLD_MS        3000
#define SETUP_CLEAR_PW_MS    10000
#define SETUP_NO_WIFI_S      120

static void setup_test_beep(int sound, int freq, int vol, int max_pct,
                            const char *rtttl)
{
    if (sound < 0) {
        buzzer_compare(freq);
    } else {
        buzzer_preview(sound, freq, vol, max_pct, rtttl);
    }
}

static void setup_test_led(uint8_t r, uint8_t g, uint8_t b, int bright)
{
    s_bright_override = bright;     /* 0 = the saved brightness */
    led_flash_us(r, g, b, 1000 * 1000);     /* long enough to look at */
}

static void setup_status(portal_status_t *out)
{
    int bat = -1;
    ble_scanner_battery(&bat, NULL);
    out->mqtt_up = s_uplink_up;
    out->mqtt_queued = uplink_queued();
    out->fm_mode = s_fm;
    out->fm_queued = fmclient_queued();
    out->fm_wait_s = fmmode_wait_left_s();
    out->fm_paused = fmclient_paused();
    ble_scanner_info(&out->scanner_state, &out->scanner_seen_s, &out->scans);
    out->battery_pct = bat;
    out->rssi_dbm = 0;
    out->release_left_s = ho_left_s();
    ble_scanner_rssi(&out->rssi_dbm);
}

static const portal_callbacks_t s_portal_cb = {
    .test_beep = setup_test_beep,
    .test_led = setup_test_led,
    .status = setup_status,
    .scanner_set = ble_scanner_set,
    .scanner_get = ble_scanner_setting,
    .scanner_release = setup_release,
    .handover = setup_handover,
};

static void open_setup(const char *why)
{
    if (portal_active()) {
        return;
    }
    ESP_LOGW(TAG, "opening the setup page (%s)", why);
    portal_start();
    led_flash_us(60, 0, 60, 1500 * 1000);
}

static void setup_task(void *arg)
{
    (void)arg;
    const int pin = CONFIG_SCANBRIDGE_SETUP_BUTTON_GPIO;
    if (pin >= 0) {
        const gpio_config_t io = {
            .pin_bit_mask = 1ULL << (unsigned)pin,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
        };
        gpio_config(&io);
    }

    int held_ms = 0;
    int no_wifi_s = 0;
    int ticks = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        if (pin >= 0 && gpio_get_level(pin) == 0) {
            held_ms += 100;
            if (held_ms == SETUP_HOLD_MS) {
                open_setup("BOOT button held");
            } else if (held_ms == SETUP_CLEAR_PW_MS && devcfg()->ui_pass[0]) {
                /* Forgotten page password: physical access is the recovery. */
                devcfg_t c = *devcfg();
                c.ui_pass[0] = 0;
                devcfg_save(&c);
                ESP_LOGW(TAG, "setup page password cleared, restarting");
                led_flash_us(60, 0, 60, 800 * 1000);
                vTaskDelay(pdMS_TO_TICKS(900));
                esp_restart();
            }
        } else {
            held_ms = 0;
        }
        if (++ticks < 10) {
            continue;
        }
        ticks = 0;
        if (netlink_is_up()) {
            no_wifi_s = 0;
        } else if (strlen(devcfg()->wifi_ssid) > 0 &&
                   ++no_wifi_s == SETUP_NO_WIFI_S) {
            open_setup("WiFi not reachable");
        }
    }
}

/*
 * One line per subsystem every 20 s. Without it a live-but-silent system and
 * a wedged one produce identical output: nothing.
 *
 * Its own task, not a FreeRTOS timer, and that is not fussiness. As a timer
 * callback this was the deepest thing on the shared timer service task --
 * measured at 440 bytes free of 2048, 21% headroom -- because it formats a
 * double, calls esp_wifi_sta_get_ap_info(), and calls ble_gap_conn_find(),
 * which takes the NimBLE host mutex. Reaching into three subsystems from a
 * task every other component also queues work on is the kind of coupling
 * that produces a stack overflow nobody can attribute. Priority 1: below
 * everything that matters, since nothing waits on a log line.
 */
static void heartbeat_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20000));
        char ble[128], net[80], up[80], ota[32];
        ble_scanner_status(ble, sizeof(ble));
        netlink_status(net, sizeof(net));
        uplink_status(up, sizeof(up));
        updater_status(ota, sizeof(ota));
        /* Same sample, over the network. The log line is only visible with a
         * cable attached, and this device is meant to run without one. */
        int bat = -1;
        ble_scanner_battery(&bat, NULL);
        int rssi = 0;
        ble_scanner_rssi(&rssi);
        int vbat = battery_read_mv();
        ESP_LOGI(TAG, "alive: %s | %s | %s | %s | vbat=%dmV", ble, net, up, ota, vbat);
        uplink_publish_health(ble, net, ota, bat, rssi, vbat, battery_status());
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    devcfg_load();

    led_init();
    wifi_lamp_init();
    buzzer_init();
    battery_init();

    /* Created here rather than in led_init(): its callback is the feedback
     * state machine, which is defined further down and needs the LED
     * primitives above it. */
    const esp_timer_create_args_t fargs = {
        .callback = fb_step, .name = "led_feedback",
    };
    ESP_ERROR_CHECK(esp_timer_create(&fargs, &s_fb_timer));
    static esp_timer_handle_t s_problem_timer;
    const esp_timer_create_args_t pargs = {
        .callback = led_problem_tick, .name = "led_problem",
    };
    ESP_ERROR_CHECK(esp_timer_create(&pargs, &s_problem_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_problem_timer, 5 * 1000 * 1000));

    /* Order matters only here: netlink creates the default event loop that
     * uplink registers on, and uplink waits for an IP before connecting. */
    updater_init(&s_updater_cb);

    netlink_start();
    {
        const esp_timer_create_args_t ra = { .callback = release_cmd_cb, .name = "sb_release" };
        ESP_ERROR_CHECK(esp_timer_create(&ra, &s_release_cmd_timer));
        s_ho_mux = xSemaphoreCreateMutex();
        s_boot_id = esp_random();
        const esp_timer_create_args_t ta = { .callback = ho_tick, .name = "sb_handover" };
        ESP_ERROR_CHECK(esp_timer_create(&ta, &s_ho_tick));
        ESP_ERROR_CHECK(esp_timer_start_periodic(s_ho_tick, 5 * 1000 * 1000));
        devcfg_handover_key(false);
    }
    portal_init(&s_portal_cb);
    if (strlen(devcfg()->wifi_ssid) == 0) {
        open_setup("no WiFi configured");
    }
    xTaskCreate(setup_task, "setup", 3072, NULL, 1, NULL);
    s_fm = devcfg()->fm_mode == 1;
    if (s_fm) {
        /* Filametrics instead of MQTT, never both: the MQTT client stays off,
         * which also frees its memory for the TLS connection. Everything stored
         * for MQTT is kept for when the mode is switched back. */
        const fmm_callbacks_t fcb = { .on_event = on_fm_event };
        fmmode_start(&fcb);
    } else {
        uplink_start(&s_uplink_cb);
    }

    BaseType_t ok = xTaskCreate(heartbeat_task, "heartbeat", 3072, NULL, 1,
                                NULL);
    ESP_ERROR_CHECK(ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    ble_scanner_start(&s_scanner_cb);
}
