/*
 * Every setting on the gauge's settings pages, over HTTP, for the OBD Display's gauge page
 * (docs/networking.md, "Settings"). See settings_api.h.
 *
 * One flat set of fields, named the same in the reply to GET and in a POST's form: a POST may carry
 * any of them, and every field is checked before anything changes, so a bad one changes nothing.
 * What changes is applied as the gauge's own pages apply it (app_ui_settings_changed()) and saved.
 */

#include "settings_api.h"

#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "bsp/esp-bsp.h"

#include "app_settings.h"
#include "app_ui.h"
#include "gauge_config.h"
#include "gauge_store.h"
#include "net_svc.h"
#include "sensor_hub.h"

static const char *TAG = "settings_api";

static settings_api_hooks_t s_hooks;

/* Choice fields: the index is the setting's enum value. */
static const char *const k_rotation[] = {"0", "90", "180", "270"};
static const char *const k_fps_cap[]  = {"30", "45", "60", "off"};
static const char *const k_shift[]    = {"off", "1m", "3m", "10m"};
static const char *const k_dim[]      = {"off", "display", "car"};
static const char *const k_decimals[] = {"auto", "0", "1", "2"};
static const char *const k_temp[]     = {"1", "10"};
static const char *const k_trend[]    = {"30", "60", "120"};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

_Static_assert(COUNT(k_rotation) == APP_SETTINGS_ROTATION_COUNT, "rotation names");
_Static_assert(COUNT(k_fps_cap) == APP_SETTINGS_FPS_CAP_COUNT, "fps cap names");
_Static_assert(COUNT(k_shift) == APP_SETTINGS_SHIFT_COUNT, "pixel shift names");
_Static_assert(COUNT(k_dim) == APP_SETTINGS_DIM_COUNT, "dim source names");
_Static_assert(COUNT(k_decimals) == APP_SETTINGS_DECIMALS_COUNT, "decimals names");
_Static_assert(COUNT(k_temp) == APP_SETTINGS_TEMP_STEP_COUNT, "temp step names");
_Static_assert(COUNT(k_trend) == APP_SETTINGS_TREND_COUNT, "trend names");

/* The calibration's numbers, by field name (sensor_hub_cal_t). */
static const struct {
    const char *name;
    size_t      offset;
} k_cal_floats[] = {
    {"map_v_lo",     offsetof(sensor_hub_cal_t, map_v_lo)},
    {"map_v_hi",     offsetof(sensor_hub_cal_t, map_v_hi)},
    {"map_p_lo_kpa", offsetof(sensor_hub_cal_t, map_p_lo_kpa)},
    {"map_p_hi_kpa", offsetof(sensor_hub_cal_t, map_p_hi_kpa)},
    {"zero_kpa",     offsetof(sensor_hub_cal_t, zero_kpa)},
    {"boost_tau_ms", offsetof(sensor_hub_cal_t, boost_tau_ms)},
    {"egt_offset_c", offsetof(sensor_hub_cal_t, egt_offset_c)},
    {"egt_tau_ms",   offsetof(sensor_hub_cal_t, egt_tau_ms)},
    {"map_div",      offsetof(sensor_hub_cal_t, map_div)},
    {"supply_div",   offsetof(sensor_hub_cal_t, supply_div)},
    {"ignition_div", offsetof(sensor_hub_cal_t, ignition_div)},
};

static const struct {
    const char *name;
    size_t      offset;
} k_cal_bools[] = {
    {"map_gauge",   offsetof(sensor_hub_cal_t, map_gauge)},
    {"ratiometric", offsetof(sensor_hub_cal_t, ratiometric)},
    {"auto_zero",   offsetof(sensor_hub_cal_t, auto_zero)},
};

void settings_api_init(const settings_api_hooks_t *hooks)
{
    s_hooks = *hooks;
}

/* ------------------------------------------------------------------ reading ------- */

typedef struct {
    char *buf;
    size_t len, used;
} out_t;

