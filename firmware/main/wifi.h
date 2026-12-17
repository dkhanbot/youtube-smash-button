#pragma once
#include <stdbool.h>
#include <stddef.h>

#define SETUP_AP_SSID "Smash Button Setup"

void wifi_init(void);
bool wifi_connect(const char *ssid, const char *pass, int timeout_ms);  // station mode
bool wifi_connected(void);
void wifi_start_setup_ap(void);   // AP (open) + station, for the setup page
int wifi_scan_json(char *out, size_t size);  // JSON array of nearby network names
void wifi_ip(char *out, size_t size);
void wifi_signal(char *out, size_t size);  // e.g. "-58 dBm, strong (5 GHz, channel 36)"
void wifi_stop(void);
void wifi_start_mdns(void);      // announce HOSTNAME.local + the web page (after connecting)
