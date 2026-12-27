/*
 * The UDP frames' parsing, kept apart from the socket so the host tests can run it. See
 * net_svc_frames.h, and docs/networking.md for the formats.
 *
 * A full JSON parser is available in ESP-IDF, but this runs per datagram at telemetry rates and the
 * frames are small, flat and fixed. Anything malformed is dropped rather than guessed at.
 */

#include "net_svc_frames.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Where a key's value starts in a small flat JSON object: just past the colon and any spaces, or
 * NULL. Good enough for the frames here, which have no nesting and no key inside a string value.
 */
static const char *json_value(const char *json, const char *key)
{
    char quoted[24];
    int  n = snprintf(quoted, sizeof(quoted), "\"%s\"", key);
    if (n <= 0 || n >= (int)sizeof(quoted)) {
        return NULL;
    }
    const char *p = strstr(json, quoted);
    if (p == NULL) {
        return NULL;
    }
    p += n;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != ':') {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

/* True if the value at @p v is the bare word @p word, followed by a delimiter. */
static bool json_word_is(const char *v, const char *word)
{
    size_t n = strlen(word);
    if (strncmp(v, word, n) != 0) {
        return false;
    }
    char after = v[n];
    return after == ',' || after == '}' || after == ' ' || after == '\t' || after == '\0';
}

bool net_svc_frame_is_beacon(const char *json)
{
    const char *v = json_value(json, "t");
    return v != NULL && v[0] == '"' && strncmp(v + 1, "obd", 3) == 0 && v[4] == '"';
}

void net_svc_frame_parse_beacon(const char *json, net_svc_link_beacon_t *out)
{
    out->bright     = -1;
    out->has_dimmer = false;
    out->dimmer     = 0.0f;
    out->lights     = -1;
    out->night      = -1;
    out->has_baro   = false;
    out->baro       = 0.0f;
    out->boost_alarm = NET_SVC_BOOST_ALARM_NONE;

    const char *v = json_value(json, "bright");
    if (v != NULL) {
        char *end = NULL;
        long  b   = strtol(v, &end, 10);
        if (end != v && b >= 0 && b <= 100) {
            out->bright = (int)b;
        }
    }

    v = json_value(json, "dimmer");
    if (v != NULL) {
        char  *end = NULL;
        double d   = strtod(v, &end);
        /* strtod() accepts "nan" and "inf", which JSON does not; out of range is not a reading. */
        if (end != v && isfinite(d) && d >= 0.0 && d <= 100.0) {
            out->has_dimmer = true;
            out->dimmer     = (float)d;
        }
    }

    v = json_value(json, "baro");
    if (v != NULL) {
        char  *end = NULL;
        double d   = strtod(v, &end);
        /* Anything outside what the gauge accepts as atmospheric is not a barometer reading. */
        if (end != v && isfinite(d) && d >= NET_SVC_BARO_MIN_KPA && d <= NET_SVC_BARO_MAX_KPA) {
            out->has_baro = true;
            out->baro     = (float)d;
        }
    }

    v = json_value(json, "lights");
    if (v != NULL) {
        if (json_word_is(v, "true")) {
            out->lights = 1;
        } else if (json_word_is(v, "false")) {
            out->lights = 0;
        }
    }

    v = json_value(json, "night");
    if (v != NULL) {
        if (json_word_is(v, "true")) {
            out->night = 1;
        } else if (json_word_is(v, "false")) {
            out->night = 0;
        }
    }

    v = json_value(json, "boost_alarm");
    if (v != NULL) {
        if (json_word_is(v, "\"over\"")) {
            out->boost_alarm = NET_SVC_BOOST_ALARM_OVER;
        } else if (json_word_is(v, "\"under\"")) {
            out->boost_alarm = NET_SVC_BOOST_ALARM_UNDER;
        }
    }
}

bool net_svc_frame_parse_telemetry(const char *json, char *channel, size_t channel_len, float *value)
{
    const char *ch = strstr(json, "\"ch\"");
    const char *v  = strstr(json, "\"v\"");
    if (ch == NULL || v == NULL) {
        return false;
    }

    ch = strchr(ch + 4, '"');
    if (ch == NULL) {
        return false;
    }
    ch++;

    size_t i = 0;
    while (*ch != '\0' && *ch != '"' && i + 1 < channel_len) {
        channel[i++] = *ch++;
    }
    channel[i] = '\0';
    if (i == 0 || *ch != '"') {
        return false;
    }

    v = strchr(v + 3, ':');
    if (v == NULL) {
        return false;
    }

    char  *end = NULL;
    double d   = strtod(v + 1, &end);
    /*
     * strtod() accepts "nan" and "inf", which JSON does not and no gauge can show. Judged as the float
     * it becomes: 1e39 is a finite double but an infinite float.
     */
    float f = (float)d;
    if (end == v + 1 || !isfinite(f)) {
        return false;
    }

    *value = f;
    return true;
}

void net_svc_json_safe(char *dst, size_t len, const char *src)
{
    size_t i = 0;
    for (; *src != '\0' && i + 1 < len; src++) {
        /* Plain char is unsigned on Xtensa and signed on most hosts, so compare as unsigned. */
        unsigned char c = (unsigned char)*src;
        if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') {
            dst[i++] = (char)c;
        }
    }
    dst[i] = '\0';
}
