#include "ble_scanner.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_opt.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

/* Provided by NimBLE's store/config component. ESP-IDF does not declare this
 * in a public header, but a NimBLE app that pairs must call it: without it the
 * store callbacks stay null and ble_gap_security_initiate() fails with a
 * misleading ENOTSUP. */
void ble_store_config_init(void);

/* Also private but linked (ble_hs_priv.h). Schedules a full host reset: the
 * controller is re-initialized, on_reset then on_sync fire, and scanning
 * restarts from scratch. The nuclear option for a link the controller cannot
 * tear down politely -- WiFi and MQTT are unaffected. */
void ble_hs_sched_reset(int reason);

static const char *TAG = "scanbridge.ble";

#define SCANNER_NAME        CONFIG_BLE_SCANNER_NAME
#define SETUP_TIMEOUT_MS    CONFIG_BLE_SCANNER_SETUP_TIMEOUT_MS
#define TEARDOWN_GRACE_MS   CONFIG_BLE_SCANNER_TEARDOWN_GRACE_MS

/* Per-scanner. The SA1100 and the NETUM C750 have the same data path and
 * different numbers for everything, so the numbers come from the profile in
 * Kconfig and the code does not know which scanner it is talking to. */
#define UUID_SVC_DATA   CONFIG_BLE_SCANNER_UUID_SVC
#define UUID_CHR_RX     CONFIG_BLE_SCANNER_UUID_RX   /* notify: scanner -> us */
#define UUID_CHR_TX     CONFIG_BLE_SCANNER_UUID_TX   /* write:  us -> scanner */

/* A scan is terminated by CR under the default suffix configuration, but the
 * suffix is user-configurable and can be switched off, so an idle timer backs
 * it up. At a 185-byte MTU a normal barcode arrives whole and this only
 * matters for unusually long payloads. */
#define SCAN_BUF_LEN    512
#define IDLE_FLUSH_MS   250

static ble_scanner_callbacks_t s_cb;
static bool                    s_linked;

/*
 * Set when a barcode outgrows the reassembly buffer, cleared only by the
 * terminator that ends it.
 *
 * Without it, an overlong scan was not dropped -- it was silently truncated
 * into a different, plausible one. The buffer-full path reset s_len and
 * returned, so the *remaining* fragments accumulated from zero and whichever
 * one carried the CR was emitted as a complete barcode. A 600-byte payload
 * would publish as its own tail: a valid-looking code for the wrong product.
 * Dropping the whole scan is the only safe answer.
 */
static bool                    s_overflow;

/*
 * Guards against a flush event that has already been posted.
 *
 * esp_timer_stop() cancels the timer but cannot recall a ble_npl_event
 * already sitting on the host queue. So: fragment A arrives and arms the
 * timer; the timer fires and posts the event; fragment B is processed first
 * and re-arms; the stale event then runs and emits "A+B" as a finished scan,
 * splitting one barcode into two. Serializing on the host task fixed the
 * tearing but not this. feed() invalidates any in-flight flush.
 */
static bool                    s_flush_armed;

static void start_scan(void);
static void begin_gatt(void);
static void link_down(void);
static void setup_watchdog_stop(void);
static void setup_timer_cb(void *arg);
static void idle_flush_cb(void *arg);
static void setup_failed(struct ble_npl_event *ev);
static void idle_flush_fn(struct ble_npl_event *ev);
static void on_reset(int reason);
static void on_sync(void);
static int on_svc(uint16_t conn, const struct ble_gatt_error *err,
                  const struct ble_gatt_svc *svc, void *arg);
static int on_cccd_read(uint16_t conn, const struct ble_gatt_error *err,
                        struct ble_gatt_attr *attr, void *arg);

static uint8_t  s_own_addr_type;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_tx_val_handle;   /* the scanner's command characteristic */

/* Link telemetry, for the health topic. The console on the production board
 * cannot be relied on (see the README), so the only way to learn why a
 * scanner took eight seconds to attach is for the bridge to say so. */
static int64_t  s_scan_us;          /* when the current scan began */
static int64_t  s_last_linked_us;   /* when a link last ended or was last up; 0 = never */
static int64_t  s_found_us;         /* when the scanner was last seen advertising */
static int64_t  s_linked_us;        /* when setup last completed */
static uint32_t s_links;            /* completed setups */
static uint32_t s_connect_fails;    /* connect attempts that did not complete */
static uint32_t s_wait_ms;          /* scan start -> advert seen, last time.
                                     * Includes any time the scanner spent
                                     * asleep or powered off, so it only
                                     * measures the bridge on a wake where the
                                     * scanner advertised immediately. */
static uint32_t s_setup_ms;         /* connect -> setup complete, last time */
static uint32_t s_link_s;           /* how long the previous link lasted */
static uint8_t  s_disc_reason;      /* HCI reason of the last disconnect */

/* ------------------------------------------------------------------ */
/* scanner settings over the command characteristic (C750 only)        */
/*
 * The C750 takes its setting barcodes as text written to the command
 * characteristic, the same way %BAT_VOL# works. Only a fixed set is allowed,
 * so the setup page cannot be used to push arbitrary strings at the scanner.
 *
 * The scanner keeps these settings itself and never reports them back, so the
 * bridge does not know what is set now. It only remembers what it sent since
 * boot (state 2) and what is waiting for the scanner to wake (state 1). A
 * sleeping scanner cannot be written to; the value waits for the next link.
 * The commands go out one at a time with a pause: the scanner beeps for each.
 */
#define CMD_SLOTS 4
typedef struct {
    const char *name;     /* what the setup page calls it */
    const char *prefix;   /* the barcode text before the value */
    const char *values;   /* allowed values, space separated */
} cmd_slot_t;

