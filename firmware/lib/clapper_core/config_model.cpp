#include "config_model.h"

#include <cstdio>
#include <cstring>

namespace clapper {

uint32_t computeHoldoverLimitSeconds(const DeviceConfig& cfg) {
    if (cfg.assumed_ppm == 0) {
        return 0;
    }
    return (cfg.holdover_drift_budget_ms * 1000U) / cfg.assumed_ppm;
}

uint32_t tickMsFromRateHz(uint8_t rate_hz) {
    switch (rate_hz) {
        case 5: return 200U;
        case 20: return 50U;
        case 50: return 20U;
        case 10:
        default:
            return 100U;
    }
}

ConfigValidationResult validateConfig(const DeviceConfig& cfg) {
    ConfigValidationResult res{};

    auto fail = [&](const char* msg) {
        res.valid = false;
        std::snprintf(res.message, sizeof(res.message), "%s", msg);
        return res;
    };

    if (cfg.brightness > MAX_BRIGHTNESS) {
        return fail("brightness must be between 0 and 64");
    }
    if (cfg.rate_hz != 5 && cfg.rate_hz != 10 && cfg.rate_hz != 20 && cfg.rate_hz != 50) {
        return fail("rate_hz must be 5, 10, 20, or 50");
    }
    if (static_cast<uint8_t>(cfg.color) > static_cast<uint8_t>(LedColor::WHITE)) {
        return fail("invalid LED color");
    }
    if (cfg.rotation_deg_idx > 3) {
        return fail("rotation_deg_idx must be 0..3");
    }
    if (cfg.max_current_ma < QUIESCENT_MA_TOTAL || cfg.max_current_ma > MAX_CURRENT_MA) {
        return fail("max_current_ma must be between 64 and 500");
    }
    if (cfg.assumed_ppm < 1 || cfg.assumed_ppm > 500) {
        return fail("assumed_ppm must be between 1 and 500");
    }
    if (cfg.holdover_drift_budget_ms < 1 || cfg.holdover_drift_budget_ms > 1000) {
        return fail("holdover_drift_budget_ms must be between 1 and 1000");
    }
    if (cfg.max_u_sync_ms < 1 || cfg.max_u_sync_ms > 100) {
        return fail("max_u_sync_ms must be between 1 and 100");
    }

    const uint32_t holdover_limit_s = computeHoldoverLimitSeconds(cfg);
    if (cfg.ntp_interval_s < 10) {
        return fail("ntp_interval_s must be at least 10 s");
    }
    if (cfg.ntp_interval_s * 2U >= holdover_limit_s) {
        return fail("ntp_interval_s must be less than half of holdover limit");
    }

    if (std::strlen(cfg.ntp_server_1) == 0) {
        return fail("primary NTP server cannot be empty");
    }

    const size_t ap_ssid_len = std::strlen(cfg.ap_ssid);
    if (ap_ssid_len == 0 || ap_ssid_len > 32) {
        return fail("ap_ssid must be 1..32 characters");
    }
    const size_t ap_pw_len = std::strlen(cfg.ap_password);
    if (ap_pw_len < 8 || ap_pw_len > 63) {
        return fail("ap_password must be 8..63 characters");
    }

    for (size_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
        if (cfg.profiles[i].active) {
            const size_t ssid_len = std::strlen(cfg.profiles[i].ssid);
            if (ssid_len == 0 || ssid_len > 32) {
                return fail("Wi-Fi profile SSID must be 1..32 characters");
            }
        }
    }

    return res;
}

ClockConfigParams toClockConfigParams(const DeviceConfig& cfg) {
    ClockConfigParams p{};
    p.source_mode = cfg.source_mode;
    p.slew_threshold_us = 20000;
    p.slew_max_ppm = 500;
    p.step_blank_us = 1000000;
    p.max_u_sync_us = static_cast<int64_t>(cfg.max_u_sync_ms) * 1000LL;
    p.holdover_drift_budget_us = static_cast<int64_t>(cfg.holdover_drift_budget_ms) * 1000LL;
    p.assumed_ppm = cfg.assumed_ppm;
    p.ntp_interval_s = cfg.ntp_interval_s;
    return p;
}

MatrixOrientation toMatrixOrientation(const DeviceConfig& cfg) {
    MatrixOrientation o{};
    o.serpentine = cfg.serpentine;
    o.rotation_deg_idx = cfg.rotation_deg_idx;
    o.mirror_x = cfg.mirror_x;
    o.mirror_y = cfg.mirror_y;
    return o;
}

}  // namespace clapper
