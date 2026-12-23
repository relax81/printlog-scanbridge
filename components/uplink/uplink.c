#include "devcfg.h"
#include "uplink.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
/* Order matters and is not obvious: these two headers include each other, so
 * whichever is named first has its guard set and the second one's types are
 * still undefined when the first one uses them. mqtt_client.h has to lead. */
#include "mqtt_client.h"
#include "mqtt5_client.h"
#include "cJSON.h"
#include "nvs.h"


static const char *TAG = "scanbridge.mqtt";

#define TOPIC_MAX   96
#define ID_MAX      24

/*
 * Sequence numbers must never repeat, including across a power cut, or the
 * backend's dedupe turns into silent data loss. Committing one to flash per
 * scan would be both slow and hard on the part, so a block is reserved at a
 * time: NVS holds the first sequence number NOT yet handed out, and is only
 * written when a block runs dry. A reboot therefore skips whatever was left
 * in the current block -- gaps are fine, reuse is not.
 */
#define SEQ_BLOCK   100
#define NVS_NS      "sb_mqtt"
#define NVS_KEY_SEQ "seq"

/* No sequence number here: it is assigned by the publisher task, not at
 * enqueue time. next_seq() commits to NVS once per block, and uplink_publish_scan
 * runs on the NimBLE host task -- so allocating there put a flash erase in the
 * BLE path every hundredth scan, which is exactly what this queue exists to
 * prevent. Numbering at publish also keeps next_seq() single-threaded. */
typedef struct {
    int64_t  uptime_ms;
    uint16_t len;
    char     code[];
} scan_item_t;

static char                  s_id[ID_MAX];
static char                  s_topic_scan[TOPIC_MAX];
static char                  s_topic_status[TOPIC_MAX];
static char                  s_topic_config[TOPIC_MAX];
static char                  s_topic_verdict[TOPIC_MAX];
static char                  s_topic_health[TOPIC_MAX];

static esp_mqtt_client_handle_t s_client;
static QueueHandle_t         s_queue;

/* Set by the MQTT event task, acted on by the publisher task. All publishing
 * happens on that one task on purpose: MQTT 5's set-property-then-publish pair
 * is client-global and not atomic, so two publishing callers can steal each
 * other's properties. A mutex would fix that and introduce a deadlock -- the
 * event handler runs on esp-mqtt's own task, which holds an internal API lock
 * that esp_mqtt_client_publish() also wants. One publisher, no lock. */
static volatile bool         s_need_status;
static uplink_callbacks_t    s_cb;

/*
 * Connecting to the broker is a bounded operation: measured at ~40 ms once an
 * IP exists. If it has not happened in CONFIG_UPLINK_CONNECT_TIMEOUT_S then
 * something is wrong that esp-mqtt's own backoff is not resolving -- a moved
 * broker, a wrong URI, a firewall -- and the device would otherwise sit
 * looking healthy while delivering nothing.
 *
 * This reports and prods; it deliberately does not reboot. The scan queue
 * lives in RAM, so restarting to fix an unreachable broker would discard
 * exactly the scans that could not be sent. Recovery by reboot has to wait
 * for a queue that survives one.
 *
 * Zero means we are not waiting on anything.
 */
static int64_t               s_connect_due_us;
static uint32_t              s_connect_stalls;
static int64_t               s_down_since_us;
static volatile bool         s_up;
static volatile bool         s_enabled;
static bool                  s_started;
static uint32_t              s_sent;
static uint32_t              s_dropped;

/* Scans awaiting a verdict, so the round trip can be timed rather than
 * guessed at. Small and circular: if the backend never answers, the entry is
 * simply overwritten by a later scan. Nothing depends on it beyond the log. */
#define PENDING_MAX  16
static struct {
    uint32_t seq;
    int64_t  sent_us;
} s_pending[PENDING_MAX];
static uint8_t               s_pending_next;
static uint32_t              s_verdicts;
static uint32_t              s_verdict_ms_total;

static uint32_t              s_seq;        /* next to hand out */
static uint32_t              s_seq_limit;  /* first not yet reserved */

/* ------------------------------------------------------------------ */
/* identity and sequence                                               */

static void make_identity(void)
{
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_id, sizeof(s_id), "scanbridge-%02x%02x%02x", mac[3], mac[4], mac[5]);

    snprintf(s_topic_scan,   sizeof(s_topic_scan),   "scanbridge/%s/scan",   s_id);
    snprintf(s_topic_status, sizeof(s_topic_status), "scanbridge/%s/status", s_id);
    snprintf(s_topic_config, sizeof(s_topic_config), "scanbridge/%s/config", s_id);
    snprintf(s_topic_verdict, sizeof(s_topic_verdict), "scanbridge/%s/verdict", s_id);
    snprintf(s_topic_health,  sizeof(s_topic_health),  "scanbridge/%s/health",  s_id);
}

