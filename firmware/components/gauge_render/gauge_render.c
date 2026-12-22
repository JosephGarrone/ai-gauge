/*
 * Dial gauge renderer.
 *
 * Strategy (docs/adr/0003-static-background-plus-needle-sprite.md):
 *   - The face is rasterised once into a PSRAM RGB565 canvas and becomes the background, so
 *     an ornate dial costs the same per frame as a plain one: nothing.
 *   - Only the needle and the readout move, and both are kept to a tight bounding box. That
 *     bounds the per-frame dirty region, which is what makes 60fps reachable at all.
 *
 * The needle is drawn by a custom LV_EVENT_DRAW_MAIN callback rather than by rotating an
 * image. Rotating an lv_image looks simpler, but LVGL grows a rotated object's invalidation
 * area by a single scalar on all sides, so a long thin needle pivoting about its end
 * invalidates a square the size of the whole dial. Measured, that cost 28.8% of the screen
 * per frame and held only 45fps. Drawing the rotated triangle ourselves lets the object be
 * the needle's exact bounding box instead. See docs/performance.md.
 *
 * Custom shapes (docs/adr/0006-custom-shapes-as-polygons.md) keep that property. A shaped
 * needle is rasterised by gauge_shape into A8 coverage masks sized to its current bounding box,
 * and blended untransformed, so the dirty region is still exactly where the needle was and is.
 * Shaped ticks are blended straight into the face canvas, and a shaped hub is rasterised once.
 *
 * Angle convention: the schema uses degrees clockwise from 12 o'clock (see
 * docs/gauge-config-schema.md). LVGL arc drawing puts 0 at 3 o'clock, hence the -90
 * conversion in arc_deg().
 */

#include "gauge_render.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "gauge_shape.h"

static const char *TAG = "gauge_render";

#define DEG2RAD(d) ((float)(d) * 3.14159265358979f / 180.0f)

/*
 * One part of a custom needle or hub: an A8 coverage mask blended in a single colour. The
 * buffer is sized once for the part's worst-case bounds; the image header tracks the bounds of
 * the current rasterisation.
 */
typedef struct {
    lv_image_dsc_t img;
    uint8_t       *cov;           /**< PSRAM. Owned. NULL for an unused part. */
    lv_area_t      area;          /**< Where img lands, relative to the parent. */
    lv_color_t     color;
    bool           follows_alert; /**< Inherits the needle colour, so flashes with alerts. */
} shape_sprite_t;

struct gauge_render_t {
    gauge_config_t         cfg;
    const board_profile_t *board;

    lv_obj_t *parent;
    lv_obj_t *face;      /**< Canvas holding the pre-rendered dial. */
    lv_obj_t *needle;    /**< Custom-drawn, sized to the needle's bounding box. */
    lv_obj_t *hub;       /**< Centre cap, drawn over the needle. */
    lv_obj_t *readout;

    void *face_buf;      /**< PSRAM. Owned. */

    int32_t cx, cy;      /**< Dial centre, relative to parent. */
    int32_t radius;      /**< Outer radius of the scale. */
    int32_t needle_len;  /**< Pivot to tip. */

    /* Needle geometry in absolute (screen) coordinates, recomputed on each value change. */
    bool               tri_valid;
    lv_point_precise_t tri[3];
    bool               line_valid;
    lv_point_precise_t line_p1, line_p2;
    int32_t            line_w;
    lv_area_t          prev_bbox;   /**< Area to repaint where the needle used to be. */
    bool               prev_valid;

    /* Custom needle and hub. Unused unless cfg.needle.shape / hub_shape is set. */
    shape_sprite_t    needle_parts[GAUGE_SHAPE_MAX_PARTS];
    shape_sprite_t    hub_parts[GAUGE_SHAPE_MAX_PARTS];
    shape_sprite_t    icon_parts[GAUGE_SHAPE_MAX_PARTS];
    lv_obj_t         *icon;         /**< Its own object, so it can take the alert colour. */
    float            *raster_acc;   /**< PSRAM scratch, sized for the largest part. Owned. */
    gauge_shape_vec_t outline[GAUGE_SHAPE_MAX_OUTLINE]; /**< Here, not on a task stack. */
    float             needle_extent;
    float             shape_deg;    /**< Angle the needle parts were last rasterised at. */
    bool              shape_valid;

    float displayed;     /**< Current damped value. */
    bool  valid;
    bool  alert_active;
    bool  alert_phase;   /**< Flash state. */

    lv_timer_t *flash_timer;

    int8_t                  active_alert_idx; /**< Index into cfg.alerts, or -1. */

    /* Peak-hold marker: same stationary-object, tight-invalidation approach as the needle. */
    lv_obj_t          *peak_marker;
    lv_obj_t          *peak_label;
    bool               peak_valid;
    float              peak_value;
    lv_point_precise_t peak_p1, peak_p2;
    lv_area_t          peak_bbox;
    bool               peak_bbox_valid;

    /* Session min/max of the raw input, shown on request in place of the readouts. */
    bool        minmax_valid;
    float       min_value, max_value;
    lv_obj_t   *recall_label;
    lv_timer_t *recall_timer;
    gauge_render_alert_cb_t alert_cb;
    void                   *alert_cb_user;

    /* The user's number preferences (gauge_render_set_number_format). */
    char  num_format[GAUGE_CONFIG_MAX_FORMAT_LEN]; /**< "" = the face's own formats. */
    float round_step;                              /**< 0 = no rounding. */
    bool  peak_value_hidden;

    /*
     * Sparkline strip: one column per pixel of history, re-rasterised into two A8 masks whenever a
     * column completes, and repainted only then. See docs/display-pipeline.md.
     */
    lv_obj_t      *trend;
    lv_area_t      trend_area;      /**< The strip itself, parent-relative. */
    int32_t        trend_w, trend_h;
    float         *trend_cols;      /**< PSRAM ring of column means; NAN = no valid reading. */
    uint16_t       trend_next;      /**< Ring slot the next column goes in. */
    uint16_t       trend_count;
    float          trend_sum;
    uint32_t       trend_n;
    uint32_t       trend_col_ms;
    uint32_t       trend_col_start;
    uint8_t       *trend_fill_cov;  /**< PSRAM, trend_w x trend_h. NULL: no fill (the default). */
    uint8_t       *trend_line_buf;  /**< PSRAM, RGB565A8: the trace's colours, then its coverage. */
    uint8_t       *trend_line_cov;  /**< The coverage plane inside trend_line_buf. */
    lv_image_dsc_t trend_fill_img;
    lv_image_dsc_t trend_line_img;
    lv_color_t     trend_fill_color;
    bool           trend_head_valid;
    lv_point_t     trend_head;      /**< Newest point, strip-relative, for the dot. */

    /* The <arc> fill, drawn into the face canvas itself. See the "arc" section below. */
    bool                 arc_on;
    int32_t              arc_outer;        /**< Outer edge of the band. */
    int32_t              arc_r_in, arc_r_out; /**< The annulus the fill can light. */
    int32_t              arc_y1, arc_y2;   /**< Its rows. */
    struct arc_row      *arc_rows;         /**< PSRAM. Per row: the annulus's runs. */
    uint32_t             arc_n;            /**< Pixels in the annulus. */
    uint16_t            *arc_unlit;        /**< PSRAM planes, one entry per annulus pixel. */
    uint16_t            *arc_key;
    uint8_t             *arc_lit;
    uint8_t             *arc_mark;
    struct arc_label    *arc_labels;       /**< PSRAM. */
    uint16_t             arc_label_count;
    uint16_t             arc_cur;          /**< Key the fill reaches; 0 = nothing lit. */
    float                arc_margin;       /**< Half a tick, as a fraction of the scale. */
    uint16_t             arc_lut[256];     /**< The fade along the scale, for the current zone. */
    lv_color_t           arc_fill;         /**< The fill's colour in the current zone. */
    uint16_t             arc_lit565;
    int8_t               arc_zone;         /**< Alert index the colours are for; -1 = none. */
    uint32_t             arc_zone_ms;
    lv_obj_t            *head;             /**< The bright bar at the fill's end. */
    bool                 head_valid;
    lv_point_precise_t   head_p1, head_p2;
    lv_area_t            head_bbox;
};

LV_FONT_DECLARE(lv_font_montserrat_digits_80)

/* ------------------------------------------------------------------- helpers -------- */

static lv_color_t to_lv(gauge_color_t c)
{
    return lv_color_make(c.r, c.g, c.b);
}

/*
 * Fonts are compiled in, so this maps a schema font name onto one of them. An unknown name
 * falls back rather than failing: a typo in a config file must not blank the gauge.
 */
static const lv_font_t *font_by_name(const char *name)
{
    static const struct {
        const char      *name;
        const lv_font_t *font;
    } table[] = {
#if LV_FONT_MONTSERRAT_12
        {"montserrat_12", &lv_font_montserrat_12},
#endif
#if LV_FONT_MONTSERRAT_16
        {"montserrat_16", &lv_font_montserrat_16},
#endif
#if LV_FONT_MONTSERRAT_18
        {"montserrat_18", &lv_font_montserrat_18},
#endif
#if LV_FONT_MONTSERRAT_20
        {"montserrat_20", &lv_font_montserrat_20},
#endif
#if LV_FONT_MONTSERRAT_22
        {"montserrat_22", &lv_font_montserrat_22},
#endif
#if LV_FONT_MONTSERRAT_24
        {"montserrat_24", &lv_font_montserrat_24},
#endif
#if LV_FONT_MONTSERRAT_26
        {"montserrat_26", &lv_font_montserrat_26},
#endif
#if LV_FONT_MONTSERRAT_32
        {"montserrat_32", &lv_font_montserrat_32},
#endif
#if LV_FONT_MONTSERRAT_48
        {"montserrat_48", &lv_font_montserrat_48},
#endif
        /* Digits, '.', '-', '+' and space only: tools/fonts/make_digits_font.py. */
        {"montserrat_digits_80", &lv_font_montserrat_digits_80},
    };

    if (name != NULL && name[0] != '\0') {
        for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
            if (strcmp(name, table[i].name) == 0) {
                return table[i].font;
            }
        }
        ESP_LOGW(TAG, "unknown font '%s', using default", name);
    }

    return LV_FONT_DEFAULT;
}

/** Value -> schema angle (degrees clockwise from 12 o'clock). */
static float value_to_deg(const gauge_render_t *g, float value)
{
    const gauge_config_t *c = &g->cfg;

    float span = c->source.max - c->source.min;
    float frac = (span > 0.0f) ? (value - c->source.min) / span : 0.0f;

    if (frac < 0.0f) {
        frac = 0.0f;
    } else if (frac > 1.0f) {
        frac = 1.0f;
    }

    return c->face.start_angle + frac * c->face.sweep;
}

/** Schema angle -> LVGL arc angle (0 at 3 o'clock). */
static int32_t arc_deg(float schema_deg)
{
    return (int32_t)lroundf(schema_deg - 90.0f);
}

static void polar(int32_t cx, int32_t cy, float radius, float schema_deg,
                  int32_t *x, int32_t *y)
{
    float r = DEG2RAD(schema_deg);
    *x = cx + (int32_t)lroundf(radius * sinf(r));
    *y = cy - (int32_t)lroundf(radius * cosf(r));
}

static void draw_text(lv_layer_t *layer, const char *text, const lv_font_t *font,
                      lv_color_t color, int32_t cx, int32_t cy)
{
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.text        = text;
    dsc.text_length = strlen(text);
    dsc.text_local  = 1; /* text is on our stack, so LVGL must copy it */
    dsc.font        = font;
    dsc.color       = color;
    dsc.align       = LV_TEXT_ALIGN_CENTER;

    /* Generous box centred on the point, so the centred text lands where we asked. */
    int32_t   h = lv_font_get_line_height(font);
    int32_t   w = h * 8;
    lv_area_t a = {
        .x1 = cx - w / 2, .y1 = cy - h / 2,
        .x2 = cx + w / 2, .y2 = cy + h / 2,
    };

    lv_draw_label(layer, &dsc, &a);
}

/* --------------------------------------------------------------- custom shapes ------ */

/*
 * Allocate a sprite per part, each sized for that part's worst case at any angle, and resolve
 * its colour. Reports the largest mask in *need so one scratch buffer serves every part.
 */
static bool init_sprites(shape_sprite_t *sprites, const gauge_shape_t *shape,
                         gauge_color_t inherited, size_t *need)
{
    for (uint8_t i = 0; i < shape->part_count; i++) {
        shape_sprite_t *sp = &sprites[i];
        int32_t         w, h;

        gauge_shape_max_size(shape, i, &w, &h);
        size_t bytes = (size_t)w * (size_t)h;

        sp->cov = heap_caps_malloc(bytes > 0 ? bytes : 1, MALLOC_CAP_SPIRAM);
        if (sp->cov == NULL) {
            return false;
        }

        memset(&sp->img, 0, sizeof(sp->img));
        sp->img.header.magic = LV_IMAGE_HEADER_MAGIC;
        sp->img.header.cf    = LV_COLOR_FORMAT_A8;
        sp->img.data         = sp->cov;
        sp->color            = to_lv(gauge_shape_part_color(shape, i, inherited,
                                                            &sp->follows_alert));

        if (bytes > *need) {
            *need = bytes;
        }
    }
    return true;
}

static void free_sprites(shape_sprite_t *sprites)
{
    for (int i = 0; i < GAUGE_SHAPE_MAX_PARTS; i++) {
        free(sprites[i].cov);
        sprites[i].cov = NULL;
    }
}

/* Rasterise one part into its sprite, with the shape's origin at (ox, oy) in parent space. */
static void raster_sprite(gauge_render_t *g, shape_sprite_t *sp, const gauge_shape_t *shape,
                          uint8_t part, float deg, float ox, float oy)
{
    gauge_shape_rect_t r;
    size_t             n = gauge_shape_outline(shape, part, deg, ox, oy, g->outline);

    gauge_shape_bounds(g->outline, n, &r);
    gauge_shape_rasterize(g->outline, n, &r, g->raster_acc, sp->cov);

    int32_t w = gauge_shape_rect_w(&r);
    int32_t h = gauge_shape_rect_h(&r);
    sp->img.header.w      = (uint32_t)w;
    sp->img.header.h      = (uint32_t)h;
    sp->img.header.stride = (uint32_t)w;
    sp->img.data_size     = (uint32_t)(w * h);
    sp->area              = (lv_area_t){.x1 = r.x1, .y1 = r.y1, .x2 = r.x2, .y2 = r.y2};
}

