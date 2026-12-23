#include "netlink.h"

#include "devcfg.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "soc/soc_caps.h"

static const char *TAG = "scanbridge.wifi";

/* How many APs a single scan may report. A busy site has plenty of neighbours
 * on other SSIDs and they all land in this list; only ours are considered. */
#define SCAN_MAX_AP     32

/* Roam only for a clearly better AP. RSSI wanders by several dB on its own,
 * so a small margin would have the station ping-ponging between two APs and
 * dropping the link on every hop -- worse than staying on the weaker one. */
#define ROAM_MARGIN_DB  8

/* Floor for a roam scan, so a stream of RSSI-low events cannot turn into a
 * stream of scans. Scanning costs a connected station real airtime. */
#define ROAM_SCAN_MIN_INTERVAL_US  (30 * 1000 * 1000)

static bool               s_enabled;
static volatile bool      s_up;
static uint32_t           s_drops;    /* lost an established link */
static uint32_t           s_fails;    /* never got that far */
static uint32_t           s_roams;
static uint32_t           s_backoff_ms = 1000;

static TaskHandle_t       s_join_task;
static int64_t            s_last_roam_scan_us;

/* The AP chosen by the last scan, and how many times we have insisted on it.
 *
 * This network's dual-band AP rejects the first authentication attempt and
 * accepts the second, every time -- the signature of band steering trying to
 * push the client to 5 GHz, which this radio cannot reach. Treating that first
 * rejection as a failure meant a rescan and a backoff for something the AP was
 * always going to allow on the next knock: 21 s to an IP instead of 9.
 *
 * So a rejection while joining re-knocks on the same door a few times before
 * concluding the AP is genuinely unavailable and starting over. */
#define QUICK_RETRY_MAX  4
#define QUICK_RETRY_MS   250

static wifi_ap_record_t   s_target;
static bool               s_have_target;
static uint32_t           s_quick_retries;
static uint8_t            s_last_reason;

/* Boost window: PS is off while this timer is pending, restored when it
 * fires. Restarting it while pending simply extends the window. */
static esp_timer_handle_t s_boost_timer;
static volatile bool      s_boosted;

/* ------------------------------------------------------------------ */
/* remembered AP                                                       */

/*
 * A full scan costs about 8.5 s of continuous receive before the station has
 * even tried to associate -- every boot, every time. That is the single
 * largest block of radio-on time in the join, and on a device that wakes on a
 * LiPo it is the one worth removing.
 *
 * A bridge sits in one place, so the AP it used last time is almost always
 * still the right answer. Remember it and knock on that door first; the scan
 * stays as the fallback for when the answer has changed.
 */
#define NVS_NS      "sb_wifi"
#define NVS_KEY_AP  "ap"

typedef struct {
    uint8_t bssid[6];
    uint8_t channel;
} saved_ap_t;

static void save_ap(const uint8_t *bssid, uint8_t channel)
{
    saved_ap_t rec;
    memcpy(rec.bssid, bssid, sizeof(rec.bssid));
    rec.channel = channel;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    /* Only write on change: this runs on every join, and NVS is flash. */
    saved_ap_t old;
    size_t len = sizeof(old);
    if (nvs_get_blob(h, NVS_KEY_AP, &old, &len) != ESP_OK ||
        len != sizeof(old) || memcmp(&old, &rec, sizeof(rec)) != 0) {
        nvs_set_blob(h, NVS_KEY_AP, &rec, sizeof(rec));
        nvs_commit(h);
    }
    nvs_close(h);
}

static bool load_ap(wifi_ap_record_t *out)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    saved_ap_t rec;
    size_t len = sizeof(rec);
    esp_err_t err = nvs_get_blob(h, NVS_KEY_AP, &rec, &len);
    nvs_close(h);

    if (err != ESP_OK || len != sizeof(rec)) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    memcpy(out->bssid, rec.bssid, sizeof(rec.bssid));
    out->primary = rec.channel;
    return true;
}

/* ------------------------------------------------------------------ */
/* power                                                               */

static void set_ps(wifi_ps_type_t mode)
{
    esp_err_t err = esp_wifi_set_ps(mode);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_set_ps(%d): %s", mode, esp_err_to_name(err));
    }
}

static void boost_expired(void *arg)
{
    (void)arg;
    s_boosted = false;
    set_ps(WIFI_PS_MIN_MODEM);
}

