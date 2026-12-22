/*
 * HTTP API and the provisioning / management page. See docs/networking.md.
 *
 * Handlers run on the HTTP server task (core 0). They must never touch LVGL directly --
 * changes are reported through the callbacks in net_svc.h and applied by the owner.
 */

#include "net_svc.h"
#include "net_svc_priv.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_timer.h"

#include "gauge_store.h"
#include "net_svc_editor_files.h"
#include "sensor_hub.h"

static const char *TAG = "net_svc_http";

/* Bounds the per-request buffer. Comfortably above the schema's needs. */
#define MAX_BODY_BYTES GAUGE_STORE_MAX_FILE_BYTES
#define XML_SUFFIX     ".xml"
#define ORIGIN_LEN     64
#define OTA_CHUNK      4096

static httpd_handle_t s_server;

/* Set by the app, read by the HTTP task. */
static char         s_active_gauge[GAUGE_CONFIG_MAX_ID_LEN];
static portMUX_TYPE s_active_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_panel_level = -1;

void net_svc_set_panel_level(int percent)
{
    s_panel_level = percent;
}

void net_svc_set_active_gauge(const char *id)
{
    taskENTER_CRITICAL(&s_active_lock);
    strlcpy(s_active_gauge, (id != NULL) ? id : "", sizeof(s_active_gauge));
    taskEXIT_CRITICAL(&s_active_lock);
}

/* ---------------------------------------------------------------------- helpers ---- */

/*
 * Copies @p in into @p out escaped for a JSON string, truncating to fit. Control characters, which
 * only a malformed SSID could carry, become '?' rather than \u escapes, so the output is at most
 * twice the input.
 */
static void json_escape(const char *in, char *out, size_t out_len)
{
    size_t o = 0;
    for (; *in != '\0'; in++) {
        bool   quote = (*in == '"' || *in == '\\');
        size_t need  = quote ? 2 : 1;
        if (o + need >= out_len) {
            break;
        }
        if (quote) {
            out[o++] = '\\';
        }
        out[o++] = ((unsigned char)*in < 0x20) ? '?' : *in;
    }
    out[o] = '\0';
}

/* Copies @p in into @p out escaped for HTML text or a quoted attribute, truncating to fit. */
static void html_escape(const char *in, char *out, size_t out_len)
{
    size_t o = 0;
    for (; *in != '\0'; in++) {
        const char *rep = NULL;
        switch (*in) {
        case '&':  rep = "&amp;"; break;
        case '<':  rep = "&lt;"; break;
        case '>':  rep = "&gt;"; break;
        case '"':  rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        default:   break;
        }
        size_t need = (rep != NULL) ? strlen(rep) : 1;
        if (o + need >= out_len) {
            break;
        }
        if (rep != NULL) {
            memcpy(out + o, rep, need);
        } else {
            out[o] = *in;
        }
        o += need;
    }
    out[o] = '\0';
}

static esp_err_t send_json_error(httpd_req_t *req, const char *status, const char *message)
{
    /* Messages can quote a face's own text, e.g. its id, so they are escaped. */
    char escaped[2 * GAUGE_STORE_ERR_LEN];
    json_escape(message, escaped, sizeof(escaped));

    char body[sizeof(escaped) + 16];
    snprintf(body, sizeof(body), "{\"error\":\"%s\"}", escaped);

    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

/* Reads a request body into a NUL-terminated heap buffer. Caller frees. */
static char *read_body(httpd_req_t *req, size_t *out_len)
{
    if (req->content_len == 0 || req->content_len > MAX_BODY_BYTES) {
        return NULL;
    }

    /*
     * PSRAM explicitly. Internal memory is nearly exhausted once WiFi runs, and a body under
     * the 4KB SPIRAM_MALLOC_ALWAYSINTERNAL threshold would otherwise be taken from it.
     */
    char *buf = heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        return NULL;
    }

    size_t received = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, buf + received, req->content_len - received);
        if (n <= 0) {
            free(buf);
            return NULL;
        }
        received += (size_t)n;
    }

    buf[received] = '\0';
    *out_len      = received;
    return buf;
}

/* Extracts the trailing path segment, e.g. "/api/config/boost" -> "boost". */
static const char *last_segment(const char *uri)
{
    const char *slash = strrchr(uri, '/');
    return (slash != NULL) ? slash + 1 : uri;
}

static bool origin_is_loopback(const char *origin)
{
    static const char *const allowed[] = {"http://localhost", "http://127.0.0.1", "http://[::1]"};

    for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++) {
        size_t n = strlen(allowed[i]);
        if (strncmp(origin, allowed[i], n) == 0 && (origin[n] == '\0' || origin[n] == ':')) {
            return true;
        }
    }
    return false;
}

/*
 * CORS for one case only: the face editor running from its local dev server. A loopback origin
 * is echoed back; any other origin gets no CORS headers, so a page on some other site still cannot
 * read replies, or pass the preflight a PUT or DELETE needs to replace faces (ADR 0008). The
 * editor normally needs none of this, because the gauge serves it at /editor/.
 *
 * httpd_resp_set_hdr() keeps the pointer, not a copy, so @p origin must outlive the response:
 * callers pass a buffer on their own stack.
 */
static bool allow_loopback_origin(httpd_req_t *req, char *origin, size_t origin_len)
{
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, origin_len) != ESP_OK ||
        !origin_is_loopback(origin)) {
        return false;
    }
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", origin);
    httpd_resp_set_hdr(req, "Vary", "Origin");
    return true;
}

/*
 * Minimal form-field extraction. The provisioning page posts
 * application/x-www-form-urlencoded, and pulling in a full parser for two fields is not
 * worth the flash.
 */
bool net_svc_form_field(const char *body, const char *name, char *out, size_t out_len)
{
    char key[32];
    int  key_len = snprintf(key, sizeof(key), "%s=", name);

    const char *p = strstr(body, key);
    if (p == NULL) {
        return false;
    }
    /* Only accept a match at the start or right after a separator: "xssid=" is not "ssid=". */
    while (p != body && p[-1] != '&') {
        p = strstr(p + 1, key);
        if (p == NULL) {
            return false;
        }
    }
    p += key_len;

    size_t i = 0;
    while (*p != '\0' && *p != '&' && i + 1 < out_len) {
        if (*p == '+') {
            out[i++] = ' ';
            p++;
        } else if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            /* A malformed escape is kept as literal text rather than decoded to a NUL. */
            char hex[3] = {p[1], p[2], '\0'};
            out[i++]    = (char)strtol(hex, NULL, 16);
            p += 3;
        } else {
            out[i++] = *p++;
        }
    }

    out[i] = '\0';
    return true;
}