static const cmd_slot_t s_slots[CMD_SLOTS] = {
    { "volume",    "$BUZZ#", "0 1 2 3" },                        /* mute, loud, medium, quiet */
    { "pitch",     "$BUZZ#", "4 5" },                            /* high, low */
    { "vibration", "$MOTO#", "0 1" },
    { "sleep",     "$RF#ST", "02 06 10 20 60 <0 H0 00" },        /* 1 3 5 10 30 min, 1 h, 2 h, never */
};
static volatile uint8_t s_cmd_state[CMD_SLOTS];   /* 0 nothing, 1 waiting, 2 sent */
static char             s_cmd_val[CMD_SLOTS][4];
static esp_timer_handle_t s_cmd_timer;

/* Signal strength of the link, sampled every few seconds while connected on
 * the esp_timer task (never on the NimBLE host task, never from the page's
 * HTTP handler). The last value stays after the scanner falls asleep. */
static esp_timer_handle_t s_rssi_timer;
static volatile int s_rssi;    /* dBm, 0 = no sample yet */

static void rssi_sample(void *arg)
{
    (void)arg;
    int8_t r = 0;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
        ble_gap_conn_rssi(s_conn_handle, &r) == 0 && r < 0) {
        s_rssi = r;
    }
}

bool ble_scanner_rssi(int *dbm)
{
    if (s_rssi == 0) {
        return false;
    }
    *dbm = s_rssi;
    return true;
}

static void cmd_flush(void *arg)
{
    (void)arg;
    if (!s_linked || s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_tx_val_handle == 0) {
        return;   /* the next link kicks it again */
    }
    for (int i = 0; i < CMD_SLOTS; i++) {
        if (s_cmd_state[i] != 1) {
            continue;
        }
        char buf[16];
        int n = snprintf(buf, sizeof(buf), "%s%s", s_slots[i].prefix, s_cmd_val[i]);
        int rc = ble_gattc_write_no_rsp_flat(s_conn_handle, s_tx_val_handle, buf, (uint16_t)n);
        if (rc == 0) {
            s_cmd_state[i] = 2;
            ESP_LOGI(TAG, "scanner setting sent: %s", buf);
        } else {
            ESP_LOGW(TAG, "scanner setting %s failed: %d", buf, rc);
        }
        for (int j = i + 1; j < CMD_SLOTS; j++) {
            if (s_cmd_state[j] == 1) {
                esp_timer_start_once(s_cmd_timer, 900 * 1000);
                break;
            }
        }
        return;
    }
}

static void cmd_kick(uint64_t delay_us)
{
    if (s_cmd_timer != NULL) {
        esp_timer_stop(s_cmd_timer);
        esp_timer_start_once(s_cmd_timer, delay_us);
    }
}