void netlink_boost(void)
{
#if CONFIG_NETLINK_PS_NONE
    /* Nothing to lift -- the radio never sleeps in this mode. */
    return;
#else
    if (!s_enabled) {
        return;
    }
    /* Unconditional, and that matters. Gating this on s_boosted raced
     * boost_expired(): a scan landing as the previous window expired would
     * skip the call, then boost_expired() would restore modem sleep on the
     * esp_timer task, and the newly armed window would run with power save
     * ON -- the scan that asked for low latency getting exactly the 561 ms
     * behaviour the feature exists to prevent. set_ps is cheap and
     * idempotent, so just always call it. */
    s_boosted = true;
    set_ps(WIFI_PS_NONE);
    /* Restart rather than start: a burst of scans should hold the radio awake
     * across the whole burst, not expire in the middle of it. */
    esp_timer_stop(s_boost_timer);
    esp_timer_start_once(s_boost_timer,
                         (uint64_t)CONFIG_NETLINK_BOOST_MS * 1000);
#endif
}

/* ------------------------------------------------------------------ */
/* diagnosis                                                           */

/*
 * Is the chosen AP worth knocking on again, or should we go and look around?
 *
 * The two failure modes cost wildly different amounts. A rejection -- the AP
 * answered and said no -- comes back in about 10 ms, and here it is the
 * expected first response from a band-steering AP, so re-knocking is nearly
 * free and nearly always works. An absent AP instead burns the driver's full
 * ~4.8 s probe timeout per attempt, so four re-knocks cost twenty seconds to
 * learn something the first attempt already established.
 *
 * Reason zero is the first attempt of a round, which has not failed yet.
 */
static bool worth_reknocking(uint8_t reason)
{
    switch (reason) {
    case 0:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_ASSOC_NOT_AUTHED:
    case WIFI_REASON_CONNECTION_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        return true;
    default:
        return false;
    }
}

static void bump_backoff(void)
{
    s_fails++;
    s_backoff_ms *= 2;
    if (s_backoff_ms > CONFIG_NETLINK_MAX_BACKOFF_MS) {
        s_backoff_ms = CONFIG_NETLINK_MAX_BACKOFF_MS;
    }
}

/* Translate the reasons that mean something other than "try again". Without
 * this a 5 GHz SSID, a wrong password and a router reboot all produce the
 * same anonymous reconnect loop. */
static const char *reason_hint(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        /* Pinned to one BSSID, this says nothing about the SSID as a whole --
         * only that the specific AP did not answer. Saying "SSID not visible"
         * here would send someone off checking the network. */
        return s_have_target
            ? "that AP did not answer -- moved, off, or a stale cache"
            : "SSID not visible -- out of range, or 5 GHz only "
              "(this radio is 2.4 GHz)";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        /* One rejection is the AP declining a client it would rather see on
         * another band, and the next knock gets in. Only a run of them means
         * the credentials are actually wrong -- saying "wrong PSK" on the
         * first would send someone off re-checking a password that is fine. */
        return s_quick_retries <= 1
            ? "declined once (band steering does this); knocking again"
            : "auth keeps failing -- check the PSK";
    case WIFI_REASON_BEACON_TIMEOUT:
        return "lost the AP -- too far, or it went away";
    default:
        return NULL;
    }
}

/* ------------------------------------------------------------------ */
/* AP selection                                                        */

/*
 * Scan and return the strongest BSSID advertising our SSID.
 *
 * The driver has scan_method/sort_method settings that claim to do exactly
 * this, and on this network they pick the strongest AP only about half the
 * time -- measured over repeated boots, with BLE both running and stopped, so
 * it is not a coexistence artefact. Doing the scan here costs a couple of
 * seconds per join and makes the choice deterministic and, more importantly,
 * visible: every candidate is logged, so a bad association is diagnosable
 * afterwards instead of being a mystery.
 *
 * Returns false if the SSID was not seen at all.
 */
