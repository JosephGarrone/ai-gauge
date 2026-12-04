/**
 * @file net_svc_frames.h
 * @brief Parsing the UDP frames the gauge receives: telemetry and the OBD Display's beacon.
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

/** What one beacon carried. A field the beacon left out reads as unknown. */
typedef struct {
    int     bright; /**< The display panel's brightness, 0-100, or -1. */
    bool    has_dimmer;
    float   dimmer; /**< The car's dash dimmer, 0-100 %, when has_dimmer. */
    int8_t  lights; /**< Headlamps: 1 on, 0 off, -1 unknown. */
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

#ifdef __cplusplus
}
#endif
