/*
 * WiFi lifecycle and orchestration. See net_svc.h and docs/networking.md.
 *
 * Everything here runs on core 0. The connection is attempted in the background and retried
 * indefinitely with backoff, so nothing the caller does ever blocks on the radio.
 */

#include "net_svc.h"
#include "net_svc_priv.h"

#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "mdns.h"
#include "nvs.h"

static const char *TAG = "net_svc";

#define NVS_NAMESPACE "net_svc"
#define KEY_SSID      "ssid"
#define KEY_PASS      "pass"

#define AP_SSID_PREFIX "ai-gauge-setup"
#define AP_CHANNEL     1
#define AP_MAX_CONN    4

#define RETRY_MIN_MS 2000
#define RETRY_MAX_MS 30000

static struct {
    bool started;
    bool netif_ready;
    /* Steps of net_svc_start() already done, so a start that failed part-way can be retried. */
    bool wifi_inited;
    bool wifi_handler;
    bool ip_handler;
    bool configured; /* storage mode and hostname */

    esp_netif_t *sta_netif;
    esp_netif_t *ap_netif;

    /*
     * Written by the WiFi event task and the callers of start/stop, read by the UI and HTTP tasks.
     * The strings would tear without the lock: a copy taken mid-snprintf can hold no terminator.
     */
    portMUX_TYPE     status_lock;
    net_svc_status_t status;
    net_svc_callbacks_t cb;

    esp_timer_handle_t retry_timer;
    uint32_t           retry_delay_ms;

    /* Credentials awaiting proof that they work, so a typo cannot overwrite a good one. */
    char pending_ssid[NET_SVC_SSID_LEN];
    char pending_pass[NET_SVC_PASS_LEN];
    bool have_pending;
} s = {
    .status_lock = portMUX_INITIALIZER_UNLOCKED,
};

#define STATUS_LOCK()   taskENTER_CRITICAL(&s.status_lock)
#define STATUS_UNLOCK() taskEXIT_CRITICAL(&s.status_lock)

const char *net_svc_state_str(net_svc_state_t state)
{
    switch (state) {
    case NET_SVC_DISABLED:   return "off";
    case NET_SVC_CONNECTING: return "connecting";
    case NET_SVC_CONNECTED:  return "connected";
    case NET_SVC_AP_MODE:    return "setup mode";
    case NET_SVC_FAILED:     return "failed";
    default:                 return "unknown";
    }
}

void net_svc_get_status(net_svc_status_t *out)
{
    if (out != NULL) {
        STATUS_LOCK();
        *out = s.status;
        STATUS_UNLOCK();
    }
}

const net_svc_callbacks_t *net_svc_get_callbacks(void)
{
    return &s.cb;
}

/* ------------------------------------------------------------------ credentials ---- */

static bool load_credentials(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }

    size_t len = ssid_len;
    bool   ok  = (nvs_get_str(h, KEY_SSID, ssid, &len) == ESP_OK) && ssid[0] != '\0';

    if (ok) {
        len = pass_len;
        if (nvs_get_str(h, KEY_PASS, pass, &len) != ESP_OK) {
            pass[0] = '\0'; /* open network */
        }
    }

    nvs_close(h);
    return ok;
}

static esp_err_t store_credentials(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs_open");

    esp_err_t err = nvs_set_str(h, KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, KEY_PASS, pass ? pass : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }

    nvs_close(h);
    return err;
}

bool net_svc_has_credentials(void)
{
    char ssid[NET_SVC_SSID_LEN] = {0};
    char pass[NET_SVC_PASS_LEN] = {0};
    return load_credentials(ssid, sizeof(ssid), pass, sizeof(pass));
}

static esp_err_t start_ap_mode(void);

