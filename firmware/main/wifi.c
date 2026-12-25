#include "wifi.h"
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "config.h"
#include "lounge.h"
#include "mdns.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

static const char *TAG = "wifi";
static EventGroupHandle_t s_ev;
static esp_netif_t *s_sta;
static bool s_keep_connected;
#define GOT_IP BIT0

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_ev, GOT_IP);
        if (s_keep_connected) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        // An IPv6 link-local address lets mDNS answer the AAAA query too. Without one the Mac
        // waits ~5 s for that answer before opening http://smash-button.local.
        esp_netif_create_ip6_linklocal(s_sta);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_ev, GOT_IP);
        lounge_reconnect();  // after a Wi-Fi drop the old connections are dead (no-op at start-up)
    }
}

void wifi_init(void)
{
    s_ev = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(s_sta, HOSTNAME);  // the name the router's DHCP list shows
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));  // our own settings live in NVS
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
}

static bool s_started;

bool wifi_connect(const char *ssid, const char *pass, int timeout_ms)
{
    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, pass, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    wc.sta.listen_interval = 3;  // wake for every 3rd beacon in power save
    if (!s_started) {
        esp_wifi_set_mode(WIFI_MODE_STA);
    } else {
        s_keep_connected = false;
        esp_wifi_disconnect();
    }
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    if (!s_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_started = true;
    }
    s_keep_connected = true;
    esp_wifi_connect();
    bool ok = xEventGroupWaitBits(s_ev, GOT_IP, pdFALSE, pdTRUE, pdMS_TO_TICKS(timeout_ms)) & GOT_IP;
    if (ok) {
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        ESP_LOGI(TAG, "connected to '%s'", ssid);
    } else {
        ESP_LOGW(TAG, "could not connect to '%s'", ssid);
    }
    return ok;
}

bool wifi_connected(void)
{
    return s_ev && (xEventGroupGetBits(s_ev) & GOT_IP);
}

void wifi_start_setup_ap(void)
{
    esp_netif_create_default_wifi_ap();  // 192.168.4.1
    wifi_config_t ap = {0};
    strlcpy((char *)ap.ap.ssid, SETUP_AP_SSID, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(SETUP_AP_SSID);
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (!s_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_started = true;
    }
    ESP_LOGI(TAG, "setup network '%s' is up", SETUP_AP_SSID);
}

int wifi_scan_json(char *out, size_t size)
{
    wifi_scan_config_t sc = {0};
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        snprintf(out, size, "[]");
        return 0;
    }
    uint16_t n = 24;
    static wifi_ap_record_t recs[24];  // ~2 KB: keep it off the web server's stack
    esp_wifi_scan_get_ap_records(&n, recs);
    size_t o = (size_t)snprintf(out, size, "[");
    int count = 0;
    for (int i = 0; i < n && o + 80 < size; i++) {
        const char *s = (const char *)recs[i].ssid;
        if (!s[0]) continue;
        bool dup = false;  // the same network often shows up once per access point/band
        for (int k = 0; k < i; k++) dup |= strcmp(s, (const char *)recs[k].ssid) == 0;
        if (dup) continue;
        o += (size_t)snprintf(out + o, size - o, "%s{\"ssid\":\"", count ? "," : "");
        for (; *s && o + 8 < size; s++) {  // JSON-escape
            if (*s == '"' || *s == '\\') out[o++] = '\\';
            if ((unsigned char)*s >= 0x20) out[o++] = *s;
        }
        o += (size_t)snprintf(out + o, size - o, "\",\"rssi\":%d,\"band\":\"%s\"}", recs[i].rssi,
                              recs[i].primary > 14 ? "5" : "2.4");
        count++;
    }
    snprintf(out + o, size - o, "]");
    return count;
}

void wifi_ip(char *out, size_t size)
{
    esp_netif_ip_info_t ip;
    if (s_sta && esp_netif_get_ip_info(s_sta, &ip) == ESP_OK && ip.ip.addr) {
        snprintf(out, size, IPSTR, IP2STR(&ip.ip));
    } else {
        snprintf(out, size, "-");
    }
}

void wifi_stop(void)
{
    s_keep_connected = false;
    if (s_started) esp_wifi_stop();
    s_started = false;
}

void wifi_start_mdns(void)
{
    static bool started;
    if (started) return;
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS failed to start");
        return;
    }
    mdns_hostname_set(HOSTNAME);
    mdns_instance_name_set("Smash Button");
    mdns_service_add("Smash Button", "_http", "_tcp", 80, NULL, 0);
    started = true;
    ESP_LOGI(TAG, "reachable as http://%s.local", HOSTNAME);
}

void wifi_signal(char *out, size_t size)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        snprintf(out, size, "not connected");
        return;
    }
    const char *q = ap.rssi >= -60 ? "strong" : ap.rssi >= -70 ? "good" : ap.rssi >= -80 ? "weak" : "very weak";
    snprintf(out, size, "%d dBm, %s (%s GHz, channel %d)", ap.rssi, q, ap.primary > 14 ? "5" : "2.4",
             ap.primary);
}
