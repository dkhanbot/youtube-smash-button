// Smash Button: one big button that skips the video (or a skippable ad) on a YouTube TV.
//
// Life cycle (battery powered):
//   deep sleep --press--> wake, join Wi-Fi, bind a YouTube session, do the press
//   awake: presses are instant; after the sleep timer (status page) without one, deep sleep again
//   low battery: the red LED flashes (the chip wakes briefly every few seconds to flash it)
//   hold the button 10 s (or no settings yet): setup mode with its own Wi-Fi network
#include <stdio.h>
#include <string.h>
#include "config.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_private/esp_clk.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lounge.h"
#include "nvs_flash.h"
#include "power.h"
#include "settings.h"
#include "web.h"
#include "wifi.h"

static const char *TAG = "smash";

RTC_DATA_ATTR static int s_alert_level;  // phone alerts already sent this discharge: 0, 1, 2

static QueueHandle_t s_press_q;
static volatile bool s_armed = true;
static volatile int s_batt_mv;
static char s_last_result[64] = "-";

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static bool button_down(void) { return gpio_get_level(PIN_BUTTON) == 0; }

// ---- button -------------------------------------------------------------------------------

static TaskHandle_t s_button_task;

static void IRAM_ATTR button_isr(void *arg)
{
    (void)arg;
    gpio_intr_disable(PIN_BUTTON);  // re-enabled by the task once the button is released
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_button_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static void button_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(20));  // debounce
        if (button_down()) {
            if (s_armed) {
                int one = 1;
                xQueueSend(s_press_q, &one, 0);
            } else {
                ESP_LOGI(TAG, "press ignored (lockout)");
            }
            int stable = 0;  // wait for a clean release so one press = one skip
            while (stable < 3) {
                vTaskDelay(pdMS_TO_TICKS(20));
                stable = button_down() ? 0 : stable + 1;
            }
        }
        gpio_intr_enable(PIN_BUTTON);
    }
}

static void button_init(void)
{
    gpio_config_t in = {
        .pin_bit_mask = BIT64(PIN_BUTTON),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,  // the external 4.7k does the real work
        .intr_type = GPIO_INTR_LOW_LEVEL,  // level, so it also wakes the chip from light sleep
    };
    gpio_config(&in);
}