esp_err_t net_svc_forget_credentials(void)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h), TAG, "nvs_open");
    nvs_erase_key(h, KEY_SSID);
    nvs_erase_key(h, KEY_PASS);
    esp_err_t err = nvs_commit(h);
    nvs_close(h);

    ESP_LOGI(TAG, "credentials cleared");
    if (err != ESP_OK || !s.started) {
        return err;
    }

    /*
     * Drop the live connection as well, or the device would stay on the old network until the
     * next reboot. Same stop-and-restart as net_svc_set_credentials().
     */
    s.have_pending   = false;
    s.retry_delay_ms = 0;
    esp_timer_stop(s.retry_timer);
    esp_wifi_disconnect();
    esp_wifi_stop();
    return start_ap_mode();
}

/* ------------------------------------------------------------------ connection ----- */

static void retry_timer_cb(void *arg)
{
    (void)arg;
    if (s.status.state == NET_SVC_AP_MODE) {
        return; /* armed just before a reset put the radio into setup mode */
    }
    ESP_LOGI(TAG, "retrying connection");
    esp_wifi_connect();
}

static void schedule_retry(void)
{
    /* Exponential backoff so a missing network does not hammer the radio forever. */
    if (s.retry_delay_ms == 0) {
        s.retry_delay_ms = RETRY_MIN_MS;
    } else {
        s.retry_delay_ms *= 2;
        if (s.retry_delay_ms > RETRY_MAX_MS) {
            s.retry_delay_ms = RETRY_MAX_MS;
        }
    }

    esp_timer_stop(s.retry_timer);
    esp_timer_start_once(s.retry_timer, (uint64_t)s.retry_delay_ms * 1000);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            STATUS_LOCK();
            s.status.state = NET_SVC_CONNECTING;
            STATUS_UNLOCK();
            esp_wifi_connect();
            break;

        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *d = data;

            /* The disconnect a network reset causes arrives after setup mode is already up. */
            if (s.status.state == NET_SVC_AP_MODE) {
                break;
            }

            ESP_LOGW(TAG, "disconnected from '%s' (reason %d)", s.status.ssid, d->reason);

            STATUS_LOCK();
            s.status.ip[0] = '\0';
            s.status.rssi  = 0;
            STATUS_UNLOCK();

            /*
             * Credentials only prove themselves by reaching a connection. If a set of
             * pending credentials fails, fall back to provisioning rather than silently
             * retrying something that does not work.
             */
            if (s.have_pending) {
                ESP_LOGW(TAG, "new credentials for '%s' did not connect", s.pending_ssid);
                s.have_pending = false;
                start_ap_mode();
                break;
            }

            STATUS_LOCK();
            s.status.state = NET_SVC_CONNECTING;
            STATUS_UNLOCK();
            schedule_retry();
            break;
        }

        case WIFI_EVENT_AP_STACONNECTED:
            ESP_LOGI(TAG, "a device joined the setup network");
            break;

        default:
            break;
        }
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = data;

        wifi_ap_record_t ap;
        bool             have_ap = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);

        STATUS_LOCK();
        snprintf(s.status.ip, sizeof(s.status.ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s.status.state = NET_SVC_CONNECTED;
        if (have_ap) {
            s.status.rssi = ap.rssi;
            snprintf(s.status.ssid, sizeof(s.status.ssid), "%s", (const char *)ap.ssid);
        }
        STATUS_UNLOCK();
        s.retry_delay_ms = 0;

        ESP_LOGI(TAG, "connected to '%s' as %s", s.status.ssid, s.status.ip);

        /* Now that they demonstrably work, keep them. */
        if (s.have_pending) {
            store_credentials(s.pending_ssid, s.pending_pass);
            s.have_pending = false;
            ESP_LOGI(TAG, "credentials saved");
        }
    }
}

static void set_hostname(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);

    /*
     * The MAC suffix keeps two gauges on one network from colliding. Documented in
     * docs/networking.md so the name is predictable rather than a surprise.
     */
    STATUS_LOCK();
    snprintf(s.status.hostname, sizeof(s.status.hostname), "ai-gauge-%02x%02x", mac[4], mac[5]);
    STATUS_UNLOCK();
}