static void reserve_seq_block(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        /* Without persistence the counter still rises within this boot, so
         * publishing continues; the backend just cannot dedupe across a
         * reboot. Worth a loud line rather than a silent downgrade. */
        ESP_LOGE(TAG, "no NVS: sequence numbers will restart on reboot");
        s_seq_limit = s_seq + SEQ_BLOCK;
        return;
    }
    uint32_t stored = 0;
    nvs_get_u32(h, NVS_KEY_SEQ, &stored);
    if (stored < s_seq) {
        stored = s_seq;
    }
    s_seq = stored;
    s_seq_limit = stored + SEQ_BLOCK;

    /* Checked, because an unnoticed failure here is the worst outcome this
     * module has: the reservation would advance in RAM only, the next boot
     * would read the last stored limit, and numbers already published would
     * be handed out again. The backend dedupes those into silent data loss --
     * exactly what the sequence exists to prevent. */
    esp_err_t err = nvs_set_u32(h, NVS_KEY_SEQ, s_seq_limit);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SEQUENCE NOT PERSISTED (%s): a reboot will reuse "
                      "numbers from %" PRIu32, esp_err_to_name(err), s_seq);
    }
    nvs_close(h);
}

static uint32_t next_seq(void)
{
    if (s_seq >= s_seq_limit) {
        reserve_seq_block();
    }
    return s_seq++;
}

/* ------------------------------------------------------------------ */
/* payload                                                             */

/*
 * Barcodes are arbitrary bytes as far as we are concerned -- the payload is
 * whatever was printed on the label, and a quote or a backslash in it would
 * produce malformed JSON that the backend silently mis-parses. Escape per
 * RFC 8259 and drop anything unprintable rather than emitting a raw control
 * character. Returns false if the destination was too small, which is better
 * than publishing a truncated code that looks like a different product.
 */
static bool json_escape(const char *in, size_t len, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)in[i];
        const char *esc = NULL;
        char buf[7];

        switch (c) {
        case '"':  esc = "\\\""; break;
        case '\\': esc = "\\\\"; break;
        case '\n': esc = "\\n";  break;
        case '\r': esc = "\\r";  break;
        case '\t': esc = "\\t";  break;
        default:
            if (c < 0x20 || c == 0x7f) {
                snprintf(buf, sizeof(buf), "\\u%04x", c);
                esc = buf;
            }
            break;
        }

        if (esc) {
            size_t n = strlen(esc);
            if (o + n >= cap) {
                return false;
            }
            memcpy(out + o, esc, n);
            o += n;
        } else {
            if (o + 1 >= cap) {
                return false;
            }
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
    return true;
}

static void pending_add(uint32_t seq)
{
    /* Timestamp first, sequence last. The ring is written by the publisher
     * task and read by the esp-mqtt event task; with seq written first, a
     * verdict arriving in between would match the new sequence against the
     * previous occupant's timestamp and report a round trip seconds wrong.
     * seq is the validity marker, so it is published last. */
    s_pending[s_pending_next].sent_us = esp_timer_get_time();
    s_pending[s_pending_next].seq = seq;
    s_pending_next = (s_pending_next + 1) % PENDING_MAX;
}

/* Returns the round trip in ms, or -1 if the sequence number is not one we
 * are still holding -- a late verdict, or a duplicate. */
static int32_t pending_take(uint32_t seq)
{
    for (int i = 0; i < PENDING_MAX; i++) {
        if (s_pending[i].sent_us != 0 && s_pending[i].seq == seq) {
            int32_t ms = (int32_t)((esp_timer_get_time() - s_pending[i].sent_us)
                                   / 1000);
            s_pending[i].sent_us = 0;
            return ms;
        }
    }
    return -1;
}

/*
 * Why the last boot happened, in a word.
 *
 * A panic reboots with a zero-second delay and prints a backtrace to a serial
 * console nobody is attached to, so in the field every reset looks identical:
 * the device was there, then it was there again. Putting the reason in the
 * retained status topic means scanbridge-watch shows it, and a brownout, a
 * panic and a deliberate restart stop being the same event.
 *
 * Especially worth having on a battery device: a brownout says the supply is
 * the problem, and no amount of firmware reading will tell you that otherwise.
 */
static const char *reset_reason_str(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "poweron";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "int_wdt";
    case ESP_RST_TASK_WDT:  return "task_wdt";
    case ESP_RST_WDT:       return "other_wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "sdio";
    case ESP_RST_USB:       return "usb";
    case ESP_RST_JTAG:      return "jtag";
    default:                return "unknown";
    }
}

/* ------------------------------------------------------------------ */
/* publisher                                                           */

