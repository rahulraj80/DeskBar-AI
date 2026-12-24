#include "weather.h"
#include "network/network.h"
#include "pcf85063/pcf85063.h"
#include "ui/ui.h"
#include "lvgl_port/lvgl_port.h"
#include "secrets/secrets_manager.h"
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include "esp_heap_caps.h"
#include "user_config.h"

// Dedicated IP geolocation service (free, no API key, works over HTTP)
// Used to resolve accurate lat/long before calling weather provider,
// since weatherapi.com's built-in "auto:ip" geolocation is often inaccurate.
static char s_geo_url[192] = {0};
static char s_geo_provider[32] = {0};
static bool s_geo_enabled = true;

// Cached resolved coordinates from IP geolocation, so we don't re-resolve every cycle
static char s_resolved_latlon[64] = {0};
static bool s_geolocation_resolved = false;

// Weather provider selection: "met.no" or "open-meteo" or "weatherapi.com"
static char s_weather_provider[32] = {0};

// weatherapi.com fallback (requires API key)
static char s_weather_url[512] = {0};
static char s_weather_api_key[64] = {0};

// Query parameter for weather lookup: "auto:ip" or "lat,lon" or city name
char query_parameter[64] = "auto:ip";

// Initialize provider settings from secrets (baked defaults or /secrets.ini overrides)
static void weather_init_providers(void) {
    const char *geo_enabled = secrets_get_weather_geo_enabled();
    s_geo_enabled = (strcasecmp(geo_enabled, "true") == 0);
    const char *geo_provider = secrets_get_weather_geo_provider();
    strncpy(s_geo_provider, geo_provider, sizeof(s_geo_provider) - 1);
    const char *geo_url = secrets_get_weather_geo_url();
    strncpy(s_geo_url, geo_url, sizeof(s_geo_url) - 1);
    const char *provider = secrets_get_weather_provider();
    strncpy(s_weather_provider, provider, sizeof(s_weather_provider) - 1);

    const char *weather_url = WEATHER_API_URL;
    const char *weather_key = WEATHER_API_KEY;
    strncpy(s_weather_url, weather_url, sizeof(s_weather_url) - 1);
    strncpy(s_weather_api_key, weather_key, sizeof(s_weather_api_key) - 1);
}

// Resolve the device's public IP to latitude/longitude using the configured geo provider.
// Returns true and writes "lat,lon" into outBuf on success.
static bool resolveIPGeolocation(char *outBuf, size_t outBufSize) {
  if (WiFi.status() != WL_CONNECTED) return false;

  static char jsonBuf[2048];
  if (!fetchUrlData(s_geo_url, false, jsonBuf, sizeof(jsonBuf))) {
    Serial.printf("[WEATHER DEBUG] IP geolocation fetch failed (%s)\n", s_geo_url);
    return false;
  }

  static JsonDocument doc;
  doc.clear();
  DeserializationError error = deserializeJson(doc, jsonBuf);
  if (error) {
    log_e("IP geolocation JSON parse failed: %s", error.c_str());
    return false;
  }

  // ip-api returns lat/lon as JSON *numbers*; reading them into a const char*
  // always yields "" (ArduinoJson will not coerce), which made every successful
  // response look like "missing lat/lon".
  if (!doc.containsKey("lat") || !doc.containsKey("lon")) {
    Serial.printf("[WEATHER] geolocation response from %s has no lat/lon: %.200s\n",
                  s_geo_provider, jsonBuf);
    return false;
  }
  const float lat = doc["lat"].as<float>();
  const float lon = doc["lon"].as<float>();
  if (lat == 0.0f && lon == 0.0f) {
    Serial.printf("[WEATHER] geolocation response from %s resolved to 0,0: %.200s\n",
                  s_geo_provider, jsonBuf);
    return false;
  }

  snprintf(outBuf, outBufSize, "%.4f,%.4f", lat, lon);
  Serial.printf("[WEATHER] IP geolocation resolved (%s): %s\n", s_geo_provider, outBuf);
  return true;
}

// Map met.no symbol_code to weatherapi.com condition code (for UI icons/backgrounds)
static uint16_t metno_symbol_to_code(const char *symbol) {
    if (!symbol) return 1000;
    if (strstr(symbol, "clearsky_day"))   return 1000;
    if (strstr(symbol, "clearsky_night")) return 1000;
    if (strstr(symbol, "fair_day"))       return 1003;
    if (strstr(symbol, "fair_night"))     return 1003;
    if (strstr(symbol, "partlycloudy_day")) return 1003;
    if (strstr(symbol, "partlycloudy_night")) return 1003;
    if (strstr(symbol, "cloudy"))         return 1006;
    if (strstr(symbol, "fog"))            return 1030;
    if (strstr(symbol, "rain"))           return 1063;
    if (strstr(symbol, "sleet"))          return 1066;
    if (strstr(symbol, "snow"))           return 1066;
    if (strstr(symbol, "thunder"))        return 1087;
    return 1000;
}
const int8_t UTC_offset_hour[27] = {14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0, -1, -2, -3, -4, -5, -6, -7, -8, -9, -10, -11, -12};
const int8_t UTC_offset_minute[7] = {45, 30, 15, 0, -15, -30, -45};
uint8_t temp_unit = 0; // unit index  0=celcius, 1 = farenheit
uint8_t city_index = 0;
uint8_t offset_hour_index = 0;
uint8_t offset_minute_index = 0;

static TaskHandle_t weatherTask = NULL;
// millis() of the last successful weather fetch that reached the panel; 0 =
// nothing fetched since boot.
static volatile uint32_t s_weather_last_ok_ms = 0;

struct Weather_JSON { // all aqi data from json
  char state[64];

  uint8_t usepa_index;
  const char *name;
  char last_updated[32];

  float temp_c;
  float temp_f;
  float wind_kph;
  float wind_mph;
  float wind_degree;
  char wind_dir[8];
  float pressure_mb;
  float pressure_in;
  float precip_mm;
  float precip_in;
  float humidity;
  float cloud;
  float feelslike_c;
  float feelslike_f;
  float uv;
  uint16_t code;
  uint8_t is_day;

  // AQI
  float co;
  float no2;
  float o3;
  float so2;
  float pm2_5;
  float pm10;

  // Presence flags. A field without data is rendered grey, never faked with a
  // zero that looks like a reading.
  bool has_temp, has_feels, has_wind, has_hum, has_press, has_uv, has_aqi, has_last;
};

//==================== Weather condition ====================
#define SKY_DAY_CLEAR 0x41b3fd
#define SKY_NIGHT_CLEAR 0x0c1419
#define SKY_RAIN 0x132D3E
#define SKY_THUNDERSTORM 0x132D3E
#define SKY_SNOW 0x487593
#define SKY_FOG 0x8f9091
#define SKY_CLOUDY 0x8f9091
#define LAND_DAY_CLEAR 0x228322
#define LAND_NIGHT_CLEAR 0x103a10
#define LAND_SNOW 0xf0f0f0