static void cmd_kick_if_pending(void)
{
    for (int i = 0; i < CMD_SLOTS; i++) {
        if (s_cmd_state[i] == 1) {
            cmd_kick(2000 * 1000);   /* after the battery query */
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* battery                                                             */
/*
 * The reply to %BAT_VOL# arrives on the notify characteristic, in the same
 * stream as barcodes, as "BAT_VOL=3.82V 61%" plus the usual CR. It has to be
 * caught by prefix before emit_scan() hands it to the application, or the
 * operator gets a verdict on their battery level. The same filter also
 * swallows the output of scanning the %BAT_VOL# barcode by hand, which is
 * the same bytes and equally not a product.
 */
#if CONFIG_BLE_SCANNER_BATTERY
#define BATTERY_CMD    "%BAT_VOL#"
#define BATTERY_REPLY  "BAT_VOL="

static esp_timer_handle_t s_bat_timer;
static volatile int       s_bat_pct = -1;
static volatile int       s_bat_mv  = -1;
static int64_t            s_bat_when_us;   /* esp_timer time of the last reply */

/* Every query costs a beep: the scanner treats its own reply as a scan. So a
 * reading that is still fresh is kept across a reconnect rather than asked
 * for again, and the operator hears one beep per wake, not two. */
static bool battery_is_stale(void)
{
    if (s_bat_pct < 0) {
        return true;
    }
    return (esp_timer_get_time() - s_bat_when_us)
           > (int64_t)CONFIG_BLE_SCANNER_BATTERY_MIN_AGE_S * 1000000LL;
}

static void battery_ask(void)
{
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE || s_tx_val_handle == 0) {
        return;
    }
    /* No response wanted: the answer comes back as a notification, and a
     * write-with-response would just add a round trip for an ACK. */
    int rc = ble_gattc_write_no_rsp_flat(s_conn_handle, s_tx_val_handle,
                                         BATTERY_CMD, sizeof(BATTERY_CMD) - 1);
    if (rc != 0) {
        ESP_LOGW(TAG, "battery query failed: %d", rc);
    }
}

static void battery_tick(void *arg)
{
    (void)arg;
    battery_ask();
}

/* Parses "3.82V 61%" by hand. sscanf("%f") is not guaranteed under the nano
 * libc, and the format is fixed enough not to need it. */
static bool battery_reply(const char *s, size_t n)
{
    const size_t plen = sizeof(BATTERY_REPLY) - 1;
    if (n < plen || memcmp(s, BATTERY_REPLY, plen) != 0) {
        return false;
    }
    const char *q = s + plen;
    int mv = 0, pct = -1;
    /* volts: digits [ '.' up to 3 digits ] 'V' */
    while (*q >= '0' && *q <= '9') { mv = mv * 10 + (*q - '0'); q++; }
    mv *= 1000;
    if (*q == '.') {
        q++;
        int scale = 100;
        while (*q >= '0' && *q <= '9' && scale > 0) {
            mv += (*q - '0') * scale; scale /= 10; q++;
        }
        while (*q >= '0' && *q <= '9') q++;   /* extra precision, ignored */
    }
    if (*q == 'V') q++;
    while (*q == ' ') q++;
    if (*q >= '0' && *q <= '9') {
        pct = 0;
        while (*q >= '0' && *q <= '9') { pct = pct * 10 + (*q - '0'); q++; }
    }
    if (pct < 0 || pct > 100) {
        ESP_LOGW(TAG, "battery reply not understood: %s", s);
        return true;   /* still not a barcode */
    }
    s_bat_mv = mv;
    s_bat_pct = pct;
    s_bat_when_us = esp_timer_get_time();
    ESP_LOGI(TAG, "battery %d%% (%d mV)", pct, mv);
    return true;
}
#endif
static uint16_t s_rx_val_handle;
static uint16_t s_rx_cccd_handle;

/*
 * Connection setup has to finish, or be abandoned.
 *
 * Between LINK_ESTAB and a confirmed CCCD write the firmware is waiting on the
 * peer for several things in turn: a pairing response, then discovery
 * responses, then a descriptor write. Nothing in that chain had a timeout, so
 * a peer that connects and then stops answering -- observed with a scanner low
 * on battery -- left the link up, the LED amber, and the state machine parked
 * forever. From the scanner's side it looked paired, which is the worst kind
 * of stuck: both ends believe something different and neither retries.
 */

static esp_timer_handle_t    s_setup_timer;
static struct ble_npl_event  s_setup_fail_ev;
static bool                  s_tearing_down;

/*
 * Reassembly state, owned exclusively by the NimBLE host task.
 *
 * It did not used to be. The idle flush was a FreeRTOS timer, so emit_scan()
 * could run on the timer service task while feed() ran on the host task --
 * and since NimBLE is pinned to core 0 while the timer task has no affinity,
 * those are not merely interleaved, they execute in parallel on two cores.
 * Both touch s_buf and s_len, and both reached next_seq(), so a fragmented
 * scan arriving as the flush fired could tear the payload or hand out a
 * duplicate sequence number -- the one thing the dedupe design must never do.
 *
 * The flush now posts a NimBLE event instead, so every path into emit_scan()
 * is serialized on the host task, the same trick the setup watchdog uses.
 */
static char                  s_buf[SCAN_BUF_LEN];
static size_t                s_len;
static esp_timer_handle_t    s_idle_timer;
static struct ble_npl_event  s_idle_flush_ev;
static uint32_t              s_scan_count;


static int64_t s_connect_us;


/* MTU first, then discovery from its callback: one GATT procedure in flight
 * at a time, always after encryption. */
static int on_mtu_exchanged(uint16_t conn, const struct ble_gatt_error *err,
                            uint16_t mtu, void *arg)
{
    (void)mtu; (void)arg;
    if (err->status != 0) {
        ESP_LOGW(TAG, "MTU exchange failed: %d (continuing at default)",
                 err->status);
    }
    ble_gattc_disc_svc_by_uuid(conn, BLE_UUID16_DECLARE(UUID_SVC_DATA),
                               on_svc, NULL);
    return 0;
}

static void begin_gatt(void)
{
    int rc = ble_gattc_exchange_mtu(s_conn_handle, on_mtu_exchanged, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "exchange_mtu failed: %d; dropping link", rc);
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

/* ------------------------------------------------------------------ */
/* connection-setup watchdog                                           */

/* Runs on the NimBLE host task, not the timer task: a GATT call from the
 * timer task crashed the host earlier in this project, and ble_gap_terminate
 * belongs on the same task as everything else touching the connection. */
static void setup_failed(struct ble_npl_event *ev)
{
    (void)ev;
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }

    if (!s_tearing_down) {
        /* First firing: ask politely, but verify the ask. The terminate can
         * fail outright, and even when accepted the controller may be unable
         * to complete it while an encryption-start is pending against a
         * silent peer -- one observed wedge took 40 s to die on the SM and
         * LL timers. Either way, arm a deadline for the polite route. */
        s_tearing_down = true;
        int rc = ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        ESP_LOGW(TAG, "setup stalled %d ms after connecting; "
                      "terminate -> %d, %d ms to comply",
                 SETUP_TIMEOUT_MS, rc, TEARDOWN_GRACE_MS);
        esp_timer_start_once(s_setup_timer,
                             (uint64_t)TEARDOWN_GRACE_MS * 1000);
        return;
    }

    /* Second firing: still connected, so the polite route is wedged. Reset
     * the host and do NO bookkeeping here: the reset aborts the pending
     * procedures, and the ENC_CHANGE / DISCONNECT events that generates are
     * real events that flow through the normal handlers -- verified in a
     * capture. Counting here as well counted the same stall twice and
     * deleted the bond a cycle early. */
    ESP_LOGW(TAG, "link would not die; resetting the BLE host");
    ble_hs_sched_reset(BLE_HS_ETIMEOUT);
}

static void setup_timer_cb(void *arg)
{
    (void)arg;
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_setup_fail_ev);
}

static void setup_watchdog_start(void)
{
    s_tearing_down = false;
    esp_timer_stop(s_setup_timer);
    esp_timer_start_once(s_setup_timer, (uint64_t)SETUP_TIMEOUT_MS * 1000);
}

static void setup_watchdog_stop(void)
{
    s_tearing_down = false;
    esp_timer_stop(s_setup_timer);
}

/* Idempotent: both the disconnect path and a host reset can reach this, and
 * a reset that follows a disconnect must not report the link lost twice. */
static void link_down(void)
{
    if (!s_linked) {
        return;
    }
    s_linked = false;
    s_last_linked_us = esp_timer_get_time();
    if (s_cb.on_link_down) {
        s_cb.on_link_down();
    }
}

/* ------------------------------------------------------------------ */
/* barcode reassembly                                                  */

static void emit_scan(void)
{
    if (s_len == 0) {
        return;
    }
    /* Trim the terminator so the payload logged is exactly the barcode. */
    size_t n = s_len;
    while (n > 0 && (s_buf[n - 1] == '\r' || s_buf[n - 1] == '\n')) {
        n--;
    }
    s_buf[n] = '\0';
    s_len = 0;

    if (n == 0) {
        return;
    }
#if CONFIG_BLE_SCANNER_BATTERY
    if (battery_reply(s_buf, n)) {
        return;   /* telemetry, not a product */
    }
#endif
    s_scan_count++;
    ESP_LOGI(TAG, "SCAN #%" PRIu32 " (%u bytes): %s",
             s_scan_count, (unsigned)n, s_buf);
    /* Handed over before anything else the application might want to do with
     * it. The callback is what wakes the radio and queues the publish, and
     * every millisecond spent ahead of it is latency the operator feels. */
    if (s_cb.on_scan) {
        s_cb.on_scan(s_buf, n);
    }
}

/* Timer task -> host task. Nothing but the hop happens here. */
static void idle_flush_fn(struct ble_npl_event *ev)
{
    (void)ev;
    if (!s_flush_armed) {
        return;   /* superseded by a fragment that arrived after the post */
    }
    s_flush_armed = false;
    emit_scan();
}

static void idle_flush_cb(void *arg)
{
    (void)arg;
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_idle_flush_ev);
}