static void publish_status(bool online)
{
    char msg[192];
    const esp_app_desc_t *app = esp_app_get_description();

    snprintf(msg, sizeof(msg),
             "{\"state\":\"%s\",\"id\":\"%s\",\"ver\":\"%s\","
             "\"uptime_ms\":%lld,\"reset\":\"%s\"}",
             online ? "online" : "offline", s_id, app->version,
             esp_timer_get_time() / 1000, reset_reason_str());

    /* Retained, so a subscriber that connects later still learns the device
     * exists and what state it is in. The offline copy is registered as the
     * will, so this same topic carries the answer whether the device said
     * goodbye or simply vanished. */
    /* Explicitly empty rather than inheriting whatever was last set. */
    esp_mqtt5_publish_property_config_t none = { 0 };
    esp_mqtt5_client_set_publish_property(s_client, &none);
    esp_mqtt_client_publish(s_client, s_topic_status, msg, 0, 1, 1);
}

/* Called from the publisher task, which already wakes every 250 ms. No timer
 * and no cross-task API calls: prodding the client from the esp_timer task
 * would reach for the same lock esp-mqtt holds while dispatching events. */
static void check_broker_progress(void)
{
    if (s_up || s_connect_due_us == 0) {
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now < s_connect_due_us) {
        return;
    }

    s_connect_stalls++;
    ESP_LOGE(TAG, "no broker connection for %llds (attempt %" PRIu32 ") -- "
                  "check %s is reachable; forcing a reconnect",
             (now - s_down_since_us) / 1000000, s_connect_stalls,
             devcfg()->mqtt_uri);

    esp_err_t err = esp_mqtt_client_reconnect(s_client);
    if (err != ESP_OK) {
        /* Expected while an attempt is already in flight; not a failure. */
        ESP_LOGD(TAG, "reconnect: %s", esp_err_to_name(err));
    }
    /* Re-arm rather than latch, so the message repeats at a known rate
     * instead of once. */
    s_connect_due_us = now +
        (int64_t)CONFIG_UPLINK_CONNECT_TIMEOUT_S * 1000000;
}

static void pump_status(void)
{
    if (s_need_status && s_up) {
        s_need_status = false;
        publish_status(true);
    }
}

static void publisher_task(void *arg)
{
    (void)arg;
    char payload[768];
    char escaped[512];

    for (;;) {
        pump_status();
        check_broker_progress();

        scan_item_t *item;
        /* Timed, not indefinite: this wait doubles as the poll for a pending
         * status publish. */
        if (xQueueReceive(s_queue, &item, pdMS_TO_TICKS(250)) != pdTRUE) {
            continue;
        }

        /* Hold the scan until there is somewhere to send it. Peeking would be
         * cleaner but FreeRTOS queues cannot un-receive, so the item stays on
         * the heap and this task simply waits. */
        while (!s_up) {
            vTaskDelay(pdMS_TO_TICKS(250));
        }

        /*
         * Drop what has gone stale rather than publishing it.
         *
         * This queue is a jitter buffer, not a store. A scan is only useful
         * while the operator is still standing at the item it came from: the
         * whole point is the accept/reject answer, and an answer to a scan
         * from ten minutes ago cannot be acted on by anyone. Publishing it
         * anyway is worse than dropping it -- the backend would process a
         * stale event as current, which is the same mistake the message
         * expiry interval exists to prevent at the broker.
         */
        int64_t age_ms = (esp_timer_get_time() / 1000) - item->uptime_ms;
        if (age_ms > (int64_t)CONFIG_UPLINK_MAX_SCAN_AGE_S * 1000) {
            ESP_LOGW(TAG, "dropping a scan held %llds -- too old to answer",
                     age_ms / 1000);
            s_dropped++;
            free(item);
            continue;
        }
        pump_status();   /* the link may have come back while we waited */

        if (!json_escape(item->code, item->len, escaped, sizeof(escaped))) {
            ESP_LOGE(TAG, "scan too long to encode, dropping");
            s_dropped++;
            free(item);
            continue;
        }

        /* Numbered here, on this task only, and only once there is a link to
         * send it on -- so a scan that waits out an outage keeps its place in
         * the ordering without burning a number per retry. */
        uint32_t seq = next_seq();

        int n = snprintf(payload, sizeof(payload),
                         "{\"seq\":%" PRIu32 ",\"id\":\"%s\","
                         "\"code\":\"%s\",\"uptime_ms\":%lld}",
                         seq, s_id, escaped, item->uptime_ms);

        /* MQTT 5 request/response. The backend learns where to reply and how
         * to label the reply, so a verdict is matched to its scan by the
         * protocol rather than by parsing it back out of the payload.
         * Correlation data is the sequence number, big-endian.
         *
         * Message expiry matters more than it looks: a scan that has sat in
         * the broker for an hour should be dropped, not delivered late and
         * acted on as though it were current. */
        uint32_t be_seq = __builtin_bswap32(seq);
        esp_mqtt5_publish_property_config_t props = {
            .payload_format_indicator = 1,   /* UTF-8, and it really is */
            .message_expiry_interval = CONFIG_UPLINK_SCAN_EXPIRY_S,
            .response_topic = s_topic_verdict,
            .correlation_data = (const char *)&be_seq,
            .correlation_data_len = sizeof(be_seq),
        };
        esp_mqtt5_client_set_publish_property(s_client, &props);

        /* QoS 1: at-least-once. Duplicates are handled by the sequence number
         * at the far end; a lost scan is not recoverable at all. */
        int mid = esp_mqtt_client_publish(s_client, s_topic_scan, payload, n,
                                          1, 0);
        if (mid < 0) {
            ESP_LOGW(TAG, "publish of seq %" PRIu32 " failed, retrying", seq);
            vTaskDelay(pdMS_TO_TICKS(500));
            /* Put it back at the front of the line rather than dropping it. */
            if (xQueueSendToFront(s_queue, &item, 0) != pdTRUE) {
                s_dropped++;
                free(item);
            }
            continue;
        }

        s_sent++;
        pending_add(seq);
        ESP_LOGI(TAG, "published seq %" PRIu32 " (%d bytes)", seq, n);
        free(item);
    }
}

