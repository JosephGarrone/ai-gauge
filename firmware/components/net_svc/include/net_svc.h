/**
 * @file net_svc.h
 * @brief WiFi, HTTP API, telemetry ingest and OTA.
 *
 * Runs entirely on core 0 so it cannot disturb the LVGL task on core 1
 * (docs/architecture.md). Nothing in the display path waits on the network: `net_svc` starts
 * last, and a device with no WiFi shows its gauge exactly as one with WiFi does.
 *
 * See docs/networking.md for the HTTP API and the telemetry frame format.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "net_svc_frames.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NET_SVC_SSID_LEN 33
#define NET_SVC_IP_LEN   16
#define NET_SVC_PASS_LEN 65 /**< A passphrase is up to 63 characters; a raw key is 64 hex digits. */

typedef enum {
    NET_SVC_DISABLED = 0, /**< Switched off by the user. */
    NET_SVC_CONNECTING,
    NET_SVC_CONNECTED,
    NET_SVC_AP_MODE,      /**< No credentials, or provisioning requested. */
    NET_SVC_FAILED,
} net_svc_state_t;

typedef struct {
    net_svc_state_t state;
    char            ssid[NET_SVC_SSID_LEN];
    char            ip[NET_SVC_IP_LEN];
    char            hostname[NET_SVC_SSID_LEN];
    int8_t          rssi;
    /** Why the last net_svc_start() failed (state stays NET_SVC_DISABLED), else ESP_OK. */
    esp_err_t       start_err;
} net_svc_status_t;

/**
 * @brief Called when a configuration is uploaded or deleted over HTTP.
 *
 * Invoked from the HTTP task, *not* the LVGL task, so an implementation must not touch LVGL
 * directly -- take the display lock or hand the work to the UI thread.
 *
 * @param id      Configuration that changed.
 * @param deleted True if it was removed rather than written.
 */
typedef void (*net_svc_config_changed_cb_t)(const char *id, bool deleted);

/**
 * @brief Reports a channel value received over the telemetry socket.
 *
 * Called from the telemetry task. Same threading rule as above.
 */
typedef void (*net_svc_telemetry_cb_t)(const char *channel, float value);

/**
 * @brief The OBD Display's beacon arrived (docs/networking.md, "The OBD Display link").
 *
 * Called from the telemetry task, about once a second while a display is on the network. Same
 * threading rule as above.
 *
 * @param beacon What it carried (unknown fields marked as such) and who sent it.
 */
typedef void (*net_svc_link_beacon_cb_t)(const net_svc_link_beacon_t *beacon);

/**
 * @brief Writes the owner's part of a link report: JSON members, each starting with a comma, e.g.
 *        `,"face":"boost","want":"boost","unit":"psi","boost":63.20`.
 *
 * Called from the telemetry task, ten times a second while beacons arrive. Must not touch LVGL.
 *
 * @return Bytes written, not counting the terminator. @p len or more means it did not fit, and
 *         nothing is added.
 */
typedef size_t (*net_svc_link_report_cb_t)(char *buf, size_t len);

/** A screen image for `GET /api/screenshot`. */
typedef struct {
    uint16_t       width, height;
    uint32_t       stride; /**< Bytes per row. */
    const uint8_t *rgb565; /**< Native little-endian RGB565. */
    void          *handle; /**< Owner's, for release. */
} net_svc_image_t;

typedef enum {
    NET_SVC_GESTURE_TAP = 0,
    NET_SVC_GESTURE_LONG_PRESS,
    NET_SVC_GESTURE_SWIPE,
} net_svc_gesture_type_t;

/** A gesture from `POST /api/input`, in screenshot pixels. */
typedef struct {
    net_svc_gesture_type_t type;
    int32_t  x1, y1;   /**< Where the press starts. */
    int32_t  x2, y2;   /**< Swipe only: where it ends, unless dir is set. */
    char     dir;      /**< Swipe only: 'u', 'd', 'l', 'r' (finger direction) or 0. */
    bool     has_start;/**< x1/y1 were given; otherwise the owner picks (e.g. the centre). */
    uint32_t ms;       /**< Duration; 0 for the type's default. */
} net_svc_gesture_t;

typedef struct {
    net_svc_config_changed_cb_t on_config_changed;
    net_svc_telemetry_cb_t      on_telemetry;

    /* The OBD Display link. Either may be NULL. */
    net_svc_link_beacon_cb_t    on_link_beacon;
    net_svc_link_report_cb_t    link_report;

    /*
     * Remote control (CONFIG_AI_GAUGE_REMOTE_CONTROL). Called on the HTTP task; the owner does the
     * LVGL work on its own task and blocks until it is done. NULL disables the endpoint.
     */
    esp_err_t (*screenshot)(net_svc_image_t *out);
    void      (*screenshot_release)(net_svc_image_t *img);
    esp_err_t (*gesture)(const net_svc_gesture_t *g);

    /*
     * Settings over HTTP (`GET` and `POST /api/settings`, `POST /api/restart`; docs/networking.md,
     * "Settings"), for the OBD Display's gauge page. Called on the HTTP task; the owner takes the
     * display lock for any LVGL work. NULL answers 404.
     *
     * settings_get writes the whole JSON object and returns its length (len or more: did not fit).
     * settings_set takes the form body (any subset of the fields), checks every field before
     * changing anything, and fills msg with a one-line result: ESP_ERR_INVALID_ARG for a field it
     * refused (nothing is changed), ESP_FAIL for an action that was declined (the rest applied).
     * restart is called after the reply has gone.
     */
    size_t    (*settings_get)(char *buf, size_t len);
    esp_err_t (*settings_set)(const char *form, char *msg, size_t msg_len);
    void      (*restart)(void);
} net_svc_callbacks_t;

