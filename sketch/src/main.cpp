#include "battery/battery.h"
#include "power/power_profile.h"
#include "power/power_guard.h"
#include "updater/updater.h"
#include "secrets/secrets_manager.h"
#include "ui/screens/ui_Screen_Consent.h"
/**
 * @details
 *  - **Application Name:** TuneBar
 *  - **Developed By:** Va&Cob
 *
 *  **Software Stack**
 *  - PlatformIO pioArduino
 *  - ESP32 Core 3.3.3
 *  - LVGL 8.4.0
 *  - Display Framework: esp32_display_panel (including required dependencies)
 *  - ESP32 Audio I2S 3.4.4 https://github.com/schreibfaul1/ESP32-audioI2S
 *
 * Target Hardware
 *  - **Board Model:** Waveshare ESP32-S3-Touch-LCD-3.49
 *     (3.49″ IPS capacitive touch, 172 × 640 resolution, QSPI display interface)
 *     Reference: https://www.waveshare.com/product/arduino/boards-kits/esp32-s3/esp32-s3-touch-lcd-3.49.htm?sku=32374
 *
 *  - **Flash Size:** 16 MB
    - **Parition -> Custom 16M Flash (6MB APP/3.9MB SPIFFS)
 *  - **PSRAM:** OPI PSRAM (enabled)
 *  - **USB CDC on Boot:** Enabled
 * !!! IMPORTANT !!!  user must upload files in folder "data" to LittleFS parition
 *
 * This documentation block provides an authoritative configuration reference
 * to ensure alignment across development, testing, and system integration workflows.
 */
#include "esp_heap_caps.h"
#include "esp_sleep.h"
#include "esp_task_wdt.h"
#include "mbedtls/platform.h"

static void *mbedtls_psram_calloc(size_t n, size_t size) {
    return heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void mbedtls_psram_free(void *ptr) {
    heap_caps_free(ptr);
}

#include "hal/usb_serial_jtag_ll.h"

// Bulk output (the screenshot) straight into the USB-Serial/JTAG FIFO. Arduino's
// HWCDC discards queued TX whenever it misjudges the host as gone, so let its
// queue drain, mask its TX interrupt, and poll the FIFO here; gives up after 2 s
// without the host taking a packet.
static void usb_bulk_begin() {
    for (int i = 0; i < 50 && Serial.availableForWrite() < 256; i++) delay(1);
    usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
}

static bool usb_bulk_write(const uint8_t *p, size_t n) {
    unsigned long last_progress = millis();
    while (n > 0) {
        if (usb_serial_jtag_ll_txfifo_writable()) {
            uint32_t k = usb_serial_jtag_ll_write_txfifo(p, n);
            usb_serial_jtag_ll_txfifo_flush();
            p += k;
            n -= k;
            last_progress = millis();
        } else if (millis() - last_progress > 2000) {
            return false;
        }
    }
    return true;
}

static void usb_bulk_end() {
    usb_serial_jtag_ll_ena_intr_mask(USB_SERIAL_JTAG_INTR_SERIAL_IN_EMPTY);
}


#include "i2c_bsp/i2c_bsp.h"
#include "lcd_bl_bsp/lcd_bl_pwm_bsp.h"
#include "lvgl_port/lvgl_port.h"
#include "ui/ui.h"
#include "ui/ui_events.h"
#include "user_config.h"
#include <Arduino.h>
#include <stdio.h>
#include "ESP32-audioI2S-master/Audio.h" //https://github.com/schreibfaul1/ESP32-audioI2S
#include "es7210/es7210.h" // mic
#include "es8311/es8311.h" // audio codec
#include "file/file.h" // file system
#include "pcf85063/pcf85063.h" // real time clock
#include "tca9554/tca9554.h" // io expander
#include "weather/weather.h" // weather air quality widget
#include "network/network.h" // wifi network
#include "updater/updater.h"
#include "lan_stream/lan_stream.h"
#include "imu/imu_service.h"
#include "lan_devices/lan_devices.h"
#include "diag/boot_info.h"


extern Audio audio;
ES8311 speaker; // ES8322 (DAC)  →  I2S_NUM_0  (TX)
ES7210 mic; // ES7210 (ADC)  →  I2S_NUM_1  (RX)


// expander
extern i2c_master_dev_handle_t tca9554_dev_handle;
TCA9554 *io = nullptr;

#include "xtask.h" //all tasks

// rtos message que handle
QueueHandle_t ui_status_queue = NULL;
QueueHandle_t audio_cmd_queue = NULL;

static void createTaskChecked(TaskFunction_t task,
                              const char *name,
                              const uint32_t stackDepth,
                              UBaseType_t priority,
                              const BaseType_t core) {
  BaseType_t ok = xTaskCreatePinnedToCore(task, name, stackDepth, NULL, priority, NULL, core);
  if (ok != pdPASS) {
    log_e("Failed to create task: %s", name);
    assert(false);
  }
}

void serial_cli_task(void *param);
void serial_debug_beacon_task(void *param);
extern "C" void ui_watchdog_tick(void);
void web_server_task(void *param);

// ############################################################
extern void init_main_menu_task(lv_timer_t *timer);

void setup() {
  
  // message que init — depth 10 is ample (LVGL processes every 5ms)
  ui_status_queue = xQueueCreate(10, sizeof(UIStatusPayload));
  assert(ui_status_queue != NULL);
  audio_cmd_queue = xQueueCreate(10, sizeof(AudioCommandPayload));
  assert(audio_cmd_queue != NULL);

  randomSeed(esp_random());
  Serial.begin(115200);
  delay(100);
  mbedtls_platform_set_calloc_free(mbedtls_psram_calloc, mbedtls_psram_free);

  boot_info_init();  // version, boot count, reset reason, prior uptime/action -> Serial

  log_i("[TuneBar] by Va&Cob | V%s - %s", current_version, compile_date);

  // input pin
  pinMode(BOOT, INPUT_PULLUP); // BOOT button
  pinMode(SYS_OUT, INPUT_PULLUP); // Check Power Button Pressed

  // setup ADC
  analogReadResolution(12); // 9–13 bits supported
  analogSetAttenuation(ADC_11db); // Full-scale ~3.3V

  // The low-pack guard wakes on a timer only to look for a charger. If none
  // arrived, go straight back to sleep before LVGL, the panel or the radio is
  // brought up - a full boot just to re-park would cost more than it saves.
  power_guard_init();
  if (power_guard_stay_asleep()) {
    // I2C and the backlight PWM are not initialised yet, so this must not try to
    // black the panel out - the panel is still unlit at this point.
    power_guard_sleep_early("still below the recovery threshold at wake");
  }

  i2c_master_Init(); // init i2c
  initLittleFS(); // Mount LittleFS early so /rec.wav and /wifi.json are always accessible
  secrets_manager_init(); // Initialize decoupled secrets & unique hardware table

   // audio library
  Audio::audio_info_callback = my_audio_info;
  audio.setAudioTaskCore(1); // audio default run on core 1 (lvgl run on core 0 in lvgl_port.c)
  if (!audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DSOUT, I2S_MCLK, I2S_DSIN))
    log_e("Audio I2S pinout setup failed");
  audio.forceMono(true);
  audio.setInBufferSize(1024 * 1024); // 1MB Unified PSRAM Ring Buffer
  audio.setConnectionTimeout(2000, 4000); // connection timeout ms, ms_ssl
  // audio.setVolume(audio_volume);  // default 0...21

  // expander init
  io = new TCA9554(tca9554_dev_handle);
  bool io_ok = io->begin();
  if (!io_ok) log_e("Power and amplifier controls may not work");

  // UNCONDITIONALLY LATCH POWER ON (SYS_EN = 1) across V1 and V2 hardware
  io_ok &= io->setPinMode(EXIO1_BIT | EXIO6_BIT, 0); // set output mode
  io_ok &= io->digitalWrite(EXIO1_BIT | EXIO6_BIT, 1); // hold turn on
  log_i("Power hold latch (SYS_EN on EXIO1/EXIO6) -> ON");

  // init lvgl
  lvgl_port_init();
  initLittleFS(); // Register LVGL LittleFS driver ('L:') now that LVGL is initialized
  if (lvgl_port_lock(200)) {
    ui_consent_modal_init(lv_layer_top());
    ui_consent_modal_show_if_needed();
    lvgl_port_unlock();
  }
  bsp_set_backlight_power(true); // Enable AP3032 boost rail
  lcd_bl_pwm_bsp_init(LCD_PWM_MODE_255); // max out the brightness

  // Audio power amp initialized ON in standby
  bsp_set_audio_amp_power(true);
  log_i("Power Amp (NS_MODE on EXIO2/EXIO7) -> Initialized ON");
  g_last_user_interaction_ms = millis();

  // es8311 audio codec
  if (!speaker.begin()) {
    log_e("ES8311 begin failed");
  } else {
    speaker.setVolume(80); // 80 is best max
    log_i("ES8311 OK");
  }


 if (mic.init()) {
    log_i("ES7210 OK");
  } else {
    log_e("ES7210 FAILED to Initialize");
  }

  // Subsystems & engines init (Preferences NVS on main thread)
  battery_init();
  power_profile_init();
  alarm_init();
  lan_stream_init();
  imu_sensor_init();
  lan_devices_init();
  ota_post_boot_toast();

  // Free RTOS Tasks
  // Core 1 (Audio decoding & RTC/hardware application processing)
  createTaskChecked(audio_loop_task, "audio_loop", 14 * 1024, 6, 1);
  createTaskChecked(rtc_read_task, "getDateTimeTask", 3 * 1024, 3, 1);
  createTaskChecked(button_input_task, "buttonInputTask", 4 * 1024, 2, 1);
  createTaskChecked(batt_level_read_task, "readBatteryLevel", 4 * 1024, 1, 1);
  createTaskChecked(serial_debug_beacon_task, "debugBeacon", 4 * 1024, 1, 1);

  // Core 0 (System Core - lower priority than LVGL priority 5)
  createTaskChecked(serial_cli_task, "serial_cli", 12 * 1024, 2, 0);  // screenshot (lv_refr_now) renders on this task
  createTaskChecked(web_server_task, "web_server", 8 * 1024, 2, 0);

  // Initialize clock screen + breathing timer. init_main_menu_task() is also
  // called from the boot-screen LV_EVENT_SCREEN_LOADED path, but call it here
  // too to guarantee breath_timer exists even if the boot-screen event is
  // delayed or missed. enter_clock_breathing() is idempotent (guarded by
  // clock_face_active), so calling it from both places is safe.
  // init_main_menu_task() is an LVGL timer callback; the LVGL task is already
  // rendering here, so it must run under the LVGL lock (unlocked, its label
  // updates corrupted LVGL's heap/event chain and caused later random crashes).
  if (lvgl_port_lock(-1)) {
    init_main_menu_task(NULL);
    lvgl_port_unlock();
  }

  // Ensure backlight is on after init (enter_clock_breathing() sets this, but
  // make sure regardless of timing):
  bsp_set_backlight_power(true);
  setUpduty(0); // Full brightness (duty 0 = LED on in inverted PWM)

}

#include "telemetry/telemetry.h"
#include "web/web_remote.h"

