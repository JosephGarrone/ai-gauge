/**
 * @file app_ui.h
 * @brief Screen layout and navigation.
 *
 * Two vertically stacked tiles: the dial, and a settings page revealed by swiping up.
 * lv_tileview provides momentum-tracked swipe for free.
 *
 * The transition is the most expensive thing the UI does -- it necessarily redraws the whole
 * screen for the duration of the animation. See docs/display-pipeline.md.
 *
 * All functions must be called with the LVGL lock held (bsp_display_lock), except the remote
 * control ones, which say otherwise.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

#include "app_settings.h"
#include "board_profile.h"
#include "gauge_config.h"
#include "gauge_render.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_UI_TILE_GAUGE = 0,
    APP_UI_TILE_SETTINGS,
} app_ui_tile_t;

/**
 * @brief Build the screens and the gauge on the active display.
 *
 * Also applies the stored screen rotation (app_settings), so app_settings_init() must have run.
 *
 * @param cfg   Parsed gauge configuration.
 * @param board Panel geometry. Must outlive the UI.
 */
esp_err_t app_ui_create(const gauge_config_t *cfg, const board_profile_t *board);

/**
 * @brief Put the boot splash up on the top layer and start its animation (docs/boot-splash.md).
 *
 * Call once, before app_ui_create(), which then builds the dial underneath it. The splash hands
 * over to the dial once its animation is complete and app_ui_splash_release() has been called, or
 * after 5 s of waiting for that. A tap skips the animation. A failure leaves nothing on screen.
 */
esp_err_t app_ui_splash_show(void);

/**
 * @brief Let the boot splash hand over to the dial as soon as its animation allows.
 *
 * Safe from any task, without the LVGL lock.
 */
void app_ui_splash_release(void);

/** @brief The gauge on the dial tile, so a value source can drive it. NULL before create. */
gauge_render_t *app_ui_get_gauge(void);

/**
 * @brief Replace the displayed gauge with a different configuration.
 *
 * Tears down the current gauge and rebuilds it, which re-rasterises the face -- tens of
 * milliseconds, fine for a user action but never per frame. No reboot required.
 */
esp_err_t app_ui_set_config(const gauge_config_t *cfg);

/**
 * @brief Populate the gauge picker on the settings page.
 *
 * @param ids     Available configuration ids.
 * @param count   How many.
 * @param active  Currently selected id, or NULL.
 */
void app_ui_set_gauge_list(const char (*ids)[GAUGE_CONFIG_MAX_ID_LEN], int count,
                           const char *active);

/**
 * @brief Called when the user picks a different gauge from the settings page.
 *
 * The handler is expected to load the configuration and call app_ui_set_config().
 */
typedef void (*app_ui_gauge_selected_cb_t)(const char *id);

void app_ui_set_gauge_selected_cb(app_ui_gauge_selected_cb_t cb);

/**
 * @brief Called when the user swipes left or right on the dial.
 *
 * Runs on the LVGL task. @p step is +1 for a swipe to the left (the next face) and -1 for one to
 * the right. The handler is expected to switch to the next face that shows the same channel.
 */
typedef void (*app_ui_gauge_step_cb_t)(int step);

/**
 * @brief Called when the user picks what the gauge shows ("boost" or "egt") on the Faces page.
 *
 * Runs on the LVGL task. The handler is expected to show the face last used for that reading.
 */
typedef void (*app_ui_reading_selected_cb_t)(const char *channel);

void app_ui_set_reading_selected_cb(app_ui_reading_selected_cb_t cb);

/** @brief The readings (channels) the stored faces show, for the Faces page's choice. */
void app_ui_set_readings(const char (*channels)[GAUGE_CONFIG_MAX_ID_LEN], int count);

void app_ui_set_gauge_step_cb(app_ui_gauge_step_cb_t cb);

/**
 * @brief Called when the user confirms "Reset network" on the settings page.
 *
 * Runs on the LVGL task. The button asks for a second tap before calling this, so the handler
 * can act straight away -- typically by forgetting the stored WiFi credentials.
 */
typedef void (*app_ui_network_reset_cb_t)(void);

void app_ui_set_network_reset_cb(app_ui_network_reset_cb_t cb);

/**
 * @brief Called when the user confirms "Restart" or "Factory reset" on the System page.
 *
 * Runs on the LVGL task, after the button has asked for a second tap and shown "Restarting...".
 * The handler is not expected to return: it restarts the chip, after erasing the stored settings
 * when @p factory_reset is true.
 */
typedef void (*app_ui_restart_cb_t)(bool factory_reset);

void app_ui_set_restart_cb(app_ui_restart_cb_t cb);

/**
 * @brief Register a callback for alert transitions on the displayed gauge.
 *
 * Re-applied automatically whenever the gauge is rebuilt (for example on a config change), so
 * the caller registers it once.
 */
void app_ui_set_alert_cb(gauge_render_alert_cb_t cb, void *user_data);

/** @brief Navigate to a tile programmatically. */
void app_ui_show_tile(app_ui_tile_t tile, bool animate);

/** @brief Which tile is currently shown. */
app_ui_tile_t app_ui_get_tile(void);

/**
 * @brief Update the WiFi status line on the settings page.
 *
 * @param state Short state word, e.g. "connected".
 * @param detail Address or network name; may be NULL.
 */
void app_ui_set_network_status(const char *state, const char *detail);

