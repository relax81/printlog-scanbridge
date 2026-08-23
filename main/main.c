/*
 * scanbridge PoC
 *
 * Connect to a ScanAvenger SA1100 in BLE mode and print every scanned barcode
 * to the serial console, with a WiFi station up alongside it. No MQTT and no
 * queue yet -- the network is here so that coexistence gets measured on the
 * same link the scans arrive on, rather than discovered later.
 *
 * The scanner's GATT layout is undocumented by the vendor; it was recovered by
 * enumeration. See ~/Projects/Scratch/sa1100/README.md.
 *
 *   service 0xFEEA          vendor UART-over-GATT bridge (16-bit, advertised)
 *     char 0x2AA1  notify   scanner -> host, barcode bytes + CR
 *     char 0x2AA2  write    host -> scanner (accepts writes, does nothing)
 *
 * Note both characteristic UUIDs are SIG-assigned values reused for vendor
 * purposes -- 0x2AA1 is officially "Magnetic Flux Density - 3D". Tools that
 * pretty-print SIG names will mislabel them.
 */
#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "led_strip.h"
#include "nvs_flash.h"

#include "mqtt.h"
#include "wifi.h"

#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_opt.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

/* Provided by NimBLE's store/config component. ESP-IDF does not declare this
 * in a public header, but every NimBLE app that bonds must call it: without it
 * the bond store callbacks stay null, pairing cannot allocate a bond, and
 * ble_gap_security_initiate() fails with a misleading ENOTSUP. */
void ble_store_config_init(void);

/* Also private but linked (ble_hs_priv.h). Schedules a full host reset: the
 * controller is re-initialized, on_reset then on_sync fire, and scanning
 * restarts from scratch. The nuclear option for a link the controller cannot
 * tear down politely -- WiFi and MQTT are unaffected. */
void ble_hs_sched_reset(int reason);

static const char *TAG = "scanbridge";

/* Set to 0 to skip pairing entirely and talk over a plaintext link. */
#define SCANBRIDGE_ENCRYPT  0

/* Set to 0 to leave BLE off and run the WiFi station alone. Both radios share
 * one front end, so when either misbehaves the first question is always
 * whether it still misbehaves by itself. Being able to answer that without
 * editing the boot path is worth the two lines it costs. */
#define SCANBRIDGE_BLE   1

#define SCANNER_NAME    "ScanAvengerBLE"
#define UUID_SVC_DATA   0xFEEA
#define UUID_CHR_RX     0x2AA1   /* notify: scanner -> us */
#define UUID_CHR_TX     0x2AA2   /* write:  us -> scanner */

/* A scan is terminated by CR under the default suffix configuration, but the
 * suffix is user-configurable and can be switched off, so an idle timer backs
 * it up. At a 185-byte MTU a normal barcode arrives whole and this only
 * matters for unusually long payloads. */
#define SCAN_BUF_LEN    512
#define IDLE_FLUSH_MS   250

static uint8_t  s_own_addr_type;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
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
/* Healthy setup measures 1.1 s end to end and encryption specifically
 * completes in under 400 ms, so three seconds is already generous. */
#define SETUP_TIMEOUT_MS    3000
/* How long a termination gets before we stop asking and reset the host.
 * Observed twice: during a wedged encryption-start the terminate is accepted
 * (rc 0) and then simply never happens, so this stays short. */
#define TEARDOWN_GRACE_MS   2000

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

static void start_scan(void);
static void begin_gatt(void);
static int on_svc(uint16_t conn, const struct ble_gatt_error *err,
                  const struct ble_gatt_svc *svc, void *arg);
static void setup_watchdog_stop(void);
static int on_cccd_read(uint16_t conn, const struct ble_gatt_error *err,
                        struct ble_gatt_attr *attr, void *arg);

/* ------------------------------------------------------------------ */
/* status LED                                                          */
/*
 * Onboard WS2812 on the S3 SuperMini (GPIO 48, RGB-ordered on this board,
 * not the usual GRB). The colour encodes link state so the bench does not
 * need a serial monitor attached:
 *
 *   amber breathing  scanning, no scanner found
 *   dim blue         connected and subscribed, idle
 *   green flash      barcode received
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
#define LED_SCAN()       led_flash(0, 60, 0)   /* green flash */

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

static int64_t s_connect_us;

/*
 * There is no bond. Every connection pairs fresh, and nothing is stored.
 *
 * This replaced three successive bond-management policies, each of which
 * fought the same measured fact: encryption with a stored key either
 * completes in under 400 ms or wedges the scanner's stack entirely, because
 * it drops its bond store on power-off and does not reject an unknown key --
 * it just goes silent, with a teardown that can take 40 s to time out. Fresh
 * Just Works pairing, meanwhile, succeeded every single time in ~300 ms with
 * no interaction. A bond that saves 300 ms when it works and costs a
 * stall-detect-reset cycle whenever the scanner has rebooted is not worth
 * storing, and once nothing is stored, every connection is the same
 * connection: connect, pair, discover, subscribe.
 *
 * What the encryption is still for: keeping scan payloads off the air in
 * plaintext. What it is not: real security. LE Legacy Just Works is
 * defeated by anyone who captures a pairing exchange, and one now happens on
 * every connect. Genuine protection is the application layer's job.
 */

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
    LED_SCAN();
    /* Before logging, not after: the point is to have the radio awake by the
     * time there is a verdict to receive, and every millisecond spent here is
     * a millisecond of the window already gone. */
    wifi_boost();
    mqtt_publish_scan(s_buf, n);
    ESP_LOGI(TAG, "SCAN #%" PRIu32 " (%u bytes): %s",
             ++s_scan_count, (unsigned)n, s_buf);
}