/* ------------------------------------------------------------------- endpoints ----- */

static esp_err_t status_get(httpd_req_t *req)
{
    net_svc_status_t net;
    net_svc_get_status(&net);

    const esp_app_desc_t *app = esp_app_get_description();

    char origin[ORIGIN_LEN];
    allow_loopback_origin(req, origin, sizeof(origin));

    char active[GAUGE_CONFIG_MAX_ID_LEN];
    taskENTER_CRITICAL(&s_active_lock);
    memcpy(active, s_active_gauge, sizeof(active));
    taskEXIT_CRITICAL(&s_active_lock);

    /* An SSID is any 32 bytes, quotes included. The editor parses this reply to find the gauge. */
    char ssid[2 * NET_SVC_SSID_LEN];
    json_escape(net.ssid, ssid, sizeof(ssid));

    /*
     * The minimums are what future measurements need without a serial cable: internal RAM is the
     * board's binding constraint, and this handler runs on the HTTP server task, so its own stack
     * high-water mark is the server's (docs/performance.md).
     */
    char body[512];
    snprintf(body, sizeof(body),
             "{\"version\":\"%s\",\"idf\":\"%s\",\"uptime_s\":%lld,"
             "\"wifi\":{\"state\":\"%s\",\"ssid\":\"%s\",\"ip\":\"%s\",\"rssi\":%d,"
             "\"hostname\":\"%s\"},"
             "\"heap\":{\"internal\":%u,\"internal_min\":%u,\"psram\":%u},"
             "\"httpd_stack_min\":%u,"
             "\"active_gauge\":\"%s\","
             "\"panel\":%d,"
             "\"storage_mounted\":%s}",
             app ? app->version : "unknown", app ? app->idf_ver : "unknown",
             esp_timer_get_time() / 1000000,
             net_svc_state_str(net.state), ssid, net.ip, net.rssi, net.hostname,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)uxTaskGetStackHighWaterMark(NULL), active, s_panel_level,
             gauge_store_mounted() ? "true" : "false");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t gauges_get(httpd_req_t *req)
{
    char origin[ORIGIN_LEN];
    allow_loopback_origin(req, origin, sizeof(origin));

    gauge_store_list_t list;
    gauge_store_list(&list);

    /* Sized from the limits, so raising GAUGE_STORE_MAX_GAUGES can never truncate or overflow. */
    char   body[sizeof("{\"gauges\":[],\"max\":}") + 11 +
                GAUGE_STORE_MAX_GAUGES * (GAUGE_CONFIG_MAX_ID_LEN + 2)];
    size_t used = (size_t)snprintf(body, sizeof(body), "{\"gauges\":[");

    for (int i = 0; i < list.count; i++) {
        used += (size_t)snprintf(body + used, sizeof(body) - used, "%s\"%s\"",
                                 (i == 0) ? "" : ",", list.ids[i]);
    }
    snprintf(body + used, sizeof(body) - used, "],\"max\":%d}", GAUGE_STORE_MAX_GAUGES);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

/* The stored file itself, so the editor can load a face back from the gauge. */
static esp_err_t config_get_xml(httpd_req_t *req, const char *id)
{
    char   err[GAUGE_STORE_ERR_LEN] = {0};
    size_t len                      = 0;
    char  *xml                      = gauge_store_read_xml(id, &len, err, sizeof(err));
    if (xml == NULL) {
        return send_json_error(req, "404 Not Found", err[0] ? err : "not found");
    }

    httpd_resp_set_type(req, "application/xml");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t ret = httpd_resp_send(req, xml, (ssize_t)len);
    free(xml);
    return ret;
}

static esp_err_t config_get(httpd_req_t *req)
{
    char origin[ORIGIN_LEN];
    allow_loopback_origin(req, origin, sizeof(origin));

    /* "/api/config/<id>.xml" is the raw file; "/api/config/<id>" the parsed summary. */
    const char  *id         = last_segment(req->uri);
    const size_t id_len     = strlen(id);
    const size_t suffix_len = strlen(XML_SUFFIX);
    if (id_len > suffix_len && strcmp(id + id_len - suffix_len, XML_SUFFIX) == 0) {
        char stem[GAUGE_CONFIG_MAX_ID_LEN];
        if (id_len - suffix_len >= sizeof(stem)) {
            return send_json_error(req, "404 Not Found", "invalid gauge name");
        }
        memcpy(stem, id, id_len - suffix_len);
        stem[id_len - suffix_len] = '\0';
        return config_get_xml(req, stem);
    }

    /* PSRAM, not this task's internal-RAM stack -- see gauge_store.c. */
    gauge_config_t *cfg = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM);
    char            err[GAUGE_STORE_ERR_LEN] = {0};
    if (cfg == NULL) {
        return send_json_error(req, "500 Internal Server Error", "out of memory");
    }

    /*
     * Loading through the parser means this reports the same verdict the gauge would reach,
     * rather than blindly streaming bytes that may not be usable.
     */
    if (gauge_store_load(id, cfg, err, sizeof(err)) != ESP_OK) {
        free(cfg);
        return send_json_error(req, "404 Not Found", err[0] ? err : "not found");
    }

    /* The face's own strings: a single-quoted attribute can carry a '"'. */
    char id_esc[2 * GAUGE_CONFIG_MAX_ID_LEN];
    char channel[2 * sizeof(cfg->source.channel)];
    char unit[2 * GAUGE_CONFIG_MAX_UNIT_LEN];
    json_escape(cfg->id, id_esc, sizeof(id_esc));
    json_escape(cfg->source.channel, channel, sizeof(channel));
    json_escape(cfg->source.unit, unit, sizeof(unit));

    char body[320];
    snprintf(body, sizeof(body),
             "{\"id\":\"%s\",\"channel\":\"%s\",\"unit\":\"%s\","
             "\"min\":%.3f,\"max\":%.3f,\"warnings\":%u}",
             id_esc, channel, unit,
             (double)cfg->source.min, (double)cfg->source.max, cfg->warning_count);
    free(cfg);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t config_put(httpd_req_t *req)
{
    char origin[ORIGIN_LEN];
    allow_loopback_origin(req, origin, sizeof(origin));

    const char *id = last_segment(req->uri);

    size_t len = 0;
    char  *xml = read_body(req, &len);
    if (xml == NULL) {
        return send_json_error(req, "400 Bad Request", "missing or oversized body");
    }

    char      err[GAUGE_STORE_ERR_LEN] = {0};
    esp_err_t save_err = gauge_store_save(id, xml, len, err, sizeof(err));
    free(xml);

    if (save_err != ESP_OK) {
        /* gauge_store_save validates before replacing, so the live config is untouched. */
        ESP_LOGW(TAG, "rejected upload of '%s': %s", id, err);
        return send_json_error(req, "400 Bad Request", err[0] ? err : "rejected");
    }

    const net_svc_callbacks_t *cb = net_svc_get_callbacks();
    if (cb->on_config_changed != NULL) {
        cb->on_config_changed(id, false);
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t config_delete(httpd_req_t *req)
{
    char origin[ORIGIN_LEN];
    allow_loopback_origin(req, origin, sizeof(origin));

    const char *id = last_segment(req->uri);

    if (gauge_store_delete(id) != ESP_OK) {
        return send_json_error(req, "404 Not Found", "not found");
    }

    const net_svc_callbacks_t *cb = net_svc_get_callbacks();
    if (cb->on_config_changed != NULL) {
        cb->on_config_changed(id, true);
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t wifi_post(httpd_req_t *req)
{
    size_t len = 0;
    char  *body = read_body(req, &len);
    if (body == NULL) {
        return send_json_error(req, "400 Bad Request", "missing body");
    }

    char ssid[NET_SVC_SSID_LEN] = {0};
    char pass[NET_SVC_PASS_LEN] = {0};

    bool have_ssid = net_svc_form_field(body, "ssid", ssid, sizeof(ssid));
    net_svc_form_field(body, "password", pass, sizeof(pass));
    free(body);

    if (!have_ssid || ssid[0] == '\0') {
        return send_json_error(req, "400 Bad Request", "ssid is required");
    }

    /*
     * Answer before switching networks. Applying the change tears down the association this
     * response would travel over, so replying afterwards would never reach the client.
     */
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req,
                       "<!doctype html><meta charset=utf-8>"
                       "<style>body{font-family:system-ui;background:#0b0b0d;color:#eee;"
                       "text-align:center;padding:3rem 1rem}</style>"
                       "<h2>Connecting&hellip;</h2>"
                       "<p>The gauge is joining that network. Its settings page will show "
                       "the address once it succeeds.</p>"
                       "<p>If it cannot connect, the setup network will reappear.</p>");

    ESP_LOGI(TAG, "provisioning for '%s'", ssid);
    net_svc_set_credentials(ssid, pass);
    return ESP_OK;
}

/* An app image starts with its header, the first segment's header, then esp_app_desc_t. */
#define OTA_DESC_OFFSET (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t))
#define OTA_HEAD_BYTES  (OTA_DESC_OFFSET + sizeof(esp_app_desc_t))
_Static_assert(OTA_HEAD_BYTES <= OTA_CHUNK, "the image head must fit the first chunk");

/*
 * Refuses an image built from another project. esp_ota_end() only proves an image is well formed,
 * and rollback only catches one that crashes: a valid image for some other board would boot, never
 * confirm itself or never crash, and leave the gauge unrecoverable without a cable.
 */
const esp_app_desc_t *net_svc_ota_image_desc(const uint8_t *head, size_t len, char *why,
                                             size_t why_len)
{
    if (len < OTA_HEAD_BYTES) {
        snprintf(why, why_len, "not a firmware image (too short)");
        return NULL;
    }

    /* Read in place, not copied to this internal-RAM stack: the heap buffer and offset 32 align it. */
    const esp_app_desc_t *desc = (const esp_app_desc_t *)(head + OTA_DESC_OFFSET);
    if (desc->magic_word != ESP_APP_DESC_MAGIC_WORD) {
        snprintf(why, why_len, "not a firmware image (no app description)");
        return NULL;
    }

    const esp_app_desc_t *self = esp_app_get_description();
    if (strncmp(desc->project_name, self->project_name, sizeof(desc->project_name)) != 0) {
        snprintf(why, why_len, "image is for project '%.32s', not '%.32s'", desc->project_name,
                 self->project_name);
        return NULL;
    }
    return desc;
}

/*
 * A receive that tolerates a stall. httpd waits 5 s (recv_wait_timeout) per call; a WiFi hiccup or
 * the sender pausing longer than that should not throw away an upload that is otherwise fine.
 */
#define OTA_RECV_TIMEOUTS 4 /* so ~20 s with nothing arriving ends it */

static int ota_recv(httpd_req_t *req, char *buf, size_t len)
{
    for (int timeouts = 0;; timeouts++) {
        int n = httpd_req_recv(req, buf, len);
        if (n != HTTPD_SOCK_ERR_TIMEOUT || timeouts + 1 >= OTA_RECV_TIMEOUTS) {
            return n;
        }
    }
}

/* Answers a failed push and says so on the screen (through the update status). */
static esp_err_t ota_fail(httpd_req_t *req, const char *status, const char *why)
{
    ESP_LOGE(TAG, "OTA failed: %s", why);
    net_svc_update_push_end(false, why);
    return send_json_error(req, status, why);
}

/*
 * POST /api/ota: the image is the body. It is written as it arrives, so the image never has to fit
 * in memory, and its progress goes into the update status, which the screen shows full-screen (the
 * OBD Display pushes releases to gauges this way; docs/networking.md, "OTA").
 */
static esp_err_t ota_post(httpd_req_t *req)
{
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL) {
        return send_json_error(req, "500 Internal Server Error", "no OTA partition");
    }
    if (req->content_len == 0 || req->content_len > target->size) {
        return send_json_error(req, "400 Bad Request", "image has a bad size");
    }

    ESP_LOGW(TAG, "OTA starting: %u bytes -> %s", (unsigned)req->content_len, target->label);

    /* Exactly at the 4KB internal threshold, so plain malloc() would take internal memory. */
    char *chunk = heap_caps_malloc(OTA_CHUNK, MALLOC_CAP_SPIRAM);
    if (chunk == NULL) {
        return send_json_error(req, "500 Internal Server Error", "out of memory");
    }

    /* The head of the image first: it has to be checked before esp_ota_begin() erases anything. */
    size_t received = 0;
    while (received < OTA_HEAD_BYTES && received < req->content_len) {
        int n = ota_recv(req, chunk + received, OTA_CHUNK - received);
        if (n <= 0) {
            free(chunk);
            return send_json_error(req, "400 Bad Request", "upload interrupted");
        }
        received += (size_t)n;
    }

    char why[96];
    const esp_app_desc_t *desc = net_svc_ota_image_desc((const uint8_t *)chunk, received, why,
                                                        sizeof(why));
    if (desc == NULL) {
        free(chunk);
        ESP_LOGE(TAG, "OTA refused: %s", why);
        return send_json_error(req, "400 Bad Request", why);
    }

    /*
     * From here the screen shows the update. Refused while the gauge is installing from GitHub
     * itself: two writers to the one spare partition would corrupt each other.
     */
    if (!net_svc_update_push_begin(desc->version)) {
        free(chunk);
        ESP_LOGE(TAG, "OTA refused: an update is already under way");
        return send_json_error(req, "409 Conflict", "an update is already under way");
    }
    ESP_LOGW(TAG, "OTA image is %.32s", desc->version);

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, req->content_len, &handle);
    if (err != ESP_OK) {
        free(chunk);
        return ota_fail(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    /* `pending` bytes of `chunk` are received but not yet written; the head starts it off. */
    size_t  pending      = received;
    uint8_t last_percent = 0;
    for (;;) {
        err = esp_ota_write(handle, chunk, pending);
        if (err != ESP_OK) {
            free(chunk);
            esp_ota_abort(handle);
            return ota_fail(req, "400 Bad Request", esp_err_to_name(err));
        }
        uint8_t percent = (uint8_t)((uint64_t)received * 100 / req->content_len);
        if (percent != last_percent) {
            last_percent = percent;
            net_svc_update_push_progress(percent);
        }
        if (received >= req->content_len) {
            break;
        }

        int n = ota_recv(req, chunk, OTA_CHUNK);
        if (n <= 0) {
            free(chunk);
            esp_ota_abort(handle);
            ESP_LOGE(TAG, "OTA aborted: upload ended early at %u bytes", (unsigned)received);
            return ota_fail(req, "400 Bad Request", "upload interrupted");
        }
        pending   = (size_t)n;
        received += (size_t)n;
    }

    free(chunk);
    net_svc_update_push_installing();

    /* Validates the image; a bad one is rejected here, before it can be booted. */
    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA image rejected: %s", esp_err_to_name(err));
        snprintf(why, sizeof(why), "image rejected: %s", esp_err_to_name(err));
        return ota_fail(req, "400 Bad Request", why);
    }

    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        return ota_fail(req, "500 Internal Server Error", esp_err_to_name(err));
    }

    net_svc_update_push_end(true, NULL);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"rebooting\":true}");

    ESP_LOGW(TAG, "OTA complete, restarting into %s", target->label);
    /* Lets the response drain, and the screen draw "Restarting" (it polls every 200 ms). */
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

/* ---------------------------------------------------- image write for GitHub updates ---- */

typedef struct {
    const uint8_t            *image;
    size_t                    len;
    net_svc_ota_progress_cb_t progress;
    char                     *why;
    size_t                    why_len;
    esp_err_t                 result;
    SemaphoreHandle_t         done;
} write_job_t;

/* Runs on the HTTP server task: its stack is internal RAM, which a flash write requires. */
static void write_image_work(void *arg)
{
    write_job_t *job = arg;
    job->result      = ESP_FAIL;

    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL) {
        snprintf(job->why, job->why_len, "no OTA partition");
        xSemaphoreGive(job->done);
        return;
    }
    if (job->len > target->size) {
        snprintf(job->why, job->why_len, "image is larger than the partition");
        xSemaphoreGive(job->done);
        return;
    }

    ESP_LOGW(TAG, "update: writing %u bytes -> %s", (unsigned)job->len, target->label);

    esp_ota_handle_t handle = 0;
    esp_err_t        err    = esp_ota_begin(target, job->len, &handle);
    for (size_t done = 0; err == ESP_OK && done < job->len;) {
        size_t n = job->len - done;
        if (n > OTA_CHUNK) {
            n = OTA_CHUNK;
        }
        err = esp_ota_write(handle, job->image + done, n);
        done += n;
        if (job->progress != NULL) {
            job->progress((uint8_t)(done * 100 / job->len));
        }
    }
    if (err != ESP_OK) {
        if (handle != 0) {
            esp_ota_abort(handle);
        }
    } else {
        /* Validates the image, its hash included, before it can ever be booted. */
        err = esp_ota_end(handle);
        if (err == ESP_OK) {
            err = esp_ota_set_boot_partition(target);
        }
    }

    if (err != ESP_OK) {
        snprintf(job->why, job->why_len, "write failed: %s", esp_err_to_name(err));
    }
    job->result = err;
    xSemaphoreGive(job->done);
}

esp_err_t net_svc_http_write_image(const uint8_t *image, size_t len,
                                   net_svc_ota_progress_cb_t progress, char *why, size_t why_len)
{
    if (s_server == NULL) {
        snprintf(why, why_len, "HTTP server not running");
        return ESP_ERR_INVALID_STATE;
    }

    write_job_t job = {
        .image    = image,
        .len      = len,
        .progress = progress,
        .why      = why,
        .why_len  = why_len,
        .done     = xSemaphoreCreateBinary(),
    };
    if (job.done == NULL) {
        snprintf(why, why_len, "out of memory");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = httpd_queue_work(s_server, write_image_work, &job);
    if (err == ESP_OK) {
        xSemaphoreTake(job.done, portMAX_DELAY);
        err = job.result;
    } else {
        snprintf(why, why_len, "could not queue the write: %s", esp_err_to_name(err));
    }
    vSemaphoreDelete(job.done);
    return err;
}

/* -------------------------------------------------------------- updates and sensors ---- */

static esp_err_t update_get(httpd_req_t *req)
{
    char origin[ORIGIN_LEN];
    allow_loopback_origin(req, origin, sizeof(origin));

    net_svc_update_status_t u;
    net_svc_update_get_status(&u);
    const esp_app_desc_t *app = esp_app_get_description();

    char latest[2 * NET_SVC_UPDATE_VERSION_LEN];
    char target[2 * NET_SVC_UPDATE_VERSION_LEN];
    char message[2 * NET_SVC_UPDATE_MESSAGE_LEN];
    json_escape(u.latest, latest, sizeof(latest));
    json_escape(u.target, target, sizeof(target));
    json_escape(u.message, message, sizeof(message));

    char body[448];
    snprintf(body, sizeof(body),
             "{\"state\":\"%s\",\"running\":\"%s\",\"latest\":\"%s\",\"target\":\"%s\","
             "\"progress\":%u,\"message\":\"%s\",\"repo\":\"%s\"}",
             net_svc_update_state_str(u.state), app ? app->version : "unknown", latest, target,
             (unsigned)u.progress, message, CONFIG_AI_GAUGE_UPDATE_REPO);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

static esp_err_t update_command(httpd_req_t *req, esp_err_t (*command)(void))
{
    esp_err_t err = command();
    if (err != ESP_OK) {
        return send_json_error(req, "409 Conflict",
                               "not now: no connection, nothing to install, or already busy");
    }
    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t update_check_post(httpd_req_t *req)
{
    return update_command(req, net_svc_update_check);
}

static esp_err_t update_install_post(httpd_req_t *req)
{
    return update_command(req, net_svc_update_install);
}

/*
 * The sensor board's raw state, for validating one on the bench without looking at the dial. Same
 * numbers as the settings page's raw view.
 */
/*
 * POST /api/sensors/map-trim, form-encoded "scale=1.987&offset=-2.4": MAP reads scale × MAP +
 * offset (kPa) from here on. The OBD Display sends it after fitting the gauge's MAP to the engine
 * computer's (docs/networking.md, "Trimming MAP"). Only the MAP transfer function and zero change.
 */
static esp_err_t map_trim_post(httpd_req_t *req)
{
    size_t len  = 0;
    char  *body = read_body(req, &len);
    if (body == NULL) {
        return send_json_error(req, "400 Bad Request", "missing body");
    }
    char scale_s[24] = {0};
    char offset_s[24] = {0};
    bool have_scale = net_svc_form_field(body, "scale", scale_s, sizeof(scale_s));
    net_svc_form_field(body, "offset", offset_s, sizeof(offset_s));
    free(body);

    char *end   = NULL;
    float scale = have_scale ? strtof(scale_s, &end) : NAN;
    if (!have_scale || end == scale_s) {
        return send_json_error(req, "400 Bad Request", "scale is required");
    }
    float offset = 0.0f;
    if (offset_s[0] != '\0') {
        offset = strtof(offset_s, &end);
        if (end == offset_s) {
            return send_json_error(req, "400 Bad Request", "offset is not a number");
        }
    }

    char      msg[96];
    esp_err_t err = sensor_hub_trim_map(scale, offset, msg, sizeof(msg));
    if (err == ESP_ERR_INVALID_ARG) {
        return send_json_error(req, "422 Unprocessable Entity", msg);
    }

    sensor_hub_cal_t cal;
    sensor_hub_get_cal(&cal);
    char reply[320];
    snprintf(reply, sizeof(reply),
             "{\"ok\":%s,\"message\":\"%s\",\"map_v_lo\":%.4f,\"map_v_hi\":%.4f,"
             "\"map_p_lo_kpa\":%.2f,\"map_p_hi_kpa\":%.2f,\"map_gauge\":%s,\"zero_kpa\":%.2f}",
             err == ESP_OK ? "true" : "false", msg, (double)cal.map_v_lo, (double)cal.map_v_hi,
             (double)cal.map_p_lo_kpa, (double)cal.map_p_hi_kpa, cal.map_gauge ? "true" : "false",
             (double)cal.zero_kpa);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, reply);
}

/*
 * Every setting the gauge's own settings pages hold, for the OBD Display's gauge page
 * (docs/networking.md, "Settings"). The owner (app_main) builds and applies them.
 */
static esp_err_t settings_get_handler(httpd_req_t *req)
{
    const net_svc_callbacks_t *cb = net_svc_get_callbacks();
    if (cb->settings_get == NULL) {
        return send_json_error(req, "404 Not Found", "settings are not available");
    }
    char origin[ORIGIN_LEN];
    allow_loopback_origin(req, origin, sizeof(origin));

    /* PSRAM: the face list makes it too big for this task's internal-RAM stack. */
    const size_t len  = 3072;
    char        *body = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    if (body == NULL) {
        return send_json_error(req, "500 Internal Server Error", "out of memory");
    }
    size_t n = cb->settings_get(body, len);
    if (n >= len) {
        free(body);
        return send_json_error(req, "500 Internal Server Error", "settings did not fit");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, body, (ssize_t)n);
    free(body);
    return err;
}

static esp_err_t settings_post_handler(httpd_req_t *req)
{
    const net_svc_callbacks_t *cb = net_svc_get_callbacks();
    if (cb->settings_set == NULL) {
        return send_json_error(req, "404 Not Found", "settings are not available");
    }
    size_t len  = 0;
    char  *body = read_body(req, &len);
    if (body == NULL) {
        return send_json_error(req, "400 Bad Request", "missing body");
    }
    char      msg[128] = "";
    esp_err_t err      = cb->settings_set(body, msg, sizeof(msg));
    free(body);
    if (err == ESP_ERR_INVALID_ARG) {
        return send_json_error(req, "422 Unprocessable Entity", msg[0] ? msg : "invalid setting");
    }

    char escaped[2 * sizeof(msg)];
    json_escape(msg, escaped, sizeof(escaped));
    char reply[sizeof(escaped) + 40];
    snprintf(reply, sizeof(reply), "{\"ok\":%s,\"message\":\"%s\"}", err == ESP_OK ? "true" : "false",
             escaped);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, reply);
}

/* Restart, as System's confirmed Restart on the gauge does. Replies first, then restarts. */
static esp_err_t restart_post(httpd_req_t *req)
{
    const net_svc_callbacks_t *cb = net_svc_get_callbacks();
    if (cb->restart == NULL) {
        return send_json_error(req, "404 Not Found", "restart is not available");
    }
    httpd_resp_set_status(req, "202 Accepted");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"message\":\"Restarting\"}");
    vTaskDelay(pdMS_TO_TICKS(300)); /* let the reply leave before the stack goes */
    cb->restart();
    return ESP_OK;
}

static esp_err_t sensors_get(httpd_req_t *req)
{
    char origin[ORIGIN_LEN];
    allow_loopback_origin(req, origin, sizeof(origin));

    /* PSRAM: both the snapshot and the body are too big for this task's internal-RAM stack. */
    const size_t           body_len = 2048;
    char                  *body     = heap_caps_malloc(body_len, MALLOC_CAP_SPIRAM);
    sensor_hub_snapshot_t *snap     = heap_caps_malloc(sizeof(*snap), MALLOC_CAP_SPIRAM);
    if (body == NULL || snap == NULL) {
        free(body);
        free(snap);
        return send_json_error(req, "500 Internal Server Error", "out of memory");
    }
    sensor_hub_get_snapshot(snap);

    static const char *const raw_names[SENSOR_HUB_RAW_COUNT] = {"ain0", "ain1", "ain2", "ain3",
                                                                "tmp1075"};
    static const char *const ch_names[SENSOR_HUB_CH_COUNT] = {
        "boost", "map", "egt", "ignition", "sensor_supply", "cold_junction"};

    int n = snprintf(body, body_len,
                     "{\"state\":\"%s\",\"ads1115\":%s,\"tmp1075\":%s,\"alert\":%s,"
                     "\"i2c_errors\":%" PRIu32 ",\"map_samples\":%" PRIu32 ",\"raw\":{",
                     sensor_hub_state_str(snap->state), snap->ads1115_ok ? "true" : "false",
                     snap->tmp1075_ok ? "true" : "false", snap->alert_ok ? "true" : "false",
                     snap->i2c_errors, snap->samples);
    for (int i = 0; i < SENSOR_HUB_RAW_COUNT && n > 0 && (size_t)n < body_len; i++) {
        const sensor_hub_raw_t *r = &snap->raw[i];
        n += snprintf(body + n, body_len - (size_t)n,
                      "%s\"%s\":{\"code\":%d,\"value\":%.6f,\"rate_hz\":%.1f,\"count\":%" PRIu32 "}",
                      i ? "," : "", raw_names[i], r->code, (double)r->value, (double)r->rate_hz,
                      r->count);
    }
    if (n > 0 && (size_t)n < body_len) {
        n += snprintf(body + n, body_len - (size_t)n, "},\"channels\":{");
    }
    for (int i = 0; i < SENSOR_HUB_CH_COUNT && n > 0 && (size_t)n < body_len; i++) {
        const sensor_hub_reading_t *c = &snap->ch[i];
        n += snprintf(body + n, body_len - (size_t)n, "%s\"%s\":{\"value\":%.3f,\"valid\":%s}",
                      i ? "," : "", ch_names[i], (double)c->value, c->valid ? "true" : "false");
    }
    if (n > 0 && (size_t)n < body_len) {
        n += snprintf(body + n, body_len - (size_t)n,
                      "},\"map_v\":%.3f,\"zero_kpa\":%.1f,\"zero_src\":\"%s\",\"boost_fault\":\"%s\","
                      "\"egt_fault\":\"%s\",\"egt_rejected\":%" PRIu32 ",\"i2c_scan\":[",
                      (double)snap->map_sensor_v, (double)snap->zero_kpa,
                      snap->baro_ref ? "display" : snap->auto_zeroed ? "auto" : "stored",
                      snap->boost_fault ? snap->boost_fault : "",
                      snap->egt_fault ? snap->egt_fault : "", snap->egt_rejected);
    }
    bool first = true;
    for (unsigned a = 0; snap->scanned && a < 128 && n > 0 && (size_t)n < body_len; a++) {
        if (sensor_hub_scan_found(snap, (uint8_t)a)) {
            n += snprintf(body + n, body_len - (size_t)n, "%s\"0x%02x\"", first ? "" : ",", a);
            first = false;
        }
    }
    if (n > 0 && (size_t)n < body_len) {
        snprintf(body + n, body_len - (size_t)n, "]}");
    }
    free(snap);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t ret = httpd_resp_sendstr(req, body);
    free(body);
    return ret;
}

/* ------------------------------------------------------------- remote control ---- */

#if CONFIG_AI_GAUGE_REMOTE_CONTROL

/*
 * The screen as a BMP: RGB565 with BI_BITFIELDS, top-down (negative height). Browsers show it
 * directly and it needs no encoder: a 66-byte header, then the pixels as LVGL rendered them.
 */
static esp_err_t screenshot_get(httpd_req_t *req)
{
    const net_svc_callbacks_t *cb = net_svc_get_callbacks();
    if (cb->screenshot == NULL) {
        return send_json_error(req, "404 Not Found", "screenshots unavailable");
    }

    net_svc_image_t img = {0};
    esp_err_t       err = cb->screenshot(&img);
    if (err != ESP_OK) {
        return send_json_error(req, "503 Service Unavailable", esp_err_to_name(err));
    }

    const uint32_t row   = (uint32_t)img.width * 2;
    const uint32_t pad   = (4 - row % 4) % 4;
    const uint32_t bits  = (row + pad) * img.height;
    const uint32_t off   = 14 + 40 + 12;
    const uint32_t total = off + bits;

    uint8_t h[66] = {'B', 'M'};
#define PUT32(o, v) do { uint32_t v_ = (uint32_t)(v); h[o] = v_; h[o + 1] = v_ >> 8; \
                         h[o + 2] = v_ >> 16; h[o + 3] = v_ >> 24; } while (0)
    PUT32(2, total);
    PUT32(10, off);
    PUT32(14, 40);                           /* BITMAPINFOHEADER */
    PUT32(18, img.width);
    PUT32(22, -(int32_t)img.height);         /* top-down */
    h[26] = 1;                               /* planes */
    h[28] = 16;                              /* bits per pixel */
    PUT32(30, 3);                            /* BI_BITFIELDS */
    PUT32(34, bits);
    PUT32(54, 0xF800);                       /* red mask */
    PUT32(58, 0x07E0);                       /* green */
    PUT32(62, 0x001F);                       /* blue */
#undef PUT32

    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    err = httpd_resp_send_chunk(req, (const char *)h, sizeof(h));

    /* Straight from the PSRAM image. Rows are contiguous in the common case, so send them in bulk. */
    static const uint8_t zeros[4] = {0};
    if (pad == 0 && img.stride == row) {
        const size_t block = 16 * 1024;
        size_t       len   = (size_t)row * img.height;
        for (size_t o = 0; err == ESP_OK && o < len; o += block) {
            size_t n = (len - o < block) ? len - o : block;
            err      = httpd_resp_send_chunk(req, (const char *)img.rgb565 + o, (ssize_t)n);
        }
    } else {
        for (uint32_t y = 0; err == ESP_OK && y < img.height; y++) {
            err = httpd_resp_send_chunk(req, (const char *)img.rgb565 + (size_t)y * img.stride,
                                        (ssize_t)row);
            if (err == ESP_OK && pad != 0) {
                err = httpd_resp_send_chunk(req, (const char *)zeros, (ssize_t)pad);
            }
        }
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }

    if (cb->screenshot_release != NULL) {
        cb->screenshot_release(&img);
    }
    return err;
}