/*
 * Flattens directly into the reassembly buffer.
 *
 * This used to copy into a 512-byte stack local first and then memcpy across.
 * On a 4096-byte NimBLE host stack that was an eighth of the task's budget
 * spent on a bounce buffer, measured at 1236 bytes free at worst -- and the
 * copy bought nothing. Only the terminator has to be known before deciding
 * where the bytes go, and that is one byte, read with os_mbuf_copydata().
 */
static void feed_om(struct os_mbuf *om)
{
    uint16_t len = OS_MBUF_PKTLEN(om);
    if (len == 0) {
        /* A zero-length notification is legal, and the terminator check
         * would read one byte before the payload on one. */
        return;
    }

    uint8_t last = 0;
    if (os_mbuf_copydata(om, len - 1, 1, &last) != 0) {
        return;
    }
    bool terminated = (last == '\r' || last == '\n');

    /* Any fragment supersedes a flush that may already be queued. */
    s_flush_armed = false;
    esp_timer_stop(s_idle_timer);

    if (s_overflow) {
        /* Still swallowing an oversized scan. Only its terminator ends it. */
        if (terminated) {
            ESP_LOGW(TAG, "oversized scan discarded");
            s_overflow = false;
            s_len = 0;
        }
        return;
    }

    if (s_len + len >= sizeof(s_buf)) {
        ESP_LOGW(TAG, "scan exceeds %u bytes; discarding all of it",
                 (unsigned)sizeof(s_buf));
        s_overflow = !terminated;
        s_len = 0;
        return;
    }

    uint16_t got = 0;
    if (ble_hs_mbuf_to_flat(om, s_buf + s_len, len, &got) != 0) {
        return;
    }
    s_len += got;

    if (terminated) {
        emit_scan();
    } else {
        s_flush_armed = true;
        esp_timer_start_once(s_idle_timer, (uint64_t)IDLE_FLUSH_MS * 1000);
    }
}

/* ------------------------------------------------------------------ */
/* GATT discovery                                                      */

