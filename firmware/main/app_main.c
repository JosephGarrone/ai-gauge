/*
 * AI-Gauge entry point.
 *
 * Startup ordering matters and is documented in docs/architecture.md: the gauge must show
 * something before anything slow or fallible is touched. A driver turning the ignition on
 * should see a needle immediately.
 *
 * Values come from, in order: a fresh UDP telemetry feed, the rear sensor board (sensor_hub), and
 * -- only until a sensor board has been seen -- the simulated sweep. See value_timer_cb().
 */

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "lvgl.h"

#include "app_settings.h"
#include "app_ui.h"
#include "board_profile.h"
#include "gauge_config.h"
#include "gauge_perf.h"
#include "gauge_render.h"
#include "gauge_store.h"
#include "net_svc.h"
#include "panel_gate.h"
#include "sensor_hub.h"
#include "settings_api.h"

static const char *TAG = "app_main";

/*
 * How often the UI samples the value source. Deliberately faster than the LVGL refresh
 * period, so the needle differs on every frame -- otherwise a measured frame rate just
 * reports this tick rate rather than what the renderer can sustain. The face's damping is
 * applied per sample, so it is also tuned against this rate.
 */
#define VALUE_TICK_MS 5

/* Pause between the UI coming up and WiFi claiming its internal memory (see app_main()). */
#define NET_START_SETTLE_MS 1000
/*
 * If networking fails to start (WiFi short of internal DMA memory, which the first frames' and
 * startup's transient allocations can cause), try again this often, this many times, rather than
 * leave the gauge off the network until the next power cycle.
 */
#define NET_START_RETRY_MS  3000
#define NET_START_RETRIES   20
#define HTTP_START_RETRIES  5
/* Longest the boot splash waits for the rear board's first ADC conversion (see app_main()). */
#define FIRST_READING_MAX_MS 1000

/* A telemetry value older than this no longer overrides the local sources. */
#define TELEMETRY_FRESH_US (1000 * 1000)

/*
 * The configuration currently on screen. A copy held here rather than a pointer into someone
 * else's, because switching gauges replaces it and anything holding a pointer to the old one (the
 * simulator's range, for instance) would keep using stale limits.
 *
 * Allocated in PSRAM at startup, not static: a gauge_config_t with custom shapes is over 2KB, and
 * a static would sit in internal RAM, which WiFi needs (docs/performance.md).
 */
static gauge_config_t *s_active_cfg;

/*
 * The stored id of the face on screen, or "" for the built-in face. The file name is what the
 * picker, the HTTP API and the active-gauge setting all use, so this is what changes are matched
 * against.
 */
static char s_active_id[GAUGE_CONFIG_MAX_ID_LEN];

static void set_active_id(const char *id)
{
    strlcpy(s_active_id, id, sizeof(s_active_id));
    net_svc_set_active_gauge(s_active_id);
    /* Picking the reading again brings this face back (the Faces page's "Gauge shows"). */
    if (s_active_cfg != NULL && id[0] != '\0') {
        app_settings_set_last_face(s_active_cfg->source.channel, id);
    }
}

/* ------------------------------------------------------------- value source ------- */

/*
 * The latest telemetry value. Written by the network task, read by the LVGL task, so it goes
 * through a spinlock held for a few instructions rather than the display lock: a network burst
 * must never stall a frame.
 */
static struct {
    portMUX_TYPE lock;
    char         channel[GAUGE_CONFIG_MAX_ID_LEN];
    float        value;
    int64_t      at_us;
} s_telemetry = {.lock = portMUX_INITIALIZER_UNLOCKED};

static bool telemetry_fresh(const char *channel, float *value)
{
    bool fresh = false;
    taskENTER_CRITICAL(&s_telemetry.lock);
    if (s_telemetry.at_us != 0 && esp_timer_get_time() - s_telemetry.at_us < TELEMETRY_FRESH_US &&
        strcmp(s_telemetry.channel, channel) == 0) {
        *value = s_telemetry.value;
        fresh  = true;
    }
    taskEXIT_CRITICAL(&s_telemetry.lock);
    return fresh;
}

#if CONFIG_AI_GAUGE_SIMULATED_SOURCE

/*
 * Stands in for the sensor board on a bare display. A full-scale triangle sweep is deliberately
 * harsher than real boost behaviour: it keeps the needle moving every frame, which is the worst
 * realistic case for the dirty region.
 */
static float sim_value(void)
{
    static uint32_t elapsed_ms;
    elapsed_ms += VALUE_TICK_MS;

    const uint32_t period_ms = 4000; /* one full up-and-down sweep */
    float          phase     = (float)(elapsed_ms % period_ms) / (float)period_ms;
    float          tri       = (phase < 0.5f) ? (phase * 2.0f) : ((1.0f - phase) * 2.0f);

    float min = s_active_cfg->source.min;
    float max = s_active_cfg->source.max;
    return min + tri * (max - min);
}

#endif /* CONFIG_AI_GAUGE_SIMULATED_SOURCE */

/*
 * Feeds the needle. Runs on the LVGL task. Source priority:
 *
 * 1. Telemetry for this channel, while it keeps arriving -- a remote feed is an explicit choice.
 * 2. The sensor board, once it has answered at all. From then on a fault shows as dashes; it is
 *    never papered over with the simulator (docs/sensor-frontend.md, Fault handling).
 * 3. The simulated sweep, if built in, while no board has ever been seen.
 * 4. Otherwise invalid: dashes, needle parked.
 */
static void value_timer_cb(lv_timer_t *t)
{
    (void)t;

    gauge_render_t *gauge   = app_ui_get_gauge();
    const char     *channel = s_active_cfg->source.channel;
    float           value;
    bool            valid;

    if (telemetry_fresh(channel, &value)) {
        gauge_render_set_value(gauge, value, true);
        return;
    }

    if (sensor_hub_read(channel, s_active_cfg->source.unit, &value, &valid)) {
        gauge_render_set_value(gauge, value, valid);
        return;
    }

#if CONFIG_AI_GAUGE_SIMULATED_SOURCE
    gauge_render_set_value(gauge, sim_value(), true);
#else
    gauge_render_set_value(gauge, s_active_cfg->source.min, false);
#endif
}

/*
 * Engine running or not, from the ignition feed (AIN2). A charging alternator holds the feed above
 * ~13.5V; a stopped engine leaves the battery at 12.4-12.8V. Off needs ENGINE_OFF_HOLD_MS below the
 * low threshold (12.5V, chosen by the owner), so cranking and a dip at idle do not blank the dial;
 * running is immediate. A healthy battery can rest just above 12.5V, so the screen may stay on
 * until it settles below that.
 *
 * No reading at all (no board, a fault, a gauge on telemetry only) counts as running: the dial
 * must never go dark because a sensor is missing.
 */
#define ENGINE_ON_V        13.2f
#define ENGINE_OFF_V       12.5f
#define ENGINE_OFF_HOLD_MS 15000
#define ENGINE_TICK_MS     1000

