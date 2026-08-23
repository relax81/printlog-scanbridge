/*
 * scanbridge PoC
 *
 * Connect to a ScanAvenger SA1100 in BLE mode and print every scanned barcode
 * to the serial console. Nothing else -- no WiFi, no MQTT, no queue. This is
 * the "minimum viable link" step: if this runs for a day without losing scans,
 * the rest of the architecture is worth building.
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
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "led_strip.h"
#include "nvs_flash.h"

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

static const char *TAG = "scanbridge";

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
static uint16_t s_svc_changed_val;   /* 0x2A05 value handle */

static char           s_buf[SCAN_BUF_LEN];
static size_t         s_len;
static TimerHandle_t  s_idle_timer;
static uint32_t       s_scan_count;

static void start_scan(void);
static TimerHandle_t s_sec_timer;
static int on_rx_read(uint16_t conn, const struct ble_gatt_error *err,
                      struct ble_gatt_attr *attr, void *arg);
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
    LED_SEARCHING();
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
    ESP_LOGI(TAG, "SCAN #%" PRIu32 " (%u bytes): %s",
             ++s_scan_count, (unsigned)n, s_buf);
}

static void idle_flush_cb(TimerHandle_t t)
{
    (void)t;
    emit_scan();
}

static void feed(const uint8_t *data, uint16_t len)
{
    if (s_len + len >= sizeof(s_buf)) {
        ESP_LOGW(TAG, "reassembly buffer full, dropping %u bytes", len);
        s_len = 0;
        return;
    }
    memcpy(s_buf + s_len, data, len);
    s_len += len;

    xTimerStop(s_idle_timer, 0);
    if (data[len - 1] == '\r' || data[len - 1] == '\n') {
        emit_scan();
    } else {
        xTimerStart(s_idle_timer, 0);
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
    LED_LINKED();
    ESP_LOGI(TAG, "CCCD written; reading it back");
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
        if (s_svc_changed_val != 0) {
            uint8_t ind[2] = {2, 0};   /* indications on */
            ESP_LOGI(TAG, "subscribing to Service Changed CCCD (handle %u)",
                     s_svc_changed_val + 1);
            ble_gattc_write_flat(conn, s_svc_changed_val + 1, ind, sizeof(ind),
                                 NULL, NULL);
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
    ESP_LOGI(TAG, "  chr %s val=%u props=0x%02x",
             ble_uuid_to_str(&chr->uuid.u, cbuf), chr->val_handle,
             chr->properties);
    uint16_t uuid = ble_uuid_u16(&chr->uuid.u);
    if (uuid == 0x2A05) {
        s_svc_changed_val = chr->val_handle;
    }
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
        /* One sweep over the whole table rather than per-service walks. */
        int rc = ble_gattc_disc_all_chrs(conn, 1, 0xffff, on_chr, NULL);
        if (rc != 0) {
            ESP_LOGE(TAG, "characteristic discovery start failed: %d", rc);
        }
        return 0;
    }
    if (err->status != 0) {
        ESP_LOGE(TAG, "service discovery failed: %d", err->status);
        return 0;
    }
    char ubuf[BLE_UUID_STR_LEN];
    ESP_LOGI(TAG, "service %s handles %u..%u",
             ble_uuid_to_str(&svc->uuid.u, ubuf),
             svc->start_handle, svc->end_handle);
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
        int rc = ble_gap_connect(s_own_addr_type, &event->disc.addr, 10000,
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
        s_svc_changed_val = 0;
        ESP_LOGI(TAG, "connected, handle %u", s_conn_handle);

        /* The scanner asks for a 7.5 ms interval with slave latency 100 and a
         * 3 s supervision timeout. That is a lot of radio contention and only
         * ~4x margin between its longest sanctioned silence and the timeout,
         * which gets thin once WiFi shares the radio. Ask for something calmer:
         * 30 ms interval, no latency, 6 s supervision. */
        struct ble_gap_upd_params up = {
            .itvl_min = 24,   /* 24 * 1.25 ms = 30 ms */
            .itvl_max = 40,   /* 50 ms */
            .latency  = 0,
            .supervision_timeout = 600, /* 600 * 10 ms = 6 s */
        };
        ble_gap_update_params(s_conn_handle, &up);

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
            /* 0x023D is HCI "Connection Terminated Due to MIC Failure": our
             * stored LTK no longer matches the peer's. The scanner's bond
             * table is tiny (probably one slot), so bonding it to anything
             * else silently evicts us while we keep a key we think is good.
             * Retrying with that key loops forever -- delete it and re-pair. */
            ESP_LOGW(TAG, "encryption failed (0x%04x); deleting stale bond",
                     event->enc_change.status);
            if (rc2 == 0) {
                int drc = ble_store_util_delete_peer(&d.peer_id_addr);
                ESP_LOGW(TAG, "bond delete -> %d; will re-pair on reconnect",
                         drc);
            }
            ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        ble_gattc_disc_svc_by_uuid(s_conn_handle,
                                   BLE_UUID16_DECLARE(UUID_SVC_DATA),
                                   on_svc, NULL);
        return 0;
    }

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        /* Asymmetric bond loss: we still hold keys the scanner has forgotten.
         * Retrying forever produces connect-then-drop loops, so drop our copy
         * and let it pair fresh. Seen on the bench after its battery died. */
        ESP_LOGW(TAG, "peer wants to re-pair; deleting our stale bond");
        {
            struct ble_gap_conn_desc d;
            if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &d) == 0) {
                ble_store_util_delete_peer(&d.peer_id_addr);
            }
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    case BLE_GAP_EVENT_LINK_ESTAB: {
        ESP_LOGI(TAG, "link established");
        ble_gattc_exchange_mtu(s_conn_handle, NULL, NULL);

        /* Encrypt before touching GATT. The scanner accepts discovery and a
         * CCCD write on a plaintext link, reports the CCCD as set, and then
         * never sends a notification -- indistinguishable from a healthy
         * idle link. NimBLE centrals do not encrypt on their own. */
        int sec = ble_gap_security_initiate(s_conn_handle);
        ESP_LOGI(TAG, "security_initiate (in callback) -> %d", sec);
        if (sec != 0 && sec != BLE_HS_EALREADY) {
            xTimerStart(s_sec_timer, 0);   /* try again off the callback */
        }
        return 0;
    }

    default:
        ESP_LOGI(TAG, "unhandled GAP event type %d", event->type);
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
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_disc failed: %d", rc);
    } else {
        ESP_LOGI(TAG, "scanning for %s", SCANNER_NAME);
    }
}

