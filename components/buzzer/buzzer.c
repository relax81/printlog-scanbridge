#include "buzzer.h"

#include "devcfg.h"
#include "sdkconfig.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "scanbridge.buzzer";

#define BUZZER_GPIO     (devcfg()->buzzer_gpio)
#define BUZZER_QUEUE    4
#define BUZZER_MAX_MS   1000    /* per beep or gap */
#define BUZZER_MAX_CNT  10

typedef struct {
    uint16_t freq_hz;
    uint16_t on_ms;
    uint16_t off_ms;
    uint8_t  count;
} beep_t;

static QueueHandle_t s_queue;
static bool          s_ok;

bool buzzer_available(void)
{
    return s_ok;
}

static void tone_on(uint32_t freq)
{
    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, freq);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 128);   /* 50% of 8 bit */
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void tone_off(void)
{
    /* idle_level 0: the pin sits low, the transistor is off. */
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
}

static void buzzer_task(void *arg)
{
    (void)arg;
    beep_t b;
    for (;;) {
        if (xQueueReceive(s_queue, &b, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        for (uint8_t i = 0; i < b.count; i++) {
            tone_on(b.freq_hz);
            vTaskDelay(pdMS_TO_TICKS(b.on_ms));
            tone_off();
            if (i + 1 < b.count && b.off_ms > 0) {
                vTaskDelay(pdMS_TO_TICKS(b.off_ms));
            }
        }
    }
}

void buzzer_init(void)
{
    if (BUZZER_GPIO < 0) {
        ESP_LOGI(TAG, "no buzzer configured; beep requests are ignored");
        return;
    }

    ledc_timer_config_t t = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 2000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_channel_config_t c = {
        .gpio_num = BUZZER_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    if (ledc_timer_config(&t) != ESP_OK || ledc_channel_config(&c) != ESP_OK) {
        ESP_LOGE(TAG, "LEDC setup failed on GPIO%d; no sound", BUZZER_GPIO);
        return;
    }

    s_queue = xQueueCreate(BUZZER_QUEUE, sizeof(beep_t));
    if (s_queue == NULL ||
        xTaskCreate(buzzer_task, "buzzer", 2048, NULL, 1, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the buzzer task; no sound");
        return;
    }
    s_ok = true;
    ESP_LOGI(TAG, "buzzer on GPIO%d", BUZZER_GPIO);
}

void buzzer_play(uint16_t freq_hz, uint16_t on_ms, uint16_t off_ms,
                 uint8_t count)
{
    if (!s_ok) {
        return;
    }
    beep_t b = {
        .freq_hz = freq_hz < 200 ? 200 : (freq_hz > 8000 ? 8000 : freq_hz),
        .on_ms   = on_ms < 10 ? 10 : (on_ms > BUZZER_MAX_MS ? BUZZER_MAX_MS : on_ms),
        .off_ms  = off_ms > BUZZER_MAX_MS ? BUZZER_MAX_MS : off_ms,
        .count   = count < 1 ? 1 : (count > BUZZER_MAX_CNT ? BUZZER_MAX_CNT : count),
    };
    if (xQueueSend(s_queue, &b, 0) != pdTRUE) {
        ESP_LOGW(TAG, "buzzer busy; beep dropped");
    }
}