static void engine_timer_cb(lv_timer_t *t)
{
    (void)t;
    static uint32_t low_ms;
    static bool     running = true;

    float v;
    bool  valid = false;
    if (!sensor_hub_read("ignition", "V", &v, &valid) || !valid) {
        low_ms  = 0;
        running = true;
    } else if (v >= ENGINE_ON_V) {
        low_ms  = 0;
        running = true;
    } else if (v < ENGINE_OFF_V) {
        low_ms = (low_ms < ENGINE_OFF_HOLD_MS) ? low_ms + ENGINE_TICK_MS : low_ms;
        if (low_ms >= ENGINE_OFF_HOLD_MS) {
            running = false;
        }
    }
    app_ui_set_engine_running(running);
}

#if CONFIG_AI_GAUGE_BENCH_TRANSITION

/*
 * Scenario 4 in docs/performance.md. Swipe transitions redraw the whole screen for the
 * duration of the animation, so they are measured separately from steady state -- and
 * measured mechanically, because a human swiping is not a repeatable input.
 */
static void bench_timer_cb(lv_timer_t *t)
{
    (void)t;
    app_ui_show_tile(app_ui_get_tile() == APP_UI_TILE_GAUGE ? APP_UI_TILE_SETTINGS
                                                            : APP_UI_TILE_GAUGE,
                     true);
}

#endif /* CONFIG_AI_GAUGE_BENCH_TRANSITION */

/* ------------------------------------------------------------ configuration --------- */

/*
 * Decide which face to show. In preference order: the gauge the user last selected, then the
 * first one on the filesystem, then the compiled-in default.
 *
 * Returns the id that was actually loaded, or NULL if the built-in face is in use.
 */
static const char *load_initial_config(char *warning, size_t warning_len)
{
    static char loaded_id[GAUGE_CONFIG_MAX_ID_LEN];

    char err[GAUGE_STORE_ERR_LEN] = {0};

    const char *wanted = app_settings_get()->active_gauge;
    if (wanted[0] != '\0' &&
        gauge_store_load(wanted, s_active_cfg, err, sizeof(err)) == ESP_OK) {
        snprintf(loaded_id, sizeof(loaded_id), "%s", wanted);
        if (err[0] != '\0') {
            snprintf(warning, warning_len, "Gauge '%s': %s", wanted, err);
        }
        return loaded_id;
    }

    if (wanted[0] != '\0' && err[0] != '\0') {
        ESP_LOGW(TAG, "could not load '%s': %s", wanted, err);
    }

    /* The selected gauge is gone or broken. Fall back to whatever else is there. */
    gauge_store_list_t list;
    gauge_store_list(&list);

    for (int i = 0; i < list.count; i++) {
        /* No point retrying the one that just failed. */
        if (strcmp(list.ids[i], wanted) == 0) {
            continue;
        }

        char alt_err[GAUGE_STORE_ERR_LEN] = {0};
        if (gauge_store_load(list.ids[i], s_active_cfg, alt_err, sizeof(alt_err)) == ESP_OK) {
            snprintf(loaded_id, sizeof(loaded_id), "%s", list.ids[i]);
            snprintf(warning, warning_len, "Gauge '%s' unavailable (%s); showing '%s'.",
                     wanted, err[0] ? err : "not found", list.ids[i]);
            return loaded_id;
        }
    }

    /* Nothing usable on the filesystem. The built-in face is the last line of defence. */
    gauge_config_builtin_default(s_active_cfg);

    if (!gauge_store_mounted()) {
        snprintf(warning, warning_len, "Storage unavailable; showing the built-in gauge.");
    } else if (list.count == 0) {
        snprintf(warning, warning_len, "No gauge configs found; showing the built-in gauge.");
    } else {
        snprintf(warning, warning_len, "No gauge config could be loaded (%s); "
                 "showing the built-in gauge.", err[0] ? err : "unknown error");
    }

    return NULL;
}

/* Runs on the LVGL task, from the settings-page picker. */
static void on_gauge_selected(const char *id)
{
    /* PSRAM, not the LVGL task's internal-RAM stack: a config is over 2KB. */
    gauge_config_t *cfg = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM);
    char            err[GAUGE_STORE_ERR_LEN] = {0};

    if (cfg == NULL) {
        app_ui_set_warning("Out of memory; keeping the current gauge.");
        return;
    }

    esp_err_t load_err = gauge_store_load(id, cfg, err, sizeof(err));
    if (load_err != ESP_OK) {
        ESP_LOGE(TAG, "could not switch to '%s': %s", id, err);
        app_ui_set_warning(err);
        free(cfg);
        return;
    }

    if (app_ui_set_config(cfg) != ESP_OK) {
        app_ui_set_warning("Could not build that gauge; keeping the current one.");
        free(cfg);
        return;
    }

    *s_active_cfg = *cfg;
    free(cfg);
    set_active_id(id);

    app_settings_set_active_gauge(id);
    app_settings_commit();

    app_ui_set_warning(err[0] != '\0' ? err : NULL);
}

/*
 * Runs on the LVGL task, from a sideways swipe on the dial: switch to the next (or previous) stored
 * face that shows the same channel, wrapping round, in the picker's order. Each candidate is
 * loaded to read its channel; a dozen small files at most, on a deliberate gesture.
 */
static void on_gauge_step(int step)
{
    if (s_active_id[0] == '\0') {
        return; /* the built-in face is not in the list */
    }
    gauge_store_list_t *list = heap_caps_malloc(sizeof(*list), MALLOC_CAP_SPIRAM);
    gauge_config_t     *cfg  = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM);
    if (list == NULL || cfg == NULL) {
        free(list);
        free(cfg);
        return;
    }
    gauge_store_list(list);

    int cur = -1;
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->ids[i], s_active_id) == 0) {
            cur = i;
        }
    }
    char next[GAUGE_CONFIG_MAX_ID_LEN] = "";
    for (int k = 1; cur >= 0 && k < list->count && next[0] == '\0'; k++) {
        int  j = ((cur + step * k) % list->count + list->count) % list->count;
        char err[GAUGE_STORE_ERR_LEN];
        if (gauge_store_load(list->ids[j], cfg, err, sizeof(err)) == ESP_OK &&
            strcmp(cfg->source.channel, s_active_cfg->source.channel) == 0) {
            strlcpy(next, list->ids[j], sizeof(next));
        }
    }
    free(cfg);

    if (next[0] != '\0') {
        ESP_LOGI(TAG, "swipe: '%s' -> '%s'", s_active_id, next);
        on_gauge_selected(next);
        app_ui_set_gauge_list(list->ids, list->count, s_active_id); /* the picker follows */
    }
    free(list);
}

/*
 * Runs on the LVGL task, from the Faces page's "Gauge shows" choice: show the face last used for
 * that reading, or, if it is gone or no longer reads that channel, the first stored face that does.
 */
