#include "config_store.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_system.h>
#include <mbedtls/sha256.h>

#include <cstdio>
#include <cstring>

namespace clapper {

namespace {

constexpr char NVS_NAMESPACE[] = "clapper_v1";

void bytesToHex(const uint8_t* src, size_t len, char* dst) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        dst[i * 2] = kHex[(src[i] >> 4) & 0x0F];
        dst[i * 2 + 1] = kHex[src[i] & 0x0F];
    }
    dst[len * 2] = '\0';
}

void computeSaltedSha256(const char* salt, const char* password, char hash_out[65]) {
    uint8_t digest[32]{};
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);  // SHA-256
    mbedtls_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(salt), std::strlen(salt));
    mbedtls_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(":"), 1);
    mbedtls_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(password), std::strlen(password));
    mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);
    bytesToHex(digest, sizeof(digest), hash_out);
}

void buildDefaultDeviceId(char out[32]) {
    uint8_t mac[6]{};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    std::snprintf(out, 32, "LED-Clapper-%02X%02X", mac[4], mac[5]);
}

}  // namespace

void ConfigStore::hashAdminPassword(const char* password, char salt_out[17], char hash_out[65]) {
    uint8_t raw_salt[8]{};
    esp_fill_random(raw_salt, sizeof(raw_salt));
    bytesToHex(raw_salt, sizeof(raw_salt), salt_out);
    computeSaltedSha256(salt_out, password, hash_out);
}

bool ConfigStore::verifyAdminPassword(const DeviceConfig& cfg, const char* candidate) {
    if (candidate == nullptr || std::strlen(cfg.admin_pw_salt) == 0 || std::strlen(cfg.admin_pw_hash) != 64) {
        return false;
    }
    char computed[65]{};
    computeSaltedSha256(cfg.admin_pw_salt, candidate, computed);
    // Constant-time comparison
    uint8_t diff = 0;
    for (size_t i = 0; i < 64; ++i) {
        diff |= static_cast<uint8_t>(computed[i] ^ cfg.admin_pw_hash[i]);
    }
    return diff == 0;
}

