#include "fmmode.h"

#include <stdio.h>
#include <string.h>

#include "devcfg.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "fmflow.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "fmmode";

#define CODE_MAX    200
#define SCANQ_DEPTH 6
#define TASK_STACK  12288       /* a lookup runs a TLS connection on this task */

typedef struct {
    char     code[CODE_MAX];
    uint32_t ts_ms;
} scan_t;

static fm_flow_t s_flow;
static SemaphoreHandle_t s_mu;
static QueueHandle_t s_q;
static fmm_callbacks_t s_cb;
static bool s_running;          /* the scan task exists; guarded by s_mu */
static esp_timer_handle_t s_tick;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void emit(fmm_event_t ev, const char *text, const fmc_result_t *r, unsigned window_ms)
{
    if (s_cb.on_event != NULL) {
        s_cb.on_event(ev, text, r, window_ms);
    }
}

static void short_id(const char *id, char out[9])
{
    strlcpy(out, id, 9);
}

static const char *kind_name(fm_kind_t k)
{
    return k == FM_KIND_SPOOL ? "spool" : k == FM_KIND_FILAMENT ? "roll" : "place";
}

static void on_booking(const fmc_result_t *r)
{
    char t[160];
    if (r->ok && r->load) {
        snprintf(t, sizeof(t), r->dry ? "dry run: would put roll %s on the spool" : "roll %s put on the spool",
                 r->item);
    } else if (r->ok) {
        snprintf(t, sizeof(t), r->dry ? "dry run: would move %s%s%s" : "moved %s%s%s", r->item,
                 r->place[0] ? " to " : "", r->place);
    } else if (r->refused) {
        snprintf(t, sizeof(t), "refused (%s): %s", r->reason, r->detail);
    } else {
        snprintf(t, sizeof(t), "kept for later (%s) %s", r->reason, r->detail);
    }
    emit(FMM_RESULT, t, r, 0);
}

/* One classified scan through the sequence; reports what came of it. */
static void handle_out(const fm_out_t *o, fmm_event_t *evp)
{
    (void)evp;
    char a[9], b[9], t[80];
    switch (o->act) {
    case FM_ACT_ITEM:
    case FM_ACT_REPLACED:
        short_id(o->item.id, a);
        snprintf(t, sizeof(t), "%s %s%s: now scan the place", kind_name(o->item.kind), a,
                 o->act == FM_ACT_REPLACED ? " (replaces the one before)" : "");
        {
            /* A spool: is it empty? Then the refill roll is what comes next, and
             * the bridge says so with its own sound and light. Not knowing
             * (offline, no key) just means the ordinary sound. */
            bool empty = false;
            fmm_event_t ev = o->act == FM_ACT_REPLACED ? FMM_REPLACED : FMM_ITEM;
            if (o->item.kind == FM_KIND_SPOOL && devcfg()->fm_refill &&
                fmclient_spool_empty(o->item.id, &empty) && empty) {
                ev = FMM_EMPTY;
                snprintf(t, sizeof(t), "empty spool %s: scan the refill roll", a);
            }
            emit(ev, t, NULL, (unsigned)devcfg()->fm_window * 1000);
        }
        break;
    case FM_ACT_LOAD:
        short_id(o->item.id, a);
        short_id(o->target.id, b);
        snprintf(t, sizeof(t), "putting roll %s on spool %s", a, b);
        emit(FMM_BOOKING, t, NULL, 0);
        if (!fmclient_load(o->item.id, o->target.id)) {
            fmc_result_t r;
            memset(&r, 0, sizeof(r));
            r.refused = true;
            strlcpy(r.reason, "full", sizeof(r.reason));
            strlcpy(r.detail, "too many bookings waiting", sizeof(r.detail));
            on_booking(&r);
        }
        break;
    case FM_ACT_BOOK:
        short_id(o->item.id, a);
        short_id(o->target.id, b);
        snprintf(t, sizeof(t), "booking %s %s -> place %s", kind_name(o->item.kind), a, b);
        emit(FMM_BOOKING, t, NULL, 0);
        if (!fmclient_book(o->item.kind, o->item.id, o->target.id)) {
            fmc_result_t r;
            memset(&r, 0, sizeof(r));
            r.refused = true;
            strlcpy(r.reason, "full", sizeof(r.reason));
            strlcpy(r.detail, "too many bookings waiting", sizeof(r.detail));
            on_booking(&r);
        }
        break;
    case FM_ACT_ORDER_ERR:
        emit(FMM_ORDER, "a place first: scan the roll or spool before the place", NULL, 0);
        break;
    case FM_ACT_SECOND_ERR:
        emit(FMM_SECOND, "a roll is already held: scan its place (replacing is off)", NULL, 0);
        break;
    case FM_ACT_WRONG_ERR:
    case FM_ACT_RESOLVE:
    case FM_ACT_NONE:
    default:
        emit(FMM_WRONG, "not a Filametrics label this mode can use", NULL, 0);
        break;
    }
}