// Re-pull the server-computed SOC curve every 6h (boot pulls immediately), and
// retry every 10 min while the pack is still on the factory baseline.
#define BATTERY_CAL_REFRESH_MS (6UL * 60UL * 60UL * 1000UL)
#define BATTERY_CAL_RETRY_MS   (10UL * 60UL * 1000UL)

void web_server_task(void *param) {
  vTaskDelay(pdMS_TO_TICKS(1500));
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      web_remote_init();
      web_remote_loop();
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void serial_debug_beacon_task(void *param) {
  vTaskDelay(pdMS_TO_TICKS(3000));
  telemetry_init();
  uint32_t last_telemetry_snap = millis();
  uint32_t last_telemetry_flush = millis();
  static bool s_initial_ping_done = false;

  for (;;) {
    boot_info_tick();
    ui_watchdog_tick(); // restarts the board if the LVGL task has wedged
    size_t free_heap = esp_get_free_heap_size();
    size_t min_heap = esp_get_minimum_free_heap_size();
    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    float batt_v = 0.0f;
    uint8_t batt_pct = 0;
    getBatteryStatus(&batt_v, &batt_pct);
    log_i("[BEACON] Heap: %u (min: %u) | PSRAM: %u | BL_OFF: %d | Batt: %.2fV (%d%%) | Audio: %s | WiFi: %s",
          (unsigned)free_heap, (unsigned)min_heap, (unsigned)free_psram, (int)BL_OFF,
          batt_v, (int)batt_pct,
          audio.isRunning() ? "PLAYING" : "IDLE",
          (WiFi.status() == WL_CONNECTED) ? "CONNECTED" : "OFFLINE");

    // Immediate ping-home on fresh boot once connected to Wi-Fi
    if (!s_initial_ping_done && (WiFi.status() == WL_CONNECTED) && (secrets_has_cloud_consent() || secrets_has_custom_ini())) {
      s_initial_ping_done = true;
      log_i("[TELEMETRY] Triggering initial ping-home telemetry snapshot & flush...");
      telemetry_collect_snapshot();
      telemetry_flush_batch();
      last_telemetry_flush = millis();
    }

    // Battery SOC curve: pull the server-computed curve as soon as Wi-Fi is up,
    // then refresh every 6h. This used to run only when someone tapped
    // "Sync Cloud", so the discharge history piling up in the DB never reached
    // this pack - it kept booting on whatever curve was last saved by hand.
    static bool s_batt_sync_started = false;
    static uint32_t s_last_batt_sync_ms = 0;
    // The worker wakes the radio itself, so this must not wait for Wi-Fi.
    const bool batt_sync_allowed =
        (secrets_has_cloud_consent() || secrets_has_custom_ini()) &&
        !ai_recording_active && !ai_upload_in_progress;
    // Keep retrying while the pack is still on the factory baseline; once a
    // server curve is active, refresh on the slow cadence instead.
    const bool curve_from_cloud =
        (strcmp(battery_get_cal_source(), "factory_baseline") != 0);
    const uint32_t batt_sync_interval =
        curve_from_cloud ? BATTERY_CAL_REFRESH_MS : BATTERY_CAL_RETRY_MS;
    if (batt_sync_allowed &&
        (!s_batt_sync_started || (millis() - s_last_batt_sync_ms >= batt_sync_interval))) {
      if (battery_sync_from_cloud_async()) {
        s_batt_sync_started = true;
        s_last_batt_sync_ms = millis();
      }
    }

    // Collect snapshot according to configured interval (default 300s = 5m)
    uint32_t snap_interval_ms = secrets_get_telemetry_interval() * 1000ULL;
    if (millis() - last_telemetry_snap >= snap_interval_ms) {
      last_telemetry_snap = millis();
      telemetry_collect_snapshot();
    }

    // 5-second hardware and power survey tick
    static uint32_t s_last_survey_ms = 0;
    if (millis() - s_last_survey_ms >= 5000) {
      s_last_survey_ms = millis();
      telemetry_survey_tick_5s();
    }

    // Clock + weather housekeeping. Both are fetched once inside
    // wifi_connect_task with no retry, so a single failed SNTP poll or weather
    // GET left the bar on the wrong date until someone opened the weather
    // screen by hand (65 minutes on the 24 Dec boot, telemetry logging
    // "Uptime Ns" the whole time). Retry hard while either is missing, then
    // refresh every 3 hours on the same radio window as the telemetry flush.
    static bool s_svc_sync_init = false;
    static uint32_t s_last_svc_sync_ms = 0;
    static uint32_t s_svc_retry_ms = SERVICE_SYNC_RETRY_MS;
    if (!s_svc_sync_init) {
      // Start the 3-hour clock now: wifi_connect_task does the first pass
      // itself, and it is still associating at this point.
      s_svc_sync_init = true;
      s_last_svc_sync_ms = millis();
    }
    const bool clock_missing = !rtc_time_is_valid();
    const bool weather_missing = !weather_panel_fresh(SERVICE_WEATHER_FRESH_MS);
    const bool svc_missing = clock_missing || weather_missing;
    const uint32_t svc_interval = svc_missing ? s_svc_retry_ms : SERVICE_SYNC_INTERVAL_MS;
    if ((millis() - s_last_svc_sync_ms >= svc_interval) && wifiTaskHandle == NULL) {
      if (net_service_sync_async()) {
        s_last_svc_sync_ms = millis();
        // Back off while it keeps failing, so an offline bar does not hold the
        // radio up every two minutes for a whole discharge.
        if (svc_missing) {
          s_svc_retry_ms = (s_svc_retry_ms * 2 > SERVICE_SYNC_RETRY_MAX_MS)
                               ? SERVICE_SYNC_RETRY_MAX_MS
                               : s_svc_retry_ms * 2;
        } else {
          s_svc_retry_ms = SERVICE_SYNC_RETRY_MS;
        }
      }
    }

    // Flush batch every 5 minutes or when >= 5 records are buffered. Held back
    // while the clock/weather worker owns the radio, so the three requests go
    // out one after another instead of competing for the same TLS buffers.
    if ((millis() - last_telemetry_flush >= 300000 || telemetry_get_buffered_count() >= 5) &&
        !ai_recording_active && !ai_upload_in_progress &&
        !net_service_sync_running() &&
        (secrets_has_cloud_consent() || secrets_has_custom_ini())) {
      last_telemetry_flush = millis();

      if (wifiEnable) {
        telemetry_flush_batch();
      }
    }

    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

// ############################################################
void loop() {
  vTaskDelay(pdMS_TO_TICKS(1000));
}
//---------------------------------------------------

#include <Preferences.h>
#include "alarm/alarm.h"
#include "web/web_remote.h"
extern Preferences pref;
// uses extern from lcd_bl_pwm_bsp.h
extern void updateInfoPanel(uint8_t pages);
extern void exit_clock_breathing(void);

void serial_cli_task(void *param) {
  vTaskDelay(pdMS_TO_TICKS(2000));
  log_i("[CLI] USB Serial CLI active. Type 'help' for commands.");
  String cmd = "";
  for (;;) {
    while (Serial.available()) {
      char c = Serial.read();
      if (c == '\n' || c == '\r') {
        cmd.trim();
        if (cmd.length() > 0) {
          record_user_interaction();
          log_i("[CLI CMD] '%s'", cmd.c_str());
          if (cmd.equalsIgnoreCase("ping")) {
            Serial.println("[CLI] PONG");
          } else if (cmd.equalsIgnoreCase("help")) {
            Serial.println("[CLI] Available Commands:");
            Serial.println("  ping                  - Connectivity test");
            Serial.println("  status                - Complete system status");
            Serial.println("  batt                  - Battery ADC mV, Voltage, and %");
            Serial.println("  telemetry             - Check buffered telemetry records");
            Serial.println("  telemetry flush       - Manually flush batch telemetry to server");
          Serial.println("  lan open                - Open the LAN Devices screen");
          Serial.println("  lan mdns                - Query mDNS for Home Assistant servers");
          Serial.println("  lan add <host> <port> <token> [ssl]  - Add Home Assistant server");
          Serial.println("  lan login <host> <port> <user> <password>  - Sign in to Home Assistant");
          Serial.println("  lan agent add <name> <host> <port> [base]  - Add HTTP agent");
          Serial.println("  lan list                - List HA servers, agents, and devices");
          Serial.println("  lan refresh             - Refresh device list from HA");
          Serial.println("  lan toggle <entity_id>  - Toggle a device (e.g. switch.kitchen)");
          Serial.println("  lan remove <index>      - Remove HA server by index");
            Serial.println("  bl <0-255>            - Set raw backlight PWM brightness");
            Serial.println("  bl <low|med|high>     - Set & save brightness preset");
            Serial.println("  clock                 - Switch to Clock Face");
            Serial.println("  weather               - Switch to Weather Panel");
            Serial.println("  menu                  - Switch to Main Menu");
            Serial.println("  touch                 - Simulate touch / restart breathing");
            Serial.println("  alarm                 - Show alarm status and scheduled time");
            Serial.println("  alarm set <HH:MM>     - Set alarm time (24h format)");
            Serial.println("  alarm <on|off>        - Enable or disable alarm");
            Serial.println("  alarm stop            - Stop / dismiss active ringing alarm");
            Serial.println("  alarm test            - Immediately test alarm wake & audio");
            Serial.println("  vol <0-21>            - Set audio volume");
            Serial.println("  ask <text>            - Query AI Voice Assistant and stream audio");
            Serial.println("  wifi <on|off>         - Enable or disable WiFi");
            Serial.println("  wifi add <SSID> <PWD> - Add saved WiFi network");
            Serial.println("  wifi list             - List saved WiFi networks");
            Serial.println("  wifi scan             - Scan for available networks");
            Serial.println("  wifi del <SSID>       - Delete saved WiFi network");
            Serial.println("  wifi clear            - Clear all saved WiFi networks");
            Serial.println("  wifi reconnect        - Reconnect to saved WiFi network");
            Serial.println("  wifi settings         - Open Settings → WiFi screen");
            Serial.println("  wifi panel            - Print what the WiFi panel shows");
            Serial.println("  wifi status           - Show WiFi connection status");
            Serial.println("  weather geo on|off    - Enable/disable IP geolocation before weather");
            Serial.println("  weather geo ip-api.com- Set IP geolocation provider");
            Serial.println("  weather provider X    - Set weather provider (met.no|open-meteo|weatherapi.com)");
            Serial.println("  weather settings      - Show current weather/geo configuration");
            Serial.println("  version               - Firmware version, build, uptime, boot count");
            Serial.println("  crashlog              - Last reset reason + uptime/action before it");
            Serial.println("  reboot                - Restart ESP32-S3");
#ifdef LAUNCHER_BUILD
            Serial.println("  launcher              - Reboot into the Launcher");
#endif
          } else if (cmd.equalsIgnoreCase("status") || cmd.equalsIgnoreCase("ip")) {
            float volt = 0.0f; uint8_t pct = 0;
            getBatteryStatus(&volt, &pct);
            char up[24];
            boot_info_format_duration(boot_info_uptime_s(), up, sizeof(up));
            Serial.printf("[CLI STATUS] FW: v%s #%u | Up: %s | Boot #%u (%s) | Screen: %s | IP: %s | GW: %s | WiFi: %s | Batt: %.2fV (%d%%) | Heap: %u | PSRAM: %u\n",
                          boot_info_version(), (unsigned)boot_info_build(), up,
                          (unsigned)boot_info_boot_count(), boot_info_reset_reason_str(),
                          lvgl_port_get_active_screen_name(),
                          WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(),
                          (WiFi.status() == WL_CONNECTED) ? "CONNECTED" : "OFFLINE",
                          volt, pct, (unsigned int)ESP.getFreeHeap(), (unsigned int)ESP.getFreePsram());
          } else if (cmd.equalsIgnoreCase("version") || cmd.equalsIgnoreCase("ver")) {
            char up[24];
            boot_info_format_duration(boot_info_uptime_s(), up, sizeof(up));
            Serial.printf("[CLI VERSION] DeskBar AI v%s build %u (git %s, built %s) | Up: %s | Boot #%u, last reset: %s\n",
                          boot_info_version(), (unsigned)boot_info_build(), boot_info_git_hash(),
                          boot_info_build_date(), up, (unsigned)boot_info_boot_count(), boot_info_reset_reason_str());
          } else if (cmd.equalsIgnoreCase("screen") || cmd.equalsIgnoreCase("screen status")) {
            Serial.printf("[CLI SCREEN] Active: %s\n", lvgl_port_get_active_screen_name());
          } else if (cmd.equalsIgnoreCase("screenshot")) {
            screenPowerOn();
            lvgl_port_take_screenshot();
            const uint16_t *fb = lvgl_port_get_framebuffer();
            if (!fb) {
              Serial.println("[CLI ERROR] Framebuffer unavailable");
            } else {
              const uint32_t width = WAVESHARE_349_LCD_H_RES;
              const uint32_t height = WAVESHARE_349_LCD_V_RES;
              const uint32_t row_stride = ((width * 3 + 3) / 4) * 4;
              const uint32_t image_size = row_stride * height;
              const uint32_t file_size = 54 + image_size;

              uint8_t bmp_hdr[54];
              memset(bmp_hdr, 0, sizeof(bmp_hdr));
              bmp_hdr[0] = 'B'; bmp_hdr[1] = 'M';
              bmp_hdr[2] = (uint8_t)(file_size);
              bmp_hdr[3] = (uint8_t)(file_size >> 8);
              bmp_hdr[4] = (uint8_t)(file_size >> 16);
              bmp_hdr[5] = (uint8_t)(file_size >> 24);
              bmp_hdr[10] = 54;
              bmp_hdr[14] = 40;
              bmp_hdr[18] = (uint8_t)(width);
              bmp_hdr[19] = (uint8_t)(width >> 8);
              bmp_hdr[20] = (uint8_t)(width >> 16);
              bmp_hdr[21] = (uint8_t)(width >> 24);
              bmp_hdr[22] = (uint8_t)(height);
              bmp_hdr[23] = (uint8_t)(height >> 8);
              bmp_hdr[24] = (uint8_t)(height >> 16);
              bmp_hdr[25] = (uint8_t)(height >> 24);
              bmp_hdr[26] = 1;
              bmp_hdr[28] = 24;
              bmp_hdr[34] = (uint8_t)(image_size);
              bmp_hdr[35] = (uint8_t)(image_size >> 8);
              bmp_hdr[36] = (uint8_t)(image_size >> 16);
              bmp_hdr[37] = (uint8_t)(image_size >> 24);

              uint8_t *row_buf = (uint8_t *)heap_caps_malloc(row_stride, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
              if (!row_buf) {
                Serial.println("\n[CLI ERROR] OOM row buffer");
              } else {
                char begin_line[32];
                int begin_len = snprintf(begin_line, sizeof(begin_line), "===BEGIN_BMP:%u===\n", (unsigned)file_size);
                usb_bulk_begin();
                bool ok = usb_bulk_write((const uint8_t *)begin_line, begin_len) && usb_bulk_write(bmp_hdr, 54);
                const bool is_flipped = lvgl_port_is_inverted_landscape();
                for (int y = (int)height - 1; ok && y >= 0; y--) {
                  int src_y = is_flipped ? ((int)height - 1 - y) : y;
                  const uint16_t *src_row = fb + (src_y * width);
                  uint8_t *dst = row_buf;
                  for (uint32_t x = 0; x < width; x++) {
                    uint32_t src_x = is_flipped ? (width - 1 - x) : x;
                    uint16_t raw_c = src_row[src_x];
#if LV_COLOR_16_SWAP
                    uint16_t c = (uint16_t)((raw_c >> 8) | (raw_c << 8));
#else
                    uint16_t c = raw_c;
#endif
                    uint8_t r = ((c >> 11) & 0x1F) * 255 / 31;
                    uint8_t g = ((c >> 5) & 0x3F) * 255 / 63;
                    uint8_t b = (c & 0x1F) * 255 / 31;
                    *dst++ = b; *dst++ = g; *dst++ = r;
                  }
                  while ((dst - row_buf) < (int)row_stride) *dst++ = 0;
                  ok = usb_bulk_write(row_buf, row_stride);
                }
                usb_bulk_end();
                heap_caps_free(row_buf);
                Serial.println(ok ? "\n===END_BMP===" : "\n[CLI ERROR] screenshot aborted, host stopped reading");
              }
            }
          } else if (cmd.startsWith("pin ")) {
            String p = cmd.substring(4);
            p.trim();
            if (p.length() == 4) {
              extern void ui_consent_modal_set_pin(const char *pin);
              if (lvgl_port_lock(200)) {
                ui_consent_modal_set_pin(p.c_str());
                lvgl_port_unlock();
              }
              Serial.printf("[CLI] Set PIN to %s\n", p.c_str());
            } else {
              Serial.println("[CLI ERROR] PIN must be exactly 4 digits");
            }
          } else if (cmd.equalsIgnoreCase("consent accept")) {
            secrets_set_cloud_consent(true);
            extern void ui_consent_modal_hide(void);
            if (lvgl_port_lock(200)) {
              ui_consent_modal_hide();
              lvgl_port_unlock();
            }
            Serial.println("[CLI] Consent accepted & modal dismissed");
          } else if (cmd.equalsIgnoreCase("secrets erase") || cmd.equalsIgnoreCase("secrets reset")) {
            Serial.println("[CLI] Erasing all secrets & NVS credentials...");
            secrets_erase_all();
            Serial.println("[CLI] Erased. Rebooting...");
            delay(200);
            ESP.restart();
          } else if (cmd.equalsIgnoreCase("clock")) {
            log_i("[CLI] Switching to Clock Face...");
            screenPowerOn();
            if (lvgl_port_lock(500)) {
              infoPageIndex = 0;
              updateInfoPanel(0);
              _ui_screen_change(&ui_Screen_Info, LV_SCR_LOAD_ANIM_MOVE_BOTTOM, 0, 0, &ui_Screen_Info_screen_init);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Switched to Clock");
          } else if (cmd.equalsIgnoreCase("weather")) {
            log_i("[CLI] Switching to Weather Panel...");
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            if (lvgl_port_lock(500)) {
              infoPageIndex = 1;
              updateInfoPanel(1);
              _ui_screen_change(&ui_Screen_Info, LV_SCR_LOAD_ANIM_MOVE_BOTTOM, 0, 0, &ui_Screen_Info_screen_init);
              lvgl_port_unlock();
            }
            updateWeatherPanel();
            Serial.println("[CLI] OK: Switched to Weather");
          } else if (cmd.startsWith("weather geo")) {
            String rest = cmd.substring(12); // after "weather geo "
            rest.trim();
            rest.toLowerCase();
            Serial.printf("[CLI WEATHER DEBUG] rest='%s'\n", rest.c_str());
            if (rest == "on" || rest == "true" || rest == "1") {
              secrets_set_weather_geo_enabled(true);
              Serial.println("[CLI WEATHER] Geo location ENABLED");
            } else if (rest == "off" || rest == "false" || rest == "0") {
              secrets_set_weather_geo_enabled(false);
              Serial.println("[CLI WEATHER] Geo location DISABLED");
            } else if (rest == "ip-api.com") {
              secrets_set_weather_geo_provider("ip-api.com");
              Serial.println("[CLI WEATHER] Geo provider: ip-api.com");
            } else if (rest == "status") {
              Serial.printf("[CLI WEATHER] Geo enabled: %s | Geo provider: %s | Weather provider: %s\n",
                            secrets_get_weather_geo_enabled(),
                            secrets_get_weather_geo_provider(),
                            secrets_get_weather_provider());
            } else {
              Serial.println("[CLI WEATHER] Usage: weather geo on|off|ip-api.com|status");
            }
          } else if (cmd.startsWith("weather provider")) {
            String arg = cmd.substring(cmd.indexOf(' ', 14) + 1);
            arg.trim();
            arg.toLowerCase();
            if (arg == "met.no") {
              // Its compact product is ~39 KB; fetchUrlData() stops at 2 KB, so
              // choosing it can only ever produce a grey panel.
              Serial.println("[CLI WEATHER] met.no unsupported: ~40 KB response exceeds the 2 KB fetch buffer");
              Serial.println("[CLI WEATHER] Use: weather provider open-meteo");
            } else if (arg == "open-meteo") {
              secrets_set_weather_provider("open-meteo");
              Serial.println("[CLI WEATHER] Weather provider: open-meteo");
            } else if (arg == "weatherapi.com") {
              secrets_set_weather_provider("weatherapi.com");
              Serial.println("[CLI WEATHER] Weather provider: weatherapi.com");
            } else {
              Serial.println("[CLI WEATHER] Usage: weather provider open-meteo|weatherapi.com  (met.no unsupported)");
            }
          } else if (cmd.equalsIgnoreCase("weather settings")) {
            Serial.printf("[CLI WEATHER SETTINGS]\n");
            Serial.printf("  Geo enabled : %s\n", secrets_get_weather_geo_enabled());
            Serial.printf("  Geo provider: %s\n", secrets_get_weather_geo_provider());
            Serial.printf("  Geo URL     : %s\n", secrets_get_weather_geo_url());
            Serial.printf("  Provider    : %s\n", secrets_get_weather_provider());
            Serial.println();
          } else if (cmd.equalsIgnoreCase("menu")) {
            log_i("[CLI] Switching to Main Menu...");
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            if (lvgl_port_lock(500)) {
              _ui_screen_change(&ui_Screen_MainMenu, LV_SCR_LOAD_ANIM_MOVE_TOP, 0, 0, &ui_Screen_MainMenu_screen_init);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Switched to Menu");
          } else if (cmd.equalsIgnoreCase("alarm panel")) {
            log_i("[CLI] Switching to Green Alarm Panel...");
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            if (lvgl_port_lock(500)) {
              infoPageIndex = 2;
              updateInfoPanel(2);
              _ui_screen_change(&ui_Screen_Info, LV_SCR_LOAD_ANIM_MOVE_BOTTOM, 0, 0, &ui_Screen_Info_screen_init);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Switched to Green Alarm Panel");
          } else if (cmd.equalsIgnoreCase("player") || cmd.equalsIgnoreCase("radio screen")) {
            log_i("[CLI] Switching to Radio Player Screen...");
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            if (lvgl_port_lock(500)) {
              _ui_screen_change(&ui_Screen_Player, LV_SCR_LOAD_ANIM_NONE, 0, 0, &ui_Screen_Player_screen_init);
              livestreamMode(NULL);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Switched to Radio Player");
          } else if (cmd.equalsIgnoreCase("music") || cmd.equalsIgnoreCase("lan screen")) {
            log_i("[CLI] Switching to Music Player Screen...");
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            if (lvgl_port_lock(500)) {
              _ui_screen_change(&ui_Screen_Player, LV_SCR_LOAD_ANIM_NONE, 0, 0, &ui_Screen_Player_screen_init);
              musicPlayerMode(NULL);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Switched to Music Player");
          } else if (cmd.equalsIgnoreCase("chat") || cmd.equalsIgnoreCase("assistant screen")) {
            log_i("[CLI] Switching to AI ChatBot Screen...");
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            if (lvgl_port_lock(500)) {
              _ui_screen_change(&ui_Screen_Player, LV_SCR_LOAD_ANIM_NONE, 0, 0, &ui_Screen_Player_screen_init);
              chatBotMode(NULL);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Switched to AI ChatBot Screen");
          } else if (cmd.equalsIgnoreCase("utility") || cmd.equalsIgnoreCase("sysinfo")) {
            log_i("[CLI] Switching to Utility / System Info Screen...");
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            if (lvgl_port_lock(500)) {
              _ui_screen_change(&ui_Screen_Utility, LV_SCR_LOAD_ANIM_NONE, 0, 0, &ui_Screen_Utility_screen_init);
              if (cmd.equalsIgnoreCase("sysinfo")) {
                if (ui_Utility_Panel_SystemInfo) {
                  lv_obj_clear_flag(ui_Utility_Panel_SystemInfo, LV_OBJ_FLAG_HIDDEN);
                }
                showSystemInfo(NULL);
              } else {
                if (ui_Utility_Panel_SystemInfo) {
                  lv_obj_add_flag(ui_Utility_Panel_SystemInfo, LV_OBJ_FLAG_HIDDEN);
                }
                if (ui_Utility_Panel_Torch) {
                  lv_obj_add_flag(ui_Utility_Panel_Torch, LV_OBJ_FLAG_HIDDEN);
                }
                if (ui_Utility_Panel_SpiritLevel) {
                  lv_obj_add_flag(ui_Utility_Panel_SpiritLevel, LV_OBJ_FLAG_HIDDEN);
                }
                if (ui_Utility_Button_returnMenu) {
                  lv_obj_clear_flag(ui_Utility_Button_returnMenu, LV_OBJ_FLAG_HIDDEN);
                }
              }
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Switched to Utility / System Info Screen");
          } else if (cmd.equalsIgnoreCase("guide") || cmd.equalsIgnoreCase("user guide")) {
            log_i("[CLI] Switching to User Guide Screen...");
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            if (lvgl_port_lock(500)) {
              _ui_screen_change(&ui_Screen_MainMenu, LV_SCR_LOAD_ANIM_MOVE_TOP, 0, 0, &ui_Screen_MainMenu_screen_init);
              if (ui_MainMenu_Tabview_ConfigPanel) {
                lv_obj_clear_flag(ui_MainMenu_Tabview_ConfigPanel, LV_OBJ_FLAG_HIDDEN);
                lv_tabview_set_act(ui_MainMenu_Tabview_ConfigPanel, 5, LV_ANIM_OFF);
              }
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Switched to User Guide Tab");
          } else if (cmd.equalsIgnoreCase("lan") || cmd.equalsIgnoreCase("lan status")) {
            Serial.printf("[CLI LAN] Server: %s | Indexed Files: %d\n", lan_get_server(), lan_get_file_count());
            for (int i = 0; i < lan_get_file_count() && i < 10; i++) {
              const LanFileEntry *f = lan_get_file(i);
              if (f) Serial.printf("  [%d] %s -> %s\n", i + 1, f->name, f->url);
            }
          } else if (cmd.startsWith("lan server ") || cmd.startsWith("lan ip ")) {
            String srv = cmd.startsWith("lan server ") ? cmd.substring(11) : cmd.substring(7);
            srv.trim();
            lan_set_server(srv.c_str());
            Serial.printf("[CLI LAN] Server updated to: %s\n", lan_get_server());
          } else if (cmd.equalsIgnoreCase("lan fetch") || cmd.equalsIgnoreCase("lan scan")) {
            Serial.println("[CLI LAN] Fetching HTTP directory from LAN server...");
            int count = lan_fetch_files();
            Serial.printf("[CLI LAN] Fetched %d audio files from %s\n", count, lan_get_server());
          } else if (cmd.equalsIgnoreCase("crashtest")) {
            // Developer aid: forces a panic so the reboot diagnostics can be verified.
            Serial.println("[CLI] Forcing a panic (crashtest)...");
            Serial.flush();
            boot_info_set_action("crashtest");
            boot_info_tick();
            abort();
          } else if (cmd.equalsIgnoreCase("crashlog") || cmd.equalsIgnoreCase("reboot log")) {
            char prior[24];
            boot_info_format_duration(boot_info_prior_uptime_s(), prior, sizeof(prior));
            Serial.printf("[CLI REBOOT LOG] Boot #%u since power-on | Last reset: %s (%d)%s | Uptime before it: %s | Last action before it: %s\n",
                          (unsigned)boot_info_boot_count(), boot_info_reset_reason_str(), boot_info_reset_reason(),
                          boot_info_last_reset_was_crash() ? " <- CRASH" : "", prior, boot_info_prior_action());
          } else if (cmd.startsWith("lan play ")) {
            int idx = cmd.substring(9).toInt() - 1;
            boot_info_set_action("LAN Play");
            if (lan_play(idx)) {
              Serial.printf("[CLI LAN] Playing track %d\n", idx + 1);
            } else {
              Serial.printf("[CLI LAN] Failed to play track %d (valid range: 1..%d)\n", idx + 1, lan_get_file_count());
            }
          } else if (cmd.equalsIgnoreCase("batt sync") || cmd.equalsIgnoreCase("batt cal")) {
            bool started = battery_sync_from_cloud_async();
            Serial.printf("[CLI BATT] Cloud curve sync %s - watch [BATT_CAL] logs\n",
                          started ? "STARTED" : "REJECTED (offline or already running)");
          } else if (cmd.equalsIgnoreCase("batt")) {
            float volt = 0.0f; uint8_t pct = 0;
            getBatteryStatus(&volt, &pct);
            int raw = analogReadMilliVolts(ADC_BATT);
            Serial.printf("[CLI BATT] ADC: %d mV | Vbat: %.2fV | Percent: %d%% | Curve: %s | Charge: %s\n",
                          raw, volt, pct, battery_get_cal_source(), battery_charge_state_name());
          } else if (cmd.equalsIgnoreCase("telemetry")) {
            Serial.printf("[CLI TELEMETRY] Buffered: %d / %d | Table: %s | Cadence: %us | Consent: %s\n",
                          (int)telemetry_get_buffered_count(), TELEMETRY_MAX_BUFFER,
                          secrets_get_telemetry_table(),
                          (unsigned)secrets_get_telemetry_interval(),
                          secrets_has_cloud_consent() ? "YES" : "NO");
            Serial.printf("[CLI TELEMETRY] Portal: https://autobots.my.to/telemetry.php?table=%s\n",
                          secrets_get_telemetry_table());
          } else if (cmd.equalsIgnoreCase("telemetry snap")) {
            telemetry_collect_snapshot();
            Serial.printf("[CLI TELEMETRY] Snapshot recorded. Total buffered: %d / %d\n",
                          (int)telemetry_get_buffered_count(), TELEMETRY_MAX_BUFFER);
          } else if (cmd.equalsIgnoreCase("telemetry flush")) {
            Serial.println("[CLI TELEMETRY] Triggering batch flush to telemetry server...");
            bool ok = telemetry_flush_batch();
            Serial.printf("[CLI TELEMETRY] Batch flush task: %s\n", ok ? "STARTED" : "FAILED / BUSY / OFFLINE");
          } else if (cmd.equalsIgnoreCase("radio")) {
            Serial.printf("[CLI RADIO] Active Site: %s | Stations: %d\n",
                          getRadioCatalogName(currentRadioCatalog), (int)stationListLength);
            for (uint8_t i = 0; i < stationListLength; i++) {
              Serial.printf("  [%d] %s -> %s\n", i + 1, stations[i].name, stations[i].url);
            }
          } else if (cmd.equalsIgnoreCase("radio onlineradiofm") || cmd.equalsIgnoreCase("radio 0")) {
            switchRadioCatalog(RADIO_CATALOG_ONLINE_RADIO_FM);
            Serial.printf("[CLI RADIO] Switched site to OnlineRadioFM.in (%d stations)\n", (int)stationListLength);
          } else if (cmd.equalsIgnoreCase("radio radioindia") || cmd.equalsIgnoreCase("radio 1")) {
            switchRadioCatalog(RADIO_CATALOG_RADIO_INDIA);
            Serial.printf("[CLI RADIO] Switched site to RadioIndia.in (%d stations)\n", (int)stationListLength);
          } else if (cmd.startsWith("radio lang ")) {
            String larg = cmd.substring(11);
            larg.trim();
            uint8_t lidx = RADIO_LANG_HI;
            if (larg.equalsIgnoreCase("en") || larg.equalsIgnoreCase("english") || larg == "1") lidx = RADIO_LANG_EN;
            else if (larg.equalsIgnoreCase("es") || larg.equalsIgnoreCase("spanish") || larg == "2") lidx = RADIO_LANG_ES;
            else if (larg.equalsIgnoreCase("cn") || larg.equalsIgnoreCase("chinese") || larg == "3") lidx = RADIO_LANG_CN;
            else if (larg.equalsIgnoreCase("de") || larg.equalsIgnoreCase("german") || larg == "4") lidx = RADIO_LANG_DE;
            else if (larg.equalsIgnoreCase("ja") || larg.equalsIgnoreCase("japanese") || larg == "5") lidx = RADIO_LANG_JA;
            else lidx = RADIO_LANG_HI;

            switchRadioLanguage(lidx);
            extern lv_obj_t *ui_MainMenu_Dropdown_RadioLang;
            if (ui_MainMenu_Dropdown_RadioLang && lvgl_port_lock(200)) {
              lv_dropdown_set_selected(ui_MainMenu_Dropdown_RadioLang, lidx);
              lvgl_port_unlock();
            }
            Serial.printf("[CLI RADIO] Language switched to %s (%s) [%d stations]\n",
                          getRadioLanguageCode(lidx), getRadioLanguageName(lidx), (int)stationListLength);
          } else if (cmd.startsWith("radio play ")) {
            int idx = cmd.substring(11).toInt() - 1;
            if (idx >= 0 && idx < stationListLength) {
              stationIndex = idx;
              boot_info_set_action("Radio Play");
              audioPlayHOST(stations[stationIndex].url, stations[stationIndex].name);
              Serial.printf("[CLI RADIO] Playing [%d] %s\n", idx + 1, stations[idx].name);
            } else {
              Serial.println("[CLI RADIO] Invalid station index");
            }
          } else if (cmd.equalsIgnoreCase("touch") || cmd.equalsIgnoreCase("tap")) {
            on_clock_interaction_wake();
            bsp_set_audio_amp_power(true);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            resetScreenOffTimer(NULL);
            extern void lvgl_port_inject_touch(int16_t x, int16_t y, uint32_t duration_ms);
            lvgl_port_inject_touch(320, 86, 150);
            Serial.println("[CLI] OK: Touch/Wake event triggered (center tap)");
          } else if (cmd.startsWith("touch ") || cmd.startsWith("tap ")) {
            String args = cmd.substring(cmd.indexOf(' ') + 1);
            args.trim();
            int space_idx = args.indexOf(' ');
            exit_clock_breathing();
            screenPowerOn();
            bsp_set_audio_amp_power(true);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            extern void on_clock_touch_or_button(void);
            on_clock_touch_or_button();
            resetScreenOffTimer(NULL);
            extern void lvgl_port_inject_touch(int16_t x, int16_t y, uint32_t duration_ms);
            if (space_idx > 0) {
              int x = args.substring(0, space_idx).toInt();
              int y = args.substring(space_idx + 1).toInt();
              lvgl_port_inject_touch((int16_t)x, (int16_t)y, 150);
              Serial.printf("[CLI] OK: Screen tap injected at (%d, %d)\n", x, y);
            } else if (args.equalsIgnoreCase("radio")) {
              lvgl_port_inject_touch(230, 86, 150);
              Serial.println("[CLI] OK: Tapped Radio Card (230, 86)");
            } else if (args.equalsIgnoreCase("music") || args.equalsIgnoreCase("lan")) {
              lvgl_port_inject_touch(380, 86, 150);
              Serial.println("[CLI] OK: Tapped Music Card (380, 86)");
            } else if (args.equalsIgnoreCase("chat") || args.equalsIgnoreCase("ai") || args.equalsIgnoreCase("mic") || args.equalsIgnoreCase("assistant")) {
              extern void exit_clock_breathing(void);
              exit_clock_breathing();
              if (lvgl_port_lock(200)) {
                chatBotMode(NULL);
                _ui_screen_change(&ui_Screen_Player, LV_SCR_LOAD_ANIM_OVER_TOP, 300, 0, &ui_Screen_Player_screen_init);
                lvgl_port_unlock();
              }
              lvgl_port_inject_touch(530, 86, 150);
              Serial.println("[CLI] OK: Navigated to AI Assistant Screen & Injected Touch");
            } else if (args.equalsIgnoreCase("weather") || args.equalsIgnoreCase("clock")) {
              lvgl_port_inject_touch(80, 86, 150);
              Serial.println("[CLI] OK: Tapped Weather/Clock Card (80, 86)");
            } else if (args.equalsIgnoreCase("back") || args.equalsIgnoreCase("return")) {
              lvgl_port_inject_touch(35, 140, 150);
              if (ui_Player_Button_returnMenu && lvgl_port_lock(200)) {
                lv_event_send(ui_Player_Button_returnMenu, LV_EVENT_CLICKED, NULL);
                lvgl_port_unlock();
              }
              Serial.println("[CLI] OK: Tapped Back / Return Button");
            } else if (args.equalsIgnoreCase("play")) {
              lvgl_port_inject_touch(320, 140, 150);
              if (ui_Player_Button_play && lvgl_port_lock(200)) {
                lv_event_send(ui_Player_Button_play, LV_EVENT_CLICKED, NULL);
                lvgl_port_unlock();
              }
              Serial.println("[CLI] OK: Tapped Play Button");
            } else if (args.equalsIgnoreCase("next")) {
              lvgl_port_inject_touch(420, 140, 150);
              if (ui_Player_Button_next && lvgl_port_lock(200)) {
                lv_event_send(ui_Player_Button_next, LV_EVENT_CLICKED, NULL);
                lvgl_port_unlock();
              }
              Serial.println("[CLI] OK: Tapped Next Button");
            } else if (args.equalsIgnoreCase("prev")) {
              lvgl_port_inject_touch(220, 140, 150);
              if (ui_Player_Button_previous && lvgl_port_lock(200)) {
                lv_event_send(ui_Player_Button_previous, LV_EVENT_CLICKED, NULL);
                lvgl_port_unlock();
              }
              Serial.println("[CLI] OK: Tapped Previous Button");
            } else {
              int x = args.toInt();
              lvgl_port_inject_touch((int16_t)x, 86, 150);
              Serial.printf("[CLI] OK: Screen tap injected at (%d, 86)\n", x);
            }
          } else if (cmd.equalsIgnoreCase("chat") || cmd.equalsIgnoreCase("assistant")) {
            screenPowerOn();
            extern void exit_clock_breathing(void);
            exit_clock_breathing();
            if (lvgl_port_lock(200)) {
              chatBotMode(NULL);
              _ui_screen_change(&ui_Screen_Player, LV_SCR_LOAD_ANIM_OVER_TOP, 300, 0, &ui_Screen_Player_screen_init);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Navigated to AI Assistant screen");
          } else if (cmd.equalsIgnoreCase("swipe left") || cmd.equalsIgnoreCase("swipe l")) {
            screenPowerOn();
            lvgl_port_inject_swipe(450, 86, 100, 86, 300);
            Serial.println("[CLI] OK: Swiped left (450,86 -> 100,86)");
          } else if (cmd.equalsIgnoreCase("swipe right") || cmd.equalsIgnoreCase("swipe r")) {
            screenPowerOn();
            lvgl_port_inject_swipe(100, 86, 450, 86, 300);
            Serial.println("[CLI] OK: Swiped right (100,86 -> 450,86)");
          } else if (cmd.equalsIgnoreCase("swipe up") || cmd.equalsIgnoreCase("swipe u")) {
            screenPowerOn();
            extern void exit_clock_breathing(void);
            exit_clock_breathing();
            lvgl_port_inject_swipe(320, 150, 320, 20, 300);
            Serial.println("[CLI] OK: Swiped up (320,150 -> 320,20)");
          } else if (cmd.equalsIgnoreCase("swipe down") || cmd.equalsIgnoreCase("swipe d")) {
            screenPowerOn();
            lvgl_port_inject_swipe(320, 20, 320, 150, 300);
            Serial.println("[CLI] OK: Swiped down (320,20 -> 320,150)");
          } else if (cmd.startsWith("swipe ")) {
            String args = cmd.substring(6);
            args.trim();
            int x1, y1, x2, y2, dur = 300;
            int n = sscanf(args.c_str(), "%d %d %d %d %d", &x1, &y1, &x2, &y2, &dur);
            if (n >= 4) {
              screenPowerOn();
              lvgl_port_inject_swipe((int16_t)x1, (int16_t)y1, (int16_t)x2, (int16_t)y2, (uint32_t)dur);
              Serial.printf("[CLI] OK: Swiped (%d,%d -> %d,%d, dur=%dms)\n", x1, y1, x2, y2, dur);
            } else {
              Serial.println("[CLI] Usage: swipe <x1> <y1> <x2> <y2> [duration_ms] OR swipe left/right/up/down");
            }
          } else if (cmd.equalsIgnoreCase("click play") || cmd.equalsIgnoreCase("click mic")) {
            screenPowerOn();
            if (ui_Player_Button_play && lvgl_port_lock(200)) {
              lv_event_send(ui_Player_Button_play, LV_EVENT_CLICKED, NULL);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Clicked Play/MIC button");
          } else if (cmd.equalsIgnoreCase("rec") || cmd.equalsIgnoreCase("mic rec")) {
            log_i("[CLI] Starting 4-second microphone recording...");
            start_ai_voice_recording();
            Serial.println("[CLI] OK: Recording started");
          } else if (cmd.equalsIgnoreCase("rec stop") || cmd.equalsIgnoreCase("mic stop")) {
            log_i("[CLI] Stopping recording and starting playback...");
            stop_ai_voice_recording_and_process();
            Serial.println("[CLI] OK: Recording stopped & playback started");
          } else if (cmd.equalsIgnoreCase("play rec") || cmd.equalsIgnoreCase("rec play") || cmd.equalsIgnoreCase("loopback")) {
            log_i("[CLI] Playing /rec.wav...");
            mediaType = 2;
            speaker.setVolume(90);
            audio.setVolume(21);
            audio.connecttoFS(LittleFS, "/rec.wav");
          } else if (cmd.equalsIgnoreCase("screenshot") || cmd.equalsIgnoreCase("screen dump") || cmd.equalsIgnoreCase("snap")) {
            screenPowerOn();
            lvgl_port_take_screenshot();
            const uint16_t *fb = lvgl_port_get_framebuffer();
            if (!fb) {
              Serial.println("[SCREEN_ERROR] Framebuffer unavailable");
            } else {
              const uint32_t width = WAVESHARE_349_LCD_H_RES;
              const uint32_t height = WAVESHARE_349_LCD_V_RES;
              const uint32_t row_stride = ((width * 3 + 3) / 4) * 4;
              const uint32_t image_size = row_stride * height;
              const uint32_t file_size = 54 + image_size;

              Serial.printf("\n[SCREEN_START] %u %u %u\n", (unsigned)width, (unsigned)height, (unsigned)file_size);
              uint8_t bmp_hdr[54];
              memset(bmp_hdr, 0, sizeof(bmp_hdr));
              bmp_hdr[0] = 'B'; bmp_hdr[1] = 'M';
              bmp_hdr[2] = (uint8_t)(file_size);
              bmp_hdr[3] = (uint8_t)(file_size >> 8);
              bmp_hdr[4] = (uint8_t)(file_size >> 16);
              bmp_hdr[5] = (uint8_t)(file_size >> 24);
              bmp_hdr[10] = 54;
              bmp_hdr[14] = 40;
              bmp_hdr[18] = (uint8_t)(width);
              bmp_hdr[19] = (uint8_t)(width >> 8);
              bmp_hdr[20] = (uint8_t)(width >> 16);
              bmp_hdr[21] = (uint8_t)(width >> 24);
              bmp_hdr[22] = (uint8_t)(height);
              bmp_hdr[23] = (uint8_t)(height >> 8);
              bmp_hdr[24] = (uint8_t)(height >> 16);
              bmp_hdr[25] = (uint8_t)(height >> 24);
              bmp_hdr[26] = 1;
              bmp_hdr[28] = 24;
              bmp_hdr[34] = (uint8_t)(image_size);
              bmp_hdr[35] = (uint8_t)(image_size >> 8);
              bmp_hdr[36] = (uint8_t)(image_size >> 16);
              bmp_hdr[37] = (uint8_t)(image_size >> 24);

              static const char b64_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
              // Stream header b64
              char hdr_b64[80];
              int hpos = 0;
              for (int i = 0; i < 54; i += 3) {
                uint32_t b0 = bmp_hdr[i];
                uint32_t b1 = (i + 1 < 54) ? bmp_hdr[i + 1] : 0;
                uint32_t b2 = (i + 2 < 54) ? bmp_hdr[i + 2] : 0;
                uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
                hdr_b64[hpos++] = b64_table[(triple >> 18) & 0x3F];
                hdr_b64[hpos++] = b64_table[(triple >> 12) & 0x3F];
                hdr_b64[hpos++] = (i + 1 < 54) ? b64_table[(triple >> 6) & 0x3F] : '=';
                hdr_b64[hpos++] = (i + 2 < 54) ? b64_table[triple & 0x3F] : '=';
              }
              hdr_b64[hpos] = '\0';
              Serial.print("[SCREEN_B64]:");
              Serial.println(hdr_b64);

              // Stream pixel rows
              uint8_t row_buf[row_stride];
              for (int y = (int)height - 1; y >= 0; y--) {
                memset(row_buf, 0, row_stride);
                const uint16_t *src_row = fb + (y * width);
                uint8_t *dst = row_buf;
                for (uint32_t x = 0; x < width; x++) {
                  uint16_t p = src_row[x];
                  uint8_t r = (p >> 11) & 0x1F;
                  uint8_t g = (p >> 5) & 0x3F;
                  uint8_t b = p & 0x1F;
                  *dst++ = (b * 255) / 31;
                  *dst++ = (g * 255) / 63;
                  *dst++ = (r * 255) / 31;
                }
                // Send row encoded as b64 chunks
                for (uint32_t offset = 0; offset < row_stride; ) {
                  uint32_t chunk_len = (row_stride - offset > 120) ? 120 : (row_stride - offset);
                  char line[170];
                  int lpos = 0;
                  for (uint32_t i = 0; i < chunk_len; i += 3) {
                    uint32_t b0 = row_buf[offset + i];
                    uint32_t b1 = (i + 1 < chunk_len) ? row_buf[offset + i + 1] : 0;
                    uint32_t b2 = (i + 2 < chunk_len) ? row_buf[offset + i + 2] : 0;
                    uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
                    line[lpos++] = b64_table[(triple >> 18) & 0x3F];
                    line[lpos++] = b64_table[(triple >> 12) & 0x3F];
                    line[lpos++] = (i + 1 < chunk_len) ? b64_table[(triple >> 6) & 0x3F] : '=';
                    line[lpos++] = (i + 2 < chunk_len) ? b64_table[triple & 0x3F] : '=';
                  }
                  line[lpos] = '\0';
                  Serial.print("[SCREEN_B64]:");
                  Serial.println(line);
                  offset += chunk_len;
                  vTaskDelay(1);
                }
              }
              Serial.println("[SCREEN_END]");
            }
          } else if (cmd.equalsIgnoreCase("b64rec") || cmd.equalsIgnoreCase("b64dump")) {
            const uint8_t *src_buf = nullptr;
            size_t total_sz = 0;
            File f;
            if (ai_wav_buffer && ai_rec_pcm_bytes > 0) {
              src_buf = ai_wav_buffer;
              total_sz = 44 + ai_rec_pcm_bytes;
              log_i("[B64] Streaming directly from PSRAM audio buffer (%u bytes)", (unsigned)total_sz);
            } else {
              f = LittleFS.open("/rec.wav", "r");
              if (f) total_sz = f.size();
            }

            if (!src_buf && !f) {
              Serial.println("[B64_ERROR] No audio recorded yet in PSRAM or LittleFS");
            } else {
              Serial.printf("\n[B64_START] %u\n", (unsigned)total_sz);
              uint8_t raw_chunk[120];
              static const char b64_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
              size_t offset = 0;
              while (offset < total_sz) {
                int bytes_read = 0;
                if (src_buf) {
                  bytes_read = (total_sz - offset > sizeof(raw_chunk)) ? sizeof(raw_chunk) : (total_sz - offset);
                  memcpy(raw_chunk, src_buf + offset, bytes_read);
                  offset += bytes_read;
                } else {
                  bytes_read = f.read(raw_chunk, sizeof(raw_chunk));
                  if (bytes_read <= 0) break;
                  offset += bytes_read;
                }
                char line[170];
                int line_pos = 0;
                for (int i = 0; i < bytes_read; i += 3) {
                  uint32_t b0 = raw_chunk[i];
                  uint32_t b1 = (i + 1 < bytes_read) ? raw_chunk[i + 1] : 0;
                  uint32_t b2 = (i + 2 < bytes_read) ? raw_chunk[i + 2] : 0;
                  uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
                  line[line_pos++] = b64_table[(triple >> 18) & 0x3F];
                  line[line_pos++] = b64_table[(triple >> 12) & 0x3F];
                  line[line_pos++] = (i + 1 < bytes_read) ? b64_table[(triple >> 6) & 0x3F] : '=';
                  line[line_pos++] = (i + 2 < bytes_read) ? b64_table[triple & 0x3F] : '=';
                }
                line[line_pos] = '\0';
                Serial.print("[B64]:");
                Serial.println(line);
                vTaskDelay(1);
              }
              if (f) f.close();
              Serial.println("[B64_END]");
            }
          } else if (cmd.equalsIgnoreCase("click back") || cmd.equalsIgnoreCase("click return")) {
            screenPowerOn();
            if (ui_Player_Button_returnMenu && lvgl_port_lock(200)) {
              lv_event_send(ui_Player_Button_returnMenu, LV_EVENT_CLICKED, NULL);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Clicked Return to Menu button");
          } else if (cmd.equalsIgnoreCase("click loop") || cmd.equalsIgnoreCase("click mode")) {
            screenPowerOn();
            if (ui_Player_Button_RndRPT && lvgl_port_lock(200)) {
              lv_event_send(ui_Player_Button_RndRPT, LV_EVENT_CLICKED, NULL);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Clicked Loop/Mode button");
          } else if (cmd.equalsIgnoreCase("click next")) {
            screenPowerOn();
            if (ui_Player_Button_next && lvgl_port_lock(200)) {
              lv_event_send(ui_Player_Button_next, LV_EVENT_CLICKED, NULL);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Clicked Next button");
          } else if (cmd.equalsIgnoreCase("click prev")) {
            screenPowerOn();
            if (ui_Player_Button_previous && lvgl_port_lock(200)) {
              lv_event_send(ui_Player_Button_previous, LV_EVENT_CLICKED, NULL);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Clicked Previous button");
          } else if (cmd.equalsIgnoreCase("click cat") || cmd.equalsIgnoreCase("click catalog")) {
            screenPowerOn();
            if (ui_Player_Button_Catalog && lvgl_port_lock(200)) {
              lv_event_send(ui_Player_Button_Catalog, LV_EVENT_CLICKED, NULL);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Clicked Catalog button");
          } else if (cmd.startsWith("bl ")) {
            String arg = cmd.substring(3);
            arg.trim();
            screenPowerOn();
            if (arg.equalsIgnoreCase("low") || arg == "0") {
              backlight_state = 0;
              pref.begin("config", false); pref.putUChar("bl_state", 0); pref.end();
              lv_dropdown_set_selected(ui_MainMenu_Dropdown_Brightness, 0);
              setUpduty(LCD_BL_LOW);
              Serial.println("[CLI] OK: Brightness set to LOW (120)");
            } else if (arg.equalsIgnoreCase("med") || arg.equalsIgnoreCase("medium") || arg == "1") {
              backlight_state = 1;
              pref.begin("config", false); pref.putUChar("bl_state", 1); pref.end();
              lv_dropdown_set_selected(ui_MainMenu_Dropdown_Brightness, 1);
              setUpduty(LCD_BL_MED);
              Serial.println("[CLI] OK: Brightness set to MED (180)");
            } else if (arg.equalsIgnoreCase("high") || arg == "2") {
              backlight_state = 2;
              pref.begin("config", false); pref.putUChar("bl_state", 2); pref.end();
              lv_dropdown_set_selected(ui_MainMenu_Dropdown_Brightness, 2);
              setUpduty(LCD_BL_HIGH);
              Serial.println("[CLI] OK: Brightness set to HIGH (250)");
            } else if (arg.length() > 0 && isdigit(arg[0])) {
              int raw_val = arg.toInt();
              if (raw_val <= 0) {
                clock_face_active = 0;
                setUpduty(255);
                bsp_set_backlight_power(false);
                BL_OFF = true;
                Serial.println("[CLI] OK: Raw brightness PWM set to 0 (Backlight Rail Cut, breathing paused)");
              } else {
                if (raw_val > 255) raw_val = 255;
                clock_face_active = 0;
                bsp_set_backlight_power(true);
                BL_OFF = false;
                setUpduty(255 - raw_val);
                Serial.printf("[CLI] OK: Raw brightness PWM set to %d/255 (duty %d, breathing paused)\n", raw_val, 255 - raw_val);
              }
            } else {
              Serial.println("[CLI] Usage: bl low|med|high OR bl <0-255>");
            }
          } else if (cmd.startsWith("vol ")) {
            int v = cmd.substring(4).toInt();
            if (v < 0) v = 0;
            if (v > 21) v = 21;
            audioSetVolume(v);
            Serial.printf("[CLI] OK: Volume set to %d\n", v);
          } else if (cmd.equalsIgnoreCase("wifi on")) {
            wifiEnable = true;
            WiFi.mode(WIFI_STA);
            WiFi.begin();
            Serial.println("[CLI] OK: WiFi enabled");
          } else if (cmd.equalsIgnoreCase("wifi off")) {
            wifiEnable = false;
            WiFi.disconnect(false);
            WiFi.mode(WIFI_OFF);
            Serial.println("[CLI] OK: WiFi disabled");
          } else if (strncasecmp(cmd.c_str(), "wifi add ", 9) == 0) {
            String rest = cmd.substring(9);
            rest.trim();
            int spaceIdx = rest.indexOf(' ');
            if (spaceIdx > 0) {
              String ssid = rest.substring(0, spaceIdx);
              String pwd = rest.substring(spaceIdx + 1);
              ssid.trim();
              pwd.trim();
              uint8_t count = loadWifiList(wifiList);
              count = addOrUpdateWifi(ssid.c_str(), pwd.c_str(), wifiList, count);
              saveWifiList(wifiList, count);
              Serial.printf("[CLI] OK: Added WiFi network '%s'\n", ssid.c_str());
            } else {
              Serial.println("[CLI] ERROR: Usage: wifi add <SSID> <PWD>");
            }
          } else if (cmd.equalsIgnoreCase("wifi list")) {
            uint8_t count = loadWifiList(wifiList);
            Serial.printf("[CLI] Saved WiFi networks (%d):\n", count);
            for (uint8_t i = 0; i < count; i++) {
              Serial.printf("  %d: %s (RSSI: %d)\n", i, wifiList[i].ssid, wifiList[i].rssi);
            }
          } else if (cmd.equalsIgnoreCase("wifi scan")) {
            Serial.println("[CLI] Scanning WiFi networks...");
            // The radio is parked (WIFI_OFF) in clock mode; a scan fails with
            // -2 (WIFI_SCAN_FAILED) unless the interface is brought up first.
            if (WiFi.getMode() == WIFI_OFF) {
              WiFi.mode(WIFI_STA);
              vTaskDelay(pdMS_TO_TICKS(300));
            }
            int n = WiFi.scanNetworks();
            if (n < 0) {
              Serial.printf("[CLI] Scan failed (%d: %s)\n", n,
                            n == WIFI_SCAN_FAILED ? "WIFI_SCAN_FAILED" : "error");
              WiFi.scanDelete();
            } else {
              Serial.printf("[CLI] Found %d networks\n", n);
            }
            for (int i = 0; i < n; i++) {
              Serial.printf("  %d: %s (RSSI: %d, %s)\n", i, WiFi.SSID(i).c_str(), WiFi.RSSI(i),
                            WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "Open" : "Secured");
            }
            WiFi.scanDelete();
          } else if (strncasecmp(cmd.c_str(), "wifi del ", 9) == 0) {
            String ssid = cmd.substring(9);
            ssid.trim();
            uint8_t count = loadWifiList(wifiList);
            uint8_t newCount = 0;
            bool found = false;
            for (uint8_t i = 0; i < count; i++) {
              if (strcmp(wifiList[i].ssid, ssid.c_str()) != 0) {
                if (newCount != i) wifiList[newCount] = wifiList[i];
                newCount++;
              } else {
                found = true;
              }
            }
            if (found) {
              saveWifiList(wifiList, newCount);
              Serial.printf("[CLI] OK: Deleted WiFi network '%s'\n", ssid.c_str());
            } else {
              Serial.println("[CLI] ERROR: Network not found");
            }
          } else if (cmd.equalsIgnoreCase("wifi status")) {
            Serial.printf("[CLI] WiFi status: %s\n", WiFi.status() == WL_CONNECTED ? "CONNECTED" : "DISCONNECTED");
            Serial.printf("[CLI]   IP: %s\n", WiFi.localIP().toString().c_str());
            Serial.printf("[CLI]   Gateway: %s\n", WiFi.gatewayIP().toString().c_str());
            Serial.printf("[CLI]   SSID: %s\n", WiFi.SSID().c_str());
            Serial.printf("[CLI]   RSSI: %d dBm\n", WiFi.RSSI());
          } else if (cmd.equalsIgnoreCase("wifi clear")) {
            uint8_t count = 0;
            saveWifiList(wifiList, count);
            Serial.println("[CLI] OK: Cleared all saved WiFi networks");
          } else if (cmd.equalsIgnoreCase("wifi reconnect")) {
            wifi_need_connect = true;
            wifiConnect();
            Serial.println("[CLI] OK: WiFi reconnect triggered");
          } else if (cmd.equalsIgnoreCase("wifi settings")) {
            // Open Settings → Wi-Fi screen (switch to the menu screen, show the
            // config panel, select the Wi-Fi tab) and render it from live state.
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            {
              UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
              xQueueSend(ui_status_queue, &ui_msg, 100);
            }
            if (lvgl_port_lock(500)) {
              _ui_screen_change(&ui_Screen_MainMenu, LV_SCR_LOAD_ANIM_MOVE_TOP, 0, 0, &ui_Screen_MainMenu_screen_init);
              if (ui_MainMenu_Tabview_ConfigPanel) {
                lv_obj_clear_flag(ui_MainMenu_Tabview_ConfigPanel, LV_OBJ_FLAG_HIDDEN);
                lv_tabview_set_act(ui_MainMenu_Tabview_ConfigPanel, 0, LV_ANIM_OFF);
              }
              if (ui_MainMenu_Button_closeConfig) {
                lv_obj_clear_flag(ui_MainMenu_Button_closeConfig, LV_OBJ_FLAG_HIDDEN);
              }
              uiRefreshWifiPanel();
              if (ui_MainMenu_Tabpage_network) lv_obj_invalidate(ui_MainMenu_Tabpage_network);
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: Settings → WiFi screen opened");
          } else if (cmd.equalsIgnoreCase("wifi panel")) {
            // Print exactly what the Settings → Wi-Fi panel is showing right now
            if (lvgl_port_lock(500)) {
              uiRefreshWifiPanel();
              const char *st = ui_MainMenu_Label_connectStatus ? lv_label_get_text(ui_MainMenu_Label_connectStatus) : "(no label)";
              const char *opts = ui_MainMenu_Dropdown_NetworkList ? lv_dropdown_get_options(ui_MainMenu_Dropdown_NetworkList) : "";
              char sel[64] = {0};
              if (ui_MainMenu_Dropdown_NetworkList) lv_dropdown_get_selected_str(ui_MainMenu_Dropdown_NetworkList, sel, sizeof(sel));
              Serial.printf("[CLI] PANEL status=\"%s\" ssid=\"%s\" options=\"%s\" switch=%d\n",
                            st, sel, opts ? opts : "",
                            ui_MainMenu_Switch_Wifi ? (int)lv_obj_has_state(ui_MainMenu_Switch_Wifi, LV_STATE_CHECKED) : -1);
              lvgl_port_unlock();
            }
          } else if (cmd.equalsIgnoreCase("reboot")) {
            Serial.println("[CLI] OK: Rebooting ESP32-S3...");
            delay(100);
            ESP.restart();
#ifdef LAUNCHER_BUILD
          } else if (cmd.equalsIgnoreCase("launcher")) {
            // The Launcher's bootloader starts the Launcher after a power-on
            // or a deep-sleep wake, and the installed app after a soft restart.
            Serial.println("[CLI] OK: Rebooting to the Launcher...");
            delay(100);
            esp_sleep_enable_timer_wakeup(100 * 1000);
            esp_deep_sleep_start();
#endif
          } else if (cmd.equalsIgnoreCase("alarm")) {
            uint8_t a_hr = 0, a_min = 0;
            alarm_get_time(&a_hr, &a_min);
            Serial.printf("[CLI ALARM] State: %s | Time: %02d:%02d | Ringing: %s\n",
                          alarm_is_enabled() ? "ENABLED" : "DISABLED",
                          a_hr, a_min,
                          alarm_is_active() ? "YES" : "NO");
          } else if (cmd.equalsIgnoreCase("alarm on") || cmd.equalsIgnoreCase("alarm enable")) {
            alarm_set_enabled(true);
            uint8_t a_hr = 0, a_min = 0;
            alarm_get_time(&a_hr, &a_min);
            Serial.printf("[CLI ALARM] Alarm ENABLED for %02d:%02d\n", a_hr, a_min);
          } else if (cmd.equalsIgnoreCase("alarm off") || cmd.equalsIgnoreCase("alarm disable")) {
            alarm_set_enabled(false);
            Serial.println("[CLI ALARM] Alarm DISABLED");
          } else if (cmd.startsWith("alarm set ")) {
            String time_str = cmd.substring(10);
            time_str.trim();
            int colon_idx = time_str.indexOf(':');
            if (colon_idx > 0) {
              int hr = time_str.substring(0, colon_idx).toInt();
              int mn = time_str.substring(colon_idx + 1).toInt();
              alarm_set_time((uint8_t)hr, (uint8_t)mn);
              alarm_set_enabled(true);
              Serial.printf("[CLI ALARM] Alarm SET to %02d:%02d and ENABLED\n", hr, mn);
            } else {
              Serial.println("[CLI ALARM] Invalid format. Use: alarm set HH:MM (e.g. alarm set 07:30)");
            }
          } else if (cmd.equalsIgnoreCase("alarm stop") || cmd.equalsIgnoreCase("alarm snooze")) {
            alarm_stop();
            Serial.println("[CLI ALARM] Alarm stopped / dismissed");
          } else if (cmd.equalsIgnoreCase("alarm test")) {
            Serial.println("[CLI ALARM] Triggering alarm test sequence...");
            UIStatusPayload msg = { .type = STATUS_ALARM_TRIGGER };
            xQueueSend(ui_status_queue, &msg, 100);
            Serial.println("[CLI ALARM] Alarm sequence triggered! (Type 'alarm stop' to dismiss)");
          } else if (cmd.equalsIgnoreCase("web") || cmd.equalsIgnoreCase("ip")) {
            Serial.printf("[CLI WEB] Web Remote URL: http://%s/\n",
                          (WiFi.status() == WL_CONNECTED) ? WiFi.localIP().toString().c_str() : "OFFLINE (Connect WiFi first)");
          } else if (cmd.equalsIgnoreCase("mic") || cmd.equalsIgnoreCase("listen")) {
            screenPowerOn();
            if (mediaType != 2) {
              if (lvgl_port_lock(200)) {
                chatBotMode(NULL);
                lvgl_port_unlock();
              }
            }
            start_ai_voice_recording();
            Serial.println("[CLI] OK: AI Voice Recording started from ES7210 microphone");
          } else if (cmd.startsWith("ask ")) {
            String q = cmd.substring(4);
            q.trim();
            mediaType = 2; // AI Assistant mode
            UIStatusPayload p = {.type = STATUS_UPDATE_TRACK_DESC_SET};
            snprintf(p.trackDesc, sizeof(p.trackDesc), "You asked:\n%s\n\nAI: Streaming response...", q.c_str());
            xQueueSend(ui_status_queue, &p, 100);
            String enc = q;
            enc.replace(" ", "+");
            String url = String(secrets_get_ai_url()) + "?device=" + secrets_get_telemetry_table() + "&q=" + enc;
            audioPlayHOST(url.c_str(), "AI Assistant");
            Serial.printf("[CLI ASSISTANT] Query: '%s' -> Streaming AI speech audio response (HTTPS)...\n", q.c_str());
          } else if (cmd.equalsIgnoreCase("heap") || cmd.equalsIgnoreCase("ram")) {
            size_t dram_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
            size_t dram_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
            size_t dram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
            size_t dma_free = heap_caps_get_free_size(MALLOC_CAP_DMA);
            size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
            
            Serial.println("\n========== MEMORY BREAKDOWN ==========");
            Serial.printf("  Internal DRAM Free   : %6u KB (Min: %u KB, Largest Block: %u KB)\n",
                          (unsigned)(dram_free / 1024), (unsigned)(dram_min / 1024), (unsigned)(dram_largest / 1024));
            Serial.printf("  DMA-Capable DRAM Free: %6u KB\n", (unsigned)(dma_free / 1024));
            Serial.printf("  External PSRAM Free  : %6u KB (Largest Block: %u KB)\n",
                          (unsigned)(psram_free / 1024), (unsigned)(psram_largest / 1024));
            Serial.printf("  Total Usable DRAM    : %6u / 318 KB (%u%% used)\n",
                          (unsigned)((318 * 1024 - dram_free) / 1024),
                          (unsigned)((318 * 1024 - dram_free) * 100 / (318 * 1024)));
            Serial.println("======================================\n");
          } else if (cmd.equalsIgnoreCase("imu") || cmd.equalsIgnoreCase("accel")) {
            imu_reading_t imu;
            if (imu_sensor_get_latest(&imu)) {
              Serial.println("\n========== QMI8658 6-AXIS IMU ==========");
              Serial.printf("  Accel (g)   : X=%+0.3f | Y=%+0.3f | Z=%+0.3f\n", imu.ax, imu.ay, imu.az);
              Serial.printf("  Gyro (dps)  : X=%+0.2f | Y=%+0.2f | Z=%+0.2f\n", imu.gx, imu.gy, imu.gz);
              Serial.printf("  Temperature : %0.1f C\n", imu.temp_c);
              Serial.printf("  Orientation : %s (%s)\n", imu.orientation_str, imu.is_inverted ? "180 deg Inverted" : "0 deg Normal");
              Serial.printf("  Auto-Rotate : %s\n", imu_sensor_is_autorotate_enabled() ? "ENABLED" : "DISABLED");
              Serial.println("========================================\n");
            } else {
              Serial.println("[CLI IMU] Sensor unavailable or not initialized.");
            }
          } else if (cmd.equalsIgnoreCase("imu stream")) {
            Serial.println("[CLI IMU] Streaming 20 samples (press any key to stop)...");
            for (int i = 0; i < 20; i++) {
              imu_reading_t imu;
              if (imu_sensor_get_latest(&imu)) {
                Serial.printf("#%02d | Accel(g): [%+0.2f, %+0.2f, %+0.2f] | Gyro(dps): [%+0.1f, %+0.1f, %+0.1f] | %s\n",
                              i + 1, imu.ax, imu.ay, imu.az, imu.gx, imu.gy, imu.gz, imu.orientation_str);
              }
              vTaskDelay(pdMS_TO_TICKS(150));
            }
          } else if (cmd.equalsIgnoreCase("rotate 0") || cmd.equalsIgnoreCase("rotate normal")) {
            imu_sensor_force_orientation(false);
            Serial.println("[CLI IMU] Screen forced to Normal Landscape (0 deg)");
          } else if (cmd.equalsIgnoreCase("rotate 180") || cmd.equalsIgnoreCase("rotate inverted")) {
            imu_sensor_force_orientation(true);
            Serial.println("[CLI IMU] Screen forced to Inverted Landscape (180 deg)");
          } else if (cmd.equalsIgnoreCase("autorotate on")) {
            imu_sensor_set_autorotate_enabled(true);
            Serial.println("[CLI IMU] Landscape Auto-rotation ENABLED");
          } else if (cmd.equalsIgnoreCase("autorotate off")) {
            imu_sensor_set_autorotate_enabled(false);
            Serial.println("[CLI IMU] Landscape Auto-rotation DISABLED");
          } else if (cmd.equalsIgnoreCase("consent") || cmd.equalsIgnoreCase("consent status")) {
            Serial.println("\n========== CLOUD CONSENT & REGISTRATION ==========");
            Serial.printf("  Consent Decided : %s\n", secrets_has_decided_consent() ? "YES" : "NO (Pending First-Boot Modal)");
            Serial.printf("  Consent Granted : %s\n", secrets_has_cloud_consent() ? "GRANTED" : "DECLINED / OFFLINE");
            Serial.printf("  Custom INI File : %s\n", secrets_has_custom_ini() ? "ACTIVE (/secrets.ini)" : "NONE (Using Firmware Defaults)");
            Serial.printf("  Telemetry Table : %s\n", secrets_get_telemetry_table());
            Serial.printf("  Telemetry URL   : %s?table=%s\n", secrets_get_telemetry_endpoint(), secrets_get_telemetry_table());
            Serial.printf("  AI Assistant URL: %s\n", secrets_get_ai_url());
            Serial.println("===================================================\n");
          } else if (cmd.equalsIgnoreCase("consent accept")) {
            secrets_set_cloud_consent(true);
            telemetry_collect_snapshot();
            telemetry_flush_batch();
            Serial.println("[CLI CONSENT] OK: Cloud consent ACCEPTED. Telemetry ping-home sent.");
          } else if (cmd.equalsIgnoreCase("consent decline")) {
            secrets_set_cloud_consent(false);
            Serial.println("[CLI CONSENT] OK: Cloud consent DECLINED. Device operating in offline mode.");
          } else if (cmd.equalsIgnoreCase("consent reset")) {
            secrets_reset_consent();
            Serial.println("[CLI CONSENT] OK: Consent flag reset. First-boot modal will show on next boot or call 'consent modal'.");
          } else if (cmd.equalsIgnoreCase("consent modal")) {
            extern void ui_consent_modal_force_show(void);
            ui_consent_modal_force_show();
            Serial.println("[CLI CONSENT] OK: First-Boot Consent Modal displayed on screen.");
          } else if (cmd.equalsIgnoreCase("telemetry flush")) {
            Serial.println("[CLI TELEMETRY] Manually triggering telemetry batch flush...");
            telemetry_collect_snapshot();
            telemetry_flush_batch();
            Serial.println("[CLI TELEMETRY] OK: Flush batch invoked.");
          } else if (cmd.equalsIgnoreCase("lan open") || cmd.equalsIgnoreCase("lan screen")) {
            log_i("[CLI] Opening LAN Devices screen...");
            exit_clock_breathing();
            screenPowerOn();
            resetScreenOffTimer(NULL);
            UIStatusPayload ui_msg = {.type = STATUS_SCREEN_UNLOCK};
            xQueueSend(ui_status_queue, &ui_msg, 100);
            if (lvgl_port_lock(500)) {
              lan_devices_open();
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: LAN Devices screen opened");
          } else if (cmd.equalsIgnoreCase("lan close")) {
            if (lvgl_port_lock(500)) {
              lan_devices_close();
              lvgl_port_unlock();
            }
            Serial.println("[CLI] OK: LAN Devices screen closed");
          } else if (cmd.equalsIgnoreCase("lan mdns")) {
            lan_devices_mdns_debug();
          } else if (cmd.equalsIgnoreCase("lan list")) {
            Serial.println("\n========== LAN DEVICES ==========");
            Serial.printf("HA Servers (%d):\n", lan_devices_ha_server_count());
            for (int i = 0; i < lan_devices_ha_server_count(); i++) {
              const lan_ha_server_t *s = lan_devices_ha_server_get(i);
              Serial.printf("  %d: %s:%u ssl=%d token=%s\n", i, s->host, s->port,
                            s->ssl ? 1 : 0, s->refresh[0] ? "login" : (s->token[0] ? "token" : "(none)"));
            }
            Serial.printf("Agents (%d):\n", lan_devices_agent_count());
            for (int i = 0; i < lan_devices_agent_count(); i++) {
              const lan_agent_t *a = lan_devices_agent_get(i);
              Serial.printf("  %d: %s @ %s:%u%s\n", i, a->name, a->host, a->port,
                            a->base_path[0] ? (" path=" + String(a->base_path)).c_str() : "");
            }
            Serial.printf("Devices discovered: %d\n", lan_devices_count());
            for (int i = 0; i < lan_devices_count(); i++) {
              const lan_device_t *d = lan_devices_get(i);
              Serial.printf("  %d: %s [%s] %s (loc=%s, ctrl=%d)\n",
                            i, d->entity_id, d->name, d->state, d->location, d->controllable ? 1 : 0);
            }
            Serial.println("==================================\n");
          } else if (cmd.startsWith("lan add ")) {
            String rest = cmd.substring(8);
            rest.trim();
            int sp1 = rest.indexOf(' ');
            if (sp1 < 0) { Serial.println("[CLI LAN] Usage: lan add <host> <port> <token> [ssl]"); cmd = ""; continue; }
            String host = rest.substring(0, sp1);
            rest = rest.substring(sp1 + 1);
            rest.trim();
            int sp2 = rest.indexOf(' ');
            if (sp2 < 0) { Serial.println("[CLI LAN] Usage: lan add <host> <port> <token> [ssl]"); cmd = ""; continue; }
            String portStr = rest.substring(0, sp2);
            rest = rest.substring(sp2 + 1);
            rest.trim();
            int sp3 = rest.indexOf(' ');
            String token = (sp3 >= 0) ? rest.substring(0, sp3) : rest;
            bool ssl = false;
            if (sp3 >= 0) {
                String sslStr = rest.substring(sp3 + 1);
                sslStr.trim();
                ssl = sslStr.equalsIgnoreCase("ssl");
            }
            host.trim();
            portStr.trim();
            token.trim();
            uint16_t port = portStr.toInt();
            if (port == 0) port = 8123;
            lan_devices_add_ha_server(host.c_str(), port, token.c_str(), ssl);
            Serial.printf("[CLI LAN] OK: Added HA server %s:%u (ssl=%d)\n", host.c_str(), port, ssl ? 1 : 0);
          } else if (cmd.startsWith("lan login ")) {
            // lan login <host> <port> <user> <password>
            String a = cmd.substring(10); a.trim();
            String p[4]; int n = 0;
            while (n < 3) { int sp = a.indexOf(' '); if (sp < 0) break; p[n++] = a.substring(0, sp); a = a.substring(sp + 1); a.trim(); }
            if (n < 3 || !a.length()) { Serial.println("[CLI LAN] Usage: lan login <host> <port> <user> <password>"); cmd = ""; continue; }
            char err[64] = "";
            if (lan_devices_login(p[0].c_str(), (uint16_t)p[1].toInt(), p[2].c_str(), a.c_str(), false, err, sizeof(err)))
              Serial.println("[CLI LAN] OK: signed in");
            else
              Serial.printf("[CLI LAN] ERROR: %s\n", err);
          } else if (cmd.startsWith("lan agent add ")) {
            String rest = cmd.substring(14);
            rest.trim();
            int sp1 = rest.indexOf(' ');
            if (sp1 < 0) { Serial.println("[CLI LAN] Usage: lan agent add <name> <host> <port> [base_path]"); cmd = ""; continue; }
            String name = rest.substring(0, sp1);
            rest = rest.substring(sp1 + 1);
            rest.trim();
            int sp2 = rest.indexOf(' ');
            if (sp2 < 0) { Serial.println("[CLI LAN] Usage: lan agent add <name> <host> <port> [base_path]"); cmd = ""; continue; }
            String host = rest.substring(0, sp2);
            rest = rest.substring(sp2 + 1);
            rest.trim();
            int sp3 = rest.indexOf(' ');
            String portStr = (sp3 >= 0) ? rest.substring(0, sp3) : rest;
            String basePath = (sp3 >= 0) ? rest.substring(sp3 + 1) : "/api";
            host.trim();
            portStr.trim();
            name.trim();
            basePath.trim();
            uint16_t port = portStr.toInt();
            if (port == 0) port = 80;
            lan_devices_add_agent(name.c_str(), host.c_str(), port, basePath.c_str());
            Serial.printf("[CLI LAN] OK: Added agent '%s' @ %s:%u%s\n", name.c_str(), host.c_str(), port, basePath.c_str());
          } else if (cmd.equalsIgnoreCase("lan refresh")) {
            lan_devices_refresh();
            Serial.printf("[CLI LAN] OK: Refreshed. %d devices discovered.\n", lan_devices_count());
          } else if (cmd.startsWith("lan toggle ")) {
            String entityId = cmd.substring(11);
            entityId.trim();
            if (lan_devices_toggle(entityId.c_str())) {
              Serial.printf("[CLI LAN] OK: Toggled %s\n", entityId.c_str());
            } else {
              Serial.printf("[CLI LAN] ERROR: Failed to toggle %s\n", entityId.c_str());
            }
          } else if (cmd.startsWith("lan remove ")) {
            String idxStr = cmd.substring(11);
            idxStr.trim();
            int idx = idxStr.toInt();
            lan_devices_remove_ha_server(idx);
            Serial.printf("[CLI LAN] OK: Removed HA server %d\n", idx);
          } else {
            Serial.printf("[CLI] Unknown command: '%s' (type 'help')\n", cmd.c_str());
          }
          cmd = "";
        }
      } else {
        cmd += c;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}
