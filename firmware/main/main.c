// Smash Button: one big button that skips the video (or a skippable ad) on a YouTube TV.
//
// Life cycle (battery powered):
//   deep sleep --press--> wake, join Wi-Fi, bind a YouTube session, do the press
//   awake: presses are instant; after the sleep timer (status page) without one, deep sleep again
//   low battery: the red LED flashes (the chip wakes briefly every few seconds to flash it)
//   asleep: a short wake every CHG_CHECK_MIN minutes checks whether it's charging (see "charging")
//   hold the button 10 s (or no settings yet): setup mode with its own Wi-Fi network
#include <stdio.h>
#include <string.h>
#include "config.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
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

// Charging guess (see "charging" below), kept through deep sleep
typedef enum { CHG_UNKNOWN, CHG_NO, CHG_YES } chg_t;
RTC_DATA_ATTR static int s_chg;          // chg_t
RTC_DATA_ATTR static int s_rest_mv;      // reading at the last asleep check (0: none yet)
RTC_DATA_ATTR static uint64_t s_rest_us; // RTC time of that check, or of falling asleep
RTC_DATA_ATTR static bool s_full_sent;   // "charged" notice already sent for this charge
static bool s_awake;                     // past the asleep-check path in app_main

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
    if (s_awake) {  // the cell rests (and its voltage creeps up) after being awake: no baseline yet
        s_rest_mv = 0;
        s_rest_us = esp_clk_rtc_time();
    }
    if (!held) esp_deep_sleep_enable_gpio_wakeup(BIT64(PIN_BUTTON), ESP_GPIO_WAKEUP_GPIO_LOW);
    if (blink_timer) esp_sleep_enable_timer_wakeup((uint64_t)BLINK_PERIOD_MS * 1000);
    else if (held) esp_sleep_enable_timer_wakeup(10ULL * 1000 * 1000);  // check again later
    else esp_sleep_enable_timer_wakeup(CHG_CHECK_MIN * 60ULL * 1000000);  // charging check
    ESP_LOGI(TAG, "deep sleep%s", blink_timer ? " (low battery blink)" : "");
    esp_deep_sleep_start();
}

static bool batt_present(int mv) { return mv > BATT_ABSENT_MV; }
// "Low" here means: blink the LED. Without an LED, never wake just to blink (it would only
// drain the battery); the phone alerts cover low battery instead.
static bool batt_low(int mv) { return HAS_LED && batt_present(mv) && mv < BATT_BLINK_MV; }

// ---- charging -----------------------------------------------------------------------------
// A guess from the cell voltage (the charger has no status pin the chip can read):
//   awake: readings every 30 s. Plugging in steps the reading up (charge current through the
//   cell), unplugging steps it down. Both are ~30 mV, measured.
//   asleep: a wake every CHG_CHECK_MIN minutes reads the voltage, without Wi-Fi, and compares it
//   with the previous check. Wi-Fi comes on only to send a "charging" or "charged" notice.
#define CHG_HIST 20  // awake readings kept, every 30 s: about 10 minutes
static int s_hist[CHG_HIST], s_hist_n;
static bool s_chg_notice;  // charging just started: tell the phone

static void charge_set(chg_t c, const char *why)
{
    if (c == s_chg) return;
    ESP_LOGI(TAG, "charging: %s (%s)", c == CHG_YES ? "yes" : "no", why);
    s_chg = c;
    s_chg_notice = c == CHG_YES;
    if (c == CHG_NO) s_full_sent = false;
}

// Asleep checks and the waking press: compare with the last resting reading
static void charge_compare(int mv, int base)
{
    if (!base) return;
    if (mv - base >= CHG_RISE_MV) charge_set(CHG_YES, "rose while asleep");
    else if (base - mv >= CHG_RISE_MV) charge_set(CHG_NO, "dropped while asleep");
}

