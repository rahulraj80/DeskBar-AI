## Version history

### Unreleased

Nothing unreleased.

### v2.8.5 (Build #319) — Dec 26th, 2026

- **The data partition is mounted by the label the table actually has.** The
  label was compile-time (`littlefs` for `env:deskbar-launcher`, `spiffs` for the
  default env), so a build installed into the other kind of slot could not mount
  its own data partition and **formatted it** — the old "WiFi settings vanished"
  failure, and the reason a Launcher install and a standalone install could not
  be swapped. `initLittleFS()` now asks the partition table for the `data/littlefs`
  partition that follows the running app, mounts that, falls back to the build's
  own label, and only formats a partition whose label matches the one it was
  built for.
- Built for the Launcher slot and **deliberately not published to OTA**: the
  standalone image's OTA writes to the next app slot, which on this table is
  Bruce's, and the catalogue stays at 2.8.4 so the standalone copy offers no
  update. Launcher installs have in-app OTA compiled out and are updated from the
  SD card or `update_app.py`.

### v2.8.4 (Build #314) — Dec 26th, 2026

- **The UI can no longer hang forever**: the LVGL task bumps a heartbeat on every
  loop iteration, and `ui_watchdog_tick()` — called from the beacon task every
  second and from the parked-screen tick — logs `[WATCHDOG] UI task silent for
  Ns` and restarts the board after 60 s without a beat, standing down while a
  firmware write is in flight. On 26 Dec the panel froze mid-breath at 13:21 IST
  and stayed lit at 80 MHz with the radio up for over an hour: the breathing timer
  and the radio-park timer are both LVGL timers, nothing was watching them, and
  the LVGL task is not subscribed to the task watchdog. The reboot leaves
  `prior_action = UI hang watchdog` for the next boot to report.
- **Touch reads are bounded**: the panel transfer now runs on the bus it is
  actually on (port 1 — the generic wrapper waited on port 0, the expander/IMU
  bus) with a 60 ms timeout instead of 5 s, and after 12 consecutive failures the
  panel is treated as absent for 2 s so the UI loop keeps running. A wedged
  digitiser used to cost up to five seconds per 30 ms poll, which looks exactly
  like a frozen screen.

### v2.8.0 - v2.8.3 (Dec 24th-25th, 2026)

- **Build guard for the menu cards** (tooling only, no binary change):
  `tools/check_ui_cards.py` runs before every build and fails if a climate asset
  reference reappears in `src/ui/` or in `squareline/tune_bar.spj`, if the design
  asset `squareline/assets/images/clock.png` is missing, or if the Information
  card stops pointing at `ui_img_images_clock_png`. The SquareLine project now
  references `clock.png` (same art as the compiled card) instead of the old
  `climate.png`, so a re-export can no longer rename the card back.
- **Touch wake is edge-detected, and a stuck contact can no longer hold the screen
  awake**: `WAVESHARE_349_lvgl_touch_cb` called the wake path on *every* 30 ms
  indev poll, so any contact that did not release reset `SCREEN_OFF_TIMER`,
  cleared `BL_OFF`, restored 240 MHz and brought the radio up 33 times a second.
  A 3 h phantom-contact stretch on 24 Dec measured 164 mV/h against 18 mV/h
  healthy. Now only a release -> press edge wakes, and a contact held past 30 s
  is reported as released until a genuine release re-arms it (no on-screen
  control is held that long, so real touch is unchanged).
- **A locked screen idles like the clock's dark phase**: the radio park and the
  80 MHz CPU step were both gated on `clock_face_active`, so a screen locked by
  the boot-button task on any non-clock screen kept 240 MHz and Wi-Fi up with the
  panel dark — 89 mV/h for 5.25 h on 24 Dec. The park predicate
  (`radio_park_wanted()`) is now shared, the condition is "panel parked"
  (`clock_face_active || BL_OFF`), and because `lvgl_port_task` runs no LVGL
  timers at all in that state the savers are ticked from `button_input_task`
  (`parked_screen_savers_tick()`, 2 Hz). The telemetry burst's re-park after an
  upload uses the same predicate.
