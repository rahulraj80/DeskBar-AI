#pragma once
#include <stdint.h>
#include <stdbool.h>

/**
 * Low-pack guard: park the device instead of dragging the cell flat.
 *
 * Voltage-keyed on purpose. The percentage the firmware reports comes from a
 * curve served by battery_cal.php, which is still fitted to the previous pack;
 * pack volts come straight off the ADC (3 mV resolution). For the LG INR18650
 * MJ1 now fitted, 3.30 V is the agreed floor: below it the discharge curve
 * dives, the remaining charge is worth minutes, and the datasheet's 2.5 V
 * cut-off is a capacity-test endpoint, not a daily-use floor.
 *
 * Deep sleep here is self-protection, not a UX feature: the panel is blacked
 * out first, and the wake timer only re-checks whether a charger arrived. If
 * nothing did, the guard puts the device straight back to sleep from setup()
 * before the UI is brought up.
 */

#define PWR_GUARD_SLEEP_MV        3300          // at or below this -> park
#define PWR_GUARD_RECOVER_MV      3450          // must exceed this to run again
// A full minute below the floor. A false park is expensive (the device only
// wakes to look for a charger, so clearing it needs a power cycle), and the
// battery task feeds a rolling average, not a single ADC read.
#define PWR_GUARD_STRIKES         6             // consecutive 10 s samples before parking
#define PWR_GUARD_WAKE_INTERVAL_S (30UL * 60UL) // re-check for a charger every 30 min

#ifdef __cplusplus
extern "C" {
#endif

/** Call once, early in setup(), before the UI is initialised. */
void power_guard_init(void);

/**
 * True when the device is coming back from a low-pack sleep and the pack is
 * still below PWR_GUARD_RECOVER_MV. setup() must then re-sleep immediately.
 */
bool power_guard_stay_asleep(void);

/** True once the guard has parked the device for a low pack this power cycle. */
bool power_guard_parked_for_low_batt(void);

/**
 * Feed every battery sample. Parks the device after PWR_GUARD_STRIKES
 * consecutive readings at or below PWR_GUARD_SLEEP_MV while not charging.
 */
void power_guard_tick(float volts, bool charging);

/** Black the panel out, arm the wake timer and enter deep sleep. Runtime path. */
void power_guard_enter_sleep(const char *why);

/**
 * Sleep without touching the panel, I2C or the amp. Use from setup() before
 * those peripherals are initialised: the expander/I2C bus is not up yet, and the
 * panel is still unlit at that point anyway.
 */
void power_guard_sleep_early(const char *why);

#ifdef __cplusplus
}
#endif