static void charge_awake_reading(int mv)
{
    if (s_hist_n == CHG_HIST) memmove(s_hist, s_hist + 1, --s_hist_n * sizeof(int));
    s_hist[s_hist_n++] = mv;
    const int n = s_hist_n, *h = s_hist;
    if (n >= 3) {  // a step that holds for two readings
        int base = h[n - 3];
        if (h[n - 2] - base >= CHG_STEP_MV && h[n - 1] - base >= CHG_STEP_MV) charge_set(CHG_YES, "stepped up");
        if (base - h[n - 2] >= CHG_STEP_MV && base - h[n - 1] >= CHG_STEP_MV) charge_set(CHG_NO, "stepped down");
    }
    // The trend: first three readings against the last three. Only "charging" can come from it:
    // the 200 mA charge barely moves the reading mid-range (measured flat for 5 minutes at 3.63 V).
    if (n == CHG_HIST && (h[n - 1] + h[n - 2] + h[n - 3] - h[0] - h[1] - h[2]) / 3 >= CHG_TREND_MV)
        charge_set(CHG_YES, "climbing");
    // On a computer's USB port (not a charger) the USB link itself says it's powered
    if (usb_serial_jtag_is_connected()) charge_set(CHG_YES, "computer USB");
}

static bool charge_full(int mv) { return s_chg == CHG_YES && mv >= BATT_FULL_MV; }

static void batt_text(char *out, size_t size)
{
    int mv = s_batt_mv;
    if (!batt_present(mv)) {
        snprintf(out, size, "no battery (USB power), reads %.2f V", mv / 1000.0);
        return;
    }
    const char *chg = charge_full(mv) ? "fully charged" : s_chg == CHG_YES ? "charging"
                    : s_chg == CHG_NO ? "on battery" : "can't tell yet if it's charging";
    snprintf(out, size, "%d%% (%.2f V), %s", battery_percent(mv), mv / 1000.0, chg);
}

// Phone notice for a charge that just started, or that just finished
static void charge_notices(void)
{
    char b[72], m[160];
    batt_text(b, sizeof(b));
    if (s_chg_notice) {
        snprintf(m, sizeof(m), "Plugged in and charging. Battery %s.", b);
        if (ntfy_send("Smash Button charging", m)) s_chg_notice = false;
    }
    if (charge_full(s_batt_mv) && !s_full_sent) {
        snprintf(m, sizeof(m), "Battery full (%.2f V). You can unplug it.", s_batt_mv / 1000.0);
        if (ntfy_send("Smash Button charged", m)) s_full_sent = true;
    }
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
    // Dec 24, 2026: a session bound for a while went stale (commands got HTTP 200, the TV did
    // nothing) while every fresh one worked, the Mac tool's included. So a press on a session
    // older than 30 s binds a fresh one first (~2 s).
    if (lounge_session_age_ms() < 0 || lounge_session_age_ms() > 30000) lounge_reconnect();
    if (!wait_bit(LOUNGE_READY, now_ms() + connect_wait_ms)) return R_OFFLINE;
    wait_bit(LOUNGE_STATE_KNOWN, now_ms() + STATE_WAIT_MS);  // else: fall back to a plain skip
    int64_t deadline = now_ms() + LOCKOUT_MS;
    xEventGroupClearBits(ev, LOUNGE_VIDEO_CHANGED | LOUNGE_AD_ENDED | LOUNGE_SKIP_ENABLED);
    tv_state_t st;
    lounge_get_state(&st);

    if (st.known && st.in_ad && st.ad_skippable && st.skip_enabled) {
        xEventGroupClearBits(ev, LOUNGE_AD_ENDED);
        if (lounge_command("skipAd") != ESP_OK) return R_OFFLINE;
        if (wait_bit(LOUNGE_AD_ENDED, now_ms() + 2000)) return R_AD_SKIPPED;
        // Dec 24, 2026: the TV answered skipAd with HTTP 200 and kept playing the ad, while "next"
        // still worked during the ad. So when skipAd doesn't take, skip the video instead.
        ESP_LOGW(TAG, "skipAd ignored: sending next");
        deadline = now_ms() + LOCKOUT_MS;
    }
    // Not an ad, or an ad without a usable Skip: "next" moves on (it works during ads too)
    xEventGroupClearBits(ev, LOUNGE_VIDEO_CHANGED);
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
    char ip[20], batt[72], now[160], sig[48], hist[CHG_HIST * 6 + 1] = "";
    for (int i = 0, len = 0; i < s_hist_n; i++)
        len += snprintf(hist + len, sizeof(hist) - len, "%s%d", i ? "," : "", s_hist[i]);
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
             "\"signal\":\"%s\",\"sleep_min\":%u,\"lockout_s\":%u,\"battery_mv\":[%s]}",
             FW_VERSION, batt, g_settings.screen_id[0] ? g_settings.screen_name : "not linked", now,
             g_settings.wifi_ssid, ip, g_settings.ntfy_topic,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
             sig, g_settings.sleep_min, g_settings.lockout_s, hist);
}