- **`POST /api/battery/sync_cal` no longer runs the TLS pull inline**: it starts
  the existing 10 KB worker and answers `202` (`409` while one is running)
  instead of blocking the 8 KB web task for the whole handshake. The Power
  Profile button's worker moves to the same 10 KB stack.
- **Telemetry now records the firmware version**: every row carries `fw_ver`
  (`TUNEBAR_VERSION_STR`) and `fw_build` (`TUNEBAR_BUILD_NUM`). Until now nothing
  in telemetry identified the image a unit was running — an OTA was only visible
  as an uptime reset, and `TB_DEVICE_AUTH.fw` is filled with the literal string
  `telemetry`. The ingest auto-adds the `FW_VER`/`FW_BUILD` columns, so older
  rows read NULL.
- **Low-pack guard (tier 6)**: a full minute (6 consecutive samples) at or below **3300 mV**
  while discharging black the panel out and put the device into deep sleep. A
  30-minute wake timer only looks for a charger; if the pack is still below
  3450 mV the device goes straight back to sleep from `setup()` before LVGL, the
  panel or the radio is brought up. Keyed on measured pack volts, not the
  reported percentage, because the percentage still comes from a curve fitted to
  the previous cell. Boots normally as soon as the pack is above the recovery
  threshold (or after any real power-on/reset).
- **Economy cycle (tier 5), now enabled**: below `low_batt_v_mv` (default
  **3526 mV**) and off-charger, skip the bright hold and multiply the dark phase.
  The threshold is the 20 % point of the measured MJ1 discharge (22-24 Dec), not
  a placeholder: the voltage, never the reported percentage, decides. It is only
  right while the device is being served that curated curve — a different cell
  means re-measuring and re-pointing `low_batt_v_mv`.
- **Battery calibration is now a curated curve**: `battery_cal.php` serves an
  explicit 14-point table measured from one complete discharge
  (4.161 V -> 2.783 V over 36.2 h) to the table it was measured on, ahead of the
  anchor-based fit. That fit re-anchors every run onto the factory *LiPo* curve
  and understates half charge by ~38 points on an 18650; it stays only as the
  fallback for other packs, and the endpoint without `?table=` still answers with
  the fleet average, so no other unit's curve changes.
- **Clock and weather sync at boot and 3-hourly**: a failed SNTP poll or weather
  GET used to be permanent for the boot — the device showed `Uptime 3904s` and a
  stale weather panel until someone opened the weather page by hand. `ntp_sync()`
  now returns whether it synced, `configTime()` runs only when the UTC offset
  changes (it used to restart SNTP on every attempt, discarding the poll in
  flight), the poll window is 30 s, and the beacon loop retries every 2 min
  (backing off to 30 min) until the clock and panel are both real, then refreshes
  both every 3 h in the telemetry flush's radio window. The radio governor will
  not park the link under a sync or a weather fetch, and parks it again after —
  one window per 3 h, not a link left up.
- **Main menu: CLIMATE card renamed CLOCK** with a clock-over-cloud line icon
  drawn in the same cyan stroke, frame and 10 px label grid as the other cards
  (`assets/menu_cards/clock_card.png`, generated by
  `assets/menu_cards/make_clock_card.py`). The card still opens the clock/weather
  page.
- **Power profile API/settings**: `low_batt_econ`, `low_batt_v_mv`,
  `low_batt_dark_x` added to the Web Remote power-profile JSON and POST args, and
  persisted in NVS (`lb_econ`, `lb_vmv`, `lb_darkx`).
