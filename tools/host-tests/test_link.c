/*
 * Host tests for the OBD Display link's frame parsing (net_svc_frames.c) and the brightness rule it
 * feeds (app_settings_dim.c). The frames are the display's own (docs/networking.md, "The OBD
 * Display link").
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "app_settings_dim.h"
#include "net_svc_frames.h"

static int s_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            s_failures++;                                               \
        }                                                               \
    } while (0)

static net_svc_link_beacon_t parse(const char *json)
{
    net_svc_link_beacon_t b;
    memset(&b, 0xA5, sizeof(b));
    net_svc_frame_parse_beacon(json, &b);
    return b;
}

static void test_beacons(void)
{
    /* The new display's beacon, with both fields. */
    const char *full = "{\"t\":\"obd\",\"ver\":1,\"seq\":7,\"bright\":62,\"dimmer\":41.5,\"lights\":true}";
    CHECK(net_svc_frame_is_beacon(full));
    net_svc_link_beacon_t b = parse(full);
    CHECK(b.bright == 62);
    CHECK(b.has_dimmer && fabsf(b.dimmer - 41.5f) < 1e-4f);
    CHECK(b.lights == 1);

    b = parse("{\"t\":\"obd\",\"ver\":1,\"seq\":8,\"bright\":100,\"dimmer\":0.0,\"lights\":false}");
    CHECK(b.bright == 100 && b.has_dimmer && b.dimmer == 0.0f && b.lights == 0);

    /* An old display: bright only. */
    const char *old = "{\"t\":\"obd\",\"ver\":1,\"seq\":7,\"bright\":62}";
    CHECK(net_svc_frame_is_beacon(old));
    b = parse(old);
    CHECK(b.bright == 62 && !b.has_dimmer && b.lights == -1);

    /* No reading of anything (bright left out too). */
    b = parse("{\"t\":\"obd\",\"ver\":1,\"seq\":1}");
    CHECK(b.bright == -1 && !b.has_dimmer && b.lights == -1);

    /* Lights without the dimmer, the dimmer without lights. */
    b = parse("{\"t\":\"obd\",\"ver\":1,\"seq\":2,\"bright\":40,\"lights\":false}");
    CHECK(!b.has_dimmer && b.lights == 0);
    b = parse("{\"t\":\"obd\",\"ver\":1,\"seq\":2,\"dimmer\":75.5}");
    CHECK(b.has_dimmer && fabsf(b.dimmer - 75.5f) < 1e-4f && b.lights == -1 && b.bright == -1);

    /* Spaces, and a key order the display does not use. */
    b = parse("{ \"lights\" : true , \"dimmer\" : 12.3 , \"t\" : \"obd\" , \"bright\" : 5 }");
    CHECK(b.bright == 5 && b.has_dimmer && fabsf(b.dimmer - 12.3f) < 1e-4f && b.lights == 1);

    /* A later version's unknown fields are ignored. */
    b = parse("{\"t\":\"obd\",\"ver\":2,\"seq\":3,\"bright\":50,\"dimmer\":20.0,\"lights\":true,"
              "\"mood\":true,\"theme\":\"dark\"}");
    CHECK(b.bright == 50 && b.has_dimmer && b.lights == 1);

    /* The boost alarm: either way, absent, and anything else as none. */
    b = parse("{\"t\":\"obd\",\"ver\":1,\"seq\":4,\"night\":false,\"baro\":101.8,\"boost_alarm\":\"over\"}");
    CHECK(b.boost_alarm == NET_SVC_BOOST_ALARM_OVER && b.has_baro && b.night == 0);
    b = parse("{\"t\":\"obd\",\"boost_alarm\":\"under\",\"bright\":62}");
    CHECK(b.boost_alarm == NET_SVC_BOOST_ALARM_UNDER && b.bright == 62);
    CHECK(parse(full).boost_alarm == NET_SVC_BOOST_ALARM_NONE);
    b = parse("{\"t\":\"obd\",\"boost_alarm\":\"overdue\"}");
    CHECK(b.boost_alarm == NET_SVC_BOOST_ALARM_NONE);
    b = parse("{\"t\":\"obd\",\"boost_alarm\":true}");
    CHECK(b.boost_alarm == NET_SVC_BOOST_ALARM_NONE);

    /* Out of range or malformed reads as unknown. */
    b = parse("{\"t\":\"obd\",\"bright\":101,\"dimmer\":100.5,\"lights\":\"yes\"}");
    CHECK(b.bright == -1 && !b.has_dimmer && b.lights == -1);
    b = parse("{\"t\":\"obd\",\"dimmer\":-0.1,\"lights\":truest}");
    CHECK(!b.has_dimmer && b.lights == -1);
    b = parse("{\"t\":\"obd\",\"dimmer\":nan}");
    CHECK(!b.has_dimmer);
    b = parse("{\"t\":\"obd\",\"dimmer\":\"41.5\"}");
    CHECK(!b.has_dimmer);
    b = parse("{\"t\":\"obd\",\"dimmer\":null,\"lights\":null}");
    CHECK(!b.has_dimmer && b.lights == -1);

    /* Barometric pressure: the display's reference for boost, kPa absolute. */
    /* night: the dash's own day/night, absent or malformed reads as unknown. */
    b = parse("{\"t\":\"obd\",\"ver\":1,\"seq\":10,\"bright\":100,\"lights\":true,\"night\":false}");
    CHECK(b.lights == 1 && b.night == 0);
    b = parse("{\"t\":\"obd\",\"night\":true,\"lights\":false}");
    CHECK(b.lights == 0 && b.night == 1);
    b = parse("{\"t\":\"obd\",\"night\":1}");
    CHECK(b.night == -1);
    CHECK(parse("{\"t\":\"obd\",\"lights\":true}").night == -1);

    b = parse("{\"t\":\"obd\",\"ver\":1,\"seq\":9,\"bright\":62,\"dimmer\":41.5,\"lights\":true,\"baro\":101.8}");
    CHECK(b.has_baro && fabsf(b.baro - 101.8f) < 1e-4f && b.has_dimmer && b.lights == 1);
    b = parse("{\"t\":\"obd\",\"baro\":60.0}");
    CHECK(b.has_baro && b.baro == 60.0f);
    CHECK(!parse("{\"t\":\"obd\",\"bright\":62}").has_baro);
    CHECK(!parse("{\"t\":\"obd\",\"baro\":59.9}").has_baro);
    CHECK(!parse("{\"t\":\"obd\",\"baro\":110.1}").has_baro);
    CHECK(!parse("{\"t\":\"obd\",\"baro\":nan}").has_baro);
    CHECK(!parse("{\"t\":\"obd\",\"baro\":\"101.8\"}").has_baro);
    CHECK(!parse("{\"t\":\"obd\",\"baro\":null}").has_baro);

    /* Not beacons. */
    CHECK(!net_svc_frame_is_beacon("{\"ch\":\"boost\",\"v\":1.0}"));
    CHECK(!net_svc_frame_is_beacon("{\"t\":\"gauge\",\"ver\":1}"));
    CHECK(!net_svc_frame_is_beacon("{\"t\":\"obdx\"}"));
}

