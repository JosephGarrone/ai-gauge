/*
 * The settings tile. Design and rationale: docs/settings-ui.md.
 *
 * Built for a 466 px round panel on the base of an A-pillar, read at arm's length and mostly used
 * parked:
 *   - A home screen: brightness on an arc around the top rim, six large round buttons, and a pill
 *     back to the dial at the bottom, where the circle is still wide.
 *   - One page per topic. A page is built when it opens and deleted when it closes, so only one
 *     page's widgets ever exist. LVGL widgets are small mallocs, which land in internal RAM, the
 *     board's binding constraint (ADR 0009).
 *   - Night-safe: true black, dark controls, one accent. Nothing large and white.
 *   - After SETTINGS_IDLE_MS untouched, back to the dial, so a glance always finds the gauge.
 */

#include "app_ui_priv.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "bsp/display.h"

#include "gauge_perf.h"
#include "gauge_store.h"
#include "sensor_hub.h"

static const char *TAG = "app_ui_settings";

/* ------------------------------------------------------------------ look ----------- */

#define COLOR_BG        0x000000 /* AMOLED pixels off: no glow at night */
#define COLOR_SURFACE   0x1c1c22
#define COLOR_PRESSED   0x33333c
#define COLOR_TEXT      0xf0f0f0
#define COLOR_MUTED     0x8c8c96
#define COLOR_ACCENT    0x22b8ff /* the needle's cyan */
#define COLOR_ON_ACCENT 0x000000
#define COLOR_WARN      0xffab00
#define COLOR_DANGER    0xc62828
#define COLOR_GOOD      0x00c853

#define FONT_TITLE   (&lv_font_montserrat_26)
#define FONT_BODY    (&lv_font_montserrat_24)
#define FONT_CAPTION (&lv_font_montserrat_20)
#define FONT_SMALL   (&lv_font_montserrat_18)
#define FONT_ICON    (&lv_font_montserrat_32)
#define FONT_VALUE   (&lv_font_montserrat_48)

#define DEG "\xC2\xB0"

/* Geometry, for a 466 px panel; scaled from the board's width so another round panel follows. */
#define MENU_BTN      84  /* round menu buttons */
#define CONTROL_H     64  /* the shortest touch target */
#define PILL_W        184
#define PILL_H        60
#define PAGE_SIDE_PAD 56
#define PAGE_TOP_PAD  48
#define PAGE_BOTTOM   150 /* room to scroll the last row above the floating Back pill */

#define SETTINGS_IDLE_MS     30000
#define CONFIRM_MS           4000
#define SENSOR_TEXT_LEN      640
#define NETWORK_TEXT_LEN     160
#define UPDATE_TEXT_LEN      160
#define WARNING_TEXT_LEN     160

/* ------------------------------------------------------------------ calibration ---- */

/*
 * Edited with one picker and one -/+ pair rather than a row each: a row per parameter cost 24KB of
 * internal RAM when it was tried (ADR 0009).
 */
typedef enum {
    CAL_FLOAT,
    CAL_BOOL,
    CAL_OUTPUT,   /* map_v_lo and map_v_hi together, as one of k_cal_outputs */
    CAL_PRESSURE, /* kPa, shown and stepped in the unit picked on the page (k_cal_units) */
} cal_kind_t;

/*
 * A unit for the pressure range, and its - / + step at each end. Transducers are sold by nominal
 * range in bar or psi, so stepping in the unit on the label lands on it: 60 psi, not 413.7 kPa.
 */
typedef struct {
    const char *name;
    float       kpa;              /* one unit, in kPa */
    float       step_lo, step_hi; /* Pressure at min, Pressure at max */
    const char *fmt;
} cal_unit_t;

static const cal_unit_t k_cal_units[] = {
    {"bar", 100.0f,    0.1f,  0.5f,  "%.1f bar"},
    {"psi", 6.894757f, 1.0f,  5.0f,  "%.0f psi"},
    {"kPa", 1.0f,      10.0f, 50.0f, "%.0f kPa"},
};

typedef struct {
    const char *name;
    cal_kind_t  kind;
    const char *fmt; /* CAL_FLOAT: value format */
    size_t      offset;
    float       step;
    float       scale;
    const char *on, *off; /* CAL_BOOL: what true and false are called */
    bool        hi;       /* CAL_PRESSURE: the top of the range, so the coarser step */
} cal_param_t;

#define CAL_COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define CAL_F(n, f, fld, st_, sc)                                                         \
    {.name = n, .kind = CAL_FLOAT, .fmt = f, .offset = offsetof(sensor_hub_cal_t, fld),  \
     .step = st_, .scale = sc}
#define CAL_B(n, fld, t, f) \
    {.name = n, .kind = CAL_BOOL, .offset = offsetof(sensor_hub_cal_t, fld), .on = t, .off = f}
#define CAL_P(n, fld, h) \
    {.name = n, .kind = CAL_PRESSURE, .offset = offsetof(sensor_hub_cal_t, fld), .hi = h}

static const struct {
    float       v_lo, v_hi;
    const char *label;
} k_cal_outputs[] = {
    {0.5f, 4.5f, "0.5-4.5 V"},
    {0.0f, 5.0f, "0-5 V"},
};

/* The sensor first, then its fine trim, then everything else. */
static const cal_param_t k_cal_params[] = {
    {.name = "MAP output", .kind = CAL_OUTPUT},
    CAL_B("MAP reads",          map_gauge,   "Gauge", "Absolute"),
    CAL_P("Pressure at min",    map_p_lo_kpa, false),
    CAL_P("Pressure at max",    map_p_hi_kpa, true),
    CAL_B("Auto-zero at start", auto_zero,   "On", "Off"),
    CAL_F("Stored zero",        "%.1f kPa",       zero_kpa,     0.1f,   1.0f),
    CAL_F("Output at min",      "%.2f V",         map_v_lo,     0.01f,  1.0f),
    CAL_F("Output at max",      "%.2f V",         map_v_hi,     0.01f,  1.0f),
    CAL_B("Ratiometric",        ratiometric, "On", "Off"),
    CAL_F("Boost smoothing",    "%.0f ms",        boost_tau_ms, 10.0f,  1.0f),
    CAL_F("EGT offset",         "%+.1f " DEG "C", egt_offset_c, 0.5f,   1.0f),
    CAL_F("EGT smoothing",      "%.0f ms",        egt_tau_ms,   50.0f,  1.0f),
    CAL_F("MAP divider",        "%.3f",           map_div,      0.002f, 1.0f),
    CAL_F("Supply divider",     "%.3f",           supply_div,   0.002f, 1.0f),
    CAL_F("Ignition divider",   "%.3f",           ignition_div, 0.01f,  1.0f),
};
#define CAL_PARAM_COUNT CAL_COUNT(k_cal_params)

/* ------------------------------------------------------------------ state ---------- */

typedef void (*page_fn_t)(lv_obj_t *page);

static struct {
    lv_style_t btn, btn_pressed, round, caption, body, seg_main, seg_item, seg_checked, seg_pressed;
    bool       styles_ready;
} st;

/*
 * In PSRAM (CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY): only the LVGL task touches it, never
 * from an ISR or with the cache off, and the gauge ids alone are 384 bytes.
 */
EXT_RAM_BSS_ATTR static struct {
    const board_profile_t *board;
    lv_obj_t *tile;
    lv_obj_t *home;
    lv_obj_t *bright_arc;
    lv_obj_t *bright_label;
    lv_obj_t *bright_caption;
    lv_obj_t *system_icon;

    /* The open page, and the widgets on it that change. NULL when absent. */
    lv_obj_t *page;
    page_fn_t page_tick;
    page_fn_t page_back; /* a sub-page's parent, which Back reopens; NULL returns home */
    lv_obj_t *sensor_label;
    lv_obj_t *sensor_msg;
    lv_obj_t *cal_name;
    lv_obj_t *cal_value;
    lv_obj_t *cal_action; /* label of the button under - / +: "Units: bar" or "Zero boost now" */
    lv_obj_t *net_label;
    lv_obj_t *confirm_btn; /* the two-tap button waiting for its second tap; NULL when none */
    lv_obj_t *fw_label;
    lv_obj_t *perf_label;
    lv_obj_t *heap_label;
    lv_obj_t *gauge_info;
    lv_obj_t *dim_status;

    lv_timer_t *confirm_timer;
    bool        sensor_raw;
    size_t      cal_index;
    size_t      cal_unit; /* index into k_cal_units, for both ends of the pressure range */
    size_t      dim_index; /* the Car dimmer page's parameter */

    char  gauge_ids[GAUGE_STORE_MAX_GAUGES][GAUGE_CONFIG_MAX_ID_LEN];
    const char *gauge_map[2 * GAUGE_STORE_MAX_GAUGES + 1];
    int   gauge_count;
    int   gauge_active;
    char  gauge_info_text[96];

    /* The readings the stored faces show, in PSRAM: the Faces page picks one, not a face. */
    char (*readings)[GAUGE_CONFIG_MAX_ID_LEN];
    const char **reading_map;
    int          reading_count;
    char         channel[GAUGE_CONFIG_MAX_ID_LEN]; /* the reading on screen */
    app_ui_reading_selected_cb_t on_reading_selected;

    /* Text for labels that may not exist yet, handed to LVGL as static text. */
    char sensor_text[SENSOR_TEXT_LEN];
    char network_text[NETWORK_TEXT_LEN];
    char update_text[UPDATE_TEXT_LEN];
    char warning_text[WARNING_TEXT_LEN];

    app_ui_gauge_selected_cb_t on_gauge_selected;
    app_ui_network_reset_cb_t  on_network_reset;
    app_ui_restart_cb_t        on_restart;
    app_ui_firmware_tap_cb_t   on_firmware_tap;
} g;