/*
 * Every field is clamped, and that is the point rather than defensiveness for
 * its own sake. The device has no keyboard and no way to be rescued in the
 * field: a backend that sends blink=255 would produce something that looks
 * dead for a minute, and a brightness of 9999 would wrap to whatever the low
 * byte happened to be. Neither should be reachable from the network.
 */
#define FB_MAX_BLINK        10
#define FB_MAX_SUSTAIN_MS   60000

static uint8_t clamp_u8(double v, uint8_t hi)
{
    if (!(v > 0)) {         /* also catches NaN */
        return 0;
    }
    return v > hi ? hi : (uint8_t)v;
}

/* "#RRGGBB" only. Six hex digits after a hash, nothing else -- named colours
 * and shorthand would need a table the device has no reason to carry. */
static bool parse_hex_colour(const char *s, uint8_t *r, uint8_t *g, uint8_t *b)
{
    if (s == NULL || s[0] != '#' || strlen(s) != 7) {
        return false;
    }
    char *end = NULL;
    unsigned long v = strtoul(s + 1, &end, 16);
    if (end == NULL || *end != '\0') {
        return false;
    }
    *r = (v >> 16) & 0xff;
    *g = (v >> 8) & 0xff;
    *b = v & 0xff;
    return true;
}

static void parse_feedback(const cJSON *root, uplink_feedback_t *fb)
{
    uint8_t r, g, b;
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(root, "color");
    if (!cJSON_IsString(c) || !parse_hex_colour(c->valuestring, &r, &g, &b)) {
        /* Leave the amber default in place: a verdict whose colour we cannot
         * read is not a verdict we should render as if we could. */
        ESP_LOGW(TAG, "verdict has no usable colour; showing amber");
        return;
    }

    /* Brightness scales the colour here rather than at the LED, so the rest of
     * the firmware only ever deals in final RGB. Default 40% -- the panel is
     * viewed from inches away and full scale is genuinely unpleasant. */
    double pct = 40.0;
    const cJSON *br = cJSON_GetObjectItemCaseSensitive(root, "brightness");
    if (cJSON_IsNumber(br)) {
        pct = br->valuedouble;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
    }
    uint8_t sr = clamp_u8(r * pct / 100.0, 255);
    uint8_t sg = clamp_u8(g * pct / 100.0, 255);
    uint8_t sb = clamp_u8(b * pct / 100.0, 255);

    /*
     * A verdict must never render as darkness.
     *
     * "#000000", or any colour scaled to nothing by brightness 0, would leave
     * the LED off -- and held, since a latched verdict outranks the ready
     * state. A dark device is how a dead one looks, and the whole point of an
     * idle blue rather than off is that those two must not be confusable.
     * Found by sending brightness -50, which clamped to 0 exactly as designed
     * and produced a device that appeared broken.
     */
    if ((sr | sg | sb) == 0) {
        ESP_LOGW(TAG, "verdict renders as black; showing amber instead");
        return;   /* leaves the amber default in place */
    }

    fb->r = sr;
    fb->g = sg;
    fb->b = sb;

    const cJSON *bl = cJSON_GetObjectItemCaseSensitive(root, "blink");
    fb->blink = cJSON_IsNumber(bl) ? clamp_u8(bl->valuedouble, FB_MAX_BLINK) : 0;

    const cJSON *su = cJSON_GetObjectItemCaseSensitive(root, "sustain");
    fb->sustain_ms = 0;
    if (cJSON_IsNumber(su) && su->valuedouble > 0) {
        fb->sustain_ms = su->valuedouble > FB_MAX_SUSTAIN_MS
                       ? FB_MAX_SUSTAIN_MS : (uint32_t)su->valuedouble;
    }
}

/*
 * Beeps. "beep" is either a name or an object:
 *   "error" | "warn" | "info"
 *   {"freq":2000,"on":150,"off":100,"count":3}   (every field optional)
 * Names are only shorthand for numbers; the device attaches no meaning to
 * them. Anything unreadable is ignored: a malformed beep must not be able to
 * turn into noise.
 */