static void put(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(out_t *o, const char *fmt, ...)
{
    if (o->used >= o->len) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(o->buf + o->used, o->len - o->used, fmt, ap);
    va_end(ap);
    o->used = (n < 0) ? o->len : o->used + (size_t)n; /* past len: the caller sees it did not fit */
}

/* The stored faces and the channel each reads, in the picker's order. PSRAM; NULL on failure. */
typedef struct {
    gauge_store_list_t ids;
    char channels[GAUGE_STORE_MAX_GAUGES][GAUGE_CONFIG_MAX_ID_LEN];
} faces_t;

static faces_t *faces_load(void)
{
    faces_t        *f   = heap_caps_calloc(1, sizeof(*f), MALLOC_CAP_SPIRAM);
    gauge_config_t *cfg = heap_caps_malloc(sizeof(*cfg), MALLOC_CAP_SPIRAM);
    if (f == NULL || cfg == NULL) {
        free(f);
        free(cfg);
        return NULL;
    }
    gauge_store_list(&f->ids);
    for (int i = 0; i < f->ids.count; i++) {
        char err[GAUGE_STORE_ERR_LEN];
        if (gauge_store_load(f->ids.ids[i], cfg, err, sizeof(err)) == ESP_OK) {
            strlcpy(f->channels[i], cfg->source.channel, GAUGE_CONFIG_MAX_ID_LEN);
        }
    }
    free(cfg);
    return f;
}

size_t settings_api_get(char *buf, size_t len)
{
    out_t o = {.buf = buf, .len = len};

    faces_t *faces = faces_load();
    char     face[GAUGE_CONFIG_MAX_ID_LEN] = "", reading[GAUGE_CONFIG_MAX_ID_LEN] = "";
    if (bsp_display_lock(-1) == ESP_OK) {
        net_svc_json_safe(face, sizeof(face), s_hooks.active_face());
        net_svc_json_safe(reading, sizeof(reading), s_hooks.active_channel());
        bsp_display_unlock();
    }

    app_settings_t set = *app_settings_get();
    const app_settings_dim_map_t *m = &set.dim_map;
    put(&o,
        "{\"brightness\":%u,\"show_fps\":%s,\"rotation\":\"%s\",\"fps_cap\":\"%s\","
        "\"pixel_shift\":\"%s\",\"engine_off_screen\":%s,\"dim_source\":\"%s\","
        "\"dim_level_dark\":%u,\"dim_level_bright\":%u,\"dim_read_dark\":%.1f,\"dim_read_bright\":%.1f,"
        "\"pressure_decimals\":\"%s\",\"temp_step\":\"%s\",\"show_peak\":%s,\"boost_alarm\":%s,\"trend\":\"%s\"",
        (unsigned)set.brightness, set.show_fps ? "true" : "false", k_rotation[set.rotation],
        k_fps_cap[set.fps_cap], k_shift[set.pixel_shift], set.engine_off_screen ? "true" : "false",
        k_dim[set.dim_source], (unsigned)m->level_dark, (unsigned)m->level_bright,
        m->dimmer_dark_x10 / 10.0, m->dimmer_bright_x10 / 10.0, k_decimals[set.pressure_decimals],
        k_temp[set.temp_step], set.show_peak ? "true" : "false", set.boost_alarm ? "true" : "false",
        k_trend[set.trend_window]);

    sensor_hub_cal_t cal;
    sensor_hub_get_cal(&cal);
    for (size_t i = 0; i < COUNT(k_cal_floats); i++) {
        float v = *(const float *)((const char *)&cal + k_cal_floats[i].offset);
        put(&o, ",\"%s\":%.4f", k_cal_floats[i].name, (double)v);
    }
    for (size_t i = 0; i < COUNT(k_cal_bools); i++) {
        bool v = *(const bool *)((const char *)&cal + k_cal_bools[i].offset);
        put(&o, ",\"%s\":%s", k_cal_bools[i].name, v ? "true" : "false");
    }

    put(&o, ",\"face\":\"%s\",\"reading\":\"%s\",\"faces\":[", face, reading);
    for (int i = 0; faces != NULL && i < faces->ids.count; i++) {
        char id[GAUGE_CONFIG_MAX_ID_LEN], ch[GAUGE_CONFIG_MAX_ID_LEN];
        net_svc_json_safe(id, sizeof(id), faces->ids.ids[i]);
        net_svc_json_safe(ch, sizeof(ch), faces->channels[i]);
        put(&o, "%s{\"id\":\"%s\",\"channel\":\"%s\"}", i > 0 ? "," : "", id, ch);
    }
    put(&o, "]}");
    free(faces);
    return o.used;
}

/* ------------------------------------------------------------------ writing ------- */

static int choice(const char *v, const char *const *names, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (strcmp(v, names[i]) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static bool parse_float(const char *v, float *out)
{
    char *end = NULL;
    float f   = strtof(v, &end);
    if (end == v || *end != '\0' || !isfinite(f)) {
        return false;
    }
    *out = f;
    return true;
}

static bool parse_bool(const char *v, bool *out)
{
    if (strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "on") == 0) {
        *out = true;
        return true;
    }
    if (strcmp(v, "0") == 0 || strcmp(v, "false") == 0 || strcmp(v, "off") == 0) {
        *out = false;
        return true;
    }
    return false;
}

/* What a POST asked for, checked, before any of it is applied. */
typedef struct {
    app_settings_t   set;
    sensor_hub_cal_t cal;
    char             face[GAUGE_CONFIG_MAX_ID_LEN];
    char             reading[GAUGE_CONFIG_MAX_ID_LEN];
    bool             zero_boost;
} staged_t;

#define BAD(...)                                \
    do {                                        \
        snprintf(msg, msg_len, __VA_ARGS__);    \
        return false;                           \
    } while (0)

/* A choice field: absent leaves *field alone. */
#define CHOICE(name, names, field, type)                                      \
    if (net_svc_form_field(form, name, v, sizeof(v))) {                       \
        int i_ = choice(v, names, COUNT(names));                              \
        if (i_ < 0) {                                                         \
            BAD("%s: '%s' is not one of its choices", name, v);               \
        }                                                                     \
        field = (type)i_;                                                     \
    }

#define BOOL(name, field)                                                     \
    if (net_svc_form_field(form, name, v, sizeof(v))) {                       \
        bool b_;                                                              \
        if (!parse_bool(v, &b_)) {                                            \
            BAD("%s: '%s' is not on or off", name, v);                        \
        }                                                                     \
        field = b_;                                                           \
    }

static bool stage(const char *form, staged_t *st, const faces_t *faces, char *msg, size_t msg_len)
{
    char  v[40];
    float f;

    CHOICE("rotation", k_rotation, st->set.rotation, app_settings_rotation_t);
    CHOICE("fps_cap", k_fps_cap, st->set.fps_cap, app_settings_fps_cap_t);
    CHOICE("pixel_shift", k_shift, st->set.pixel_shift, app_settings_shift_t);
    CHOICE("dim_source", k_dim, st->set.dim_source, app_settings_dim_source_t);
    CHOICE("pressure_decimals", k_decimals, st->set.pressure_decimals, app_settings_decimals_t);
    CHOICE("temp_step", k_temp, st->set.temp_step, app_settings_temp_step_t);
    CHOICE("trend", k_trend, st->set.trend_window, app_settings_trend_t);
    BOOL("show_fps", st->set.show_fps);
    BOOL("engine_off_screen", st->set.engine_off_screen);
    BOOL("show_peak", st->set.show_peak);
    BOOL("boost_alarm", st->set.boost_alarm);

    /* Levels and the dimmer's ends: range-checked here, as the gauge's own steppers keep them. */
    static const struct {
        const char *name;
        float       lo, hi;
    } k_ranges[] = {
        {"brightness",       APP_SETTINGS_BRIGHTNESS_MIN, APP_SETTINGS_BRIGHTNESS_MAX},
        {"dim_level_dark",   APP_SETTINGS_BRIGHTNESS_MIN, APP_SETTINGS_BRIGHTNESS_MAX},
        {"dim_level_bright", APP_SETTINGS_BRIGHTNESS_MIN, APP_SETTINGS_BRIGHTNESS_MAX},
        {"dim_read_dark",    0.0f, 100.0f},
        {"dim_read_bright",  0.0f, 100.0f},
    };
    for (size_t i = 0; i < COUNT(k_ranges); i++) {
        if (!net_svc_form_field(form, k_ranges[i].name, v, sizeof(v))) {
            continue;
        }
        if (!parse_float(v, &f) || f < k_ranges[i].lo || f > k_ranges[i].hi) {
            BAD("%s: '%s' is not between %.0f and %.0f", k_ranges[i].name, v, (double)k_ranges[i].lo,
                (double)k_ranges[i].hi);
        }
        switch (i) {
        case 0: st->set.brightness = (uint8_t)lroundf(f); break;
        case 1: st->set.dim_map.level_dark = (uint8_t)lroundf(f); break;
        case 2: st->set.dim_map.level_bright = (uint8_t)lroundf(f); break;
        case 3: st->set.dim_map.dimmer_dark_x10 = (uint16_t)lroundf(f * 10.0f); break;
        default: st->set.dim_map.dimmer_bright_x10 = (uint16_t)lroundf(f * 10.0f); break;
        }
    }

    /* Calibration: sensor_hub_set_cal() clamps each value to its sane range. */
    for (size_t i = 0; i < COUNT(k_cal_floats); i++) {
        if (!net_svc_form_field(form, k_cal_floats[i].name, v, sizeof(v))) {
            continue;
        }
        if (!parse_float(v, &f)) {
            BAD("%s: '%s' is not a number", k_cal_floats[i].name, v);
        }
        *(float *)((char *)&st->cal + k_cal_floats[i].offset) = f;
    }
    for (size_t i = 0; i < COUNT(k_cal_bools); i++) {
        BOOL(k_cal_bools[i].name, *(bool *)((char *)&st->cal + k_cal_bools[i].offset));
    }

    /* A face by id, or a reading (the face last shown for it). Either must be stored. */
    if (net_svc_form_field(form, "face", v, sizeof(v)) && v[0] != '\0') {
        bool found = false;
        for (int i = 0; faces != NULL && i < faces->ids.count; i++) {
            found = found || strcmp(faces->ids.ids[i], v) == 0;
        }
        if (!found) {
            BAD("face: no stored face is called '%s'", v);
        }
        strlcpy(st->face, v, sizeof(st->face));
    }
    if (net_svc_form_field(form, "reading", v, sizeof(v)) && v[0] != '\0') {
        bool found = false;
        for (int i = 0; faces != NULL && i < faces->ids.count; i++) {
            found = found || strcmp(faces->channels[i], v) == 0;
        }
        if (!found) {
            BAD("reading: no stored face shows '%s'", v);
        }
        strlcpy(st->reading, v, sizeof(st->reading));
    }

    BOOL("zero_boost", st->zero_boost);
    return true;
}

esp_err_t settings_api_set(const char *form, char *msg, size_t msg_len)
{
    /* PSRAM: with the face list, this is more than the HTTP task's internal-RAM stack should hold. */
    staged_t *st    = heap_caps_calloc(1, sizeof(*st), MALLOC_CAP_SPIRAM);
    faces_t  *faces = faces_load();
    if (st == NULL || faces == NULL) {
        free(st);
        free(faces);
        snprintf(msg, msg_len, "out of memory");
        return ESP_ERR_NO_MEM;
    }

    /*
     * Locked from the read of the current settings on: every field is written back, so a change made on
     * the gauge between the read and the lock would be undone.
     */
    if (bsp_display_lock(-1) != ESP_OK) {
        free(st);
        free(faces);
        snprintf(msg, msg_len, "display busy");
        return ESP_ERR_TIMEOUT;
    }
    st->set = *app_settings_get();
    sensor_hub_get_cal(&st->cal);
    sensor_hub_cal_t cal_before = st->cal;

    if (!stage(form, st, faces, msg, msg_len)) {
        bsp_display_unlock();
        ESP_LOGW(TAG, "refused: %s", msg);
        free(st);
        free(faces);
        return ESP_ERR_INVALID_ARG;
    }
    free(faces);

    app_settings_t before = *app_settings_get();
    const app_settings_t *n = &st->set;
    app_settings_set_brightness(n->brightness);
    app_settings_set_show_fps(n->show_fps);
    app_settings_set_rotation(n->rotation);
    app_settings_set_fps_cap(n->fps_cap);
    app_settings_set_pressure_decimals(n->pressure_decimals);
    app_settings_set_temp_step(n->temp_step);
    app_settings_set_show_peak(n->show_peak);
    app_settings_set_boost_alarm(n->boost_alarm);
    app_settings_set_trend_window(n->trend_window);
    app_settings_set_pixel_shift(n->pixel_shift);
    app_settings_set_engine_off_screen(n->engine_off_screen);
    app_settings_set_dim_source(n->dim_source);
    app_settings_set_dim_map(&n->dim_map);

    /* Only when it changed: a new transfer function drops the zero in use (sensor_hub.h). */
    if (memcmp(&st->cal, &cal_before, sizeof(cal_before)) != 0) {
        sensor_hub_set_cal(&st->cal);
    }
    /* A stored face can still fail to load or build; the gauge then keeps the one it has. */
    bool shown = true;
    if (st->face[0] != '\0') {
        s_hooks.select_face(st->face);
        shown = strcmp(s_hooks.active_face(), st->face) == 0;
    } else if (st->reading[0] != '\0') {
        s_hooks.select_reading(st->reading);
        shown = strcmp(s_hooks.active_channel(), st->reading) == 0;
    }
    app_ui_settings_changed(&before);
    bsp_display_unlock();

    /* Outside the lock: a flash write would hold up a frame. */
    app_settings_commit();
    sensor_hub_save_cal();

    esp_err_t result = ESP_OK;
    snprintf(msg, msg_len, "Saved");
    if (st->zero_boost) {
        result = (sensor_hub_zero_boost(msg, msg_len) == ESP_OK) ? ESP_OK : ESP_FAIL;
    }
    if (!shown) {
        result = ESP_FAIL;
        snprintf(msg, msg_len, "That face could not be shown; keeping the current one");
    }
    ESP_LOGI(TAG, "settings changed over HTTP: %s", msg);
    free(st);
    return result;
}
