// Web pages: the setup page (on the "Smash Button Setup" network) and the status page (on the
// home network while the button is awake), plus firmware updates over Wi-Fi.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void web_start(bool setup_mode);
bool web_busy(void);                  // a firmware update or setup is in progress
int64_t web_last_activity_us(void);   // last request time (esp_timer), keeps the button awake

// Provided by main.c
void app_status_json(char *out, size_t size);
void app_request_smash(void);         // the page's test button: same as a real press