static void start_mdns(void)
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS unavailable; reach the device by IP instead");
        return;
    }

    mdns_hostname_set(s.status.hostname);
    mdns_instance_name_set("AI-Gauge");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);

    ESP_LOGI(TAG, "mDNS: %s.local", s.status.hostname);
}

static esp_err_t start_ap_mode(void)
{
    wifi_config_t ap = {0};
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "%s", AP_SSID_PREFIX);
    ap.ap.ssid_len       = strlen(AP_SSID_PREFIX);
    ap.ap.channel        = AP_CHANNEL;
    ap.ap.max_connection = AP_MAX_CONN;
    /*
     * Open network. Provisioning has to be reachable by someone who has no credentials yet,
     * and the alternative is a shared default password that is no better. It is only up
     * while the device is unprovisioned -- see the security note in docs/networking.md.
     */
    ap.ap.authmode = WIFI_AUTH_OPEN;

    esp_wifi_set_mode(WIFI_MODE_AP);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "setup network");

    STATUS_LOCK();
    s.status.state = NET_SVC_AP_MODE;
    snprintf(s.status.ssid, sizeof(s.status.ssid), "%s", AP_SSID_PREFIX);
    snprintf(s.status.ip, sizeof(s.status.ip), "192.168.4.1");
    STATUS_UNLOCK();

    ESP_LOGW(TAG, "no working credentials: setup network '%s' is up at %s",
             AP_SSID_PREFIX, s.status.ip);
    return ESP_OK;
}

static esp_err_t start_sta_mode(const char *ssid, const char *pass)
{
    wifi_config_t sta = {0};
    /* Both fields may be filled completely, with no terminator: a 32-byte SSID, a 64-digit raw key. */
    memcpy(sta.sta.ssid, ssid, strnlen(ssid, sizeof(sta.sta.ssid)));
    if (pass != NULL) {
        memcpy(sta.sta.password, pass, strnlen(pass, sizeof(sta.sta.password)));
    }

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set_mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &sta), TAG, "set_config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi_start");

    STATUS_LOCK();
    snprintf(s.status.ssid, sizeof(s.status.ssid), "%s", ssid);
    s.status.state = NET_SVC_CONNECTING;
    STATUS_UNLOCK();

    ESP_LOGI(TAG, "connecting to '%s'", ssid);
    return ESP_OK;
}

