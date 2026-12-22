/*
 * Host tests for the gauge XML parser.
 *
 * Covers the behaviour docs/gauge-config-schema.md promises -- particularly the
 * strict-but-forgiving contract, since that is what stops a bad config file leaving a
 * vehicle with a blank gauge.
 */

#include "gauge_config.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
static int g_checks   = 0;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            printf("  FAIL %s:%d: ", __func__, __LINE__);                    \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

static bool near(float a, float b)
{
    return fabsf(a - b) < 1e-4f;
}

/* ------------------------------------------------------------------------------------ */

static const char *MINIMAL =
    "<gauge version=\"1\" id=\"test\">"
    "  <source channel=\"boost\" min=\"0\" max=\"30\"/>"
    "</gauge>";

static void test_minimal_document(void)
{
    gauge_config_t cfg;
    CHECK(gauge_config_parse(MINIMAL, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(strcmp(cfg.id, "test") == 0, "id was '%s'", cfg.id);
    CHECK(strcmp(cfg.source.channel, "boost") == 0, "channel was '%s'", cfg.source.channel);
    CHECK(near(cfg.source.min, 0.0f) && near(cfg.source.max, 30.0f), "range wrong");
    CHECK(cfg.warning_count == 0, "unexpected warnings: %u", cfg.warning_count);

    /* Documented defaults must apply when attributes are absent. */
    CHECK(near(cfg.face.start_angle, 225.0f), "default start-angle");
    CHECK(near(cfg.face.sweep, 270.0f), "default sweep");
    CHECK(near(cfg.source.damping, 0.15f), "default damping");
    CHECK(cfg.needle.style == GAUGE_NEEDLE_TAPER, "default needle style");
    CHECK(cfg.needle.pivot_radius_px == 16, "default pivot radius");
}

static void test_full_document(void)
{
    static const char *XML =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!-- a comment, with a > inside it -->\n"
        "<gauge version=\"1\" id=\"boost\">\n"
        "  <panel shape=\"round\" width=\"466\" height=\"466\"/>\n"
        "  <source channel=\"boost\" unit=\"psi\" min=\"0\" max=\"30\" damping=\"0.2\"/>\n"
        "  <face start-angle=\"225\" sweep=\"270\" background=\"#101010\">\n"
        "    <band from=\"0\" to=\"18\" color=\"#00c853\"/>\n"
        "    <band from=\"18\" to=\"25\" color=\"#ffab00\" width=\"22\"/>\n"
        "    <band from=\"25\" to=\"30\" color=\"#d50000\"/>\n"
        "    <ticks major-every=\"5\" minor-every=\"1\" major-len=\"24\" color=\"#fff\"/>\n"
        "    <labels every=\"5\" font=\"montserrat_24\" radius=\"150\"/>\n"
        "  </face>\n"
        "  <needle style=\"arrow\" length=\"170\" width=\"14\" color=\"#ff1744\"/>\n"
        "  <title text=\"BOOST\" y=\"150\"/>\n"
        "  <readout y=\"320\" format=\"%.1f\" suffix=\" psi\"/>\n"
        "  <alert above=\"25\" flash-hz=\"2\" chime=\"true\"/>\n"
        "</gauge>\n";

    gauge_config_t cfg;
    CHECK(gauge_config_parse(XML, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(cfg.warning_count == 0, "unexpected warnings: %u", cfg.warning_count);

    CHECK(cfg.panel.specified && cfg.panel.width_px == 466, "panel");
    CHECK(strcmp(cfg.source.unit, "psi") == 0, "unit was '%s'", cfg.source.unit);
    CHECK(near(cfg.source.damping, 0.2f), "damping");

    CHECK(cfg.face.background.r == 0x10 && cfg.face.background.g == 0x10, "bg colour");
    CHECK(cfg.face.band_count == 3, "band count was %u", cfg.face.band_count);
    CHECK(cfg.face.bands[1].width_px == 22, "band width override");
    CHECK(cfg.face.bands[0].color.g == 0xc8, "band colour");

    CHECK(cfg.face.ticks.present && near(cfg.face.ticks.minor_every, 1.0f), "ticks");
    /* #fff must expand to #ffffff, not #f0f0f0. */
    CHECK(cfg.face.ticks.color.r == 0xff, "short hex colour expansion");
    CHECK(cfg.face.ticks.minor_len_px == 10, "minor-len default retained");

    CHECK(cfg.face.labels.present && cfg.face.labels.radius_px == 150, "labels");
    CHECK(cfg.needle.style == GAUGE_NEEDLE_ARROW, "needle style");

    CHECK(cfg.title_count == 1 && strcmp(cfg.titles[0].text, "BOOST") == 0, "title");
    CHECK(cfg.titles[0].x == INT16_MIN, "title x should default to centred");

    CHECK(cfg.readout.present && strcmp(cfg.readout.suffix, " psi") == 0, "readout");
    CHECK(cfg.alert_count == 1 && cfg.alerts[0].has_above && cfg.alerts[0].chime, "alert");
    CHECK(!cfg.alerts[0].has_below, "alert should have no lower threshold");
}

/* --- rejections: these must fall back to the built-in face, not render nonsense --- */

static void test_rejections(void)
{
    gauge_config_t cfg;

    CHECK(gauge_config_parse("not xml at all", 0, &cfg) == GAUGE_CONFIG_ERR_NO_ROOT,
          "garbage input");

    CHECK(gauge_config_parse("<other version=\"1\"/>", 0, &cfg) == GAUGE_CONFIG_ERR_NO_ROOT,
          "wrong root element");

    CHECK(gauge_config_parse("<gauge id=\"x\"><source channel=\"c\" min=\"0\" max=\"1\"/>"
                             "</gauge>", 0, &cfg) == GAUGE_CONFIG_ERR_BAD_VERSION,
          "missing version");

    CHECK(gauge_config_parse("<gauge version=\"99\" id=\"x\"/>", 0, &cfg)
              == GAUGE_CONFIG_ERR_BAD_VERSION,
          "future schema version must be refused, not guessed at");

    CHECK(gauge_config_parse("<gauge version=\"1\"/>", 0, &cfg)
              == GAUGE_CONFIG_ERR_MISSING_REQUIRED,
          "missing id");

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\"/>", 0, &cfg)
              == GAUGE_CONFIG_ERR_MISSING_REQUIRED,
          "missing source element");

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"0\"/></gauge>", 0, &cfg)
              == GAUGE_CONFIG_ERR_MISSING_REQUIRED,
          "missing max");

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"30\" max=\"0\"/></gauge>", 0, &cfg)
              == GAUGE_CONFIG_ERR_BAD_RANGE,
          "inverted range");

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"5\" max=\"5\"/></gauge>", 0, &cfg)
              == GAUGE_CONFIG_ERR_BAD_RANGE,
          "zero-width range");

    /* Finite as a double but not as the float it is stored in. */
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"-1e39\" max=\"5\"/></gauge>", 0, &cfg)
              == GAUGE_CONFIG_ERR_MISSING_REQUIRED,
          "min beyond float");
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"-3e38\" max=\"3e38\"/></gauge>", 0, &cfg)
              == GAUGE_CONFIG_ERR_BAD_RANGE,
          "span beyond float");
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\"><source channel=\"c\" min=\"0\" max=\"5\"/>"
                             "<face start-angle=\"1e39\" radius=\"4096\"/></gauge>", 0, &cfg)
              == GAUGE_CONFIG_OK,
          "start angle beyond float is ignored");
    CHECK(cfg.face.start_angle == 225.0f, "start angle was %f", (double)cfg.face.start_angle);
    CHECK(cfg.face.radius_px == 900, "radius was %u", cfg.face.radius_px);

    CHECK(gauge_config_parse(NULL, 0, &cfg) == GAUGE_CONFIG_ERR_INVALID_ARG, "null xml");
    CHECK(gauge_config_parse(MINIMAL, 0, NULL) == GAUGE_CONFIG_ERR_INVALID_ARG, "null cfg");
}