//---------- set weather panel background sky and land color by weather code
void setWeatherPanelBgColor(int code, bool isNight) {
  int sky_color = 0;
  int land_color = 0;

  // --- Clear / Sunny ---
  if (code == 1000) {
    if (isNight) {
      sky_color = SKY_NIGHT_CLEAR;
      land_color = LAND_NIGHT_CLEAR;
    } else {
      sky_color = SKY_DAY_CLEAR;
      land_color = LAND_DAY_CLEAR;
    }
  }
  // --- Thunderstorm ---
  if (code == 1087 || code == 1273 || code == 1276 || code == 1279 || code == 1282) {
    sky_color = SKY_THUNDERSTORM;
    if (isNight)
      land_color = LAND_NIGHT_CLEAR;
    else
      land_color = LAND_DAY_CLEAR;
  }
  // --- Rain ---
  if ((code >= 1150 && code <= 1246) || code == 1063 || code == 1171 || code == 1180 || code == 1183 || code == 1186 || code == 1189 || code == 1192 || code == 1195 || code == 1198 || code == 1201) {
    sky_color = SKY_RAIN;
    if (isNight)
      land_color = LAND_NIGHT_CLEAR;
    else
      land_color = LAND_DAY_CLEAR;
  }
  // --- Snow / Sleet / Ice Pellets ---
  if ((code >= 1066 && code <= 1072) || (code >= 1114 && code <= 1237) || (code >= 1249 && code <= 1264)) {
    land_color = LAND_SNOW;
    sky_color = SKY_SNOW;
  }
  // --- Fog / Mist / Freezing Fog ---
  if (code == 1030 || code == 1135 || code == 1147) {
    sky_color = SKY_FOG;
    if (isNight)
      land_color = LAND_NIGHT_CLEAR;
    else
      land_color = LAND_DAY_CLEAR;
  }
  // --- Mostly Cloudy / Partly Cloudy ---
  if (code == 1003 || code == 1006 || code == 1009) {
    sky_color = SKY_CLOUDY;
    if (isNight)
      land_color = LAND_NIGHT_CLEAR;
    else
      land_color = LAND_DAY_CLEAR;
  }
  // set weather background
  lv_obj_set_style_bg_color(ui_Info_Panel_Weather, lv_color_hex(sky_color), LV_PART_MAIN);
  lv_obj_set_style_bg_grad_color(ui_Info_Panel_Weather, lv_color_hex(land_color), LV_PART_MAIN);
}

//----------  get weather icon image from weather code
const lv_img_dsc_t *getWeatherIconImage(int code, bool isNight) {
  // --- Clear / Sunny ---
  if (code == 1000) return isNight ? &ui_img_weather_clearnight_png : &ui_img_weather_sunny_png;

  // --- Thunderstorm (ต้องตรวจสอบก่อน Rain) ---
  // 1087, 1273, 1276 (Patchy light/moderate/heavy rain with thunder)
  if (code == 1087 || (code >= 1273 && code <= 1276)) return &ui_img_weather_thunderstorm_png;

  // --- Snow / Sleet / Ice Pellets / Hail ---
  // โค้ดทั้งหมดที่เกี่ยวข้องกับหิมะ/น้ำแข็ง
  if (code == 1066 || code == 1069 || code == 1072 || // Sleet/Snow
      (code >= 1114 && code <= 1117) || // Blizzard/Snow
      (code >= 1168 && code <= 1171) || // Sleet
      (code >= 1198 && code <= 1201) || // Sleet/Snow showers
      (code >= 1210 && code <= 1225) || // Snow (all types)
      code == 1237 || // Ice pellets
      (code >= 1249 && code <= 1264) || // Light/Moderate/Heavy Sleet/Snow/Hail showers
      code == 1279 || code == 1282) // Snow with Thunder
    return &ui_img_weather_snow_png;

  // --- Rain ---
  // 1063, 1150, 1153, 1180-1195, 1240-1246 (Rain and Drizzle)
  if (code == 1063 || (code >= 1150 && code <= 1153) || (code >= 1180 && code <= 1195) || (code >= 1240 && code <= 1246)) return &ui_img_weather_rain_png;

  // --- Fog / Mist / Freezing Fog ---
  // 1030, 1135, 1147
  if (code == 1030 || code == 1135 || code == 1147) return &ui_img_weather_windy_png; // หรือใช้ &ui_img_weather_fog_png หากมี

  // --- Mostly Cloudy / Partly Cloudy ---
  if (code == 1003 || code == 1006) return isNight ? &ui_img_weather_cloudynight_png : &ui_img_weather_partlycloud_png;

  // --- Overcast (แยกออกมาจาก Mostly/Partly Cloudy) ---
  if (code == 1009) return &ui_img_weather_cloudy_png; // Overcast มักไม่เปลี่ยนตามกลางวัน/กลางคืน

  // Fallback — safe default (ใช้ Overcast)
  return &ui_img_weather_cloudy_png;
}
//----------  get home icon image from weather code
const lv_img_dsc_t *getHomeIconImage(int code, bool isNight, int current_month) {
  // *** หมายเหตุ: ต้องส่งค่า 'current_month' (1-12) เข้ามาในฟังก์ชันด้วย ***

  // 1. --- Snow / Sleet / Hail / Freezing Rain / Ice Pellets / Thunder-Snow ---
  // (โค้ดกลุ่ม Snow/Ice/Hail เหมือนเดิม เพราะสำคัญที่สุด)
  if (code == 1066 || code == 1069 || code == 1072 || (code >= 1114 && code <= 1117) || (code >= 1168 && code <= 1171) || (code >= 1198 && code <= 1201) || (code >= 1210 && code <= 1225) || code == 1237 || (code >= 1249 && code <= 1264) || code == 1279 || code == 1282) {
    return &ui_img_weather_home_snow_png;
  }

  // 2. --- Thunderstorm / Rain / Drizzle ---
  // (โค้ดกลุ่ม Rain/Thunderstorm เหมือนเดิม)
  if (code == 1087 || (code >= 1273 && code <= 1276) || code == 1063 || (code >= 1150 && code <= 1153) || (code >= 1180 && code <= 1195) || (code >= 1240 && code <= 1246)) {
    return &ui_img_weather_home_rain_png;
  }

  // 3. --- Fall / Spring Logic (สำหรับสภาพอากาศที่ไม่รุนแรง) ---
  // เราจะแสดงไอคอน Fall/Spring เฉพาะในกรณีที่สภาพอากาศเป็น Clear/Cloudy/Fog เท่านั้น

  // ตรวจสอบว่าโค้ดที่เหลืออยู่เป็น Clear/Cloudy/Mist/Fog หรือไม่
  // Codes: 1000, 1003, 1006, 1009, 1030, 1135, 1147
  if (code == 1000 || (code >= 1003 && code <= 1009) || code == 1030 || code == 1135 || code == 1147) {

    // ตรวจสอบว่าเป็นฤดูใบไม้ร่วง (Fall) หรือไม่
    if (current_month == 9 || current_month == 10 || current_month == 11) {
      // หากเป็นฤดูใบไม้ร่วง และสภาพอากาศไม่รุนแรง ให้แสดงไอคอน Fall
      return &ui_img_weather_home_fall_png;
    }

    // ตรวจสอบว่าเป็นฤดูใบไม้ผลิ (Spring) หรือไม่ (ตัวอย่าง: เดือน 3, 4, 5)
    // หากคุณมีไอคอน Spring (เช่น ui_img_weather_home_spring_png) ก็สามารถเพิ่มเงื่อนไขตรงนี้ได้
    // if (current_month == 3 || current_month == 4 || current_month == 5) {
    //     return &ui_img_weather_home_spring_png;
    // }
  }

  // 4. --- Clear / Sunny / Cloudy / Mist / Fog (Default) ---
  // หากไม่เข้าเงื่อนไข Fall/Spring หรือไม่รู้จักโค้ด ให้แสดง Sunny เป็นค่าตั้งต้น
  return &ui_img_weather_home_sunny_png;
}
//==================== Pollution ========================
// 1. DATA STRUCTURES & CONSTANTS
const int us_epa_index_colors[6] = {
    0x00E400, // Good
    0xFFD700, // Moderate
    0xFF7E00, // Unhealthy for Sensitive Groups
    0xff0000, // Unhealthy
    0x8F3F97, // Very Unhealthy
    0x7E0023 // Hazardous
};
const char *us_epa_index_names[6] = {"Good", "Moderate", "Unhealthy for Sensitive Groups", "Unhealthy", "Very Unhealthy", "Hazardous"};
const lv_img_dsc_t us_epa_index_icon[6] = { // image 0 - 9
    ui_img_aqi_good_png, ui_img_aqi_moderate_png, ui_img_aqi_sensitive_png, ui_img_aqi_unhealthy_png, ui_img_aqi_very_unhealthy_png, ui_img_aqi_hazardous_png};