static bool parse_beep(const cJSON *b, uplink_beep_t *out)
{
    uplink_beep_t v = { .freq_hz = 2000, .on_ms = 150, .off_ms = 100, .count = 1 };

    if (cJSON_IsString(b)) {
        const char *n = b->valuestring;
        if (strcmp(n, "error") == 0) {
            v = (uplink_beep_t){ 1000, 300, 150, 3 };
        } else if (strcmp(n, "warn") == 0) {
            v = (uplink_beep_t){ 1800, 200, 120, 2 };
        } else if (strcmp(n, "info") == 0) {
            v = (uplink_beep_t){ 2500, 80, 0, 1 };
        } else {
            return false;
        }
    } else if (cJSON_IsObject(b)) {
        const cJSON *f;
        if (cJSON_IsNumber(f = cJSON_GetObjectItemCaseSensitive(b, "freq"))) {
            v.freq_hz = (uint16_t)(f->valuedouble < 200 ? 200 :
                        f->valuedouble > 8000 ? 8000 : f->valuedouble);
        }
        if (cJSON_IsNumber(f = cJSON_GetObjectItemCaseSensitive(b, "on"))) {
            v.on_ms = (uint16_t)(f->valuedouble < 10 ? 10 :
                      f->valuedouble > 1000 ? 1000 : f->valuedouble);
        }
        if (cJSON_IsNumber(f = cJSON_GetObjectItemCaseSensitive(b, "off"))) {
            v.off_ms = (uint16_t)(f->valuedouble < 0 ? 0 :
                       f->valuedouble > 1000 ? 1000 : f->valuedouble);
        }
        if (cJSON_IsNumber(f = cJSON_GetObjectItemCaseSensitive(b, "count"))) {
            v.count = (uint8_t)(f->valuedouble < 1 ? 1 :
                      f->valuedouble > 10 ? 10 : f->valuedouble);
        }
    } else {
        return false;
    }
    *out = v;
    return true;
}

static void maybe_beep(const cJSON *b)
{
    uplink_beep_t beep;
    if (b != NULL && s_cb.on_beep && parse_beep(b, &beep)) {
        s_cb.on_beep(&beep);
    }
}

/*
 * Beeps. "beep" is either a name or an object:
 *   "error" | "warn" | "info"
 *   {"freq":2000,"on":150,"off":100,"count":3}   (every field optional)
 * Names are only shorthand for numbers; the device attaches no meaning to
 * them. Anything unreadable is ignored: a malformed beep must not be able to
 * turn into noise.
 */
static bool parse_beep(const cJSON *b, uplink_beep_t *out)
{
    uplink_beep_t v = { .freq_hz = 2000, .on_ms = 150, .off_ms = 100, .count = 1 };

    if (cJSON_IsString(b)) {
        const char *n = b->valuestring;
        if (strcmp(n, "error") == 0) {
            v = (uplink_beep_t){ 1000, 300, 150, 3 };
        } else if (strcmp(n, "warn") == 0) {
            v = (uplink_beep_t){ 1800, 200, 120, 2 };
        } else if (strcmp(n, "info") == 0) {
            v = (uplink_beep_t){ 2500, 80, 0, 1 };
        } else {
            return false;
        }
    } else if (cJSON_IsObject(b)) {
        const cJSON *f;
        f = cJSON_GetObjectItemCaseSensitive(b, "freq");
        if (cJSON_IsNumber(f)) {
            v.freq_hz = (uint16_t)(f->valuedouble < 200 ? 200 :
                        f->valuedouble > 8000 ? 8000 : f->valuedouble);
        }
        f = cJSON_GetObjectItemCaseSensitive(b, "on");
        if (cJSON_IsNumber(f)) {
            v.on_ms = (uint16_t)(f->valuedouble < 10 ? 10 :
                      f->valuedouble > 1000 ? 1000 : f->valuedouble);
        }
        f = cJSON_GetObjectItemCaseSensitive(b, "off");
        if (cJSON_IsNumber(f)) {
            v.off_ms = (uint16_t)(f->valuedouble < 0 ? 0 :
                       f->valuedouble > 1000 ? 1000 : f->valuedouble);
        }
        f = cJSON_GetObjectItemCaseSensitive(b, "count");
        if (cJSON_IsNumber(f)) {
            v.count = (uint8_t)(f->valuedouble < 1 ? 1 :
                      f->valuedouble > 10 ? 10 : f->valuedouble);
        }
    } else {
        return false;
    }
    *out = v;
    return true;
}

static void maybe_beep(const cJSON *b)
{
    uplink_beep_t beep;
    if (b != NULL && s_cb.on_beep && parse_beep(b, &beep)) {
        s_cb.on_beep(&beep);
    }
}

/* ------------------------------------------------------------------ */
/* events                                                              */