/* ------------------------------------------------------------------ */

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE host reset, reason %d", reason);
}

static void on_sync(void)
{
    /* BlueZ connects with a random own-address; we were using the public
     * factory address. Match it -- the only remaining on-air difference. */
    int rc = ble_hs_util_ensure_addr(1);
    if (rc != 0) {
        ESP_LOGE(TAG, "ensure_addr failed: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(1, &s_own_addr_type);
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
    struct ble_gap_conn_desc d;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
        ble_gap_conn_find(s_conn_handle, &d) == 0) {
        ESP_LOGI(TAG, "alive: encrypted=%d bonded=%d itvl=%.2fms scans=%" PRIu32,
                 d.sec_state.encrypted, d.sec_state.bonded,
                 d.conn_itvl * 1.25, s_scan_count);
        /* No GATT calls from the timer task -- doing a read here crashed the
         * host. Any polling belongs on the NimBLE host task instead. */
    } else {
        ESP_LOGI(TAG, "alive: no link, scanning");
    }
}

/* Deferred second attempt at bringing up encryption. */
static void sec_retry_cb(TimerHandle_t t)
{
    (void)t;
    if (s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    int rc = ble_gap_security_initiate(s_conn_handle);
    ESP_LOGI(TAG, "security_initiate (deferred) -> %d", rc);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "no encryption available; continuing plaintext");
        ble_gattc_disc_all_svcs(s_conn_handle, on_svc, NULL);
    }
}

static int on_rx_read(uint16_t conn, const struct ble_gatt_error *err,
                      struct ble_gatt_attr *attr, void *arg)
{
    (void)conn; (void)arg;
    if (err->status != 0) {
        ESP_LOGW(TAG, "poll read failed: %d", err->status);
        return 0;
    }
    uint8_t v[64];
    uint16_t got = 0;
    ble_hs_mbuf_to_flat(attr->om, v, sizeof(v), &got);
    int nz = 0;
    for (int i = 0; i < got; i++) {
        if (v[i]) { nz = 1; break; }
    }
    if (nz) {
        v[got < sizeof(v) ? got : sizeof(v) - 1] = 0;
        ESP_LOGW(TAG, "POLL 0x2AA1 has data (%u bytes): %s", got, (char *)v);
    } else {
        ESP_LOGI(TAG, "poll 0x2AA1: %u bytes, all zero", got);
    }
    return 0;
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

    s_idle_timer = xTimerCreate("scanflush", pdMS_TO_TICKS(IDLE_FLUSH_MS),
                                pdFALSE, NULL, idle_flush_cb);
    s_sec_timer = xTimerCreate("secretry", pdMS_TO_TICKS(400),
                               pdFALSE, NULL, sec_retry_cb);
    TimerHandle_t hb = xTimerCreate("heartbeat", pdMS_TO_TICKS(20000),
                                    pdTRUE, NULL, heartbeat_cb);
    xTimerStart(hb, 0);

    ESP_LOGI(TAG, "build: NIMBLE_BLE_SM=%d SM_LEGACY=%d SM_SC=%d",
             NIMBLE_BLE_SM, MYNEWT_VAL(BLE_SM_LEGACY), MYNEWT_VAL(BLE_SM_SC));
    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    /* Just Works: the scanner has no display or keyboard. */
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 0;      /* the scanner is a 4.0/4.1-era stack */
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();

    nimble_port_freertos_init(host_task);
}