/* An integer member of a flat JSON object. Enough for /api/input's few fields. */
static bool json_int(const char *json, const char *key, int32_t *out)
{
    char pattern[24];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (p == NULL) {
        return false;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == ':' || *p == '\t') {
        p++;
    }
    char *end = NULL;
    long  v   = strtol(p, &end, 10);
    if (end == p) {
        return false;
    }
    *out = (int32_t)v;
    return true;
}

static bool json_str(const char *json, const char *key, char *out, size_t out_len)
{
    char pattern[24];
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    const char *p = strstr(json, pattern);
    if (p == NULL) {
        return false;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == ':' || *p == '\t') {
        p++;
    }
    if (*p++ != '"') {
        return false;
    }
    size_t i = 0;
    while (*p != '\0' && *p != '"' && i + 1 < out_len) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return true;
}

/*
 * One gesture, played through the UI's remote pointer. Answers once the finger has lifted, so a
 * screenshot straight after shows the result (allow ~0.5 s more for a tile swipe's animation).
 *
 *   {"type":"tap","x":233,"y":233}
 *   {"type":"long_press","x":233,"y":233,"ms":1000}
 *   {"type":"swipe","dir":"up"}                       from the centre; "up" opens settings
 *   {"type":"swipe","x1":233,"y1":400,"x2":233,"y2":100,"ms":300}
 */