/* --- forward compatibility: a newer authoring tool must not brick older firmware --- */

static void test_unknown_elements_ignored(void)
{
    static const char *XML =
        "<gauge version=\"1\" id=\"x\" future-attr=\"whatever\">"
        "  <source channel=\"c\" min=\"0\" max=\"10\"/>"
        "  <hologram depth=\"3\" shimmer=\"true\"/>"
        "  <needle width=\"9\" glow=\"#ff0000\"/>"
        "</gauge>";

    gauge_config_t cfg;
    CHECK(gauge_config_parse(XML, 0, &cfg) == GAUGE_CONFIG_OK,
          "unknown elements and attributes must be ignored, not rejected");
    CHECK(cfg.needle.width_px == 9, "known attributes alongside unknown ones still apply");
    CHECK(cfg.warning_count == 0, "unknown content should not warn: %u", cfg.warning_count);
}

/* --- clamping: usable config, but counted so the settings screen can report it --- */

static void test_clamping_warns(void)
{
    gauge_config_t cfg;

    /* damping is documented as 0..1 */
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"0\" max=\"10\" damping=\"5\"/>"
                             "</gauge>", 0, &cfg) == GAUGE_CONFIG_OK, "should still parse");
    CHECK(near(cfg.source.damping, 1.0f), "damping should clamp to 1.0");
    CHECK(cfg.warning_count == 1, "clamp should warn once, got %u", cfg.warning_count);

    /* Bands outside the source range clamp to it. */
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"0\" max=\"10\"/>"
                             "<band from=\"-5\" to=\"50\" color=\"#fff\"/>"
                             "</gauge>", 0, &cfg) == GAUGE_CONFIG_OK, "should still parse");
    CHECK(cfg.face.band_count == 1, "band should survive clamping");
    CHECK(near(cfg.face.bands[0].from, 0.0f) && near(cfg.face.bands[0].to, 10.0f),
          "band should clamp to the source range");
    CHECK(cfg.warning_count == 2, "two clamps expected, got %u", cfg.warning_count);

    /* A malformed colour substitutes the default and warns. */
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"0\" max=\"10\"/>"
                             "<needle color=\"not-a-colour\"/>"
                             "</gauge>", 0, &cfg) == GAUGE_CONFIG_OK, "should still parse");
    CHECK(cfg.needle.color.r == 0xff && cfg.needle.color.g == 0x17,
          "malformed colour should leave the default in place");
    CHECK(cfg.warning_count == 1, "bad colour should warn, got %u", cfg.warning_count);
}

