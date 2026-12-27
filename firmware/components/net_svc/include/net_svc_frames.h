/**
 * @file net_svc_frames.h
 * @brief Parsing the UDP frames the gauge receives: telemetry and the OBD Display's beacon, and
 *        making a string safe for the ones it sends.
 *
 * Pure C with no ESP-IDF dependency, so tools/host-tests can run it against the exact frames the
 * display sends. The formats are normative in docs/networking.md ("Telemetry ingest", "The OBD
 * Display link").
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The beacon's `baro` range the gauge takes, kPa absolute: sensor_hub's atmospheric range. */
#define NET_SVC_BARO_MIN_KPA 60.0
#define NET_SVC_BARO_MAX_KPA 110.0

/** The display's over/underboost alarm (ADR 0024). */
typedef enum {
    NET_SVC_BOOST_ALARM_NONE = 0,
    NET_SVC_BOOST_ALARM_UNDER,
    NET_SVC_BOOST_ALARM_OVER,
} net_svc_boost_alarm_t;

/** What one beacon carried. A field the beacon left out reads as unknown. */
typedef struct {
    int     bright; /**< The display panel's brightness, 0-100, or -1. */
    bool    has_dimmer;
    float   dimmer; /**< The car's dash dimmer, 0-100 %, when has_dimmer. */
    int8_t  lights; /**< Headlamps: 1 on, 0 off, -1 unknown. */
    int8_t  night;  /**< The dash's own illumination: 1 night, 0 day, -1 unknown. */
    bool    has_baro;
    float   baro;   /**< Barometric pressure boost is worked out against, kPa absolute, when has_baro. */
    net_svc_boost_alarm_t boost_alarm; /**< The boost alarm standing on the display, or none. */
    uint8_t src[4]; /**< The sender's IPv4 address, filled in by the receiver, not the parser. */
} net_svc_link_beacon_t;

/** @brief True if the datagram is the OBD Display's beacon (`"t":"obd"`). */
bool net_svc_frame_is_beacon(const char *json);

/**
 * @brief Read a beacon's fields. Unknown keys are ignored, and a field that is missing, malformed
 * or out of range reads as unknown, so an older or newer display still links. Leaves src alone.
 */
void net_svc_frame_parse_beacon(const char *json, net_svc_link_beacon_t *out);

/** @brief Read a telemetry frame, `{"ch":"boost","v":1.23}`. False if it is malformed. */
bool net_svc_frame_parse_telemetry(const char *json, char *channel, size_t channel_len, float *value);

/**
 * @brief Copy @p src for use as a JSON string value, dropping '"', '\' and any byte outside printable
 * ASCII. A face's channel and unit are cut to a byte length, which can split a UTF-8 character, and
 * the display cannot decode a string that ends in half of one.
 */
void net_svc_json_safe(char *dst, size_t len, const char *src);

#ifdef __cplusplus
}
#endif
