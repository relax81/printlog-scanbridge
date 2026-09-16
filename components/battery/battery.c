#include "battery.h"

/* sdkconfig.h is not force-included; without this the #if below sees an
 * undefined macro, compiles the stub, and health reports "off" with the
 * feature enabled. Found that way. */
#include "sdkconfig.h"

#if CONFIG_BATTERY_SENSE

#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "scanbridge.bat";

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t         s_cali;
static adc_channel_t             s_chan;
static bool                      s_ok;
/* Why init stopped, for health. The console on this board cannot be relied
 * on, so a null reading has to come with its reason attached. */
static const char               *s_why = "not-initialised";

void battery_init(void)
{
    adc_unit_t unit;
    if (adc_oneshot_io_to_channel(CONFIG_BATTERY_ADC_GPIO, &unit, &s_chan)
        != ESP_OK) {
        ESP_LOGE(TAG, "GPIO%d is not an ADC pin", CONFIG_BATTERY_ADC_GPIO);
        s_why = "not-adc-pin"; return;
    }

    const gpio_config_t en = {
        .pin_bit_mask = 1ULL << CONFIG_BATTERY_EN_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&en) != ESP_OK) {
        ESP_LOGE(TAG, "enable pin GPIO%d failed", CONFIG_BATTERY_EN_GPIO);
        s_why = "enable-gpio"; return;
    }
    gpio_set_level(CONFIG_BATTERY_EN_GPIO, 0);

    const adc_oneshot_unit_init_cfg_t ucfg = { .unit_id = unit };
    if (adc_oneshot_new_unit(&ucfg, &s_adc) != ESP_OK) {
        ESP_LOGE(TAG, "ADC unit init failed");
        s_why = "adc-unit"; return;
    }
    /* 12 dB: full 0-3.3 V range, which the halved cell needs -- a 4.2 V
     * LiPo lands at 2.1 V on the pin. */
    const adc_oneshot_chan_cfg_t ccfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_oneshot_config_channel(s_adc, s_chan, &ccfg) != ESP_OK) {
        ESP_LOGE(TAG, "ADC channel config failed");
        s_why = "adc-channel"; return;
    }

    /* Calibration is not optional. The raw ADC on this family is nonlinear
     * enough that IDF ships per-chip curve-fitting for it, and a gauge that
     * is 150 mV off at the knee of a LiPo discharge curve is worse than none:
     * it reports plenty of charge right up until the device drops off the
     * broker. */
    const adc_cali_curve_fitting_config_t cal = {
        .unit_id = unit,
        .chan = s_chan,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    esp_err_t cerr = adc_cali_create_scheme_curve_fitting(&cal, &s_cali);
    if (cerr != ESP_OK) {
        /* Reported, not fatal: an uncalibrated reading labelled as such
         * beats none, but only because the label travels with it. */
        ESP_LOGW(TAG, "ADC calibration unavailable (%s); readings are raw",
                 esp_err_to_name(cerr));
        s_cali = NULL;
        s_why = (cerr == ESP_ERR_NOT_SUPPORTED) ? "raw:no-efuse-cal" : "raw:cal-failed";
    } else {
        s_why = "ok";
    }

    s_ok = true;
    ESP_LOGI(TAG, "battery sense on GPIO%d (ADC%d ch%d), enable GPIO%d, x%d.%02d",
             CONFIG_BATTERY_ADC_GPIO, unit + 1, s_chan, CONFIG_BATTERY_EN_GPIO,
             CONFIG_BATTERY_DIVIDER_X100 / 100, CONFIG_BATTERY_DIVIDER_X100 % 100);
}

int battery_read_mv(void)
{
    if (!s_ok) {
        return -1;
    }
    gpio_set_level(CONFIG_BATTERY_EN_GPIO, 1);
    /* The switch and the divider's RC need a moment; the datasheet says
     * microseconds, the wiki example waits longer, and 10 ms costs nothing
     * on a 20 s heartbeat. */
    vTaskDelay(pdMS_TO_TICKS(10));

    int64_t sum = 0;
    int good = 0;
    for (int i = 0; i < CONFIG_BATTERY_SAMPLES; i++) {
        int raw, mv;
        if (adc_oneshot_read(s_adc, s_chan, &raw) != ESP_OK) {
            continue;
        }
        if (s_cali != NULL) {
            if (adc_cali_raw_to_voltage(s_cali, raw, &mv) != ESP_OK) {
                continue;
            }
        } else {
            /* Nominal 12 dB full scale over 12 bits. Off by up to ~10%. */
            mv = raw * 3300 / 4095;
        }
        sum += mv;
        good++;
    }
    gpio_set_level(CONFIG_BATTERY_EN_GPIO, 0);

    if (good == 0) {
        return -1;
    }
    int pin_mv = (int)(sum / good);
    return pin_mv * CONFIG_BATTERY_DIVIDER_X100 / 100;
}

const char *battery_status(void)
{
    return s_why;
}

#else  /* !CONFIG_BATTERY_SENSE */

void battery_init(void) { }
int battery_read_mv(void) { return -1; }
const char *battery_status(void) { return "off"; }

#endif