/**
 * @brief Called when the user taps the firmware version line on the settings page.
 *
 * Runs on the LVGL task. The line is the update control: the owner decides what a tap means
 * (check, confirm, install) and says so with app_ui_set_update_status().
 */
typedef void (*app_ui_firmware_tap_cb_t)(void);

void app_ui_set_firmware_tap_cb(app_ui_firmware_tap_cb_t cb);

/**
 * @brief Set the update line shown under the firmware version, e.g. "Tap to check for updates".
 *
 * @param text One or two short lines; NULL or "" shows the version alone.
 */
void app_ui_set_update_status(const char *text);

/**
 * @brief Show or update the full-screen firmware update screen.
 *
 * Covers everything, the engine-off screen included, at the panel's normal brightness, until
 * app_ui_hide_update(). Built on the first call and deleted on hide, so it costs nothing at rest.
 * Call from the LVGL task.
 *
 * @param title   Top line, e.g. "UPDATING FIRMWARE".
 * @param detail  One or two short lines under the percentage, e.g. "Receiving\n1.2.0".
 * @param percent 0-100 for the ring and the figure; -1 leaves the ring as it is and shows no figure.
 * @param failed  Draw as a failure: amber, "!" in place of the figure.
 */
void app_ui_show_update(const char *title, const char *detail, int percent, bool failed);

/** @brief Remove the update screen and bring back whatever it covered. LVGL task. */
void app_ui_hide_update(void);

/* ------------------------------------------------------------ remote control ----- */

/**
 * A press at (x1, y1) that moves in a straight line to (x2, y2) over duration_ms, then releases.
 * A tap or long press is one that does not move. Coordinates are screen pixels, the same as a
 * screenshot's, whatever the rotation.
 */
typedef struct {
    int32_t  x1, y1, x2, y2;
    uint32_t duration_ms;
} app_ui_gesture_t;

typedef struct {
    uint16_t       width, height;
    uint32_t       stride; /**< Bytes per row. */
    const uint8_t *rgb565; /**< Native little-endian RGB565. */
    void          *handle; /**< For app_ui_screenshot_free(). */
} app_ui_image_t;

/** @brief Create the remote pointer device. On the LVGL task or under bsp_display_lock(). */
esp_err_t app_ui_remote_start(void);

/**
 * @brief Play a gesture through the remote pointer and wait for it to finish.
 *
 * Call from any task *except* the LVGL task, which plays it. Returns ESP_ERR_INVALID_STATE while
 * another gesture is playing. An animation the gesture starts, such as a tile swipe, may still be
 * running on return.
 */
esp_err_t app_ui_remote_gesture(const app_ui_gesture_t *g);

/**
 * @brief Render the screen into a new PSRAM image, on the LVGL task, and wait for it.
 *
 * Call from any task except the LVGL task. Costs about one full-screen render (a dropped frame)
 * and ~430KB of PSRAM until app_ui_screenshot_free().
 */
esp_err_t app_ui_screenshot(app_ui_image_t *out);

void app_ui_screenshot_free(app_ui_image_t *img);

/**
 * @brief Show a warning on the settings page.
 *
 * Used for problems the user can act on but which must not stop the gauge -- a config that
 * failed to parse, a sensor that did not respond. Pass NULL to clear.
 */
void app_ui_set_warning(const char *text);

/**
 * @brief Tell the UI whether the engine is running, from the ignition feed's voltage.
 *
 * While it is not, and the setting allows, the dial is replaced by a near-black screen with a
 * small notice that drifts about, so nothing static burns into the AMOLED while the car sits
 * with the gauge powered. A tap shows the dial for a minute. Call from the LVGL task.
 */
void app_ui_set_engine_running(bool running);

/**
 * @brief What the OBD Display's latest beacon said, or NULL (or linked false) when none has
 *        arrived for 5 s.
 *
 * The panel's brightness follows it as Settings → Display → Dim with OBD Display says
 * (app_settings_dim_level(); docs/networking.md, "The OBD Display link"), and the Car dimmer page
 * shows it. Call from the LVGL task.
 */
void app_ui_set_link(const app_settings_dim_input_t *in);

/** What the boost alarm banner says. */
typedef enum {
    APP_UI_BOOST_ALARM_NONE = 0,
    APP_UI_BOOST_ALARM_UNDER,
    APP_UI_BOOST_ALARM_OVER,
} app_ui_boost_alarm_t;

/**
 * @brief The OBD Display's over/underboost alarm (docs/networking.md, `boost_alarm`; ADR 0024).
 *
 * Shown as a banner on the dial while the face reads boost and Settings → Faces → Boost alarm is
 * on. Pass NONE when it clears or the beacons stop. Call from the LVGL task.
 */
void app_ui_set_boost_alarm(app_ui_boost_alarm_t alarm);

/** @brief The brightness the panel should be at now, before the engine-off screen's own dimming. */
uint8_t app_ui_panel_brightness(void);

/** @brief The level last written to the panel's backlight, %, or -1 before the first. Any task. */
int app_ui_panel_level(void);

/**
 * @brief Show settings changed from outside the settings pages (`POST /api/settings`).
 *
 * Call with the display lock held, after the app_settings_set_*() and sensor_hub_set_cal() calls.
 * Applies whatever differs from @p before, and closes an open settings page, whose controls would
 * still show the old values (the settings home stays up, its brightness arc refreshed).
 */
void app_ui_settings_changed(const app_settings_t *before);

#ifdef __cplusplus
}
#endif