static void scan_task(void *arg)
{
    (void)arg;
    for (;;) {
        scan_t sc;
        xSemaphoreTake(s_mu, portMAX_DELAY);
        if (xQueueReceive(s_q, &sc, 0) != pdTRUE) {
            s_running = false;
            xSemaphoreGive(s_mu);
            break;
        }
        xSemaphoreGive(s_mu);

        fm_out_t o;
        fm_code_t resolved;
        xSemaphoreTake(s_mu, portMAX_DELAY);
        fm_flow_scan(&s_flow, sc.code, sc.ts_ms, &o);
        xSemaphoreGive(s_mu);

        if (o.act == FM_ACT_RESOLVE) {
            /* A .../qrcodes/<uuid> label: what is it? Known labels answer at
             * once, new ones take a request. */
            emit(FMM_READING, "reading label...", NULL, 0);
            fmc_result_t err;
            if (!fmclient_resolve(o.item.id, &resolved, &err)) {
                char t[160];
                snprintf(t, sizeof(t), "label not understood (%s) %s", err.reason, err.detail);
                emit(FMM_LOOKUP_FAILED, t, &err, 0);
                continue;
            }
            xSemaphoreTake(s_mu, portMAX_DELAY);
            fm_flow_feed(&s_flow, &resolved, sc.ts_ms, &o);
            xSemaphoreGive(s_mu);
        }
        /* The tick may have just expired the held roll: report the booking
         * against the state the flow left behind, outside the lock. */
        handle_out(&o, NULL);
    }
    vTaskDelete(NULL);
}

bool fmmode_scan(const char *code, size_t len)
{
    if (s_q == NULL || len == 0 || len >= CODE_MAX) {
        return false;
    }
    scan_t sc;
    memcpy(sc.code, code, len);
    sc.code[len] = 0;
    sc.ts_ms = now_ms();
    if (xQueueSend(s_q, &sc, 0) != pdTRUE) {
        return false;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (!s_running) {
        s_running = true;
        if (xTaskCreate(scan_task, "fmscan", TASK_STACK, NULL, 4, NULL) != pdPASS) {
            s_running = false;
            ESP_LOGE(TAG, "no memory for the scan task");
        }
    }
    xSemaphoreGive(s_mu);
    return true;
}

static void tick_cb(void *arg)
{
    (void)arg;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    fm_tick_t t = fm_flow_tick(&s_flow, now_ms());
    xSemaphoreGive(s_mu);
    if (t == FM_TICK_REMIND) {
        emit(FMM_REMIND, "still waiting for the place", NULL, 0);
    } else if (t == FM_TICK_EXPIRED) {
        emit(FMM_EXPIRED, "time is up: scan the roll again", NULL, 0);
    }
}

int fmmode_wait_left_s(void)
{
    if (s_mu == NULL) {
        return -1;
    }
    uint32_t left = 0;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    bool w = fm_flow_waiting(&s_flow, now_ms(), &left);
    xSemaphoreGive(s_mu);
    return w ? (int)((left + 999) / 1000) : -1;
}

void fmmode_start(const fmm_callbacks_t *cb)
{
    if (s_mu != NULL) {
        return;
    }
    if (cb != NULL) {
        s_cb = *cb;
    }
    const devcfg_t *c = devcfg();
    fm_flow_init(&s_flow, (uint32_t)c->fm_window * 1000, (uint32_t)c->fm_remind * 1000, c->fm_replace);
    s_flow.refill = c->fm_refill;
    s_mu = xSemaphoreCreateMutex();
    s_q = xQueueCreate(SCANQ_DEPTH, sizeof(scan_t));
    const fmc_callbacks_t fc = { .on_result = on_booking };
    fmclient_init(&fc);
    const esp_timer_create_args_t ta = { .callback = tick_cb, .name = "fm_tick" };
    esp_timer_create(&ta, &s_tick);
    esp_timer_start_periodic(s_tick, 1000 * 1000);
    ESP_LOGI(TAG, "Filametrics mode: %s, window %d s, reminder %d s, replace %s",
             c->fm_live ? "live" : "dry run", c->fm_window, c->fm_remind,
             c->fm_replace ? "on" : "off");
}