static esp_err_t input_post(httpd_req_t *req)
{
    const net_svc_callbacks_t *cb = net_svc_get_callbacks();
    if (cb->gesture == NULL) {
        return send_json_error(req, "404 Not Found", "remote input unavailable");
    }

    size_t len  = 0;
    char  *body = read_body(req, &len);
    if (body == NULL) {
        return send_json_error(req, "400 Bad Request", "missing body");
    }

    char              type[16] = {0};
    char              dir[8]   = {0};
    net_svc_gesture_t g        = {0};
    int32_t           ms       = 0;

    json_str(body, "type", type, sizeof(type));
    if (json_int(body, "ms", &ms) && ms > 0) {
        g.ms = (uint32_t)ms;
    }

    bool ok = true;
    if (strcmp(type, "tap") == 0 || strcmp(type, "long_press") == 0) {
        g.type      = (type[0] == 't') ? NET_SVC_GESTURE_TAP : NET_SVC_GESTURE_LONG_PRESS;
        g.has_start = json_int(body, "x", &g.x1) && json_int(body, "y", &g.y1);
        ok          = g.has_start;
    } else if (strcmp(type, "swipe") == 0) {
        g.type      = NET_SVC_GESTURE_SWIPE;
        g.has_start = json_int(body, "x1", &g.x1) && json_int(body, "y1", &g.y1);
        if (json_str(body, "dir", dir, sizeof(dir))) {
            g.dir = dir[0];
            ok    = (g.dir == 'u' || g.dir == 'd' || g.dir == 'l' || g.dir == 'r');
        } else {
            ok = g.has_start && json_int(body, "x2", &g.x2) && json_int(body, "y2", &g.y2);
        }
    } else {
        ok = false;
    }
    free(body);

    if (!ok) {
        return send_json_error(req, "400 Bad Request",
                               "expected tap/long_press with x,y, or swipe with dir or x1,y1,x2,y2");
    }

    esp_err_t err = cb->gesture(&g);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_json_error(req, "409 Conflict", "another gesture is playing");
    }
    if (err != ESP_OK) {
        return send_json_error(req, "400 Bad Request", esp_err_to_name(err));
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

#endif /* CONFIG_AI_GAUGE_REMOTE_CONTROL */

static esp_err_t root_get(httpd_req_t *req)
{
    net_svc_status_t net;
    net_svc_get_status(&net);

    const esp_app_desc_t *app = esp_app_get_description();

    /* In setup mode the only useful thing to offer is the provisioning form. */
    if (net.state == NET_SVC_AP_MODE) {
        httpd_resp_set_type(req, "text/html");
        return httpd_resp_sendstr(
            req,
            "<!doctype html><meta charset=utf-8>"
            "<meta name=viewport content='width=device-width,initial-scale=1'>"
            "<title>AI-Gauge setup</title>"
            "<style>body{font-family:system-ui;background:#0b0b0d;color:#eee;margin:0;"
            "display:grid;place-items:center;min-height:100vh}"
            "form{width:min(22rem,90vw)}h1{font-size:1.4rem}"
            "input{width:100%;padding:.7rem;margin:.35rem 0 1rem;border-radius:6px;"
            "border:1px solid #333;background:#17171a;color:#eee;box-sizing:border-box}"
            "button{width:100%;padding:.8rem;border:0;border-radius:6px;background:#ff1744;"
            "color:#fff;font-size:1rem}label{font-size:.85rem;color:#9e9e9e}</style>"
            "<form method=post action=/api/wifi>"
            "<h1>AI-Gauge setup</h1>"
            "<label>Network name</label><input name=ssid autofocus>"
            "<label>Password</label><input name=password type=password>"
            "<button type=submit>Connect</button></form>");
    }

    char ssid[6 * NET_SVC_SSID_LEN]; /* "&quot;" is six bytes */
    html_escape(net.ssid, ssid, sizeof(ssid));

    /*
     * PSRAM, not this task's internal-RAM stack: with an escaped SSID the page can pass 1KB, and a
     * body under the 4KB SPIRAM_MALLOC_ALWAYSINTERNAL threshold needs asking for explicitly.
     */
    const size_t body_len = 2048;
    char        *body     = heap_caps_malloc(body_len, MALLOC_CAP_SPIRAM);
    if (body == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    }
    snprintf(body, body_len,
             "<!doctype html><meta charset=utf-8>"
             "<meta name=viewport content='width=device-width,initial-scale=1'>"
             "<title>AI-Gauge</title>"
             "<style>body{font-family:system-ui;background:#0b0b0d;color:#eee;margin:0;"
             "padding:2rem 1rem;max-width:34rem;margin-inline:auto}"
             "code{background:#17171a;padding:.15em .4em;border-radius:4px}"
             "h1{color:#ff1744}li{margin:.4rem 0}</style>"
             "<h1>AI-Gauge</h1>"
             "<p>Firmware %s &middot; connected to <b>%s</b> as <code>%s</code></p>"
             "<p><a href=/editor/ style='color:#ff1744'>Open the face editor</a></p>"
             "<h3>API</h3><ul>"
             "<li><code>GET /api/status</code></li>"
             "<li><code>GET /api/gauges</code></li>"
             "<li><code>GET|PUT|DELETE /api/config/&lt;id&gt;</code></li>"
             "<li><code>POST /api/ota</code></li>"
             "<li><code>GET /api/sensors</code></li>"
             "<li><code>GET /api/update</code>, <code>POST /api/update/check</code>, "
             "<code>POST /api/update/install</code></li>"
             "<li><a href=/api/screenshot style='color:#ff1744'>GET /api/screenshot</a>, "
             "<code>POST /api/input</code></li>"
             "</ul>"
             "<p style='color:#ffab00'>This interface has no authentication. Use it only on "
             "a network you trust.</p>",
             app ? app->version : "unknown", ssid, net.ip);

    httpd_resp_set_type(req, "text/html");
    esp_err_t ret = httpd_resp_sendstr(req, body);
    free(body);
    return ret;
}

/* PUT and DELETE are preflighted; only a loopback origin passes (see allow_loopback_origin). */
static esp_err_t config_options(httpd_req_t *req)
{
    char origin[ORIGIN_LEN];
    if (!allow_loopback_origin(req, origin, sizeof(origin))) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_send(req, NULL, 0);
    }

    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, PUT, DELETE");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    httpd_resp_set_hdr(req, "Access-Control-Max-Age", "600");
    return httpd_resp_send(req, NULL, 0);
}

