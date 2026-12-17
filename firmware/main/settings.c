#include "settings.h"
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"

static const char *TAG = "settings";
settings_t g_settings;

static void get_str(nvs_handle_t h, const char *key, char *dst, size_t size)
{
    size_t len = size;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) dst[0] = 0;
}

static void random_hex(char *dst, int nbytes)
{
    for (int i = 0; i < nbytes; i++) sprintf(dst + 2 * i, "%02x", (unsigned)(esp_random() & 0xff));
}

void settings_load(void)
{
    memset(&g_settings, 0, sizeof(g_settings));
    nvs_handle_t h;
    if (nvs_open("smash", NVS_READONLY, &h) == ESP_OK) {
        get_str(h, "ssid", g_settings.wifi_ssid, sizeof(g_settings.wifi_ssid));
        get_str(h, "pass", g_settings.wifi_pass, sizeof(g_settings.wifi_pass));
        get_str(h, "screen", g_settings.screen_id, sizeof(g_settings.screen_id));
        get_str(h, "sname", g_settings.screen_name, sizeof(g_settings.screen_name));
        get_str(h, "remote", g_settings.remote_id, sizeof(g_settings.remote_id));
        get_str(h, "ntfy", g_settings.ntfy_topic, sizeof(g_settings.ntfy_topic));
        nvs_get_u16(h, "sleepmin", &g_settings.sleep_min);
        nvs_get_u16(h, "lockout", &g_settings.lockout_s);
        nvs_close(h);
    }
    if (g_settings.sleep_min < 1 || g_settings.sleep_min > SLEEP_MIN_MAX) g_settings.sleep_min = SLEEP_MIN_DEFAULT;
    if (g_settings.lockout_s > LOCKOUT_S_MAX) g_settings.lockout_s = 0;
    bool changed = false;
    if (!g_settings.remote_id[0]) {  // UUID v4 shape, like the phone app uses
        char hex[33];
        random_hex(hex, 16);
        snprintf(g_settings.remote_id, sizeof(g_settings.remote_id), "%.8s-%.4s-4%.3s-a%.3s-%.12s",
                 hex, hex + 8, hex + 12, hex + 15, hex + 18);
        changed = true;
    }
    if (!g_settings.ntfy_topic[0]) {
        strcpy(g_settings.ntfy_topic, "smash-");
        random_hex(g_settings.ntfy_topic + 6, 8);
        changed = true;
    }
    if (changed) settings_save();
    ESP_LOGI(TAG, "wifi '%s', tv %s", g_settings.wifi_ssid,
             g_settings.screen_id[0] ? g_settings.screen_name : "(not paired)");
}

void settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open("smash", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed");
        return;
    }
    nvs_set_str(h, "ssid", g_settings.wifi_ssid);
    nvs_set_str(h, "pass", g_settings.wifi_pass);
    nvs_set_str(h, "screen", g_settings.screen_id);
    nvs_set_str(h, "sname", g_settings.screen_name);
    nvs_set_str(h, "remote", g_settings.remote_id);
    nvs_set_str(h, "ntfy", g_settings.ntfy_topic);
    nvs_set_u16(h, "sleepmin", g_settings.sleep_min);
    nvs_set_u16(h, "lockout", g_settings.lockout_s);
    nvs_commit(h);
    nvs_close(h);
}

bool settings_complete(void)
{
    return g_settings.wifi_ssid[0] && g_settings.screen_id[0];
}