static void cal_refresh(void);

static const char *const k_rotation_map[] ={"0" DEG, "90" DEG, "180" DEG, "270" DEG, ""};
static const char *const k_fps_map[]      = {"30", "45", "60", "Off", ""};
static const char *const k_badge_map[]    = {"Hidden", "Shown", ""};
static const char *const k_onoff_map[]    = {"Off", "On", ""};
static const char *const k_decimals_map[] = {"Auto", "0", "0.0", "0.00", ""};
static const char *const k_temp_map[]     = {"1" DEG, "10" DEG, ""};
static const char *const k_trend_map[]    = {"30 s", "60 s", "120 s", ""};
static const char *const k_shift_map[]    = {"Off", "1m", "3m", "10m", ""};
static const char *const k_dim_map[]      = {"Off", "Display", "Car", ""};

/* ------------------------------------------------------------------ helpers -------- */

static void styles_init(void)
{
    if (st.styles_ready) {
        return;
    }
    st.styles_ready = true;

    lv_style_init(&st.btn);
    lv_style_set_bg_color(&st.btn, lv_color_hex(COLOR_SURFACE));
    lv_style_set_bg_opa(&st.btn, LV_OPA_COVER);
    lv_style_set_radius(&st.btn, 20);
    lv_style_set_text_color(&st.btn, lv_color_hex(COLOR_TEXT));
    lv_style_set_text_font(&st.btn, FONT_BODY);

    lv_style_init(&st.btn_pressed);
    lv_style_set_bg_color(&st.btn_pressed, lv_color_hex(COLOR_PRESSED));

    lv_style_init(&st.round);
    lv_style_set_radius(&st.round, LV_RADIUS_CIRCLE);

    lv_style_init(&st.caption);
    lv_style_set_text_font(&st.caption, FONT_CAPTION);
    lv_style_set_text_color(&st.caption, lv_color_hex(COLOR_MUTED));

    lv_style_init(&st.body);
    lv_style_set_text_font(&st.body, FONT_BODY);
    lv_style_set_text_color(&st.body, lv_color_hex(COLOR_TEXT));

    lv_style_init(&st.seg_main);
    lv_style_set_pad_all(&st.seg_main, 0);
    lv_style_set_pad_gap(&st.seg_main, 8);
    lv_style_set_bg_opa(&st.seg_main, LV_OPA_TRANSP);
    lv_style_set_border_width(&st.seg_main, 0);

    lv_style_init(&st.seg_item);
    lv_style_set_bg_color(&st.seg_item, lv_color_hex(COLOR_SURFACE));
    lv_style_set_bg_opa(&st.seg_item, LV_OPA_COVER);
    lv_style_set_radius(&st.seg_item, 18);
    lv_style_set_text_font(&st.seg_item, FONT_BODY);
    lv_style_set_text_color(&st.seg_item, lv_color_hex(COLOR_TEXT));

    lv_style_init(&st.seg_checked);
    lv_style_set_bg_color(&st.seg_checked, lv_color_hex(COLOR_ACCENT));
    lv_style_set_text_color(&st.seg_checked, lv_color_hex(COLOR_ON_ACCENT));

    lv_style_init(&st.seg_pressed);
    lv_style_set_bg_color(&st.seg_pressed, lv_color_hex(COLOR_PRESSED));
}

/* A container with no theme styling: layout only. */
static lv_obj_t *box(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_style_t *style, const char *text)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_add_style(l, style, 0);
    lv_label_set_text(l, text);
    return l;
}

static lv_obj_t *button(lv_obj_t *parent, int32_t w, int32_t h, bool round)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_add_style(b, &st.btn, 0);
    lv_obj_add_style(b, &st.btn_pressed, LV_STATE_PRESSED);
    if (round) {
        lv_obj_add_style(b, &st.round, 0);
    }
    lv_obj_set_size(b, w, h);
    /*
     * Pages keep a tall bottom padding so their last row can scroll clear of the Back pill. With
     * scroll-on-focus, a tap on a button in that band scrolled the page and cut off its title.
     */
    lv_obj_remove_flag(b, LV_OBJ_FLAG_SCROLL_ON_FOCUS);
    return b;
}

/* A button with centred text, e.g. "Zero boost now". Returns the label. */
static lv_obj_t *text_button(lv_obj_t *parent, int32_t w, int32_t h, const char *text,
                             lv_event_cb_t cb, lv_obj_t **btn_out)
{
    lv_obj_t *b = button(parent, w, h, false);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = label(b, &st.body, text);
    lv_obj_center(l);
    if (btn_out != NULL) {
        *btn_out = b;
    }
    return l;
}

/* A segmented control: one buttonmatrix, so four choices cost one widget. */
static lv_obj_t *segmented(lv_obj_t *parent, const char *const *map, uint32_t checked,
                           lv_event_cb_t cb)
{
    lv_obj_t *bm = lv_buttonmatrix_create(parent);
    lv_obj_remove_style_all(bm);
    lv_obj_add_style(bm, &st.seg_main, 0);
    lv_obj_add_style(bm, &st.seg_item, LV_PART_ITEMS);
    lv_obj_add_style(bm, &st.seg_pressed, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_add_style(bm, &st.seg_checked, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_buttonmatrix_set_map(bm, map);
    /* CLICK_TRIG: report on release, after the button has been checked. */
    lv_buttonmatrix_set_button_ctrl_all(
        bm, (lv_buttonmatrix_ctrl_t)(LV_BUTTONMATRIX_CTRL_CHECKABLE | LV_BUTTONMATRIX_CTRL_CLICK_TRIG));
    lv_buttonmatrix_set_one_checked(bm, true);
    lv_obj_remove_flag(bm, LV_OBJ_FLAG_SCROLL_ON_FOCUS); /* see button() */
    lv_buttonmatrix_set_button_ctrl(bm, checked, LV_BUTTONMATRIX_CTRL_CHECKED);
    lv_obj_set_size(bm, LV_PCT(100), CONTROL_H);
    lv_obj_add_event_cb(bm, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return bm;
}

/* A caption above a control, left-aligned across the page's width. */
static void caption(lv_obj_t *page, const char *text)
{
    lv_obj_t *l = label(page, &st.caption, text);
    lv_obj_set_width(l, LV_PCT(100));
    lv_obj_set_style_margin_top(l, 8, 0);
}

static lv_obj_t *wrap_label(lv_obj_t *parent, const lv_style_t *style, const char *text)
{
    lv_obj_t *l = label(parent, style, text);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, LV_PCT(100));
    return l;
}

static int append(char *buf, size_t len, int used, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static int append(char *buf, size_t len, int used, const char *fmt, ...)
{
    if (used < 0 || (size_t)used >= len) {
        return used;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + used, len - (size_t)used, fmt, ap);
    va_end(ap);
    return (n < 0) ? used : used + n;
}

/* ------------------------------------------------------------------ pages ---------- */

static void home_refresh_brightness(void);
static lv_obj_t *icon_button(lv_obj_t *parent, int32_t size, const char *icon);
static lv_obj_t *row(lv_obj_t *parent);
static void open_page(const char *title, page_fn_t build, page_fn_t tick);

static void close_page(void)
{
    if (g.page == NULL) {
        return;
    }
    if (g.confirm_timer != NULL) {
        lv_timer_delete(g.confirm_timer);
        g.confirm_timer = NULL;
    }
    /* Async: this usually runs inside the Back button's own click event. */
    lv_obj_delete_async(g.page);
    g.page            = NULL;
    g.page_tick       = NULL;
    g.sensor_label    = NULL;
    g.sensor_msg      = NULL;
    g.cal_name        = NULL;
    g.cal_value       = NULL;
    g.cal_action      = NULL;
    g.net_label       = NULL;
    g.confirm_btn     = NULL;
    g.fw_label        = NULL;
    g.perf_label      = NULL;
    g.heap_label      = NULL;
    g.gauge_info      = NULL;
    g.dim_status      = NULL;
    g.page_back       = NULL;
    /* Anything a page changed and has not yet written (both are no-ops when nothing is pending). */
    app_settings_commit();
    sensor_hub_save_cal();
    /* A page may have previewed a level, or changed the brightness the arc shows. */
    app_ui_priv_preview_brightness(-1);
    home_refresh_brightness();
    lv_obj_remove_flag(g.home, LV_OBJ_FLAG_HIDDEN);
}

static void build_display(lv_obj_t *p);

static void back_clicked_cb(lv_event_t *e)
{
    (void)e;
    if (g.page_back == build_display) {
        open_page("Display", build_display, NULL);
        return;
    }
    close_page();
}

static void open_page(const char *title, page_fn_t build, page_fn_t tick)
{
    close_page();

    lv_obj_t *p = lv_obj_create(g.tile);
    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(p, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(p, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_top(p, PAGE_TOP_PAD, 0);
    lv_obj_set_style_pad_bottom(p, PAGE_BOTTOM, 0);
    lv_obj_set_style_pad_hor(p, PAGE_SIDE_PAD, 0);
    lv_obj_set_style_pad_row(p, 12, 0);
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(p, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(p, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(p, LV_SCROLLBAR_MODE_OFF);
    g.page = p;

    lv_obj_t *t = label(p, &st.body, title);
    lv_obj_set_style_text_font(t, FONT_TITLE, 0);
    lv_obj_set_style_text_color(t, lv_color_hex(COLOR_ACCENT), 0);
    lv_obj_set_style_margin_bottom(t, 6, 0);

    build(p);
    g.page_tick = tick;

    /* Floating: stays put at the bottom centre, the widest part of the circle left, as the page scrolls. */
    lv_obj_t *back = button(p, PILL_W, PILL_H, true);
    lv_obj_add_flag(back, LV_OBJ_FLAG_FLOATING);
    /* Aligned within the padded content box, so undo the bottom padding: 30 px off the rim. */
    lv_obj_align(back, LV_ALIGN_BOTTOM_MID, 0, PAGE_BOTTOM - 30);
    lv_obj_set_style_border_width(back, 2, 0);
    lv_obj_set_style_border_color(back, lv_color_hex(COLOR_PRESSED), 0);
    lv_obj_add_event_cb(back, back_clicked_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = label(back, &st.body, LV_SYMBOL_LEFT "  Back");
    lv_obj_center(bl);

    lv_obj_add_flag(g.home, LV_OBJ_FLAG_HIDDEN);
    if (tick != NULL) {
        tick(p);
    }
}

/* ---- Display ---- */

static void apply_rotation_async_cb(void *arg)
{
    app_ui_priv_apply_rotation((app_settings_rotation_t)(uintptr_t)arg);
}

static void rotation_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx >= APP_SETTINGS_ROTATION_COUNT || idx == (uint32_t)app_settings_get()->rotation) {
        return;
    }
    app_settings_set_rotation((app_settings_rotation_t)idx);
    app_settings_commit();
    /*
     * Rotating remaps touch coordinates, so LVGL sees the finger jump. Done inside this tap, the
     * buttonmatrix checked the wrong button, so wait until the tap has been handled.
     */
    lv_async_call(apply_rotation_async_cb, (void *)(uintptr_t)idx);
}

static void fps_cap_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx >= APP_SETTINGS_FPS_CAP_COUNT) {
        return;
    }
    app_settings_set_fps_cap((app_settings_fps_cap_t)idx);
    app_settings_commit();
    app_ui_priv_apply_fps_cap((app_settings_fps_cap_t)idx);
}

static void badge_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx > 1) {
        return;
    }
    app_settings_set_show_fps(idx == 1);
    app_settings_commit();
    app_ui_priv_show_fps_badge(idx == 1);
}

static void shift_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx >= APP_SETTINGS_SHIFT_COUNT) {
        return;
    }
    app_settings_set_pixel_shift((app_settings_shift_t)idx);
    app_settings_commit();
    app_ui_priv_apply_pixel_shift();
}