/* Timer task -> host task. Nothing but the hop happens here. */
static void idle_flush_fn(struct ble_npl_event *ev)
{
    (void)ev;
    emit_scan();
}

static void idle_flush_cb(void *arg)
{
    (void)arg;
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_idle_flush_ev);
}

static void feed(const uint8_t *data, uint16_t len)
{
    if (len == 0) {
        /* A zero-length notification is legal, and the terminator check
         * below would read data[-1] on one. */
        return;
    }
    if (s_len + len >= sizeof(s_buf)) {
        ESP_LOGW(TAG, "reassembly buffer full, dropping %u bytes", len);
        s_len = 0;
        return;
    }
    memcpy(s_buf + s_len, data, len);
    s_len += len;

    esp_timer_stop(s_idle_timer);
    if (data[len - 1] == '\r' || data[len - 1] == '\n') {
        emit_scan();
    } else {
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
    ESP_LOGI(TAG, "setup complete in %lld ms",
             (esp_timer_get_time() - s_connect_us) / 1000);
    LED_LINKED();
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

        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_len = 0;
        setup_watchdog_stop();
        LED_SEARCHING();
        start_scan();
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
        uint8_t tmp[SCAN_BUF_LEN];
        if (len > sizeof(tmp)) {
            len = sizeof(tmp);
        }
        if (ble_hs_mbuf_to_flat(event->notify_rx.om, tmp, len, &len) == 0) {
            ESP_LOGI(TAG, "NOTIFY handle=%u indication=%d len=%u",
                     event->notify_rx.attr_handle,
                     event->notify_rx.indication, len);
            feed(tmp, len);
        }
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
#if !SCANBRIDGE_ENCRYPT
        ESP_LOGW(TAG, "SCANBRIDGE_ENCRYPT=0: plaintext link");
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

static void start_scan(void)
{
    struct ble_gap_disc_params p = {
        .itvl = 96,       /* 96 * 0.625 ms = 60 ms */
        .window = 48,     /* 50% duty; leaves radio time for WiFi later */
        .filter_duplicates = 1,
        .passive = 0,
    };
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
    LED_SEARCHING();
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

/* Log a line every 30 s while connected. Without it a live-but-silent link
 * and a wedged one produce identical output: nothing. */
static void heartbeat_cb(TimerHandle_t t)
{
    (void)t;
    char net[64], up[64];
    wifi_status(net, sizeof(net));
    mqtt_status(up, sizeof(up));

    struct ble_gap_conn_desc d;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
        ble_gap_conn_find(s_conn_handle, &d) == 0) {
        ESP_LOGI(TAG,
                 "alive: encrypted=%d bonded=%d itvl=%.2fms scans=%" PRIu32 " %s",
                 d.sec_state.encrypted, d.sec_state.bonded,
                 d.conn_itvl * 1.25, s_scan_count, net);
        ESP_LOGI(TAG, "       %s", up);
        /* No GATT calls from the timer task -- doing a read here crashed the
         * host. Any polling belongs on the NimBLE host task instead. */
    } else {
        ESP_LOGI(TAG, "alive: no link, scanning %s %s", net, up);
    }
}



static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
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
    wifi_start();
    mqtt_start();

    const esp_timer_create_args_t sargs = {
        .callback = setup_timer_cb, .name = "ble_setup",
    };
    ESP_ERROR_CHECK(esp_timer_create(&sargs, &s_setup_timer));

    const esp_timer_create_args_t iargs = {
        .callback = idle_flush_cb, .name = "scanflush",
    };
    ESP_ERROR_CHECK(esp_timer_create(&iargs, &s_idle_timer));

    TimerHandle_t hb = xTimerCreate("heartbeat", pdMS_TO_TICKS(20000),
                                    pdTRUE, NULL, heartbeat_cb);
    /* Unchecked, xTimerStart() on a null handle faults inside FreeRTOS with
     * a backtrace that says nothing about the allocation that failed. */
    ESP_ERROR_CHECK(hb != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    xTimerStart(hb, 0);

#if !SCANBRIDGE_BLE
    ESP_LOGW(TAG, "SCANBRIDGE_BLE=0: WiFi only, BLE stack not started");
    return;
#endif

    ESP_LOGI(TAG, "build: NIMBLE_BLE_SM=%d SM_LEGACY=%d SM_SC=%d",
             NIMBLE_BLE_SM, MYNEWT_VAL(BLE_SM_LEGACY), MYNEWT_VAL(BLE_SM_SC));
    ESP_ERROR_CHECK(nimble_port_init());

    /* After nimble_port_init(), not before: the FreeRTOS npl port allocates
     * the event from NimBLE's own pools, so calling this earlier faults on a
     * null pool and boot-loops. */
    ble_npl_event_init(&s_setup_fail_ev, setup_failed, NULL);
    ble_npl_event_init(&s_idle_flush_ev, idle_flush_fn, NULL);

    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    /* Just Works: the scanner has no display or keyboard. No bonding and no
     * key distribution -- the session key encrypts this connection and dies
     * with it, which is the whole design. */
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