static void test_degenerate_elements_dropped(void)
{
    gauge_config_t cfg;

    /* An alert with no threshold can never fire. */
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"0\" max=\"10\"/>"
                             "<alert color=\"#fff\"/>"
                             "</gauge>", 0, &cfg) == GAUGE_CONFIG_OK, "should still parse");
    CHECK(cfg.alert_count == 0, "thresholdless alert should be dropped");
    CHECK(cfg.warning_count == 1, "dropping it should warn");

    /* A zero-width band would render as nothing. */
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"x\">"
                             "<source channel=\"c\" min=\"0\" max=\"10\"/>"
                             "<band from=\"5\" to=\"5\" color=\"#fff\"/>"
                             "</gauge>", 0, &cfg) == GAUGE_CONFIG_OK, "should still parse");
    CHECK(cfg.face.band_count == 0, "zero-width band should be dropped");
}

static void test_overflow_is_bounded(void)
{
    /* More bands than GAUGE_CONFIG_MAX_BANDS must not overrun the fixed array. */
    char xml[4096];
    int  n = snprintf(xml, sizeof(xml),
                      "<gauge version=\"1\" id=\"x\">"
                      "<source channel=\"c\" min=\"0\" max=\"100\"/>");
    for (int i = 0; i < GAUGE_CONFIG_MAX_BANDS + 5; i++) {
        n += snprintf(xml + n, sizeof(xml) - (size_t)n,
                      "<band from=\"%d\" to=\"%d\" color=\"#fff\"/>", i, i + 1);
    }
    snprintf(xml + n, sizeof(xml) - (size_t)n, "</gauge>");

    gauge_config_t cfg;
    CHECK(gauge_config_parse(xml, 0, &cfg) == GAUGE_CONFIG_OK, "should still parse");
    CHECK(cfg.face.band_count == GAUGE_CONFIG_MAX_BANDS,
          "band count should cap at %d, got %u", GAUGE_CONFIG_MAX_BANDS, cfg.face.band_count);
    CHECK(cfg.warning_count == 5, "each dropped band should warn, got %u", cfg.warning_count);
}

