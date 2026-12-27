/*
 * Screens and navigation. See app_ui.h.
 *
 * The dial tile is kept deliberately bare: everything on it costs frame budget every time
 * the needle moves (docs/display-pipeline.md). The settings tile is app_ui_settings.c
 * (docs/settings-ui.md).
 */

#include "app_ui.h"
#include "app_ui_priv.h"

#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_check.h"
#include "esp_log.h"

#include "bsp/display.h"

#include "app_settings.h"
#include "gauge_perf.h"

static const char *TAG = "app_ui";

/* How long a long-press shows min/max before the live readout returns. */
#define MINMAX_RECALL_MS 3000

/* A dial "tap" that moved further than this was a swipe, and must not clear the peak. */
#define TAP_SLOP_PX 20

/*
 * Rotation is done by the panel (MADCTL), not by LVGL. The BSP registers this QSPI panel with
 * the adapter as interface OTHER, for which the adapter never rotates frames -- and a hardware
 * rotation costs nothing per frame anyway. The panel is square, so LVGL's resolution does not
 * change and nothing needs rebuilding.
 *
 * LVGL is still told, purely so it maps touch input to match. Degrees in the settings are
 * clockwise; LVGL counts the other way, hence 90 <-> 270 in its column. If taps land mirrored
 * at 90 and 270 on hardware, swap the two LVGL entries.
 */
static const struct {
    bsp_display_rotation_t panel;
    lv_display_rotation_t  lvgl;
} k_rotations[APP_SETTINGS_ROTATION_COUNT] = {
    [APP_SETTINGS_ROTATION_0]   = {BSP_DISPLAY_ROTATE_0,   LV_DISPLAY_ROTATION_0},
    [APP_SETTINGS_ROTATION_90]  = {BSP_DISPLAY_ROTATE_90,  LV_DISPLAY_ROTATION_270},
    [APP_SETTINGS_ROTATION_180] = {BSP_DISPLAY_ROTATE_180, LV_DISPLAY_ROTATION_180},
    [APP_SETTINGS_ROTATION_270] = {BSP_DISPLAY_ROTATE_270, LV_DISPLAY_ROTATION_90},
};

/*
 * Frame-rate cap, as the period of LVGL's display refresh timer. Each is 1ms shorter than the
 * target's frame time: measured on hardware, the real interval runs about 1ms longer than the
 * period (the timer is serviced on 1ms ticks after the previous frame's work), so 33/22/16ms gave
 * 29.2, 43.3 and 59.2 fps -- and "60" must not land below 60. "Off" is a 1ms period: the display
 * redraws as soon as a frame is rendered and the value has moved, so the rate is set by render
 * time, faster than the 60 Hz panel can show. Measurements: docs/performance.md.
 */
static const uint32_t k_fps_cap_period_ms[APP_SETTINGS_FPS_CAP_COUNT] = {
    [APP_SETTINGS_FPS_CAP_30]       = 32,
    [APP_SETTINGS_FPS_CAP_45]       = 21,
    [APP_SETTINGS_FPS_CAP_60]       = 15,
    [APP_SETTINGS_FPS_CAP_UNCAPPED] = 1,
};

static struct {
    lv_obj_t *tileview;
    lv_obj_t *tile_gauge;
    lv_obj_t *tile_settings;
    lv_obj_t *dial;            /**< Full-size box on the dial tile holding the gauge; pixel shift moves it. */

    gauge_render_t *gauge;
    lv_obj_t       *fps_badge; /**< On the dial tile, optional. */
    app_ui_gauge_step_cb_t gauge_step_cb; /**< Swipe left/right on the dial. */

    lv_timer_t *shift_timer;   /**< Pixel shift; NULL when off. */
    uint8_t     shift_step;

    /* What the OBD Display's beacon last said (app_ui_set_link); link.linked false means none. */
    app_settings_dim_input_t link;
    app_ui_boost_alarm_t     boost_alarm;   /**< What the display's alarm says. */
    app_ui_boost_alarm_t     boost_shown;   /**< What the banner says; NONE while there is none. */
    lv_obj_t                *boost_banner;  /**< On the dial. Exists only while shown. */
    bool                     boost_face;    /**< The face on screen reads boost. */
    int                      preview_level; /**< A level the settings page is showing, or -1. */

    /* Engine-off screen, on lv_layer_top(). Exists only while shown. */
    bool        engine_running;
    lv_obj_t   *off_screen;
    lv_obj_t   *off_notice;     /**< The bouncing box. */
    lv_timer_t *off_timer;      /**< Moves it. */
    float       off_x, off_y;   /**< Box centre, relative to the panel centre. */
    float       off_vx, off_vy; /**< px per tick. */
    float       off_hw, off_hh; /**< Half the box's size. */
    uint8_t     off_hue;        /**< Border colour, changed on each bounce. */
    lv_timer_t *peek_timer;     /**< A tap shows the dial for a while; this brings the screen back. */
    lv_point_t      press_at;  /**< Where the current touch on the dial began. */

    /* Firmware update screen, on lv_layer_top() above everything. Exists only while shown. */
    lv_obj_t   *upd_screen;
    lv_obj_t   *upd_arc;
    lv_obj_t   *upd_title;
    lv_obj_t   *upd_percent;
    lv_obj_t   *upd_detail;

