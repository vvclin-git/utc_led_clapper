#pragma once

#include "config_model.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace clapper {

class AppController;

struct WifiScanEntry {
    char ssid[33]{};
    int32_t rssi = 0;
    uint8_t auth_mode = 0;
    int32_t channel = 0;
};

struct WifiStatus {
    bool ap_active = false;
    char ap_ssid[33]{};
    char ap_ip[20]{};
    uint8_t ap_clients = 0;

    bool sta_connected = false;
    bool sta_connecting = false;
    char sta_ssid[33]{};
    char sta_ip[20]{};
    int32_t sta_rssi = 0;
    char last_error[48]{};

    bool scan_in_progress = false;
    bool scan_deferred_locked = false;
    int64_t last_scan_mono_us = 0;
};

class WifiManager {
public:
    WifiManager() = default;

    void begin(AppController* controller);
    void applyNetworkConfig(const DeviceConfig& cfg);

    // Async scan: returns false if blocked by Recording Lock (D26).
    bool startAsyncScan(bool recording_locked);
    void getScanResults(std::vector<WifiScanEntry>& out, bool& in_progress, bool& deferred_locked) const;

    bool requestConnectProfile(const char* ssid);
    void requestDisconnectSta();

    void getStatus(WifiStatus& out) const;

private:
    static void taskEntry(void* arg);
    void runLoop();
    void startAp(const DeviceConfig& cfg);
    void attemptNextProfile(const DeviceConfig& cfg);

    AppController* controller_ = nullptr;
    void* task_handle_ = nullptr;
    mutable void* mutex_ = nullptr;

    WifiStatus status_{};
    std::vector<WifiScanEntry> scan_results_{};

    bool was_sta_connected_ = false;
    bool manual_connect_requested_ = false;
    char manual_target_ssid_[33]{};
    bool manual_disconnect_requested_ = false;
    int64_t next_retry_mono_us_ = 0;
    uint32_t backoff_ms_ = 5000;
    size_t next_profile_cursor_ = 0;
};

}  // namespace clapper