static void engine_off_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx > 1) {
        return;
    }
    app_settings_set_engine_off_screen(idx == 1);
    app_settings_commit();
    app_ui_priv_apply_engine_off();
}

static void dim_source_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx >= APP_SETTINGS_DIM_COUNT) {
        return;
    }
    app_settings_set_dim_source((app_settings_dim_source_t)idx);
    app_settings_commit();
    app_ui_priv_apply_brightness();
}

static void build_dimmer(lv_obj_t *p);
static void dimmer_tick(lv_obj_t *p);

static void dimmer_open_cb(lv_event_t *e)
{
    (void)e;
    open_page("Car dimmer", build_dimmer, dimmer_tick);
    g.page_back = build_display;
}

static void build_display(lv_obj_t *p)
{
    const app_settings_t *set = app_settings_get();
    caption(p, "Rotation");
    segmented(p, k_rotation_map, (uint32_t)set->rotation, rotation_changed_cb);
    caption(p, "Frame rate limit");
    segmented(p, k_fps_map, (uint32_t)set->fps_cap, fps_cap_changed_cb);
    /* Burn-in protection: the AMOLED wears where the artwork never moves. */
    caption(p, "Pixel shift, every");
    segmented(p, k_shift_map, (uint32_t)set->pixel_shift, shift_changed_cb);
    caption(p, "Dark when engine off");
    segmented(p, k_onoff_map, set->engine_off_screen ? 1 : 0, engine_off_changed_cb);
    /*
     * Dims with the OBD Display at night (docs/networking.md, "The OBD Display link"; ADR 0018):
     * by the car's dash dimmer through the gauge's own map, or by the display's own panel level.
     */
    caption(p, "Dim with OBD Display");
    segmented(p, k_dim_map, (uint32_t)set->dim_source, dim_source_changed_cb);
    text_button(p, LV_PCT(100), CONTROL_H, "Car dimmer levels " LV_SYMBOL_RIGHT, dimmer_open_cb, NULL);
}

/* ---- Car dimmer (a sub-page of Display) ---- */

/*
 * The gauge's map of the car's dash dimmer, edited like Calibrate: one picker and one - / + pair
 * rather than a row per value (ADR 0009). Levels are previewed on the panel once stepped, so they
 * can be tuned in daylight; the dimmer's ends can be captured from the live reading.
 */
typedef enum {
    DIM_P_DAY = 0,     /* the gauge's own brightness: the home arc */
    DIM_P_LEVEL_DARK,
    DIM_P_LEVEL_BRIGHT,
    DIM_P_READ_DARK,
    DIM_P_READ_BRIGHT,
    DIM_P_COUNT,
} dim_param_t;

static const char *const k_dim_names[DIM_P_COUNT] = {
    "Day: dash in day",
    "Night: wheel darkest",
    "Night: wheel brightest",
    "Wheel darkest reads",
    "Wheel brightest reads",
};

#define DIM_LEVEL_STEP 5 /* %, as the home arc */
#define DIM_READ_STEP  5 /* tenths of a %, so 0.5 % */

static bool dim_is_level(size_t i)
{
    return i <= DIM_P_LEVEL_BRIGHT;
}

static void dimmer_refresh(void)
{
    if (g.cal_value == NULL) {
        return;
    }
    const app_settings_t         *set = app_settings_get();
    const app_settings_dim_map_t *m   = &set->dim_map;
    lv_label_set_text(g.cal_name, k_dim_names[g.dim_index]);
    switch ((dim_param_t)g.dim_index) {
    case DIM_P_DAY:
        lv_label_set_text_fmt(g.cal_value, "%u%%", (unsigned)set->brightness);
        break;
    case DIM_P_LEVEL_DARK:
        lv_label_set_text_fmt(g.cal_value, "%u%%", (unsigned)m->level_dark);
        break;
    case DIM_P_LEVEL_BRIGHT:
        lv_label_set_text_fmt(g.cal_value, "%u%%", (unsigned)m->level_bright);
        break;
    case DIM_P_READ_DARK:
    case DIM_P_READ_BRIGHT: {
        unsigned x10 = (g.dim_index == DIM_P_READ_DARK) ? m->dimmer_dark_x10 : m->dimmer_bright_x10;
        lv_label_set_text_fmt(g.cal_value, "%u.%u%%", x10 / 10, x10 % 10);
        break;
    }
    default:
        break;
    }
    /* The button under - / + captures a reading; a level has nothing to capture. */
    lv_obj_t *btn = lv_obj_get_parent(g.cal_action);
    if (dim_is_level(g.dim_index)) {
        lv_obj_add_flag(btn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(g.cal_action, "Capture now");
    }
}

/* What the car is sending, and the level the panel would be at from it. */
static void dimmer_tick(lv_obj_t *p)
{
    (void)p;
    if (g.dim_status == NULL) {
        return;
    }
    const app_settings_dim_input_t *in  = app_ui_priv_link();
    const app_settings_t           *set = app_settings_get();
    if (!in->linked) {
        lv_label_set_text(g.dim_status, "OBD Display not heard");
        return;
    }
    /* One line: two pushed the capture button under the floating Back pill. */
    char dim[16];
    if (in->has_dimmer) {
        unsigned x10 = (unsigned)lroundf(in->dimmer * 10.0f);
        snprintf(dim, sizeof(dim), "%u.%u%%", x10 / 10, x10 % 10);
    } else {
        snprintf(dim, sizeof(dim), "No dimmer");
    }
    /* The dash's own day/night when known (what Car mode follows), else the headlamps. */
    const char *lights = in->night > 0    ? "dash night"
                         : in->night == 0 ? "dash day"
                         : in->lights > 0 ? "lamps on"
                         : in->lights == 0 ? "lamps off"
                                           : "lamps ?";
    if (set->dim_source != APP_SETTINGS_DIM_CAR) {
        lv_label_set_text_fmt(g.dim_status, "%s, %s: not in Car", dim, lights);
        return;
    }
    uint8_t now = app_settings_dim_level(set->dim_source, set->brightness, &set->dim_map, in);
    lv_label_set_text_fmt(g.dim_status, "%s, %s: level %u%%", dim, lights, (unsigned)now);
}

static void dimmer_pick_cb(lv_event_t *e)
{
    int dir     = (int)(intptr_t)lv_event_get_user_data(e);
    g.dim_index = (dir > 0) ? (g.dim_index + 1) % DIM_P_COUNT : (g.dim_index + DIM_P_COUNT - 1) % DIM_P_COUNT;
    /* A preview belongs to the level it showed. */
    app_ui_priv_preview_brightness(-1);
    dimmer_refresh();
}

static int step_on_grid(int v, int step, int dir, int lo, int hi)
{
    v = (int)lroundf((float)v / (float)step) * step + dir * step;
    return v < lo ? lo : v > hi ? hi : v;
}

/*
 * User data is +1 or -1. A tap steps once and is saved at once; holding repeats and is saved on
 * release. LVGL sends RELEASED before SHORT_CLICKED, so a save on release alone would run before a
 * tap's step and leave it unsaved until something else wrote flash.
 */
static void dimmer_step_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RELEASED) {
        app_settings_commit();
        return;
    }
    int                    dir = (int)(intptr_t)lv_event_get_user_data(e);
    const app_settings_t  *set = app_settings_get();
    app_settings_dim_map_t m   = set->dim_map;
    int                    level = -1;
    switch ((dim_param_t)g.dim_index) {
    case DIM_P_DAY:
        level = step_on_grid(set->brightness, DIM_LEVEL_STEP, dir, APP_SETTINGS_BRIGHTNESS_MIN,
                             APP_SETTINGS_BRIGHTNESS_MAX);
        app_settings_set_brightness((uint8_t)level);
        break;
    case DIM_P_LEVEL_DARK:
        level        = step_on_grid(m.level_dark, DIM_LEVEL_STEP, dir, APP_SETTINGS_BRIGHTNESS_MIN,
                                    APP_SETTINGS_BRIGHTNESS_MAX);
        m.level_dark = (uint8_t)level;
        break;
    case DIM_P_LEVEL_BRIGHT:
        level          = step_on_grid(m.level_bright, DIM_LEVEL_STEP, dir, APP_SETTINGS_BRIGHTNESS_MIN,
                                      APP_SETTINGS_BRIGHTNESS_MAX);
        m.level_bright = (uint8_t)level;
        break;
    case DIM_P_READ_DARK:
        m.dimmer_dark_x10 = (uint16_t)step_on_grid(m.dimmer_dark_x10, DIM_READ_STEP, dir, 0, 1000);
        break;
    case DIM_P_READ_BRIGHT:
        m.dimmer_bright_x10 = (uint16_t)step_on_grid(m.dimmer_bright_x10, DIM_READ_STEP, dir, 0, 1000);
        break;
    default:
        break;
    }
    app_settings_set_dim_map(&m);
    /* Show a level on the panel while it is tuned; a reading's change shows through the map. */
    if (level >= 0) {
        app_ui_priv_preview_brightness(level);
    } else {
        app_ui_priv_apply_brightness();
    }
    dimmer_refresh();
    dimmer_tick(NULL);
    if (code == LV_EVENT_SHORT_CLICKED) {
        app_settings_commit();
    }
}