static void on_reading_selected(const char *channel)
{
    if (strcmp(channel, s_active_cfg->source.channel) == 0) {
        return;
    }
    gauge_store_list_t *list = heap_caps_malloc(sizeof(*list), MALLOC_CAP_SPIRAM);
    gauge_config_t     *cfg  = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM);
    if (list == NULL || cfg == NULL) {
        free(list);
        free(cfg);
        return;
    }
    gauge_store_list(list);

    char        pick[GAUGE_CONFIG_MAX_ID_LEN] = "";
    const char *last = app_settings_last_face(channel);
    char        err[GAUGE_STORE_ERR_LEN];
    if (last[0] != '\0' && gauge_store_load(last, cfg, err, sizeof(err)) == ESP_OK &&
        strcmp(cfg->source.channel, channel) == 0) {
        strlcpy(pick, last, sizeof(pick));
    }
    for (int i = 0; i < list->count && pick[0] == '\0'; i++) {
        if (gauge_store_load(list->ids[i], cfg, err, sizeof(err)) == ESP_OK &&
            strcmp(cfg->source.channel, channel) == 0) {
            strlcpy(pick, list->ids[i], sizeof(pick));
        }
    }
    free(cfg);

    if (pick[0] != '\0') {
        ESP_LOGI(TAG, "reading '%s': face '%s'", channel, pick);
        on_gauge_selected(pick);
        app_ui_set_gauge_list(list->ids, list->count, s_active_id);
    }
    free(list);
}

/*
 * Tell the UI which faces are stored and which readings they show. Loads each face once for its
 * channel: a dozen small files at most, at startup and when a face is uploaded or deleted.
 */
static void publish_face_lists(void)
{
    gauge_store_list_t *list = heap_caps_malloc(sizeof(*list), MALLOC_CAP_SPIRAM);
    gauge_store_list_t *chan = heap_caps_malloc(sizeof(*chan), MALLOC_CAP_SPIRAM);
    gauge_config_t     *cfg  = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM);
    if (list == NULL || chan == NULL || cfg == NULL) {
        free(list);
        free(chan);
        free(cfg);
        return;
    }
    gauge_store_list(list);
    app_ui_set_gauge_list(list->count > 0 ? list->ids : NULL, list->count, s_active_id);

    /* Distinct channels, the gauge's own two first, then the rest in list order. */
    chan->count = 0;
    static const char *const k_own[] = {"boost", "egt"};
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < list->count; i++) {
            char err[GAUGE_STORE_ERR_LEN];
            if (gauge_store_load(list->ids[i], cfg, err, sizeof(err)) != ESP_OK) {
                continue;
            }
            const char *ch  = cfg->source.channel;
            bool        own = strcmp(ch, k_own[0]) == 0 || strcmp(ch, k_own[1]) == 0;
            if (own != (pass == 0)) {
                continue;
            }
            bool seen = false;
            for (int k = 0; k < chan->count; k++) {
                seen = seen || strcmp(chan->ids[k], ch) == 0;
            }
            if (!seen && chan->count < GAUGE_STORE_MAX_GAUGES) {
                strlcpy(chan->ids[chan->count++], ch, GAUGE_CONFIG_MAX_ID_LEN);
            }
        }
        /* boost before egt, whatever order the files are in */
        if (pass == 0 && chan->count == 2 && strcmp(chan->ids[0], "egt") == 0) {
            char t[GAUGE_CONFIG_MAX_ID_LEN];
            strlcpy(t, chan->ids[0], sizeof(t));
            strlcpy(chan->ids[0], chan->ids[1], sizeof(t));
            strlcpy(chan->ids[1], t, sizeof(t));
        }
    }
    app_ui_set_readings(chan->ids, chan->count);
    free(cfg);
    free(chan);
    free(list);
}

/* --------------------------------------------------------------- draw buffers ------- */

/*
 * Lines per LVGL flush buffer: 466 x 20 x 2B = 18,640 bytes each, in internal RAM.
 *
 * Load-bearing, measured on hardware. 12 lines hangs the LVGL task outright with no error
 * logged -- the cause is not yet understood -- and larger buffers do not leave room for the
 * network stack. Re-measure before changing it (docs/display-pipeline.md).
 */
#define DRAW_BUF_LINES 20

/*
 * Move the LVGL flush buffers into internal DMA-capable memory.
 *
 * The BSP allocates them in PSRAM (`use_psram = true`), and esp_ptr_dma_capable() is false
 * for PSRAM addresses, so the SPI driver quietly allocated a ~46KB internal bounce buffer
 * and memcpy'd the whole flush into it *on every single transfer*. That works only while a
 * contiguous 46KB block happens to be free; once WiFi starts, the largest free DMA block
 * drops to ~20KB and every transfer fails with ESP_ERR_NO_MEM -- the display simply stops.
 *
 * Allocating our own smaller buffers in internal RAM removes the bounce buffer and the copy
 * entirely, and does it before WiFi has taken its share. This is what
 * docs/display-pipeline.md always specified; the BSP just does not offer a way to configure
 * it, so the buffers are swapped afterwards through LVGL's public API.
 */
static void retarget_draw_buffers(const board_profile_t *board)
{
    lv_display_t *disp = lv_display_get_default();
    if (disp == NULL) {
        return;
    }

    size_t bytes = (size_t)board->width_px * DRAW_BUF_LINES * 2; /* RGB565 */

    void *buf1 = heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    void *buf2 = heap_caps_aligned_alloc(64, bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

    if (buf1 == NULL || buf2 == NULL) {
        /* Keep the BSP's PSRAM buffers rather than leaving the display with none. */
        free(buf1);
        free(buf2);
        ESP_LOGW(TAG, "could not allocate internal draw buffers (%u B each); "
                      "staying on PSRAM buffers", (unsigned)bytes);
        return;
    }

    lv_display_set_buffers(disp, buf1, buf2, bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);

    ESP_LOGI(TAG, "draw buffers: 2 x %u B in internal DMA memory", (unsigned)bytes);
}

/* ---------------------------------------------------------------- networking -------- */

/*
 * These run on core-0 network tasks, never on the LVGL task, so every LVGL call is wrapped
 * in the display lock (docs/architecture.md).
 */

/*
 * The face on screen was deleted over HTTP. Switch to the first remaining face that loads, else
 * the built-in one, as startup would, rather than leave a face on screen that the picker no longer
 * lists. Runs on the HTTP task with the display lock held.
 */
static void show_fallback_after_delete(const char *deleted_id)
{
    /* PSRAM, not the HTTP task's internal-RAM stack, which also rebuilds the face from here. */
    gauge_config_t     *cfg  = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM);
    gauge_store_list_t *list = heap_caps_malloc(sizeof(*list), MALLOC_CAP_SPIRAM);
    if (cfg == NULL || list == NULL) {
        free(cfg);
        free(list);
        app_ui_set_warning("Out of memory; the deleted gauge stays on screen until restart.");
        return;
    }

    char chosen[GAUGE_CONFIG_MAX_ID_LEN] = "";
    gauge_store_list(list);
    for (int i = 0; i < list->count && chosen[0] == '\0'; i++) {
        char err[GAUGE_STORE_ERR_LEN] = {0};
        if (gauge_store_load(list->ids[i], cfg, err, sizeof(err)) == ESP_OK &&
            app_ui_set_config(cfg) == ESP_OK) {
            strlcpy(chosen, list->ids[i], sizeof(chosen));
        }
    }
    free(list);

    if (chosen[0] == '\0') {
        gauge_config_builtin_default(cfg);
        if (app_ui_set_config(cfg) != ESP_OK) {
            free(cfg);
            app_ui_set_warning("Could not build a replacement; the deleted gauge stays on screen.");
            return;
        }
    }

    *s_active_cfg = *cfg;
    free(cfg);
    set_active_id(chosen);
    app_settings_set_active_gauge(chosen);
    app_settings_commit();

    char warning[128];
    if (chosen[0] != '\0') {
        snprintf(warning, sizeof(warning), "Gauge '%s' was deleted; showing '%s'.", deleted_id, chosen);
    } else {
        snprintf(warning, sizeof(warning), "Gauge '%s' was deleted; showing the built-in gauge.",
                 deleted_id);
    }
    app_ui_set_warning(warning);
    ESP_LOGW(TAG, "%s", warning);
}