/**
 * @brief One field of an application/x-www-form-urlencoded body, decoded ('+' and %XX).
 *
 * Matches only a whole name ("xssid=" is not "ssid="). @p name is at most 30 characters.
 *
 * @return False if the field is absent.
 */
bool net_svc_form_field(const char *body, const char *name, char *out, size_t out_len);

/**
 * @brief Start networking.
 *
 * Returns as soon as the tasks are running; connection happens in the background and is
 * retried indefinitely. Never blocks the caller waiting for an association.
 *
 * Fails only when the stack itself cannot start, in practice WiFi short of internal DMA memory
 * at boot; the status then carries the error in `start_err`. Safe to call again after a failure:
 * the steps that succeeded are not repeated.
 */
esp_err_t net_svc_start(const net_svc_callbacks_t *callbacks);

/**
 * @brief Start the HTTP server if net_svc_start() could not.
 *
 * net_svc_start() carries on without the server, so its result does not say whether the server
 * runs. ESP_OK once it has started since boot, also if networking was switched off again since. An
 * image for which this fails cannot take another update over WiFi, so it must not confirm itself.
 */
esp_err_t net_svc_ensure_http(void);

/** @brief Stop networking and release the radio. */
esp_err_t net_svc_stop(void);

/** @brief Current status, safe to call from any task. */
void net_svc_get_status(net_svc_status_t *out);

/**
 * @brief Store credentials and (re)connect.
 *
 * Credentials are persisted only once a connection succeeds, so a typo does not overwrite a
 * working configuration.
 */
esp_err_t net_svc_set_credentials(const char *ssid, const char *password);

/**
 * @brief Drop stored credentials and return to provisioning mode.
 *
 * Disconnects and brings the setup network up immediately, without a reboot. Blocks briefly
 * while the radio restarts.
 */
esp_err_t net_svc_forget_credentials(void);

/** @brief Whether credentials are stored. */
bool net_svc_has_credentials(void);

/** @brief Human-readable form of a state, for the settings page. */
const char *net_svc_state_str(net_svc_state_t state);

/* ------------------------------------------------------------------ updates -------- */

/*
 * Firmware updates from the GitHub Releases of CONFIG_AI_GAUGE_UPDATE_REPO. See docs/networking.md,
 * "Updates from GitHub", and ADR 0010.
 */

typedef enum {
    NET_SVC_UPDATE_IDLE = 0,    /**< Not checked yet. */
    NET_SVC_UPDATE_CHECKING,
    NET_SVC_UPDATE_UP_TO_DATE,  /**< Also when no release has been published (latest is ""). */
    NET_SVC_UPDATE_AVAILABLE,   /**< latest is newer than the running firmware. */
    NET_SVC_UPDATE_DOWNLOADING, /**< progress is the download, 0-100. */
    NET_SVC_UPDATE_INSTALLING,  /**< Writing flash; progress 0-100. */
    NET_SVC_UPDATE_REBOOTING,
    NET_SVC_UPDATE_FAILED,      /**< message says why. The running firmware is untouched. */
    NET_SVC_UPDATE_RECEIVING,   /**< An image pushed to POST /api/ota; progress is the upload. */
} net_svc_update_state_t;

#define NET_SVC_UPDATE_VERSION_LEN 32
#define NET_SVC_UPDATE_MESSAGE_LEN 64

typedef struct {
    net_svc_update_state_t state;
    char    latest[NET_SVC_UPDATE_VERSION_LEN];  /**< Newest release's version, "" if unknown. */
    uint8_t progress;                            /**< Percent, while downloading or installing. */
    char    message[NET_SVC_UPDATE_MESSAGE_LEN]; /**< Why it failed, or "". */
    /** Version being installed, by either path (GitHub or a push); "" before the first install. */
    char    target[NET_SVC_UPDATE_VERSION_LEN];
} net_svc_update_status_t;

/**
 * @brief Look for a newer release, in the background.
 *
 * @return ESP_ERR_INVALID_STATE if there is no connection or an update is already under way.
 */
esp_err_t net_svc_update_check(void);

/**
 * @brief Download and install the newest release, in the background, then restart into it.
 *
 * The image is downloaded completely and checked before flash is touched, so a failed download
 * leaves nothing changed. The new image must still confirm itself after startup, or the bootloader
 * rolls back to this one.
 *
 * @return ESP_ERR_INVALID_STATE unless a check has found a newer release and nothing is under way.
 */
esp_err_t net_svc_update_install(void);

/**
 * @brief Current update state. Safe from any task.
 *
 * Covers both ways an image arrives: the GitHub install (downloading, installing, rebooting) and
 * an image pushed to `POST /api/ota` (receiving, installing, rebooting), so one on-screen display
 * can follow either. A push that fails leaves the state failed, like a failed install.
 */
void net_svc_update_get_status(net_svc_update_status_t *out);

/** @brief Short word for a state, as `GET /api/update` reports it, e.g. "available". */
const char *net_svc_update_state_str(net_svc_update_state_t state);

/**
 * @brief Record which stored face is on screen, reported by `GET /api/status`.
 *
 * @param id Configuration id, or "" for the built-in face. Safe to call from any task, and
 *           before net_svc_start().
 */
void net_svc_set_active_gauge(const char *id);

/** @brief The panel's backlight level, %, reported as `panel` by `GET /api/status` (-1: not known). */
void net_svc_set_panel_level(int percent);

#ifdef __cplusplus
}
#endif
