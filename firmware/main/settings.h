// Settings kept in NVS (flash): Wi-Fi, the paired TV, the phone-alert topic.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];
    char screen_id[128];   // the paired TV ("" = not paired)
    char screen_name[64];
    char remote_id[40];    // this button's id towards YouTube (generated once)
    char ntfy_topic[64];   // "" = no phone alerts
    uint16_t sleep_min;    // deep sleep after this many minutes without a press
    uint16_t lockout_s;    // at least this long between skips (0 = as soon as the TV confirms)
} settings_t;

extern settings_t g_settings;

void settings_load(void);    // fills g_settings; generates remote_id / ntfy_topic if missing
void settings_save(void);
bool settings_complete(void);  // Wi-Fi and TV both set
#define SLEEP_MIN_DEFAULT 30
#define SLEEP_MIN_MAX     240
#define LOCKOUT_S_MAX     60