static void on_mqtt_event(void *arg, esp_event_base_t base,
                          int32_t id, void *data)
{
    (void)arg; (void)base;
    esp_mqtt_event_handle_t e = data;

    switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
        s_up = true;
        s_connect_due_us = 0;
        if (s_cb.on_up) {
            s_cb.on_up();
        }
        if (s_connect_stalls > 0) {
            ESP_LOGW(TAG, "broker reachable again after %" PRIu32 " stalls",
                     s_connect_stalls);
            s_connect_stalls = 0;
        }
        ESP_LOGI(TAG, "connected as %s", s_id);
        /* Queued, not published here: publishing belongs to one task. */
        s_need_status = true;
        /* Retained config arrives immediately on subscribe, so there is no
         * request/response dance at startup. */
        esp_mqtt_client_subscribe(s_client, s_topic_config, 1);
        esp_mqtt_client_subscribe(s_client, s_topic_verdict, 1);
        break;

    case MQTT_EVENT_DISCONNECTED:
        /* Arm only on the transition out of a working connection, never on a
         * repeat. esp-mqtt raises DISCONNECTED for every failed attempt, so
         * re-arming here reset the clock roughly every 12 s and the deadline
         * could never be reached -- the watchdog was structurally unable to
         * fire in exactly the case it exists for. Caught by pointing it at an
         * unroutable address and watching the downtime counter go 8s, 3s,
         * 23s instead of climbing. */
        if (s_up) {
            s_down_since_us = esp_timer_get_time();
            s_connect_due_us = s_down_since_us +
                (int64_t)CONFIG_UPLINK_CONNECT_TIMEOUT_S * 1000000;
        }
        s_up = false;
        if (s_cb.on_down) {
            s_cb.on_down();
        }
        ESP_LOGW(TAG, "disconnected");
        break;

    case MQTT_EVENT_DATA:
        if (e->topic_len == (int)strlen(s_topic_verdict) &&
            strncmp(e->topic, s_topic_verdict, e->topic_len) == 0) {
            uint32_t seq = 0;
            if (e->property && e->property->correlation_data_len == 4) {
                memcpy(&seq, e->property->correlation_data, 4);
                seq = __builtin_bswap32(seq);
            }
            /*
             * The verdict is a rendering instruction, not a judgement. Parsed
             * with cJSON rather than a substring match because the payload
             * comes from a backend this firmware does not control, and
             * {"note":"color:green"} must not set a colour.
             *
             * The default is amber, latched: an unreadable verdict must not
             * resemble approval, and must not resemble a clean rejection
             * either. Those are different problems and an operator has to be
             * able to tell them apart.
             */
            uplink_feedback_t fb = {
                .r = 70, .g = 30, .b = 0,   /* amber */
                .blink = 0,
                .sustain_ms = 0,            /* latched */
            };

            cJSON *root = cJSON_ParseWithLength(e->data, e->data_len);
            if (root == NULL) {
                ESP_LOGE(TAG, "unparseable verdict; showing amber");
            } else {
                parse_feedback(root, &fb);
                maybe_beep(cJSON_GetObjectItemCaseSensitive(root, "beep"));
                cJSON_Delete(root);
            }
            if (s_cb.on_feedback) {
                s_cb.on_feedback(&fb);
            }

            int32_t ms = pending_take(seq);
            if (ms >= 0) {
                s_verdicts++;
                s_verdict_ms_total += (uint32_t)ms;
                ESP_LOGI(TAG, "verdict for seq %" PRIu32 " after %" PRId32
                              " ms: %.*s", seq, ms, e->data_len, e->data);
            } else {
                /* Not one we are still holding: a second verdict for a scan
                 * the broker redelivered under QoS 1, or one that arrived
                 * after the ring wrapped. Printing the sentinel as a duration
                 * produced "after -1 ms", which reads like a measurement. */
                ESP_LOGI(TAG, "verdict for seq %" PRIu32 " (duplicate or "
                              "late): %.*s", seq, e->data_len, e->data);
            }
        } else if (e->topic_len == (int)strlen(s_topic_config) &&
                   strncmp(e->topic, s_topic_config, e->topic_len) == 0) {
            /*
             * Parsed with cJSON, like the verdict and for the same reason:
             * this arrives from off-device and a substring match would let
             * {"note":"cmd:ota"} start a firmware download. Nothing here is
             * authenticated -- see decisions.md -- so anyone on the LAN can
             * send this. That is the same exposure as forging a scan, and it
             * closes with the same provisioning flow.
             */
            ESP_LOGI(TAG, "config: %.*s", e->data_len, e->data);

            cJSON *root = cJSON_ParseWithLength(e->data, e->data_len);
            if (root == NULL) {
                ESP_LOGW(TAG, "unparseable config; ignoring");
                break;
            }
            const cJSON *cmd = cJSON_GetObjectItemCaseSensitive(root, "cmd");
            if (cJSON_IsString(cmd) && strcmp(cmd->valuestring, "ota") == 0) {
                const cJSON *url = cJSON_GetObjectItemCaseSensitive(root, "url");
                const cJSON *sha = cJSON_GetObjectItemCaseSensitive(root, "sha256");
                if (!cJSON_IsString(url) || url->valuestring[0] == '\0') {
                    ESP_LOGW(TAG, "ota request with no url; ignoring");
                } else if (s_cb.on_ota) {
                    s_cb.on_ota(url->valuestring,
                                cJSON_IsString(sha) ? sha->valuestring : NULL);
                }
            } else if (cJSON_IsString(cmd) && strcmp(cmd->valuestring, "beep") == 0) {
                /* {"cmd":"beep","beep":"error"} -- same "beep" value as in a
                 * verdict, for problems that are not an answer to a scan. */
                maybe_beep(cJSON_GetObjectItemCaseSensitive(root, "beep"));
            } else {
                ESP_LOGW(TAG, "config: no command I understand");
            }
            cJSON_Delete(root);
        }
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "error: transport %d",
                 e->error_handle ? e->error_handle->error_type : -1);
        break;

    default:
        break;
    }
}