/* ----------------------------------------------------------------- face editor ----- */

static const char *content_type_for(const char *path)
{
    static const struct {
        const char *ext;
        const char *type;
    } types[] = {
        {".html", "text/html; charset=utf-8"},
        {".js", "text/javascript; charset=utf-8"},
        {".css", "text/css; charset=utf-8"},
        {".xml", "application/xml; charset=utf-8"},
    };

    const char *dot = strrchr(path, '.');
    for (size_t i = 0; dot != NULL && i < sizeof(types) / sizeof(types[0]); i++) {
        if (strcmp(dot, types[i].ext) == 0) {
            return types[i].type;
        }
    }
    return "application/octet-stream";
}

/*
 * The face editor, from the table built into the image (net_svc_editor_files.h). Served from here
 * the editor shares the API's origin, so the browser needs no CORS and there is no HTTPS page
 * calling a plain-HTTP device (ADR 0008). Files are looked up by exact name, so no request can
 * reach anything else, and they go out straight from flash-mapped memory with no buffer.
 */
static esp_err_t editor_get(httpd_req_t *req)
{
    /* Everything after "/editor", less any query string: the editor links ?example=<file>. */
    const char *rest     = req->uri + strlen("/editor");
    size_t      rest_len = strcspn(rest, "?");

    if (rest_len == 0) {
        /* The editor's relative stylesheet and module paths only resolve under the slash. */
        httpd_resp_set_status(req, "301 Moved Permanently");
        httpd_resp_set_hdr(req, "Location", "/editor/");
        return httpd_resp_send(req, NULL, 0);
    }
    if (rest[0] != '/') {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    }

    const char *path     = rest + 1;
    size_t      path_len = rest_len - 1;
    if (path_len == 0) {
        path     = "index.html";
        path_len = strlen(path);
    }

    for (size_t i = 0; i < net_svc_editor_file_count; i++) {
        const net_svc_editor_file_t *f = &net_svc_editor_files[i];
        if (strlen(f->path) != path_len || strncmp(f->path, path, path_len) != 0) {
            continue;
        }

        httpd_resp_set_type(req, content_type_for(f->path));
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
        /* Revalidate every time, so the editor updates with the firmware after an OTA. */
        httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
        return httpd_resp_send(req, (const char *)f->gz, (ssize_t)f->len);
    }

    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
}