/* Takes the live dimmer reading as the selected end: turn the car's wheel to that end, then tap. */
static void dimmer_capture_cb(lv_event_t *e)
{
    (void)e;
    const app_settings_dim_input_t *in = app_ui_priv_link();
    if (!in->linked || !in->has_dimmer) {
        lv_label_set_text(g.cal_action, "No reading");
        return;
    }
    app_settings_dim_map_t m   = app_settings_get()->dim_map;
    uint16_t               x10 = (uint16_t)lroundf(in->dimmer * 10.0f);
    if (g.dim_index == DIM_P_READ_DARK) {
        m.dimmer_dark_x10 = x10;
    } else if (g.dim_index == DIM_P_READ_BRIGHT) {
        m.dimmer_bright_x10 = x10;
    } else {
        return;
    }
    app_settings_set_dim_map(&m);
    app_settings_commit();
    app_ui_priv_apply_brightness();
    dimmer_refresh();
    dimmer_tick(NULL);
}

static void build_dimmer(lv_obj_t *p)
{
    g.dim_status = wrap_label(p, &st.caption, "");
    lv_obj_set_style_text_align(g.dim_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(g.dim_status, lv_color_hex(COLOR_TEXT), 0);

    lv_obj_t *pick = row(p);
    lv_obj_t *prev = icon_button(pick, CONTROL_H, LV_SYMBOL_LEFT);
    lv_obj_add_event_cb(prev, dimmer_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    g.cal_name = label(pick, &st.body, "");
    lv_label_set_long_mode(g.cal_name, LV_LABEL_LONG_WRAP);
    lv_obj_set_flex_grow(g.cal_name, 1);
    lv_obj_set_style_text_align(g.cal_name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *next = icon_button(pick, CONTROL_H, LV_SYMBOL_RIGHT);
    lv_obj_add_event_cb(next, dimmer_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)1);

    lv_obj_t *steps = row(p);
    for (int dir = -1; dir <= 1; dir += 2) {
        lv_obj_t *b = icon_button(steps, 88, dir < 0 ? LV_SYMBOL_MINUS : LV_SYMBOL_PLUS);
        lv_obj_add_event_cb(b, dimmer_step_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)dir);
        lv_obj_add_event_cb(b, dimmer_step_cb, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)dir);
        lv_obj_add_event_cb(b, dimmer_step_cb, LV_EVENT_RELEASED, (void *)(intptr_t)dir);
        if (dir < 0) {
            g.cal_value = label(steps, &st.body, "");
            lv_obj_set_style_text_font(g.cal_value, FONT_ICON, 0);
            lv_obj_set_flex_grow(g.cal_value, 1);
            lv_obj_set_style_text_align(g.cal_value, LV_TEXT_ALIGN_CENTER, 0);
        }
    }

    g.cal_action = text_button(p, LV_PCT(100), CONTROL_H, "", dimmer_capture_cb, NULL);
    dimmer_refresh();
}

/* ---- Gauge ---- */

static void decimals_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx >= APP_SETTINGS_DECIMALS_COUNT) {
        return;
    }
    app_settings_set_pressure_decimals((app_settings_decimals_t)idx);
    app_settings_commit();
    app_ui_priv_apply_gauge_prefs();
}

static void temp_step_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx >= APP_SETTINGS_TEMP_STEP_COUNT) {
        return;
    }
    app_settings_set_temp_step((app_settings_temp_step_t)idx);
    app_settings_commit();
    app_ui_priv_apply_gauge_prefs();
}

static void peak_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx > 1) {
        return;
    }
    app_settings_set_show_peak(idx == 1);
    app_settings_commit();
    app_ui_priv_apply_gauge_prefs();
}

static void boost_alarm_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx > 1) {
        return;
    }
    app_settings_set_boost_alarm(idx == 1);
    app_settings_commit();
    app_ui_priv_apply_boost_alarm();
}

static void trend_changed_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if (idx >= APP_SETTINGS_TREND_COUNT) {
        return;
    }
    app_settings_set_trend_window((app_settings_trend_t)idx);
    app_settings_commit();
    app_ui_priv_apply_gauge_prefs();
}

/* How every face shows its number, under the list of faces. A segmented control is one widget. */
static void build_readout_prefs(lv_obj_t *p)
{
    const app_settings_t *set = app_settings_get();
    caption(p, "Boost decimals");
    segmented(p, k_decimals_map, (uint32_t)set->pressure_decimals, decimals_changed_cb);
    caption(p, "EGT rounded to");
    segmented(p, k_temp_map, (uint32_t)set->temp_step, temp_step_changed_cb);
    caption(p, "Peak figure");
    segmented(p, k_badge_map, set->show_peak ? 1 : 0, peak_changed_cb);
    caption(p, "Boost alarm");
    segmented(p, k_onoff_map, set->boost_alarm ? 1 : 0, boost_alarm_changed_cb);
    caption(p, "Trend history");
    segmented(p, k_trend_map, (uint32_t)set->trend_window, trend_changed_cb);
}

static void reading_cb(lv_event_t *e)
{
    uint32_t idx = lv_buttonmatrix_get_selected_button(lv_event_get_target(e));
    if ((int)idx >= g.reading_count || g.on_reading_selected == NULL) {
        return;
    }
    /* The owner shows the face last used for that reading; swipes on the dial pick others. */
    g.on_reading_selected(g.readings[idx]);
}

/*
 * What the gauge shows: a reading (Boost, EGT, or any other channel a stored face reads), not a
 * face. Each reading comes back with the face last shown for it; a sideways swipe on the dial
 * steps between that reading's faces (owner's call, 2026-11-28).
 */
static void build_gauge(lv_obj_t *p)
{
    g.gauge_info = wrap_label(p, &st.caption, g.gauge_info_text);
    lv_obj_set_style_text_align(g.gauge_info, LV_TEXT_ALIGN_CENTER, 0);

    if (g.gauge_count == 0 || g.reading_count == 0) {
        wrap_label(p, &st.body, "Only the built-in face is available. Add faces with the editor at "
                                "http://<gauge>/editor/");
    } else {
        caption(p, "Gauge shows");
        int checked = -1;
        for (int i = 0; i < g.reading_count; i++) {
            if (strcmp(g.readings[i], g.channel) == 0) {
                checked = i;
            }
        }
        /* One buttonmatrix, two readings a row. */
        lv_obj_t *bm   = segmented(p, g.reading_map, (uint32_t)(checked < 0 ? 0 : checked), reading_cb);
        int       rows = (g.reading_count + 1) / 2;
        lv_obj_set_height(bm, rows * CONTROL_H + (rows - 1) * 8);
        if (checked < 0) {
            lv_buttonmatrix_clear_button_ctrl_all(bm, LV_BUTTONMATRIX_CTRL_CHECKED);
        }
        wrap_label(p, &st.caption, "Swipe the dial left or right for its other faces.");
    }

    build_readout_prefs(p);
}

/* ---- Sensors ---- */