static void button_start_interrupts(void)
{
    s_press_q = xQueueCreate(1, sizeof(int));
    xTaskCreate(button_task, "button", 3072, NULL, 10, &s_button_task);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(PIN_BUTTON, button_isr, NULL);
    gpio_wakeup_enable(PIN_BUTTON, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
}

void app_request_smash(void)
{
    int one = 1;
    if (s_armed && s_press_q) xQueueSend(s_press_q, &one, 0);
}

// ---- deep sleep ---------------------------------------------------------------------------

static void deep_sleep(bool blink_timer)
{
    // Don't sleep with the button held: the wake pin would wake us straight back up.
    for (int i = 0; i < 250 && button_down(); i++) vTaskDelay(pdMS_TO_TICKS(20));
    bool held = button_down();
    gpio_set_level(PIN_LED, 0);
    wifi_stop();
    if (!held) esp_deep_sleep_enable_gpio_wakeup(BIT64(PIN_BUTTON), ESP_GPIO_WAKEUP_GPIO_LOW);
    if (blink_timer) esp_sleep_enable_timer_wakeup((uint64_t)BLINK_PERIOD_MS * 1000);
    else if (held) esp_sleep_enable_timer_wakeup(10ULL * 1000 * 1000);  // check again later
    ESP_LOGI(TAG, "deep sleep%s", blink_timer ? " (low battery blink)" : "");
    esp_deep_sleep_start();
}

static bool batt_present(int mv) { return mv > BATT_ABSENT_MV; }
// "Low" here means: blink the LED. Without an LED, never wake just to blink (it would only
// drain the battery); the phone alerts cover low battery instead.
static bool batt_low(int mv) { return HAS_LED && batt_present(mv) && mv < BATT_BLINK_MV; }

static void batt_text(char *out, size_t size)
{
    int mv = s_batt_mv;
    if (batt_present(mv)) snprintf(out, size, "%d%% (%.2f V)", battery_percent(mv), mv / 1000.0);
    else snprintf(out, size, "no battery (USB power), reads %.2f V", mv / 1000.0);
}

// ---- the smash ----------------------------------------------------------------------------

typedef enum { R_SKIPPED, R_AD_SKIPPED, R_UNSKIPPABLE, R_SKIP_NOT_READY, R_NO_CONFIRM, R_OFFLINE } result_t;

static const char *result_name(result_t r)
{
    static const char *n[] = {"skipped video", "skipped ad", "unskippable ad",
                              "ad skip button never appeared", "TV didn't confirm", "not connected"};
    return n[r];
}

static bool wait_bit(EventBits_t bit, int64_t deadline_ms)
{
    int64_t left = deadline_ms - now_ms();
    if (left <= 0) return xEventGroupGetBits(lounge_events()) & bit;
    return xEventGroupWaitBits(lounge_events(), bit, pdFALSE, pdTRUE, pdMS_TO_TICKS(left)) & bit;
}

// One press: skip the ad if a skippable one is playing (waiting for its Skip button if needed),
// otherwise skip the video. Returns when the TV confirms or LOCKOUT_MS has passed.
static result_t smash(int connect_wait_ms)
{
    EventGroupHandle_t ev = lounge_events();
    if (!wait_bit(LOUNGE_READY, now_ms() + connect_wait_ms)) return R_OFFLINE;
    int64_t deadline = now_ms() + LOCKOUT_MS;
    wait_bit(LOUNGE_STATE_KNOWN, now_ms() + STATE_WAIT_MS);  // else: fall back to a plain skip
    xEventGroupClearBits(ev, LOUNGE_VIDEO_CHANGED | LOUNGE_AD_ENDED | LOUNGE_SKIP_ENABLED);
    tv_state_t st;
    lounge_get_state(&st);

    if (st.known && st.in_ad) {
        if (!st.ad_skippable) return R_UNSKIPPABLE;
        if (!st.skip_enabled && !wait_bit(LOUNGE_SKIP_ENABLED, deadline)) return R_SKIP_NOT_READY;
        xEventGroupClearBits(ev, LOUNGE_AD_ENDED);
        if (lounge_command("skipAd") != ESP_OK) return R_OFFLINE;
        return wait_bit(LOUNGE_AD_ENDED, deadline) ? R_AD_SKIPPED : R_NO_CONFIRM;
    }
    if (lounge_command("next") != ESP_OK) return R_OFFLINE;
    return wait_bit(LOUNGE_VIDEO_CHANGED, deadline) ? R_SKIPPED : R_NO_CONFIRM;
}

static void do_press(int connect_wait_ms)
{
    s_armed = false;
    int64_t t0 = now_ms();
    result_t r = smash(connect_wait_ms);
    snprintf(s_last_result, sizeof(s_last_result), "%s (%lld ms)", result_name(r), now_ms() - t0);
    ESP_LOGI(TAG, "press: %s", s_last_result);
    if (r == R_SKIPPED || r == R_AD_SKIPPED) user_led_flash(80);
    int64_t min_end = t0 + g_settings.lockout_s * 1000LL;  // the lockout set on the status page
    while (now_ms() < min_end) vTaskDelay(pdMS_TO_TICKS(100));
    xQueueReset(s_press_q);  // presses during the lockout don't count
    s_armed = true;
}

// ---- status for the web page --------------------------------------------------------------

void app_status_json(char *out, size_t size)
{
    char ip[20], batt[48], now[160], sig[48];
    wifi_ip(ip, sizeof(ip));
    wifi_signal(sig, sizeof(sig));
    batt_text(batt, sizeof(batt));
    tv_state_t st = {0};
    if (lounge_events()) lounge_get_state(&st);
    snprintf(now, sizeof(now), "%s%s | last press: %s",
             !st.known ? "unknown" : st.in_ad ? (st.skip_enabled ? "ad (skippable now)" : "ad") : "video ",
             st.known && !st.in_ad ? st.video : "", s_last_result);
    snprintf(out, size,
             "{\"version\":\"%s\",\"battery\":\"%s\",\"tv\":\"%s\",\"now\":\"%s\","
             "\"wifi\":\"%s (%s)\",\"ntfy\":\"%s\","
             "\"memory\":\"%u KB free (biggest %u KB), PSRAM %u KB free\","
             "\"signal\":\"%s\",\"sleep_min\":%u,\"lockout_s\":%u}",
             FW_VERSION, batt, g_settings.screen_id[0] ? g_settings.screen_name : "not linked", now,
             g_settings.wifi_ssid, ip, g_settings.ntfy_topic,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
             sig, g_settings.sleep_min, g_settings.lockout_s);
}

// ---- battery checks while awake -----------------------------------------------------------

static void battery_check(void)
{
    int mv = battery_mv();
    s_batt_mv = mv;
    if (!batt_present(mv)) return;
    if (mv > BATT_RESET_MV) s_alert_level = 0;
    char m[96];
    if (mv < BATT_NOTIFY2_MV && s_alert_level < 2) {
        snprintf(m, sizeof(m), "Battery very low (%d%%). Charge it soon or it will stop working.",
                 battery_percent(mv));
        if (ntfy_send("Smash Button battery", m)) s_alert_level = 2;
    } else if (mv < BATT_NOTIFY1_MV && s_alert_level < 1) {
        snprintf(m, sizeof(m), "Battery low (%d%%). Time to charge the smash button.", battery_percent(mv));
        if (ntfy_send("Smash Button battery", m)) s_alert_level = 1;
    }
    if (mv < BATT_CUTOFF_MV) {
        ESP_LOGW(TAG, "battery %d mV: cut-off", mv);
        deep_sleep(HAS_LED);
    }
}

// ---- modes --------------------------------------------------------------------------------

static void setup_mode(void)
{
    ESP_LOGI(TAG, "setup mode");
    wifi_start_setup_ap();
    web_start(true);
    for (;;) {  // slow onboard-LED blink shows setup mode
        user_led_flash(100);
        vTaskDelay(pdMS_TO_TICKS(1900));
        if (!web_busy() && esp_timer_get_time() - web_last_activity_us() > 15LL * 60 * 1000000) {
            deep_sleep(false);  // nobody came to set it up
        }
    }
}

static void enable_power_management(void)
{
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = esp_clk_xtal_freq() / 1000000,
        .light_sleep_enable = true,
    };
    esp_err_t e = esp_pm_configure(&pm);
    if (e != ESP_OK) ESP_LOGW(TAG, "power management not enabled: %s", esp_err_to_name(e));
#endif
}