static int on_cccd_written(uint16_t conn, const struct ble_gatt_error *err,
                           struct ble_gatt_attr *attr, void *arg)
{
    (void)conn; (void)attr; (void)arg;
    if (err->status != 0) {
        ESP_LOGE(TAG, "enabling notifications failed: %d", err->status);
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    setup_watchdog_stop();
    {
        int64_t now = esp_timer_get_time();
        s_setup_ms = (uint32_t)((now - s_connect_us) / 1000);
        s_wait_ms  = (uint32_t)((s_found_us - s_scan_us) / 1000);
        s_linked_us = now;
        s_links++;
    }
    ESP_LOGI(TAG, "setup complete in %" PRIu32 " ms after %" PRIu32
                  " ms of scanning", s_setup_ms, s_wait_ms);
    s_linked = true;
    s_last_linked_us = esp_timer_get_time();
    if (s_cb.on_link_up) {
        s_cb.on_link_up();
    }
    /* Read the CCCD back: a write that returns success is not proof the
     * peripheral stored it. */
    ble_gattc_read(s_conn_handle, s_rx_cccd_handle, on_cccd_read, NULL);
    return 0;
}

static int on_cccd_read(uint16_t conn, const struct ble_gatt_error *err,
                        struct ble_gatt_attr *attr, void *arg)
{
    (void)conn; (void)arg;
    if (err->status != 0) {
        ESP_LOGW(TAG, "CCCD readback failed: %d", err->status);
        return 0;
    }
    uint8_t v[2] = {0, 0};
    uint16_t got = 0;
    ble_hs_mbuf_to_flat(attr->om, v, sizeof(v), &got);
    ESP_LOGI(TAG, "CCCD now 0x%02x%02x -- pull the trigger", v[1], v[0]);
#if CONFIG_BLE_SCANNER_BATTERY
    /* Only now: the reply is a notification, and asking before the CCCD is
     * set would get an answer nobody is listening for. And only if the last
     * reading has aged out -- see battery_is_stale(). */
    if (battery_is_stale()) {
        battery_ask();
    }
    esp_timer_start_periodic(s_bat_timer,
                             (uint64_t)CONFIG_BLE_SCANNER_BATTERY_INTERVAL_S
                             * 1000000ULL);
#endif
    cmd_kick_if_pending();
    return 0;
}

static int on_dsc(uint16_t conn, const struct ble_gatt_error *err,
                  uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc,
                  void *arg)
{
    (void)chr_val_handle; (void)arg;

    if (err->status == BLE_HS_EDONE) {
        if (s_rx_cccd_handle == 0) {
            ESP_LOGE(TAG, "no CCCD on the notify characteristic");
            ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    if (err->status != 0) {
        ESP_LOGE(TAG, "descriptor discovery failed: %d", err->status);
        return 0;
    }
    if (ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16 &&
        s_rx_cccd_handle == 0) {
        s_rx_cccd_handle = dsc->handle;
        ESP_LOGI(TAG, "CCCD handle = %u (BlueZ writes 0x002b = 43)", dsc->handle);
        /* Notify only, matching what BlueZ writes. Setting the indicate bit
         * as well is legal, but this peripheral is a naive vendor stack and
         * may test the value for equality rather than masking. */
        uint8_t v[2] = {1, 0};
        int rc = ble_gattc_write_flat(conn, s_rx_cccd_handle, v, sizeof(v),
                                      on_cccd_written, NULL);
        if (rc != 0) {
            ESP_LOGE(TAG, "CCCD write failed: %d", rc);
        }
    }
    return 0;
}

static int on_chr(uint16_t conn, const struct ble_gatt_error *err,
                  const struct ble_gatt_chr *chr, void *arg)
{
    (void)arg;

    if (err->status == BLE_HS_EDONE) {
        if (s_rx_val_handle == 0) {
            ESP_LOGE(TAG, "notify characteristic 0x%04X not found",
                     UUID_CHR_RX);
            ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        /* Only the CCCD is left to find; search from the value handle up. */
        int rc = ble_gattc_disc_all_dscs(conn, s_rx_val_handle,
                                         s_rx_val_handle + 2, on_dsc, NULL);
        if (rc != 0) {
            ESP_LOGE(TAG, "descriptor discovery start failed: %d", rc);
        }
        return 0;
    }
    if (err->status != 0) {
        ESP_LOGE(TAG, "characteristic discovery failed: %d", err->status);
        return 0;
    }

    char cbuf[BLE_UUID_STR_LEN];
    ESP_LOGD(TAG, "  chr %s val=%u props=0x%02x",
             ble_uuid_to_str(&chr->uuid.u, cbuf), chr->val_handle,
             chr->properties);
    uint16_t uuid = ble_uuid_u16(&chr->uuid.u);
    if (uuid == UUID_CHR_RX) {
        s_rx_val_handle = chr->val_handle;
        ESP_LOGI(TAG, "found notify char 0x%04X, value handle %u",
                 uuid, chr->val_handle);
    } else if (uuid == UUID_CHR_TX) {
        s_tx_val_handle = chr->val_handle;
        ESP_LOGI(TAG, "found write char 0x%04X, value handle %u",
                 uuid, chr->val_handle);
    }
    return 0;
}

static int on_svc(uint16_t conn, const struct ble_gatt_error *err,
                  const struct ble_gatt_svc *svc, void *arg)
{
    (void)arg;

    if (err->status == BLE_HS_EDONE) {
        return 0;
    }
    if (err->status != 0) {
        ESP_LOGE(TAG, "service discovery failed: %d", err->status);
        return 0;
    }
    char ubuf[BLE_UUID_STR_LEN];
    ESP_LOGD(TAG, "service %s handles %u..%u",
             ble_uuid_to_str(&svc->uuid.u, ubuf),
             svc->start_handle, svc->end_handle);
    int rc = ble_gattc_disc_all_chrs(conn, svc->start_handle, svc->end_handle,
                                     on_chr, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "characteristic discovery start failed: %d", rc);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* GAP                                                                 */

static bool advert_is_scanner(const struct ble_gap_disc_desc *d)
{
    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, d->data, d->length_data) != 0) {
        return false;
    }
    if (f.name != NULL && f.name_len >= strlen(SCANNER_NAME) &&
        memcmp(f.name, SCANNER_NAME, strlen(SCANNER_NAME)) == 0) {
        return true;
    }
    /* It also advertises the vendor service UUID, so match on that too. */
    for (int i = 0; i < f.num_uuids16; i++) {
        if (ble_uuid_u16(&f.uuids16[i].u) == UUID_SVC_DATA) {
            return true;
        }
    }
    return false;
}

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;

    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        if (!advert_is_scanner(&event->disc)) {
            return 0;
        }
        ESP_LOGI(TAG, "found %s at %02x:%02x:%02x:%02x:%02x:%02x (rssi %d)",
                 SCANNER_NAME,
                 event->disc.addr.val[5], event->disc.addr.val[4],
                 event->disc.addr.val[3], event->disc.addr.val[2],
                 event->disc.addr.val[1], event->disc.addr.val[0],
                 event->disc.rssi);
        s_found_us = esp_timer_get_time();
        ble_gap_disc_cancel();
        /* 5 s, not the leisurely default: after a power cycle the scanner
         * has been seen advertising its name from a transient random address
         * (f3:ff:30:00:35:00) that never completes a connection. The attempt
         * has to time out before the rescan can find the real one, so its
         * length is pure added downtime. At the ranges this runs at, a
         * connect that has not completed in 5 s is not going to. */
        int rc = ble_gap_connect(s_own_addr_type, &event->disc.addr, 5000,
                                 NULL, gap_event_cb, NULL);
        if (rc != 0) {
            ESP_LOGE(TAG, "connect failed: %d; rescanning", rc);
            start_scan();
        }
        return 0;

    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status != 0) {
            s_connect_fails++;
            ESP_LOGW(TAG, "connect error %d; rescanning",
                     event->connect.status);
            start_scan();
            return 0;
        }
        s_conn_handle = event->connect.conn_handle;
        s_rx_val_handle = 0;
        s_rx_cccd_handle = 0;
        ESP_LOGI(TAG, "connected, handle %u", s_conn_handle);
        s_connect_us = esp_timer_get_time();
        setup_watchdog_start();

        /* Deliberately NO connection-parameter update here. One used to be
         * issued at this point, and two facts killed it. First, it never
         * stuck: the scanner requests 20 ms with latency 0 moments later and
         * wins, every time, so the request bought nothing. Second, it is an
         * LL procedure launched at a peer that is negotiating its own
         * parameters and about to be asked to pair -- and once WiFi joined
         * the radio, that pile-up reproducibly ended with the scanner never
         * answering the encryption request at all (SM timeout, status 13).
         * The 2013-era stack tolerates one thing at a time. */

        /* Everything else waits for BLE_GAP_EVENT_LINK_ESTAB. This NimBLE
         * splits connection setup in two, and CONNECT fires before the link
         * is usable -- calling ble_gap_security_initiate() here returns
         * ENOTSUP, which reads misleadingly like "security is not compiled
         * in" rather than "not yet". */
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGW(TAG, "disconnected (reason 0x%x); rescanning",
                 event->disconnect.reason);
        s_disc_reason = (uint8_t)event->disconnect.reason;
        if (s_linked_us) {
            s_link_s = (uint32_t)((esp_timer_get_time() - s_linked_us) / 1000000);
            s_linked_us = 0;
        }

        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_tx_val_handle = 0;
#if CONFIG_BLE_SCANNER_BATTERY
        esp_timer_stop(s_bat_timer);   /* last reading stays; it is still true */
#endif
        s_len = 0;
        s_overflow = false;
        s_flush_armed = false;
        setup_watchdog_stop();
        link_down();
        start_scan();
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX: {
        ESP_LOGI(TAG, "NOTIFY handle=%u indication=%d len=%u",
                 event->notify_rx.attr_handle, event->notify_rx.indication,
                 (unsigned)OS_MBUF_PKTLEN(event->notify_rx.om));
        feed_om(event->notify_rx.om);
        return 0;
    }

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU now %u (max notification payload %u bytes)",
                 event->mtu.value, event->mtu.value - 3);
        return 0;

    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(s_conn_handle, &d) == 0) {
            ESP_LOGI(TAG, "conn params: interval %.2f ms, latency %u, "
                          "timeout %u ms",
                     d.conn_itvl * 1.25, d.conn_latency,
                     d.supervision_timeout * 10);
        }
        return 0;
    }

    case BLE_GAP_EVENT_ENC_CHANGE: {
        struct ble_gap_conn_desc d;
        int rc2 = ble_gap_conn_find(s_conn_handle, &d);
        ESP_LOGI(TAG, "encryption change: status %d, encrypted=%d bonded=%d",
                 event->enc_change.status,
                 rc2 == 0 ? d.sec_state.encrypted : -1,
                 rc2 == 0 ? d.sec_state.bonded : -1);
        if (event->enc_change.status != 0) {
            int st = event->enc_change.status;
            /* Nothing is stored, so there is nothing to clean up: drop the
             * link and the next connect pairs fresh by construction. */
            ESP_LOGW(TAG, "encryption failed (0x%04x); reconnecting", st);
            ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        begin_gatt();
        return 0;
    }

    case BLE_GAP_EVENT_LINK_ESTAB: {
        if (event->link_estab.status != 0) {
            /* Fires for failed connections too -- observed after a connect
             * timeout, where proceeding here meant calling
             * security_initiate() on a link that does not exist. */
            ESP_LOGW(TAG, "link establishment failed: %d",
                     event->link_estab.status);
            return 0;
        }
        ESP_LOGI(TAG, "link established");
        /* No MTU exchange here. It used to fire before pairing, which put an
         * ATT request in flight while SMP was starting; begin_gatt() runs it
         * after encryption instead, and discovery follows from its callback,
         * so the scanner sees exactly one procedure at a time. */

        /* Encrypt before touching GATT. The scanner accepts discovery and a
         * CCCD write on a plaintext link, reports the CCCD as set, and then
         * never sends a notification -- indistinguishable from a healthy
         * idle link. NimBLE centrals do not encrypt on their own. */
#if !CONFIG_BLE_SCANNER_ENCRYPT
        ESP_LOGW(TAG, "encryption disabled: plaintext link");
        begin_gatt();
        return 0;
#endif
        int sec = ble_gap_security_initiate(s_conn_handle);
        if (sec == BLE_HS_EALREADY) {
            /* Already encrypted, so no ENC_CHANGE is coming -- and discovery
             * only ever started from that event. This was a dead end: the
             * link stayed up, unsubscribed, amber, indefinitely. */
            ESP_LOGI(TAG, "already encrypted; going straight to discovery");
            begin_gatt();
        } else if (sec != 0) {
            /* Do not carry on unencrypted: the link would look healthy and
             * deliver nothing. Drop it and let the reconnect path retry. */
            ESP_LOGE(TAG, "security_initiate failed: %d; dropping link", sec);
            ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        } else {
            /* Logged on success too: without it, "pairing was requested and
             * ignored" and "pairing was never requested" produce identical
             * output, which is exactly the ambiguity that made this hard to
             * find. The watchdog covers the peer never replying. */
            ESP_LOGI(TAG, "pairing requested, waiting for the scanner");
        }
        return 0;
    }

    default:
        ESP_LOGD(TAG, "unhandled GAP event type %d", event->type);
        return 0;
    }
}