/* Draw sprites whose areas are parent-relative. @p alert recolours parts that follow it. */
static void draw_sprites(gauge_render_t *g, lv_layer_t *layer, const shape_sprite_t *sprites,
                         uint8_t count, const lv_color_t *alert)
{
    lv_area_t pa;
    lv_obj_get_coords(g->parent, &pa);

    for (uint8_t i = 0; i < count; i++) {
        const shape_sprite_t *sp = &sprites[i];

        lv_draw_image_dsc_t dsc;
        lv_draw_image_dsc_init(&dsc);
        dsc.src         = &sp->img;
        dsc.recolor     = (alert != NULL && sp->follows_alert) ? *alert : sp->color;
        dsc.recolor_opa = LV_OPA_COVER;

        lv_area_t a = sp->area;
        lv_area_move(&a, pa.x1, pa.y1);
        lv_draw_image(layer, &dsc, &a);
    }
}

/*
 * Get the custom needle and hub ready: buffers, colours, and the one-off hub rasterisation.
 * If PSRAM runs out, fall back to the built-in drawing -- a plainer needle beats no gauge.
 */
static void prepare_shapes(gauge_render_t *g)
{
    gauge_config_t *c    = &g->cfg;
    bool            ok   = true;
    size_t          need = 0;

    if (gauge_shape_is_set(&c->needle.shape)) {
        ok = init_sprites(g->needle_parts, &c->needle.shape, c->needle.color, &need);
        g->needle_extent = gauge_shape_extent(&c->needle.shape);
    }
    if (ok && gauge_shape_is_set(&c->needle.hub_shape)) {
        ok = init_sprites(g->hub_parts, &c->needle.hub_shape, c->needle.color, &need);
    }
    if (ok && c->icon.shape.part_count > 0) {
        ok = init_sprites(g->icon_parts, &c->icon.shape, (gauge_color_t){0xff, 0xff, 0xff}, &need);
        /* Parts without a colour of their own take the alert colour, as the needle does. */
        for (uint8_t i = 0; ok && i < c->icon.shape.part_count; i++) {
            g->icon_parts[i].follows_alert = !c->icon.shape.parts[i].has_color;
        }
    }
    if (ok && need > 0) {
        g->raster_acc = heap_caps_malloc(need * sizeof(float), MALLOC_CAP_SPIRAM);
        ok            = (g->raster_acc != NULL);
    }

    if (!ok) {
        ESP_LOGW(TAG, "no PSRAM for the custom needle; using the built-in one");
        free_sprites(g->needle_parts);
        free_sprites(g->hub_parts);
        free_sprites(g->icon_parts);
        free(g->raster_acc);
        g->raster_acc                 = NULL;
        c->needle.shape.part_count     = 0;
        c->needle.hub_shape.part_count = 0;
        c->icon.shape.part_count       = 0;
        return;
    }

    for (uint8_t i = 0; i < c->icon.shape.part_count; i++) {
        float ix = (c->icon.x == INT16_MIN) ? (float)g->cx : (float)c->icon.x;
        raster_sprite(g, &g->icon_parts[i], &c->icon.shape, i, 0.0f, ix, (float)c->icon.y);
    }

    for (uint8_t i = 0; i < c->needle.hub_shape.part_count; i++) {
        raster_sprite(g, &g->hub_parts[i], &c->needle.hub_shape, i, 0.0f, (float)g->cx,
                      (float)g->cy);
    }
}

/*
 * Blend a coverage mask straight into the RGB565 face buffer. The face is drawn once, so this
 * favours simplicity over speed. It is needed because LVGL has no seam-free polygon fill, and
 * because queuing images on the canvas layer would defer the draw past the reuse of the mask.
 */
static void blend_mask(lv_draw_buf_t *dst, const gauge_shape_rect_t *r, const uint8_t *cov,
                       lv_color_t color)
{
    int32_t  dw     = (int32_t)dst->header.w;
    int32_t  dh     = (int32_t)dst->header.h;
    size_t   stride = dst->header.stride;
    int32_t  mw     = gauge_shape_rect_w(r);
    uint16_t fg     = lv_color_to_u16(color);
    uint32_t fr = fg >> 11, fgr = (fg >> 5) & 0x3f, fb = fg & 0x1f;

    for (int32_t y = LV_MAX(r->y1, 0); y <= LV_MIN(r->y2, dh - 1); y++) {
        uint8_t       *row  = dst->data + (size_t)y * stride;
        const uint8_t *mask = cov + (size_t)(y - r->y1) * (size_t)mw;

        for (int32_t x = LV_MAX(r->x1, 0); x <= LV_MIN(r->x2, dw - 1); x++) {
            uint32_t a = mask[x - r->x1];
            if (a == 0) {
                continue;
            }

            uint16_t px;
            memcpy(&px, row + (size_t)x * 2, sizeof(px));
            if (a == 255) {
                px = fg;
            } else {
                uint32_t ia = 255 - a;
                uint32_t br = px >> 11, bgr = (px >> 5) & 0x3f, bb = px & 0x1f;
                px = (uint16_t)((((fr * a + br * ia + 127) / 255) << 11) |
                                (((fgr * a + bgr * ia + 127) / 255) << 5) |
                                ((fb * a + bb * ia + 127) / 255));
            }
            memcpy(row + (size_t)x * 2, &px, sizeof(px));
        }
    }
}

/* Ticks from a custom shape, each with its origin on the tick circle and pointing outwards. */
static void draw_shaped_ticks(gauge_render_t *g, const gauge_shape_t *shape, float step,
                              int32_t count, int32_t tick_outer, const lv_color_t *ink)
{
    const gauge_config_t *c    = &g->cfg;
    size_t                need = 0;

    for (uint8_t i = 0; i < shape->part_count; i++) {
        int32_t w, h;
        gauge_shape_max_size(shape, i, &w, &h);
        if ((size_t)w * (size_t)h > need) {
            need = (size_t)w * (size_t)h;
        }
    }

    /* One mask and scratch pair, reused for every tick. Freed once the face is drawn. */
    float   *acc = heap_caps_malloc(need * sizeof(float), MALLOC_CAP_SPIRAM);
    uint8_t *cov = heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
    if (acc == NULL || cov == NULL) {
        ESP_LOGW(TAG, "no PSRAM to draw custom ticks; skipping them");
        free(acc);
        free(cov);
        return;
    }

    lv_draw_buf_t *dst = lv_canvas_get_draw_buf(g->face);

    for (int32_t t = 0; t <= count; t++) {
        float         v     = c->source.min + (float)t * step;
        float         deg   = value_to_deg(g, v);
        gauge_color_t color = gauge_config_tick_color(c, v);
        float rad = DEG2RAD(deg);
        float ox  = (float)g->cx + (float)tick_outer * sinf(rad);
        float oy  = (float)g->cy - (float)tick_outer * cosf(rad);

        for (uint8_t i = 0; i < shape->part_count; i++) {
            gauge_shape_rect_t r;
            size_t             n = gauge_shape_outline(shape, i, deg, ox, oy, g->outline);

            gauge_shape_bounds(g->outline, n, &r);
            gauge_shape_rasterize(g->outline, n, &r, acc, cov);
            blend_mask(dst, &r, cov,
                       ink ? *ink : to_lv(gauge_shape_part_color(shape, i, color, NULL)));
        }
    }

    free(acc);
    free(cov);
}

/* ------------------------------------------------------------- face pre-render ------ */

/* What render_face() draws. The arc fill renders ticks and labels on their own to capture them. */
#define FACE_BANDS  (1u << 0)
#define FACE_MINOR  (1u << 1)
#define FACE_MAJOR  (1u << 2)
#define FACE_LABELS (1u << 3)
#define FACE_TITLES (1u << 4)
#define FACE_ALL    (FACE_BANDS | FACE_MINOR | FACE_MAJOR | FACE_LABELS | FACE_TITLES)

/* An LVGL arc from value @p from to @p to, whichever way the scale runs. */
static void draw_value_arc(gauge_render_t *g, lv_layer_t *layer, float from, float to,
                           int32_t radius, int32_t width, lv_color_t color)
{
    float a0 = value_to_deg(g, from);
    float a1 = value_to_deg(g, to);
    if (a1 < a0) { /* an anticlockwise scale: LVGL always draws clockwise from start to end */
        float t = a0;
        a0      = a1;
        a1      = t;
    }
    int32_t s = arc_deg(a0);
    int32_t e = arc_deg(a1);
    while (s < 0) {
        s += 360;
        e += 360;
    }

    lv_draw_arc_dsc_t dsc;
    lv_draw_arc_dsc_init(&dsc);
    dsc.color       = color;
    dsc.width       = width;
    dsc.radius      = (uint16_t)radius;
    dsc.center.x    = g->cx;
    dsc.center.y    = g->cy;
    dsc.start_angle = s;
    dsc.end_angle   = e;
    dsc.opa         = LV_OPA_COVER;
    lv_draw_arc(layer, &dsc);
}

/* The circle ticks hang inward from: the face's, or just inside the bands drawn at the face radius. */
static int32_t tick_outer_radius(const gauge_render_t *g)
{
    const gauge_config_t *c = &g->cfg;
    if (c->face.ticks.radius_px > 0) {
        return c->face.ticks.radius_px;
    }
    int32_t widest = 0;
    for (uint8_t i = 0; i < c->face.band_count; i++) {
        const gauge_band_t *b = &c->face.bands[i];
        if ((b->radius_px == 0 || b->radius_px == g->radius) && b->width_px > widest) {
            widest = b->width_px;
        }
    }
    return g->radius - widest - (widest ? 6 : 0);
}

/* How far a major tick reaches inward from the tick circle. */
static int32_t major_tick_reach(const gauge_render_t *g)
{
    const gauge_config_t *c = &g->cfg;
    return gauge_shape_is_set(&c->face.ticks.major_shape)
        ? (int32_t)ceilf(gauge_shape_max_y(&c->face.ticks.major_shape))
        : c->face.ticks.major_len_px;
}

/* Label i's value, text and centre. False past the last label, or if there are none. */
static bool label_at(const gauge_render_t *g, int32_t i, float *v, char *text, size_t len,
                     int32_t *x, int32_t *y)
{
    const gauge_config_t *c = &g->cfg;
    if (!c->face.labels.present) {
        return false;
    }
    float step = (c->face.labels.every > 0.0f) ? c->face.labels.every : c->face.ticks.major_every;
    if (step <= 0.0f) {
        return false;
    }
    /* The 0.001 keeps the last one: in float, 1.4 / 0.2 comes out just under 7. */
    int32_t count = (int32_t)((c->source.max - c->source.min) / step + 0.001f);
    if (count > 100) {
        if (i == 0) {
            ESP_LOGW(TAG, "label step %.3f yields too many labels, skipping", (double)step);
        }
        return false;
    }
    if (i > count) {
        return false;
    }
    const lv_font_t *font = font_by_name(c->face.labels.font);
    int32_t          r    = c->face.labels.radius_px;
    if (r <= 0) {
        r = tick_outer_radius(g) - major_tick_reach(g) - lv_font_get_line_height(font);
    }
    *v = c->source.min + (float)i * step;
    if (fabsf(*v) < step * 0.001f) {
        *v = 0.0f; /* -0.7 + 7 x 0.1 is 6e-08, which "%g" would print as that */
    }
    snprintf(text, len, c->face.labels.format, (double)*v);
    polar(g->cx, g->cy, (float)r, value_to_deg(g, *v), x, y);
    return true;
}

/*
 * Draw the face into the canvas. @p what picks the parts. @p ink, when set, draws the ticks in that
 * one colour on black, which is how the arc fill captures their coverage; @p label_ink does the same
 * for the labels (on the face's own background unless @p ink is set too).
 */