bool ConfigStore::begin(DeviceConfig& cfg_out, uint32_t& boot_id_out) {
    cfg_out = DeviceConfig{};
    buildDefaultDeviceId(cfg_out.device_id);
    std::snprintf(cfg_out.ap_ssid, sizeof(cfg_out.ap_ssid), "%s", cfg_out.device_id);
    std::snprintf(cfg_out.ap_password, sizeof(cfg_out.ap_password), "%s", DEFAULT_AP_PASSWORD);
    hashAdminPassword(DEFAULT_ADMIN_PASSWORD, cfg_out.admin_pw_salt, cfg_out.admin_pw_hash);

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        boot_id_ = 1;
        boot_id_out = boot_id_;
        return false;
    }

    boot_id_ = prefs.getUInt("boot_id", 0U) + 1U;
    prefs.putUInt("boot_id", boot_id_);
    boot_id_out = boot_id_;

    const uint16_t stored_ver = prefs.getUShort("schema_ver", 0);
    if (stored_ver == 0) {
        prefs.end();
        writeConfigInternal(cfg_out);
        return true;
    }

    cfg_out.schema_version = stored_ver;
    prefs.getString("dev_id", cfg_out.device_id, sizeof(cfg_out.device_id));
    cfg_out.brightness = prefs.getUChar("led_bright", DEFAULT_BRIGHTNESS);
    cfg_out.color = static_cast<LedColor>(prefs.getUChar("led_color", 0));
    cfg_out.rate_hz = prefs.getUChar("led_rate", 10);
    cfg_out.serpentine = prefs.getBool("led_serp", false);
    cfg_out.rotation_deg_idx = prefs.getUChar("led_rot", 0);
    cfg_out.mirror_x = prefs.getBool("led_mx", false);
    cfg_out.mirror_y = prefs.getBool("led_my", false);
    cfg_out.mode = static_cast<OperatingMode>(prefs.getUChar("led_mode", 0));
    cfg_out.static_code = prefs.getULong64("led_static", 0ULL);
    cfg_out.max_current_ma = prefs.getUShort("led_max_ma", MAX_CURRENT_MA);

    cfg_out.source_mode = static_cast<TimeSourceMode>(
        prefs.getUChar("t_mode", static_cast<uint8_t>(TimeSourceMode::NTP_PREFERRED))
    );
    prefs.getString("ntp_1", cfg_out.ntp_server_1, sizeof(cfg_out.ntp_server_1));
    prefs.getString("ntp_2", cfg_out.ntp_server_2, sizeof(cfg_out.ntp_server_2));
    cfg_out.ntp_interval_s = prefs.getUInt("ntp_int_s", 60);
    cfg_out.assumed_ppm = prefs.getUInt("ppm", 20);
    cfg_out.holdover_drift_budget_ms = prefs.getUInt("drift_ms", 10);
    cfg_out.max_u_sync_ms = prefs.getUInt("max_usync", 25);

    cfg_out.ap_enabled = prefs.getBool("ap_en", true);
    prefs.getString("ap_ssid", cfg_out.ap_ssid, sizeof(cfg_out.ap_ssid));
    prefs.getString("ap_pw", cfg_out.ap_password, sizeof(cfg_out.ap_password));
    cfg_out.default_ap_pw_in_use = prefs.getBool("ap_def_pw", true);

    for (size_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
        char k_act[12], k_ssid[12], k_pw[12], k_pri[12];
        std::snprintf(k_act, sizeof(k_act), "wp%u_a", static_cast<unsigned>(i));
        std::snprintf(k_ssid, sizeof(k_ssid), "wp%u_s", static_cast<unsigned>(i));
        std::snprintf(k_pw, sizeof(k_pw), "wp%u_p", static_cast<unsigned>(i));
        std::snprintf(k_pri, sizeof(k_pri), "wp%u_r", static_cast<unsigned>(i));
        cfg_out.profiles[i].active = prefs.getBool(k_act, false);
        if (cfg_out.profiles[i].active) {
            prefs.getString(k_ssid, cfg_out.profiles[i].ssid, sizeof(cfg_out.profiles[i].ssid));
            prefs.getString(k_pw, cfg_out.profiles[i].password, sizeof(cfg_out.profiles[i].password));
            cfg_out.profiles[i].priority = prefs.getUChar(k_pri, static_cast<uint8_t>(i));
        }
    }

    prefs.getString("adm_salt", cfg_out.admin_pw_salt, sizeof(cfg_out.admin_pw_salt));
    prefs.getString("adm_hash", cfg_out.admin_pw_hash, sizeof(cfg_out.admin_pw_hash));
    cfg_out.default_admin_pw_in_use = prefs.getBool("adm_def", true);
    cfg_out.recording_lock = prefs.getBool("rec_lock", false);

    prefs.end();

    if (!validateConfig(cfg_out).valid) {
        // Fallback safely to valid timing defaults while keeping Wi-Fi/auth
        cfg_out.brightness = DEFAULT_BRIGHTNESS;
        cfg_out.rate_hz = 10;
        cfg_out.ntp_interval_s = 60;
        cfg_out.assumed_ppm = 20;
        cfg_out.holdover_drift_budget_ms = 10;
        cfg_out.max_u_sync_ms = 25;
        cfg_out.max_current_ma = MAX_CURRENT_MA;
        cfg_out.schema_version = CONFIG_SCHEMA_VERSION;
        writeConfigInternal(cfg_out);
    }
    return true;
}