/*
 * Raw conversions for validating a board on the bench: the ADC code, the voltage at the pin (before
 * any divider), and how many reads per second each input is getting. Tapping the readout switches
 * here and rescans the bus, so a part that does not answer shows where, if anywhere, it is.
 */
static void format_sensor_raw(char *buf, size_t len, const sensor_hub_snapshot_t *snap)
{
    static const char *const names[SENSOR_HUB_RAW_COUNT] = {
        [SENSOR_HUB_RAW_AIN0] = "AIN0 MAP",
        [SENSOR_HUB_RAW_AIN1] = "AIN1 5V",
        [SENSOR_HUB_RAW_AIN2] = "AIN2 IGN",
        [SENSOR_HUB_RAW_AIN3] = "AIN3 TC",
        [SENSOR_HUB_RAW_TMP]  = "TMP1075",
    };

    int n = append(buf, len, 0, "Raw  (tap for summary)");
    for (int i = 0; i < SENSOR_HUB_RAW_COUNT; i++) {
        const sensor_hub_raw_t *r = &snap->raw[i];
        bool present = (i == SENSOR_HUB_RAW_TMP) ? snap->tmp1075_ok : snap->ads1115_ok;

        n = append(buf, len, n, "\n%s  %.1f/s", names[i], (double)r->rate_hz);
        if (r->count == 0) {
            n = append(buf, len, n, "\n  %s", present ? "waiting" : "no reads");
        } else if (i == SENSOR_HUB_RAW_TMP) {
            n = append(buf, len, n, "\n  0x%04x  %.2f " DEG "C", (unsigned)(uint16_t)r->code,
                       (double)r->value);
        } else if (i == SENSOR_HUB_RAW_AIN3) {
            n = append(buf, len, n, "\n  %d  %.3f mV", r->code, (double)(r->value * 1000.0f));
        } else {
            n = append(buf, len, n, "\n  %d  %.4f V", r->code, (double)r->value);
        }
        if (r->count != 0 && !present) {
            n = append(buf, len, n, " (stale)");
        }
    }

    n = append(buf, len, n, "\nBus:");
    if (!snap->scanned) {
        n = append(buf, len, n, " scanning");
    } else {
        int found = 0;
        for (unsigned a = 0; a < 128; a++) {
            if (sensor_hub_scan_found(snap, (uint8_t)a)) {
                n = append(buf, len, n, " %02x", a);
                found++;
            }
        }
        if (found == 0) {
            n = append(buf, len, n, " nothing answers");
        }
    }
    append(buf, len, n, "\nALERT %s, I2C errors %" PRIu32,
           !snap->ads1115_ok ? "--" : snap->alert_ok ? "ok" : "silent", snap->i2c_errors);
}

/* Live readings in native units, so they compare directly with a meter. */
static void format_sensor_summary(char *buf, size_t len, const sensor_hub_snapshot_t *snap)
{
    const sensor_hub_reading_t *ch = snap->ch;
    int n = append(buf, len, 0, "Board %s", sensor_hub_state_str(snap->state));

    if (snap->state != SENSOR_HUB_ONLINE) {
#if CONFIG_AI_GAUGE_SIMULATED_SOURCE
        if (snap->state == SENSOR_HUB_SEARCHING) {
            n = append(buf, len, n, "\nNeedle is simulated");
        }
#endif
        append(buf, len, n, "\nTap for raw readings");
        return;
    }
    if (!snap->ads1115_ok) {
        n = append(buf, len, n, "\nADC missing");
    }
    if (!snap->tmp1075_ok) {
        n = append(buf, len, n, "\nCJ sensor missing");
    }
    if (ch[SENSOR_HUB_CH_MAP].valid) {
        n = append(buf, len, n, "\nMAP %.1f kPa (%.3f V)", (double)ch[SENSOR_HUB_CH_MAP].value,
                   (double)snap->map_sensor_v);
        n = append(buf, len, n, "\nBoost %.1f kPa", (double)ch[SENSOR_HUB_CH_BOOST].value);
    } else if (snap->ads1115_ok) {
        /* The volts still show: they are what tells a wrong sensor setting from a wiring fault. */
        n = append(buf, len, n, "\nBoost: %s (%.3f V)", snap->boost_fault ? snap->boost_fault : "--",
                   (double)snap->map_sensor_v);
    }
    if (ch[SENSOR_HUB_CH_EGT].valid) {
        n = append(buf, len, n, "\nEGT %.0f " DEG "C (%.0f uV)", (double)ch[SENSOR_HUB_CH_EGT].value,
                   (double)snap->tc_uv);
    } else if (snap->ads1115_ok || snap->tmp1075_ok) {
        n = append(buf, len, n, "\nEGT: %s", snap->egt_fault ? snap->egt_fault : "--");
    }
    if (ch[SENSOR_HUB_CH_COLD_JUNCTION].valid) {
        n = append(buf, len, n, "\nCold junction %.1f " DEG "C",
                   (double)ch[SENSOR_HUB_CH_COLD_JUNCTION].value);
    }
    if (snap->ads1115_ok) {
        n = append(buf, len, n, "\nSupply %.2f V", (double)ch[SENSOR_HUB_CH_SENSOR_SUPPLY].value);
        n = append(buf, len, n, "\nIgnition %.1f V", (double)ch[SENSOR_HUB_CH_IGNITION].value);
    }
    n = append(buf, len, n, "\nZero %.1f kPa%s", (double)snap->zero_kpa,
               snap->baro_ref ? " (display)" : snap->auto_zeroed ? " (auto)" : "");
    if (snap->ads1115_ok && !snap->alert_ok) {
        n = append(buf, len, n, "\nALERT line silent");
    }
    if (snap->i2c_errors > 0) {
        n = append(buf, len, n, "\nI2C errors %" PRIu32, snap->i2c_errors);
    }
    append(buf, len, n, "\nTap for raw readings");
}

static void sensors_tick(lv_obj_t *p)
{
    (void)p;
    if (g.sensor_label == NULL) {
        return;
    }
    sensor_hub_snapshot_t snap;
    sensor_hub_get_snapshot(&snap);
    if (g.sensor_raw) {
        format_sensor_raw(g.sensor_text, sizeof(g.sensor_text), &snap);
    } else {
        format_sensor_summary(g.sensor_text, sizeof(g.sensor_text), &snap);
    }
    lv_label_set_text_static(g.sensor_label, g.sensor_text);
}

static void sensor_label_clicked_cb(lv_event_t *e)
{
    (void)e;
    g.sensor_raw = !g.sensor_raw;
    if (g.sensor_raw) {
        sensor_hub_request_scan();
    }
    sensors_tick(NULL);
}

static void zero_boost_clicked_cb(lv_event_t *e)
{
    (void)e;
    if (g.sensor_msg == NULL) {
        return;
    }
    char      msg[80];
    esp_err_t err = sensor_hub_zero_boost(msg, sizeof(msg));
    lv_label_set_text(g.sensor_msg, msg);
    lv_obj_set_style_text_color(g.sensor_msg, lv_color_hex(err == ESP_OK ? COLOR_GOOD : COLOR_WARN), 0);
    lv_obj_remove_flag(g.sensor_msg, LV_OBJ_FLAG_HIDDEN);
    cal_refresh(); /* the stored zero may be the parameter on show */
}

static void build_sensors(lv_obj_t *p)
{
    g.sensor_raw   = false;
    g.sensor_label = wrap_label(p, &st.body, "");
    lv_obj_set_style_text_font(g.sensor_label, FONT_CAPTION, 0);
    lv_obj_set_style_text_line_space(g.sensor_label, 4, 0);
    /* Tapping the readout flips to the raw view: the whole block is the target. */
    lv_obj_add_flag(g.sensor_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g.sensor_label, sensor_label_clicked_cb, LV_EVENT_CLICKED, NULL);
}

/* ---- Calibrate ---- */

/* Whether @p kpa is a whole number of @p step in unit @p u. */
static bool cal_on_grid(float kpa, const cal_unit_t *u, float step)
{
    float n = kpa / u->kpa / step;
    return fabsf(n - roundf(n)) < 0.01f;
}

/* The unit the range was set in, so the page opens in it: the first whose steps both ends sit on. */
static size_t cal_unit_guess(const sensor_hub_cal_t *cal)
{
    for (size_t i = 0; i < CAL_COUNT(k_cal_units); i++) {
        const cal_unit_t *u = &k_cal_units[i];
        if (cal_on_grid(cal->map_p_hi_kpa, u, u->step_hi) && cal_on_grid(cal->map_p_lo_kpa, u, u->step_lo)) {
            return i;
        }
    }
    return CAL_COUNT(k_cal_units) - 1;
}

/* Which of k_cal_outputs the transfer function's voltages are, or -1 once trimmed. */
static int cal_output_index(const sensor_hub_cal_t *cal)
{
    for (size_t i = 0; i < CAL_COUNT(k_cal_outputs); i++) {
        if (fabsf(cal->map_v_lo - k_cal_outputs[i].v_lo) < 0.005f &&
            fabsf(cal->map_v_hi - k_cal_outputs[i].v_hi) < 0.005f) {
            return (int)i;
        }
    }
    return -1;
}