static void render_face(gauge_render_t *g, unsigned what, const lv_color_t *ink,
                        const lv_color_t *label_ink)
{
    const gauge_config_t *c  = &g->cfg;
    lv_obj_t             *cv = g->face;

    lv_canvas_fill_bg(cv, ink ? lv_color_black() : to_lv(c->face.background), LV_OPA_COVER);

    lv_layer_t layer;
    lv_canvas_init_layer(cv, &layer);

    int32_t cx = g->cx;
    int32_t cy = g->cy;

    /* --- colour bands --- */
    if (what & FACE_BANDS) {
        for (uint8_t i = 0; i < c->face.band_count; i++) {
            const gauge_band_t *b = &c->face.bands[i];
            draw_value_arc(g, &layer, b->from, b->to, b->radius_px ? b->radius_px : g->radius,
                           b->width_px, to_lv(b->color));
        }
    }

    /*
     * Finish the bands before any ticks. Shaped ticks are blended straight into the canvas
     * buffer, so everything that must sit beneath them has to be on the canvas already.
     */
    lv_canvas_finish_layer(cv, &layer);

    int32_t tick_outer = tick_outer_radius(g);

    /* --- ticks --- */
    if (c->face.ticks.present) {
        float min = c->source.min;
        float max = c->source.max;

        /* Minor ticks first, so major ticks draw over them where they coincide. */
        for (int pass = 0; pass < 2; pass++) {
            if (!(what & (pass == 0 ? FACE_MINOR : FACE_MAJOR))) {
                continue;
            }
            float step = (pass == 0) ? c->face.ticks.minor_every
                                     : c->face.ticks.major_every;
            if (step <= 0.0f) {
                continue;
            }

            const gauge_shape_t *shape = (pass == 0) ? &c->face.ticks.minor_shape
                                                     : &c->face.ticks.major_shape;
            int32_t len   = (pass == 0) ? c->face.ticks.minor_len_px
                                        : c->face.ticks.major_len_px;
            int32_t width = (pass == 0) ? c->face.ticks.minor_width_px
                                        : c->face.ticks.major_width_px;

            /* Guard against a step so small it would draw thousands of ticks. */
            int32_t count = (int32_t)((max - min) / step + 0.001f); /* as in label_at() */
            if (count > 400) {
                ESP_LOGW(TAG, "tick step %.3f yields %" PRId32 " ticks, skipping",
                         (double)step, count);
                continue;
            }

            if (gauge_shape_is_set(shape)) {
                draw_shaped_ticks(g, shape, step, count, tick_outer, ink);
                continue;
            }

            lv_canvas_init_layer(cv, &layer);
            for (int32_t i = 0; i <= count; i++) {
                float v   = min + (float)i * step;
                float deg = value_to_deg(g, v);

                int32_t x1, y1, x2, y2;
                polar(cx, cy, (float)tick_outer, deg, &x1, &y1);
                polar(cx, cy, (float)(tick_outer - len), deg, &x2, &y2);

                lv_draw_line_dsc_t dsc;
                lv_draw_line_dsc_init(&dsc);
                dsc.color = ink ? *ink : to_lv(gauge_config_tick_color(c, v));
                dsc.width = width;
                dsc.opa   = LV_OPA_COVER;
                dsc.p1.x  = x1;
                dsc.p1.y  = y1;
                dsc.p2.x  = x2;
                dsc.p2.y  = y2;
                lv_draw_line(&layer, &dsc);
            }
            lv_canvas_finish_layer(cv, &layer);
        }
    }

    lv_canvas_init_layer(cv, &layer);

    /* --- numeric labels --- */
    if (what & FACE_LABELS) {
        const lv_font_t *font = font_by_name(c->face.labels.font);
        float            v;
        char             text[16];
        int32_t          x, y;
        for (int32_t i = 0; label_at(g, i, &v, text, sizeof(text), &x, &y); i++) {
            draw_text(&layer, text, font, label_ink ? *label_ink : to_lv(c->face.labels.color), x, y);
        }
    }

    /* --- static titles (baked in, so they cost nothing per frame) --- */
    if (what & FACE_TITLES) {
        for (uint8_t i = 0; i < c->title_count; i++) {
            const gauge_title_t *t = &c->titles[i];
            int32_t x = (t->x == INT16_MIN) ? cx : t->x;
            draw_text(&layer, t->text, font_by_name(t->font), to_lv(t->color), x, t->y);
        }
    }

    lv_canvas_finish_layer(cv, &layer);
}

/* ------------------------------------------------------------------- needle --------- */

static void needle_draw_cb(lv_event_t *e)
{
    gauge_render_t *g     = lv_event_get_user_data(e);
    lv_layer_t     *layer = lv_event_get_layer(e);

    if (layer == NULL) {
        return;
    }

    lv_color_t color    = to_lv(g->cfg.needle.color);
    bool       flashing = g->alert_active && g->alert_phase && g->active_alert_idx >= 0;

    /* The needle flashes in the alert colour along with the readout. */
    if (flashing) {
        color = to_lv(g->cfg.alerts[g->active_alert_idx].color);
    }

    if (gauge_shape_is_set(&g->cfg.needle.shape)) {
        if (g->shape_valid) {
            draw_sprites(g, layer, g->needle_parts, g->cfg.needle.shape.part_count,
                         flashing ? &color : NULL);
        }
        return;
    }

    if (g->line_valid) {
        lv_draw_line_dsc_t dsc;
        lv_draw_line_dsc_init(&dsc);
        dsc.color       = color;
        dsc.width       = g->line_w;
        dsc.opa         = LV_OPA_COVER;
        dsc.round_start = 1;
        dsc.round_end   = 1;
        dsc.p1          = g->line_p1;
        dsc.p2          = g->line_p2;
        lv_draw_line(layer, &dsc);
    }

    if (g->tri_valid) {
        lv_draw_triangle_dsc_t dsc;
        lv_draw_triangle_dsc_init(&dsc);
        dsc.color = color;
        dsc.opa   = LV_OPA_COVER;
        dsc.p[0]  = g->tri[0];
        dsc.p[1]  = g->tri[1];
        dsc.p[2]  = g->tri[2];
        lv_draw_triangle(layer, &dsc);
    }
}

/* The colour the needle and icon flash in right now, or NULL when no alert is showing. */
static const lv_color_t *alert_color(const gauge_render_t *g, lv_color_t *buf)
{
    if (!(g->alert_active && g->alert_phase && g->active_alert_idx >= 0)) {
        return NULL;
    }
    *buf = to_lv(g->cfg.alerts[g->active_alert_idx].color);
    return buf;
}

static void icon_draw_cb(lv_event_t *e)
{
    gauge_render_t *g     = lv_event_get_user_data(e);
    lv_layer_t     *layer = lv_event_get_layer(e);
    lv_color_t      buf;
    if (layer != NULL) {
        draw_sprites(g, layer, g->icon_parts, g->cfg.icon.shape.part_count, alert_color(g, &buf));
    }
}

static void hub_draw_cb(lv_event_t *e)
{
    gauge_render_t *g     = lv_event_get_user_data(e);
    lv_layer_t     *layer = lv_event_get_layer(e);

    if (layer != NULL) {
        draw_sprites(g, layer, g->hub_parts, g->cfg.needle.hub_shape.part_count, NULL);
    }
}

/*
 * Custom-shape counterpart of update_needle(): rasterise every part at the new angle and
 * invalidate the union of their bounds, plus where they were before.
 */
static void update_needle_shape(gauge_render_t *g)
{
    const gauge_shape_t *shape = &g->cfg.needle.shape;
    float                deg   = value_to_deg(g, g->displayed);

    /*
     * Skip a change that moves the tip by under an eighth of a pixel. It is measured against
     * the angle last drawn, not the previous update, so a slow creep still adds up to a redraw.
     * This is the shaped needle's equivalent of the same-pixels check in update_needle().
     */
    if (g->shape_valid && fabsf(deg - g->shape_deg) * DEG2RAD(1.0f) * g->needle_extent < 0.125f) {
        return;
    }

    lv_area_t bbox = {0};
    for (uint8_t i = 0; i < shape->part_count; i++) {
        shape_sprite_t *sp = &g->needle_parts[i];
        raster_sprite(g, sp, shape, i, deg, (float)g->cx, (float)g->cy);

        if (i == 0) {
            bbox = sp->area;
        } else {
            bbox.x1 = LV_MIN(bbox.x1, sp->area.x1);
            bbox.y1 = LV_MIN(bbox.y1, sp->area.y1);
            bbox.x2 = LV_MAX(bbox.x2, sp->area.x2);
            bbox.y2 = LV_MAX(bbox.y2, sp->area.y2);
        }
    }
    g->shape_deg   = deg;
    g->shape_valid = true;

    /* Sprite areas are parent-relative; invalidation wants screen coordinates. */
    lv_area_t pa;
    lv_obj_get_coords(g->parent, &pa);
    lv_area_move(&bbox, pa.x1, pa.y1);

    if (g->prev_valid) {
        lv_obj_invalidate_area(g->needle, &g->prev_bbox);
    }
    lv_obj_invalidate_area(g->needle, &bbox);

    g->prev_bbox  = bbox;
    g->prev_valid = true;
}

/*
 * Recompute the needle polygon for the current angle and resize the object to its exact
 * bounding box. Keeping the object tight is what keeps the dirty region small: LVGL
 * invalidates the old and new areas on a coordinate change, and nothing more.
 */
static void update_needle(gauge_render_t *g)
{
    const gauge_config_t *c = &g->cfg;

    if (g->needle == NULL) {
        return; /* style="none": an <arc> fill shows the value */
    }
    if (gauge_shape_is_set(&c->needle.shape)) {
        update_needle_shape(g);
        return;
    }

    /* Snapshot the current geometry so an update that lands on the same pixels can be skipped. */
    bool               old_tri_valid  = g->tri_valid;
    lv_point_precise_t old_tri[3]     = {g->tri[0], g->tri[1], g->tri[2]};
    bool               old_line_valid = g->line_valid;
    lv_point_precise_t old_p1         = g->line_p1;
    lv_point_precise_t old_p2         = g->line_p2;

    /* Absolute centre: the parent may not be at the screen origin. */
    lv_area_t pa;
    lv_obj_get_coords(g->parent, &pa);
    float acx = (float)(pa.x1 + g->cx);
    float acy = (float)(pa.y1 + g->cy);

    float deg = value_to_deg(g, g->displayed);
    float rad = DEG2RAD(deg);

    /* Unit vector along the needle (towards the tip) and its perpendicular. */
    float dx = sinf(rad),  dy = -cosf(rad);
    float px = cosf(rad),  py =  sinf(rad);

    float len  = (float)g->needle_len;
    float hw   = (float)c->needle.width_px * 0.5f;
    float tail = (float)c->needle.tail_px;

    if (hw < 1.0f) {
        hw = 1.0f;
    }

    float tip_x = acx + dx * len;
    float tip_y = acy + dy * len;

    g->tri_valid  = false;
    g->line_valid = false;

    switch (c->needle.style) {
    case GAUGE_NEEDLE_LINE: {
        g->line_valid = true;
        g->line_w     = c->needle.width_px;
        g->line_p1.x  = (int32_t)lroundf(tip_x);
        g->line_p1.y  = (int32_t)lroundf(tip_y);
        g->line_p2.x  = (int32_t)lroundf(acx - dx * tail);
        g->line_p2.y  = (int32_t)lroundf(acy - dy * tail);
        break;
    }

    case GAUGE_NEEDLE_ARROW: {
        float head = len * 0.25f;

        g->line_valid = true;
        g->line_w     = (c->needle.width_px / 2 > 0) ? c->needle.width_px / 2 : 1;
        g->line_p1.x  = (int32_t)lroundf(acx + dx * (len - head));
        g->line_p1.y  = (int32_t)lroundf(acy + dy * (len - head));
        g->line_p2.x  = (int32_t)lroundf(acx - dx * tail);
        g->line_p2.y  = (int32_t)lroundf(acy - dy * tail);

        g->tri_valid = true;
        g->tri[0].x  = (int32_t)lroundf(tip_x);
        g->tri[0].y  = (int32_t)lroundf(tip_y);
        g->tri[1].x  = (int32_t)lroundf(acx + dx * (len - head) + px * hw * 2.0f);
        g->tri[1].y  = (int32_t)lroundf(acy + dy * (len - head) + py * hw * 2.0f);
        g->tri[2].x  = (int32_t)lroundf(acx + dx * (len - head) - px * hw * 2.0f);
        g->tri[2].y  = (int32_t)lroundf(acy + dy * (len - head) - py * hw * 2.0f);
        break;
    }

    case GAUGE_NEEDLE_TAPER:
    default: {
        g->tri_valid = true;
        g->tri[0].x  = (int32_t)lroundf(tip_x);
        g->tri[0].y  = (int32_t)lroundf(tip_y);
        g->tri[1].x  = (int32_t)lroundf(acx + px * hw);
        g->tri[1].y  = (int32_t)lroundf(acy + py * hw);
        g->tri[2].x  = (int32_t)lroundf(acx - px * hw);
        g->tri[2].y  = (int32_t)lroundf(acy - py * hw);

        if (tail > 0.0f) {
            g->line_valid = true;
            g->line_w     = c->needle.width_px;
            g->line_p1.x  = (int32_t)lroundf(acx);
            g->line_p1.y  = (int32_t)lroundf(acy);
            g->line_p2.x  = (int32_t)lroundf(acx - dx * tail);
            g->line_p2.y  = (int32_t)lroundf(acy - dy * tail);
        }
        break;
    }
    }

    /*
     * Nothing moved on screen, so repaint nothing. Without this every value update invalidated
     * the needle even when damping had settled or the input was constant. Measured with a
     * steady 22.5 psi telemetry feed: ~17 redraws a second of an unchanged needle, for as long as
     * the feed ran. A real sensor at idle would do the same at its full sampling rate.
     */
    if (g->prev_valid && old_tri_valid == g->tri_valid && old_line_valid == g->line_valid &&
        memcmp(old_tri, g->tri, sizeof(old_tri)) == 0 &&
        memcmp(&old_p1, &g->line_p1, sizeof(old_p1)) == 0 &&
        memcmp(&old_p2, &g->line_p2, sizeof(old_p2)) == 0) {
        return;
    }

    /* Bounding box over whatever we are about to draw, plus slack for anti-aliasing. */
    int32_t x1 = INT32_MAX, y1 = INT32_MAX, x2 = INT32_MIN, y2 = INT32_MIN;

#define TRACK(PX, PY)                       \
    do {                                    \
        int32_t vx = (int32_t)(PX);         \
        int32_t vy = (int32_t)(PY);         \
        if (vx < x1) x1 = vx;               \
        if (vx > x2) x2 = vx;               \
        if (vy < y1) y1 = vy;               \
        if (vy > y2) y2 = vy;               \
    } while (0)

    if (g->tri_valid) {
        for (int i = 0; i < 3; i++) {
            TRACK(g->tri[i].x, g->tri[i].y);
        }
    }
    if (g->line_valid) {
        TRACK(g->line_p1.x, g->line_p1.y);
        TRACK(g->line_p2.x, g->line_p2.y);
    }
#undef TRACK

    int32_t slack = (g->line_valid ? g->line_w : 0) / 2 + 3;
    x1 -= slack;
    y1 -= slack;
    x2 += slack;
    y2 += slack;

    /*
     * The object itself stays put and covers the whole sweep, so there is no layout churn.
     * Only these two tight rectangles are repainted: where the needle was, and where it now
     * is. Resizing the object instead made LVGL invalidate far more than the needle occupies.
     */
    lv_area_t bbox = {.x1 = x1, .y1 = y1, .x2 = x2, .y2 = y2};

    if (g->prev_valid) {
        lv_obj_invalidate_area(g->needle, &g->prev_bbox);
    }
    lv_obj_invalidate_area(g->needle, &bbox);

    g->prev_bbox  = bbox;
    g->prev_valid = true;
}

/* ------------------------------------------------------------------ numbers -------- */

/*
 * Format a displayed number: in the user's format if one is set, otherwise the element's own, and
 * rounded to the user's step first (EGT to the nearest 10 degrees).
 */