/*
 * The client is not started until there is an IP.
 *
 * Starting it at boot means one guaranteed-doomed connect attempt before WiFi
 * has associated, and esp-mqtt then sits out its 10 s reconnect backoff -- so
 * a device whose network was up at 1.8 s did not reach the broker until 15.4 s,
 * for no reason but the order of two function calls. It also put a spurious
 * transport error in the log on every single boot, which is exactly the kind
 * of routine noise that trains people to ignore real errors.
 */
static void on_got_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id; (void)data;

    if (s_client == NULL || s_started) {
        return;
    }
    s_started = true;
    s_down_since_us = esp_timer_get_time();
    s_connect_due_us = s_down_since_us +
        (int64_t)CONFIG_UPLINK_CONNECT_TIMEOUT_S * 1000000;
    esp_err_t serr = esp_mqtt_client_start(s_client);
    if (serr != ESP_OK) {
        /* Runtime path -- this fires from the IP event handler, and aborting
         * the device because the client would not start is worse than
         * carrying on with the scan queue intact and complaining. */
        ESP_LOGE(TAG, "client start failed: %s; scans will queue",
                 esp_err_to_name(serr));
        s_started = false;
    }
}

/* ------------------------------------------------------------------ */

void uplink_start(const uplink_callbacks_t *cb)
{
    if (cb != NULL) {
        s_cb = *cb;
    }

    if (strlen(devcfg()->mqtt_uri) == 0) {
        ESP_LOGW(TAG, "no broker configured, scans stay on the console");
        return;
    }

    make_identity();
    reserve_seq_block();

    s_queue = xQueueCreate(CONFIG_UPLINK_QUEUE_DEPTH, sizeof(scan_item_t *));
    if (s_queue == NULL) {
        ESP_LOGE(TAG, "no memory for the scan queue, MQTT disabled");
        return;
    }

    char will[192];
    const esp_app_desc_t *app = esp_app_get_description();
    snprintf(will, sizeof(will),
             "{\"state\":\"offline\",\"id\":\"%s\",\"ver\":\"%s\","
             "\"reset\":\"%s\"}",
             s_id, app->version, reset_reason_str());

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = devcfg()->mqtt_uri,
        .session.protocol_ver = MQTT_PROTOCOL_V_5,
        .credentials.client_id = s_id,
        .credentials.username = strlen(devcfg()->mqtt_user) ? devcfg()->mqtt_user : NULL,
        .credentials.authentication.password = strlen(devcfg()->mqtt_pass) ? devcfg()->mqtt_pass : NULL,
        .session.keepalive = 30,
        .session.last_will = {
            .topic = s_topic_status,
            .msg = will,
            .msg_len = (int)strlen(will),
            .qos = 1,
            .retain = 1,
        },
    };

    s_client = esp_mqtt_client_init(&cfg);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "client init failed");
        return;
    }

    /* The two properties that change behaviour rather than just bytes:
     *
     * will_delay_interval stops presence flapping. Without it the broker
     * publishes the offline notice the instant the TCP connection drops, so
     * an AP roam that recovers in under a second still shows offline-then-
     * online -- and a presence indicator that cries wolf gets ignored.
     *
     * session_expiry_interval keeps our subscriptions and any undelivered
     * QoS 1 traffic alive across that same gap, so the verdict for a scan
     * taken just before a roam is still waiting when we come back. */
    esp_mqtt5_connection_property_config_t conn = {
        .will_delay_interval = CONFIG_UPLINK_WILL_DELAY_S,
        .session_expiry_interval = CONFIG_UPLINK_SESSION_EXPIRY_S,
        .payload_format_indicator = true,
        .message_expiry_interval = CONFIG_UPLINK_SCAN_EXPIRY_S,
        .request_resp_info = true,
    };
    esp_mqtt5_client_set_connect_property(s_client, &conn);
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(
        s_client, ESP_EVENT_ANY_ID, on_mqtt_event, NULL));

    /* netlink_start() creates the loop; tolerate it either way so the order of
     * these two calls in app_main() stops being load-bearing. */
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, on_got_ip, NULL, NULL));

    /* 5120, not 4096: payload[768] and escaped[512] are locals here, and
     * next_seq() descends into an NVS commit once per block. Measured 1072
     * bytes free at 4096, which is under the 25% margin worth keeping when
     * the canary only reports an overflow at the next context switch. */
    xTaskCreate(publisher_task, "mqtt_pub", 5120, NULL, 4, NULL);

    s_enabled = true;
    ESP_LOGI(TAG, "%s -> %s, seq from %" PRIu32 " (waiting for an IP); "
                  "last reset: %s",
             s_id, devcfg()->mqtt_uri, s_seq, reset_reason_str());
}