esp_err_t net_svc_set_credentials(const char *ssid, const char *password)
{
    ESP_RETURN_ON_FALSE(ssid && ssid[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty ssid");

    /*
     * Leave the old network first. Its disconnect event must not find the new credentials pending, or
     * the handler takes it for their failure, drops them and brings the setup network up. It arms the
     * retry instead, hence the timer is stopped after.
     */
    s.have_pending = false;
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_timer_stop(s.retry_timer);

    snprintf(s.pending_ssid, sizeof(s.pending_ssid), "%s", ssid);
    snprintf(s.pending_pass, sizeof(s.pending_pass), "%s", password ? password : "");
    s.have_pending   = true;
    s.retry_delay_ms = 0;

    return start_sta_mode(s.pending_ssid, s.pending_pass);
}

/* --------------------------------------------------------------------- lifecycle --- */

/* Records why the last start failed, for the Network page, and logs the memory it had. */
static esp_err_t start_failed(esp_err_t err, const char *step)
{
    ESP_LOGE(TAG, "start failed at %s: %s (internal free %u B, largest DMA block %u B)", step,
             esp_err_to_name(err), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    STATUS_LOCK();
    s.status.start_err = err;
    STATUS_UNLOCK();
    return err;
}

#define START_STEP(x, step)                    \
    do {                                       \
        esp_err_t err_ = (x);                  \
        if (err_ != ESP_OK) {                  \
            return start_failed(err_, (step)); \
        }                                      \
    } while (0)

/*
 * Every step is skipped once done, so after a failure (most likely esp_wifi_init() or
 * esp_wifi_start() short of internal DMA memory) the caller can simply call this again.
 * esp_wifi_init() releases what it took when it fails.
 */
esp_err_t net_svc_start(const net_svc_callbacks_t *callbacks)
{
    ESP_RETURN_ON_FALSE(!s.started, ESP_ERR_INVALID_STATE, TAG, "already started");

    if (callbacks != NULL) {
        s.cb = *callbacks;
    }

    if (!s.netif_ready) {
        START_STEP(esp_netif_init(), "netif_init");

        esp_err_t err = esp_event_loop_create_default();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            return start_failed(err, "event_loop");
        }

        s.sta_netif = esp_netif_create_default_wifi_sta();
        s.ap_netif  = esp_netif_create_default_wifi_ap();
        s.netif_ready = true;
    }

    /*
     * Start the HTTP server before WiFi. Its task stack needs one contiguous ~6KB block of
     * internal memory, and WiFi initialisation fragments internal RAM badly. Started after
     * WiFi, with the audio buffers also claimed, httpd_start() failed outright and left the
     * device with no API and no way to update it over the network. The server listens on
     * all interfaces, so it simply starts answering once the network comes up. A no-op on a
     * retry once it runs.
     */
    if (net_svc_http_start() != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server failed to start; config upload and OTA are unavailable");
    }

    if (!s.wifi_inited) {
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        START_STEP(esp_wifi_init(&cfg), "wifi_init");
        s.wifi_inited = true;
    }

    /* The handlers stay registered across net_svc_stop(), so they are registered once only. */
    if (!s.wifi_handler) {
        START_STEP(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                       wifi_event_handler, NULL, NULL),
                   "wifi events");
        s.wifi_handler = true;
    }
    if (!s.ip_handler) {
        START_STEP(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                       wifi_event_handler, NULL, NULL),
                   "ip events");
        s.ip_handler = true;
    }

    if (!s.configured) {
        /* Credentials in NVS survive a reflash, so the radio never needs flash write access. */
        START_STEP(esp_wifi_set_storage(WIFI_STORAGE_RAM), "wifi_set_storage");

        set_hostname();
        if (s.sta_netif != NULL) {
            esp_netif_set_hostname(s.sta_netif, s.status.hostname);
        }
        s.configured = true;
    }

    if (s.retry_timer == NULL) {
        const esp_timer_create_args_t timer_args = {
            .callback = retry_timer_cb,
            .name     = "net_retry",
        };
        START_STEP(esp_timer_create(&timer_args, &s.retry_timer), "retry timer");
    }

    char ssid[NET_SVC_SSID_LEN] = {0};
    char pass[NET_SVC_PASS_LEN] = {0};

    if (load_credentials(ssid, sizeof(ssid), pass, sizeof(pass))) {
        START_STEP(start_sta_mode(ssid, pass), "sta mode");
    } else {
        START_STEP(start_ap_mode(), "ap mode");
    }

    start_mdns();
    net_svc_telemetry_start();
    net_svc_update_start();

    s.started = true;
    STATUS_LOCK();
    s.status.start_err = ESP_OK;
    STATUS_UNLOCK();
    ESP_LOGI(TAG, "started (%s)", net_svc_state_str(s.status.state));
    return ESP_OK;
}

esp_err_t net_svc_stop(void)
{
    if (!s.started) {
        return ESP_OK;
    }

    net_svc_telemetry_stop();
    net_svc_http_stop();
    mdns_free();

    if (s.retry_timer != NULL) {
        esp_timer_stop(s.retry_timer);
        esp_timer_delete(s.retry_timer);
        s.retry_timer = NULL;
    }

    esp_wifi_stop();
    esp_wifi_deinit();
    s.wifi_inited = false;
    s.configured  = false; /* esp_wifi_set_storage() needs a fresh esp_wifi_init() */

    s.started = false;
    STATUS_LOCK();
    s.status.state = NET_SVC_DISABLED;
    s.status.ip[0] = '\0';
    STATUS_UNLOCK();

    ESP_LOGI(TAG, "stopped");
    return ESP_OK;
}
