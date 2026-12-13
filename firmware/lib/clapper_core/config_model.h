#pragma once

#include "disciplined_clock.h"
#include "glyphs.h"
#include "power_budget.h"
#include "protocol.h"

#include <cstddef>
#include <cstdint>

namespace clapper {

constexpr uint16_t CONFIG_SCHEMA_VERSION = 1;
constexpr size_t MAX_WIFI_PROFILES = 5;
constexpr char DEFAULT_AP_PASSWORD[] = "clapper123";
constexpr char DEFAULT_ADMIN_PASSWORD[] = "clapper-admin";

struct WifiProfile {
    bool active = false;
    char ssid[33]{};
    char password[65]{};
    uint8_t priority = 0;  // Lower number = higher priority
};

struct DeviceConfig {
    uint16_t schema_version = CONFIG_SCHEMA_VERSION;
    char device_id[32] = "LED-Clapper-0000";

    // LED settings
    uint8_t brightness = DEFAULT_BRIGHTNESS;       // 16
    LedColor color = LedColor::GREEN;              // Green
    uint8_t rate_hz = 10;                          // 5 | 10 | 20
    bool serpentine = false;                       // Row-major default
    uint8_t rotation_deg_idx = 0;                  // 0..3
    bool mirror_x = false;
    bool mirror_y = false;
    OperatingMode mode = OperatingMode::UTC;
    uint64_t static_code = 0;
    uint16_t max_current_ma = MAX_CURRENT_MA;      // 500 mA

    // Time settings
    TimeSourceMode source_mode = TimeSourceMode::NTP_PREFERRED;
    char ntp_server_1[64] = "pool.ntp.org";
    char ntp_server_2[64] = "time.google.com";
    uint32_t ntp_interval_s = 60;                  // Spec correction: 60 s
    uint32_t assumed_ppm = 20;
    uint32_t holdover_drift_budget_ms = 10;        // D7/D25: 10 ms
    uint32_t max_u_sync_ms = 25;                   // D7/D25: 25 ms

    // Network settings
    bool ap_enabled = true;
    char ap_ssid[33] = "LED-Clapper-0000";
    char ap_password[65] = "clapper123";
    bool default_ap_pw_in_use = true;
    WifiProfile profiles[MAX_WIFI_PROFILES]{};

    // Auth & Recording Lock (D14/D15/D26/D27)
    char admin_pw_salt[17]{};                      // 16 hex chars + NUL
    char admin_pw_hash[65]{};                      // 64 hex chars (SHA-256) + NUL
    bool default_admin_pw_in_use = true;
    bool recording_lock = false;
};

struct ConfigValidationResult {
    bool valid = true;
    char message[96] = "ok";
};

uint32_t computeHoldoverLimitSeconds(const DeviceConfig& cfg);
uint32_t tickMsFromRateHz(uint8_t rate_hz);
ConfigValidationResult validateConfig(const DeviceConfig& cfg);
ClockConfigParams toClockConfigParams(const DeviceConfig& cfg);
MatrixOrientation toMatrixOrientation(const DeviceConfig& cfg);

}  // namespace clapper
