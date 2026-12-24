#include "buzzer.h"

#include <string.h>

#include "devcfg.h"
#include "sdkconfig.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "scanbridge.buzzer";

#define BUZZER_GPIO     (devcfg()->buzzer_gpio)
#define BUZZER_QUEUE    8
#define BUZZER_MAX_MS   1000    /* per beep or gap */
#define BUZZER_MAX_CNT  10
#define RTTTL_MAX_NOTES 64
#define RTTTL_MAX_MS    10000   /* one melody never plays longer than this */

typedef struct {
    uint16_t freq_hz;
    uint16_t on_ms;
    uint16_t off_ms;
    uint16_t post_ms;    /* pause after the whole item */
    uint8_t  count;
    uint16_t duty;       /* of 1023 (10 bit) */
    bool     falling;    /* each repeat 20% lower than the one before */
    bool     melody;     /* rtttl below instead of the numbers above */
    char     rtttl[104];
} beep_t;

static QueueHandle_t s_queue;
static bool          s_ok;

/* Built-in melodies in RTTTL, the old ring-tone text format. Notes without an
 * octave use the default one in the header; "p" is a pause. */
static const char *const MELODY[] = {
    [SND_HAPPY]   = "happy:d=8,o=6,b=200:c,e,g,2c7",
    [SND_SAD]     = "sad:d=4,o=6,b=100:e,d#,d,2c#",
    [SND_CHIME]   = "chime:d=4,o=6,b=160:g,2c7",
    [SND_ALARM]   = "alarm:d=16,o=6,b=200:a,e7,a,e7,a,e7,a,e7",
    [SND_FANFARE] = "fanfare:d=8,o=6,b=180:c,e,g,4c7,8p,g,2c7",
};

bool buzzer_available(void)
{
    return s_ok;
}

