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
#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "nvs_flash.h"

#include "ble_scanner.h"
#include "netlink.h"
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
#define LED_GPIO      48
#define LED_PULSE_US  120000

static led_strip_handle_t s_led;
static esp_timer_handle_t s_led_off_timer;
/* Pulses fire from the NimBLE host task, the return-to-base from the
 * esp_timer task; the led_strip RMT backend is not safe against overlap. */
static SemaphoreHandle_t s_led_lock;
static uint8_t s_base_r, s_base_g, s_base_b;

static void led_show(uint8_t r, uint8_t g, uint8_t b)
{
    if (s_led == NULL) {
        return;
    }
    xSemaphoreTake(s_led_lock, portMAX_DELAY);
    led_strip_set_pixel(s_led, 0, r, g, b);
    led_strip_refresh(s_led);
    xSemaphoreGive(s_led_lock);
}

static void led_base(uint8_t r, uint8_t g, uint8_t b)
{
    s_base_r = r; s_base_g = g; s_base_b = b;
    led_show(r, g, b);
}

static void led_return(void *arg)
{
    (void)arg;
    led_show(s_base_r, s_base_g, s_base_b);
}

static void led_flash(uint8_t r, uint8_t g, uint8_t b)
{
    led_show(r, g, b);
    esp_timer_stop(s_led_off_timer);
    esp_timer_start_once(s_led_off_timer, LED_PULSE_US);
}

#define LED_READY()      led_base(0, 0, 10)    /* dim blue: can answer */
#define LED_NOTREADY()   led_base(24, 10, 0)   /* amber: cannot answer */
#define LED_REJECTED()   led_base(60, 0, 0)    /* red, latched */
#define LED_ACCEPTED()   led_flash(0, 90, 0)   /* bright green pulse */
#define LED_SCAN()       led_flash(0, 60, 0)   /* green: sent, answer coming */
#define LED_HELD()       led_flash(70, 30, 0)  /* amber: no link, no answer */
#define LED_LOST()       led_flash(80, 0, 0)   /* red: gone */

static void led_init(void)
{
    led_strip_config_t cfg = {
        .strip_gpio_num = LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_RGB,
    };
    led_strip_rmt_config_t rmt = { .resolution_hz = 10 * 1000 * 1000 };
    if (led_strip_new_rmt_device(&cfg, &rmt, &s_led) != ESP_OK) {
        ESP_LOGW(TAG, "LED init failed (continuing without)");
        s_led = NULL;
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
        s_led = NULL;
        return;
    }
    LED_NOTREADY();
}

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
static volatile bool s_uplink_up;
/* Cleared by the next scan: a rejection has to survive being glanced away
 * from, or the one event that must not be missed is the one that fades. */
static volatile bool s_rejected;

static void refresh_ready_led(void)
{
    if (s_rejected) {
        return;   /* a latched rejection outranks readiness */
    }
    if (s_scanner_up && s_uplink_up) {
        LED_READY();
    } else {
        LED_NOTREADY();
    }
}

static void on_scan(const char *code, size_t len)
{
    /* A new scan clears the previous rejection: the operator has moved on to
     * the next item, and a red left over from the last one would be read as a
     * verdict on this one. */
    if (s_rejected) {
        s_rejected = false;
        refresh_ready_led();
    }

    /* Wake the radio before queueing, not after: the point is to have it
     * awake by the time a verdict comes back, and modem sleep otherwise
     * parks it until the next beacon. */
    netlink_boost();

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
    switch (uplink_publish_scan(code, len)) {
    case UPLINK_SENT:
        LED_SCAN();
        break;
    case UPLINK_HELD:
        ESP_LOGW(TAG, "scan held -- no uplink, no verdict until it returns");
        LED_HELD();
        break;
    case UPLINK_DROPPED:
        ESP_LOGE(TAG, "SCAN LOST -- rescan it");
        LED_LOST();
        break;
    }
}

static void on_link_up(void)
{
    s_scanner_up = true;
    refresh_ready_led();
}

static void on_link_down(void)
{
    s_scanner_up = false;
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
 * Two tiers, deliberately: the scan already flashed green when it went out,
 * which is the immediate "captured" cue an operator needs so they do not
 * double-scan while waiting. This is the second tier -- the answer -- and it
 * arrives 40 ms to 400 ms later depending on the network.
 *
 * Accept fades on its own; reject latches. A missed acceptance costs nothing.
 * A missed rejection puts a bad item through, which is the failure the whole
 * accept/reject loop exists to prevent.
 */
static void on_verdict(bool accepted, const char *reason, size_t reason_len)
{
    if (accepted) {
        ESP_LOGI(TAG, "ACCEPTED");
        LED_ACCEPTED();
    } else {
        ESP_LOGE(TAG, "REJECTED: %.*s", reason ? (int)reason_len : 1,
                 reason ? reason : "-");
        s_rejected = true;
        LED_REJECTED();
    }
}

static void on_uplink_up(void)
{
    s_uplink_up = true;
    refresh_ready_led();
}

static void on_uplink_down(void)
{
    s_uplink_up = false;
    refresh_ready_led();
}

static const uplink_callbacks_t s_uplink_cb = {
    .on_verdict = on_verdict,
    .on_up = on_uplink_up,
    .on_down = on_uplink_down,
};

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
        char ble[64], net[80], up[80];
        ble_scanner_status(ble, sizeof(ble));
        netlink_status(net, sizeof(net));
        uplink_status(up, sizeof(up));
        ESP_LOGI(TAG, "alive: %s | %s | %s", ble, net, up);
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

    led_init();

    /* Order matters only here: netlink creates the default event loop that
     * uplink registers on, and uplink waits for an IP before connecting. */
    netlink_start();
    uplink_start(&s_uplink_cb);

    BaseType_t ok = xTaskCreate(heartbeat_task, "heartbeat", 3072, NULL, 1,
                                NULL);
    ESP_ERROR_CHECK(ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    ble_scanner_start(&s_scanner_cb);
}