static void on_config_changed(const char *id, bool deleted)
{
    ESP_LOGI(TAG, "config '%s' %s over HTTP", id, deleted ? "deleted" : "uploaded");

    if (bsp_display_lock(-1) != ESP_OK) {
        return;
    }

    bool on_screen = (strcmp(id, s_active_id) == 0);

    if (deleted && on_screen) {
        show_fallback_after_delete(id);
    }

    /* After any switch, so the picker selects what is now on screen. */
    publish_face_lists();

    /* Reload live only when the gauge on screen is the one that changed. */
    if (!deleted && on_screen) {
        /*
         * PSRAM, not the stack: this runs on the HTTP server task, whose stack is internal RAM
         * and which also has to rebuild the face from here (docs/performance.md).
         */
        gauge_config_t *cfg = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM);
        char            err[GAUGE_STORE_ERR_LEN] = {0};

        if (cfg != NULL && gauge_store_load(id, cfg, err, sizeof(err)) == ESP_OK &&
            app_ui_set_config(cfg) == ESP_OK) {
            *s_active_cfg = *cfg;
            app_ui_set_warning(err[0] != '\0' ? err : NULL);
            ESP_LOGI(TAG, "reloaded '%s' without rebooting", id);
        }
        free(cfg);
    }

    bsp_display_unlock();
}

/*
 * Runs on the network task. Only records the value: value_timer_cb() picks it up on the next UI
 * tick, so telemetry and the sensors feed the needle through one path and never fight over it.
 * Telemetry values are in the face's display unit.
 */
static void on_telemetry(const char *channel, float value)
{
    taskENTER_CRITICAL(&s_telemetry.lock);
    strlcpy(s_telemetry.channel, channel, sizeof(s_telemetry.channel));
    s_telemetry.value = value;
    s_telemetry.at_us = esp_timer_get_time();
    taskEXIT_CRITICAL(&s_telemetry.lock);
}

/* ------------------------------------------------------------ OBD Display link ------ */

/*
 * The OBD Display link (docs/networking.md, "The OBD Display link"; ADR 0015, 0018). The network
 * task records each beacon, and builds the reports from a copy of what the face shows that the LVGL
 * task refreshes, so neither side waits on the other.
 */
#define LINK_FRESH_US (5 * 1000 * 1000)
#define LINK_TICK_MS  500

static struct {
    portMUX_TYPE lock;
    net_svc_link_beacon_t beacon; /* the last one */
    int64_t      beacon_at;
    char         face[GAUGE_CONFIG_MAX_ID_LEN];
    char         want[GAUGE_CONFIG_MAX_ID_LEN];
    char         unit[GAUGE_CONFIG_MAX_UNIT_LEN];
} s_link = {.lock = portMUX_INITIALIZER_UNLOCKED};

/* Runs on the network task. */
static void on_link_beacon(const net_svc_link_beacon_t *beacon)
{
    taskENTER_CRITICAL(&s_link.lock);
    s_link.beacon    = *beacon;
    s_link.beacon_at = esp_timer_get_time();
    taskEXIT_CRITICAL(&s_link.lock);
    /* Boost's reference while beacons carry it; the zero again once they stop (sensor_hub.h). */
    if (beacon->has_baro) {
        sensor_hub_set_baro(beacon->baro);
    }
}

/* The last beacon, if one arrived in the last LINK_FRESH_US. Any task. */
static bool link_latest(net_svc_link_beacon_t *out)
{
    taskENTER_CRITICAL(&s_link.lock);
    bool fresh = s_link.beacon_at != 0 && esp_timer_get_time() - s_link.beacon_at < LINK_FRESH_US;
    *out       = s_link.beacon;
    taskEXIT_CRITICAL(&s_link.lock);
    return fresh;
}

/* The gauge's own sensor channels, in their native units (sensor_hub.h), for the display to log. */
static const char *const k_link_channels[] = {"boost", "map", "egt", "ignition", "sensor_supply",
                                              "cold_junction"};

/* Runs on the network task: what the face shows, then each sensor channel with a valid reading. */
static size_t link_report(char *buf, size_t len)
{
    char face[GAUGE_CONFIG_MAX_ID_LEN], want[GAUGE_CONFIG_MAX_ID_LEN], unit[GAUGE_CONFIG_MAX_UNIT_LEN];
    taskENTER_CRITICAL(&s_link.lock);
    memcpy(face, s_link.face, sizeof(face));
    memcpy(want, s_link.want, sizeof(want));
    memcpy(unit, s_link.unit, sizeof(unit));
    taskEXIT_CRITICAL(&s_link.lock);

    int n = snprintf(buf, len, ",\"face\":\"%s\",\"want\":\"%s\",\"unit\":\"%s\"", face, want, unit);
    if (n < 0 || (size_t)n >= len) {
        return len;
    }
    size_t used = (size_t)n;

    for (size_t i = 0; i < sizeof(k_link_channels) / sizeof(k_link_channels[0]); i++) {
        float v;
        bool  valid = false;
        if (!sensor_hub_read(k_link_channels[i], "", &v, &valid) || !valid || !isfinite(v)) {
            continue;
        }
        n = snprintf(buf + used, len - used, ",\"%s\":%.2f", k_link_channels[i], (double)v);
        if (n < 0 || (size_t)n >= len - used) {
            break; /* leave the report without the channels that did not fit */
        }
        used += (size_t)n;
    }
    return used;
}

/*
 * On the LVGL task: hands the beacon to the UI while beacons arrive, for brightness (and takes it
 * away once they stop, so the user's own brightness comes back), and refreshes the face copy.
 */
static void link_timer_cb(lv_timer_t *t)
{
    (void)t;
    char face[GAUGE_CONFIG_MAX_ID_LEN], want[GAUGE_CONFIG_MAX_ID_LEN], unit[GAUGE_CONFIG_MAX_UNIT_LEN];
    net_svc_json_safe(face, sizeof(face), s_active_id);
    net_svc_json_safe(want, sizeof(want), s_active_cfg->source.channel);
    net_svc_json_safe(unit, sizeof(unit), s_active_cfg->source.unit);

    taskENTER_CRITICAL(&s_link.lock);
    memcpy(s_link.face, face, sizeof(face));
    memcpy(s_link.want, want, sizeof(want));
    memcpy(s_link.unit, unit, sizeof(unit));
    taskEXIT_CRITICAL(&s_link.lock);

    net_svc_link_beacon_t    b;
    app_settings_dim_input_t in = {.linked = link_latest(&b), .bright = -1, .lights = -1, .night = -1};
    if (in.linked) {
        in.bright     = b.bright;
        in.has_dimmer = b.has_dimmer;
        in.dimmer     = b.dimmer;
        in.lights     = b.lights;
        in.night      = b.night;
    }
    app_ui_set_link(&in);

    app_ui_boost_alarm_t boost = APP_UI_BOOST_ALARM_NONE;
    if (in.linked && b.boost_alarm != NET_SVC_BOOST_ALARM_NONE) {
        boost = b.boost_alarm == NET_SVC_BOOST_ALARM_OVER ? APP_UI_BOOST_ALARM_OVER : APP_UI_BOOST_ALARM_UNDER;
    }
    app_ui_set_boost_alarm(boost);
    net_svc_set_panel_level(app_ui_panel_level());
}

