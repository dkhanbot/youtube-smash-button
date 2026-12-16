// Pins and tuning for the smash button. Board: Seeed XIAO ESP32-C5.
#pragma once

#define FW_VERSION        "0.1.5"
#define HOSTNAME          "smash-button"   // http://smash-button.local, and the name the router sees

// Pins (XIAO label -> ESP32-C5 GPIO, per Seeed's pin map)
#define PIN_BUTTON        1    // D0: button to GND, 4.7k pull-up to 3V3. Deep-sleep wake pin.
#define HAS_LED           0    // 1 = red low-battery LED fitted on D2 (blinks when low)
#define PIN_LED           25   // D2: red low-battery LED via 330R-1k to GND (active high)
#define PIN_USER_LED      27   // onboard user LED, active low (debug feedback only)
#define PIN_BAT_ADC       6    // battery sense, behind a 1:2 divider
#define PIN_BAT_EN        26   // turns the battery-sense switch on (high)

// Behaviour
#define LOCKOUT_MS        5000             // ignore presses until the TV confirms or this passes
#define STATE_WAIT_MS     2000             // after waking, wait this long for the TV's state
#define IDLE_SLEEP_MS     (30 * 60 * 1000) // deep sleep after this long without a press
#define WIFI_GIVE_UP_MS   30000            // no Wi-Fi for this long after waking: sleep again

// Battery (millivolts at the cell)
#define BATT_ABSENT_MV    2500   // below this: no battery, running on USB; ignore battery logic
#define BATT_CUTOFF_MV    3300   // stop using Wi-Fi, only blink, to protect the cell
#define BATT_NOTIFY2_MV   3400   // second phone alert (~5%)
#define BATT_BLINK_MV     3500   // start blinking the LED (~10%)
#define BATT_NOTIFY1_MV   3550   // first phone alert (~15%)
#define BATT_RESET_MV     3900   // charged again: re-arm alerts
#define BLINK_PERIOD_MS   4000
#define BLINK_ON_MS       30