static void test_telemetry(void)
{
    char  ch[32];
    float v = 0;
    CHECK(net_svc_frame_parse_telemetry("{\"ch\":\"engine.coolant_temp\",\"v\":88.5}", ch, sizeof(ch), &v));
    CHECK(strcmp(ch, "engine.coolant_temp") == 0 && fabsf(v - 88.5f) < 1e-4f);
    CHECK(!net_svc_frame_parse_telemetry("{\"ch\":\"boost\",\"v\":inf}", ch, sizeof(ch), &v));
    /* Finite as a double, infinite as the float the gauge keeps. */
    CHECK(!net_svc_frame_parse_telemetry("{\"ch\":\"boost\",\"v\":1e39}", ch, sizeof(ch), &v));
    CHECK(!net_svc_frame_parse_telemetry("{\"ch\":\"\",\"v\":1}", ch, sizeof(ch), &v));
    CHECK(!net_svc_frame_parse_telemetry("{\"v\":1}", ch, sizeof(ch), &v));
    /* A beacon is not telemetry: it carries no "ch". */
    CHECK(!net_svc_frame_parse_telemetry("{\"t\":\"obd\",\"ver\":1,\"seq\":7,\"bright\":62,\"dimmer\":41.5}",
                                         ch, sizeof(ch), &v));
}

static const app_settings_dim_map_t k_map = {
    .dimmer_dark_x10 = 0, .dimmer_bright_x10 = 755, .level_dark = 15, .level_bright = 50};

static uint8_t level_night(app_settings_dim_source_t src, uint8_t own, bool linked, int bright, bool has_dim,
                           float dim, int lights, int night)
{
    app_settings_dim_input_t in = {.linked     = linked,
                                   .bright     = bright,
                                   .has_dimmer = has_dim,
                                   .dimmer     = dim,
                                   .lights     = (int8_t)lights,
                                   .night      = (int8_t)night};
    return app_settings_dim_level(src, own, &k_map, &in);
}

/* No day/night reading: the headlamps stand in, as from a display older than ADR 0022. */
static uint8_t level(app_settings_dim_source_t src, uint8_t own, bool linked, int bright, bool has_dim,
                     float dim, int lights)
{
    return level_night(src, own, linked, bright, has_dim, dim, lights, -1);
}

