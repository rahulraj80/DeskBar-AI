#pragma once
#include <Arduino.h>
#include "lvgl.h"

struct WifiEntry {
    char ssid[64];
    char password[64];
    int32_t rssi;
};

extern WifiEntry wifiList[];
extern TaskHandle_t wifiTaskHandle;
extern bool wifiEnable;
extern bool wifi_need_connect;

extern lv_timer_t *wifi_check_timer;


int loadWifiList(WifiEntry list[]);
void saveWifiList(const WifiEntry list[], int count);
int addOrUpdateWifi(const char *ssid, const char *password, WifiEntry list[], int count);
void scanWiFi(bool updateList);
void wifiConnect();

// --- clock + weather housekeeping -------------------------------------------
// Retry cadence while the clock is unset or the weather panel has no fresh
// reading, then the steady 3-hourly refresh. Both are folded into the same
// radio window the telemetry flush uses; nothing here opens its own timer.
#define SERVICE_SYNC_INTERVAL_MS   (3UL * 60UL * 60UL * 1000UL)   // steady state
#define SERVICE_SYNC_RETRY_MS      (2UL * 60UL * 1000UL)          // first retry
#define SERVICE_SYNC_RETRY_MAX_MS  (30UL * 60UL * 1000UL)         // backoff ceiling
// Older than this and the panel's reading is treated as missing.
#define SERVICE_WEATHER_FRESH_MS   (4UL * 60UL * 60UL * 1000UL)

// Spawns the worker (clock sync, then weather). Returns false if one is already
// in flight; the caller keeps its own schedule and simply tries again later.
bool net_service_sync_async(void);
bool net_service_sync_running(void);

void sanitizeJson(char *buf);
bool fetchUrlData(const char *url, bool ssl, char *outBuf, size_t outBufSize);