/*
 * Release: the bridge lets go of the scanner for a while so a phone can use it.
 * A plain disconnect would not hold, because the scanner advertises again at
 * once and the scan below picks it straight back up. So while released no
 * scan is started at all. The pause ends by its timer, by resume, or by a
 * restart (it is not saved).
 */
static volatile bool    s_released;
static int64_t          s_release_until_us;
static esp_timer_handle_t s_release_timer;

static void release_timer_cb(void *arg)
{
    (void)arg;
    ble_scanner_resume();
}

static void start_scan(void)
{
    if (s_released) {
        ESP_LOGI(TAG, "released for a phone; not scanning");
        return;
    }
    struct ble_gap_disc_params p = {
        .itvl = 96,       /* 96 * 0.625 ms = 60 ms */
        .window = 48,     /* 50% duty; leaves radio time for WiFi later */
        .filter_duplicates = 1,
        .passive = 0,
    };
    s_scan_us = esp_timer_get_time();
    int rc = ble_gap_disc(s_own_addr_type, BLE_HS_FOREVER, &p,
                          gap_event_cb, NULL);
    if (rc == BLE_HS_ENOTSYNCED) {
        /* Mid-reset. Not an error: on_sync restarts scanning the moment the
         * host is back, so there is nothing to do but not panic. */
        ESP_LOGI(TAG, "host resetting; scan restarts on sync");
    } else if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_disc failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "scanning for %s", SCANNER_NAME);
    }
}