static bool pick_best_ap(wifi_ap_record_t *best)
{
    wifi_scan_config_t sc = {
        .ssid = (uint8_t *)devcfg()->wifi_ssid,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        /* Beacons come every ~100 ms. Dwelling for less than that risks
         * missing an AP entirely, which is how a "strongest AP" search
         * silently returns the second best. */
        .scan_time = { .active = { .min = 120, .max = 300 } },
    };

    esp_err_t err = esp_wifi_scan_start(&sc, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
        return false;
    }

    uint16_t n = SCAN_MAX_AP;
    static wifi_ap_record_t recs[SCAN_MAX_AP];
    if (esp_wifi_scan_get_ap_records(&n, recs) != ESP_OK || n == 0) {
        ESP_LOGW(TAG, "scan found no APs");
        /* That call frees the driver's list on success only; on any error it
         * stays allocated until the next successful scan. */
        esp_wifi_clear_ap_list();
        return false;
    }

    int found = -1;
    for (uint16_t i = 0; i < n; i++) {
        if (strcmp((const char *)recs[i].ssid, devcfg()->wifi_ssid) != 0) {
            continue;
        }
        ESP_LOGI(TAG, "  candidate %02x:%02x:%02x:%02x:%02x:%02x "
                      "ch=%2u rssi=%d",
                 recs[i].bssid[0], recs[i].bssid[1], recs[i].bssid[2],
                 recs[i].bssid[3], recs[i].bssid[4], recs[i].bssid[5],
                 recs[i].primary, recs[i].rssi);
        if (found < 0 || recs[i].rssi > recs[found].rssi) {
            found = i;
        }
    }

    if (found < 0) {
        return false;
    }
    *best = recs[found];
    return true;
}

/*
 * Credentials are installed once at startup, not here.
 *
 * Setting the password and connecting in the same breath loses the first
 * attempt to a 10 ms auth failure (reason 202, auth -> init) every single
 * boot, then costs a full backoff-and-rescan to recover: 21 s to reach an IP
 * instead of 9. Applying the PSK is what re-derives the authmode threshold,
 * and the driver is evidently not ready to authenticate the instant that
 * lands. This function therefore only ever amends the BSSID and channel.
 */
static void connect_to(const wifi_ap_record_t *ap)
{
    /* Not ESP_ERROR_CHECK: this runs on every join attempt, and rebooting the
     * device because a config read hiccuped is strictly worse than retrying.
     * The join loop already handles a failed attempt. */
    wifi_config_t cfg;
    esp_err_t err = esp_wifi_get_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "get_config: %s; retrying", esp_err_to_name(err));
        return;
    }

    /* Pinning the BSSID is what makes the choice above stick. It also skips
     * the driver's own scan, so the join is a single-channel probe rather
     * than another full sweep. */
    cfg.sta.bssid_set = true;
    memcpy(cfg.sta.bssid, ap->bssid, sizeof(cfg.sta.bssid));
    cfg.sta.channel = ap->primary;

    err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set_config: %s; retrying", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "joining %02x:%02x:%02x:%02x:%02x:%02x ch=%u rssi=%d",
             ap->bssid[0], ap->bssid[1], ap->bssid[2],
             ap->bssid[3], ap->bssid[4], ap->bssid[5],
             ap->primary, ap->rssi);

    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "connect: %s", esp_err_to_name(err));
    }
}

/* ------------------------------------------------------------------ */
/* join / roam task                                                    */

/*
 * Everything that blocks lives here. Scanning blocks for seconds, and the
 * WiFi event handler runs on the shared system event loop -- scanning from
 * inside it would stall every other event source in the firmware.
 */
static void join_task(void *arg)
{
    (void)arg;

    for (;;) {
        uint32_t note = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (note == 2) {
            /* Roam check: only worth a scan if the link is actually up and we
             * have not just done one. */
            int64_t now = esp_timer_get_time();
            if (!s_up || now - s_last_roam_scan_us < ROAM_SCAN_MIN_INTERVAL_US) {
                continue;
            }
            s_last_roam_scan_us = now;

            wifi_ap_record_t cur;
            if (esp_wifi_sta_get_ap_info(&cur) != ESP_OK) {
                continue;
            }
            ESP_LOGI(TAG, "rssi low (%d), looking for something better", cur.rssi);

            wifi_ap_record_t best;
            if (!pick_best_ap(&best)) {
                continue;
            }
            if (memcmp(best.bssid, cur.bssid, 6) == 0 ||
                best.rssi < cur.rssi + ROAM_MARGIN_DB) {
                ESP_LOGI(TAG, "staying put (best alternative %d dBm)", best.rssi);
                continue;
            }

            /* No fast transition here: this is a disconnect and a fresh
             * association, so it costs a DHCP round trip and a second or two
             * of downtime. Acceptable against losing the link entirely, and
             * the reason the margin above is generous. */
            ESP_LOGI(TAG, "roaming %d -> %d dBm", cur.rssi, best.rssi);
            s_roams++;
            esp_wifi_disconnect();
            continue;
        }

        /* Join. Re-knock on the AP we already chose before spending another
         * scan on the question. */
        if (s_have_target && s_quick_retries < QUICK_RETRY_MAX &&
            worth_reknocking(s_last_reason)) {
            if (s_quick_retries > 0) {
                vTaskDelay(pdMS_TO_TICKS(QUICK_RETRY_MS));
            }
            s_quick_retries++;
            connect_to(&s_target);
            continue;
        }

        if (s_have_target) {
            /* Either the re-knocks ran out or the AP is simply not there.
             * Forget it and look around again. */
            ESP_LOGW(TAG, "chosen AP unreachable after %" PRIu32
                          " attempt(s), rescanning", s_quick_retries);
            s_have_target = false;
            bump_backoff();
        }

        if (s_backoff_ms > 1000) {
            ESP_LOGI(TAG, "waiting %" PRIu32 " ms before retry", s_backoff_ms);
            vTaskDelay(pdMS_TO_TICKS(s_backoff_ms));
        }

        wifi_ap_record_t best;
        if (pick_best_ap(&best)) {
            s_target = best;
            s_have_target = true;
            s_quick_retries = 0;
            s_last_reason = 0;
            connect_to(&best);
        } else {
            s_have_target = false;
            ESP_LOGW(TAG, "\"%s\" not found in scan", devcfg()->wifi_ssid);
            /* Nothing to connect to, so no DISCONNECTED event will arrive to
             * drive the next attempt. Re-arm from here instead. */
            bump_backoff();
            xTaskNotify(s_join_task, 1, eSetValueWithOverwrite);
        }
    }
}

