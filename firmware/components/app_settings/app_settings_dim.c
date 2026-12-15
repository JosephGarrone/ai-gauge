/*
 * The panel's brightness from the OBD Display link. See app_settings_dim.h; ADR 0018.
 */

#include "app_settings_dim.h"

#include <math.h>
#include <stddef.h>

static uint8_t clamp_level(int v)
{
    if (v < APP_SETTINGS_BRIGHTNESS_MIN) {
        return APP_SETTINGS_BRIGHTNESS_MIN;
    }
    if (v > APP_SETTINGS_BRIGHTNESS_MAX) {
        return APP_SETTINGS_BRIGHTNESS_MAX;
    }
    return (uint8_t)v;
}

uint8_t app_settings_dim_map_level(const app_settings_dim_map_t *map, float dimmer)
{
    float lo = map->dimmer_dark_x10 / 10.0f;
    float hi = map->dimmer_bright_x10 / 10.0f;
    float t;
    if (hi == lo) {
        t = (dimmer >= hi) ? 1.0f : 0.0f;
    } else {
        /* Either way round: a car whose dimmer reads lower when brighter maps the same. */
        t = (dimmer - lo) / (hi - lo);
    }
    if (!(t > 0.0f)) {
        t = 0.0f; /* also catches NaN */
    } else if (t > 1.0f) {
        t = 1.0f;
    }
    float v = map->level_dark + t * ((float)map->level_bright - (float)map->level_dark);
    return (uint8_t)lroundf(v);
}

uint8_t app_settings_dim_level(app_settings_dim_source_t source, uint8_t own,
                               const app_settings_dim_map_t *map, const app_settings_dim_input_t *in)
{
    int v = own;
    if (in != NULL && in->linked) {
        bool by_display = false;
        if (source == APP_SETTINGS_DIM_CAR) {
            /* The dash's own day/night state when the display has it, else the headlamps. */
            int8_t night = in->night >= 0 ? in->night : in->lights;
            if (night == 0) {
                /* Daylight: the dimmer wheel sits wherever it was left for the night. */
                v = own;
            } else if (in->has_dimmer) {
                v = app_settings_dim_map_level(map, in->dimmer);
            } else {
                /* An older display, or one without MS-CAN: its own level is all there is. */
                by_display = true;
            }
        } else if (source == APP_SETTINGS_DIM_DISPLAY) {
            by_display = true;
        }
        if (by_display && in->bright >= 0) {
            /* The gauge's own level is its level at the display's full brightness. */
            v = own * (in->bright > 100 ? 100 : in->bright) / 100;
        }
    }
    return clamp_level(v);
}