/* ------------------------------------------------------------------ */

static void on_reset(int reason)
{
    /* Fires for our own scheduled reset and for a genuine controller fault
     * alike. Connection state is gone either way; on_sync follows and
     * restarts scanning, so all this has to do is not lie about the state. */
    ESP_LOGW(TAG, "NimBLE host reset, reason %d", reason);
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_len = 0;
    setup_watchdog_stop();
    link_down();
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);   /* prefer the public address */
    if (rc != 0) {
        ESP_LOGE(TAG, "ensure_addr failed: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "id_infer_auto failed: %d", rc);
        return;
    }
    {
        uint8_t a[6] = {0};
        ble_hs_id_copy_addr(s_own_addr_type, a, NULL);
        ESP_LOGI(TAG, "own addr type=%d %02x:%02x:%02x:%02x:%02x:%02x",
                 s_own_addr_type, a[5], a[4], a[3], a[2], a[1], a[0]);
    }
    start_scan();
}


/* ------------------------------------------------------------------ */
/* public interface                                                    */

void ble_scanner_release(uint32_t minutes)
{
    if (s_release_timer == NULL) {
        const esp_timer_create_args_t a = {
            .callback = release_timer_cb, .name = "ble_release",
        };
        if (esp_timer_create(&a, &s_release_timer) != ESP_OK) {
            return;
        }
    }
    esp_timer_stop(s_release_timer);
    s_released = true;
    if (minutes == 0) {
        s_release_until_us = 0;     /* until ble_scanner_resume() */
    } else {
        s_release_until_us = esp_timer_get_time() + (int64_t)minutes * 60 * 1000000;
        esp_timer_start_once(s_release_timer, (uint64_t)minutes * 60 * 1000000);
    }
    ESP_LOGW(TAG, "releasing the scanner for %u min (0 = until taken back)", (unsigned)minutes);

    ble_gap_disc_cancel();
    ble_gap_conn_cancel();
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    }
}

void ble_scanner_resume(void)
{
    if (!s_released) {
        return;
    }
    s_released = false;
    s_release_until_us = 0;
    if (s_release_timer != NULL) {
        esp_timer_stop(s_release_timer);
    }
    ESP_LOGI(TAG, "scanner taken back");
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        start_scan();
    }
}