- **Docs corrected**: `guide.md` claimed Wi-Fi `PS_MIN_MODEM` when idle; the
  firmware sets `WIFI_PS_NONE` on connect and parks the radio instead. Measured
  figures updated again from the finished run: 36.2 h, ~96 mA, ~356 mW at the
  cell (the 97 mA / ~325 mW estimate came from extrapolating a flat plateau).

### 2.7.0 (Nov 11th, 2026)
- **LAN Devices app** (Main Menu, between AI VOICE and SYSTEM): Home Assistant discovery via mDNS, **username/password sign-in** (login flow; only a refresh token is stored), room-grouped device list from a single `/api/template` call, per-device toggles, per-server status, generic HTTP agents, and `lan ...` serial CLI.
- **New menu tile** matching the other app cards (blue accent) and a **422 px sign-in keyboard** with taller key rows, a shorter bottom row, evenly spaced symbols layout and a show/hide-password eye button.
- **Stability**: all network work and mDNS now run on background tasks (no UI freezes or laggy keys); list rebuilds are deferred out of button handlers; LAN screen lifetime guards; serial CLI stack raised to 12 KB.
- **Root cause of random crashes / resets to the clock**: `setup()`, the OTA boot toast and the network task touched LVGL without holding the LVGL lock, corrupting LVGL's heap at boot. All now lock; a `esp32-s3-devkitc1-n16r8-lockcheck` debug build reports any unlocked LVGL call.
- **OTA catalog repaired**: the feed pointed at pruned binaries (v2.6.9–v2.6.11 were published without version bumps). `publish_ota.py` now refuses a publish whose `version.h`/catalog entry don't match and drops catalog entries for pruned binaries.

### 2.5.1 (Oct 17th, 2026)
- **Visual Hierarchy Refinement**: Exchanged the positions of the countdown renewal timer and "30-DAY ACCESS" badge in the Cloud & PIN setup modal:
  - Countdown timer `(%02us)` placed on the sub-header row beside `"WEB ACCESS CODE:"`.
  - `"30-DAY ACCESS"` badge placed beside the prominent 20pt web access code.

### 2.5.0 (Oct 17th, 2026)
- **Two-Column Cloud & PIN Setup Modal**:
  - Expanded dialog card to 624x160 with clean two-column division and vertical separator.
  - Left column: 4 interactive PIN digits + large target table badge (`TABLE: TB_<hash>`).
  - Right column: Large prominent 20pt cyan web access code `[ xxx xxx ]` with countdown timer and privacy guarantee.
  - Side-by-side action buttons: `CONFIRM & CONNECT` (emerald) and `STAY OFFLINE` (amber).
- **Radio Screen Real-Time Stream Quality Telemetry**:
  - Top-row telemetry beside station index (`1 of 10`): Audio Bitrate (`128k`), Download Speed (`DL: 128k`), and PSRAM Buffer Percentage (`BUF: 92%`).
  - Dynamic buffer color-coding: Green ($\ge 50\%$), Amber ($20-49\%$), Red ($< 20\%$) to indicate stream health and assist users in avoiding stuttering stations.

### 2.4.0 (Oct 17th, 2026)
- **Dynamic TOTP Hardware Cloud Authentication**:
  - Hardware-bound 6-digit rolling TOTP code generated on-device with SHA-256 HMAC and countdown timer.
  - Implemented `TB_DEVICE_AUTH` registry table with automated table provisioning on backend.
  - Interactive TOTP challenge modal on `telemetry.php` and `graph.php` issuing 30-day encrypted authenticated browser sessions.
- **Oracle Autonomous DB Scalability**: Verified PGA/SGA memory allocation and cloud tablespace integrity for high-concurrency fleet telemetry.

### 2.3.7 (Oct 17th, 2026)
- **Audio Continuity & SD Card Stability**: Fixed audio dropouts during clock PWM breathing transitions and resolved FATFS PSRAM DMA bounce buffer contention during SD card playback.

