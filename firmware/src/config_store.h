#pragma once

#include "config_model.h"

#include <cstdint>

namespace clapper {

class ConfigStore {
public:
    ConfigStore() = default;

    // Loads configuration from NVS, initializes defaults & device ID if missing, increments boot_id.
    bool begin(DeviceConfig& cfg_out, uint32_t& boot_id_out);

    // Persists full configuration to NVS. If locked is true, returns false and marks deferred.
    bool saveConfig(const DeviceConfig& cfg, bool recording_lock_active);

    // Always persists recording_lock flag immediately (even when locking/unlocking).
    bool saveRecordingLock(bool locked);

    // Flushes any deferred save once Recording Lock is turned off.
    bool flushDeferredIfAny(const DeviceConfig& cfg);

    // Clears Wi-Fi STA profiles and resets AP to enabled default.
    bool resetWifiAndEnableAp(DeviceConfig& cfg);

    // Erases entire NVS namespace and restores factory defaults.
    bool factoryReset(DeviceConfig& cfg);

    // Password hashing & verification (salted SHA-256)
    static void hashAdminPassword(const char* password, char salt_out[17], char hash_out[65]);
    static bool verifyAdminPassword(const DeviceConfig& cfg, const char* candidate);

private:
    bool writeConfigInternal(const DeviceConfig& cfg);

    uint32_t boot_id_ = 1;
    bool deferred_save_ = false;
};

}  // namespace clapper