static void test_long_strings_truncate(void)
{
    /* An over-long id must truncate safely rather than overflow. */
    static const char *XML =
        "<gauge version=\"1\" id=\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\">"
        "<source channel=\"c\" min=\"0\" max=\"10\"/></gauge>";

    gauge_config_t cfg;
    CHECK(gauge_config_parse(XML, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(strlen(cfg.id) == GAUGE_CONFIG_MAX_ID_LEN - 1, "id should truncate to fit");
}

/* Formats reach snprintf() with a double, so anything but one %f/%e/%g must never get through. */
static void test_unsafe_formats_rejected(void)
{
    static const struct {
        const char *fmt;
        bool        safe;
    } cases[] = {
        {"%.1f", true},       {"%g", true},         {"%-+ #08.3E", true}, {"%.f", true},
        {"%.0f psi", true},   {"%.1f%%", true},     {"%s", false},        {"%n", false},
        {"%d", false},        {"%", false},         {"%%", false},        {"no conversion", false},
        {"%f %f", false},     {"%.1f%", false},     {"%lf", false},       {"%*f", false},
        /* A huge precision or width would take the memory, or the time, of the whole gauge. */
        {"%99.99f", true},    {"%.99999999f", false}, {"%99999999f", false}, {"%.100f", false},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char xml[256];
        snprintf(xml, sizeof(xml),
                 "<gauge version=\"1\" id=\"t\"><source channel=\"c\" min=\"0\" max=\"10\"/>"
                 "<labels format=\"%s\"/><readout format=\"%s\"/><peak format=\"%s\"/></gauge>",
                 cases[i].fmt, cases[i].fmt, cases[i].fmt);

        gauge_config_t cfg;
        CHECK(gauge_config_parse(xml, 0, &cfg) == GAUGE_CONFIG_OK, "'%s' should parse", cases[i].fmt);
        if (cases[i].safe) {
            CHECK(cfg.warning_count == 0, "'%s': %u warnings", cases[i].fmt, cfg.warning_count);
            CHECK(strcmp(cfg.readout.format, cases[i].fmt) == 0, "'%s' not kept", cases[i].fmt);
        } else {
            CHECK(cfg.warning_count == 3, "'%s': %u warnings, want 3", cases[i].fmt,
                  cfg.warning_count);
            CHECK(strcmp(cfg.face.labels.format, "%g") == 0, "'%s': labels default lost", cases[i].fmt);
            CHECK(strcmp(cfg.readout.format, "%.1f") == 0, "'%s': readout default lost", cases[i].fmt);
            CHECK(strcmp(cfg.peak.format, "%.1f") == 0, "'%s': peak default lost", cases[i].fmt);
        }
    }
}

static void test_builtin_default_is_valid(void)
{
    /*
     * The built-in face is the last line of defence when a stored config is bad. If it does
     * not parse, a filesystem problem becomes a blank screen -- so this is worth asserting.
     */
    gauge_config_t cfg;
    memset(&cfg, 0xa5, sizeof(cfg));
    gauge_config_builtin_default(&cfg);

    CHECK(strcmp(cfg.id, "default") == 0, "id was '%s'", cfg.id);
    CHECK(cfg.face.band_count == 8, "expected 8 ring segments, got %u", cfg.face.band_count);
    CHECK(cfg.readout.present, "should have a readout");
    CHECK(cfg.title_count == 1, "should have a title");
    CHECK(cfg.warning_count == 0,
          "the built-in face should parse cleanly, got %u warnings", cfg.warning_count);
    CHECK(cfg.source.max > cfg.source.min, "range must be sane");
    CHECK(cfg.needle.shape.part_count == 0, "built-in face uses the built-in needle");

    gauge_config_builtin_default(NULL); /* must not crash */
}

/* --- custom shapes ------------------------------------------------------------------ */

#define PX(v) ((int16_t)((v) * GAUGE_SHAPE_COORD_SCALE))

static void test_shapes_absent_by_default(void)
{
    gauge_config_t cfg;
    CHECK(gauge_config_parse(MINIMAL, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(cfg.face.ticks.major_shape.part_count == 0, "no major tick shape");
    CHECK(cfg.face.ticks.minor_shape.part_count == 0, "no minor tick shape");
    CHECK(cfg.needle.shape.part_count == 0, "no needle shape");
    CHECK(cfg.needle.hub_shape.part_count == 0, "no hub shape");
}

static void test_shapes_parse(void)
{
    static const char *XML =
        "<gauge version=\"1\" id=\"s\">"
        "<source channel=\"c\" min=\"0\" max=\"10\"/>"
        "<face>"
        "  <ticks major-every=\"5\" minor-every=\"1\" color=\"#ffffff\">"
        "    <major-shape><polygon points=\"-3,0 3,0 1.5,26 -1.5,26\"/></major-shape>"
        "    <minor-shape color=\"#808080\"><polygon points=\"-1 0  1 0\n1 12 -1 12\"/></minor-shape>"
        "  </ticks>"
        "</face>"
        "<needle color=\"#ff1744\">"
        "  <shape>"
        "    <polygon points=\"0,-170 9,0 0,30 -9,0\"/>"
        "    <circle r=\"10\" color=\"#202020\"/>"
        "  </shape>"
        "  <hub color=\"#333\">"
        "    <circle r=\"18\"/>"
        "    <circle cx=\"1\" cy=\"-2\" r=\"6\" color=\"#ff1744\"/>"
        "  </hub>"
        "</needle>"
        "</gauge>";

    gauge_config_t cfg;
    CHECK(gauge_config_parse(XML, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(cfg.warning_count == 0, "unexpected warnings: %u", cfg.warning_count);

    const gauge_shape_t *maj = &cfg.face.ticks.major_shape;
    CHECK(maj->part_count == 1 && maj->point_count == 4, "major shape %u parts %u points",
          maj->part_count, maj->point_count);
    CHECK(maj->parts[0].kind == GAUGE_SHAPE_PART_POLYGON && maj->parts[0].count == 4, "major part");
    CHECK(maj->points[2].x == PX(1.5) && maj->points[2].y == PX(26), "sub-pixel point kept");
    CHECK(!maj->has_color && !maj->parts[0].has_color, "major shape inherits the tick colour");
    CHECK(cfg.face.ticks.present && near(cfg.face.ticks.major_every, 5.0f),
          "ticks attributes still apply alongside shapes");

    const gauge_shape_t *min = &cfg.face.ticks.minor_shape;
    CHECK(min->part_count == 1 && min->point_count == 4, "space-separated points");
    CHECK(min->has_color && min->color.r == 0x80, "shape container colour");

    const gauge_shape_t *ndl = &cfg.needle.shape;
    CHECK(ndl->part_count == 2, "needle parts %u", ndl->part_count);
    CHECK(ndl->points[0].y == PX(-170), "needle tip");
    CHECK(ndl->parts[1].kind == GAUGE_SHAPE_PART_CIRCLE && ndl->parts[1].radius == PX(10),
          "needle circle");
    CHECK(ndl->parts[1].has_color && ndl->parts[1].color.r == 0x20, "part colour");

    const gauge_shape_t *hub = &cfg.needle.hub_shape;
    CHECK(hub->part_count == 2 && hub->has_color && hub->color.g == 0x33, "hub");
    CHECK(hub->parts[1].center.x == PX(1) && hub->parts[1].center.y == PX(-2), "circle centre");
    CHECK(hub->parts[0].center.x == 0 && hub->parts[0].center.y == 0, "centre defaults to origin");
}

static void test_shape_context(void)
{
    /* Shape elements outside their parent are unknown elements: ignored, and silently. */
    static const char *XML =
        "<gauge version=\"1\" id=\"s\">"
        "<source channel=\"c\" min=\"0\" max=\"10\"/>"
        "<shape><polygon points=\"0,0 10,0 0,10\"/></shape>"
        "<hub><circle r=\"5\"/></hub>"
        "<needle><major-shape><polygon points=\"0,0 10,0 0,10\"/></major-shape></needle>"
        "<ticks><polygon points=\"0,0 10,0 0,10\"/><shape><circle r=\"3\"/></shape></ticks>"
        "<needle/><polygon points=\"0,0 10,0 0,10\"/>"
        "<needle><shape><polygon points=\"0,-10 2,0 -2,0\"/></shape></needle>"
        "<circle r=\"4\"/>"
        "</gauge>";

    gauge_config_t cfg;
    CHECK(gauge_config_parse(XML, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(cfg.warning_count == 0, "out-of-context shapes should not warn: %u", cfg.warning_count);
    CHECK(cfg.face.ticks.major_shape.part_count == 0, "major-shape inside needle is ignored");
    CHECK(cfg.needle.hub_shape.part_count == 0, "hub outside needle is ignored");
    CHECK(cfg.needle.shape.part_count == 1, "needle shape parts %u", cfg.needle.shape.part_count);
    CHECK(cfg.needle.shape.points[0].y == PX(-10), "only the in-context polygon lands");
}

/* Parses a needle shape body and reports the resulting shape and warning count. */
static gauge_config_err_t parse_needle_shape(const char *body, gauge_config_t *cfg)
{
    static char xml[4096];
    snprintf(xml, sizeof(xml),
             "<gauge version=\"1\" id=\"s\"><source channel=\"c\" min=\"0\" max=\"10\"/>"
             "<needle><shape>%s</shape></needle></gauge>", body);
    return gauge_config_parse(xml, 0, cfg);
}

static void test_shape_validation(void)
{
    gauge_config_t cfg;
    const gauge_shape_t *s = &cfg.needle.shape;

    static const struct {
        const char *body;
        const char *why;
    } rejected[] = {
        {"<polygon points=\"0,0 10,0\"/>",          "fewer than three points"},
        {"<polygon points=\"0,0 10,0 5\"/>",         "odd coordinate count"},
        {"<polygon points=\"0,0 10,x 5,5\"/>",       "junk in the list"},
        {"<polygon/>",                               "no points attribute"},
        {"<polygon points=\"0,0 10,0 20,0\"/>",      "zero area"},
        {"<circle/>",                                "circle with no radius"},
        {"<circle r=\"0\"/>",                        "zero radius"},
        {"<circle r=\"-4\"/>",                       "negative radius"},
        {"<circle r=\"0.01\"/>",                     "radius below 1/16 px"},
    };
    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); i++) {
        CHECK(parse_needle_shape(rejected[i].body, &cfg) == GAUGE_CONFIG_OK,
              "%s: file should still parse", rejected[i].why);
        CHECK(s->part_count == 0 && s->point_count == 0, "%s: part should be dropped",
              rejected[i].why);
        CHECK(cfg.warning_count == 1, "%s: expected 1 warning, got %u", rejected[i].why,
              cfg.warning_count);
    }

    /* Out-of-range coordinates clamp rather than reject. */
    CHECK(parse_needle_shape("<polygon points=\"0,0 3000,0 0,10\"/>", &cfg) == GAUGE_CONFIG_OK,
          "should parse");
    CHECK(s->part_count == 1 && s->points[1].x == PX(GAUGE_SHAPE_COORD_LIMIT_PX), "clamped x");
    CHECK(cfg.warning_count == 1, "clamp should warn once, got %u", cfg.warning_count);

    /* Number formats drawing tools emit. */
    CHECK(parse_needle_shape("<polygon points=\"1e1,-2.5 .5.5 3-4\"/>", &cfg) == GAUGE_CONFIG_OK,
          "should parse");
    CHECK(cfg.warning_count == 0 && s->part_count == 1 && s->point_count == 3,
          "exponent and run-together numbers: %u warnings", cfg.warning_count);
    CHECK(s->points[0].x == PX(10) && s->points[0].y == (int16_t)(-2.5 * 16), "1e1,-2.5");
    CHECK(s->points[1].x == PX(0.5) && s->points[1].y == PX(0.5), ".5.5");
    CHECK(s->points[2].x == PX(3) && s->points[2].y == PX(-4), "3-4");

    /* Parts beyond the cap are dropped with a warning each. */
    CHECK(parse_needle_shape("<circle r=\"1\"/><circle r=\"2\"/><circle r=\"3\"/><circle r=\"4\"/>"
                             "<circle r=\"5\"/><circle r=\"6\"/><circle r=\"7\"/><circle r=\"8\"/>",
                             &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(s->part_count == GAUGE_SHAPE_MAX_PARTS, "part cap, got %u", s->part_count);
    CHECK(cfg.warning_count == 8 - GAUGE_SHAPE_MAX_PARTS, "one warning per dropped part, got %u",
          cfg.warning_count);

    /* A polygon that would overrun the shared point pool is dropped whole. */
    char body[2048];
    int  n = snprintf(body, sizeof(body), "<polygon points=\"");
    for (int i = 0; i < 40; i++) {
        float a = (float)i * 2.0f * 3.14159265f / 40.0f;
        n += snprintf(body + n, sizeof(body) - (size_t)n, "%.2f,%.2f ", 50 * cos(a), 50 * sin(a));
    }
    n += snprintf(body + n, sizeof(body) - (size_t)n, "\"/><polygon points=\"");
    for (int i = 0; i < 30; i++) {
        float a = (float)i * 2.0f * 3.14159265f / 30.0f;
        n += snprintf(body + n, sizeof(body) - (size_t)n, "%.2f,%.2f ", 20 * cos(a), 20 * sin(a));
    }
    snprintf(body + n, sizeof(body) - (size_t)n, "\"/><circle r=\"3\"/>");
    CHECK(parse_needle_shape(body, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(s->point_count == 40 && s->part_count == 2, "pool overflow: %u points, %u parts",
          s->point_count, s->part_count);
    CHECK(s->parts[1].kind == GAUGE_SHAPE_PART_CIRCLE, "circles need no pool space");
    CHECK(cfg.warning_count == 1, "overflowing polygon should warn once, got %u",
          cfg.warning_count);

    /* A malformed container colour warns and falls back to inheriting. */
    static const char *BAD_COLOUR =
        "<gauge version=\"1\" id=\"s\"><source channel=\"c\" min=\"0\" max=\"10\"/>"
        "<needle><hub color=\"nope\"><circle r=\"5\"/></hub></needle></gauge>";
    CHECK(gauge_config_parse(BAD_COLOUR, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(!cfg.needle.hub_shape.has_color && cfg.needle.hub_shape.part_count == 1, "hub kept");
    CHECK(cfg.warning_count == 1, "bad colour should warn, got %u", cfg.warning_count);

    /* A repeated container replaces the earlier one. */
    static const char *REPEATED =
        "<gauge version=\"1\" id=\"s\"><source channel=\"c\" min=\"0\" max=\"10\"/>"
        "<needle><shape><circle r=\"5\"/><circle r=\"6\"/></shape>"
        "<shape><circle r=\"9\"/></shape></needle></gauge>";
    CHECK(gauge_config_parse(REPEATED, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(cfg.needle.shape.part_count == 1 && cfg.needle.shape.parts[0].radius == PX(9),
          "last container wins");

    /* An empty container leaves the built-in drawing in place. */
    CHECK(parse_needle_shape("", &cfg) == GAUGE_CONFIG_OK && s->part_count == 0 &&
              cfg.warning_count == 0, "empty shape");
}

/* ------------------------------------------------------------------------------------ */

static void test_icon(void)
{
    gauge_config_t cfg;

    CHECK(gauge_config_parse(MINIMAL, 0, &cfg) == GAUGE_CONFIG_OK, "minimal should parse");
    CHECK(cfg.icon.shape.part_count == 0, "no icon unless the element is present");

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"i\"><source channel=\"c\" min=\"0\" "
                             "max=\"10\"/><icon y=\"160\" color=\"#8f9aa0\"><circle r=\"17\"/>"
                             "<circle r=\"12\" color=\"#000000\"/><polygon points=\"0,0 10,0 10,5\"/>"
                             "</icon><circle r=\"3\"/></gauge>", 0, &cfg) == GAUGE_CONFIG_OK,
          "icon should parse");
    CHECK(cfg.icon.x == INT16_MIN && cfg.icon.y == 160, "centred, y 160");
    CHECK(cfg.icon.shape.part_count == 3, "three parts; the circle after </icon> is ignored (got %u)",
          cfg.icon.shape.part_count);
    CHECK(cfg.icon.shape.has_color && cfg.icon.shape.color.r == 0x8f, "icon colour");
    CHECK(cfg.warning_count == 0, "unexpected warnings: %u", cfg.warning_count);

    /* The shipped fallback face carries one. */
    gauge_config_builtin_default(&cfg);
    CHECK(cfg.icon.shape.part_count > 0, "built-in face has an icon");
}

static void test_trend(void)
{
    gauge_config_t cfg;

    CHECK(gauge_config_parse(MINIMAL, 0, &cfg) == GAUGE_CONFIG_OK, "minimal should parse");
    CHECK(!cfg.trend.present, "trend should be off unless the element is present");

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"t\"><source channel=\"c\" min=\"0\" "
                             "max=\"10\"/><trend/></gauge>", 0, &cfg) == GAUGE_CONFIG_OK,
          "bare trend should parse");
    CHECK(cfg.trend.present && cfg.trend.x == INT16_MIN && cfg.trend.y == INT16_MIN, "auto position");
    CHECK(cfg.trend.width_px == 200 && cfg.trend.height_px == 50 && cfg.trend.line_width_px == 3,
          "default size");
    CHECK(!cfg.trend.has_fill && cfg.trend.alert_colors, "no fill, alert colours on");
    CHECK(cfg.warning_count == 0, "unexpected warnings: %u", cfg.warning_count);

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"t\"><source channel=\"c\" min=\"0\" "
                             "max=\"10\"/><trend x=\"120\" y=\"380\" width=\"220\" height=\"40\" "
                             "line-width=\"2\" color=\"#00ff00\" fill=\"#003300\" "
                             "alert-colors=\"false\"/></gauge>", 0, &cfg) == GAUGE_CONFIG_OK,
          "trend should parse");
    CHECK(cfg.trend.x == 120 && cfg.trend.y == 380 && cfg.trend.width_px == 220 &&
              cfg.trend.height_px == 40 && cfg.trend.line_width_px == 2, "geometry");
    CHECK(cfg.trend.has_fill && cfg.trend.fill.g == 0x33, "fill");
    CHECK(!cfg.trend.alert_colors, "alert-colors=false");

    /* Too small or too wide is clamped, and counted. */
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"t\"><source channel=\"c\" min=\"0\" "
                             "max=\"10\"/><trend width=\"2\" height=\"1\"/></gauge>", 0, &cfg) ==
              GAUGE_CONFIG_OK, "small trend should parse");
    CHECK(cfg.trend.width_px == GAUGE_CONFIG_TREND_MIN_PX &&
              cfg.trend.height_px == GAUGE_CONFIG_TREND_MIN_PX && cfg.warning_count == 2,
          "clamped up, 2 warnings (got %u)", cfg.warning_count);
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"t\"><source channel=\"c\" min=\"0\" "
                             "max=\"10\"/><trend width=\"900\"/></gauge>", 0, &cfg) ==
              GAUGE_CONFIG_OK, "wide trend should parse");
    CHECK(cfg.trend.width_px == GAUGE_CONFIG_TREND_MAX_W_PX && cfg.warning_count == 1, "clamped down");
}

static void test_peak(void)
{
    gauge_config_t cfg;

    CHECK(gauge_config_parse(MINIMAL, 0, &cfg) == GAUGE_CONFIG_OK, "minimal should parse");
    CHECK(!cfg.peak.present, "peak should be off unless the element is present");

    static const char *XML =
        "<gauge version=\"1\" id=\"p\">"
        "<source channel=\"c\" min=\"0\" max=\"10\"/>"
        "<peak color=\"#00ff00\" length=\"30\" width=\"6\" show-value=\"false\" "
        "value-y=\"380\" format=\"%.0f\" prefix=\"MAX \"/>"
        "</gauge>";
    CHECK(gauge_config_parse(XML, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(cfg.peak.present, "peak present");
    CHECK(cfg.peak.color.g == 0xff && cfg.peak.color.r == 0x00, "peak colour");
    CHECK(cfg.peak.length_px == 30 && cfg.peak.width_px == 6, "peak geometry");
    CHECK(!cfg.peak.show_value, "show-value=false");
    CHECK(cfg.peak.value_y == 380, "value-y");
    CHECK(strcmp(cfg.peak.format, "%.0f") == 0, "format was '%s'", cfg.peak.format);
    CHECK(strcmp(cfg.peak.prefix, "MAX ") == 0, "prefix was '%s'", cfg.peak.prefix);
    CHECK(cfg.warning_count == 0, "unexpected warnings: %u", cfg.warning_count);

    /* A bare element takes every documented default. */
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"p\"><source channel=\"c\" min=\"0\" "
                             "max=\"10\"/><peak/></gauge>", 0, &cfg) == GAUGE_CONFIG_OK,
          "bare peak should parse");
    CHECK(cfg.peak.present && cfg.peak.show_value, "bare peak defaults on");
    CHECK(cfg.peak.color.r == 0xff && cfg.peak.color.g == 0xab, "default amber");
    CHECK(cfg.peak.value_y == INT16_MIN, "default value-y is below the readout");
}

static void test_tick_band_color(void)
{
    gauge_config_t cfg;
    const gauge_color_t white = {0xff, 0xff, 0xff};
    const gauge_color_t red   = {0xff, 0x00, 0x00};
    const gauge_color_t blue  = {0x00, 0x00, 0xff};

    CHECK(gauge_config_parse(MINIMAL, 0, &cfg) == GAUGE_CONFIG_OK, "minimal should parse");
    CHECK(!cfg.face.ticks.band_color, "band-color is off by default");

    static const char *XML =
        "<gauge version=\"1\" id=\"t\">"
        "<source channel=\"c\" min=\"0\" max=\"30\"/>"
        "<face>"
        "<band from=\"0\" to=\"25\" color=\"#ffffff\"/>"
        "<band from=\"25\" to=\"28\" color=\"#ff0000\"/>"
        "<ticks major-every=\"5\" color=\"#0000ff\" band-color=\"true\"/>"
        "</face></gauge>";
    CHECK(gauge_config_parse(XML, 0, &cfg) == GAUGE_CONFIG_OK, "should parse");
    CHECK(cfg.face.ticks.band_color, "band-color parsed");
    CHECK(cfg.warning_count == 0, "unexpected warnings: %u", cfg.warning_count);

#define SAME(x, y) ((x).r == (y).r && (x).g == (y).g && (x).b == (y).b)
    CHECK(SAME(gauge_config_tick_color(&cfg, 10.0f), white), "inside the first band");
    CHECK(SAME(gauge_config_tick_color(&cfg, 25.0f), red), "a shared edge takes the later band");
    CHECK(SAME(gauge_config_tick_color(&cfg, 24.99999f), red), "within float error of the edge");
    CHECK(SAME(gauge_config_tick_color(&cfg, 30.0f), blue), "no band: the ticks colour");

    cfg.face.ticks.band_color = false;
    CHECK(SAME(gauge_config_tick_color(&cfg, 10.0f), blue), "off: always the ticks colour");
#undef SAME
}

/* The arc fill and what goes with it: a mirrored sweep, radii on bands and ticks, no needle. */
static void test_arc(void)
{
    gauge_config_t cfg;

    CHECK(gauge_config_parse(MINIMAL, 0, &cfg) == GAUGE_CONFIG_OK, "minimal should parse");
    CHECK(!cfg.arc.present, "arc should be off unless the element is present");
    CHECK(cfg.face.ticks.radius_px == 0, "ticks radius defaults to derived");

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"t\"><source channel=\"b\" min=\"0\" "
                             "max=\"10\"/><arc/></gauge>", 0, &cfg) == GAUGE_CONFIG_OK,
          "bare arc should parse");
    CHECK(cfg.arc.present && cfg.arc.radius_px == 0 && cfg.arc.width_px == 26 && cfg.arc.glow_px == 10,
          "arc geometry defaults");
    CHECK(cfg.arc.color.g == 0xd2 && cfg.arc.start_color.b == 0xb0 && cfg.arc.head_width_px == 4,
          "arc colour defaults");
    CHECK(cfg.arc.lit_ticks && cfg.arc.lit_color.r == 0xeb, "lit ticks on by default");
    CHECK(cfg.warning_count == 0, "unexpected warnings: %u", cfg.warning_count);

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"t\"><source channel=\"b\" min=\"0\" max=\"30\"/>"
                             "<face start-angle=\"125\" sweep=\"-250\" radius=\"158\">"
                             "<band from=\"0\" to=\"30\" color=\"#042d36\" width=\"2\" radius=\"128\"/>"
                             "<ticks major-every=\"5\" radius=\"162\"/></face>"
                             "<arc radius=\"150\" width=\"20\" glow=\"8\" head-width=\"3\" lit-ticks=\"false\"/>"
                             "<needle style=\"none\" pivot-radius=\"0\"/></gauge>",
                             0, &cfg) == GAUGE_CONFIG_OK,
          "arc face should parse");
    CHECK(near(cfg.face.sweep, -250.0f), "negative sweep kept, was %f", (double)cfg.face.sweep);
    CHECK(cfg.face.bands[0].radius_px == 128, "band radius");
    CHECK(cfg.face.ticks.radius_px == 162, "ticks radius");
    CHECK(cfg.arc.radius_px == 150 && cfg.arc.width_px == 20 && cfg.arc.glow_px == 8 &&
              cfg.arc.head_width_px == 3 && !cfg.arc.lit_ticks,
          "arc attributes");
    CHECK(cfg.needle.style == GAUGE_NEEDLE_NONE && cfg.needle.pivot_radius_px == 0, "needle none");
    CHECK(cfg.warning_count == 0, "unexpected warnings: %u", cfg.warning_count);

    /* Glow over the limit and a zero width clamp, with a warning each; sweeps clamp by sign. */
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"t\"><source channel=\"b\" min=\"0\" "
                             "max=\"10\"/><arc glow=\"99\" width=\"0\"/></gauge>", 0, &cfg) == GAUGE_CONFIG_OK,
          "clamped arc should parse");
    CHECK(cfg.arc.glow_px == GAUGE_CONFIG_ARC_MAX_GLOW_PX && cfg.arc.width_px == 1, "arc clamps");
    CHECK(cfg.warning_count == 2, "warnings: %u", cfg.warning_count);

    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"t\"><source channel=\"b\" min=\"0\" "
                             "max=\"10\"/><face sweep=\"-400\"/></gauge>", 0, &cfg) == GAUGE_CONFIG_OK,
          "over-long negative sweep should parse");
    CHECK(near(cfg.face.sweep, -360.0f) && cfg.warning_count == 1, "clamped to -360");
    CHECK(gauge_config_parse("<gauge version=\"1\" id=\"t\"><source channel=\"b\" min=\"0\" "
                             "max=\"10\"/><face sweep=\"-0.5\"/></gauge>", 0, &cfg) == GAUGE_CONFIG_OK,
          "tiny negative sweep should parse");
    CHECK(near(cfg.face.sweep, -1.0f) && cfg.warning_count == 1, "clamped to -1");
}

int main(void)
{
    struct {
        const char *name;
        void (*fn)(void);
    } tests[] = {
        {"minimal_document",         test_minimal_document},
        {"full_document",            test_full_document},
        {"rejections",               test_rejections},
        {"unknown_elements_ignored", test_unknown_elements_ignored},
        {"clamping_warns",           test_clamping_warns},
        {"degenerate_elements",      test_degenerate_elements_dropped},
        {"overflow_is_bounded",      test_overflow_is_bounded},
        {"long_strings_truncate",    test_long_strings_truncate},
        {"unsafe_formats_rejected",  test_unsafe_formats_rejected},
        {"builtin_default_is_valid", test_builtin_default_is_valid},
        {"peak",                     test_peak},
        {"trend",                    test_trend},
        {"arc",                      test_arc},
        {"icon",                     test_icon},
        {"tick_band_color",          test_tick_band_color},
        {"shapes_absent_by_default", test_shapes_absent_by_default},
        {"shapes_parse",             test_shapes_parse},
        {"shape_context",            test_shape_context},
        {"shape_validation",         test_shape_validation},
    };

    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        int before = g_failures;
        printf("%s\n", tests[i].name);
        tests[i].fn();
        if (g_failures == before) {
            printf("  ok\n");
        }
    }

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