### 2.3.5 (Oct 17th, 2026)
- **Async Cloud Battery Calibration Sync**: Offloaded cloud battery discharge curve synchronization to dedicated FreeRTOS background task with live pull timestamp feedback.

### 2.3.4 (Oct 17th, 2026)
- **Fine-Grained Backlight Control**: Added fine-grained backlight stepping below 100 PWM, refreshed utility icons, and scrollable power profile manager.

### 2.0.5 (Oct 13th, 2026)
- **Throttled Stream Replacement**: Replaced server-throttled web streams with high-bandwidth CDN alternatives (Bombay Beats to regional load balancer, added Radio Paradise Rock, RdMix Classic Rock, and Radio Caroline 259).
- **Buffer Standardization**: Standardized audio prebuffering to 64 KB across all stations.
- **Safe Serial Monitor Tooling**: Implemented non-resetting serial CLI & framebuffer capture script (`safe_serial_monitor.py`) eliminating unexpected hardware resets.

### 2.0.4 (Oct 13th, 2026)
- **Buffer Underflow & Recovery Telemetry**: Added deep telemetry tracking and automated recovery callbacks on stream starve.

### 2.0.3 (Oct 13th, 2026)
- **PSRAM Webstream Prebuffering**: Increased webstream prebuffer to 256 KB in PSRAM to eliminate stutter on 256 kbps radio stations.

### 2.0.2 (Oct 13th, 2026)
- **gTTS Speech Fallback**: Added speech synthesis fallback and eliminated UI freeze when Edge-TTS audio returns empty or fails.

### 2.0.1 (Oct 13th, 2026)
- **AI Authentication Guard**: Fixed AI assistant device authentication headers and restricted status handling against device registry.

### 2.0.0 (Oct 13th, 2026)
- **Major Architecture Rewrite**: Re-architected versioning, security consent models, and accessibility features.

### 1.3.0 (Oct 12th, 2026)
- **Interactive Security PIN Setup**: First-boot 4-digit Master PIN configuration with hardware TRNG default (`esp_random()`).
- **Masked Protection & Erase**: Added masked PIN UI protection and OTA secrets erase workflow.

### 1.2.9 (Oct 12th, 2026)
- **First-Boot Registration Modal**: Full-screen community cloud consent dialog, telemetry unblocking, initial ping-home, and web remote secrets manager.

### 1.2.8 (Oct 12th, 2026)
- **4-Row Orientations & Precision Shelf Level**: Added 4-row named posture tracking, dynamic wireframe, and dynamic release catalog pipeline.

### 1.2.7 (Oct 12th, 2026)
- **Tactical UI Glyphs & Vector Refinements**: Refined Spirit Level tactical UI glyphs, slider tracks, and calibration badges.

- **Procedural LVGL Vector Themes**: Replaced 8 heavy bitmap backgrounds with procedural LVGL vector gradients and styles, slashing flash consumption from 6.44MB to 4.06MB (2.21MB flash freed).
- **Dynamic Multi-Repo Firmware OTA Engine**: Replaced static mock release tables with dynamic HTTPS catalog query (`firmware_catalog.json` and `approved_repos.json`) calculating actual binary sizing directly from integer byte counts.
- **On-Device Version Stepper & GitHub Binary Probing**: Step through any historical release; queries GitHub directly with HTTP HEAD if not present in the curated catalog.
- **3-Panel Spirit Level App with 8-Step Calibration**: Bullseye bubble reticle, calibrated IMU telemetry with configurable tolerance, custom named orientation presets, and 8-step guided calibration wizard persisting bias to NVS and synchronizing with display auto-rotation.
- **Battery Safety Interlock**: Firmware flash strictly blocked below 70% battery unless actively connected to USB charger.
- **Clock Breathing & Wi-Fi Power Save**: 10s rhythm (5.0s black, 1.5s fade in, 2.0s hold high, 1.5s fade out) with Wi-Fi modem sleep saving ~50mA quiescent current.
- **10-Second Breathing Cycle with 5-Second Full Black**: Implemented exact 10s rhythm: 5.0s `FULL_BLACK` (0% PWM), 1.5s `FADE_IN` (90 $\to$ ceiling), 2.0s `HOLD_HIGH` (at ceiling), 1.5s `FADE_OUT` (ceiling $\to$ 90 $\to$ full black).
- **FreeRTOS LVGL Timer Freeze Fix**: Prevented `BL_OFF` from being asserted during breathing dark phase, guaranteeing LVGL timers run continuously without locking the screen dark.
- **Clock Sleep Lock Guard in `xtask.h`**: Prevented idle timeout from triggering `screenPowerOff()` on the Nixie Clock screen; idleness safely returns to ambient breathing.
- **Continuous Wi-Fi in Clock Mode**: Kept Wi-Fi online during clock breathing so Web Remote and LAN OTA updates remain accessible without requiring screen wake.
- **Continuous Battery Beacon**: `[BEACON]` logs real-time voltage and percentage (`Batt: 4.12V (91%)`) on every broadcast for automated discharge telemetry.
- **CLI `bl` Robustness**: Added digit checks for raw PWM argument parsing to avoid accidental screen sleep on invalid input.

