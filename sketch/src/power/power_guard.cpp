#include "power_guard.h"

#include <Arduino.h>
#include <esp_attr.h>
#include <esp_sleep.h>
#include <esp_system.h>

#include "battery/battery.h"
#include "lcd_bl_bsp/lcd_bl_pwm_bsp.h"
#include "tca9554/tca9554.h"

// Survives deep sleep (RTC slow memory), cleared only by a real power-on.
RTC_DATA_ATTR static uint8_t s_rtc_parked_for_low_batt = 0;

static uint8_t s_strikes = 0;

void power_guard_init(void) {
    const esp_reset_reason_t reason = esp_reset_reason();
    if (reason == ESP_RST_DEEPSLEEP && s_rtc_parked_for_low_batt) {
        log_i("[PWR_GUARD] woke from a low-pack sleep (%u mV floor)",
              (unsigned)PWR_GUARD_SLEEP_MV);
    } else if (reason != ESP_RST_DEEPSLEEP) {
        // A real power-on or reset: the pack may well have been charged.
        s_rtc_parked_for_low_batt = 0;
    }
}

bool power_guard_parked_for_low_batt(void) {
    return s_rtc_parked_for_low_batt != 0;
}

bool power_guard_stay_asleep(void) {
    if (!s_rtc_parked_for_low_batt) {
        return false;
    }

    const float v = readRawBatteryVoltage();
    if (v * 1000.0f >= (float)PWR_GUARD_RECOVER_MV) {
        // A charger arrived (or the pack recovered): allow a normal boot.
        log_i("[PWR_GUARD] recovery at %.2fV -> normal boot", v);
        s_rtc_parked_for_low_batt = 0;
        return false;
    }

    log_i("[PWR_GUARD] still at %.2fV (< %u mV) -> staying parked", v,
          (unsigned)PWR_GUARD_RECOVER_MV);
    return true;
}

void power_guard_enter_sleep(const char *why) {
    log_w("[PWR_GUARD] parking: %s", why ? why : "low pack");

    // Leave the panel dark before the CPU stops, otherwise the backlight keeps
    // burning while the device sleeps and the guard defeats itself. Cutting the
    // boost rail is safe here because a wake is a full reboot, which re-inits
    // the expander - the old "boost rail stays cut forever" trap only applied to
    // cutting it inside a running session.
    setUpduty(255);  // inverted PWM: 255 = off
    bsp_set_audio_amp_power(false);
    bsp_set_backlight_power(false);

    s_rtc_parked_for_low_batt = 1;
    esp_sleep_enable_timer_wakeup((uint64_t)PWR_GUARD_WAKE_INTERVAL_S * 1000000ULL);
    delay(150);  // let the final log line reach the UART
    esp_deep_sleep_start();
}

void power_guard_sleep_early(const char *why) {
    log_w("[PWR_GUARD] parking (pre-init): %s", why ? why : "low pack");
    s_rtc_parked_for_low_batt = 1;
    esp_sleep_enable_timer_wakeup((uint64_t)PWR_GUARD_WAKE_INTERVAL_S * 1000000ULL);
    delay(100);
    esp_deep_sleep_start();
}

void power_guard_tick(float volts, bool charging) {
    if (charging) {
        s_strikes = 0;
        return;
    }

    if (volts * 1000.0f <= (float)PWR_GUARD_SLEEP_MV) {
        if (s_strikes < 255) s_strikes++;
        log_i("[PWR_GUARD] %.2fV at/below the %u mV floor (%u/%u)", volts,
              (unsigned)PWR_GUARD_SLEEP_MV, (unsigned)s_strikes,
              (unsigned)PWR_GUARD_STRIKES);
        if (s_strikes >= PWR_GUARD_STRIKES) {
            s_strikes = 0;
            power_guard_enter_sleep("pack at the voltage floor");
        }
    } else {
        s_strikes = 0;
    }
}
