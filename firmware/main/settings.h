// Settings kept in NVS (flash): Wi-Fi, the paired TV, the phone-alert topic.
#pragma once
#include <stdbool.h>

typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];
    char screen_id[128];   // the paired TV ("" = not paired)
    char screen_name[64];
    char remote_id[40];    // this button's id towards YouTube (generated once)
    char ntfy_topic[64];   // "" = no phone alerts
} settings_t;

extern settings_t g_settings;

void settings_load(void);    // fills g_settings; generates remote_id / ntfy_topic if missing
void settings_save(void);
bool settings_complete(void);  // Wi-Fi and TV both set