struct AQI_Breakpoint {
  int I_Lo; // AQI Low (e.g., 51)
  int I_Hi; // AQI High (e.g., 100)
  float C_Lo; // Concentration Low (e.g., 12.1)
  float C_Hi; // Concentration High (e.g., 35.4)
};
struct AirQualityData {
  float co; // ug/m3
  float no2; // ug/m3
  float o3; // ug/m3
  float so2; // ug/m3
  float pm2_5; // ug/m3
  float pm10; // ug/m3
};

// ข้อมูล Breakpoints ของ US EPA (สำหรับ PM2.5)
const AQI_Breakpoint pm25_breakpoints[] = {{0, 50, 0.0, 12.0}, {51, 100, 12.1, 35.4}, {101, 150, 35.5, 55.4}, {151, 200, 55.5, 150.4}, {201, 300, 150.5, 250.4}, {301, 500, 250.5, 500.4}};
const int NUM_PM25_BP = 6;

// ข้อมูล Breakpoints ของ US EPA (สำหรับ PM10)
const AQI_Breakpoint pm10_breakpoints[] = {{0, 50, 0.0, 54.0}, {51, 100, 55.0, 154.0}, {101, 150, 155.0, 254.0}, {151, 200, 255.0, 354.0}, {201, 300, 355.0, 424.0}, {301, 500, 425.0, 604.0}};
const int NUM_PM10_BP = 6;

// ข้อมูล Breakpoints ของ US EPA (สำหรับ O3 - 8 Hour Average, หน่วย ppm)
const AQI_Breakpoint o3_8hr_breakpoints[] = {
    {0, 50, 0.000, 0.059}, {51, 100, 0.060, 0.075}, {101, 150, 0.076, 0.095}, {151, 200, 0.096, 0.115}, {201, 300, 0.116, 0.374},
    // Note: AQI > 300 ใช้อ้างอิง O3 1-hr แทน
};
const int NUM_O3_8HR_BP = 5;

// ข้อมูล Breakpoints ของ US EPA (สำหรับ CO - 8 Hour Average, หน่วย ppm)
const AQI_Breakpoint co_8hr_breakpoints[] = {{0, 50, 0.0, 4.4}, {51, 100, 4.5, 9.4}, {101, 150, 9.5, 12.4}, {151, 200, 12.5, 15.4}, {201, 300, 15.5, 30.4}, {301, 500, 30.5, 50.4}};
const int NUM_CO_8HR_BP = 6;

// ข้อมูล Breakpoints ของ US EPA (สำหรับ SO2 - 1 Hour Average, หน่วย ppb)
const AQI_Breakpoint so2_1hr_breakpoints[] = {{0, 50, 0, 34}, {51, 100, 35, 144}, {101, 150, 145, 224}, {151, 200, 225, 304}, {201, 300, 305, 604}, {301, 500, 605, 1004}};
const int NUM_SO2_1HR_BP = 6;

// ข้อมูล Breakpoints ของ US EPA (สำหรับ NO2 - 1 Hour Average, หน่วย ppb)
const AQI_Breakpoint no2_1hr_breakpoints[] = {{0, 50, 0, 53}, {51, 100, 54, 100}, {101, 150, 101, 360}, {151, 200, 361, 649}, {201, 300, 650, 1249}, {301, 500, 1250, 2049}};
const int NUM_NO2_1HR_BP = 6;

// 2. CONVERSION FUNCTIONS
float ugm3_to_ppm(float C_ug_m3, float MolecularWeight) {
  return C_ug_m3 * (24.45 / MolecularWeight) / 1000.0;
}

float ugm3_to_ppb(float C_ug_m3, float MolecularWeight) {
  // ppb คือ ppm * 1000
  return ugm3_to_ppm(C_ug_m3, MolecularWeight) * 1000.0;
}
// molegular weight (g/mol) CO: 28.01, NO2: 46.01, O3: 48.00, SO2: 64.06
const float MW_CO = 28.01;
const float MW_NO2 = 46.01;
const float MW_O3 = 48.00;
const float MW_SO2 = 64.06;

//---------------- 3. AQI CALCULATION FUNCTION
int calculate_IAQI(float Cp, const AQI_Breakpoint breakpoints[], int num_breakpoints) {
  // 1. ตรวจสอบค่าที่อยู่นอกช่วง Breakpoints
  if (Cp <= breakpoints[0].C_Lo) {
    return breakpoints[0].I_Lo;
  }
  if (Cp >= breakpoints[num_breakpoints - 1].C_Hi) {
    return breakpoints[num_breakpoints - 1].I_Hi;
  }
  // 2. ค้นหาช่วง Breakpoint
  for (int i = 0; i < num_breakpoints; i++) {
    // ใช้ < C_Hi แทน <= C_Hi เพื่อให้ครอบคลุมช่วงอย่างถูกต้องตามนิยามของ EPA
    if (Cp >= breakpoints[i].C_Lo && Cp < breakpoints[i].C_Hi) {

      // สูตร: Ii = [(IHi - ILo) / (CHi - CLo)] * (Cp - CLo) + ILo
      float I_Hi = (float)breakpoints[i].I_Hi;
      float I_Lo = (float)breakpoints[i].I_Lo;
      float C_Hi = breakpoints[i].C_Hi;
      float C_Lo = breakpoints[i].C_Lo;
      float Ii = ((I_Hi - I_Lo) / (C_Hi - C_Lo)) * (Cp - C_Lo) + I_Lo;
      // ปัดเศษให้เป็นจำนวนเต็มที่ใกล้ที่สุดตามมาตรฐาน EPA
      return (int)round(Ii);
    }
  }
  // กรณีที่ค่าความเข้มข้นเท่ากับค่าสูงสุดของช่วงสุดท้ายพอดี (เช่น PM2.5 = 12.0)
  // เราจะใช้ช่วงนั้นๆ ในการคำนวณ ยกเว้นช่วงสุดท้าย
  if (Cp == breakpoints[num_breakpoints - 1].C_Hi) {
    return breakpoints[num_breakpoints - 1].I_Hi;
  }
  return -1; // ข้อผิดพลาด
}

//---------------- parse AQI data from JSON and calculate US AQI and dominant pollutant
char USAQI[8]; // enough for "500\0"
char dominantPollutant[64]; // "PM2.5 | 123.45 ug/m3"
void parseAQI(float co, float no2, float o3, float so2, float pm2_5, float pm10) {
  // convert to required units
  float C_pm25 = pm2_5;
  float C_pm10 = pm10;
  float C_o3_ppm = ugm3_to_ppm(o3, MW_O3);
  float C_co_ppm = ugm3_to_ppm(co, MW_CO);
  float C_so2_ppb = ugm3_to_ppb(so2, MW_SO2);
  float C_no2_ppb = ugm3_to_ppb(no2, MW_NO2);

  // computation bucket
  typedef struct {
    const char *name;
    float concentration;
    int aqi;
  } PollutantResult;

  PollutantResult results[6];

  results[0] = {"PM2.5", C_pm25, calculate_IAQI(C_pm25, pm25_breakpoints, NUM_PM25_BP)};
  results[1] = {"PM10", C_pm10, calculate_IAQI(C_pm10, pm10_breakpoints, NUM_PM10_BP)};
  results[2] = {"O3", C_o3_ppm, calculate_IAQI(C_o3_ppm, o3_8hr_breakpoints, NUM_O3_8HR_BP)};
  results[3] = {"CO", C_co_ppm, calculate_IAQI(C_co_ppm, co_8hr_breakpoints, NUM_CO_8HR_BP)};
  results[4] = {"SO2", C_so2_ppb, calculate_IAQI(C_so2_ppb, so2_1hr_breakpoints, NUM_SO2_1HR_BP)};
  results[5] = {"NO2", C_no2_ppb, calculate_IAQI(C_no2_ppb, no2_1hr_breakpoints, NUM_NO2_1HR_BP)};

  // find dominant pollutant
  int max_aqi = -1;
  const char *dominant_name = "N/A";
  float dominant_conc = 0.0;

  for (int i = 0; i < 6; i++) {
    if (results[i].aqi > max_aqi) {
      max_aqi = results[i].aqi;
      dominant_name = results[i].name;
      dominant_conc = results[i].concentration;
    }
  }

  // ---- format USAQI text ----
  snprintf(USAQI, sizeof(USAQI), "%d", max_aqi);

  // ---- select unit ----
  const char *unit;

  if (strcmp(dominant_name, "PM2.5") == 0 || strcmp(dominant_name, "PM10") == 0)
    unit = " ug/m3";
  else if (strcmp(dominant_name, "CO") == 0 || strcmp(dominant_name, "O3") == 0)
    unit = " ppm";
  else
    unit = " ppb";

  // ---- final dominant pollutant string ----
  snprintf(dominantPollutant, sizeof(dominantPollutant), "%s | %.2f%s", dominant_name, dominant_conc, unit);

  log_d("US AQI Overall: %s", USAQI);
  log_d("Dominant Pollutant: %s", dominantPollutant);
}