    gauge_render_alert_cb_t alert_cb;
    void                   *alert_cb_user;

    const board_profile_t *board;
    char unit[GAUGE_CONFIG_MAX_UNIT_LEN]; /**< The unit of the face on screen. */
} s = {.link = {.bright = -1, .lights = -1, .night = -1}, .preview_level = -1};

/* The level last written to the panel, for GET /api/status (app_ui_panel_level()). */
static volatile int s_panel_level = -1;

/* Every write to the backlight goes through here, so what the panel is at can be read back. */
static void panel_set(int percent)
{
    s_panel_level = percent;
    bsp_display_brightness_set(percent);
}

void app_ui_priv_panel_set(int percent)
{
    panel_set(percent);
}

int app_ui_panel_level(void)
{
    return s_panel_level;
}

/* ------------------------------------------------------------ shared with settings -- */

void app_ui_priv_apply_rotation(app_settings_rotation_t rotation)
{
    if ((unsigned)rotation >= APP_SETTINGS_ROTATION_COUNT) {
        return;
    }

    esp_err_t err = bsp_display_rotation_set(k_rotations[rotation].panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "panel rotation failed: %s", esp_err_to_name(err));
        return;
    }

    lv_display_set_rotation(NULL, k_rotations[rotation].lvgl);

    /* What is on the glass was drawn for the old orientation. */
    lv_obj_invalidate(lv_screen_active());
}

void app_ui_priv_apply_fps_cap(app_settings_fps_cap_t cap)
{
    lv_display_t *disp  = lv_display_get_default();
    lv_timer_t   *timer = (disp != NULL) ? lv_display_get_refr_timer(disp) : NULL;
    if (timer == NULL || (unsigned)cap >= APP_SETTINGS_FPS_CAP_COUNT) {
        return;
    }
    lv_timer_set_period(timer, k_fps_cap_period_ms[cap]);
    ESP_LOGI(TAG, "refresh period %" PRIu32 " ms", k_fps_cap_period_ms[cap]);
}