static void tone_on(uint32_t freq, uint32_t duty)
{
    ledc_set_freq(LEDC_LOW_SPEED_MODE, LEDC_TIMER_0, freq);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void tone_off(void)
{
    /* idle_level 0: the pin sits low, the transistor is off. */
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
}

static int rtttl_num(const char **p)
{
    int v = 0;
    while (**p >= '0' && **p <= '9') {
        v = v * 10 + (**p - '0');
        (*p)++;
    }
    return v;
}

static uint32_t note_freq(int semitone, int octave)
{
    static const uint16_t base[12] = { 262, 277, 294, 311, 330, 349, 370, 392,
                                       415, 440, 466, 494 };   /* octave 4 */
    uint32_t f = base[semitone];
    f = octave >= 4 ? f << (octave - 4) : f >> (4 - octave);
    return f < 200 ? 200 : (f > 8000 ? 8000 : f);
}

/* Plays "name:d=8,o=6,b=180:c,e,g,2c7". Anything it cannot read ends the
 * melody there; it never plays more than RTTTL_MAX_NOTES notes or
 * RTTTL_MAX_MS. */
static void play_rtttl(const char *s, uint32_t duty)
{
    s = strchr(s, ':');
    if (s == NULL) {
        return;
    }
    s++;
    int d = 4, o = 6, bpm = 63;
    while (*s != '\0' && *s != ':') {
        while (*s == ' ' || *s == ',') {
            s++;
        }
        char k = (char)(*s | 0x20);
        if (s[1] == '=') {
            const char *q = s + 2;
            int v = rtttl_num(&q);
            if (k == 'd') d = v; else if (k == 'o') o = v; else if (k == 'b') bpm = v;
        }
        while (*s != '\0' && *s != ',' && *s != ':') {
            s++;
        }
    }
    if (*s != ':' || bpm < 20 || bpm > 400 || o < 3 || o > 7 ||
        (d != 1 && d != 2 && d != 4 && d != 8 && d != 16 && d != 32)) {
        return;
    }
    s++;
    const uint32_t whole = 240000u / (uint32_t)bpm;
    uint32_t total = 0;
    for (int n = 0; n < RTTTL_MAX_NOTES && *s != '\0' && total < RTTTL_MAX_MS; n++) {
        while (*s == ' ' || *s == ',') {
            s++;
        }
        if (*s == '\0') {
            break;
        }
        int dur = rtttl_num(&s);
        if (dur == 0) {
            dur = d;
        }
        if (dur != 1 && dur != 2 && dur != 4 && dur != 8 && dur != 16 && dur != 32) {
            return;
        }
        char c = (char)(*s | 0x20);
        int semi;
        switch (c) {
        case 'c': semi = 0;  break;
        case 'd': semi = 2;  break;
        case 'e': semi = 4;  break;
        case 'f': semi = 5;  break;
        case 'g': semi = 7;  break;
        case 'a': semi = 9;  break;
        case 'b': semi = 11; break;
        case 'p': semi = -1; break;
        default:  return;
        }
        s++;
        if (*s == '#' && semi >= 0 && semi != 4 && semi != 11) {
            semi++;
            s++;
        }
        bool dotted = false;
        if (*s == '.') {
            dotted = true;
            s++;
        }
        int oct = o;
        if (*s >= '3' && *s <= '8') {
            oct = *s - '0';
            s++;
        }
        if (*s == '.') {
            dotted = true;
            s++;
        }
        uint32_t ms = whole / (uint32_t)dur;
        if (dotted) {
            ms = ms * 3 / 2;
        }
        total += ms;
        if (semi < 0) {
            vTaskDelay(pdMS_TO_TICKS(ms));
        } else {
            tone_on(note_freq(semi, oct), duty);
            vTaskDelay(pdMS_TO_TICKS(ms * 9 / 10));
            tone_off();
            vTaskDelay(pdMS_TO_TICKS(ms / 10 + 1));
        }
    }
    tone_off();
}

static void buzzer_task(void *arg)
{
    (void)arg;
    beep_t b;
    for (;;) {
        if (xQueueReceive(s_queue, &b, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (b.melody) {
            play_rtttl(b.rtttl, b.duty);
        } else {
            uint32_t f = b.freq_hz;
            for (uint8_t i = 0; i < b.count; i++) {
                tone_on(f, b.duty);
                if (b.falling) {
                    f = f * 4 / 5;
                    if (f < 200) {
                        f = 200;
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(b.on_ms));
                tone_off();
                if (i + 1 < b.count && b.off_ms > 0) {
                    vTaskDelay(pdMS_TO_TICKS(b.off_ms));
                }
            }
        }
        if (b.post_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(b.post_ms));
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
        .duty_resolution = LEDC_TIMER_10_BIT,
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
        xTaskCreate(buzzer_task, "buzzer", 3072, NULL, 1, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the buzzer task; no sound");
        return;
    }
    s_ok = true;
    ESP_LOGI(TAG, "buzzer on GPIO%d", BUZZER_GPIO);
}

/* Volume is the PWM duty. The setup page gives 1..100; the slider is squared
 * so its lower half covers the small duties finely, and 100 is `max_pct`
 * percent duty (the "maximum drive" setting). Which duty is loudest depends on
 * the buzzer, its circuit and the pitch and is not necessarily 50 %: a coil
 * buzzer with a flyback diode answers to the harmonics of the pulse, not just
 * to its width. The page lets you compare steps by ear. */
static uint16_t duty_for(int vol, int max_pct)
{
    if (vol < 1) {
        vol = 1;
    } else if (vol > 100) {
        vol = 100;
    }
    if (max_pct < 5) {
        max_pct = 5;
    } else if (max_pct > 50) {
        max_pct = 50;
    }
    int maxd = 1023 * max_pct / 100;
    int d = maxd * vol * vol / 10000;
    return (uint16_t)(d < 1 ? 1 : d);
}

static bool queue_sound(int sound, int freq, int vol, int max_pct, const char *rtttl)
{
    if (!s_ok || sound <= SND_OFF || sound >= SND_COUNT) {
        return false;
    }
    beep_t b = { .freq_hz = (uint16_t)freq, .duty = duty_for(vol, max_pct) };
    switch (sound) {
    case SND_SHORT:   b.on_ms = 400; b.off_ms = 0;   b.count = 1; break;
    case SND_DOUBLE:  b.on_ms = 180; b.off_ms = 120; b.count = 2; break;
    case SND_TRIPLE:  b.on_ms = 180; b.off_ms = 120; b.count = 3; break;
    case SND_FALLING: b.on_ms = 150; b.off_ms = 60;  b.count = 3; b.falling = true; break;
    case SND_CUSTOM:
        if (rtttl == NULL || rtttl[0] == '\0') {
            return false;
        }
        b.melody = true;
        strlcpy(b.rtttl, rtttl, sizeof(b.rtttl));
        break;
    default:
        b.melody = true;
        strlcpy(b.rtttl, MELODY[sound], sizeof(b.rtttl));
        break;
    }
    return xQueueSend(s_queue, &b, 0) == pdTRUE;
}

int buzzer_sound_by_name(const char *name)
{
    static const char *const names[SND_COUNT] = {
        [SND_OFF] = "off", [SND_SHORT] = "short", [SND_DOUBLE] = "double",
        [SND_TRIPLE] = "triple", [SND_FALLING] = "falling", [SND_HAPPY] = "happy",
        [SND_SAD] = "sad", [SND_CHIME] = "chime", [SND_ALARM] = "alarm",
        [SND_FANFARE] = "fanfare", [SND_CUSTOM] = "custom",
    };
    for (int i = 0; i < SND_COUNT; i++) {
        if (name != NULL && strcmp(name, names[i]) == 0) {
            return i;
        }
    }
    return -1;
}

void buzzer_event(int ev)
{
    const devcfg_t *c = devcfg();
    if (!c->buzzer_on || ev < 0 || ev >= BEV_COUNT) {
        return;
    }
    queue_sound(c->snd[ev], c->buzzer_freq, c->buzzer_vol, c->buzzer_max, c->rtttl);
}

void buzzer_play_error(void)
{
    buzzer_event(BEV_ERROR);
}

void buzzer_sound(int sound, const char *rtttl)
{
    const devcfg_t *c = devcfg();
    if (c->buzzer_on) {
        queue_sound(sound, c->buzzer_freq, c->buzzer_vol, c->buzzer_max, rtttl);
    }
}

void buzzer_preview(int sound, int freq, int vol, int max_pct, const char *rtttl)
{
    queue_sound(sound, freq, vol, max_pct, rtttl);   /* plays even when switched off */
}

void buzzer_compare(int freq)
{
    static const uint8_t pct[6] = { 8, 12, 16, 25, 33, 50 };
    if (!s_ok) {
        return;
    }
    for (int i = 0; i < 6; i++) {
        beep_t b = {
            .freq_hz = (uint16_t)freq, .on_ms = 350, .count = 1, .post_ms = 300,
            .duty = (uint16_t)(1023 * pct[i] / 100),
        };
        if (xQueueSend(s_queue, &b, 0) != pdTRUE) {
            return;
        }
    }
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
        .duty    = duty_for(devcfg()->buzzer_vol, devcfg()->buzzer_max),
    };
    if (!devcfg()->buzzer_on) {
        return;
    }
    if (xQueueSend(s_queue, &b, 0) != pdTRUE) {
        ESP_LOGW(TAG, "buzzer busy; beep dropped");
    }
}
