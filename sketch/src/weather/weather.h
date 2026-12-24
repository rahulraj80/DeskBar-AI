//==============  WEATHER & POLLUTION =====================
#pragma once

#include <Arduino.h>

#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))


extern char query_parameter[64];
extern const int8_t UTC_offset_hour[];
extern const int8_t UTC_offset_minute[];
extern uint8_t temp_unit;// 0 = celcius ,1 = farenheit
extern uint8_t offset_hour_index;
extern uint8_t offset_minute_index;



void updateWeatherPanel();
// True when a real fetch filled the panel within max_age_ms. A failed fetch
// leaves the old reading on screen, so this timestamp is the only proof.
bool weather_panel_fresh(uint32_t max_age_ms);
// True while a fetch is in flight. The radio governor must not park the link
// out from under it.
bool weather_update_running(void);
void weatherAnimation(bool animate);
void weather_reset_geolocation(void);