static void format_number(const gauge_render_t *g, const char *face_fmt, float v, char *out,
                          size_t len)
{
    if (g->round_step > 0.0f) {
        v = roundf(v / g->round_step) * g->round_step;
    }
    const char *fmt = (g->num_format[0] != '\0') ? g->num_format : face_fmt;
    snprintf(out, len, fmt, (double)v);
    /* "-0" reads as a fault at a glance; a value that rounds to zero is zero. */
    if (strcmp(out, "-0") == 0 || strcmp(out, "-0.0") == 0 || strcmp(out, "-0.00") == 0) {
        memmove(out, out + 1, strlen(out));
    }
}

/* --------------------------------------------------------------------- peak --------- */

static void peak_draw_cb(lv_event_t *e)
{
    gauge_render_t *g     = lv_event_get_user_data(e);
    lv_layer_t     *layer = lv_event_get_layer(e);

    if (layer == NULL || !g->peak_valid) {
        return;
    }

    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color       = to_lv(g->cfg.peak.color);
    dsc.width       = g->cfg.peak.width_px;
    dsc.opa         = LV_OPA_COVER;
    dsc.round_start = 1;
    dsc.round_end   = 1;
    dsc.p1          = g->peak_p1;
    dsc.p2          = g->peak_p2;
    lv_draw_line(layer, &dsc);
}

static void set_peak_label(gauge_render_t *g)
{
    if (g->peak_label == NULL) {
        return;
    }

    char num[32];
    if (g->peak_valid) {
        format_number(g, g->cfg.peak.format, g->peak_value, num, sizeof(num));
    } else {
        snprintf(num, sizeof(num), "--");
    }

    char text[80];
    snprintf(text, sizeof(text), "%s%s", g->cfg.peak.prefix, num);
    if (strcmp(lv_label_get_text(g->peak_label), text) != 0) {
        lv_label_set_text(g->peak_label, text);
    }
}

/*
 * Track the highest raw value and move the marker when it rises. The marker only repaints when
 * it lands on different pixels, so a value sitting below its peak costs nothing.
 */
static void place_peak_marker(gauge_render_t *g);

static void update_peak(gauge_render_t *g, float value, bool valid)
{
    if (g->peak_marker == NULL || !valid) {
        return;
    }
    if (g->peak_valid && value <= g->peak_value) {
        return;
    }

    g->peak_value = value;
    g->peak_valid = true;
    set_peak_label(g);
    place_peak_marker(g);
}

/* Move the marker to peak_value, repainting only if it lands on different pixels. */
static void place_peak_marker(gauge_render_t *g)
{
    float value = g->peak_value;

    lv_area_t pa;
    lv_obj_get_coords(g->parent, &pa);
    float acx = (float)(pa.x1 + g->cx);
    float acy = (float)(pa.y1 + g->cy);

    float rad   = DEG2RAD(value_to_deg(g, value));
    float dx    = sinf(rad);
    float dy    = -cosf(rad);
    float outer = (float)g->radius;
    float inner = outer - (float)g->cfg.peak.length_px;

    lv_point_precise_t p1 = {.x = (int32_t)lroundf(acx + dx * outer),
                             .y = (int32_t)lroundf(acy + dy * outer)};
    lv_point_precise_t p2 = {.x = (int32_t)lroundf(acx + dx * inner),
                             .y = (int32_t)lroundf(acy + dy * inner)};

    if (g->peak_bbox_valid && memcmp(&p1, &g->peak_p1, sizeof(p1)) == 0 &&
        memcmp(&p2, &g->peak_p2, sizeof(p2)) == 0) {
        return; /* same pixels: nothing to repaint */
    }

    g->peak_p1 = p1;
    g->peak_p2 = p2;

    int32_t   slack = g->cfg.peak.width_px / 2 + 3;
    lv_area_t bbox  = {
        .x1 = LV_MIN(p1.x, p2.x) - slack, .y1 = LV_MIN(p1.y, p2.y) - slack,
        .x2 = LV_MAX(p1.x, p2.x) + slack, .y2 = LV_MAX(p1.y, p2.y) + slack,
    };

    if (g->peak_bbox_valid) {
        lv_obj_invalidate_area(g->peak_marker, &g->peak_bbox);
    }
    lv_obj_invalidate_area(g->peak_marker, &bbox);
    g->peak_bbox       = bbox;
    g->peak_bbox_valid = true;
}

void gauge_render_reset_peak(gauge_render_t *g)
{
    if (g == NULL || g->peak_marker == NULL) {
        return;
    }
    if (g->peak_bbox_valid) {
        lv_obj_invalidate_area(g->peak_marker, &g->peak_bbox);
    }
    g->peak_valid      = false;
    g->peak_bbox_valid = false;
    set_peak_label(g);
}

/* ------------------------------------------------------------------ min/max --------- */

static void format_extreme(const gauge_render_t *g, char *out, size_t len, const char *tag,
                           float value)
{
    const gauge_config_t *c = &g->cfg;
    char                  num[32];

    if (g->minmax_valid) {
        format_number(g, c->readout.format, value, num, sizeof(num));
    } else {
        snprintf(num, sizeof(num), "---");
    }
    snprintf(out, len, "%s %s%s", tag, num, g->minmax_valid ? c->readout.suffix : "");
}

static void set_recall_label(gauge_render_t *g)
{
    if (g->recall_label == NULL || g->recall_timer == NULL) {
        return;
    }

    char hi[96], lo[96], text[200];
    format_extreme(g, hi, sizeof(hi), "MAX", g->max_value);
    format_extreme(g, lo, sizeof(lo), "MIN", g->min_value);
    snprintf(text, sizeof(text), "%s\n%s", hi, lo);

    if (strcmp(lv_label_get_text(g->recall_label), text) != 0) {
        lv_label_set_text(g->recall_label, text);
    }
}

/*
 * Tracks the raw value, before clamping or damping. Unlike the peak marker, which has to sit
 * on the scale, the recalled numbers can say what the needle could not: 34 psi on a 30 psi dial.
 */
static void update_minmax(gauge_render_t *g, float value, bool valid)
{
    if (!valid || !isfinite(value)) {
        return;
    }
    if (!g->minmax_valid) {
        g->min_value    = value;
        g->max_value    = value;
        g->minmax_valid = true;
    } else if (value < g->min_value) {
        g->min_value = value;
    } else if (value > g->max_value) {
        g->max_value = value;
    } else {
        return;
    }
    set_recall_label(g);
}