static void cal_refresh(void)
{
    if (g.cal_value == NULL) {
        return;
    }
    const cal_param_t *prm = &k_cal_params[g.cal_index];
    lv_label_set_text(g.cal_name, prm->name);
    if (prm->kind == CAL_PRESSURE) {
        lv_label_set_text_fmt(g.cal_action, "Units: %s", k_cal_units[g.cal_unit].name);
    } else {
        lv_label_set_text(g.cal_action, "Zero boost now");
    }

    sensor_hub_cal_t cal;
    sensor_hub_get_cal(&cal);
    void *field = (char *)&cal + prm->offset;
    if (prm->kind == CAL_OUTPUT) {
        int i = cal_output_index(&cal);
        lv_label_set_text(g.cal_value, i < 0 ? "Custom" : k_cal_outputs[i].label);
    } else if (prm->kind == CAL_BOOL) {
        lv_label_set_text(g.cal_value, *(bool *)field ? prm->on : prm->off);
    } else if (prm->kind == CAL_PRESSURE) {
        const cal_unit_t *u = &k_cal_units[g.cal_unit];
        /* + 0.0f, here and below, turns -0 into 0, so no "-0 psi" */
        lv_label_set_text_fmt(g.cal_value, u->fmt, (double)(*(float *)field / u->kpa + 0.0f));
    } else {
        lv_label_set_text_fmt(g.cal_value, prm->fmt, (double)(*(float *)field * prm->scale + 0.0f));
    }
}

/* On a pressure parameter the button under - / + cycles the unit; elsewhere it zeroes boost. */
static void cal_action_clicked_cb(lv_event_t *e)
{
    if (k_cal_params[g.cal_index].kind != CAL_PRESSURE) {
        zero_boost_clicked_cb(e);
        return;
    }
    g.cal_unit = (g.cal_unit + 1) % CAL_COUNT(k_cal_units);
    cal_refresh();
}

static void cal_pick_cb(lv_event_t *e)
{
    int dir     = (int)(intptr_t)lv_event_get_user_data(e);
    g.cal_index = (dir > 0) ? (g.cal_index + 1) % CAL_PARAM_COUNT
                            : (g.cal_index + CAL_PARAM_COUNT - 1) % CAL_PARAM_COUNT;
    cal_refresh();
}

/* User data is +1 or -1. Saved as dimmer_step_cb() saves: a tap at once, a hold on release. */
static void cal_step_cb(lv_event_t *e)
{
    int             dir  = (int)(intptr_t)lv_event_get_user_data(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RELEASED) {
        sensor_hub_save_cal();
        return;
    }

    const cal_param_t *prm = &k_cal_params[g.cal_index];
    sensor_hub_cal_t   cal;
    sensor_hub_get_cal(&cal);
    void *field = (char *)&cal + prm->offset;
    if (prm->kind == CAL_OUTPUT) {
        /* Cycles; from a trimmed (custom) pair, + lands on the first and - on the last. */
        int n = (int)CAL_COUNT(k_cal_outputs);
        int i = cal_output_index(&cal);
        i     = (i < 0) ? (dir > 0 ? 0 : n - 1) : (i + dir + n) % n;
        cal.map_v_lo = k_cal_outputs[i].v_lo;
        cal.map_v_hi = k_cal_outputs[i].v_hi;
    } else if (prm->kind == CAL_BOOL) {
        *(bool *)field = (dir > 0);
    } else if (prm->kind == CAL_PRESSURE) {
        /* As below, on the grid of the unit on show; sensor_hub clamps to what the sensor can mean. */
        const cal_unit_t *u    = &k_cal_units[g.cal_unit];
        float             step = prm->hi ? u->step_hi : u->step_lo;
        float            *f    = field;
        *f                     = roundf(*f / u->kpa / step + (float)dir) * step * u->kpa;
    } else {
        /* Snap to the step grid, so repeated taps land on round numbers rather than drifting. */
        float *f = field;
        *f       = roundf(*f / prm->step + (float)dir) * prm->step;
    }
    sensor_hub_set_cal(&cal);
    cal_refresh(); /* shows the value after clamping */
    if (code == LV_EVENT_SHORT_CLICKED) {
        sensor_hub_save_cal();
    }
}

static lv_obj_t *icon_button(lv_obj_t *parent, int32_t size, const char *icon)
{
    lv_obj_t *b = button(parent, size, size, true);
    lv_obj_t *l = label(b, &st.body, icon);
    lv_obj_set_style_text_font(l, FONT_ICON, 0);
    lv_obj_center(l);
    return b;
}

static lv_obj_t *row(lv_obj_t *parent)
{
    lv_obj_t *r = box(parent);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return r;
}