// Grey used for any field we could not fill.
#define WEATHER_GREY_MARK "#8a8a8a"
static const uint32_t WEATHER_GREY_HEX = 0x8a8a8a;

static uint8_t epa_index_from_us_aqi(int aqi) {
  if (aqi <= 50) return 1;
  if (aqi <= 100) return 2;
  if (aqi <= 150) return 3;
  if (aqi <= 200) return 4;
  if (aqi <= 300) return 5;
  return 6;
}

// Placeholder values are grey (#8a8a8a) via label recolor; real values keep the
// label's own colour.
static void set_field(lv_obj_t *lbl, bool has, const char *text) {
  if (!lbl) return;
  lv_label_set_recolor(lbl, true);
  if (has) {
    lv_label_set_text(lbl, text);
  } else {
    char buf[128];
    snprintf(buf, sizeof(buf), WEATHER_GREY_MARK " %s#", text);
    lv_label_set_text(lbl, buf);
  }
}

// Skip to the first numeric character so "\u21977km/h" or "+29\u00b0C" parse.
static float num_from(const char *s) {
  if (!s) return 0.0f;
  while (*s && !((*s >= '0' && *s <= '9') || *s == '-' || *s == '+')) s++;
  return atof(s);
}

static uint16_t code_from_condition(const char *c) {
  if (!c) return 1000;
  if (strcasestr(c, "thunder")) return 1087;
  if (strcasestr(c, "snow")) return 1117;
  if (strcasestr(c, "rain") || strcasestr(c, "drizzle")) return 1063;
  if (strcasestr(c, "fog") || strcasestr(c, "mist")) return 1030;
  if (strcasestr(c, "cloud") || strcasestr(c, "overcast")) return 1006;
  return 1000;
}