/* -------------------------------------------------------------------- lifecycle ---- */

/* Started, with every route, at least once since boot. */
static bool s_started_once;

esp_err_t net_svc_ensure_http(void)
{
    return s_started_once ? ESP_OK : net_svc_http_start();
}

esp_err_t net_svc_http_start(void)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    esp_err_t      err;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn   = httpd_uri_match_wildcard; /* wildcard config routes */
    cfg.max_uri_handlers = 21; /* the routes below, plus one spare */
    /*
     * The server reserves 3 of lwIP's sockets for itself, so this must stay well under
     * CONFIG_LWIP_MAX_SOCKETS or httpd_start() refuses to run. Four concurrent connections
     * is ample: the management page is a single document with no sub-resources.
     */
    cfg.max_open_sockets = 4;
    cfg.stack_size     = 6144; /* OTA and config handling need more than the default */
    cfg.core_id        = 0;    /* keep the HTTP task off the LVGL core */
    cfg.lru_purge_enable = true;

    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &cfg), TAG, "httpd_start");

    static const httpd_uri_t routes[] = {
        {.uri = "/",                 .method = HTTP_GET,    .handler = root_get},
        {.uri = "/api/status",       .method = HTTP_GET,    .handler = status_get},
        {.uri = "/api/gauges",       .method = HTTP_GET,    .handler = gauges_get},
        {.uri = "/api/config/*",     .method = HTTP_GET,    .handler = config_get},
        {.uri = "/api/config/*",     .method = HTTP_PUT,    .handler = config_put},
        {.uri = "/api/config/*",     .method = HTTP_DELETE, .handler = config_delete},
        {.uri = "/api/config/*",     .method = HTTP_OPTIONS, .handler = config_options},
        {.uri = "/editor*",          .method = HTTP_GET,    .handler = editor_get},
        {.uri = "/api/wifi",         .method = HTTP_POST,   .handler = wifi_post},
        {.uri = "/api/ota",          .method = HTTP_POST,   .handler = ota_post},
        {.uri = "/api/sensors",      .method = HTTP_GET,    .handler = sensors_get},
        {.uri = "/api/sensors/map-trim", .method = HTTP_POST, .handler = map_trim_post},
        {.uri = "/api/settings",     .method = HTTP_GET,    .handler = settings_get_handler},
        {.uri = "/api/settings",     .method = HTTP_POST,   .handler = settings_post_handler},
        {.uri = "/api/restart",      .method = HTTP_POST,   .handler = restart_post},
        {.uri = "/api/update",       .method = HTTP_GET,    .handler = update_get},
        {.uri = "/api/update/check", .method = HTTP_POST,   .handler = update_check_post},
        {.uri = "/api/update/install", .method = HTTP_POST, .handler = update_install_post},
#if CONFIG_AI_GAUGE_REMOTE_CONTROL
        {.uri = "/api/screenshot",   .method = HTTP_GET,    .handler = screenshot_get},
        {.uri = "/api/input",        .method = HTTP_POST,   .handler = input_post},
#endif
    };

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        err = httpd_register_uri_handler(s_server, &routes[i]);
        if (err != ESP_OK) {
            /* Without all its routes the server may lack /api/ota: stopped, so a retry starts over. */
            ESP_LOGE(TAG, "register %s: %s", routes[i].uri, esp_err_to_name(err));
            net_svc_http_stop();
            return err;
        }
    }

    s_started_once = true;
    ESP_LOGI(TAG, "HTTP server listening on port %d", cfg.server_port);
    return ESP_OK;
}

void net_svc_http_stop(void)
{
    if (s_server != NULL) {
        httpd_stop(s_server);
        s_server = NULL;
    }
}
