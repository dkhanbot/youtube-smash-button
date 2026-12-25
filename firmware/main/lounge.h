// YouTube "Link with TV code" (lounge) remote session: keeps one session bound, follows the
// TV's events on a long-poll, and sends commands over a reused HTTPS connection.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "tv_state.h"

#define LOUNGE_READY         BIT0  // session bound; commands can be sent
#define LOUNGE_STATE_KNOWN   BIT1  // the TV has replayed what it is playing
#define LOUNGE_VIDEO_CHANGED BIT2
#define LOUNGE_AD_ENDED      BIT3
#define LOUNGE_SKIP_ENABLED  BIT4

void lounge_start(void);                     // after Wi-Fi is up; runs in its own task
EventGroupHandle_t lounge_events(void);
void lounge_get_state(tv_state_t *out);
esp_err_t lounge_command(const char *cmd);   // "next", "skipAd", "pause", ...
void lounge_reconnect(void);                 // drop the session and bind a fresh one now
int64_t lounge_session_age_ms(void);        // age of the bound session, -1 if none

// Pair with a "Link with TV code" code (digits; spaces/dashes ignored). On success fills
// screen_id / screen_name in g_settings and saves them. Needs internet; can run before
// lounge_start. Writes a short reason into err on failure.
esp_err_t lounge_pair(const char *code, char *err, size_t err_size);

// Shared HTTPS helper (also used for phone alerts): POST a body, read up to out_size-1 bytes
// of the response into out (may be NULL). Returns the HTTP status, or -1 on network error.
int https_post(const char *url, const char *content_type, const char *body,
               const char *extra_header_name, const char *extra_header_value,
               char *out, size_t out_size);
const char *https_last_error(void);  // why the last https_post failed ("" if none yet)
