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

#define LED_SEARCHING()  led_base(24, 10, 0)   /* amber */
#define LED_LINKED()     led_base(0, 0, 10)    /* dim blue idle */
#define LED_SCAN()       led_flash(0, 60, 0)   /* green flash: captured */
#define LED_LOST()       led_flash(80, 0, 0)   /* red flash: NOT captured */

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
    LED_SEARCHING();
}

/* ------------------------------------------------------------------ */
/* policy                                                              */

/* All three run on the NimBLE host task -- see ble_scanner.h. Nothing here
 * may block or touch flash. */

static void on_scan(const char *code, size_t len)
{
    /* Wake the radio before queueing, not after: the point is to have it
     * awake by the time a verdict comes back, and modem sleep otherwise
     * parks it until the next beacon. */
    netlink_boost();

    /* The return value is the whole point. A full queue means this scan is
     * gone, and an operator who sees the same green flash either way will
     * walk away believing it was captured -- which is the one failure this
     * project exists to prevent. Red says re-scan it. */
    if (uplink_publish_scan(code, len)) {
        LED_SCAN();
    } else {
        ESP_LOGE(TAG, "SCAN LOST -- uplink queue full");
        LED_LOST();
    }
}

static void on_link_up(void)
{
    LED_LINKED();
}

static void on_link_down(void)
{
    LED_SEARCHING();
}

static const ble_scanner_callbacks_t s_callbacks = {
    .on_scan = on_scan,
    .on_link_up = on_link_up,
    .on_link_down = on_link_down,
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
    uplink_start();

    BaseType_t ok = xTaskCreate(heartbeat_task, "heartbeat", 3072, NULL, 1,
                                NULL);
    ESP_ERROR_CHECK(ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    ble_scanner_start(&s_callbacks);
}
