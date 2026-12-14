// Battery sense, the red low-battery LED, the onboard LED, and phone alerts (ntfy).
#pragma once
#include <stdbool.h>

void power_gpio_init(void);
int battery_mv(void);              // cell voltage in mV (0 if the reading failed)
int battery_percent(int mv);       // rough LiPo estimate
void led_flash(int ms);            // red LED
void user_led_flash(int ms);       // onboard LED (debug feedback)
bool ntfy_send(const char *title, const char *message);  // needs Wi-Fi; false if not sent