/*
 * Firmware updates from the settings page. The firmware line is the control: a tap checks, and
 * once a newer release is known, a tap arms the install and a second tap within a few seconds
 * starts it. Two taps because installing restarts the gauge. Runs on the LVGL task.
 */
#define UPDATE_CONFIRM_MS 4000

static int64_t s_update_armed_until_us;

static void update_status_refresh(void)
{
    net_svc_update_status_t u;
    net_svc_update_get_status(&u);
    net_svc_status_t net;
    net_svc_get_status(&net);

    bool armed = esp_timer_get_time() < s_update_armed_until_us;
    char text[96];

    switch (u.state) {
    case NET_SVC_UPDATE_CHECKING:
        snprintf(text, sizeof(text), "Checking for updates...");
        break;
    case NET_SVC_UPDATE_UP_TO_DATE:
        if (u.latest[0] == '\0') {
            snprintf(text, sizeof(text), "No releases yet\nTap to check again");
        } else {
            snprintf(text, sizeof(text), "Up to date (latest %s)\nTap to check again", u.latest);
        }
        break;
    case NET_SVC_UPDATE_AVAILABLE:
        snprintf(text, sizeof(text), armed ? "Tap again to install %s" : "%s available\nTap to install",
                 u.latest);
        break;
    case NET_SVC_UPDATE_DOWNLOADING:
        snprintf(text, sizeof(text), "Downloading %s  %u%%", u.target, (unsigned)u.progress);
        break;
    case NET_SVC_UPDATE_RECEIVING:
        snprintf(text, sizeof(text), "Receiving %s  %u%%", u.target, (unsigned)u.progress);
        break;
    case NET_SVC_UPDATE_INSTALLING:
        snprintf(text, sizeof(text), "Installing %s  %u%%", u.target, (unsigned)u.progress);
        break;
    case NET_SVC_UPDATE_REBOOTING:
        snprintf(text, sizeof(text), "Installed. Restarting...");
        break;
    case NET_SVC_UPDATE_FAILED:
        snprintf(text, sizeof(text), "Update failed: %s\nTap to retry", u.message);
        break;
    case NET_SVC_UPDATE_IDLE:
    default:
        snprintf(text, sizeof(text), "Tap to check for updates");
        break;
    }

    /* Nothing that needs the network can start without it; say so instead of "tap to ...". */
    bool idle_state = u.state == NET_SVC_UPDATE_IDLE || u.state == NET_SVC_UPDATE_UP_TO_DATE ||
                      u.state == NET_SVC_UPDATE_AVAILABLE || u.state == NET_SVC_UPDATE_FAILED;
    if (idle_state && net.state != NET_SVC_CONNECTED) {
        snprintf(text, sizeof(text), "Updates need WiFi");
    }

    app_ui_set_update_status(text);
}

static void on_firmware_tap(void)
{
    net_svc_update_status_t u;
    net_svc_update_get_status(&u);

    if (u.state == NET_SVC_UPDATE_AVAILABLE) {
        if (esp_timer_get_time() < s_update_armed_until_us) {
            s_update_armed_until_us = 0;
            if (net_svc_update_install() != ESP_OK) {
                ESP_LOGW(TAG, "update install refused");
            }
        } else {
            s_update_armed_until_us = esp_timer_get_time() + (int64_t)UPDATE_CONFIRM_MS * 1000;
        }
    } else if (net_svc_update_check() != ESP_OK) {
        ESP_LOGW(TAG, "update check refused (no connection, or busy)");
    }
    update_status_refresh();
}

/*
 * The full-screen update display, for both ways an image arrives: pushed to POST /api/ota (the OBD
 * Display updates gauges that way) and the GitHub install. net_svc publishes the state; this draws
 * it, on the LVGL task. A failure stays up for a few seconds, then the screen goes back to what it
 * covered; the running firmware is untouched.
 */
#define UPDATE_SCREEN_TICK_MS 200
#define UPDATE_FAIL_SHOW_MS   5000

static void update_screen_timer_cb(lv_timer_t *t)
{
    (void)t;
    static bool    shown;
    static int64_t fail_until_us;

    net_svc_update_status_t u;
    net_svc_update_get_status(&u);

    const char *phase = NULL;
    switch (u.state) {
    case NET_SVC_UPDATE_RECEIVING:   phase = "Receiving";   break;
    case NET_SVC_UPDATE_DOWNLOADING: phase = "Downloading"; break;
    case NET_SVC_UPDATE_INSTALLING:  phase = "Installing";  break;
    case NET_SVC_UPDATE_REBOOTING:   phase = "Restarting...";  break;
    default:                         break;
    }

    char detail[2 * NET_SVC_UPDATE_MESSAGE_LEN];
    if (phase != NULL) {
        fail_until_us = 0;
        shown         = true;
        bool restarting = u.state == NET_SVC_UPDATE_REBOOTING;
        snprintf(detail, sizeof(detail), "%s\n%s", phase, u.target);
        app_ui_show_update("UPDATING FIRMWARE", detail, restarting ? 100 : u.progress, false);
        return;
    }

    if (shown && u.state == NET_SVC_UPDATE_FAILED) {
        int64_t now = esp_timer_get_time();
        if (fail_until_us == 0) {
            fail_until_us = now + (int64_t)UPDATE_FAIL_SHOW_MS * 1000;
            snprintf(detail, sizeof(detail), "%s", u.message[0] ? u.message : "unknown error");
            app_ui_show_update("UPDATE FAILED", detail, -1, true);
        }
        if (now < fail_until_us) {
            return;
        }
    }

    if (shown) {
        shown         = false;
        fail_until_us = 0;
        app_ui_hide_update();
    }
}

/* Keeps the settings page's network and update lines current. Runs on the LVGL task. */
static void network_status_timer_cb(lv_timer_t *t)
{
    (void)t;

    net_svc_status_t net;
    net_svc_get_status(&net);

    char detail[144] = {0};

    switch (net.state) {
    case NET_SVC_CONNECTED: {
        /* A line each: the round panel is too narrow to wrap "ip (host.local)" gracefully. */
        int n = snprintf(detail, sizeof(detail), "%s\n%s\n%s.local", net.ssid, net.ip, net.hostname);
        /* Whether the OBD Display's beacons arrive, and from where (ADR 0018). */
        net_svc_link_beacon_t b;
        if (n > 0 && (size_t)n < sizeof(detail)) {
            if (link_latest(&b)) {
                snprintf(detail + n, sizeof(detail) - (size_t)n, "\nOBD Display %u.%u.%u.%u",
                         b.src[0], b.src[1], b.src[2], b.src[3]);
            } else {
                snprintf(detail + n, sizeof(detail) - (size_t)n, "\nOBD Display not heard");
            }
        }
        break;
    }
    case NET_SVC_AP_MODE:
        snprintf(detail, sizeof(detail), "Join '%s'\nthen open %s", net.ssid, net.ip);
        break;
    case NET_SVC_CONNECTING:
        snprintf(detail, sizeof(detail), "%s", net.ssid);
        break;
    case NET_SVC_DISABLED:
        if (net.start_err != ESP_OK) {
            /* Startup failed (app_main retries it): say why instead of a bare "off". */
            snprintf(detail, sizeof(detail), "WiFi did not start\n%s", esp_err_to_name(net.start_err));
        }
        break;
    case NET_SVC_FAILED:
    default:
        break;
    }

    app_ui_set_network_status(net_svc_state_str(net.state), detail);
    update_status_refresh();
}