uplink_result_t uplink_publish_scan(const char *code, size_t len)
{
    if (!s_enabled) {
        return UPLINK_DROPPED;
    }

    scan_item_t *item = malloc(sizeof(*item) + len);
    if (item == NULL) {
        s_dropped++;
        return UPLINK_DROPPED;
    }
    item->uptime_ms = esp_timer_get_time() / 1000;
    item->len = (uint16_t)len;
    memcpy(item->code, code, len);

    /* Zero wait: this runs on the NimBLE host task and must not stall it. A
     * full queue means the backlog is real and the operator needs to know,
     * which is the caller's job to signal. */
    if (xQueueSend(s_queue, &item, 0) != pdTRUE) {
        ESP_LOGE(TAG, "queue full, dropped a scan (%u bytes)", item->len);
        s_dropped++;
        free(item);
        return UPLINK_DROPPED;
    }
    return s_up ? UPLINK_SENT : UPLINK_HELD;
}


uint32_t uplink_queued(void)
{
    if (!s_enabled || s_queue == NULL) {
        return 0;
    }
    return (uint32_t)uxQueueMessagesWaiting(s_queue);
}

void uplink_publish_health(const char *ble, const char *net,
                           const char *ota, int battery_pct, int bridge_mv,
                           const char *bridge_bat)
{
    if (!s_enabled || !s_up) {
        return;   /* nothing to publish it over; the next sample will do */
    }

    /* Static, not on the stack: the only caller is the heartbeat task, which
     * runs at priority 1 with the tightest budget of anything here (measured
     * 1532 bytes free of 3072) and already carries three status buffers. */
    static char mqtt[96];
    static char buf[512];

    uplink_status(mqtt, sizeof(mqtt));

    uint32_t avg = s_verdicts ? s_verdict_ms_total / s_verdicts : 0;

    /* The three status strings are built by our own snprintf from integers and
     * fixed words -- no quotes or backslashes can appear in them -- so they go
     * in unescaped. If a component ever starts formatting arbitrary text into
     * one, it needs json_escape() above. */
    char bat[12] = "null";   /* "null", or 0-100; sized for any int so -Wformat-truncation is satisfied */
    char brd[12] = "null";
    if (battery_pct >= 0) {
        snprintf(bat, sizeof(bat), "%d", battery_pct);
    }
    if (bridge_mv >= 0) {
        snprintf(brd, sizeof(brd), "%d", bridge_mv);
    }
    int n = snprintf(buf, sizeof(buf),
                     "{\"id\":\"%s\",\"uptime_ms\":%llu,"
                     "\"ble\":\"%s\",\"wifi\":\"%s\",\"mqtt\":\"%s\","
                     "\"ota\":\"%s\",\"battery_pct\":%s,\"bridge_mv\":%s,"
                     "\"bridge_bat\":\"%s\","
                     "\"verdicts\":%" PRIu32 ",\"verdict_avg_ms\":%" PRIu32 "}",
                     s_id, (unsigned long long)(esp_timer_get_time() / 1000),
                     ble ? ble : "", net ? net : "", mqtt, ota ? ota : "", bat, brd,
                     bridge_bat ? bridge_bat : "",
                     s_verdicts, avg);
    if (n <= 0 || (size_t)n >= sizeof(buf)) {
        return;   /* truncated JSON is worse than no sample */
    }

    esp_mqtt_client_publish(s_client, s_topic_health, buf, n, 0, 0);
}

void uplink_status(char *out, size_t len)
{
    if (!s_enabled) {
        snprintf(out, len, "mqtt=off");
        return;
    }
    UBaseType_t queued = uxQueueMessagesWaiting(s_queue);
    int n;
    if (!s_up && s_down_since_us != 0) {
        n = snprintf(out, len, "mqtt=down %llds sent=%" PRIu32 " queued=%u%s",
                     (esp_timer_get_time() - s_down_since_us) / 1000000,
                     s_sent, (unsigned)queued, s_dropped ? " DROPPED" : "");
    } else {
        n = snprintf(out, len, "mqtt=%s sent=%" PRIu32 " queued=%u%s",
                     s_up ? "up" : "down", s_sent, (unsigned)queued,
                     s_dropped ? " DROPPED" : "");
    }
    if (s_verdicts > 0 && n > 0 && (size_t)n < len) {
        snprintf(out + n, len - n, " verdicts=%" PRIu32 " avg=%" PRIu32 "ms",
                 s_verdicts, s_verdict_ms_total / s_verdicts);
    }
}