void app_main(void)
{
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    power_gpio_init();
    button_init();

    int mv = battery_mv();
    s_batt_mv = mv;

    if (cause == ESP_SLEEP_WAKEUP_TIMER && !button_down()) {
        // Low-battery blink wake: flash and go straight back to sleep, no Wi-Fi.
        if (batt_low(mv)) led_flash(BLINK_ON_MS);
        deep_sleep(batt_low(mv));
    }
    if (batt_present(mv) && mv < BATT_CUTOFF_MV) {
        for (int i = 0; i < 3; i++) {
            led_flash(BLINK_ON_MS * 3);
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        deep_sleep(HAS_LED);
    }

    // A press woke us (or power-on). Holding it for 10 s means "setup mode".
    bool pressed = button_down() || cause == ESP_SLEEP_WAKEUP_GPIO;  // a quick smash may be over already
    bool want_setup = false;
    int64_t t0 = now_ms();
    while (button_down()) {
        if (now_ms() - t0 > 10000) {
            want_setup = true;
            for (int i = 0; i < 5; i++) {  // confirm with quick flashes
                user_led_flash(60);
                vTaskDelay(pdMS_TO_TICKS(60));
            }
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    settings_load();
    wifi_init();
    ESP_LOGI(TAG, "Smash Button %s, wake cause %d, battery %d mV", FW_VERSION, cause, mv);

    if (want_setup || !settings_complete()) setup_mode();

    if (!wifi_connect(g_settings.wifi_ssid, g_settings.wifi_pass, WIFI_GIVE_UP_MS)) {
        ESP_LOGW(TAG, "no Wi-Fi: back to sleep");
        deep_sleep(batt_low(mv));
    }
    esp_ota_mark_app_valid_cancel_rollback();  // Wi-Fi works, so updates can reach us again
    wifi_start_mdns();
    lounge_start();
    web_start(false);
    button_start_interrupts();
    enable_power_management();
    battery_check();

    if (pressed) do_press(15000);  // the press that woke us: allow time to connect
    {
        // Phone notice that it's awake (after the waking press, so it never delays a skip)
        char b[48], m[128];
        batt_text(b, sizeof(b));
        const char *why = cause == ESP_SLEEP_WAKEUP_GPIO ? "Woke up from a button press"
                        : esp_reset_reason() == ESP_RST_SW ? "Restarted (firmware update)"
                        : "Powered on";
        snprintf(m, sizeof(m), "%s. Battery %s.", why, b);
        ntfy_send("Smash Button awake", m);
    }

    int64_t last_press = now_ms(), last_batt = now_ms(), last_blink = 0;
    for (;;) {
        int dummy;
        if (xQueueReceive(s_press_q, &dummy, pdMS_TO_TICKS(500))) {
            do_press(LOCKOUT_MS);
            last_press = now_ms();
        }
        int64_t t = now_ms();
        if (t - last_batt > 60000) {
            battery_check();
            last_batt = t;
        }
        if (batt_low(s_batt_mv) && t - last_blink >= BLINK_PERIOD_MS) {
            led_flash(BLINK_ON_MS);
            last_blink = t;
        }
        int64_t idle_since = last_press;
        if (web_last_activity_us() / 1000 > idle_since) idle_since = web_last_activity_us() / 1000;
        if (t - idle_since > g_settings.sleep_min * 60000LL && !web_busy()) {
            char b[48], m[128];
            batt_text(b, sizeof(b));
            snprintf(m, sizeof(m), "No presses for %d minutes. Battery %s. Press the button to wake it.",
                     g_settings.sleep_min, b);
            ntfy_send("Smash Button asleep", m);
            deep_sleep(batt_low(s_batt_mv));
        }
    }
}