/* ------------------------------------------------------------------ */
/* events                                                              */

static void on_wifi_event(void *arg, esp_event_base_t base,
                          int32_t id, void *data)
{
    (void)arg; (void)base;

    switch (id) {
    case WIFI_EVENT_STA_START:
        /* Deliberately does not connect. The join task picks the AP first,
         * and esp_wifi_set_scan_parameters() is only legal after start --
         * auto-connecting here would race the first join against the very
         * settings meant to govern it. */
        break;

    case WIFI_EVENT_STA_CONNECTED: {
        const wifi_event_sta_connected_t *e = data;
        ESP_LOGI(TAG, "associated on channel %u", e->channel);
        break;
    }

    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *e = data;
        if (s_up) {
            s_up = false;
            s_drops++;
            s_have_target = false;
        } else {
            /* Counted apart from drops on purpose: a link that keeps dropping
             * and a link that never came up are different faults, and lumping
             * them together hides which one is happening. */
            /* Backoff is grown by the join task, once per exhausted round.
             * Growing it here instead counted each expected re-knock as a
             * failure and had the delay at 16 s before the first rescan. */
        }
        s_last_reason = e->reason;
        const char *hint = reason_hint(e->reason);
        if (hint) {
            ESP_LOGW(TAG, "disconnected: reason %u (%s)", e->reason, hint);
        } else {
            ESP_LOGW(TAG, "disconnected: reason %u", e->reason);
        }
        xTaskNotify(s_join_task, 1, eSetValueWithOverwrite);
        break;
    }

    case WIFI_EVENT_STA_BSS_RSSI_LOW:
        xTaskNotify(s_join_task, 2, eSetValueWithOverwrite);
        break;

    default:
        break;
    }
}

static void on_got_ip(void *arg, esp_event_base_t base,
                      int32_t id, void *data)
{
    (void)arg; (void)base; (void)id;
    const ip_event_got_ip_t *e = data;

    s_up = true;
    s_backoff_ms = 1000;
    s_quick_retries = 0;

    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        save_ap(ap.bssid, ap.primary);
    }

    /* Re-arm on every join: the threshold is against the current AP, and it
     * is one-shot -- the driver disables it after firing. */
    esp_wifi_set_rssi_threshold(CONFIG_NETLINK_ROAM_RSSI);

    ESP_LOGI(TAG, "up: " IPSTR " (drops %" PRIu32 ", roams %" PRIu32 ")",
             IP2STR(&e->ip_info.ip), s_drops, s_roams);
}

/* ------------------------------------------------------------------ */