/* ------------------------------------------------------------- remote control ---- */

#if CONFIG_AI_GAUGE_REMOTE_CONTROL

/* The HTTP task's side of GET /api/screenshot; app_ui renders on the LVGL task. */
static esp_err_t on_screenshot(net_svc_image_t *out)
{
    app_ui_image_t img;
    ESP_RETURN_ON_ERROR(app_ui_screenshot(&img), TAG, "screenshot");
    *out = (net_svc_image_t){
        .width  = img.width,
        .height = img.height,
        .stride = img.stride,
        .rgb565 = img.rgb565,
        .handle = img.handle,
    };
    return ESP_OK;
}

static void on_screenshot_release(net_svc_image_t *img)
{
    app_ui_image_t ui = {.handle = img->handle};
    app_ui_screenshot_free(&ui);
}

static int32_t clamp_i32(int32_t v, int32_t lo, int32_t hi)
{
    return (v < lo) ? lo : (v > hi) ? hi : v;
}

#define GESTURE_TAP_MS   80
#define GESTURE_LONG_MS  1000 /* comfortably past LVGL's 400 ms long-press threshold */
#define GESTURE_SWIPE_MS 300

/* POST /api/input: fill in the defaults, then play it. Blocks the HTTP task until it is done. */
static esp_err_t on_gesture(const net_svc_gesture_t *g)
{
    const board_profile_t *board = board_profile_get();
    const int32_t          w     = board->width_px;
    const int32_t          h     = board->height_px;

    app_ui_gesture_t ui = {
        .x1 = g->has_start ? g->x1 : w / 2,
        .y1 = g->has_start ? g->y1 : h / 2,
    };
    ui.x2 = ui.x1;
    ui.y2 = ui.y1;

    switch (g->type) {
    case NET_SVC_GESTURE_TAP:
        ui.duration_ms = g->ms ? g->ms : GESTURE_TAP_MS;
        break;
    case NET_SVC_GESTURE_LONG_PRESS:
        ui.duration_ms = g->ms ? g->ms : GESTURE_LONG_MS;
        break;
    case NET_SVC_GESTURE_SWIPE:
    default: {
        ui.duration_ms = g->ms ? g->ms : GESTURE_SWIPE_MS;
        /* A named swipe travels 60% of the panel, well past the tileview's threshold. */
        const int32_t dx = w * 3 / 10, dy = h * 3 / 10;
        switch (g->dir) {
        case 'u': ui.y1 += dy; ui.y2 = ui.y1 - 2 * dy; break;
        case 'd': ui.y1 -= dy; ui.y2 = ui.y1 + 2 * dy; break;
        case 'l': ui.x1 += dx; ui.x2 = ui.x1 - 2 * dx; break;
        case 'r': ui.x1 -= dx; ui.x2 = ui.x1 + 2 * dx; break;
        default:  ui.x2 = g->x2; ui.y2 = g->y2; break;
        }
        break;
    }
    }

    /* Keep every point on the panel: LVGL takes an off-screen point at face value. */
    ui.x1 = clamp_i32(ui.x1, 0, w - 1);
    ui.y1 = clamp_i32(ui.y1, 0, h - 1);
    ui.x2 = clamp_i32(ui.x2, 0, w - 1);
    ui.y2 = clamp_i32(ui.y2, 0, h - 1);
    return app_ui_remote_gesture(&ui);
}

#endif /* CONFIG_AI_GAUGE_REMOTE_CONTROL */

/* Runs on the LVGL task, from the settings page's confirmed "Reset network" button. */
static void on_network_reset(void)
{
    esp_err_t err = net_svc_forget_credentials();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "network reset failed: %s", esp_err_to_name(err));
    }
    /* network_status_timer_cb shows the setup-network instructions within a second. */
}

/*
 * Runs on the LVGL task, from System's confirmed "Restart" or "Factory reset". A factory reset
 * erases the whole NVS partition: settings, calibration, face picks and WiFi credentials (ours and
 * the WiFi driver's). Faces live on LittleFS and are kept.
 */
static void on_restart(bool factory_reset)
{
    if (factory_reset) {
        ESP_LOGW(TAG, "factory reset: erasing NVS");
        esp_err_t err = nvs_flash_erase(); /* de-initialises the partition first */
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "NVS erase failed: %s", esp_err_to_name(err));
        }
    } else {
        /* Anything a page changed and has not yet written (no-ops when nothing is pending). */
        app_settings_commit();
        sensor_hub_save_cal();
    }
    ESP_LOGW(TAG, "restarting from the settings UI");
    esp_restart();
}

/* ---------------------------------------------------- settings over HTTP ------- */

/* POST /api/settings's face pick, with the display lock held: as the gauge's picker, then the list follows. */
static void remote_select_face(const char *id)
{
    on_gauge_selected(id);
    publish_face_lists();
}

static const char *remote_active_face(void) { return s_active_id; }
static const char *remote_active_channel(void) { return s_active_cfg->source.channel; }

/* POST /api/restart, on the HTTP task once its reply has gone. */
static void remote_restart(void) { on_restart(false); }

/* Why the chip last reset. A brownout reports itself here, which makes power problems visible
 * instead of looking like a flaky USB connection. */
static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:  return "power-on";
    case ESP_RST_SW:       return "software";
    case ESP_RST_PANIC:    return "panic";
    case ESP_RST_INT_WDT:  return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT:      return "other watchdog";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_USB:      return "USB";
    case ESP_RST_JTAG:     return "JTAG";
    case ESP_RST_DEEPSLEEP:return "deep sleep";
    default:               return "unknown";
    }
}

/*
 * Confirm a freshly installed OTA image only once it has run healthily for a while.
 *
 * Confirming as soon as the UI was built proved too early. A test image that panicked a few
 * hundred milliseconds later, during audio start-up, had already confirmed itself, so the
 * bootloader never rolled it back and the board boot-looped until it was reflashed over USB.
 * Waiting until startup has finished and the system has stayed up means a crash anywhere in
 * that window leaves the image unconfirmed, and the bootloader reverts on the next boot.
 */
#define OTA_CONFIRM_AFTER_MS 15000

static void ota_confirm_timer_cb(void *arg)
{
    (void)arg;
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "running image confirmed after %d s", OTA_CONFIRM_AFTER_MS / 1000);
    } else if (err != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(TAG, "could not confirm the running image: %s", esp_err_to_name(err));
    }
}

