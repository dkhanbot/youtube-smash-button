#include "power.h"
#include <stdio.h>
#include "config.h"
#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lounge.h"
#include "settings.h"

static const char *TAG = "power";

void power_gpio_init(void)
{
    gpio_config_t out = {
        .pin_bit_mask = BIT64(PIN_LED) | BIT64(PIN_USER_LED) | BIT64(PIN_BAT_EN),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out);
    gpio_set_level(PIN_LED, 0);
    gpio_set_level(PIN_USER_LED, 1);  // active low: off
    gpio_set_level(PIN_BAT_EN, 0);
}

int battery_mv(void)
{
    adc_unit_t unit;
    adc_channel_t ch;
    if (adc_oneshot_io_to_channel(PIN_BAT_ADC, &unit, &ch) != ESP_OK) return 0;
    adc_oneshot_unit_handle_t adc;
    adc_oneshot_unit_init_cfg_t ucfg = { .unit_id = unit };
    if (adc_oneshot_new_unit(&ucfg, &adc) != ESP_OK) return 0;
    adc_oneshot_chan_cfg_t ccfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    adc_oneshot_config_channel(adc, ch, &ccfg);
    adc_cali_handle_t cali = NULL;
    adc_cali_curve_fitting_config_t cal = { .unit_id = unit, .chan = ch, .atten = ADC_ATTEN_DB_12,
                                            .bitwidth = ADC_BITWIDTH_DEFAULT };
    adc_cali_create_scheme_curve_fitting(&cal, &cali);

    gpio_set_level(PIN_BAT_EN, 1);  // connect the divider only while measuring
    // Let the sense switch and divider settle. Measured on the board: 0 ms reads ~0.4 V, 2 ms+
    // reads the true voltage. (vTaskDelay(5 ms) was 0 ticks at the 100 Hz tick: the old bug.)
    esp_rom_delay_us(10 * 1000);
    int sum = 0, n = 0;
    for (int i = 0; i < 16; i++) {
        int raw, mv;
        if (adc_oneshot_read(adc, ch, &raw) != ESP_OK) continue;
        if (cali && adc_cali_raw_to_voltage(cali, raw, &mv) == ESP_OK) sum += mv;
        else sum += raw * 3300 / 4095;
        n++;
    }
    gpio_set_level(PIN_BAT_EN, 0);
    if (cali) adc_cali_delete_scheme_curve_fitting(cali);
    adc_oneshot_del_unit(adc);
    return n ? 2 * sum / n : 0;  // 1:2 divider
}

int battery_percent(int mv)
{
    // Rough resting-voltage curve for a single LiPo cell.
    static const int pts[][2] = {{4150, 100}, {4000, 85}, {3850, 65}, {3750, 45},
                                 {3650, 25}, {3550, 15}, {3450, 7}, {3300, 0}};
    if (mv >= pts[0][0]) return 100;
    for (int i = 1; i < (int)(sizeof(pts) / sizeof(pts[0])); i++) {
        if (mv >= pts[i][0]) {
            int dv = pts[i - 1][0] - pts[i][0], dp = pts[i - 1][1] - pts[i][1];
            return pts[i][1] + (mv - pts[i][0]) * dp / dv;
        }
    }
    return 0;
}

void led_flash(int ms)
{
    gpio_set_level(PIN_LED, 1);
    vTaskDelay(pdMS_TO_TICKS(ms));
    gpio_set_level(PIN_LED, 0);
}

void user_led_flash(int ms)
{
    gpio_set_level(PIN_USER_LED, 0);
    vTaskDelay(pdMS_TO_TICKS(ms));
    gpio_set_level(PIN_USER_LED, 1);
}

bool ntfy_send(const char *title, const char *message)
{
    if (!g_settings.ntfy_topic[0]) return false;
    char url[128];
    snprintf(url, sizeof(url), "https://ntfy.sh/%s", g_settings.ntfy_topic);
    int st = https_post(url, "text/plain", message, "Title", title, NULL, 0);
    ESP_LOGI(TAG, "ntfy '%s' -> HTTP %d", title, st);
    return st == 200;
}