// An unresolved location must be visible on the panel, never silently replaced
// by a hardcoded coordinate.
static void weather_panel_set_error(const char *why) {
  log_e("[WEATHER] %s", why);
  if (!lvgl_port_lock(1000)) return;
  set_field(ui_Info_Label_Temp, false, "--");
  set_field(ui_Info_Label_Detail, false, why);
  set_field(ui_Info_Label_LastUpdated, false, "Last Updated: --");
  set_field(ui_Info_Label_AQIlocation, false, "--");
  set_field(ui_Info_Label_AQIvalue, false, "--");
  set_field(ui_Info_Label_AQIrate, false, "--");
  set_field(ui_Info_Label_AQIdominant, false, "--");
  if (ui_Info_Panel_AQI) {
    lv_obj_set_style_bg_color(ui_Info_Panel_AQI, lv_color_hex(WEATHER_GREY_HEX), LV_PART_MAIN);
  }
  // The wallpaper and the sky/home icons belong to the last good reading; a
  // grey panel with a green gradient still looks like fresh data.
  if (ui_Info_Panel_Weather) {
    lv_obj_set_style_bg_color(ui_Info_Panel_Weather, lv_color_hex(0x2f2f2f), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(ui_Info_Panel_Weather, lv_color_hex(0x1c1c1c), LV_PART_MAIN);
  }
  if (ui_Info_Image_WeatherIcon) lv_obj_add_flag(ui_Info_Image_WeatherIcon, LV_OBJ_FLAG_HIDDEN);
  if (ui_Info_Image_Home) lv_obj_add_flag(ui_Info_Image_Home, LV_OBJ_FLAG_HIDDEN);
  lvgl_port_unlock();
}

//=============   update state, US AQI, dominant pollutant icon and text ===========================
void updateWeatherPanelTask(void *parameter) {
  Serial.printf("[WEATHER DEBUG] Task started, provider=%s geo_enabled=%d\n",
                s_weather_provider, s_geo_enabled ? 1 : 0);

  // The radio may be parked by the breathing power tier, or still
  // re-associating after a wake. Wait for the link instead of failing the
  // very first GET (the previous behaviour: one attempt, one failure).
  // A parked radio needs an explicit wake, and wifi_connect_task can spend up
  // to its own timeout per saved network, so keep nudging it for a full minute
  // instead of one 30 s burst.
  if (WiFi.getMode() == WIFI_OFF) {
    WiFi.mode(WIFI_STA);
  }
  const uint32_t link_start = millis();
  bool announced = false;
  while (WiFi.status() != WL_CONNECTED && (millis() - link_start) < 60000UL) {
    if (!announced) {
      Serial.println("[WEATHER] Wi-Fi not connected - waking the link (up to 60 s)");
      announced = true;
    }
    wifi_need_connect = true;
    wifiConnect();   // no-op while a connect task is already running
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("[WEATHER] no link after %lu ms\n", (unsigned long)(millis() - link_start));
    weather_panel_set_error("No Wi-Fi link");
    weatherTask = NULL;
    vTaskDelete(NULL);
    return;
  }
  Serial.printf("[WEATHER] link up after %lu ms\n", (unsigned long)(millis() - link_start));

  // Initialize provider settings from secrets (baked defaults or /secrets.ini overrides)
  weather_init_providers();
  Serial.printf("[WEATHER DEBUG] After init: provider=%s geo_enabled=%d geo_url=%s\n",
                s_weather_provider, s_geo_enabled ? 1 : 0, s_geo_url);

#define MAX_URL_LENGTH 512
#define JSON_BUF_SIZE 2048
  static char reqURL[MAX_URL_LENGTH];

  // Resolve IP geolocation when enabled and using auto:ip, so weather provider gets
  // accurate lat/long instead of relying on its own (often poor) IP lookup.
  char effective_query[64];
  bool geo_resolved = false;
  if (s_geo_enabled && strcmp(query_parameter, "auto:ip") == 0) {
    if (!s_geolocation_resolved) {
      bool geo_ok = false;
      for (int attempt = 1; attempt <= 2 && !geo_ok; attempt++) {
        geo_ok = resolveIPGeolocation(s_resolved_latlon, sizeof(s_resolved_latlon));
        if (!geo_ok) {
          Serial.printf("[WEATHER] IP geolocation attempt %d/2 failed (%s)\n", attempt, s_geo_provider);
          vTaskDelay(pdMS_TO_TICKS(500));
        }
      }
      if (geo_ok) {
        s_geolocation_resolved = true;
        geo_resolved = true;
        log_i("Geolocation resolved (%s), will refresh weather on next cycle", s_geo_provider);
      } else {
        log_w("Geolocation unresolved after 2 attempts (%s)", s_geo_provider);
        snprintf(effective_query, sizeof(effective_query), "%s", query_parameter);
      }
    }
    if (s_geolocation_resolved) {
      snprintf(effective_query, sizeof(effective_query), "%s", s_resolved_latlon);
      geo_resolved = true;
    }
  } else {
    snprintf(effective_query, sizeof(effective_query), "%s", query_parameter);
  }

  // Parse "lat,lon" from effective_query for provider URLs
  float weather_lat = 0.0f, weather_lon = 0.0f;
  int parsed = sscanf(effective_query, "%f,%f", &weather_lat, &weather_lon);
  Serial.printf("[WEATHER DEBUG] effective_query='%s' parsed=%d lat=%.4f lon=%.4f provider=%s geo_enabled=%d\n",
        effective_query, parsed, weather_lat, weather_lon, s_weather_provider, s_geo_enabled ? 1 : 0);

  // No hardcoded fallback. Providers that take a place query (weatherapi.com)
  // can resolve "auto:ip" themselves; met.no/open-meteo need real coordinates,
  // so an unresolved location aborts the fetch and says so on the panel.
  const bool provider_needs_latlon =
      (strcasecmp(s_weather_provider, "met.no") == 0) ||
      (strcasecmp(s_weather_provider, "open-meteo") == 0);
  if (parsed < 2 || (weather_lat == 0.0f && weather_lon == 0.0f)) {
    if (provider_needs_latlon) {
      Serial.printf("[WEATHER] aborting: no coordinates for %s\n", s_weather_provider);
      weather_panel_set_error("Location unresolved");
      weatherTask = NULL;
      vTaskDelete(NULL);
      return;
    }
    Serial.printf("[WEATHER] no coordinates - letting %s resolve '%s'\n",
                  s_weather_provider, effective_query);
  }

  // met.no's compact product is ~39 KB; fetchUrlData() stops at the 2 KB
  // buffer, so it can never parse. Refuse loudly instead of burning a request
  // and reporting a generic parse failure.
  if (strcasecmp(s_weather_provider, "met.no") == 0) {
    Serial.println("[WEATHER] met.no needs a ~40 KB response; use open-meteo "
                   "(default) or the wttr.in fallback");
    weather_panel_set_error("met.no unsupported");
    weatherTask = NULL;
    vTaskDelete(NULL);
    return;
  }

  // Build provider-specific request URL
  bool use_ssl = false;
  if (strcasecmp(s_weather_provider, "met.no") == 0) {
    snprintf(reqURL, MAX_URL_LENGTH,
             "https://api.met.no/weatherapi/locationforecast/2.0/compact?lat=%.4f&lon=%.4f",
             weather_lat, weather_lon);
    use_ssl = true;
  } else if (strcasecmp(s_weather_provider, "open-meteo") == 0) {
    snprintf(reqURL, MAX_URL_LENGTH,
             "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,relative_humidity_2m,apparent_temperature,is_day,"
             "precipitation,weather_code,cloud_cover,pressure_msl,wind_speed_10m,"
             "wind_direction_10m,uv_index&timezone=auto",
             weather_lat, weather_lon);
    use_ssl = true;
  } else {
    // Default: weatherapi.com
    snprintf(reqURL, MAX_URL_LENGTH, s_weather_url, s_weather_api_key, effective_query);
  }

  Serial.printf("[WEATHER DEBUG] Fetching URL: %s ssl=%d provider=%s\n",
                reqURL, use_ssl ? 1 : 0, s_weather_provider);

  static char jsonBuf[JSON_BUF_SIZE];
  static JsonDocument doc;
  doc.clear();

  // Two attempts at the selected provider; if it stays down, fall back to
  // wttr.in's compact text form (~60 B, fits the buffer) - met.no's 39 KB
  // compact JSON cannot be fetched through the 2 KB fetchUrlData buffer.
  bool got = false;
  for (int attempt = 1; attempt <= 2 && !got; attempt++) {
    got = fetchUrlData(reqURL, use_ssl, jsonBuf, JSON_BUF_SIZE);
    if (!got) {
      Serial.printf("[WEATHER] %s attempt %d/2 failed\n", s_weather_provider, attempt);
      vTaskDelay(pdMS_TO_TICKS(1500));
    }
  }

  bool used_backup = false;
  if (!got && strcasecmp(s_weather_provider, "open-meteo") == 0) {
    char wurl[160];
    snprintf(wurl, sizeof(wurl),
             "https://wttr.in/%.4f,%.4f?format=%%t|%%f|%%h|%%P|%%w|%%C",
             weather_lat, weather_lon);
    Serial.printf("[WEATHER] open-meteo down, trying backup: %s\n", wurl);
    got = fetchUrlData(wurl, true, jsonBuf, JSON_BUF_SIZE);
    used_backup = got;
  }

  if (!got) {
    Serial.printf("[WEATHER] every provider failed (%s)\n", s_weather_provider);
    weather_panel_set_error("No weather data");
    weatherTask = NULL;
    vTaskDelete(NULL);
    return;
  }
  Serial.printf("[WEATHER] fetch OK (backup=%d), len=%d\n", used_backup ? 1 : 0, strlen(jsonBuf));

  DeserializationError error;
  if (!used_backup) {
    sanitizeJson(jsonBuf);
    error = deserializeJson(doc, jsonBuf, strlen(jsonBuf));
    if (error) {
      Serial.printf("[WEATHER] JSON parse failed: %s\n", error.c_str());
      weather_panel_set_error("Bad weather data");
      weatherTask = NULL;
      vTaskDelete(NULL);
      return;
    }
  }

  Weather_JSON data;
  memset(&data, 0, sizeof(data));
  data.usepa_index = 1; // default "Good" when AQI not available from provider
  data.name = us_epa_index_names[0];

  // Provider-specific parsing
  Serial.printf("[WEATHER DEBUG] Provider branch: %s\n", s_weather_provider);
  if (strcasecmp(s_weather_provider, "met.no") == 0) {
    // met.no: properties.timeseries[0].data.instant.details.{...}
    JsonArray timeseries = doc["properties"]["timeseries"].as<JsonArray>();
    if (!timeseries.isNull() && timeseries.size() > 0) {
      JsonObject instant = timeseries[0]["data"]["instant"]["details"].as<JsonObject>();
      data.temp_c = instant["air_temperature"] | 0.0f;
      data.temp_f = data.temp_c * 9.0f / 5.0f + 32.0f;
      data.humidity = instant["relative_humidity"] | 0.0f;
      data.pressure_mb = instant["air_pressure_at_sea_level"] | 0.0f;
      data.pressure_in = data.pressure_mb * 0.02953f;
      float wind_ms = instant["wind_speed"] | 0.0f;
      data.wind_kph = wind_ms * 3.6f;
      data.wind_mph = wind_ms * 2.237f;
      data.wind_degree = instant["wind_from_direction"] | 0.0f;
      data.cloud = instant["cloud_area_fraction"] | 0.0f;
      data.precip_mm = 0.0f;
      data.precip_in = 0.0f;
      data.feelslike_c = data.temp_c;
      data.feelslike_f = data.temp_f;
      data.uv = 0.0f;
      const char *symbol = timeseries[0]["data"]["instant"]["details"]["symbol_code"] | "";
      // symbol_code is actually in next_1_hours.summary, not instant.details
      // Try next_1_hours for symbol_code
      JsonObject next1 = timeseries[0]["next_1_hours"]["summary"].as<JsonObject>();
      symbol = next1["symbol_code"] | "";
      data.code = metno_symbol_to_code(symbol);
      data.is_day = (strstr(symbol, "_day") != NULL) ? 1 : 0;
      snprintf(data.state, sizeof(data.state), "%.4f,%.4f", weather_lat, weather_lon);
      strncpy(data.last_updated, timeseries[0]["time"] | "", sizeof(data.last_updated));
      strncpy(data.wind_dir, "", sizeof(data.wind_dir));
      data.co = 0; data.no2 = 0; data.o3 = 0; data.so2 = 0; data.pm2_5 = 0; data.pm10 = 0;
      data.cloud = instant["cloud_area_fraction"] | 0.0f;
    }
  } else if (used_backup) {
    // wttr.in compact text: +29\u00b0C|+31\u00b0C|62%|1012hPa|\u21977km/h|Clear
    char t[20] = {0}, f[20] = {0}, h[20] = {0}, p[20] = {0}, w[28] = {0}, c[40] = {0};
    int n = sscanf(jsonBuf, "%19[^|]|%19[^|]|%19[^|]|%19[^|]|%27[^|]|%39[^\r\n]",
                   t, f, h, p, w, c);
    Serial.printf("[WEATHER] backup fields parsed=%d\n", n);
    if (n >= 1) { data.temp_c = num_from(t); data.temp_f = data.temp_c * 9.0f / 5.0f + 32.0f; data.has_temp = true; }
    if (n >= 2) { data.feelslike_c = num_from(f); data.feelslike_f = data.feelslike_c * 9.0f / 5.0f + 32.0f; data.has_feels = true; }
    if (n >= 3) { data.humidity = num_from(h); data.has_hum = true; }
    if (n >= 4) { data.pressure_mb = num_from(p); data.pressure_in = data.pressure_mb * 0.02953f; data.has_press = true; }
    if (n >= 5) { data.wind_kph = num_from(w); data.wind_mph = data.wind_kph * 0.621371f; data.has_wind = true; }
    data.code = code_from_condition(c);
    data.is_day = 1;
    data.has_uv = false;      // wttr.in compact form carries no UV
    data.has_aqi = false;     // nor air quality - those stay grey
    snprintf(data.state, sizeof(data.state), "%.4f,%.4f", weather_lat, weather_lon);
    strncpy(data.last_updated, "", sizeof(data.last_updated));
    data.has_last = false;
    strncpy(data.wind_dir, "", sizeof(data.wind_dir));
  } else if (strcasecmp(s_weather_provider, "open-meteo") == 0) {
    // open-meteo: current.{temperature_2m,relative_humidity_2m,weather_code,...}
    JsonObject current = doc["current"].as<JsonObject>();
    data.temp_c = current["temperature_2m"] | 0.0f;
    data.temp_f = data.temp_c * 9.0f / 5.0f + 32.0f;
    data.humidity = current["relative_humidity_2m"] | 0.0f;
    data.pressure_mb = current["pressure_msl"] | 0.0f;
    data.pressure_in = data.pressure_mb * 0.02953f;
    data.wind_kph = current["wind_speed_10m"] | 0.0f;
    data.wind_mph = data.wind_kph * 0.621371f;
    data.wind_degree = current["wind_direction_10m"] | 0.0f;
    data.cloud = current["cloud_cover"] | 0.0f;
    data.precip_mm = current["precipitation"] | 0.0f;
    data.precip_in = data.precip_mm / 25.4f;
    data.feelslike_c = current["apparent_temperature"] | data.temp_c;
    data.feelslike_f = data.feelslike_c * 9.0f / 5.0f + 32.0f;
    data.uv = current["uv_index"] | 0.0f;
    data.code = current["weather_code"] | 1000;
    data.is_day = current["is_day"] | 1;
    snprintf(data.state, sizeof(data.state), "%.4f,%.4f", weather_lat, weather_lon);
    strncpy(data.last_updated, current["time"] | "", sizeof(data.last_updated));
    strncpy(data.wind_dir, "", sizeof(data.wind_dir));
    data.co = 0; data.no2 = 0; data.o3 = 0; data.so2 = 0; data.pm2_5 = 0; data.pm10 = 0;

    data.has_temp  = current.containsKey("temperature_2m");
    data.has_feels = current.containsKey("apparent_temperature");
    data.has_wind  = current.containsKey("wind_speed_10m");
    data.has_hum   = current.containsKey("relative_humidity_2m");
    data.has_press = current.containsKey("pressure_msl");
    data.has_uv    = current.containsKey("uv_index");
    data.has_last  = current.containsKey("time");
  } else {
    // weatherapi.com (original format)
    strncpy(data.last_updated, doc["current"]["last_updated"] | "", sizeof(data.last_updated));
    snprintf(data.state, sizeof(data.state), "%s, %s", doc["location"]["name"] | "", doc["location"]["region"] | "");

    // AQI
    data.usepa_index = doc["current"]["air_quality"]["us-epa-index"].as<uint8_t>();
    if (data.usepa_index == 0) data.usepa_index = 1;
    data.name = us_epa_index_names[data.usepa_index - 1];
      data.co = doc["current"]["air_quality"]["co"].as<float>();
      data.no2 = doc["current"]["air_quality"]["no2"].as<float>();
      data.o3 = doc["current"]["air_quality"]["o3"].as<float>();
      data.so2 = doc["current"]["air_quality"]["so2"].as<float>();
      data.pm2_5 = doc["current"]["air_quality"]["pm2_5"].as<float>();
      data.pm10 = doc["current"]["air_quality"]["pm10"].as<float>();
      // weather condition
      data.temp_c = doc["current"]["temp_c"].as<float>();
      data.temp_f = doc["current"]["temp_f"].as<float>();
      data.wind_kph = doc["current"]["wind_kph"].as<float>();
      data.wind_mph = doc["current"]["wind_mph"].as<float>();
      data.wind_degree = doc["current"]["wind_degree"].as<float>();

      strncpy(data.wind_dir, doc["current"]["wind_dir"] | "", sizeof(data.wind_dir));
      data.pressure_mb = doc["current"]["pressure_mb"].as<float>();
      data.pressure_in = doc["current"]["pressure_in"].as<float>();
      data.precip_mm = doc["current"]["precip_mm"].as<float>();
      data.precip_in = doc["current"]["precip_in"].as<float>();
      data.humidity = doc["current"]["humidity"].as<float>();
      data.cloud = doc["current"]["cloud"].as<float>();
      data.feelslike_c = doc["current"]["feelslike_c"].as<float>();
      data.feelslike_f = doc["current"]["feelslike_f"].as<float>();
      data.uv = doc["current"]["uv"].as<float>();
      // code
      data.code = doc["current"]["condition"]["code"].as<uint16_t>();
      data.is_day = doc["current"]["is_day"].as<uint8_t>();
    }

    Serial.printf("[WEATHER] parsed: code=%d is_day=%d temp=%.1f humidity=%.0f pressure=%.0f uv=%.1f\n",
          data.code, data.is_day, data.temp_c, data.humidity, data.pressure_mb, data.uv);

    // Air quality is a separate open-meteo endpoint (same provider, no key,
    // ~600 B). Without it the AQI widget has nothing real to show.
    static uint32_t s_aq_ms = 0;
    static float s_aq_pm25 = 0, s_aq_pm10 = 0, s_aq_co = 0, s_aq_no2 = 0, s_aq_so2 = 0, s_aq_o3 = 0;
    static int   s_aq_usaqi = -1;
    const bool aq_fresh = s_aq_usaqi >= 0 && (millis() - s_aq_ms) < 60UL * 60UL * 1000UL;
    if (!used_backup && strcasecmp(s_weather_provider, "open-meteo") == 0 && aq_fresh) {
      data.pm2_5 = s_aq_pm25; data.pm10 = s_aq_pm10; data.co = s_aq_co;
      data.no2 = s_aq_no2; data.so2 = s_aq_so2; data.o3 = s_aq_o3;
      parseAQI(data.co, data.no2, data.o3, data.so2, data.pm2_5, data.pm10);
      snprintf(USAQI, sizeof(USAQI), "%d", s_aq_usaqi);
      data.usepa_index = epa_index_from_us_aqi(s_aq_usaqi);
      data.name = us_epa_index_names[data.usepa_index - 1];
      data.has_aqi = true;
      Serial.printf("[WEATHER] air quality from cache: us_aqi=%d\n", s_aq_usaqi);
    } else if (!used_backup && strcasecmp(s_weather_provider, "open-meteo") == 0) {
      static char aqBuf[1024];
      static JsonDocument aqDoc;
      char aqURL[256];
      snprintf(aqURL, sizeof(aqURL),
               "https://air-quality-api.open-meteo.com/v1/air-quality?latitude=%.4f"
               "&longitude=%.4f&current=pm10,pm2_5,carbon_monoxide,nitrogen_dioxide,"
               "sulphur_dioxide,ozone,us_aqi&timezone=auto",
               weather_lat, weather_lon);
      bool aq_ok = false;
      for (int attempt = 1; attempt <= 2 && !aq_ok; attempt++) {
        aq_ok = fetchUrlData(aqURL, true, aqBuf, sizeof(aqBuf));
        if (!aq_ok) {
          Serial.printf("[WEATHER] air-quality attempt %d/2 failed\n", attempt);
          vTaskDelay(pdMS_TO_TICKS(1000));
        }
      }
      if (aq_ok) {
        aqDoc.clear();
        sanitizeJson(aqBuf);   // open-meteo replies chunked; trim to the JSON body
        if (deserializeJson(aqDoc, aqBuf, strlen(aqBuf)) == DeserializationError::Ok) {
          JsonObject c = aqDoc["current"].as<JsonObject>();
          data.pm2_5 = c["pm2_5"] | 0.0f;
          data.pm10 = c["pm10"] | 0.0f;
          data.co = c["carbon_monoxide"] | 0.0f;
          data.no2 = c["nitrogen_dioxide"] | 0.0f;
          data.so2 = c["sulphur_dioxide"] | 0.0f;
          data.o3 = c["ozone"] | 0.0f;
          int usaqi = c["us_aqi"] | -1;
          if (usaqi >= 0) {
            parseAQI(data.co, data.no2, data.o3, data.so2, data.pm2_5, data.pm10);
            snprintf(USAQI, sizeof(USAQI), "%d", usaqi);   // provider value wins
            data.usepa_index = epa_index_from_us_aqi(usaqi);
            data.name = us_epa_index_names[data.usepa_index - 1];
            data.has_aqi = true;
            s_aq_ms = millis(); s_aq_usaqi = usaqi;
            s_aq_pm25 = data.pm2_5; s_aq_pm10 = data.pm10; s_aq_co = data.co;
            s_aq_no2 = data.no2; s_aq_so2 = data.so2; s_aq_o3 = data.o3;
            Serial.printf("[WEATHER] air quality: us_aqi=%d category=%s (cached 60 min)\n",
                          usaqi, data.name);
          } else {
            Serial.println("[WEATHER] air-quality reply has no us_aqi");
          }
        } else {
          Serial.println("[WEATHER] air-quality JSON parse failed");
        }
      }
      if (!data.has_aqi) {
        Serial.println("[WEATHER] no air quality - AQI block stays grey");
      }
    }

    // 3. AQI is computed when the air-quality reply arrives (above); running it
    // on the weather payload's zeroed pollutants is what produced "0001".

    // 4. update weather panel
    bool isNight = (data.is_day == 0);
    const lv_img_dsc_t *iconImg = getWeatherIconImage(data.code, isNight);
    const lv_img_dsc_t *homeImg = getHomeIconImage(data.code, isNight, now.month);

    char temp[32];
    if (data.has_temp) {
      snprintf(temp, sizeof(temp), temp_unit == 0 ? "%.1f°c" : "%.1f°F",
               temp_unit == 0 ? data.temp_c : data.temp_f);
    } else {
      snprintf(temp, sizeof(temp), "--");
    }

    // Each row is built separately so a single missing field is greyed without
    // affecting the rows that did arrive.
    char l_feel[64], l_wind[80], l_hum[48], l_press[48], l_uv[48];
    if (data.has_feels) {
      snprintf(l_feel, sizeof(l_feel), "Feel like : %.1f°%s",
               temp_unit == 0 ? data.feelslike_c : data.feelslike_f, temp_unit == 0 ? "C" : "F");
    } else {
      snprintf(l_feel, sizeof(l_feel), "Feel like : " WEATHER_GREY_MARK " --#");
    }
    if (data.has_wind) {
      if (data.wind_dir[0])
        snprintf(l_wind, sizeof(l_wind), "Wind     : %.0f km/h %s", data.wind_kph, data.wind_dir);
      else
        snprintf(l_wind, sizeof(l_wind), "Wind     : %.0f km/h", data.wind_kph);
    } else {
      snprintf(l_wind, sizeof(l_wind), "Wind     : " WEATHER_GREY_MARK " --#");
    }
    if (data.has_hum) {
      snprintf(l_hum, sizeof(l_hum), "Humidity : %.0f%%", data.humidity);
    } else {
      snprintf(l_hum, sizeof(l_hum), "Humidity : " WEATHER_GREY_MARK " --#");
    }
    if (data.has_press) {
      snprintf(l_press, sizeof(l_press), "Pressure : %.2f %s",
               temp_unit == 0 ? data.pressure_mb : data.pressure_in, temp_unit == 0 ? "mb" : "in");
    } else {
      snprintf(l_press, sizeof(l_press), "Pressure : " WEATHER_GREY_MARK " --#");
    }
    if (data.has_uv) {
      snprintf(l_uv, sizeof(l_uv), "UV Index : %.0f", data.uv);
    } else {
      snprintf(l_uv, sizeof(l_uv), "UV Index : " WEATHER_GREY_MARK " --#");
    }

    char details[320];
    snprintf(details, sizeof(details), "%s\n%s\n%s\n%s\n%s",
             l_feel, l_wind, l_hum, l_press, l_uv);

    char lastupdated[64];
    if (data.has_last && data.last_updated[0]) {
      snprintf(lastupdated, sizeof(lastupdated), "Last Updated: %s", data.last_updated);
    } else {
      snprintf(lastupdated, sizeof(lastupdated), "Last Updated: --");
    }

    if (lvgl_port_lock(1000)) {
      // 4.1 AQI widget: real data colours it, missing data greys it
      if (data.has_aqi) {
        lv_img_set_src(ui_Info_Image_AQIimage, &us_epa_index_icon[data.usepa_index - 1]);
        lv_obj_set_style_bg_color(ui_Info_Panel_AQI,
                                  lv_color_hex(us_epa_index_colors[data.usepa_index - 1]),
                                  LV_PART_MAIN);
      } else {
        lv_obj_set_style_bg_color(ui_Info_Panel_AQI, lv_color_hex(WEATHER_GREY_HEX), LV_PART_MAIN);
      }
      set_field(ui_Info_Label_AQIlocation, data.has_aqi, data.state);
      set_field(ui_Info_Label_AQIvalue, data.has_aqi, USAQI);
      set_field(ui_Info_Label_AQIrate, data.has_aqi, data.name);
      set_field(ui_Info_Label_AQIdominant, data.has_aqi, dominantPollutant);
      set_field(ui_Info_Label_LastUpdated, data.has_last && data.last_updated[0], lastupdated);

      // 4.2 weather condition widget
      set_field(ui_Info_Label_Temp, data.has_temp, temp);
      if (ui_Info_Image_WeatherIcon) {
        lv_obj_clear_flag(ui_Info_Image_WeatherIcon, LV_OBJ_FLAG_HIDDEN);
        lv_img_set_src(ui_Info_Image_WeatherIcon, iconImg);
      }
      if (ui_Info_Image_Home) {
        lv_obj_clear_flag(ui_Info_Image_Home, LV_OBJ_FLAG_HIDDEN);
        lv_img_set_src(ui_Info_Image_Home, homeImg);
      }
      if (ui_Info_Label_Detail) {
        lv_label_set_recolor(ui_Info_Label_Detail, true);   // per-row grey marks
        lv_label_set_text(ui_Info_Label_Detail, details);
      }
      setWeatherPanelBgColor(data.code, isNight);
      lvgl_port_unlock();
    }
    // Fresh data reached the panel: the beacon loop uses this to tell a real
    // refresh from a fetch that failed and left the last reading standing.
    s_weather_last_ok_ms = millis();
  UBaseType_t hwm = uxTaskGetStackHighWaterMark(NULL);
  log_d("{ Task stack remaining MIN: %u bytes }", hwm);

  weatherTask = NULL;
  vTaskDelete(NULL);
}

// True when the panel was filled from a real fetch within max_age_ms. A failed
// fetch leaves the previous reading on screen, so "the labels are not empty" is
// not evidence of success - only this timestamp is.
bool weather_update_running(void) {
  return weatherTask != NULL;
}

bool weather_panel_fresh(uint32_t max_age_ms) {
  uint32_t t = s_weather_last_ok_ms;
  if (t == 0) return false;
  return (millis() - t) < max_age_ms;
}

// update weather panel function
void updateWeatherPanel() {
  if (weatherTask == NULL) xTaskCreatePinnedToCore(updateWeatherPanelTask, "To update weather panel", 6 * 1024, NULL, 3, &weatherTask, 1);
}

//=========================== custom animation task ===========================

// Dog and Cat walking animation
static ui_anim_user_data_t cat_sprite_ud;
static ui_anim_user_data_t cat_move_ud;
static ui_anim_user_data_t dog_sprite_ud;
static ui_anim_user_data_t dog_move_ud;

int last_x_cat = 221; // first cat pos in ui_Screen_Info.c
int last_x_dog = 179; // first dog pos in ui_Screen_Info.c
int target_x_cat = 0;
int target_x_dog = 0;
int travel_time = 0;

#define MIN_WALK_POS 150
#define MAX_WALK_POS 350
#define frame_speed 400

static const lv_img_dsc_t *ui_imgset_cat_left_const[] = {&ui_img_custom_cat_left1_png, &ui_img_custom_cat_left2_png};
static const lv_img_dsc_t *ui_imgset_cat_right_const[] = {&ui_img_custom_cat_right1_png, &ui_img_custom_cat_right2_png};
static const lv_img_dsc_t *ui_imgset_dog_left_const[] = {&ui_img_custom_dog_left1_png, &ui_img_custom_dog_left2_png};
static const lv_img_dsc_t *ui_imgset_dog_right_const[] = {&ui_img_custom_dog_right1_png, &ui_img_custom_dog_right2_png};

// Persistent LVGL animations (do NOT put on stack)
static lv_anim_t cat_sprite_anim;
static lv_anim_t cat_move_anim;
static lv_anim_t dog_sprite_anim;
static lv_anim_t dog_move_anim;

// Stop walking sprite animation when movement ends
static void walk_move_ready_cb(lv_anim_t *a) {
  ui_anim_user_data_t *move_ud = (ui_anim_user_data_t *)a->user_data;
  lv_obj_t *obj = move_ud->target;
  lv_anim_del(obj, NULL); // stop all animations on this obj

  ui_anim_user_data_t *sprite_ud;
  if (obj == ui_Info_Image_cat)
    sprite_ud = &cat_sprite_ud;
  else
    sprite_ud = &dog_sprite_ud;

  // Freeze sprite animation
  sprite_ud->imgset_size = 1;
  lv_img_set_src(obj, sprite_ud->imgset[0]);
}

void walk_animation(lv_obj_t *obj, int beginX, int endX, lv_img_dsc_t **imgset, uint8_t imgset_size, uint8_t frameBegin, uint8_t frameEnd, uint16_t time, uint16_t playbackDelay, uint16_t playbackTime) {
  lv_anim_del(obj, NULL); // stop previous animations

  ui_anim_user_data_t *sprite_ud;
  ui_anim_user_data_t *move_ud;
  lv_anim_t *sprite_anim;
  lv_anim_t *move_anim;

  if (obj == ui_Info_Image_cat) {
    sprite_ud = &cat_sprite_ud;
    move_ud = &cat_move_ud;
    sprite_anim = &cat_sprite_anim;
    move_anim = &cat_move_anim;
  } else {
    sprite_ud = &dog_sprite_ud;
    move_ud = &dog_move_ud;
    sprite_anim = &dog_sprite_anim;
    move_anim = &dog_move_anim;
  }

  // ---------- SPRITE ----------
  sprite_ud->target = obj;
  sprite_ud->imgset = imgset;
  sprite_ud->imgset_size = imgset_size;
  sprite_ud->val = -1;

  lv_anim_init(sprite_anim);
  lv_anim_set_var(sprite_anim, obj);
  lv_anim_set_user_data(sprite_anim, sprite_ud);
  lv_anim_set_time(sprite_anim, frame_speed);
  lv_anim_set_values(sprite_anim, frameBegin, frameEnd);
  lv_anim_set_custom_exec_cb(sprite_anim, _ui_anim_callback_set_image_frame);
  lv_anim_set_path_cb(sprite_anim, lv_anim_path_linear);
  // lv_anim_set_repeat_count(sprite_anim, LV_ANIM_REPEAT_INFINITE);
  lv_anim_set_repeat_count(sprite_anim, time / frame_speed);
  lv_anim_start(sprite_anim);

  // ---------- MOVE ----------
  move_ud->target = obj;
  move_ud->val = -1;

  lv_anim_init(move_anim);
  lv_anim_set_var(move_anim, obj);
  lv_anim_set_user_data(move_anim, move_ud);
  lv_anim_set_time(move_anim, time);
  lv_anim_set_values(move_anim, beginX, endX);
  lv_anim_set_custom_exec_cb(move_anim, _ui_anim_callback_set_x);
  lv_anim_set_path_cb(move_anim, lv_anim_path_linear);
  lv_anim_set_playback_time(move_anim, playbackTime);
  lv_anim_set_playback_delay(move_anim, playbackDelay);
  lv_anim_set_ready_cb(move_anim, walk_move_ready_cb);
  lv_anim_start(move_anim);
}

// ---------- Timer-based random walk ----------
static void random_walk_task(lv_timer_t *timer) {
  travel_time = random(1000, 4000);
  uint32_t next_delay = travel_time + random(1000, 3000);

  if (random(0, 2) == 0) { // CAT
    target_x_cat = random(MIN_WALK_POS, MAX_WALK_POS);
    lv_img_dsc_t **image_set_cat = (target_x_cat > last_x_cat) ? (lv_img_dsc_t **)ui_imgset_cat_right_const : (lv_img_dsc_t **)ui_imgset_cat_left_const;
    walk_animation(ui_Info_Image_cat, last_x_cat, target_x_cat, image_set_cat, 2, 0, 1, travel_time, 0, 0);
    last_x_cat = target_x_cat;
  } else { // DOG
    target_x_dog = random(MIN_WALK_POS, MAX_WALK_POS);
    lv_img_dsc_t **image_set_dog = (target_x_dog > last_x_dog) ? (lv_img_dsc_t **)ui_imgset_dog_right_const : (lv_img_dsc_t **)ui_imgset_dog_left_const;
    walk_animation(ui_Info_Image_dog, last_x_dog, target_x_dog, image_set_dog, 2, 0, 1, travel_time, 0, 0);
    last_x_dog = target_x_dog;
  }

  lv_timer_set_period(timer, next_delay);
}

// ---------- Timer handle ----------
static lv_timer_t *random_walk_timer = NULL;

void weatherAnimation(bool animate) {
  if (animate) {
    spin_Animation(ui_Info_Image_Propeller, 0);
    if (random_walk_timer == NULL) {
      random_walk_timer = lv_timer_create(random_walk_task, 1000, NULL);
    }
  } else {
    lv_anim_del(ui_Info_Image_Propeller, NULL);
    if (random_walk_timer != NULL) {
      lv_timer_del(random_walk_timer);
      random_walk_timer = NULL;
    }
  }
}

// force turn off weather animation
void stopWeatherAnimation(lv_event_t *e) {
  weatherAnimation(false);
}

// Reset the IP geolocation cache so the next weather update re-resolves
void weather_reset_geolocation(void) {
  s_geolocation_resolved = false;
  s_resolved_latlon[0] = '\0';
  log_d("Geolocation cache reset");
}

//=============================================================================