int ble_scanner_release_left_s(void)
{
    if (!s_released) {
        return -1;
    }
    if (s_release_until_us == 0) {
        return -2;
    }
    int64_t left = (s_release_until_us - esp_timer_get_time()) / 1000000;
    return left < 0 ? 0 : (int)left;
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_scanner_start(const ble_scanner_callbacks_t *cb)
{
    if (cb != NULL) {
        s_cb = *cb;
    }

    const esp_timer_create_args_t sargs = {
        .callback = setup_timer_cb, .name = "ble_setup",
    };
    ESP_ERROR_CHECK(esp_timer_create(&sargs, &s_setup_timer));

    const esp_timer_create_args_t iargs = {
        .callback = idle_flush_cb, .name = "scanflush",
    };
    ESP_ERROR_CHECK(esp_timer_create(&iargs, &s_idle_timer));
#if CONFIG_BLE_SCANNER_BATTERY
    const esp_timer_create_args_t bargs = {
        .callback = battery_tick, .name = "ble_battery",
    };
    ESP_ERROR_CHECK(esp_timer_create(&bargs, &s_bat_timer));
#endif
    const esp_timer_create_args_t cargs = {
        .callback = cmd_flush, .name = "ble_cmd",
    };
    ESP_ERROR_CHECK(esp_timer_create(&cargs, &s_cmd_timer));
    const esp_timer_create_args_t rargs = {
        .callback = rssi_sample, .name = "ble_rssi",
    };
    ESP_ERROR_CHECK(esp_timer_create(&rargs, &s_rssi_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_rssi_timer, 5 * 1000 * 1000));

    ESP_LOGI(TAG, "build: NIMBLE_BLE_SM=%d SM_LEGACY=%d SM_SC=%d",
             NIMBLE_BLE_SM, MYNEWT_VAL(BLE_SM_LEGACY), MYNEWT_VAL(BLE_SM_SC));
    ESP_ERROR_CHECK(nimble_port_init());

    /* After nimble_port_init(), not before: the FreeRTOS npl port allocates
     * these from NimBLE's own pools, so calling them earlier faults on a null
     * pool and boot-loops. */
    ble_npl_event_init(&s_setup_fail_ev, setup_failed, NULL);
    ble_npl_event_init(&s_idle_flush_ev, idle_flush_fn, NULL);

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    /* Just Works: the scanner has no display or keyboard. No bonding and no
     * key distribution -- any session key encrypts one connection and dies
     * with it. Inert unless BLE_SCANNER_ENCRYPT is set. */
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_sc = 0;      /* the scanner is a 4.0/4.1-era stack */
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_our_key_dist = 0;
    ble_hs_cfg.sm_their_key_dist = 0;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();

    nimble_port_freertos_init(host_task);
}


#if CONFIG_BLE_SCANNER_PROFILE_NETUM_C750
int ble_scanner_set(const char *slot, const char *value)
{
    for (int i = 0; i < CMD_SLOTS; i++) {
        if (slot == NULL || strcmp(slot, s_slots[i].name) != 0) {
            continue;
        }
        if (value == NULL || strlen(value) == 0 || strlen(value) > 2) {
            return -1;
        }
        /* Whole-word match against the allowed list. */
        const char *p = s_slots[i].values;
        bool ok = false;
        while (*p) {
            const char *e = strchr(p, ' ');
            size_t n = e ? (size_t)(e - p) : strlen(p);
            if (n == strlen(value) && strncmp(p, value, n) == 0) {
                ok = true;
                break;
            }
            p += n + (e ? 1 : 0);
        }
        if (!ok) {
            return -1;
        }
        strlcpy(s_cmd_val[i], value, sizeof(s_cmd_val[i]));
        s_cmd_state[i] = 1;
        if (s_linked) {
            cmd_kick(100 * 1000);
            return 0;
        }
        return 1;
    }
    return -1;
}

bool ble_scanner_setting(int idx, const char **name, char *value, size_t len, int *state)
{
    if (idx < 0 || idx >= CMD_SLOTS) {
        return false;
    }
    *name = s_slots[idx].name;
    *state = s_cmd_state[idx];
    strlcpy(value, *state ? s_cmd_val[idx] : "", len);
    return true;
}
#else
int ble_scanner_set(const char *slot, const char *value)
{
    (void)slot; (void)value;
    return -1;
}

bool ble_scanner_setting(int idx, const char **name, char *value, size_t len, int *state)
{
    (void)idx; (void)name; (void)value; (void)len; (void)state;
    return false;
}
#endif

bool ble_scanner_is_linked(void)
{
    return s_linked;
}

void ble_scanner_status(char *out, size_t len)
{
    struct ble_gap_conn_desc d;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
        ble_gap_conn_find(s_conn_handle, &d) == 0) {
        int n = snprintf(out, len, "ble=up itvl=%.2fms rssi=%d scans=%" PRIu32,
                         d.conn_itvl * 1.25, s_rssi, s_scan_count);
#if CONFIG_BLE_SCANNER_BATTERY
        if (s_bat_pct >= 0 && n > 0 && (size_t)n < len) {
            n += snprintf(out + n, len - n, " bat=%d%%", s_bat_pct);
        }
#endif
        if (n > 0 && (size_t)n < len) {
            /* wait: how long the bridge scanned before it saw the scanner.
             * setup: connect to subscribed. Both are "the last time". */
            snprintf(out + n, len - n, " links=%" PRIu32 " wait=%" PRIu32
                     "ms setup=%" PRIu32 "ms", s_links, s_wait_ms, s_setup_ms);
        }
    } else {
        /* While scanning, what matters is why the last link ended and how
         * long this scan has been going: a wait that keeps growing while the
         * scanner is known to be advertising is the bridge's fault. */
        snprintf(out, len, "ble=scanning scans=%" PRIu32 " links=%" PRIu32
                 " fails=%" PRIu32 " last=%" PRIu32 "s disc=0x%02x scanning=%" PRIu32 "s",
                 s_scan_count, s_links, s_connect_fails, s_link_s, s_disc_reason,
                 (uint32_t)((esp_timer_get_time() - s_scan_us) / 1000000));
    }
}

void ble_scanner_info(int *state, int *seen_s, uint32_t *scans)
{
    /* 0 = never found since start, 1 = connected, 2 = asleep or away,
     * 3 = released for a phone. */
    int64_t now = esp_timer_get_time();
    int64_t last = s_last_linked_us > s_found_us ? s_last_linked_us : s_found_us;
    if (s_released) {
        *state = 3;
        *seen_s = last == 0 ? -1 : (int)((now - last) / 1000000);
    } else if (s_linked) {
        *state = 1;
        *seen_s = 0;
    } else if (last == 0) {
        *state = 0;
        *seen_s = -1;
    } else {
        *state = 2;
        *seen_s = (int)((now - last) / 1000000);
    }
    *scans = s_scan_count;
}

void ble_scanner_summary(char *out, size_t len)
{
    /* The scanner sleeps after about a minute idle and drops the link, so
     * "not connected" is the normal state and has to be told apart from
     * "never found". */
    int64_t now = esp_timer_get_time();
    if (s_released) {
        if (ble_scanner_release_left_s() >= 0) {
            snprintf(out, len, "released for a phone, %d min left", (ble_scanner_release_left_s() + 59) / 60);
        } else {
            snprintf(out, len, "released for a phone until taken back");
        }
    } else if (s_linked) {
        int bat = -1;
        ble_scanner_battery(&bat, NULL);
        if (bat >= 0) {
            snprintf(out, len, "connected, battery %d%%, %" PRIu32 " scans", bat, s_scan_count);
        } else {
            snprintf(out, len, "connected, %" PRIu32 " scans", s_scan_count);
        }
    } else if (s_last_linked_us == 0 && s_found_us == 0) {
        snprintf(out, len, "never found since start - wake it with the trigger, "
                           "check it is in Bluetooth (BLE) mode and not paired to a phone");
    } else {
        int64_t last = s_last_linked_us > s_found_us ? s_last_linked_us : s_found_us;
        unsigned m = (unsigned)((now - last) / 60000000);
        snprintf(out, len, "asleep or away, last seen %u min ago - pull the trigger to wake it",
                 m);
    }
}

bool ble_scanner_battery(int *pct, int *mv)
{
#if CONFIG_BLE_SCANNER_BATTERY
    if (s_bat_pct < 0) {
        return false;
    }
    if (pct) *pct = s_bat_pct;
    if (mv)  *mv  = s_bat_mv;
    return true;
#else
    (void)pct; (void)mv;
    return false;
#endif
}