static void test_brightness(void)
{
    const app_settings_dim_source_t car = APP_SETTINGS_DIM_CAR, disp = APP_SETTINGS_DIM_DISPLAY,
                                    off = APP_SETTINGS_DIM_OFF;

    /* No display: the gauge's own setting, whatever the mode. */
    CHECK(level(car, 70, false, 20, true, 0.0f, 1) == 70);
    CHECK(level(disp, 70, false, 20, true, 0.0f, 1) == 70);
    CHECK(app_settings_dim_level(car, 70, &k_map, NULL) == 70);

    /* Off ignores the display. */
    CHECK(level(off, 70, true, 20, true, 0.0f, 1) == 70);

    /* Car: headlamps off is the day level, whatever the wheel says. */
    CHECK(level(car, 70, true, 25, true, 0.0f, 0) == 70);
    CHECK(level(car, 70, true, -1, false, 0.0f, 0) == 70);

    /* Car: headlamps on or unknown follow the map, ends and middle, clamped beyond the ends. */
    CHECK(level(car, 70, true, 62, true, 0.0f, 1) == 15);
    CHECK(level(car, 70, true, 62, true, 75.5f, 1) == 50);
    CHECK(level(car, 70, true, 62, true, 37.75f, -1) == 33); /* 15 + 0.5 * 35 = 32.5 -> 33 */
    CHECK(level(car, 70, true, 62, true, 90.0f, 1) == 50);

    /* Car without a dimmer reading: the display's level scales, as Display mode does. */
    CHECK(level(car, 80, true, 50, false, 0.0f, 1) == 40);
    CHECK(level(car, 80, true, -1, false, 0.0f, -1) == 80);

    /* Car: the dash's own day/night wins over the headlamps when known. Day with the
     * auto-headlamps on is the day level; night with the park lamps alone (headlamps off) follows
     * the map. */
    CHECK(level_night(car, 70, true, 62, true, 0.0f, 1, 0) == 70);
    CHECK(level_night(car, 70, true, 62, true, 75.5f, 0, 1) == 50);
    CHECK(level_night(car, 70, true, 62, true, 0.0f, 0, 1) == 15);
    CHECK(level_night(car, 70, true, 62, true, 37.75f, -1, 1) == 33);
    CHECK(level_night(car, 70, true, 25, true, 0.0f, -1, 0) == 70);
    /* Display mode ignores it: the display's own level already follows it. */
    CHECK(level_night(disp, 80, true, 50, true, 0.0f, 1, 0) == 40);

    /* Display: own x bright / 100, never below the floor. */
    CHECK(level(disp, 80, true, 50, true, 0.0f, 1) == 40);
    CHECK(level(disp, 50, true, 5, true, 0.0f, 1) == APP_SETTINGS_BRIGHTNESS_MIN);
    CHECK(level(disp, 80, true, -1, true, 0.0f, 1) == 80);

    /* The floor holds for a map set below it, and ends either way round map the same. */
    app_settings_dim_map_t inv = {.dimmer_dark_x10 = 800, .dimmer_bright_x10 = 100, .level_dark = 20, .level_bright = 90};
    CHECK(app_settings_dim_map_level(&inv, 80.0f) == 20);
    CHECK(app_settings_dim_map_level(&inv, 10.0f) == 90);
    CHECK(app_settings_dim_map_level(&inv, 45.0f) == 55);
    app_settings_dim_map_t same = {.dimmer_dark_x10 = 300, .dimmer_bright_x10 = 300, .level_dark = 20, .level_bright = 90};
    CHECK(app_settings_dim_map_level(&same, 29.9f) == 20);
    CHECK(app_settings_dim_map_level(&same, 30.0f) == 90);
    CHECK(app_settings_dim_map_level(&k_map, NAN) == 15);
}

static void test_json_safe(void)
{
    char out[16];
    net_svc_json_safe(out, sizeof(out), "psi");
    CHECK(strcmp(out, "psi") == 0);
    /* Dropped, as docs/networking.md says: non-ASCII (the degree sign), quotes, controls, DEL. */
    net_svc_json_safe(out, sizeof(out), "\xC2\xB0" "C");
    CHECK(strcmp(out, "C") == 0);
    net_svc_json_safe(out, sizeof(out), "a\"b\\c\n\x7F" "d");
    CHECK(strcmp(out, "abcd") == 0);
    /* A name cut through a UTF-8 character leaves half of one, which must not go out. */
    net_svc_json_safe(out, sizeof(out), "oil\xC2");
    CHECK(strcmp(out, "oil") == 0);
    net_svc_json_safe(out, 4, "boost");
    CHECK(strcmp(out, "boo") == 0);
}

int main(void)
{
    test_beacons();
    test_telemetry();
    test_json_safe();
    test_brightness();
    if (s_failures != 0) {
        printf("%d failure(s)\n", s_failures);
        return 1;
    }
    printf("link: all passed\n");
    return 0;
}