bool ConfigStore::writeConfigInternal(const DeviceConfig& cfg) {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }

    prefs.putUShort("schema_ver", CONFIG_SCHEMA_VERSION);
    prefs.putString("dev_id", cfg.device_id);
    prefs.putUChar("led_bright", cfg.brightness);
    prefs.putUChar("led_color", static_cast<uint8_t>(cfg.color));
    prefs.putUChar("led_rate", cfg.rate_hz);
    prefs.putBool("led_serp", cfg.serpentine);
    prefs.putUChar("led_rot", cfg.rotation_deg_idx);
    prefs.putBool("led_mx", cfg.mirror_x);
    prefs.putBool("led_my", cfg.mirror_y);
    prefs.putUChar("led_mode", static_cast<uint8_t>(cfg.mode));
    prefs.putULong64("led_static", cfg.static_code);
    prefs.putUShort("led_max_ma", cfg.max_current_ma);

    prefs.putUChar("t_mode", static_cast<uint8_t>(cfg.source_mode));
    prefs.putString("ntp_1", cfg.ntp_server_1);
    prefs.putString("ntp_2", cfg.ntp_server_2);
    prefs.putUInt("ntp_int_s", cfg.ntp_interval_s);
    prefs.putUInt("ppm", cfg.assumed_ppm);
    prefs.putUInt("drift_ms", cfg.holdover_drift_budget_ms);
    prefs.putUInt("max_usync", cfg.max_u_sync_ms);

    prefs.putBool("ap_en", cfg.ap_enabled);
    prefs.putString("ap_ssid", cfg.ap_ssid);
    prefs.putString("ap_pw", cfg.ap_password);
    prefs.putBool("ap_def_pw", cfg.default_ap_pw_in_use);

    for (size_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
        char k_act[12], k_ssid[12], k_pw[12], k_pri[12];
        std::snprintf(k_act, sizeof(k_act), "wp%u_a", static_cast<unsigned>(i));
        std::snprintf(k_ssid, sizeof(k_ssid), "wp%u_s", static_cast<unsigned>(i));
        std::snprintf(k_pw, sizeof(k_pw), "wp%u_p", static_cast<unsigned>(i));
        std::snprintf(k_pri, sizeof(k_pri), "wp%u_r", static_cast<unsigned>(i));
        prefs.putBool(k_act, cfg.profiles[i].active);
        if (cfg.profiles[i].active) {
            prefs.putString(k_ssid, cfg.profiles[i].ssid);
            prefs.putString(k_pw, cfg.profiles[i].password);
            prefs.putUChar(k_pri, cfg.profiles[i].priority);
        } else {
            prefs.remove(k_ssid);
            prefs.remove(k_pw);
            prefs.remove(k_pri);
        }
    }

    prefs.putString("adm_salt", cfg.admin_pw_salt);
    prefs.putString("adm_hash", cfg.admin_pw_hash);
    prefs.putBool("adm_def", cfg.default_admin_pw_in_use);
    prefs.putBool("rec_lock", cfg.recording_lock);

    prefs.end();
    deferred_save_ = false;
    return true;
}

bool ConfigStore::saveConfig(const DeviceConfig& cfg, bool recording_lock_active) {
    if (recording_lock_active) {
        // D24/D26: defer NVS writes while Recording Lock is ON
        deferred_save_ = true;
        return false;
    }
    return writeConfigInternal(cfg);
}

bool ConfigStore::saveRecordingLock(bool locked) {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        return false;
    }
    prefs.putBool("rec_lock", locked);
    prefs.end();
    return true;
}

bool ConfigStore::flushDeferredIfAny(const DeviceConfig& cfg) {
    if (!deferred_save_ || cfg.recording_lock) {
        return false;
    }
    return writeConfigInternal(cfg);
}

bool ConfigStore::resetWifiAndEnableAp(DeviceConfig& cfg) {
    cfg.ap_enabled = true;
    buildDefaultDeviceId(cfg.ap_ssid);
    std::snprintf(cfg.ap_password, sizeof(cfg.ap_password), "%s", DEFAULT_AP_PASSWORD);
    cfg.default_ap_pw_in_use = true;
    for (size_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
        cfg.profiles[i] = WifiProfile{};
    }
    return writeConfigInternal(cfg);
}

bool ConfigStore::factoryReset(DeviceConfig& cfg) {
    Preferences prefs;
    if (prefs.begin(NVS_NAMESPACE, false)) {
        prefs.clear();
        prefs.putUInt("boot_id", boot_id_);
        prefs.end();
    }
    cfg = DeviceConfig{};
    buildDefaultDeviceId(cfg.device_id);
    std::snprintf(cfg.ap_ssid, sizeof(cfg.ap_ssid), "%s", cfg.device_id);
    std::snprintf(cfg.ap_password, sizeof(cfg.ap_password), "%s", DEFAULT_AP_PASSWORD);
    hashAdminPassword(DEFAULT_ADMIN_PASSWORD, cfg.admin_pw_salt, cfg.admin_pw_hash);
    return writeConfigInternal(cfg);
}

}  // namespace clapper