// ---- battery checks while awake -----------------------------------------------------------

static int battery_mv_median(void)
{
    int a = battery_mv(), b = battery_mv(), c = battery_mv();
    if (a > b) { int t = a; a = b; b = t; }
    if (b > c) b = c;
    return a > b ? a : b;
}

static void battery_check(void)
{
    int mv = battery_mv_median();
    s_batt_mv = mv;
    if (!batt_present(mv)) return;
    charge_awake_reading(mv);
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

static void storage_init(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    settings_load();
}

// Timer wake while asleep: has it been plugged in (or finished charging)? Wi-Fi only to say so.
static void asleep_check(int mv)
{
    uint64_t t = esp_clk_rtc_time();
    if (t - s_rest_us < (CHG_CHECK_MIN * 60ULL - 30) * 1000000) return;  // a blink wake, not a check
    int base = s_rest_mv;
    s_rest_mv = mv;
    s_rest_us = t;
    if (!batt_present(mv)) return;
    charge_compare(mv, base);
    ESP_LOGI(TAG, "asleep check: %d mV (last check %d mV)", mv, base);
    if (!s_chg_notice && !(charge_full(mv) && !s_full_sent)) return;
    if (mv < BATT_CUTOFF_MV) return;
    storage_init();
    if (!settings_complete() || !g_settings.ntfy_topic[0]) return;
    wifi_init();
    if (wifi_connect(g_settings.wifi_ssid, g_settings.wifi_pass, WIFI_GIVE_UP_MS)) charge_notices();
}

void app_main(void)
{
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    power_gpio_init();
    button_init();

    int mv = battery_mv_median();
    s_batt_mv = mv;

    if (cause == ESP_SLEEP_WAKEUP_TIMER && !button_down()) {
        // Low-battery blink or charging check: back to sleep, Wi-Fi only for a charging notice.
        if (batt_low(mv)) led_flash(BLINK_ON_MS);
        asleep_check(mv);
        deep_sleep(batt_low(mv));
    }
    s_awake = true;
    if (cause == ESP_SLEEP_WAKEUP_GPIO && batt_present(mv)) charge_compare(mv, s_rest_mv);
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

    storage_init();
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
        char b[72], m[160];
        batt_text(b, sizeof(b));
        const char *why = cause == ESP_SLEEP_WAKEUP_GPIO ? "Woke up from a button press"
                        : esp_reset_reason() == ESP_RST_SW ? "Restarted (firmware update)"
                        : "Powered on";
        snprintf(m, sizeof(m), "%s. Battery %s.", why, b);
        if (ntfy_send("Smash Button awake", m)) s_chg_notice = false;  // it already says "charging"
    }

    int64_t last_press = now_ms(), last_batt = now_ms(), last_blink = 0;
    for (;;) {
        int dummy;
        if (xQueueReceive(s_press_q, &dummy, pdMS_TO_TICKS(500))) {
            do_press(15000);  // may bind a fresh session first
            last_press = now_ms();
        }
        int64_t t = now_ms();
        if (t - last_batt >= 30000) {
            battery_check();
            charge_notices();
            last_batt = t;
        }
        if (batt_low(s_batt_mv) && t - last_blink >= BLINK_PERIOD_MS) {
            led_flash(BLINK_ON_MS);
            last_blink = t;
        }
        int64_t idle_since = last_press;
        if (web_last_activity_us() / 1000 > idle_since) idle_since = web_last_activity_us() / 1000;
        if (t - idle_since > g_settings.sleep_min * 60000LL && !web_busy()) {
            char b[72], m[160];
            batt_text(b, sizeof(b));
            snprintf(m, sizeof(m), "No presses for %d minutes. Battery %s. Press the button to wake it.",
                     g_settings.sleep_min, b);
            ntfy_send("Smash Button asleep", m);
            deep_sleep(batt_low(s_batt_mv));
        }
    }
}