void app_ui_priv_show_fps_badge(bool show)
{
    if (s.fps_badge == NULL) {
        return;
    }
    if (show) {
        lv_obj_remove_flag(s.fps_badge, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s.fps_badge, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ------------------------------------------------------------ gauge preferences --- */

static bool unit_is(const char *unit, const char *want)
{
    return unit != NULL && strcasecmp(unit, want) == 0;
}

/*
 * The readout's number format from the user's settings and the face's unit. Pressure: "Auto" is
 * none for psi and kPa, one for bar. Temperature: whole degrees, optionally to the nearest 10.
 * Any other unit keeps the face's own formats.
 */
void app_ui_priv_apply_gauge_prefs(void)
{
    if (s.gauge == NULL) {
        return;
    }
    const app_settings_t *set  = app_settings_get();
    const char           *unit = s.unit;

    int   decimals = -1;
    float step     = 0.0f;
    if (unit_is(unit, "psi") || unit_is(unit, "kpa") || unit_is(unit, "bar")) {
        if (set->pressure_decimals == APP_SETTINGS_DECIMALS_AUTO) {
            decimals = unit_is(unit, "bar") ? 1 : 0;
        } else {
            decimals = (int)set->pressure_decimals - (int)APP_SETTINGS_DECIMALS_0;
        }
    } else if (unit_is(unit, "c") || strcmp(unit, "\xc2\xb0" "C") == 0) {
        decimals = 0;
        step     = (set->temp_step == APP_SETTINGS_TEMP_STEP_10) ? 10.0f : 0.0f;
    }
    gauge_render_set_number_format(s.gauge, decimals, step);
    gauge_render_show_peak_value(s.gauge, set->show_peak);
    gauge_render_set_trend_window(s.gauge, app_settings_trend_seconds(set->trend_window));
}

/* ------------------------------------------------------------------ pixel shift ----- */

/*
 * A slow orbit, 3 px from centre, so no edge of the static artwork sits on the same pixels for
 * long. Each step redraws the whole dial once: one dropped frame every few minutes.
 */
static const int8_t k_shift_orbit[][2] = {
    {0, 0}, {3, 0}, {2, 2}, {0, 3}, {-2, 2}, {-3, 0}, {-2, -2}, {0, -3}, {2, -2},
};
#define SHIFT_STEPS (sizeof(k_shift_orbit) / sizeof(k_shift_orbit[0]))

/*
 * The box inside the tile moves, never the tile: the tileview finds its tiles by exact position, so
 * a translated tile made lv_tileview_set_tile_by_index() find nothing and Done stopped returning to
 * the dial after the first shift step (2026-11-28).
 */
static void shift_to(uint8_t step)
{
    s.shift_step = step % SHIFT_STEPS;
    lv_obj_set_style_translate_x(s.dial, k_shift_orbit[s.shift_step][0], LV_PART_MAIN);
    lv_obj_set_style_translate_y(s.dial, k_shift_orbit[s.shift_step][1], LV_PART_MAIN);
    lv_obj_update_layout(s.dial);
    gauge_render_parent_moved(s.gauge);
    lv_obj_invalidate(s.tile_gauge);
}

static void shift_timer_cb(lv_timer_t *t)
{
    (void)t;
    /* Not while the settings tile is up: moving the tile under a finger would be odd. */
    if (app_ui_get_tile() == APP_UI_TILE_GAUGE) {
        shift_to((uint8_t)(s.shift_step + 1));
    }
}

void app_ui_priv_apply_pixel_shift(void)
{
    uint32_t period = app_settings_shift_period_ms(app_settings_get()->pixel_shift);
    if (s.shift_timer != NULL) {
        lv_timer_delete(s.shift_timer);
        s.shift_timer = NULL;
    }
    if (period == 0) {
        shift_to(0);
        return;
    }
    s.shift_timer = lv_timer_create(shift_timer_cb, period, NULL);
}

/* ------------------------------------------------------------------ engine off ------ */

/*
 * The engine-off screen: the panel nearly all black (AMOLED pixels off), and one small box saying why,
 * drifting across the round panel and bouncing off its edge like an old DVD player's logo, so no
 * pixel stays lit for long. It must be readable, so it runs at the dial's brightness (night
 * dimming included, so it is never brighter than the dial at night), capped.
 */
#define OFF_BRIGHTNESS_MAX 40     /* percent */
#define OFF_TICK_MS        50     /* 20 moves a second: smooth, and each dirties only the box */
#define OFF_SPEED_PX       1.5f   /* per tick: 30 px/s */
#define OFF_EDGE_PX        10     /* keep the box this far inside the glass */
#define OFF_PEEK_MS        60000  /* a tap shows the dial for this long */

/* Muted, night-safe border colours, one per bounce: the needle cyan, amber, the caption grey. */
static const uint32_t k_off_hues[] = {0x17caff, 0xffb000, 0x8f9aa0, 0x5ad17a};
#define OFF_HUES (sizeof(k_off_hues) / sizeof(k_off_hues[0]))

static uint8_t off_level(void)
{
    return LV_MIN(app_ui_panel_brightness(), OFF_BRIGHTNESS_MAX);
}

static void off_place(void)
{
    lv_obj_align(s.off_notice, LV_ALIGN_CENTER, (int32_t)lroundf(s.off_x), (int32_t)lroundf(s.off_y));
}

/*
 * Move one step. If a corner of the box would leave the circle, reflect the velocity about the
 * circle's normal at that corner (v' = v - 2(v.n)n) and stay put this tick.
 */
static void off_step(void)
{
    float r  = (float)(LV_MIN(s.board->width_px, s.board->height_px) / 2 - OFF_EDGE_PX);
    float nx = s.off_x + s.off_vx;
    float ny = s.off_y + s.off_vy;

    static const int8_t k_corner[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    float worst = 0.0f, cx = 0.0f, cy = 0.0f;
    for (int i = 0; i < 4; i++) {
        float x = nx + k_corner[i][0] * s.off_hw;
        float y = ny + k_corner[i][1] * s.off_hh;
        float d = sqrtf(x * x + y * y);
        if (d > r && d - r > worst) {
            worst = d - r;
            cx    = x / d;
            cy    = y / d;
        }
    }

    if (worst > 0.0f) {
        float dot = s.off_vx * cx + s.off_vy * cy;
        if (dot > 0.0f) { /* heading outwards: bounce */
            s.off_vx -= 2.0f * dot * cx;
            s.off_vy -= 2.0f * dot * cy;
            /* Keep the speed constant; reflection can only rotate it, but floats drift. */
            float sp = sqrtf(s.off_vx * s.off_vx + s.off_vy * s.off_vy);
            s.off_vx *= OFF_SPEED_PX / sp;
            s.off_vy *= OFF_SPEED_PX / sp;
            s.off_hue = (uint8_t)((s.off_hue + 1) % OFF_HUES);
            lv_obj_set_style_border_color(s.off_notice, lv_color_hex(k_off_hues[s.off_hue]),
                                          LV_PART_MAIN);
        }
        return;
    }
    s.off_x = nx;
    s.off_y = ny;
    off_place();
}

static void off_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (s.off_notice != NULL && s.board != NULL) {
        off_step();
    }
}

static void off_screen_hide(void)
{
    if (s.off_timer != NULL) {
        lv_timer_delete(s.off_timer);
        s.off_timer = NULL;
    }
    if (s.off_screen != NULL) {
        lv_obj_delete(s.off_screen);
        s.off_screen = NULL;
        s.off_notice = NULL;
        if (s.upd_screen == NULL) { /* the update screen keeps the dial hidden while it is up */
            lv_obj_remove_flag(s.tileview, LV_OBJ_FLAG_HIDDEN);
            panel_set(app_ui_panel_brightness());
        }
    }
}

static void peek_timer_cb(lv_timer_t *t);

static void off_screen_tapped_cb(lv_event_t *e)
{
    (void)e;
    off_screen_hide();
    if (s.peek_timer == NULL) {
        s.peek_timer = lv_timer_create(peek_timer_cb, OFF_PEEK_MS, NULL);
        if (s.peek_timer != NULL) {
            lv_timer_set_repeat_count(s.peek_timer, 1);
        }
    }
}

static void off_screen_show(void)
{
    /* Not over an update in progress: it shows on the next engine tick after the update screen. */
    if (s.off_screen != NULL || s.peek_timer != NULL || s.upd_screen != NULL) {
        return;
    }
    /* An opaque cover: LVGL then repaints only it where the needle moves underneath. */
    s.off_screen = lv_obj_create(lv_layer_top());
    if (s.off_screen == NULL) {
        return;
    }
    lv_obj_remove_style_all(s.off_screen);
    lv_obj_set_size(s.off_screen, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s.off_screen, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s.off_screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(s.off_screen, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s.off_screen, off_screen_tapped_cb, LV_EVENT_CLICKED, NULL);

    /* The box: a thin coloured border round two lines of text, on black. */
    s.off_notice = lv_obj_create(s.off_screen);
    if (s.off_notice != NULL) {
        lv_obj_remove_style_all(s.off_notice);
        lv_obj_remove_flag(s.off_notice, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(s.off_notice, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_style_bg_color(s.off_notice, lv_color_black(), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s.off_notice, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(s.off_notice, 2, LV_PART_MAIN);
        s.off_hue = 0;
        lv_obj_set_style_border_color(s.off_notice, lv_color_hex(k_off_hues[0]), LV_PART_MAIN);
        lv_obj_set_style_radius(s.off_notice, 12, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(s.off_notice, 16, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(s.off_notice, 10, LV_PART_MAIN);

        lv_obj_t *l = lv_label_create(s.off_notice);
        if (l != NULL) {
            lv_label_set_text(l, "DISPLAY OFF\nstart engine or\ntap screen to wake");
            lv_obj_set_style_text_font(l, &lv_font_montserrat_20, LV_PART_MAIN);
            lv_obj_set_style_text_color(l, lv_color_hex(0xb0b4b6), LV_PART_MAIN);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        }
        lv_obj_update_layout(s.off_notice);
        s.off_hw = (float)lv_obj_get_width(s.off_notice) / 2.0f;
        s.off_hh = (float)lv_obj_get_height(s.off_notice) / 2.0f;

        /* Start in the middle, heading off at an angle that will not settle into a short loop. */
        float a  = (float)lv_rand(20, 70) * 3.14159265f / 180.0f;
        s.off_x  = 0.0f;
        s.off_y  = 0.0f;
        s.off_vx = OFF_SPEED_PX * cosf(a);
        s.off_vy = OFF_SPEED_PX * sinf(a);
        off_place();
    }
    /*
     * Hide the dial underneath: the needle keeps moving, and a hidden object's invalidations are
     * dropped, so the panel then repaints only the box. Measured: 7.8% dirty, 6.2 ms per frame with
     * the dial left running under the cover.
     */
    lv_obj_add_flag(s.tileview, LV_OBJ_FLAG_HIDDEN);
    s.off_timer = lv_timer_create(off_timer_cb, OFF_TICK_MS, NULL);
    panel_set(off_level());
}

static void peek_timer_cb(lv_timer_t *t)
{
    (void)t;
    s.peek_timer = NULL; /* one-shot: LVGL deletes it after this callback */
    if (!s.engine_running && app_settings_get()->engine_off_screen) {
        off_screen_show();
    }
}

void app_ui_set_engine_running(bool running)
{
    s.engine_running = running;
    if (running || !app_settings_get()->engine_off_screen) {
        if (s.peek_timer != NULL) {
            lv_timer_delete(s.peek_timer);
            s.peek_timer = NULL;
        }
        off_screen_hide();
    } else {
        off_screen_show();
    }
}

void app_ui_priv_apply_engine_off(void)
{
    app_ui_set_engine_running(s.engine_running);
}

uint8_t app_ui_panel_brightness(void)
{
    if (s.preview_level >= 0) {
        return (uint8_t)s.preview_level;
    }
    const app_settings_t *set = app_settings_get();
    return app_settings_dim_level(set->dim_source, set->brightness, &set->dim_map, &s.link);
}

void app_ui_priv_apply_brightness(void)
{
    if (s.off_screen == NULL || s.upd_screen != NULL) {
        panel_set(app_ui_panel_brightness());
    } else {
        panel_set(off_level()); /* the engine-off screen follows the headlamps and dimmer too */
    }
}

void app_ui_priv_preview_brightness(int level)
{
    if (level >= 0) {
        level = LV_CLAMP(APP_SETTINGS_BRIGHTNESS_MIN, level, APP_SETTINGS_BRIGHTNESS_MAX);
    }
    if (level == s.preview_level) {
        return;
    }
    s.preview_level = level;
    app_ui_priv_apply_brightness();
}

const app_settings_dim_input_t *app_ui_priv_link(void)
{
    return &s.link;
}

void app_ui_set_link(const app_settings_dim_input_t *in)
{
    app_settings_dim_input_t next = {.linked = false, .bright = -1, .lights = -1, .night = -1};
    if (in != NULL && in->linked) {
        next = *in;
    }
    /* Field by field: the struct has padding, so memcmp() could see a change that is not one. */
    if (next.linked == s.link.linked && next.bright == s.link.bright &&
        next.has_dimmer == s.link.has_dimmer && next.dimmer == s.link.dimmer &&
        next.lights == s.link.lights && next.night == s.link.night) {
        return;
    }
    uint8_t before = app_ui_panel_brightness();
    s.link         = next;
    if (app_ui_panel_brightness() != before) {
        app_ui_priv_apply_brightness();
    }
}

/* --------------------------------------------------------------- boost alarm ------ */

/*
 * A solid banner between the scale's numerals and the readout, over the face's icon, which every
 * shipped boost face has there. Solid, because it has to stop the eye without reading the scale; it
 * does not flash, so it costs one repaint when it appears and one when it goes, plus the pixels
 * where the needle passes under it. Red for over, amber for under, as the dial's own zones.
 */
#define BOOST_BANNER_Y       (-72) /* centre, from the dial's centre */
#define BOOST_COLOR_OVER     0xcc2626
#define BOOST_COLOR_UNDER    0xffb000

static bool channel_is_boost(const char *channel)
{
    return strcmp(channel, "boost") == 0 || strcmp(channel, "gauge.boost") == 0 ||
           strcmp(channel, "engine.boost_pressure") == 0;
}

void app_ui_priv_apply_boost_alarm(void)
{
    bool                 on   = s.boost_face && app_settings_get()->boost_alarm;
    app_ui_boost_alarm_t want = on ? s.boost_alarm : APP_UI_BOOST_ALARM_NONE;
    if (want == s.boost_shown || s.dial == NULL) {
        return;
    }

    if (want == APP_UI_BOOST_ALARM_NONE) {
        lv_obj_delete(s.boost_banner);
        s.boost_banner = NULL;
        s.boost_shown  = want;
        return;
    }

    if (s.boost_banner == NULL) {
        s.boost_banner = lv_label_create(s.dial);
        if (s.boost_banner == NULL) {
            return; /* boost_shown is unchanged, so the next beacon tries again */
        }
        lv_obj_set_style_text_font(s.boost_banner, &lv_font_montserrat_24, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(s.boost_banner, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(s.boost_banner, 8, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(s.boost_banner, 10, LV_PART_MAIN);
        lv_obj_set_style_pad_ver(s.boost_banner, 5, LV_PART_MAIN);
        lv_obj_align(s.boost_banner, LV_ALIGN_CENTER, 0, BOOST_BANNER_Y);
    }
    bool over = want == APP_UI_BOOST_ALARM_OVER;
    lv_label_set_text(s.boost_banner, over ? "OVERBOOST" : "UNDERBOOST");
    lv_obj_set_style_bg_color(s.boost_banner, lv_color_hex(over ? BOOST_COLOR_OVER : BOOST_COLOR_UNDER),
                              LV_PART_MAIN);
    lv_obj_set_style_text_color(s.boost_banner, over ? lv_color_white() : lv_color_black(), LV_PART_MAIN);
    s.boost_shown = want;
}

void app_ui_set_boost_alarm(app_ui_boost_alarm_t alarm)
{
    s.boost_alarm = alarm;
    app_ui_priv_apply_boost_alarm();
}

/* ------------------------------------------------------------- firmware update ------ */

/*
 * The firmware update screen: black, a 270-degree progress ring round the percentage, and what is
 * happening under it. Built when an update starts and deleted when it ends, so it costs no internal
 * RAM at rest (five objects, ~1.5KB, while shown). Opaque and above the engine-off screen; it
 * swallows taps, and the dial underneath is hidden so only the ring and text are redrawn.
 */
#define UPD_COLOR_ACCENT 0x22b8ff /* the needle's cyan, as the settings pages use it */
#define UPD_COLOR_TRACK  0x1c1c22
#define UPD_COLOR_TEXT   0xf0f0f0
#define UPD_COLOR_MUTED  0x8c8c96
#define UPD_COLOR_WARN   0xffab00

static lv_obj_t *upd_label(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int32_t y)
{
    lv_obj_t *l = lv_label_create(parent);
    if (l != NULL) {
        lv_obj_set_style_text_font(l, font, LV_PART_MAIN);
        lv_obj_set_style_text_color(l, lv_color_hex(color), LV_PART_MAIN);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    }
    return l;
}

static void upd_screen_create(void)
{
    int32_t d = LV_MIN(s.board->width_px, s.board->height_px);

    s.upd_screen = lv_obj_create(lv_layer_top());
    if (s.upd_screen == NULL) {
        return;
    }
    lv_obj_remove_style_all(s.upd_screen);
    lv_obj_set_size(s.upd_screen, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s.upd_screen, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s.upd_screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(s.upd_screen, LV_OBJ_FLAG_CLICKABLE); /* nothing under it takes a tap */

    s.upd_arc = lv_arc_create(s.upd_screen);
    if (s.upd_arc != NULL) {
        int32_t size = d * 78 / 100;
        lv_obj_set_size(s.upd_arc, size, size);
        lv_obj_center(s.upd_arc);
        lv_obj_remove_flag(s.upd_arc, LV_OBJ_FLAG_CLICKABLE);
        lv_arc_set_rotation(s.upd_arc, 135);
        lv_arc_set_bg_angles(s.upd_arc, 0, 270);
        lv_arc_set_range(s.upd_arc, 0, 100);
        lv_arc_set_value(s.upd_arc, 0);
        lv_obj_set_style_arc_width(s.upd_arc, 14, LV_PART_MAIN);
        lv_obj_set_style_arc_color(s.upd_arc, lv_color_hex(UPD_COLOR_TRACK), LV_PART_MAIN);
        lv_obj_set_style_arc_width(s.upd_arc, 14, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(s.upd_arc, lv_color_hex(UPD_COLOR_ACCENT), LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(s.upd_arc, LV_OPA_TRANSP, LV_PART_KNOB);
        lv_obj_set_style_pad_all(s.upd_arc, 0, LV_PART_KNOB);
    }

    s.upd_title   = upd_label(s.upd_screen, &lv_font_montserrat_18, UPD_COLOR_MUTED, -d * 18 / 100);
    s.upd_percent = upd_label(s.upd_screen, &lv_font_montserrat_48, UPD_COLOR_TEXT, -d * 2 / 100);
    s.upd_detail  = upd_label(s.upd_screen, &lv_font_montserrat_20, UPD_COLOR_TEXT, d * 15 / 100);
    if (s.upd_detail != NULL) {
        lv_obj_set_width(s.upd_detail, d * 56 / 100);
        lv_label_set_long_mode(s.upd_detail, LV_LABEL_LONG_WRAP);
    }

    lv_obj_add_flag(s.tileview, LV_OBJ_FLAG_HIDDEN);
    /* Readable even over the engine-off screen, which dims the panel. */
    panel_set(app_ui_panel_brightness());
}

void app_ui_show_update(const char *title, const char *detail, int percent, bool failed)
{
    if (s.board == NULL) {
        return; /* before app_ui_create() */
    }
    if (s.upd_screen == NULL) {
        upd_screen_create();
        if (s.upd_screen == NULL) {
            return;
        }
    }

    if (s.upd_title != NULL) {
        lv_label_set_text(s.upd_title, title != NULL ? title : "");
        lv_obj_set_style_text_color(s.upd_title, lv_color_hex(failed ? UPD_COLOR_WARN : UPD_COLOR_MUTED),
                                    LV_PART_MAIN);
    }
    if (s.upd_percent != NULL) {
        if (percent >= 0 && !failed) {
            lv_label_set_text_fmt(s.upd_percent, "%d%%", percent > 100 ? 100 : percent);
        } else {
            lv_label_set_text(s.upd_percent, failed ? "!" : "");
        }
        lv_obj_set_style_text_color(s.upd_percent, lv_color_hex(failed ? UPD_COLOR_WARN : UPD_COLOR_TEXT),
                                    LV_PART_MAIN);
    }
    if (s.upd_detail != NULL) {
        lv_label_set_text(s.upd_detail, detail != NULL ? detail : "");
    }
    if (s.upd_arc != NULL) {
        if (percent >= 0) {
            lv_arc_set_value(s.upd_arc, percent > 100 ? 100 : percent);
        }
        lv_obj_set_style_arc_color(s.upd_arc, lv_color_hex(failed ? UPD_COLOR_WARN : UPD_COLOR_ACCENT),
                                   LV_PART_INDICATOR);
    }
}

void app_ui_hide_update(void)
{
    if (s.upd_screen == NULL) {
        return;
    }
    lv_obj_delete(s.upd_screen);
    s.upd_screen  = NULL;
    s.upd_arc     = NULL;
    s.upd_title   = NULL;
    s.upd_percent = NULL;
    s.upd_detail  = NULL;

    if (s.off_screen != NULL) {
        panel_set(off_level());
    } else {
        lv_obj_remove_flag(s.tileview, LV_OBJ_FLAG_HIDDEN);
        panel_set(app_ui_panel_brightness());
    }
}

/* ------------------------------------------------------------------ dial ------------ */

static void dial_pressed_cb(lv_event_t *e)
{
    (void)e;
    lv_indev_get_point(lv_indev_active(), &s.press_at);
}

/*
 * Tapping the dial clears the peak marker. SHORT_CLICKED, not CLICKED: LVGL sends CLICKED on
 * release after a long press too, which would clear the peak on every min/max recall.
 *
 * The dial tile does not scroll, so LVGL also reports a swipe that goes nowhere (downwards, with
 * no tile above) as a click. Found by driving the UI over HTTP: a downward swipe cleared the peak.
 * So a tap only counts if the finger stayed put.
 */
static void dial_tapped_cb(lv_event_t *e)
{
    (void)e;
    lv_point_t now;
    lv_indev_get_point(lv_indev_active(), &now);
    if (abs(now.x - s.press_at.x) > TAP_SLOP_PX || abs(now.y - s.press_at.y) > TAP_SLOP_PX) {
        return;
    }
    if (s.gauge != NULL) {
        gauge_render_reset_peak(s.gauge);
    }
}

/*
 * A sideways swipe on the dial steps to the next face showing the same reading (PX to Modern and
 * back, say). The tileview scrolls only vertically, so LVGL reports a horizontal swipe as a gesture
 * rather than a scroll. The swipe is not a tap: dial_tapped_cb() ignores a finger that moved.
 */
static void dial_gesture_cb(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (indev == NULL) {
        return;
    }
    lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir != LV_DIR_LEFT && dir != LV_DIR_RIGHT) {
        return;
    }
    lv_indev_wait_release(indev);
    if (s.gauge_step_cb != NULL) {
        s.gauge_step_cb(dir == LV_DIR_LEFT ? 1 : -1);
    }
}

/* Long-press recalls min/max; a second long-press while it is showing resets them. */
static void dial_long_pressed_cb(lv_event_t *e)
{
    (void)e;
    if (s.gauge == NULL) {
        return;
    }
    if (gauge_render_minmax_recalled(s.gauge)) {
        gauge_render_reset_minmax(s.gauge);
    }
    gauge_render_recall_minmax(s.gauge, MINMAX_RECALL_MS);
}

/* ------------------------------------------------------------------ timers ---------- */

/* Refreshes the optional badge on the dial and the live values on the settings tile. */
static void status_timer_cb(lv_timer_t *t)
{
    (void)t;

    /* Only touch the badge when it is actually visible -- it sits on the gauge tile. */
    if (s.fps_badge != NULL && !lv_obj_has_flag(s.fps_badge, LV_OBJ_FLAG_HIDDEN)) {
        gauge_perf_stats_t st;
        gauge_perf_get(&st);
        lv_label_set_text_fmt(s.fps_badge, "%.0f fps", (double)st.fps);
    }

    settings_tick(app_ui_get_tile() == APP_UI_TILE_SETTINGS);
}

static void tile_changed_cb(lv_event_t *e)
{
    (void)e;
    settings_tile_changed(app_ui_get_tile() == APP_UI_TILE_SETTINGS);
}

/* --------------------------------------------------------------------- public ------- */

esp_err_t app_ui_create(const gauge_config_t *cfg, const board_profile_t *board)
{
    ESP_RETURN_ON_FALSE(cfg && board, ESP_ERR_INVALID_ARG, TAG, "bad args");

    s.board          = board;
    s.engine_running = true;
    strlcpy(s.unit, cfg->source.unit, sizeof(s.unit));
    s.boost_face = channel_is_boost(cfg->source.channel);

    app_ui_priv_apply_rotation(app_settings_get()->rotation);
    app_ui_priv_apply_fps_cap(app_settings_get()->fps_cap);

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);

    s.tileview = lv_tileview_create(scr);
    ESP_RETURN_ON_FALSE(s.tileview != NULL, ESP_ERR_NO_MEM, TAG, "tileview failed");
    lv_obj_set_size(s.tileview, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(s.tileview, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s.tileview, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_scrollbar_mode(s.tileview, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s.tileview, tile_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* Dial at row 0, settings at row 1: swipe up from the dial, down to return. */
    s.tile_gauge    = lv_tileview_add_tile(s.tileview, 0, 0, LV_DIR_BOTTOM);
    s.tile_settings = lv_tileview_add_tile(s.tileview, 0, 1, LV_DIR_TOP);
    ESP_RETURN_ON_FALSE(s.tile_gauge && s.tile_settings, ESP_ERR_NO_MEM, TAG, "tiles failed");

    /*
     * Tiles inherit the default theme's padding and border, which shifts the content origin
     * so anything placed at (0,0) -- the full-panel face canvas included -- lands offset.
     *
     * Zero those properties individually rather than calling lv_obj_remove_style_all():
     * lv_tileview_add_tile() stores the tile's own position as a *local* style
     * (lv_pct(row * 100)), so removing all styles collapses every tile onto row 0 and
     * navigation stops working.
     */
    lv_obj_t *tiles[] = {s.tile_gauge, s.tile_settings};
    for (size_t i = 0; i < sizeof(tiles) / sizeof(tiles[0]); i++) {
        lv_obj_set_style_pad_all(tiles[i], 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(tiles[i], 0, LV_PART_MAIN);
        lv_obj_set_style_radius(tiles[i], 0, LV_PART_MAIN);
        lv_obj_set_scrollbar_mode(tiles[i], LV_SCROLLBAR_MODE_OFF);
    }
    lv_obj_remove_flag(s.tile_settings, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_remove_flag(s.tile_gauge, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s.tile_gauge, dial_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s.tile_gauge, dial_tapped_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(s.tile_gauge, dial_long_pressed_cb, LV_EVENT_LONG_PRESSED, NULL);
    /* LVGL hands a gesture up to the first ancestor that does not bubble it; stop it at the tile. */
    lv_obj_remove_flag(s.tile_gauge, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(s.tile_gauge, dial_gesture_cb, LV_EVENT_GESTURE, NULL);
    lv_obj_set_style_bg_color(s.tile_gauge, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s.tile_gauge, LV_OPA_COVER, LV_PART_MAIN);

    /*
     * The gauge lives in a full-size box on the tile, which pixel shift translates. Not clickable or
     * scrollable, so taps and swipes still reach the tile and the tileview.
     */
    s.dial = lv_obj_create(s.tile_gauge);
    ESP_RETURN_ON_FALSE(s.dial != NULL, ESP_ERR_NO_MEM, TAG, "dial box failed");
    lv_obj_remove_style_all(s.dial);
    lv_obj_set_size(s.dial, LV_PCT(100), LV_PCT(100));
    lv_obj_remove_flag(s.dial, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s.dial, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s.dial, LV_OBJ_FLAG_EVENT_BUBBLE);

    esp_err_t err = gauge_render_create(s.dial, cfg, board, &s.gauge);
    ESP_RETURN_ON_ERROR(err, TAG, "gauge_render_create failed");
    gauge_render_set_alert_cb(s.gauge, s.alert_cb, s.alert_cb_user);

    /*
     * FPS badge. Created regardless so the toggle has something to act on, but hidden by
     * default -- anything permanently on the dial tile costs frame budget on every update.
     */
    s.fps_badge = lv_label_create(s.dial);
    lv_label_set_text(s.fps_badge, "-- fps");
    lv_obj_set_style_text_font(s.fps_badge, &lv_font_montserrat_16, LV_PART_MAIN);
    lv_obj_set_style_text_color(s.fps_badge, lv_color_hex(0x00c853), LV_PART_MAIN);
    /*
     * Round panels lose their corners, so the usable width narrows sharply towards the top
     * and bottom edges. Sit the badge just below centre where the panel is at its widest and
     * the face is otherwise empty.
     */
    lv_obj_align(s.fps_badge, LV_ALIGN_CENTER, 0, 60);
    app_ui_priv_show_fps_badge(app_settings_get()->show_fps);

    app_ui_priv_apply_gauge_prefs();
    app_ui_priv_apply_pixel_shift();

    settings_build(s.tile_settings, board, cfg);

    /* 500ms is frequent enough to feel live without dirtying the dial needlessly. */
    lv_timer_create(status_timer_cb, 500, NULL);

    lv_tileview_set_tile_by_index(s.tileview, 0, APP_UI_TILE_GAUGE, LV_ANIM_OFF);

    ESP_LOGI(TAG, "screens ready");
    return ESP_OK;
}

gauge_render_t *app_ui_get_gauge(void)
{
    return s.gauge;
}

esp_err_t app_ui_set_config(const gauge_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg != NULL, ESP_ERR_INVALID_ARG, TAG, "cfg is NULL");
    ESP_RETURN_ON_FALSE(s.tile_gauge != NULL, ESP_ERR_INVALID_STATE, TAG, "no UI");

    gauge_render_t *old_gauge   = s.gauge;
    gauge_render_t *replacement = NULL;

    /*
     * Build the replacement before destroying the old one. If it fails -- most likely on the
     * PSRAM allocation for the face -- the gauge on screen keeps working rather than the
     * driver being left with nothing.
     */
    esp_err_t err = gauge_render_create(s.dial, cfg, s.board, &replacement);
    ESP_RETURN_ON_ERROR(err, TAG, "could not build the replacement gauge");

    s.gauge = replacement;
    strlcpy(s.unit, cfg->source.unit, sizeof(s.unit));
    s.boost_face = channel_is_boost(cfg->source.channel);
    gauge_render_set_alert_cb(s.gauge, s.alert_cb, s.alert_cb_user);
    app_ui_priv_apply_gauge_prefs();
    gauge_render_parent_moved(s.gauge); /* built where the tile is now, but say so anyway */

    if (old_gauge != NULL) {
        gauge_render_destroy(old_gauge);
    }

    /* The new gauge objects were created after the badge, so lift it back on top. */
    if (s.fps_badge != NULL) {
        lv_obj_move_foreground(s.fps_badge);
    }
    app_ui_priv_apply_boost_alarm();
    if (s.boost_banner != NULL) {
        lv_obj_move_foreground(s.boost_banner);
    }

    settings_set_gauge_info(cfg);

    ESP_LOGI(TAG, "switched to gauge '%s'", cfg->id);
    return ESP_OK;
}

void app_ui_set_gauge_list(const char (*ids)[GAUGE_CONFIG_MAX_ID_LEN], int count,
                           const char *active)
{
    settings_set_gauge_list(ids, count, active);
}

void app_ui_set_gauge_selected_cb(app_ui_gauge_selected_cb_t cb)
{
    settings_set_gauge_selected_cb(cb);
}

void app_ui_set_reading_selected_cb(app_ui_reading_selected_cb_t cb)
{
    settings_set_reading_selected_cb(cb);
}

void app_ui_set_readings(const char (*channels)[GAUGE_CONFIG_MAX_ID_LEN], int count)
{
    settings_set_readings(channels, count);
}

void app_ui_set_gauge_step_cb(app_ui_gauge_step_cb_t cb)
{
    s.gauge_step_cb = cb;
}

void app_ui_set_network_reset_cb(app_ui_network_reset_cb_t cb)
{
    settings_set_network_reset_cb(cb);
}

void app_ui_set_restart_cb(app_ui_restart_cb_t cb)
{
    settings_set_restart_cb(cb);
}

void app_ui_set_firmware_tap_cb(app_ui_firmware_tap_cb_t cb)
{
    settings_set_firmware_tap_cb(cb);
}

void app_ui_set_alert_cb(gauge_render_alert_cb_t cb, void *user_data)
{
    s.alert_cb      = cb;
    s.alert_cb_user = user_data;
    if (s.gauge != NULL) {
        gauge_render_set_alert_cb(s.gauge, cb, user_data);
    }
}

void app_ui_show_tile(app_ui_tile_t tile, bool animate)
{
    if (s.tileview == NULL) {
        return;
    }
    lv_tileview_set_tile_by_index(s.tileview, 0, (uint32_t)tile,
                                  animate ? LV_ANIM_ON : LV_ANIM_OFF);
}

app_ui_tile_t app_ui_get_tile(void)
{
    if (s.tileview == NULL) {
        return APP_UI_TILE_GAUGE;
    }

    /* Derive from scroll position: the tileview reports the tile it has settled on. */
    lv_obj_t *active = lv_tileview_get_tile_active(s.tileview);
    return (active == s.tile_settings) ? APP_UI_TILE_SETTINGS : APP_UI_TILE_GAUGE;
}

void app_ui_set_network_status(const char *state, const char *detail)
{
    settings_set_network_status(state, detail);
}

void app_ui_set_update_status(const char *text)
{
    settings_set_update_status(text);
}

void app_ui_set_warning(const char *text)
{
    settings_set_warning(text);
}