/* ------------------------------------------------------------- UI watchdog -------- */

/*
 * Catches the LVGL task blocking forever. That has been seen on hardware: the panel showed
 * white and green noise and every LVGL timer, the perf report included, stopped. The task
 * watchdog cannot see it, because a blocked task leaves the idle tasks free to run.
 *
 * A heartbeat timer on the LVGL task bumps a counter; an esp_timer, which does not depend on
 * the LVGL task, checks it. If it stalls, log the memory state and abort. The core dump then
 * shows where every task was waiting, and the reboot recovers a gauge that would otherwise
 * stay dead until the ignition was cycled.
 *
 * Longest legitimate stall measured is a face rebuild under the display lock, ~80ms
 * (docs/performance.md), so the limit is far above anything real.
 */
#define UI_HEARTBEAT_MS   100
#define UI_STALL_LIMIT_MS 5000

static volatile uint32_t s_ui_heartbeat;
static TaskHandle_t      s_ui_task;

static void ui_heartbeat_cb(lv_timer_t *t)
{
    (void)t;
    s_ui_task = xTaskGetCurrentTaskHandle();
    s_ui_heartbeat++;
}

static void ui_watchdog_cb(void *arg)
{
    (void)arg;
    static uint32_t last_beat;
    static uint32_t stalled_ms;

    uint32_t beat = s_ui_heartbeat;
    if (beat != last_beat) {
        last_beat  = beat;
        stalled_ms = 0;
        return;
    }

    stalled_ms += 1000;
    if (stalled_ms < UI_STALL_LIMIT_MS) {
        return;
    }

    ESP_LOGE(TAG, "UI stalled for %" PRIu32 " ms: LVGL task '%s' state %d",
             stalled_ms, s_ui_task ? pcTaskGetName(s_ui_task) : "?",
             s_ui_task ? (int)eTaskGetState(s_ui_task) : -1);
    ESP_LOGE(TAG, "internal free %u B (lowest %u B), largest DMA block %u B, PSRAM free %u KB",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    abort();
}

static void ui_watchdog_start(void)
{
    lv_timer_create(ui_heartbeat_cb, UI_HEARTBEAT_MS, NULL);

    const esp_timer_create_args_t args = {.callback = ui_watchdog_cb, .name = "ui_watchdog"};
    esp_timer_handle_t            timer = NULL;
    if (esp_timer_create(&args, &timer) != ESP_OK ||
        esp_timer_start_periodic(timer, 1000 * 1000) != ESP_OK) {
        ESP_LOGW(TAG, "UI watchdog not started");
    }
}

/* ------------------------------------------------------------------- startup -------- */

/* Runs after every refresh; only the first does anything. */
static void first_frame_cb(lv_event_t *e)
{
    (void)e;
    panel_gate_open();
}

/*
 * Wait, briefly, until the rear board's ADC has produced a conversion. The first probe runs on the
 * sensor task's first tick, a second before this is called, so by now SEARCHING means no board
 * (the bench, or a fault): nothing to wait for. ONLINE with no samples yet is the only case that
 * waits. The cap stops a board that answers but never converts from holding the splash up.
 */
static void wait_for_first_reading(void)
{
    sensor_hub_snapshot_t *snap = heap_caps_malloc(sizeof(*snap), MALLOC_CAP_SPIRAM);
    if (snap == NULL) {
        return;
    }
    int64_t start = esp_timer_get_time();
    for (;;) {
        sensor_hub_get_snapshot(snap);
        if (snap->state != SENSOR_HUB_ONLINE || snap->samples > 0) {
            break;
        }
        if (esp_timer_get_time() - start >= (int64_t)FIRST_READING_MAX_MS * 1000) {
            ESP_LOGW(TAG, "sensor board online but no ADC reading after %d ms", FIRST_READING_MAX_MS);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGI(TAG, "sensors %s (%" PRIu32 " MAP samples) after %" PRId64 " ms wait",
             sensor_hub_state_str(snap->state), snap->samples, (esp_timer_get_time() - start) / 1000);
    free(snap);
}

void app_main(void)
{
    ESP_LOGW(TAG, "reset reason: %s", reset_reason_str(esp_reset_reason()));

    /* NVS backs both WiFi credentials and user settings, so it comes up first. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    app_settings_init();

    /* Non-fatal by design: the built-in face covers an unusable filesystem. */
    gauge_store_init();

    s_active_cfg = heap_caps_calloc(1, sizeof(*s_active_cfg), MALLOC_CAP_SPIRAM);
    if (s_active_cfg == NULL) {
        /* No PSRAM means no face buffer either, so there is nothing useful to fall back to. */
        ESP_LOGE(TAG, "no PSRAM for the active gauge config");
        return;
    }

    const board_profile_t *board = board_profile_get();
    ESP_LOGI(TAG, "board: %s (%" PRIu16 "x%" PRIu16 ", %" PRIu8 " Hz)",
             board->name, board->width_px, board->height_px, board->refresh_hz);

    char        warning[128] = {0};
    const char *loaded_id    = load_initial_config(warning, sizeof(warning));
    set_active_id(loaded_id != NULL ? loaded_id : "");

    ESP_LOGI(TAG, "config '%s' (%s): channel=%s range=%.1f..%.1f %s warnings=%" PRIu16,
             s_active_cfg->id, loaded_id ? "storage" : "built-in", s_active_cfg->source.channel,
             (double)s_active_cfg->source.min, (double)s_active_cfg->source.max,
             s_active_cfg->source.unit, s_active_cfg->warning_count);

    /* Brings up the CO5300 QSPI panel, CST9217 touch and the LVGL port. */
    bsp_display_start();
    bsp_display_brightness_set(app_settings_get()->brightness);

    /*
     * -1 blocks indefinitely. The BSP declares this as uint32_t but forwards it to an
     * int32_t parameter, so -1 round-trips to "wait forever" -- passing 0 means "do not
     * wait" and fails immediately, which then corrupts LVGL state from the wrong task.
     */
    esp_err_t lock_err = bsp_display_lock(-1);
    if (lock_err != ESP_OK) {
        ESP_LOGE(TAG, "could not take the LVGL lock: %s", esp_err_to_name(lock_err));
        return;
    }

    /* Before anything draws, and before WiFi claims its share of internal memory. */
    retarget_draw_buffers(board);

    /* Covers the UI build below, and hands over to the dial when its animation ends. */
    if (app_ui_splash_show() != ESP_OK) {
        ESP_LOGW(TAG, "no boot splash; going straight to the dial");
    }
    /* The panel stays dark until this first frame is on it, instead of flashing white. */
    lv_display_add_event_cb(lv_display_get_default(), first_frame_cb, LV_EVENT_REFR_READY, NULL);

    int64_t t0 = esp_timer_get_time();
    err = app_ui_create(s_active_cfg, board);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "app_ui_create failed: %s", esp_err_to_name(err));
        bsp_display_unlock();
        return;
    }
    ESP_LOGI(TAG, "UI built in %" PRId64 " ms", (esp_timer_get_time() - t0) / 1000);


    publish_face_lists();
    app_ui_set_gauge_selected_cb(on_gauge_selected);
    app_ui_set_reading_selected_cb(on_reading_selected);
    app_ui_set_gauge_step_cb(on_gauge_step);
    app_ui_set_network_reset_cb(on_network_reset);
    app_ui_set_restart_cb(on_restart);
    app_ui_set_firmware_tap_cb(on_firmware_tap);
#if CONFIG_AI_GAUGE_REMOTE_CONTROL
    if (app_ui_remote_start() != ESP_OK) {
        ESP_LOGW(TAG, "remote input unavailable");
    }
#endif

    if (warning[0] != '\0') {
        ESP_LOGW(TAG, "%s", warning);
        app_ui_set_warning(warning);
    }

    lv_timer_create(value_timer_cb, VALUE_TICK_MS, NULL);
    lv_timer_create(engine_timer_cb, ENGINE_TICK_MS, NULL);
    lv_timer_create(link_timer_cb, LINK_TICK_MS, NULL);
#if CONFIG_AI_GAUGE_SIMULATED_SOURCE
    ESP_LOGW(TAG, "the needle sweeps SIMULATED values until a sensor board answers");
#endif

    ESP_ERROR_CHECK(gauge_perf_attach(NULL));

#if CONFIG_AI_GAUGE_BENCH_TRANSITION
    lv_timer_create(bench_timer_cb, 1200, NULL);
    ESP_ERROR_CHECK(gauge_perf_start_reporting(5000, "tile transition"));
    ESP_LOGW(TAG, "transition benchmark active; the display will flip tiles continuously");
#else
    ESP_ERROR_CHECK(gauge_perf_start_reporting(5000, "needle sweep"));
#endif

    lv_timer_create(network_status_timer_cb, 1000, NULL);
    lv_timer_create(update_screen_timer_cb, UPDATE_SCREEN_TICK_MS, NULL);

    ui_watchdog_start();

    bsp_display_unlock();


    /*
     * Sensors after the face is on screen (docs/architecture.md, Startup). The task's stack is in
     * PSRAM, so this costs WiFi almost no internal memory. A missing board is not a failure: the
     * task keeps probing for one.
     */
    if (board->sensor_i2c_port >= 0) {
        const sensor_hub_bus_t sensor_bus = {
            .i2c_port   = board->sensor_i2c_port,
            .sda_gpio   = board->sensor_sda_gpio,
            .scl_gpio   = board->sensor_scl_gpio,
            .alert_gpio = board->sensor_alert_gpio,
            .scl_hz     = board->sensor_i2c_hz,
        };
        if (sensor_hub_start(&sensor_bus) != ESP_OK) {
            ESP_LOGE(TAG, "sensor hub failed to start; the gauge continues without sensors");
        }
    }


    /*
     * Networking starts last and never blocks the display: by this point the gauge is on
     * screen. Starting WiFi before building the UI was tried and was worse, not better -- WiFi
     * initialised 4 of its static RX buffers instead of 5 (docs/performance.md).
     *
     * Wait for the first frames first. Measured: starting WiFi ~80ms after the UI unlock failed
     * intermittently ("Expected to init 6 rx buffer, actual is 5") -- the first full-screen
     * render's transient allocations were still live. Audio initialisation used to supply this
     * pause by accident; since it was removed, the pause is explicit. The boot splash is up by
     * now, but only its underline is moving, so frames are as small as the needle's.
     */
    vTaskDelay(pdMS_TO_TICKS(NET_START_SETTLE_MS));

    const settings_api_hooks_t settings_hooks = {
        .select_face    = remote_select_face,
        .select_reading = on_reading_selected,
        .active_face    = remote_active_face,
        .active_channel = remote_active_channel,
    };
    settings_api_init(&settings_hooks);

    const net_svc_callbacks_t net_cb = {
        .on_config_changed = on_config_changed,
        .on_telemetry      = on_telemetry,
        .on_link_beacon    = on_link_beacon,
        .link_report       = link_report,
        .settings_get      = settings_api_get,
        .settings_set      = settings_api_set,
        .restart           = remote_restart,
#if CONFIG_AI_GAUGE_REMOTE_CONTROL
        .screenshot         = on_screenshot,
        .screenshot_release = on_screenshot_release,
        .gesture            = on_gesture,
#endif
    };
    bool net_ok = (net_svc_start(&net_cb) == ESP_OK);
    if (!net_ok) {
        ESP_LOGE(TAG, "networking failed to start; the gauge continues without it");
    }

    /*
     * The splash hands over to the dial once the sensors are reading, so the gauge opens on live
     * values. Not before WiFi has initialised either: the hand-over redraws the whole screen,
     * which must not overlap WiFi claiming its buffers (above).
     */
    wait_for_first_reading();
    app_ui_splash_release();

    /*
     * A failed start is retried here, after the splash has handed over, so the dial is never held
     * up by it. Each try repeats only the steps that failed (net_svc_start()).
     */
    for (int i = 1; !net_ok && i <= NET_START_RETRIES; i++) {
        vTaskDelay(pdMS_TO_TICKS(NET_START_RETRY_MS));
        net_ok = (net_svc_start(NULL) == ESP_OK);
        ESP_LOGW(TAG, "networking start, retry %d of %d: %s", i, NET_START_RETRIES,
                 net_ok ? "started" : "failed");
    }

    /* The HTTP server can fail on its own, short of memory for its task, with WiFi up without it. */
    bool http_ok = net_ok && net_svc_ensure_http() == ESP_OK;
    for (int i = 1; net_ok && !http_ok && i <= HTTP_START_RETRIES; i++) {
        vTaskDelay(pdMS_TO_TICKS(NET_START_RETRY_MS));
        http_ok = net_svc_ensure_http() == ESP_OK;
        ESP_LOGW(TAG, "HTTP server start, retry %d of %d: %s", i, HTTP_START_RETRIES,
                 http_ok ? "started" : "failed");
    }

    /* Last thing at startup: arm the delayed confirmation (see ota_confirm_timer_cb). */
    const esp_timer_create_args_t confirm_args = {.callback = ota_confirm_timer_cb, .name = "ota_confirm"};
    esp_timer_handle_t            confirm_timer = NULL;
    /*
     * An image whose networking or HTTP server failed to start, retries included, cannot be
     * updated remotely, so it must not confirm itself: leaving it unconfirmed lets the bootloader return to the previous
     * image after the next reset. A missing WiFi network does not count as a failure --
     * net_svc_start() only fails when the stack itself cannot initialise.
     */
    if (!net_ok) {
        ESP_LOGW(TAG, "not confirming this image: networking failed to start");
    } else if (!http_ok) {
        ESP_LOGW(TAG, "not confirming this image: the HTTP server failed to start");
    } else if (esp_timer_create(&confirm_args, &confirm_timer) == ESP_OK) {
        esp_timer_start_once(confirm_timer, (uint64_t)OTA_CONFIRM_AFTER_MS * 1000);
    }

    /*
     * The largest free DMA-capable block, not total free internal heap, is what predicts
     * whether the QSPI driver can still queue a transfer. Bringing WiFi up eats into it, and
     * when it runs out the display fails outright rather than merely slowing down.
     */
    ESP_LOGI(TAG, "running. internal free: %u B (largest DMA block %u B), PSRAM free: %u KB",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}