### 1.2.4 (Oct 11th, 2026)
- **QMI8658 6-Axis IMU & Landscape Auto-Rotation**: Full integration of onboard accelerometer & gyroscope on shared I2C bus.
- **Strict Landscape Auto-Rotation**: Dynamically auto-rotates display between $0^\circ$ Normal Landscape and $180^\circ$ Inverted Landscape with 350ms hysteresis debounce filtering; locks and ignores portrait and flat positions.
- **Synchronized Coordinate Mapping**: Synchronous 180° inversion for AXS15231B touch driver and `/api/screenshot` BMP framebuffer dumping.
- **Orientation as User Interaction**: Physical flipping/rotation wakes display to full active brightness (`Low: 120`, `Med: 180`, `High: 250`), activates the AP3032 boost backlight rail, pauses clock breathing, and arms a 15-second inactivity timeout before breathing cycle re-engages.
- **Vintage Nixie Tube Breathing Engine**: Enforced hardware floor of 90/255 PWM to maintain a warm vacuum tube glow without going black. Ramps smoothly between 90 and `max_bl` (120/180/250) without cutting the boost power rail.
- **CLI Scale of 255**: `bl <0-255>` sets raw PWM duty directly on a scale of 255 with automatic breathing pause for inspection.
- **Web Remote Card 10: Firmware OTA Update**: Direct browser-based `firmware.bin` multipart file upload via `/api/update` with live percentage progress bar and automatic reboot.
- **Web Remote REST API & SSE Streaming**: Added `/api/imu` and `/api/imu/stream` endpoints for real-time 6-axis motion telemetry, manual orientation control, and SSE live streaming.
- **Diagnostics & Monitoring Tools**: Added `log_breathing_120m.py` for continuous 120-minute discharge logging and `monitor_accel.py` for live terminal motion streaming.

### 1.2.3 (Oct 8th, 2026)
- Fix Settings -> Music SD Card scan crash: added null guards for cross-screen UI widgets.
- Fix directory recursion stack canary overflow by moving path buffers to PSRAM.
- Added O(1) Fast Seek PSRAM Track Offset Table (0ms track access, 0 bytes DRAM).
- Added graceful failure handling when SD card is not present or unmounted.
- Improved playback display with instant clean track title extraction and continuous autoplay queue.

### 1.2.2 (June 17th, 2026)
- Fix RTC return wrong data make app crash for sometime.
- Fix random play the same sequence.
- Stability improved

### 1.2.1 (Feb 10th, 2026)
- Wrong path audio files indexing function fixed

### 1.2.0 (Jan 25th, 2026)
- First release

https://www.youtube.com/watch?v=7HEO5P5ezfM
