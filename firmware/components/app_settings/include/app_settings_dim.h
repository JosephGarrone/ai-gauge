/**
 * @file app_settings_dim.h
 * @brief The panel's brightness from the OBD Display link: the setting's types and the rule.
 *
 * Pure C with no ESP-IDF dependency, so tools/host-tests can check the rule. Behaviour is described
 * in docs/networking.md ("The OBD Display link") and decided in ADR 0018.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APP_SETTINGS_BRIGHTNESS_MIN 10 /**< Below this the AMOLED is unreadable in daylight. */
#define APP_SETTINGS_BRIGHTNESS_MAX 100

/** What the panel's brightness follows while an OBD Display is beaconing. */
typedef enum {
    APP_SETTINGS_DIM_OFF = 0, /**< Nothing: the gauge's own brightness. */
    APP_SETTINGS_DIM_DISPLAY, /**< The display's panel level scales the gauge's own brightness. */
    APP_SETTINGS_DIM_CAR,     /**< The car's dash dimmer, through the gauge's own map. */
    APP_SETTINGS_DIM_COUNT,
} app_settings_dim_source_t;

/**
 * The gauge's map of the car's dash dimmer, tuned on the gauge. Readings between the two ends map
 * linearly between the two levels; beyond either end the level stays at that end's.
 */
typedef struct {
    uint16_t dimmer_dark_x10;   /**< Dimmer reading at the wheel's darkest end, tenths of a %. */
    uint16_t dimmer_bright_x10; /**< Dimmer reading at its brightest end, tenths of a %. */
    uint8_t  level_dark;        /**< Panel %, at the darkest end. */
    uint8_t  level_bright;      /**< Panel %, at the brightest end. */
} app_settings_dim_map_t;

/** What the last beacon said, as the brightness rule needs it. */
typedef struct {
    bool   linked;     /**< A beacon arrived in the last 5 s. The rest is ignored when false. */
    int    bright;     /**< The display panel's level, 0-100, or -1. */
    bool   has_dimmer;
    float  dimmer;     /**< The car's dash dimmer, 0-100 %. */
    int8_t lights;     /**< Headlamps: 1 on, 0 off, -1 unknown. */
    /**
     * The dash's own day/night illumination (the BCM's decision, MS-CAN 0x340): 1 night, 0 day,
     * -1 unknown. Wins over lights when known: the dash stays in day with the auto-headlamps on
     * in daylight, and goes to night with the park lamps alone. ADR 0022.
     */
    int8_t night;
} app_settings_dim_input_t;

/**
 * @brief The panel's brightness now.
 *
 * @param own The gauge's own brightness (the home screen's arc): the level with no display, with
 *            the mode off, and, in car mode, while the dash is in day illumination (the day
 *            level; with no day/night reading, while the headlamps are off).
 * @return Percent, never below APP_SETTINGS_BRIGHTNESS_MIN.
 */
uint8_t app_settings_dim_level(app_settings_dim_source_t source, uint8_t own,
                               const app_settings_dim_map_t *map, const app_settings_dim_input_t *in);

/** @brief The dimmer map's level for one reading, before the floor. */
uint8_t app_settings_dim_map_level(const app_settings_dim_map_t *map, float dimmer);

#ifdef __cplusplus
}
#endif