void netlink_start(void)
{
    const bool have_ssid = strlen(devcfg()->wifi_ssid) > 0;

    ESP_ERROR_CHECK(esp_netif_init());
    /* Tolerant, so whether netlink or uplink starts first stops mattering.
     * ESP_ERROR_CHECK here aborted the device when the loop already existed,
     * which made the call order in app_main() silently load-bearing. */
    esp_err_t lerr = esp_event_loop_create_default();
    if (lerr != ESP_OK && lerr != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(lerr);
    }
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    {
        /* The name the router lists: the same id the MQTT topics use, so a
         * device is one name everywhere instead of "espressif". Must be set
         * before the station connects, since DHCP sends it once. */
        uint8_t mac[6];
        char host[24];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(host, sizeof(host), "scanbridge-%02x%02x%02x",
                 mac[3], mac[4], mac[5]);
        if (sta != NULL) {
            esp_netif_set_hostname(sta, host);
        }
    }

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, on_got_ip, NULL, NULL));

    const esp_timer_create_args_t targs = {
        .callback = boost_expired, .name = "netlink_boost",
    };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_boost_timer));

    /* Credentials live in NVS by default, which means a stale SSID from an
     * earlier flash can outlive the one just compiled in. Keeping the config
     * in RAM makes the build the single source of truth -- and this has to be
     * set before set_config(), not after, or the write has already happened. */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    /* Credentials go in before the radio starts, so the authmode threshold is
     * settled long before the first authentication attempt. connect_to() then
     * only amends BSSID and channel. */
    wifi_config_t cfg = { 0 };
    strlcpy((char *)cfg.sta.ssid, devcfg()->wifi_ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, devcfg()->wifi_pass,
            sizeof(cfg.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));

    ESP_ERROR_CHECK(esp_wifi_start());

#if SOC_WIFI_SUPPORT_5G
    /*
     * Name the band instead of inheriting a default.
     *
     * Everything above was written on an ESP32-S3, whose radio has exactly one
     * band, so nothing here ever had to say which. On the dual-band C5 that
     * silence becomes whatever the driver happens to default to -- and a
     * station scanning only 2.4 GHz cannot see a 5 GHz-only SSID at all. It
     * does not fail to join it. It never finds it, which reports as
     * "wifi=down fails=0": indistinguishable from an AP that is switched off,
     * and the reason this took a while to spot.
     *
     * AUTO rather than 5G_ONLY, even for a 5 GHz SSID. The AP steers clients
     * between bands -- that is what the re-knock above exists to absorb -- and
     * a station pinned to one band turns an ordinary steer into a disconnect.
     */
    esp_err_t berr = esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
    if (berr != ESP_OK) {
        ESP_LOGW(TAG, "band mode AUTO rejected (%s): 5 GHz APs will be "
                      "invisible, not merely unreachable", esp_err_to_name(berr));
    } else {
        ESP_LOGI(TAG, "band mode: 2.4 GHz + 5 GHz");
    }
#endif

#if CONFIG_NETLINK_PS_NONE
    ESP_LOGW(TAG, "power save off: lowest latency, highest current");
    set_ps(WIFI_PS_NONE);
#else
    /* Modem sleep at rest is the whole battery story: the radio is otherwise
     * receiving continuously. netlink_boost() lifts it for the seconds around a
     * scan, which is when latency is actually being watched. */
    set_ps(WIFI_PS_MIN_MODEM);
#endif

    if (!have_ssid) {
        /* The radio is up so the setup page can use it, but there is nothing
         * to join. s_enabled stays false: "wifi=off" is the truth. */
        ESP_LOGW(TAG, "no SSID configured: use the setup page "
                      "(see README, 'Setup page')");
        return;
    }

    s_enabled = true;

    /* Seed the target from the last successful join, so the common case skips
     * the scan entirely. rssi is left at 0 -- it is only used for logging on
     * this path, and the real value arrives with the association. */
    if (load_ap(&s_target)) {
        s_have_target = true;
        ESP_LOGI(TAG, "remembered %02x:%02x:%02x:%02x:%02x:%02x ch=%u",
                 s_target.bssid[0], s_target.bssid[1], s_target.bssid[2],
                 s_target.bssid[3], s_target.bssid[4], s_target.bssid[5],
                 s_target.primary);
    }

    xTaskCreate(join_task, "wifi_join", 4096, NULL, 5, &s_join_task);
    xTaskNotify(s_join_task, 1, eSetValueWithOverwrite);
}


void netlink_counters(uint32_t *drops, uint32_t *roams)
{
    *drops = s_drops;
    *roams = s_roams;
}

bool netlink_is_up(void)
{
    return s_enabled && s_up;
}

void netlink_status(char *out, size_t len)
{
    if (!s_enabled) {
        snprintf(out, len, "wifi=off");
        return;
    }
    if (!s_up) {
        snprintf(out, len, "wifi=down fails=%" PRIu32 " drops=%" PRIu32,
                 s_fails, s_drops);
        return;
    }

    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(out, len, "wifi=up rssi=%d ch=%u drops=%" PRIu32
                           " roams=%" PRIu32 "%s",
                 ap.rssi, ap.primary, s_drops, s_roams,
                 s_boosted ? " boost" : "");
    } else {
        snprintf(out, len, "wifi=up drops=%" PRIu32, s_drops);
    }
}