static void set_readouts_hidden(gauge_render_t *g, bool hidden)
{
    lv_obj_t *objs[] = {g->readout, g->peak_label};
    for (size_t i = 0; i < sizeof(objs) / sizeof(objs[0]); i++) {
        if (objs[i] == NULL) {
            continue;
        }
        if (hidden || (objs[i] == g->peak_label && g->peak_value_hidden)) {
            lv_obj_add_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(objs[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void end_recall(gauge_render_t *g)
{
    if (g->recall_timer != NULL) {
        lv_timer_delete(g->recall_timer);
        g->recall_timer = NULL;
    }
    if (g->recall_label != NULL) {
        lv_obj_add_flag(g->recall_label, LV_OBJ_FLAG_HIDDEN);
    }
    set_readouts_hidden(g, false);
}

static void recall_timer_cb(lv_timer_t *t)
{
    gauge_render_t *g = lv_timer_get_user_data(t);
    g->recall_timer   = NULL; /* one-shot: LVGL deletes it after this callback */
    end_recall(g);
}

void gauge_render_recall_minmax(gauge_render_t *g, uint32_t hold_ms)
{
    if (g == NULL || g->recall_label == NULL) {
        return;
    }

    if (g->recall_timer != NULL) {
        lv_timer_reset(g->recall_timer);
    } else {
        g->recall_timer = lv_timer_create(recall_timer_cb, hold_ms, g);
        if (g->recall_timer == NULL) {
            return;
        }
        lv_timer_set_repeat_count(g->recall_timer, 1);
    }

    set_recall_label(g);
    set_readouts_hidden(g, true);
    lv_obj_remove_flag(g->recall_label, LV_OBJ_FLAG_HIDDEN);
}

bool gauge_render_minmax_recalled(const gauge_render_t *g)
{
    return g != NULL && g->recall_timer != NULL;
}

void gauge_render_reset_minmax(gauge_render_t *g)
{
    if (g == NULL) {
        return;
    }
    g->minmax_valid = false;
    set_recall_label(g);
}

/* -------------------------------------------------------------------- trend -------- */

static lv_color_t mix_black(gauge_color_t c, uint8_t pct)
{
    return lv_color_make((uint8_t)(c.r * pct / 100), (uint8_t)(c.g * pct / 100),
                         (uint8_t)(c.b * pct / 100));
}

/* The strip's y for a value, as a float so the trace keeps sub-pixel position. */
static float trend_y(const gauge_render_t *g, float v)
{
    float lw  = (float)g->cfg.trend.line_width_px;
    float top = lw * 0.5f;
    float bot = (float)g->trend_h - 1.0f - lw * 0.5f;
    float t   = (v - g->cfg.source.min) / (g->cfg.source.max - g->cfg.source.min);
    if (t < 0.0f) {
        t = 0.0f;
    } else if (t > 1.0f) {
        t = 1.0f;
    }
    return bot - t * (bot - top);
}

/* Cover rows [y0, y1) of column x, with fractional coverage at both ends. */
static void cov_span(uint8_t *cov, int32_t w, int32_t h, int32_t x, float y0, float y1)
{
    if (y0 < 0.0f) {
        y0 = 0.0f;
    }
    if (y1 > (float)h) {
        y1 = (float)h;
    }
    for (int32_t y = (int32_t)floorf(y0); y < h && (float)y < y1; y++) {
        float a = fmaxf(y0, (float)y);
        float b = fminf(y1, (float)(y + 1));
        if (b <= a) {
            continue;
        }
        uint32_t v = cov[y * w + x] + (uint32_t)lroundf((b - a) * 255.0f);
        cov[y * w + x] = (uint8_t)(v > 255 ? 255 : v);
    }
}

/*
 * The trace's colour at a value: the first alert that would fire there (EGT's yellow, orange or
 * red zone), or the trace colour. Same order as evaluate_alerts(), so it matches the needle.
 */
static uint16_t trend_color_at(const gauge_render_t *g, float v)
{
    const gauge_config_t *c = &g->cfg;
    if (c->trend.alert_colors) {
        for (uint8_t i = 0; i < c->alert_count; i++) {
            const gauge_alert_t *a = &c->alerts[i];
            if ((a->has_above && v > a->above) || (a->has_below && v < a->below)) {
                return lv_color_to_u16(to_lv(a->color));
            }
        }
    }
    return lv_color_to_u16(to_lv(c->trend.color));
}

/*
 * Rebuild the trace (and fill) from the ring. Newest column at the right edge. ~30 KB of writes,
 * at most a few times a second: far cheaper than drawing 200 primitives per repaint.
 */
static void trend_rasterise(gauge_render_t *g)
{
    int32_t w  = g->trend_w;
    int32_t h  = g->trend_h;
    float   hw = (float)g->cfg.trend.line_width_px * 0.5f;

    if (g->trend_fill_cov != NULL) {
        memset(g->trend_fill_cov, 0, (size_t)w * h);
    }
    memset(g->trend_line_cov, 0, (size_t)w * h);
    g->trend_head_valid = false;

    bool  have_prev = false;
    float prev_y    = 0.0f;
    for (uint16_t i = 0; i < g->trend_count; i++) {
        uint16_t slot = (uint16_t)((g->trend_next + w - g->trend_count + i) % w);
        int32_t  x    = w - g->trend_count + i;
        float    v    = g->trend_cols[slot];
        if (isnan(v)) {
            have_prev = false;
            continue;
        }
        float y = trend_y(g, v);
        if (g->trend_fill_cov != NULL) {
            cov_span(g->trend_fill_cov, w, h, x, y, (float)h);
        }
        float lo = have_prev ? fminf(prev_y, y) : y;
        float hi = have_prev ? fmaxf(prev_y, y) : y;
        cov_span(g->trend_line_cov, w, h, x, lo - hw, hi + hw);
        /* Each column of the trace in its value's zone colour. */
        uint16_t  col = trend_color_at(g, v);
        uint16_t *rgb = (uint16_t *)g->trend_line_buf;
        for (int32_t yy = 0; yy < h; yy++) {
            rgb[yy * w + x] = col;
        }
        prev_y    = y;
        have_prev = true;

        g->trend_head       = (lv_point_t){.x = x, .y = (int32_t)lroundf(y)};
        g->trend_head_valid = true;
    }
    if (!have_prev) {
        g->trend_head_valid = false; /* the newest column is a gap: no dot */
    }
}

static void trend_draw_cb(lv_event_t *e)
{
    gauge_render_t *g     = lv_event_get_user_data(e);
    lv_layer_t     *layer = lv_event_get_layer(e);
    const gauge_config_t *c = &g->cfg;
    if (layer == NULL) {
        return;
    }

    lv_area_t pa;
    lv_obj_get_coords(g->parent, &pa);
    lv_area_t a = g->trend_area;
    lv_area_move(&a, pa.x1, pa.y1);

    /* Baseline, so an empty strip still reads as a chart. */
    lv_draw_line_dsc_t ln;
    lv_draw_line_dsc_init(&ln);
    ln.color = mix_black(c->trend.color, 30);
    ln.width = 2;
    ln.p1    = (lv_point_precise_t){.x = a.x1, .y = a.y2};
    ln.p2    = (lv_point_precise_t){.x = a.x2, .y = a.y2};
    lv_draw_line(layer, &ln);

    lv_draw_image_dsc_t img;
    lv_draw_image_dsc_init(&img);
    img.recolor_opa = LV_OPA_COVER;
    if (g->trend_fill_cov != NULL) {
        img.src     = &g->trend_fill_img;
        img.recolor = g->trend_fill_color;
        lv_draw_image(layer, &img, &a);
    }

    /* The trace carries its own colours (RGB565A8), so no recolour. */
    lv_draw_image_dsc_t line;
    lv_draw_image_dsc_init(&line);
    line.src = &g->trend_line_img;
    lv_draw_image(layer, &line, &a);

    /* The newest reading, as a dot the eye can find at a glance. */
    if (g->trend_head_valid) {
        int32_t r = c->trend.line_width_px + 2;
        lv_area_t d = {
            .x1 = a.x1 + g->trend_head.x - r, .y1 = a.y1 + g->trend_head.y - r,
            .x2 = a.x1 + g->trend_head.x + r, .y2 = a.y1 + g->trend_head.y + r,
        };
        lv_draw_rect_dsc_t rd;
        lv_draw_rect_dsc_init(&rd);
        rd.bg_color = c->readout.present ? to_lv(c->readout.color) : lv_color_white();
        rd.bg_opa   = LV_OPA_COVER;
        rd.radius   = LV_RADIUS_CIRCLE;
        lv_draw_rect(layer, &rd, &d);
    }
}

static void trend_reset(gauge_render_t *g)
{
    g->trend_count     = 0;
    g->trend_next      = 0;
    g->trend_sum       = 0.0f;
    g->trend_n         = 0;
    g->trend_col_start = lv_tick_get();
    trend_rasterise(g);
    lv_obj_invalidate(g->trend);
}

/* Add a sample to the current column; close the column, and repaint, once its time is up. */
static void trend_sample(gauge_render_t *g, float value, bool valid)
{
    if (g->trend == NULL) {
        return;
    }
    if (valid) {
        g->trend_sum += value;
        g->trend_n++;
    }

    uint32_t elapsed = lv_tick_elaps(g->trend_col_start);
    if (elapsed < g->trend_col_ms) {
        return;
    }
    /* Keep to the column grid, but don't try to catch up after a long stall. */
    g->trend_col_start = (elapsed < 2 * g->trend_col_ms) ? g->trend_col_start + g->trend_col_ms
                                                         : lv_tick_get();

    g->trend_cols[g->trend_next] = (g->trend_n > 0) ? g->trend_sum / (float)g->trend_n : NAN;
    g->trend_next = (uint16_t)((g->trend_next + 1) % g->trend_w);
    if (g->trend_count < g->trend_w) {
        g->trend_count++;
    }
    g->trend_sum = 0.0f;
    g->trend_n   = 0;

    trend_rasterise(g);
    lv_obj_invalidate(g->trend);
}

static void trend_init_img(lv_image_dsc_t *img, uint8_t *cov, int32_t w, int32_t h)
{
    memset(img, 0, sizeof(*img));
    img->header.magic  = LV_IMAGE_HEADER_MAGIC;
    img->header.cf     = LV_COLOR_FORMAT_A8;
    img->header.w      = (uint32_t)w;
    img->header.h      = (uint32_t)h;
    img->header.stride = (uint32_t)w;
    img->data_size     = (uint32_t)(w * h);
    img->data          = cov;
}

/* Builds the strip. A PSRAM shortfall leaves the gauge without it rather than failing the gauge. */
static void trend_create(gauge_render_t *g, lv_obj_t *parent)
{
    const gauge_config_t *c = &g->cfg;
    int32_t w = c->trend.width_px;
    int32_t h = c->trend.height_px;
    if (w > g->board->width_px) {
        w = g->board->width_px;
    }

    g->trend_cols     = heap_caps_malloc(sizeof(float) * (size_t)w, MALLOC_CAP_SPIRAM);
    g->trend_line_buf = heap_caps_calloc((size_t)w * h, 3, MALLOC_CAP_SPIRAM);
    g->trend_line_cov = (g->trend_line_buf != NULL) ? g->trend_line_buf + (size_t)w * h * 2 : NULL;
    if (c->trend.has_fill) {
        g->trend_fill_cov = heap_caps_malloc((size_t)w * h, MALLOC_CAP_SPIRAM);
    }
    if (g->trend_cols == NULL || g->trend_line_cov == NULL ||
        (c->trend.has_fill && g->trend_fill_cov == NULL)) {
        ESP_LOGW(TAG, "no PSRAM for the trend strip; leaving it out");
        return;
    }

    g->trend_w = w;
    g->trend_h = h;
    int32_t x  = (c->trend.x == INT16_MIN) ? g->cx - w / 2 : c->trend.x;
    /* Auto: in the gap under a 270-degree dial, 0.6 of the way from centre to the panel edge. */
    int32_t y  = (c->trend.y == INT16_MIN) ? g->cy + (int32_t)lroundf(0.6f * (float)g->cy)
                                           : c->trend.y;
    g->trend_area = (lv_area_t){.x1 = x, .y1 = y, .x2 = x + w - 1, .y2 = y + h - 1};

    if (g->trend_fill_cov != NULL) {
        g->trend_fill_color = to_lv(c->trend.fill);
        trend_init_img(&g->trend_fill_img, g->trend_fill_cov, w, h);
    }
    trend_init_img(&g->trend_line_img, g->trend_line_buf, w, h);
    g->trend_line_img.header.cf     = LV_COLOR_FORMAT_RGB565A8;
    g->trend_line_img.header.stride = (uint32_t)(w * 2);
    g->trend_line_img.data_size     = (uint32_t)(w * h * 3);

    g->trend = lv_obj_create(parent);
    if (g->trend == NULL) {
        return;
    }
    lv_obj_remove_style_all(g->trend);
    lv_obj_remove_flag(g->trend, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(g->trend, LV_OBJ_FLAG_CLICKABLE);
    /* Room for the dot, which may sit on the strip's edge. */
    int32_t slack = c->trend.line_width_px + 4;
    lv_obj_set_size(g->trend, w + 2 * slack, h + 2 * slack);
    lv_obj_set_pos(g->trend, x - slack, y - slack);
    lv_obj_add_event_cb(g->trend, trend_draw_cb, LV_EVENT_DRAW_MAIN, g);

    gauge_render_set_trend_window(g, 60);
}

void gauge_render_set_trend_window(gauge_render_t *g, uint32_t seconds)
{
    if (g == NULL || g->trend == NULL || seconds == 0) {
        return;
    }
    uint32_t ms = seconds * 1000u / (uint32_t)g->trend_w;
    if (ms == g->trend_col_ms && g->trend_count > 0) {
        return;
    }
    g->trend_col_ms = ms > 0 ? ms : 1;
    trend_reset(g);
}

/* ------------------------------------------------------------------ readout --------- */

static void update_readout(gauge_render_t *g)
{
    if (g->readout == NULL) {
        return;
    }

    const gauge_config_t *c = &g->cfg;

    if (!g->valid) {
        /*
         * Dashes, not a stale number: admit the sensor is gone. Compared first, like the number
         * below: set every tick, the dashes repainted their box at the full frame rate.
         */
        if (strcmp(lv_label_get_text(g->readout), "---") != 0) {
            lv_label_set_text(g->readout, "---");
        }
        return;
    }

    char num[32];
    format_number(g, c->readout.format, g->displayed, num, sizeof(num));

    char text[96];
    snprintf(text, sizeof(text), "%s%s%s", c->readout.prefix, num, c->readout.suffix);

    /* lv_label_set_text() invalidates even when the text is identical, so compare first. */
    if (strcmp(lv_label_get_text(g->readout), text) != 0) {
        lv_label_set_text(g->readout, text);
    }
}

static void apply_alert_style(gauge_render_t *g)
{
    /*
     * The needle's colour depends on the flash phase, but update_needle() only repaints when the
     * needle moves. A steady value above a threshold would otherwise never show the flash, so
     * repaint the needle's current footprint on every phase change.
     */
    if (g->needle != NULL && g->prev_valid) {
        lv_obj_invalidate_area(g->needle, &g->prev_bbox);
    }
    if (g->icon != NULL) {
        lv_obj_invalidate(g->icon); /* it flashes with the needle */
    }

    if (g->readout == NULL) {
        return;
    }

    lv_color_t color = to_lv(g->cfg.readout.color);

    if (g->alert_active && g->alert_phase) {
        /* Use the colour of the alert that actually fired, not a generic one. */
        for (uint8_t i = 0; i < g->cfg.alert_count; i++) {
            const gauge_alert_t *a = &g->cfg.alerts[i];
            bool fired = (a->has_above && g->displayed > a->above) ||
                         (a->has_below && g->displayed < a->below);
            if (fired) {
                color = to_lv(a->color);
                break;
            }
        }
    }

    lv_obj_set_style_text_color(g->readout, color, LV_PART_MAIN);
}

static void flash_timer_cb(lv_timer_t *t)
{
    gauge_render_t *g = lv_timer_get_user_data(t);
    g->alert_phase    = !g->alert_phase;
    apply_alert_style(g);
}

static void evaluate_alerts(gauge_render_t *g)
{
    int   idx      = -1;
    float flash_hz = 0.0f;

    for (uint8_t i = 0; i < g->cfg.alert_count; i++) {
        const gauge_alert_t *a = &g->cfg.alerts[i];
        if ((a->has_above && g->displayed > a->above) ||
            (a->has_below && g->displayed < a->below)) {
            idx      = i;
            flash_hz = a->flash_hz;
            break;
        }
    }

    /*
     * Act on a change of alert, not only on "some alert" against "none": stepped zones (EGT's
     * yellow, orange, red) hand over from one alert to the next without clearing in between, and
     * the needle, icon and flash rate must follow. Before 2026-11-27 only the readout did.
     */
    bool active = (idx >= 0);
    if (idx == g->active_alert_idx && active == g->alert_active) {
        return;
    }
    g->alert_active = active;

    /* Report the alert that fired, or on clearing, the one that was active. */
    int reported = active ? idx : g->active_alert_idx;
    g->active_alert_idx = (int8_t)idx;
    if (g->alert_cb != NULL && reported >= 0) {
        g->alert_cb(&g->cfg.alerts[reported], active, g->alert_cb_user);
    }

    if (g->flash_timer != NULL) {
        lv_timer_delete(g->flash_timer);
        g->flash_timer = NULL;
    }

    if (active && flash_hz > 0.0f) {
        uint32_t period = (uint32_t)(500.0f / flash_hz); /* half period per toggle */
        g->flash_timer  = lv_timer_create(flash_timer_cb, period, g);
        g->alert_phase  = true;
    } else {
        /* Steady colour when flash-hz is 0, plain colour when the alert clears. */
        g->alert_phase = active;
    }

    apply_alert_style(g);
}

/* ---------------------------------------------------------------------- arc --------- */

/*
 * The <arc> fill: the value as a lit band along the scale. See ADR 0016 and
 * docs/display-pipeline.md ("The arc fill").
 *
 * Everything the fill can light lies in an annulus around the scale. At create, every pixel of
 * that annulus gets:
 *   - unlit: what the face shows there with no fill (the face as render_face() drew it);
 *   - key:   where along the scale it lights, 1..65535. Band and glow pixels take their own angle;
 *            tick pixels take their tick's value, so a tick lights whole as the fill reaches it;
 *   - lit:   band coverage (128 + 0..127) or, outside the band, glow strength (0..127);
 *   - mark:  lit-tick coverage (0..127), bit 7 set for a major tick (lit colour) rather than a
 *            minor (the fill colour).
 * The face canvas is then the live picture: when the value moves, only the pixels whose key lies
 * between the old and the new value are rewritten, lit or unlit, and only their bounding box is
 * invalidated. Labels light whole, from two small pre-rendered tiles each.
 */

#define ARC_KEY_SCALE  65534.0f
#define ARC_GLOW_OPA   0.21f   /* glow strength at the band's edge, falling to 0 at glow px out */
#define ARC_GLOW_A     54      /* the same, out of 255 */
#define ARC_RECOLOR_MS 250     /* a value sitting on a zone edge recolours the fill at most this often */

typedef struct arc_row {
    int16_t  xl1, xl2;  /**< First run of annulus pixels in the row (xl2 < xl1: none). */
    int16_t  xr1, xr2;  /**< Second run, right of the hole (xr2 < xr1: none). */
    uint32_t off;       /**< Index of the row's first pixel in the planes. */
} arc_row_t;

typedef struct arc_label {
    lv_area_t area;     /**< Canvas coordinates. */
    uint16_t  key;
    bool      lit;
    uint16_t *px_lit;   /**< PSRAM, w x h. */
    uint16_t *px_unlit;
} arc_label_t;

static uint16_t arc_key(float frac)
{
    if (frac < 0.0f) {
        frac = 0.0f;
    } else if (frac > 1.0f) {
        frac = 1.0f;
    }
    return (uint16_t)(lroundf(frac * ARC_KEY_SCALE) + 1);
}

/* Fraction along the scale of a canvas point, or a value above 1 in the dial's gap. */
static float arc_frac_at(const gauge_render_t *g, float dx, float dy)
{
    float deg = atan2f(dx, -dy) * (180.0f / 3.14159265358979f); /* clockwise from 12 */
    float sw  = g->cfg.face.sweep;
    float rel = (sw >= 0.0f) ? deg - g->cfg.face.start_angle : g->cfg.face.start_angle - deg;
    rel       = fmodf(rel, 360.0f);
    if (rel < 0.0f) {
        rel += 360.0f;
    }
    return rel / fabsf(sw);
}

static float value_frac(const gauge_render_t *g, float v)
{
    const gauge_config_t *c = &g->cfg;
    return (v - c->source.min) / (c->source.max - c->source.min);
}

/*
 * fg over bg at alpha a (0..255), in 32 steps: the three fields spread into one word so a single
 * multiply blends them. A recolour runs this on every lit pixel, so it has to be cheap.
 */
static inline uint16_t blend565(uint16_t bg, uint16_t fg, uint32_t a)
{
    uint32_t a5 = (a + 4) >> 3;
    if (a5 == 0) {
        return bg;
    }
    if (a5 >= 32) {
        return fg;
    }
    uint32_t b = ((uint32_t)bg | ((uint32_t)bg << 16)) & 0x07E0F81Fu;
    uint32_t f = ((uint32_t)fg | ((uint32_t)fg << 16)) & 0x07E0F81Fu;
    uint32_t r = ((((f - b) * a5) >> 5) + b) & 0x07E0F81Fu;
    return (uint16_t)(r | (r >> 16));
}

static lv_color_t mix_color(lv_color_t a, lv_color_t b, float t)
{
    return lv_color_make((uint8_t)lroundf(a.red + (b.red - a.red) * t),
                         (uint8_t)lroundf(a.green + (b.green - a.green) * t),
                         (uint8_t)lroundf(a.blue + (b.blue - a.blue) * t));
}

/* The fill's colours for the zone the gauge is in: an active alert's colour, or the arc's own. */
static void arc_set_zone(gauge_render_t *g, int8_t zone)
{
    const gauge_config_t *c = &g->cfg;
    lv_color_t fill, start;
    if (zone >= 0) {
        /* As on the Modern dashboard: a zone fades up from a dark shade of its own colour. */
        fill  = to_lv(c->alerts[zone].color);
        start = mix_color(to_lv(c->face.background), fill, 0.35f);
    } else {
        fill  = to_lv(c->arc.color);
        start = to_lv(c->arc.start_color);
    }
    for (int i = 0; i < 256; i++) {
        g->arc_lut[i] = lv_color_to_u16(mix_color(start, fill, (float)i / 255.0f));
    }
    g->arc_fill = fill;
    g->arc_zone = zone;
}

static inline uint16_t arc_compose(const gauge_render_t *g, uint32_t i, uint16_t fill)
{
    uint16_t c    = g->arc_unlit[i];
    uint8_t  lit  = g->arc_lit[i];
    uint8_t  mark = g->arc_mark[i];

    if (lit >= 128) {
        c = blend565(c, fill, ARC_GLOW_A);
        c = blend565(c, g->arc_lut[g->arc_key[i] >> 8], (uint32_t)(lit - 128) * 2 + 1);
    } else if (lit > 0) {
        c = blend565(c, fill, lit);
    }
    if (mark & 0x7f) {
        uint16_t ink = (mark & 0x80) ? g->arc_lit565 : fill;
        c            = blend565(c, ink, (uint32_t)(mark & 0x7f) * 2 + 1);
    }
    return c;
}

static void area_grow(lv_area_t *a, bool *have, int32_t x, int32_t y)
{
    if (!*have) {
        *a    = (lv_area_t){.x1 = x, .y1 = y, .x2 = x, .y2 = y};
        *have = true;
        return;
    }
    a->x1 = LV_MIN(a->x1, x);
    a->y1 = LV_MIN(a->y1, y);
    a->x2 = LV_MAX(a->x2, x);
    a->y2 = LV_MAX(a->y2, y);
}

static void invalidate_canvas_area(gauge_render_t *g, const lv_area_t *canvas_area)
{
    lv_area_t fa;
    lv_obj_get_coords(g->face, &fa);
    lv_area_t a = *canvas_area;
    lv_area_move(&a, fa.x1, fa.y1);
    lv_obj_invalidate_area(g->face, &a);
}

/*
 * Rewrite the annulus pixels inside @p box whose state differs between keys @p from and @p to (or
 * every lit pixel, when @p all), in the state for g->arc_cur. Invalidates what changed.
 */
static void arc_repaint(gauge_render_t *g, const lv_area_t *box, uint16_t lo, uint16_t hi, bool all)
{
    lv_draw_buf_t *buf    = lv_canvas_get_draw_buf(g->face);
    uint8_t       *data   = buf->data;
    size_t         stride = buf->header.stride;
    lv_area_t      dirty;
    bool           have = false;
    uint16_t       fill = lv_color_to_u16(g->arc_fill);

    int32_t y1 = LV_MAX(box->y1, g->arc_y1);
    int32_t y2 = LV_MIN(box->y2, g->arc_y2);
    for (int32_t y = y1; y <= y2; y++) {
        const arc_row_t *row = &g->arc_rows[y - g->arc_y1];
        uint16_t        *px  = (uint16_t *)(data + (size_t)y * stride);
        for (int run = 0; run < 2; run++) {
            int32_t  r1   = run ? row->xr1 : row->xl1;
            int32_t  r2   = run ? row->xr2 : row->xl2;
            uint32_t base = row->off + (run ? (uint32_t)(row->xl2 - row->xl1 + 1) : 0);
            int32_t  x1   = LV_MAX(r1, box->x1);
            int32_t  x2   = LV_MIN(r2, box->x2);
            for (int32_t x = x1; x <= x2; x++) {
                uint32_t i = base + (uint32_t)(x - r1);
                uint16_t k = g->arc_key[i];
                if (k == 0) {
                    continue; /* nothing to light here */
                }
                bool lit = (k <= g->arc_cur);
                if (all ? !lit : !(k > lo && k <= hi)) {
                    continue;
                }
                uint16_t c = lit ? arc_compose(g, i, fill) : g->arc_unlit[i];
                if (px[x] != c) {
                    px[x] = c;
                    area_grow(&dirty, &have, x, y);
                }
            }
        }
    }
    if (have) {
        invalidate_canvas_area(g, &dirty);
    }

    for (uint16_t i = 0; i < g->arc_label_count; i++) {
        arc_label_t *l   = &g->arc_labels[i];
        bool         lit = (l->key <= g->arc_cur);
        if (lit == l->lit) {
            continue;
        }
        l->lit = lit;
        const uint16_t *src = lit ? l->px_lit : l->px_unlit;
        int32_t         w   = lv_area_get_width(&l->area);
        for (int32_t y = l->area.y1; y <= l->area.y2; y++) {
            memcpy(data + (size_t)y * stride + (size_t)l->area.x1 * 2,
                   src + (size_t)(y - l->area.y1) * w, (size_t)w * 2);
        }
        invalidate_canvas_area(g, &l->area);
    }
}

/* The canvas box holding the annulus between fractions f0 and f1 of the scale. */
static void arc_sector_box(const gauge_render_t *g, float f0, float f1, lv_area_t *out)
{
    bool    have = false;
    float   r[2] = {(float)g->arc_r_in, (float)g->arc_r_out};
    float   sw   = g->cfg.face.sweep;
    float   d0   = g->cfg.face.start_angle + f0 * sw;
    float   d1   = g->cfg.face.start_angle + f1 * sw;
    if (d1 < d0) {
        float t = d0;
        d0      = d1;
        d1      = t;
    }
    for (int k = 0; k < 2; k++) {
        int32_t x, y;
        polar(g->cx, g->cy, r[k], d0, &x, &y);
        area_grow(out, &have, x, y);
        polar(g->cx, g->cy, r[k], d1, &x, &y);
        area_grow(out, &have, x, y);
    }
    /* The outer circle's extremes, where the sector crosses 12, 3, 6 or 9 o'clock. */
    for (float q = ceilf(d0 / 90.0f) * 90.0f; q <= d1; q += 90.0f) {
        int32_t x, y;
        polar(g->cx, g->cy, r[1], q, &x, &y);
        area_grow(out, &have, x, y);
    }
    out->x1 -= 2;
    out->y1 -= 2;
    out->x2 += 2;
    out->y2 += 2;
}

/* Move the fill to the displayed value, and the head bar with it. */
static void arc_head_update(gauge_render_t *g);

static void update_arc(gauge_render_t *g)
{
    if (!g->arc_on) {
        return;
    }

    /* Zone first: a recolour repaints every lit pixel, so it is rate-limited at a zone's edge. */
    if (g->active_alert_idx != g->arc_zone &&
        (g->arc_zone_ms == 0 || lv_tick_elaps(g->arc_zone_ms) >= ARC_RECOLOR_MS)) {
        arc_set_zone(g, g->active_alert_idx);
        g->arc_zone_ms = lv_tick_get();
        lv_area_t box  = {.x1 = 0, .y1 = 0, .x2 = g->board->width_px - 1, .y2 = g->board->height_px - 1};
        arc_repaint(g, &box, 0, 0, true);
        if (g->head_valid) {
            lv_obj_invalidate_area(g->head, &g->head_bbox);
        }
    }

    float    frac = value_frac(g, g->displayed);
    uint16_t cur  = g->valid ? arc_key(frac) : 0;
    if (cur != g->arc_cur) {
        uint16_t lo = LV_MIN(cur, g->arc_cur);
        uint16_t hi = LV_MAX(cur, g->arc_cur);
        g->arc_cur  = cur;

        /* Ticks light by their own value, so reach half a tick either side of the slice. */
        float     f0 = (lo > 0 ? (float)(lo - 1) : 0.0f) / ARC_KEY_SCALE - g->arc_margin;
        float     f1 = (float)(hi - 1) / ARC_KEY_SCALE + g->arc_margin;
        lv_area_t box;
        arc_sector_box(g, LV_MAX(f0, 0.0f), LV_MIN(f1, 1.0f), &box);
        arc_repaint(g, &box, lo, hi, false);
    }
    arc_head_update(g);
}

/* ------------------------------------------------------------------- head bar ------ */

static void head_draw_cb(lv_event_t *e)
{
    gauge_render_t *g     = lv_event_get_user_data(e);
    lv_layer_t     *layer = lv_event_get_layer(e);
    if (layer == NULL || !g->head_valid) {
        return;
    }

    /* A halo in the fill's colour, then the bar: the brightest thing on the scale. */
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.p1          = g->head_p1;
    dsc.p2          = g->head_p2;
    dsc.round_start = 1;
    dsc.round_end   = 1;
    dsc.color       = g->arc_fill;
    dsc.opa         = (lv_opa_t)115; /* 45% */
    dsc.width       = g->cfg.arc.head_width_px + 5;
    lv_draw_line(layer, &dsc);

    dsc.color = to_lv(g->cfg.arc.head_color);
    dsc.opa   = LV_OPA_COVER;
    dsc.width = g->cfg.arc.head_width_px;
    lv_draw_line(layer, &dsc);
}

static void arc_head_update(gauge_render_t *g)
{
    if (g->head == NULL) {
        return;
    }
    float frac = value_frac(g, g->displayed);
    bool  show = g->valid && frac > 0.001f;

    lv_point_precise_t p1 = {0}, p2 = {0};
    if (show) {
        lv_area_t pa;
        lv_obj_get_coords(g->parent, &pa);
        float rad = DEG2RAD(value_to_deg(g, g->displayed));
        float dx = sinf(rad), dy = -cosf(rad);
        float ro = (float)g->arc_outer + 3.0f;
        float ri = (float)(g->arc_outer - g->cfg.arc.width_px) - 3.0f;
        p1       = (lv_point_precise_t){.x = pa.x1 + (int32_t)lroundf(g->cx + dx * ro),
                                        .y = pa.y1 + (int32_t)lroundf(g->cy + dy * ro)};
        p2       = (lv_point_precise_t){.x = pa.x1 + (int32_t)lroundf(g->cx + dx * ri),
                                        .y = pa.y1 + (int32_t)lroundf(g->cy + dy * ri)};
    }

    if (show == g->head_valid && (!show || (memcmp(&p1, &g->head_p1, sizeof(p1)) == 0 &&
                                            memcmp(&p2, &g->head_p2, sizeof(p2)) == 0))) {
        return; /* same pixels */
    }
    if (g->head_valid) {
        lv_obj_invalidate_area(g->head, &g->head_bbox);
    }
    g->head_valid = show;
    if (!show) {
        return;
    }
    g->head_p1        = p1;
    g->head_p2        = p2;
    int32_t   slack   = (g->cfg.arc.head_width_px + 5) / 2 + 3;
    g->head_bbox      = (lv_area_t){
        .x1 = LV_MIN(p1.x, p2.x) - slack, .y1 = LV_MIN(p1.y, p2.y) - slack,
        .x2 = LV_MAX(p1.x, p2.x) + slack, .y2 = LV_MAX(p1.y, p2.y) + slack,
    };
    lv_obj_invalidate_area(g->head, &g->head_bbox);
}

/* --------------------------------------------------------------- arc set-up ------ */

static void arc_free(gauge_render_t *g)
{
    for (uint16_t i = 0; i < g->arc_label_count; i++) {
        free(g->arc_labels[i].px_lit);
        free(g->arc_labels[i].px_unlit);
    }
    free(g->arc_labels);
    free(g->arc_rows);
    free(g->arc_unlit);
    free(g->arc_key);
    free(g->arc_lit);
    free(g->arc_mark);
    g->arc_labels      = NULL;
    g->arc_label_count = 0;
    g->arc_rows        = NULL;
    g->arc_unlit       = NULL;
    g->arc_key         = NULL;
    g->arc_lit         = NULL;
    g->arc_mark        = NULL;
    g->arc_on          = false;
}

/* Read the canvas's coverage of a capture pass (white on black) into the mark plane. */
static void arc_capture_marks(gauge_render_t *g, bool major)
{
    const gauge_config_t *c      = &g->cfg;
    lv_draw_buf_t        *buf    = lv_canvas_get_draw_buf(g->face);
    size_t                stride = buf->header.stride;
    float                 step   = major ? c->face.ticks.major_every : c->face.ticks.minor_every;
    float                 span   = c->source.max - c->source.min;

    for (int32_t y = g->arc_y1; y <= g->arc_y2; y++) {
        const arc_row_t *row = &g->arc_rows[y - g->arc_y1];
        const uint16_t  *px  = (const uint16_t *)(buf->data + (size_t)y * stride);
        for (int run = 0; run < 2; run++) {
            int32_t  r1   = run ? row->xr1 : row->xl1;
            int32_t  r2   = run ? row->xr2 : row->xl2;
            uint32_t base = row->off + (run ? (uint32_t)(row->xl2 - row->xl1 + 1) : 0);
            for (int32_t x = r1; x <= r2; x++) {
                uint32_t cov = (px[x] >> 5) & 0x3f; /* green, 6 bits: white ink on black */
                if (cov == 0) {
                    continue;
                }
                uint32_t i = base + (uint32_t)(x - r1);
                if (!major && (g->arc_mark[i] & 0x80)) {
                    continue;
                }
                /* The tick's own value: it lights whole as the fill reaches it. */
                float f = arc_frac_at(g, (float)(x - g->cx), (float)(y - g->cy));
                if (f > 1.0f) {
                    /* In the gap: the end it is nearer. */
                    float past_end   = f - 1.0f;
                    float before_min = 360.0f / fabsf(c->face.sweep) - f;
                    f                = (past_end < before_min) ? 1.0f : 0.0f;
                }
                float v  = c->source.min + LV_CLAMP(0.0f, f, 1.0f) * span;
                float vs = c->source.min + roundf((v - c->source.min) / step) * step;
                g->arc_mark[i] = (uint8_t)((major ? 0x80 : 0) | (cov * 2 + (cov >> 5)));
                g->arc_key[i]  = arc_key(value_frac(g, vs));
            }
        }
    }
}

/* Copy a canvas box into a tile. */
static void canvas_copy(gauge_render_t *g, const lv_area_t *a, uint16_t *dst)
{
    lv_draw_buf_t *buf = lv_canvas_get_draw_buf(g->face);
    int32_t        w   = lv_area_get_width(a);
    for (int32_t y = a->y1; y <= a->y2; y++) {
        memcpy(dst + (size_t)(y - a->y1) * w,
               buf->data + (size_t)y * buf->header.stride + (size_t)a->x1 * 2, (size_t)w * 2);
    }
}

/*
 * Build the fill's planes, then draw the face proper. Called in place of render_face(). A PSRAM
 * shortfall leaves the face without its fill (and logs it) rather than failing the gauge.
 */
static void arc_prepare(gauge_render_t *g)
{
    const gauge_config_t *c = &g->cfg;
    int32_t               W = g->board->width_px;
    int32_t               H = g->board->height_px;

    g->arc_outer   = c->arc.radius_px ? c->arc.radius_px : g->radius;
    int32_t inner  = g->arc_outer - LV_MIN((int32_t)c->arc.width_px, g->arc_outer - 1);
    int32_t r_in   = inner - c->arc.glow_px - 1;
    int32_t r_out  = g->arc_outer + c->arc.glow_px + 1;
    bool    ticks  = c->arc.lit_ticks && c->face.ticks.present;
    if (ticks) {
        /* Built-in ticks hang inward from the tick circle; shaped ones can reach either way. */
        int32_t t_out = tick_outer_radius(g);
        int32_t reach = LV_MAX(major_tick_reach(g), (int32_t)c->face.ticks.minor_len_px);
        int32_t out   = 0;
        const gauge_shape_t *shapes[2] = {&c->face.ticks.major_shape, &c->face.ticks.minor_shape};
        for (int k = 0; k < 2; k++) {
            if (gauge_shape_is_set(shapes[k])) {
                int32_t e = (int32_t)ceilf(gauge_shape_extent(shapes[k]));
                reach     = LV_MAX(reach, e);
                out       = LV_MAX(out, e);
            }
        }
        r_in  = LV_MIN(r_in, t_out - reach - 3);
        r_out = LV_MAX(r_out, t_out + out + 3);
    }
    r_in         = LV_MAX(r_in, 0);
    g->arc_r_in  = r_in;
    g->arc_r_out = r_out;
    g->arc_y1    = LV_MAX(g->cy - r_out, 0);
    g->arc_y2    = LV_MIN(g->cy + r_out, H - 1);

    /* Rows and their runs: pixels whose centre lies between r_in and r_out. */
    g->arc_rows = heap_caps_calloc((size_t)(g->arc_y2 - g->arc_y1 + 1), sizeof(arc_row_t),
                                   MALLOC_CAP_SPIRAM);
    if (g->arc_rows == NULL) {
        goto nomem;
    }
    uint32_t n = 0;
    for (int32_t y = g->arc_y1; y <= g->arc_y2; y++) {
        arc_row_t *row = &g->arc_rows[y - g->arc_y1];
        int32_t    dy  = y - g->cy;
        int32_t    xo  = (int32_t)floorf(sqrtf((float)(r_out * r_out - dy * dy)));
        row->off       = n;
        row->xl1       = (int16_t)LV_MAX(g->cx - xo, 0);
        row->xr2       = (int16_t)LV_MIN(g->cx + xo, W - 1);
        if (abs(dy) < r_in) {
            int32_t xi = (int32_t)ceilf(sqrtf((float)(r_in * r_in - dy * dy)));
            row->xl2   = (int16_t)(g->cx - xi);
            row->xr1   = (int16_t)(g->cx + xi);
        } else {
            row->xl2 = row->xr2; /* one run */
            row->xr1 = (int16_t)(row->xr2 + 1);
        }
        n += (uint32_t)LV_MAX(row->xl2 - row->xl1 + 1, 0) + (uint32_t)LV_MAX(row->xr2 - row->xr1 + 1, 0);
    }
    g->arc_n     = n;
    g->arc_unlit = heap_caps_malloc((size_t)n * 2, MALLOC_CAP_SPIRAM);
    g->arc_key   = heap_caps_calloc(n, 2, MALLOC_CAP_SPIRAM);
    g->arc_lit   = heap_caps_calloc(n, 1, MALLOC_CAP_SPIRAM);
    g->arc_mark  = heap_caps_calloc(n, 1, MALLOC_CAP_SPIRAM);
    if (g->arc_unlit == NULL || g->arc_key == NULL || g->arc_lit == NULL || g->arc_mark == NULL) {
        goto nomem;
    }

    /* Band and glow, from each pixel's distance to the band's edges. */
    float glow = (float)c->arc.glow_px;
    for (int32_t y = g->arc_y1; y <= g->arc_y2; y++) {
        const arc_row_t *row = &g->arc_rows[y - g->arc_y1];
        for (int run = 0; run < 2; run++) {
            int32_t  r1   = run ? row->xr1 : row->xl1;
            int32_t  r2   = run ? row->xr2 : row->xl2;
            uint32_t base = row->off + (run ? (uint32_t)(row->xl2 - row->xl1 + 1) : 0);
            for (int32_t x = r1; x <= r2; x++) {
                float dx = (float)(x - g->cx), dy = (float)(y - g->cy);
                float f  = arc_frac_at(g, dx, dy);
                if (f > 1.0f) {
                    continue; /* the dial's gap */
                }
                float    r   = sqrtf(dx * dx + dy * dy);
                float    cov = fminf(r - (float)inner + 0.5f, (float)g->arc_outer - r + 0.5f);
                uint32_t i   = base + (uint32_t)(x - r1);
                if (cov > 0.0f) {
                    g->arc_lit[i] = (uint8_t)(128 + lroundf(fminf(cov, 1.0f) * 127.0f));
                } else if (glow > 0.0f && -cov < glow) {
                    float a = ARC_GLOW_OPA * (1.0f + cov / glow);
                    g->arc_lit[i] = (uint8_t)LV_MIN(lroundf(a * 255.0f), 127);
                }
                if (g->arc_lit[i] != 0) {
                    g->arc_key[i] = LV_MAX(arc_key(f), 2); /* key 1 is for marks at the scale's start */
                }
            }
        }
    }

    /* Ticks: render each kind alone, white on black, and read back its coverage. */
    lv_color_t white = lv_color_white();
    if (ticks) {
        if (c->face.ticks.major_every > 0.0f) {
            render_face(g, FACE_MAJOR, &white, &white);
            arc_capture_marks(g, true);
        }
        if (c->face.ticks.minor_every > 0.0f) {
            render_face(g, FACE_MINOR, &white, &white);
            arc_capture_marks(g, false);
        }
        float span     = c->source.max - c->source.min;
        float step     = c->face.ticks.minor_every > 0.0f ? c->face.ticks.minor_every
                                                          : c->face.ticks.major_every;
        g->arc_margin  = (step > 0.0f ? 0.5f * step / span : 0.0f) + 0.004f;
    } else {
        g->arc_margin = 0.004f;
    }

    /* Labels: a lit and an unlit tile each, swapped as the fill passes. */
    lv_color_t lit_ink = to_lv(c->arc.lit_color);
    uint16_t   count   = 0;
    if (c->arc.lit_ticks && c->face.labels.present) {
        float   v;
        char    text[16];
        int32_t x, y;
        while (label_at(g, count, &v, text, sizeof(text), &x, &y)) {
            count++;
        }
    }
    if (count > 0) {
        g->arc_labels = heap_caps_calloc(count, sizeof(arc_label_t), MALLOC_CAP_SPIRAM);
        if (g->arc_labels == NULL) {
            goto nomem;
        }
        const lv_font_t *font = font_by_name(c->face.labels.font);
        /* The whole face with its labels lit, so a tile carries whatever else is in its box. */
        render_face(g, FACE_ALL, NULL, &lit_ink);

        for (uint16_t i = 0; i < count; i++) {
            float   v;
            char    text[16];
            int32_t x, y;
            label_at(g, i, &v, text, sizeof(text), &x, &y);
            lv_point_t sz;
            lv_text_get_size(&sz, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            int32_t      lh = lv_font_get_line_height(font);
            arc_label_t *l  = &g->arc_labels[i];
            l->area = (lv_area_t){
                .x1 = LV_MAX(x - sz.x / 2 - 3, 0), .y1 = LV_MAX(y - lh / 2 - 2, 0),
                .x2 = LV_MIN(x + sz.x / 2 + 3, W - 1), .y2 = LV_MIN(y + lh / 2 + 2, H - 1),
            };
            l->key      = arc_key(value_frac(g, v));
            size_t px   = (size_t)lv_area_get_width(&l->area) * lv_area_get_height(&l->area);
            l->px_lit   = heap_caps_malloc(px * 2, MALLOC_CAP_SPIRAM);
            l->px_unlit = heap_caps_malloc(px * 2, MALLOC_CAP_SPIRAM);
            g->arc_label_count = (uint16_t)(i + 1);
            if (l->px_lit == NULL || l->px_unlit == NULL) {
                goto nomem;
            }
            canvas_copy(g, &l->area, l->px_lit);
        }
    }

    /* The face proper, which is also the unlit picture. */
    render_face(g, FACE_ALL, NULL, NULL);
    {
        lv_draw_buf_t *buf = lv_canvas_get_draw_buf(g->face);
        for (int32_t y = g->arc_y1; y <= g->arc_y2; y++) {
            const arc_row_t *row = &g->arc_rows[y - g->arc_y1];
            const uint16_t  *px  = (const uint16_t *)(buf->data + (size_t)y * buf->header.stride);
            int32_t          nl  = LV_MAX(row->xl2 - row->xl1 + 1, 0);
            int32_t          nr  = LV_MAX(row->xr2 - row->xr1 + 1, 0);
            memcpy(&g->arc_unlit[row->off], &px[row->xl1], (size_t)nl * 2);
            if (nr > 0) {
                memcpy(&g->arc_unlit[row->off + nl], &px[row->xr1], (size_t)nr * 2);
            }
        }
    }
    for (uint16_t i = 0; i < g->arc_label_count; i++) {
        canvas_copy(g, &g->arc_labels[i].area, g->arc_labels[i].px_unlit);
    }

    g->arc_lit565 = lv_color_to_u16(lit_ink);
    arc_set_zone(g, -1);
    g->arc_cur = 0;
    g->arc_on  = true;
    ESP_LOGI(TAG, "arc fill: %" PRIu32 " px between r %" PRId32 " and %" PRId32 ", %u labels, %uKB",
             n, r_in, r_out, (unsigned)g->arc_label_count, (unsigned)((size_t)n * 6 / 1024));
    return;

nomem:
    ESP_LOGW(TAG, "no PSRAM for the arc fill; leaving it out");
    arc_free(g);
    render_face(g, FACE_ALL, NULL, NULL);
}

/* ------------------------------------------------------------------- public --------- */

esp_err_t gauge_render_create(lv_obj_t *parent, const gauge_config_t *cfg,
                              const board_profile_t *board, gauge_render_t **out)
{
    ESP_RETURN_ON_FALSE(parent && cfg && board && out, ESP_ERR_INVALID_ARG, TAG, "bad args");

    /*
     * PSRAM, explicitly. With its embedded config this struct is a few KB, and plain calloc()
     * places anything under 4KB in internal RAM, which WiFi needs (docs/performance.md).
     */
    gauge_render_t *g = heap_caps_calloc(1, sizeof(gauge_render_t), MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(g != NULL, ESP_ERR_NO_MEM, TAG, "no memory for gauge");

    g->cfg    = *cfg;
    g->board  = board;
    g->parent = parent;
    g->active_alert_idx = -1;
    g->arc_zone         = -1;

    int32_t w = board->width_px;
    int32_t h = board->height_px;
    g->cx     = w / 2;
    g->cy     = h / 2;

    g->radius = (cfg->face.radius_px > 0) ? cfg->face.radius_px
                                          : board_profile_max_radius(board);

    esp_err_t ret = ESP_OK; /* ESP_GOTO_ON_FALSE assigns to a variable named `ret` */

    /* May clear the custom needle and hub from g->cfg if PSRAM runs short; read g->cfg below. */
    prepare_shapes(g);

    /* --- face canvas, full panel, in PSRAM --- */
    uint32_t face_stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB565);
    size_t   face_size   = (size_t)face_stride * h;

    g->face_buf = heap_caps_malloc(face_size, MALLOC_CAP_SPIRAM);
    ESP_GOTO_ON_FALSE(g->face_buf != NULL, ESP_ERR_NO_MEM, fail, TAG,
                      "no PSRAM for %u byte face buffer", (unsigned)face_size);

    g->face = lv_canvas_create(parent);
    ESP_GOTO_ON_FALSE(g->face != NULL, ESP_ERR_NO_MEM, fail, TAG, "face canvas failed");
    lv_canvas_set_buffer(g->face, g->face_buf, w, h, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(g->face, 0, 0);

    if (g->cfg.arc.present) {
        arc_prepare(g);
    } else {
        render_face(g, FACE_ALL, NULL, NULL);
    }

    /* --- sparkline strip: over the face, under the needle --- */
    if (cfg->trend.present) {
        trend_create(g, parent);
    }

    /* --- icon: over the face, under the needle; repainted only when the alert colour changes --- */
    if (g->cfg.icon.shape.part_count > 0) {
        g->icon = lv_obj_create(parent);
        if (g->icon != NULL) {
            lv_obj_remove_style_all(g->icon);
            lv_obj_remove_flag(g->icon, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(g->icon, LV_OBJ_FLAG_CLICKABLE);
            lv_area_t box = g->icon_parts[0].area;
            for (uint8_t i = 1; i < g->cfg.icon.shape.part_count; i++) {
                box.x1 = LV_MIN(box.x1, g->icon_parts[i].area.x1);
                box.y1 = LV_MIN(box.y1, g->icon_parts[i].area.y1);
                box.x2 = LV_MAX(box.x2, g->icon_parts[i].area.x2);
                box.y2 = LV_MAX(box.y2, g->icon_parts[i].area.y2);
            }
            lv_obj_set_pos(g->icon, box.x1, box.y1);
            lv_obj_set_size(g->icon, lv_area_get_width(&box), lv_area_get_height(&box));
            lv_obj_add_event_cb(g->icon, icon_draw_cb, LV_EVENT_DRAW_MAIN, g);
        }
    }

    /* --- peak marker: under the needle, over the face --- */
    if (cfg->peak.present) {
        g->peak_marker = lv_obj_create(parent);
        ESP_GOTO_ON_FALSE(g->peak_marker != NULL, ESP_ERR_NO_MEM, fail, TAG, "peak marker failed");
        lv_obj_remove_style_all(g->peak_marker);
        lv_obj_remove_flag(g->peak_marker, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(g->peak_marker, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_size(g->peak_marker, g->radius * 2 + 16, g->radius * 2 + 16);
        lv_obj_set_pos(g->peak_marker, g->cx - g->radius - 8, g->cy - g->radius - 8);
        lv_obj_add_event_cb(g->peak_marker, peak_draw_cb, LV_EVENT_DRAW_MAIN, g);
    }

    /* --- needle: a bare object sized to the polygon, drawn by needle_draw_cb --- */
    g->needle_len = (cfg->needle.length_px > 0) ? cfg->needle.length_px
                                                : (int32_t)((float)g->radius * 0.72f);

    /* --- the arc fill's head bar: over the face, where a needle would be --- */
    if (g->arc_on && cfg->arc.head_width_px > 0) {
        g->head = lv_obj_create(parent);
        if (g->head != NULL) {
            lv_obj_remove_style_all(g->head);
            lv_obj_remove_flag(g->head, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(g->head, LV_OBJ_FLAG_CLICKABLE);
            int32_t reach = g->arc_outer + 8;
            lv_obj_set_size(g->head, reach * 2, reach * 2);
            lv_obj_set_pos(g->head, g->cx - reach, g->cy - reach);
            lv_obj_add_event_cb(g->head, head_draw_cb, LV_EVENT_DRAW_MAIN, g);
        }
    }

    if (g->cfg.needle.style != GAUGE_NEEDLE_NONE || gauge_shape_is_set(&g->cfg.needle.shape)) {
    g->needle = lv_obj_create(parent);
    ESP_GOTO_ON_FALSE(g->needle != NULL, ESP_ERR_NO_MEM, fail, TAG, "needle failed");
    lv_obj_remove_style_all(g->needle);
    lv_obj_remove_flag(g->needle, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(g->needle, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g->needle, needle_draw_cb, LV_EVENT_DRAW_MAIN, g);

    /*
     * Covers the whole area the needle can sweep, and never moves. Drawing is clipped to
     * whatever we invalidate, so a large object costs nothing -- see update_needle().
     */
    {
        int32_t reach = gauge_shape_is_set(&g->cfg.needle.shape)
            ? (int32_t)ceilf(g->needle_extent) + 8
            : g->needle_len + cfg->needle.tail_px + cfg->needle.width_px + 8;
        lv_obj_set_size(g->needle, reach * 2, reach * 2);
        lv_obj_set_pos(g->needle, g->cx - reach, g->cy - reach);
    }
    }

    /* --- centre hub, above the needle --- */
    if (gauge_shape_is_set(&g->cfg.needle.hub_shape)) {
        g->hub = lv_obj_create(parent);
        if (g->hub != NULL) {
            lv_obj_remove_style_all(g->hub);
            lv_obj_remove_flag(g->hub, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_remove_flag(g->hub, LV_OBJ_FLAG_CLICKABLE);

            /* Static: cover the union of the parts, rasterised once in prepare_shapes(). */
            lv_area_t box = g->hub_parts[0].area;
            for (uint8_t i = 1; i < g->cfg.needle.hub_shape.part_count; i++) {
                box.x1 = LV_MIN(box.x1, g->hub_parts[i].area.x1);
                box.y1 = LV_MIN(box.y1, g->hub_parts[i].area.y1);
                box.x2 = LV_MAX(box.x2, g->hub_parts[i].area.x2);
                box.y2 = LV_MAX(box.y2, g->hub_parts[i].area.y2);
            }
            lv_obj_set_pos(g->hub, box.x1, box.y1);
            lv_obj_set_size(g->hub, lv_area_get_width(&box), lv_area_get_height(&box));
            lv_obj_add_event_cb(g->hub, hub_draw_cb, LV_EVENT_DRAW_MAIN, g);
        }
    } else if (cfg->needle.pivot_radius_px > 0) {
        int32_t r = cfg->needle.pivot_radius_px;
        g->hub    = lv_obj_create(parent);
        if (g->hub != NULL) {
            lv_obj_remove_style_all(g->hub);
            lv_obj_remove_flag(g->hub, LV_OBJ_FLAG_SCROLLABLE);
            /* Taps on the dial clear the peak; the hub must not swallow them. */
            lv_obj_remove_flag(g->hub, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_size(g->hub, r * 2, r * 2);
            lv_obj_set_pos(g->hub, g->cx - r, g->cy - r);
            lv_obj_set_style_radius(g->hub, LV_RADIUS_CIRCLE, LV_PART_MAIN);
            lv_obj_set_style_bg_color(g->hub, to_lv(cfg->needle.color), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(g->hub, LV_OPA_COVER, LV_PART_MAIN);
        }
    }

    /*
     * Readout: sized to its content, not to the panel. A full-width label would dirty the
     * whole width of the screen on every value change. lv_obj_align is retained across size
     * changes, so the text stays centred as its width varies.
     */
    if (cfg->readout.present) {
        g->readout = lv_label_create(parent);
        ESP_GOTO_ON_FALSE(g->readout != NULL, ESP_ERR_NO_MEM, fail, TAG, "readout failed");

        lv_obj_set_style_text_font(g->readout, font_by_name(cfg->readout.font), LV_PART_MAIN);
        lv_obj_set_style_text_color(g->readout, to_lv(cfg->readout.color), LV_PART_MAIN);
        lv_obj_set_width(g->readout, LV_SIZE_CONTENT);

        int32_t rx = (cfg->readout.x == INT16_MIN) ? g->cx : cfg->readout.x;
        lv_obj_align(g->readout, LV_ALIGN_TOP_MID, rx - w / 2, cfg->readout.y);
    }

    /* --- peak readout, below the live readout --- */
    if (cfg->peak.present && cfg->peak.show_value) {
        g->peak_label = lv_label_create(parent);
        ESP_GOTO_ON_FALSE(g->peak_label != NULL, ESP_ERR_NO_MEM, fail, TAG, "peak label failed");

        lv_obj_set_style_text_font(g->peak_label, font_by_name(cfg->peak.font), LV_PART_MAIN);
        lv_obj_set_style_text_color(g->peak_label, to_lv(cfg->peak.color), LV_PART_MAIN);
        lv_obj_set_width(g->peak_label, LV_SIZE_CONTENT);
        lv_label_set_text(g->peak_label, "");

        int32_t py = cfg->peak.value_y;
        if (py == INT16_MIN) {
            py = cfg->readout.present
                     ? cfg->readout.y + lv_font_get_line_height(font_by_name(cfg->readout.font)) + 2
                     : g->cy + 60;
        }
        lv_obj_align(g->peak_label, LV_ALIGN_TOP_MID, 0, py);
    }

    /*
     * Min/max recall: hidden until asked for, then shown in place of the live and peak
     * readouts. A fixed mid-size font, because two lines of a 48px readout font would not fit
     * the narrowing lower half of a round panel.
     */
    g->recall_label = lv_label_create(parent);
    ESP_GOTO_ON_FALSE(g->recall_label != NULL, ESP_ERR_NO_MEM, fail, TAG, "recall label failed");
    lv_obj_set_style_text_font(g->recall_label, font_by_name("montserrat_26"), LV_PART_MAIN);
    lv_obj_set_style_text_color(g->recall_label, to_lv(cfg->readout.color), LV_PART_MAIN);
    lv_obj_set_style_text_align(g->recall_label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_width(g->recall_label, LV_SIZE_CONTENT);
    lv_label_set_text(g->recall_label, "");
    lv_obj_add_flag(g->recall_label, LV_OBJ_FLAG_HIDDEN);
    {
        int32_t rx = (cfg->readout.present && cfg->readout.x != INT16_MIN) ? cfg->readout.x : g->cx;
        int32_t ry = cfg->readout.present ? cfg->readout.y : g->cy + 60;
        lv_obj_align(g->recall_label, LV_ALIGN_TOP_MID, rx - w / 2, ry);
    }

    g->valid     = true;
    g->displayed = cfg->source.min;
    update_readout(g);
    update_needle(g);
    update_arc(g);
    set_peak_label(g);

    ESP_LOGI(TAG, "gauge '%s' ready: r=%" PRId32 " needle_len=%" PRId32 " face=%uKB%s",
             cfg->id, g->radius, g->needle_len, (unsigned)(face_size / 1024),
             gauge_shape_is_set(&g->cfg.needle.shape) ? " (custom needle)" : "");

    *out = g;
    return ESP_OK;

fail:
    gauge_render_destroy(g);
    return ret;
}

void gauge_render_destroy(gauge_render_t *g)
{
    if (g == NULL) {
        return;
    }

    if (g->flash_timer != NULL) {
        lv_timer_delete(g->flash_timer);
    }
    if (g->recall_timer != NULL) {
        lv_timer_delete(g->recall_timer);
    }

    /* Delete the objects before the buffers they point into. */
    if (g->readout != NULL) {
        lv_obj_delete(g->readout);
    }
    if (g->peak_label != NULL) {
        lv_obj_delete(g->peak_label);
    }
    if (g->recall_label != NULL) {
        lv_obj_delete(g->recall_label);
    }
    if (g->peak_marker != NULL) {
        lv_obj_delete(g->peak_marker);
    }
    if (g->trend != NULL) {
        lv_obj_delete(g->trend);
    }
    if (g->icon != NULL) {
        lv_obj_delete(g->icon);
    }
    if (g->hub != NULL) {
        lv_obj_delete(g->hub);
    }
    if (g->needle != NULL) {
        lv_obj_delete(g->needle);
    }
    if (g->head != NULL) {
        lv_obj_delete(g->head);
    }
    if (g->face != NULL) {
        lv_obj_delete(g->face);
    }

    free_sprites(g->needle_parts);
    free_sprites(g->hub_parts);
    free_sprites(g->icon_parts);
    free(g->raster_acc);
    free(g->trend_cols);
    free(g->trend_fill_cov);
    free(g->trend_line_buf);
    arc_free(g);
    free(g->face_buf);
    free(g);
}

void gauge_render_set_value(gauge_render_t *g, float value, bool valid)
{
    if (g == NULL) {
        return;
    }

    /*
     * NaN passes both clamps below, and once it is in the damping filter nothing brings it back
     * out: every later update is NaN too. A non-finite reading is no reading.
     */
    if (!isfinite(value)) {
        valid = false;
    }

    bool validity_changed = (valid != g->valid);
    g->valid = valid;

    float target = valid ? value : g->cfg.source.min;

    if (target < g->cfg.source.min) {
        target = g->cfg.source.min;
    } else if (target > g->cfg.source.max) {
        target = g->cfg.source.max;
    }

    /*
     * Exponential smoothing. damping is the fraction of the remaining error retained each
     * update, so 0 tracks instantly and larger values lag more. A validity change snaps
     * rather than sweeping, since sweeping would imply a real reading.
     */
    float d = g->cfg.source.damping;
    if (d > 0.0f && !validity_changed) {
        g->displayed += (target - g->displayed) * (1.0f - d);
    } else {
        g->displayed = target;
    }

    update_minmax(g, value, valid);
    update_peak(g, target, valid);
    trend_sample(g, target, valid);
    update_needle(g);
    update_readout(g);
    evaluate_alerts(g);
    update_arc(g);
}

float gauge_render_get_displayed(const gauge_render_t *g)
{
    return (g != NULL) ? g->displayed : 0.0f;
}

void gauge_render_set_alert_cb(gauge_render_t *g, gauge_render_alert_cb_t cb, void *user_data)
{
    if (g == NULL) {
        return;
    }
    g->alert_cb      = cb;
    g->alert_cb_user = user_data;
}

void gauge_render_set_number_format(gauge_render_t *g, int decimals, float round_step)
{
    if (g == NULL) {
        return;
    }
    if (decimals >= 0 && decimals <= 3) {
        snprintf(g->num_format, sizeof(g->num_format), "%%.%df", decimals);
    } else {
        g->num_format[0] = '\0';
    }
    g->round_step = (round_step > 0.0f) ? round_step : 0.0f;

    update_readout(g);
    set_peak_label(g);
    set_recall_label(g);
}

void gauge_render_show_peak_value(gauge_render_t *g, bool show)
{
    if (g == NULL) {
        return;
    }
    g->peak_value_hidden = !show;
    if (g->peak_label == NULL) {
        return;
    }
    if (show && !gauge_render_minmax_recalled(g)) {
        lv_obj_remove_flag(g->peak_label, LV_OBJ_FLAG_HIDDEN);
    } else if (!show) {
        lv_obj_add_flag(g->peak_label, LV_OBJ_FLAG_HIDDEN);
    }
}

void gauge_render_parent_moved(gauge_render_t *g)
{
    if (g == NULL) {
        return;
    }
    /* The needle and peak marker cache screen coordinates; recompute them where they now are. */
    g->prev_valid  = false;
    g->shape_valid = false;
    update_needle(g);
    if (g->head_valid) {
        g->head_valid = false; /* its points are screen coordinates: place it again */
        arc_head_update(g);
    }
    if (g->peak_marker != NULL && g->peak_valid) {
        g->peak_bbox_valid = false;
        place_peak_marker(g);
    }
}
