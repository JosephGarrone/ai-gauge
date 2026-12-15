/**
 * @file settings_api.h
 * @brief Every setting on the gauge's settings pages, read and written over HTTP
 *        (`GET` and `POST /api/settings`; docs/networking.md, "Settings").
 *
 * The OBD Display's gauge page uses it, so a gauge mounted at the A-pillar can be set up from the
 * display. The wiring to net_svc is in app_main.c; face switching stays there too and is handed in.
 */
#pragma once

#include <stddef.h>

#include "esp_err.h"

typedef struct {
    /* Called with the display lock held. Both are app_main's settings-page handlers. */
    void (*select_face)(const char *id);
    void (*select_reading)(const char *channel);
    /* The face on screen ("" for the built-in face) and the channel it reads. Display lock held. */
    const char *(*active_face)(void);
    const char *(*active_channel)(void);
} settings_api_hooks_t;

void settings_api_init(const settings_api_hooks_t *hooks);

/** net_svc's settings_get: the JSON object. HTTP task. */
size_t settings_api_get(char *buf, size_t len);

/** net_svc's settings_set: form-encoded fields, checked together, then applied and saved. HTTP task. */
esp_err_t settings_api_set(const char *form, char *msg, size_t msg_len);