static void build_calibrate(lv_obj_t *p)
{
    lv_obj_t *pick = row(p);
    lv_obj_t *prev = icon_button(pick, CONTROL_H, LV_SYMBOL_LEFT);
    lv_obj_add_event_cb(prev, cal_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
    g.cal_name = label(pick, &st.body, "");
    lv_label_set_long_mode(g.cal_name, LV_LABEL_LONG_WRAP);
    lv_obj_set_flex_grow(g.cal_name, 1);
    lv_obj_set_style_text_align(g.cal_name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *next = icon_button(pick, CONTROL_H, LV_SYMBOL_RIGHT);
    lv_obj_add_event_cb(next, cal_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)1);

    /* - value +, on one row across the widest part of the circle. Hold to repeat; saved on release. */
    lv_obj_t *steps = row(p);
    for (int dir = -1; dir <= 1; dir += 2) {
        lv_obj_t *b = icon_button(steps, 88, dir < 0 ? LV_SYMBOL_MINUS : LV_SYMBOL_PLUS);
        lv_obj_add_event_cb(b, cal_step_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)dir);
        lv_obj_add_event_cb(b, cal_step_cb, LV_EVENT_LONG_PRESSED_REPEAT, (void *)(intptr_t)dir);
        lv_obj_add_event_cb(b, cal_step_cb, LV_EVENT_RELEASED, (void *)(intptr_t)dir);
        if (dir < 0) {
            g.cal_value = label(steps, &st.body, "");
            lv_obj_set_style_text_font(g.cal_value, FONT_ICON, 0);
            lv_obj_set_flex_grow(g.cal_value, 1);
            lv_obj_set_style_text_align(g.cal_value, LV_TEXT_ALIGN_CENTER, 0);
        }
    }

    /*
     * Zeroing is calibration too, and needs the engine off: the result says if it refused. On the
     * pressure range the same button picks the unit instead, so the page gains no widgets (ADR 0009).
     */
    sensor_hub_cal_t cal;
    sensor_hub_get_cal(&cal);
    g.cal_unit   = cal_unit_guess(&cal);
    g.cal_action = text_button(p, LV_PCT(100), CONTROL_H, "", cal_action_clicked_cb, NULL);
    g.sensor_msg = wrap_label(p, &st.body, "");
    lv_obj_set_style_text_font(g.sensor_msg, FONT_CAPTION, 0);
    lv_obj_set_style_text_align(g.sensor_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(g.sensor_msg, LV_OBJ_FLAG_HIDDEN);

    cal_refresh();
}

/*
 * Two-tap buttons: the first tap only turns the button red and asks for a second within
 * CONFIRM_MS, because a stray touch in a moving vehicle must not drop the network or restart the
 * gauge. At most one is armed at a time; arming another, or closing the page, disarms it.
 */
typedef struct {
    const char *idle;
    const char *armed;
    void (*fire)(lv_obj_t *label);
} confirm_t;

static void confirm_disarm(void)
{
    if (g.confirm_timer != NULL) {
        lv_timer_delete(g.confirm_timer);
        g.confirm_timer = NULL;
    }
    if (g.confirm_btn != NULL) {
        const confirm_t *c = lv_obj_get_user_data(g.confirm_btn);
        lv_label_set_text_static(lv_obj_get_child(g.confirm_btn, 0), c->idle);
        lv_obj_set_style_bg_color(g.confirm_btn, lv_color_hex(COLOR_SURFACE), 0);
        g.confirm_btn = NULL;
    }
}

static void confirm_timeout_cb(lv_timer_t *t)
{
    (void)t;
    g.confirm_timer = NULL; /* one-shot: LVGL deletes it after this returns */
    confirm_disarm();
}

static void confirm_clicked_cb(lv_event_t *e)
{
    lv_obj_t        *btn = lv_event_get_current_target(e);
    const confirm_t *c   = lv_obj_get_user_data(btn);
    if (g.confirm_btn != btn) {
        confirm_disarm();
        g.confirm_btn = btn;
        lv_label_set_text_static(lv_obj_get_child(btn, 0), c->armed);
        lv_obj_set_style_bg_color(btn, lv_color_hex(COLOR_DANGER), 0);
        g.confirm_timer = lv_timer_create(confirm_timeout_cb, CONFIRM_MS, NULL);
        lv_timer_set_repeat_count(g.confirm_timer, 1);
        return;
    }
    confirm_disarm();
    c->fire(lv_obj_get_child(btn, 0));
}

static lv_obj_t *confirm_button(lv_obj_t *parent, const confirm_t *c)
{
    lv_obj_t *b;
    text_button(parent, LV_PCT(100), CONTROL_H, c->idle, confirm_clicked_cb, &b);
    lv_obj_set_user_data(b, (void *)c);
    return b;
}

/* ---- Network ---- */

static void net_reset_fire(lv_obj_t *label)
{
    (void)label;
    if (g.on_network_reset != NULL) {
        g.on_network_reset();
    }
}

static const confirm_t k_net_reset = {"Reset network", "Tap again to reset", net_reset_fire};

static void build_network(lv_obj_t *p)
{
    g.net_label = wrap_label(p, &st.body, "");
    lv_obj_set_style_text_align(g.net_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text_static(g.net_label, g.network_text);

    lv_obj_t *hint = wrap_label(p, &st.caption,
                                "Faces and settings: open the address above in a browser.");
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);

    lv_obj_t *reset = confirm_button(p, &k_net_reset);
    lv_obj_set_style_margin_top(reset, 2, 0); /* clear of the Back pill with the OBD Display line */
}

/* ---- System ---- */

static void firmware_clicked_cb(lv_event_t *e)
{
    (void)e;
    if (g.on_firmware_tap != NULL) {
        g.on_firmware_tap();
    }
}

static void restart_timer_cb(lv_timer_t *t)
{
    bool factory = (bool)(intptr_t)lv_timer_get_user_data(t);
    if (g.on_restart != NULL) {
        g.on_restart(factory); /* does not return */
    }
}

/* Says so on the button first, then restarts once LVGL has drawn it. */
static void restart_soon(lv_obj_t *label, bool factory)
{
    if (g.on_restart == NULL) {
        return;
    }
    lv_label_set_text_static(label, "Restarting...");
    lv_timer_t *t = lv_timer_create(restart_timer_cb, 300, (void *)(intptr_t)factory);
    lv_timer_set_repeat_count(t, 1);
}

static void restart_fire(lv_obj_t *label) { restart_soon(label, false); }
static void factory_fire(lv_obj_t *label) { restart_soon(label, true); }

static const confirm_t k_restart = {"Restart", "Tap again to restart", restart_fire};
static const confirm_t k_factory = {"Factory reset", "Tap again to erase", factory_fire};

static void system_tick(lv_obj_t *p)
{
    (void)p;
    if (g.perf_label != NULL) {
        gauge_perf_stats_t pst;
        gauge_perf_get(&pst);
        lv_label_set_text_fmt(g.perf_label, "%.1f fps, %.2f ms render", (double)pst.fps,
                              (double)pst.render_ms_mean);
    }
    if (g.heap_label != NULL) {
        lv_label_set_text_fmt(g.heap_label, "%u KB internal, %u KB PSRAM",
                              (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                              (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    }
}

static void build_system(lv_obj_t *p)
{
    if (g.warning_text[0] != '\0') {
        lv_obj_t *w = wrap_label(p, &st.body, "");
        lv_label_set_text_static(w, g.warning_text);
        lv_obj_set_style_text_color(w, lv_color_hex(COLOR_WARN), 0);
        lv_obj_set_style_text_font(w, FONT_CAPTION, 0);
    }

    caption(p, "Firmware");
    /* The whole card is the update control; app_main decides what a tap means. */
    lv_obj_t *fw = button(p, LV_PCT(100), LV_SIZE_CONTENT, false);
    lv_obj_set_style_pad_all(fw, 16, 0);
    lv_obj_add_event_cb(fw, firmware_clicked_cb, LV_EVENT_CLICKED, NULL);
    g.fw_label = wrap_label(fw, &st.body, "");
    lv_obj_set_style_text_align(g.fw_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text_static(g.fw_label, g.update_text);

    /* Diagnostics: the FPS counter is only useful next to the numbers it explains. */
    caption(p, "FPS counter on the dial");
    segmented(p, k_badge_map, app_settings_get()->show_fps ? 1 : 0, badge_changed_cb);

    /* This page only redraws when something changes, so a low figure here is not a fault. */
    caption(p, "Frame rate, this page");
    g.perf_label = wrap_label(p, &st.body, "measuring...");
    lv_obj_set_style_text_color(g.perf_label, lv_color_hex(COLOR_GOOD), 0);
    lv_obj_set_style_text_font(g.perf_label, FONT_CAPTION, 0);

    caption(p, "Free memory");
    g.heap_label = wrap_label(p, &st.body, "-");
    lv_obj_set_style_text_font(g.heap_label, FONT_CAPTION, 0);

    /* Last, below the scroll fold: both take two taps, and the reset says what it erases. */
    caption(p, "Restart");
    confirm_button(p, &k_restart);
    confirm_button(p, &k_factory);
    lv_obj_t *note = wrap_label(p, &st.caption,
                                "Factory reset erases settings, calibration and WiFi. Faces are kept.");
    lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
}

/* ------------------------------------------------------------------ home ----------- */

typedef struct {
    const char *icon;
    const char *name;
    page_fn_t   build;
    page_fn_t   tick;
} menu_item_t;

static const menu_item_t k_menu[] = {
    {LV_SYMBOL_IMAGE,    "Display",   build_display,   NULL},
    {LV_SYMBOL_LIST,     "Faces",     build_gauge,     NULL},
    {LV_SYMBOL_CHARGE,   "Sensors",   build_sensors,   sensors_tick},
    {LV_SYMBOL_EDIT,     "Calibrate", build_calibrate, NULL},
    {LV_SYMBOL_WIFI,     "Network",   build_network,   NULL},
    {LV_SYMBOL_SETTINGS, "System",    build_system,    system_tick},
};
#define MENU_COUNT (sizeof(k_menu) / sizeof(k_menu[0]))

static void menu_clicked_cb(lv_event_t *e)
{
    const menu_item_t *m = lv_event_get_user_data(e);
    open_page(m->name, m->build, m->tick);
}

static void brightness_cb(lv_event_t *e)
{
    lv_obj_t *arc = lv_event_get_target(e);
    /* 5% steps: finer is invisible, and a coarse step is easier to land from the driver's seat. */
    int32_t v = (lv_arc_get_value(arc) + 2) / 5 * 5;
    if (v < APP_SETTINGS_BRIGHTNESS_MIN) {
        v = APP_SETTINGS_BRIGHTNESS_MIN;
    }
    if (v != lv_arc_get_value(arc)) {
        lv_arc_set_value(arc, v);
    }

    /*
     * Applied while dragging, so the change is visible; flash is written once, on release. Through
     * the shared path, because while following the OBD Display this is the day level (Car) or the
     * level at the display's full brightness (Display), not always the panel's (ADR 0018).
     */
    app_settings_set_brightness((uint8_t)v);
    app_ui_priv_apply_brightness();
    lv_label_set_text_fmt(g.bright_label, "%" PRId32 "%%", v);
    if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
        app_settings_commit();
    }
}

/*
 * The arc's value and what it is called. Following the car's dimmer, it is the level while the
 * dash is in day illumination, and the dimmer's map takes over at night (ADRs 0018, 0022).
 */
static void home_refresh_brightness(void)
{
    if (g.bright_arc == NULL) {
        return;
    }
    const app_settings_t *set = app_settings_get();
    lv_arc_set_value(g.bright_arc, set->brightness);
    lv_label_set_text_fmt(g.bright_label, "%u%%", (unsigned)set->brightness);
    lv_label_set_text_static(g.bright_caption,
                             set->dim_source == APP_SETTINGS_DIM_CAR ? "DAY BRIGHTNESS" : "BRIGHTNESS");
}

static void to_gauge_clicked_cb(lv_event_t *e)
{
    (void)e;
    app_ui_show_tile(APP_UI_TILE_GAUGE, true);
}

static void build_home(lv_obj_t *tile)
{
    const int32_t w  = g.board->width_px;
    const int32_t cx = w / 2;

    g.home = box(tile);
    lv_obj_set_size(g.home, LV_PCT(100), LV_PCT(100));

    /*
     * Brightness on an arc around the top of the rim: the setting used most in a car (day, dusk,
     * night), the biggest target on the page, and a shape the round panel suits. Only the ring
     * itself takes touches (ADV_HITTEST), so the buttons inside it are unaffected.
     */
    lv_obj_t *arc = lv_arc_create(g.home);
    g.bright_arc  = arc;
    lv_obj_remove_style_all(arc);
    lv_obj_set_size(arc, w - 22, w - 22);
    lv_obj_center(arc);
    lv_arc_set_rotation(arc, 0);
    lv_arc_set_bg_angles(arc, 205, 335);
    lv_arc_set_range(arc, APP_SETTINGS_BRIGHTNESS_MIN, APP_SETTINGS_BRIGHTNESS_MAX);
    lv_arc_set_value(arc, app_settings_get()->brightness);
    lv_obj_set_style_arc_width(arc, 26, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, lv_color_hex(COLOR_SURFACE), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 26, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, lv_color_hex(COLOR_ACCENT), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(arc, lv_color_hex(COLOR_TEXT), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(arc, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(arc, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(arc, 6, LV_PART_KNOB);
    lv_obj_add_flag(arc, LV_OBJ_FLAG_ADV_HITTEST);
    lv_obj_set_ext_click_area(arc, 14);
    lv_obj_add_event_cb(arc, brightness_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(arc, brightness_cb, LV_EVENT_RELEASED, NULL);

    g.bright_label = label(g.home, &st.body, "");
    lv_obj_set_style_text_font(g.bright_label, FONT_TITLE, 0);
    lv_label_set_text_fmt(g.bright_label, "%u%%", (unsigned)app_settings_get()->brightness);
    lv_obj_align(g.bright_label, LV_ALIGN_TOP_MID, 0, 56);
    g.bright_caption = label(g.home, &st.caption, "");
    lv_obj_set_style_text_font(g.bright_caption, FONT_SMALL, 0);
    lv_obj_set_style_text_letter_space(g.bright_caption, 2, 0);
    lv_obj_align(g.bright_caption, LV_ALIGN_TOP_MID, 0, 92);
    home_refresh_brightness();

    /* Six round buttons, three by two, in the wide middle of the circle. */
    const int32_t col = w * 112 / 466;
    const int32_t rows[2] = {w * 168 / 466, w * 292 / 466};
    for (size_t i = 0; i < MENU_COUNT; i++) {
        int32_t x = cx + (int32_t)((int)(i % 3) - 1) * col;
        int32_t y = rows[i / 3];

        lv_obj_t *b = button(g.home, MENU_BTN, MENU_BTN, true);
        lv_obj_set_pos(b, x - MENU_BTN / 2, y - MENU_BTN / 2);
        lv_obj_add_event_cb(b, menu_clicked_cb, LV_EVENT_CLICKED, (void *)&k_menu[i]);
        lv_obj_t *icon = label(b, &st.body, k_menu[i].icon);
        lv_obj_set_style_text_font(icon, FONT_ICON, 0);
        lv_obj_center(icon);
        if (k_menu[i].build == build_system) {
            g.system_icon = icon;
        }

        lv_obj_t *cap = label(g.home, &st.caption, k_menu[i].name);
        lv_obj_set_style_text_font(cap, FONT_SMALL, 0);
        lv_obj_set_style_text_color(cap, lv_color_hex(COLOR_TEXT), 0);
        lv_obj_align(cap, LV_ALIGN_TOP_MID, x - cx, y + MENU_BTN / 2 + 6);
    }

    /* Back to the dial, where "Back" sits on every page: bottom centre. Swiping down works too. */
    lv_obj_t *to_gauge = button(g.home, PILL_W, PILL_H, true);
    lv_obj_align(to_gauge, LV_ALIGN_BOTTOM_MID, 0, -30);
    lv_obj_set_style_border_width(to_gauge, 2, 0);
    lv_obj_set_style_border_color(to_gauge, lv_color_hex(COLOR_PRESSED), 0);
    lv_obj_add_event_cb(to_gauge, to_gauge_clicked_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *tl = label(to_gauge, &st.body, LV_SYMBOL_DOWN "  Done");
    lv_obj_center(tl);
}

/* ------------------------------------------------------------------ interface ------ */

void settings_build(lv_obj_t *tile, const board_profile_t *board, const gauge_config_t *cfg)
{
    styles_init();
    g.tile  = tile;
    g.board = board;

    lv_obj_set_style_bg_color(tile, lv_color_hex(COLOR_BG), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);

    const esp_app_desc_t *desc = esp_app_get_description();
    snprintf(g.update_text, sizeof(g.update_text), "%s", desc ? desc->version : "unknown");
    snprintf(g.network_text, sizeof(g.network_text), "starting...");
    settings_set_gauge_info(cfg);

    build_home(tile);
    ESP_LOGI(TAG, "settings ready");
}

void app_ui_settings_changed(const app_settings_t *before)
{
    const app_settings_t *set = app_settings_get();

    close_page();
    home_refresh_brightness();

    if (set->rotation != before->rotation) {
        app_ui_priv_apply_rotation(set->rotation);
    }
    if (set->fps_cap != before->fps_cap) {
        app_ui_priv_apply_fps_cap(set->fps_cap);
    }
    if (set->show_fps != before->show_fps) {
        app_ui_priv_show_fps_badge(set->show_fps);
    }
    if (set->pressure_decimals != before->pressure_decimals || set->temp_step != before->temp_step ||
        set->show_peak != before->show_peak || set->trend_window != before->trend_window) {
        app_ui_priv_apply_gauge_prefs();
    }
    if (set->boost_alarm != before->boost_alarm) {
        app_ui_priv_apply_boost_alarm();
    }
    if (set->pixel_shift != before->pixel_shift) {
        app_ui_priv_apply_pixel_shift();
    }
    if (set->engine_off_screen != before->engine_off_screen) {
        app_ui_priv_apply_engine_off();
    }
    app_ui_priv_apply_brightness(); /* brightness, the dim mode and its map all feed it */
}

void settings_tick(bool settings_visible)
{
    if (!settings_visible) {
        return;
    }
    /* A glance should find the gauge: nobody drives with the settings open on purpose. */
    if (lv_display_get_inactive_time(NULL) > SETTINGS_IDLE_MS) {
        close_page();
        app_ui_show_tile(APP_UI_TILE_GAUGE, true);
        return;
    }
    if (g.page != NULL && g.page_tick != NULL) {
        g.page_tick(g.page);
    }
}

void settings_tile_changed(bool settings_visible)
{
    if (!settings_visible) {
        close_page();
    }
}

void settings_set_gauge_info(const gauge_config_t *cfg)
{
    snprintf(g.channel, sizeof(g.channel), "%s", cfg->source.channel);
    snprintf(g.gauge_info_text, sizeof(g.gauge_info_text), "Showing %s, %.0f to %.0f %s", cfg->id,
             (double)cfg->source.min, (double)cfg->source.max, cfg->source.unit);
    if (g.gauge_info != NULL) {
        lv_label_set_text(g.gauge_info, g.gauge_info_text);
    }
}

void settings_set_gauge_list(const char (*ids)[GAUGE_CONFIG_MAX_ID_LEN], int count, const char *active)
{
    if (ids == NULL || count < 0) {
        count = 0;
    }
    if (count > GAUGE_STORE_MAX_GAUGES) {
        count = GAUGE_STORE_MAX_GAUGES;
    }
    g.gauge_active = 0;
    int m          = 0;
    for (int i = 0; i < count; i++) {
        snprintf(g.gauge_ids[i], GAUGE_CONFIG_MAX_ID_LEN, "%s", ids[i]);
        if (i > 0) {
            g.gauge_map[m++] = "\n";
        }
        g.gauge_map[m++] = g.gauge_ids[i];
        if (active != NULL && strcmp(ids[i], active) == 0) {
            g.gauge_active = i;
        }
    }
    g.gauge_map[m] = "";
    g.gauge_count  = count;
}

void settings_set_gauge_selected_cb(app_ui_gauge_selected_cb_t cb) { g.on_gauge_selected = cb; }
void settings_set_reading_selected_cb(app_ui_reading_selected_cb_t cb) { g.on_reading_selected = cb; }

/* What a reading's button says: the gauge's own two by name, anything else by its channel id. */
static const char *reading_name(const char *channel)
{
    if (strcmp(channel, "boost") == 0) {
        return "Boost";
    }
    if (strcmp(channel, "egt") == 0) {
        return "EGT";
    }
    return channel;
}

void settings_set_readings(const char (*channels)[GAUGE_CONFIG_MAX_ID_LEN], int count)
{
    if (g.readings == NULL) {
        /* PSRAM: built once, rewritten in place when the stored faces change. */
        g.readings    = heap_caps_calloc(GAUGE_STORE_MAX_GAUGES, GAUGE_CONFIG_MAX_ID_LEN, MALLOC_CAP_SPIRAM);
        g.reading_map = heap_caps_calloc(2 * GAUGE_STORE_MAX_GAUGES + 1, sizeof(char *), MALLOC_CAP_SPIRAM);
        if (g.readings == NULL || g.reading_map == NULL) {
            free(g.readings);
            free(g.reading_map);
            g.readings    = NULL;
            g.reading_map = NULL;
            g.reading_count = 0;
            return;
        }
    }
    if (channels == NULL || count < 0) {
        count = 0;
    }
    count = LV_MIN(count, GAUGE_STORE_MAX_GAUGES);
    int m = 0;
    for (int i = 0; i < count; i++) {
        snprintf(g.readings[i], GAUGE_CONFIG_MAX_ID_LEN, "%s", channels[i]);
        if (i > 0 && i % 2 == 0) {
            g.reading_map[m++] = "\n";
        }
        g.reading_map[m++] = reading_name(g.readings[i]);
    }
    g.reading_map[m] = "";
    g.reading_count  = count;
}
void settings_set_network_reset_cb(app_ui_network_reset_cb_t cb)   { g.on_network_reset = cb; }
void settings_set_restart_cb(app_ui_restart_cb_t cb)               { g.on_restart = cb; }
void settings_set_firmware_tap_cb(app_ui_firmware_tap_cb_t cb)     { g.on_firmware_tap = cb; }

/* Only redraws on a change: these are pushed every second whether or not anything moved. */
static void set_cached(char *cache, size_t len, lv_obj_t *lbl, const char *text)
{
    if (strncmp(cache, text, len) == 0) {
        return;
    }
    snprintf(cache, len, "%s", text);
    if (lbl != NULL) {
        lv_label_set_text_static(lbl, cache);
    }
}

void settings_set_network_status(const char *state, const char *detail)
{
    char next[NETWORK_TEXT_LEN];
    snprintf(next, sizeof(next), "%s%s%s", state, (detail && detail[0]) ? "\n" : "",
             detail ? detail : "");
    set_cached(g.network_text, sizeof(g.network_text), g.net_label, next);
}

void settings_set_update_status(const char *text)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    char                  next[UPDATE_TEXT_LEN];
    snprintf(next, sizeof(next), "%s%s%s", desc ? desc->version : "unknown",
             (text && text[0]) ? "\n" : "", text ? text : "");
    set_cached(g.update_text, sizeof(g.update_text), g.fw_label, next);
}

void settings_set_warning(const char *text)
{
    snprintf(g.warning_text, sizeof(g.warning_text), "%s", text ? text : "");
    if (g.system_icon != NULL) {
        lv_obj_set_style_text_color(
            g.system_icon, lv_color_hex(g.warning_text[0] ? COLOR_WARN : COLOR_TEXT), 0);
    }
}
