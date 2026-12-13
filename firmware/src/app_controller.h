#pragma once

#include "config_model.h"
#include "config_store.h"
#include "disciplined_clock.h"
#include "led_scheduler.h"
#include "log_manager.h"

#if CLAPPER_STAGE >= 2
#include "sntp_client.h"
#include "wifi_manager.h"
#endif

#include <ArduinoJson.h>
#include <cstdint>
#include <functional>

namespace clapper {

struct ApiResult {
    int http_status = 200;
    bool ok = true;
    char error[96] = "";
};

class AppController {
public:
    AppController() = default;

    void begin(uint8_t led_pin, int8_t marker_pin, int8_t reset_btn_pin);
    void housekeepingTick();

    DeviceConfig getConfigCopy() const;
    bool verifyAdminPassword(const char* password) const;
    bool isRecordingLocked() const;

    // Status & diagnostics serialization
    void fillStatusJson(JsonDocument& doc) const;
    void fillTimeJson(JsonDocument& doc) const;
    void fillLedJson(JsonDocument& doc) const;
    void fillConfigJson(JsonDocument& doc) const;
    void fillWifiProfilesJson(JsonDocument& doc) const;
    void fillWifiScanJson(JsonDocument& doc) const;
    void fillLogsJson(JsonDocument& doc, size_t limit) const;
    void streamLogsCsv(const std::function<void(const char*, size_t)>& writer) const;

    // Clock & sync operations
    void notifySyncAttemptStarted();
    void notifySyncFailed(TimeSource source, const char* detail);
    SyncApplyResult submitSyncSample(
        int64_t measured_utc_us,
        int64_t ref_mono_us,
        int64_t u_sync_us,
        TimeSource source,
        const char* detail
    );
    SyncApplyResult injectTestOffset(int64_t delta_us);
    ApiResult requestNtpSync();

    // Network notifications
    void notifyWifiConnected(const char* ssid, const char* ip, int32_t rssi);
    void notifyWifiDisconnected();

    // Mutating operations (respect_lock=true for web API, false for trusted USB recovery/lock)
    ApiResult setRecordingLock(bool locked, const char* source_tag);
    ApiResult updateLedSettings(JsonVariantConst body);
    ApiResult updateTimeSettings(JsonVariantConst body);
    ApiResult upsertWifiProfile(JsonVariantConst body);
    ApiResult deleteWifiProfile(const char* ssid);
    ApiResult reorderWifiProfiles(JsonVariantConst body);
    ApiResult updateApSettings(JsonVariantConst body);
    ApiResult requestWifiScan();
    ApiResult requestWifiConnect(const char* ssid);
    ApiResult requestWifiDisconnect();
    ApiResult importConfig(JsonVariantConst body);
    ApiResult changeAdminPassword(const char* old_pw, const char* new_pw);
    ApiResult resetWifi(bool bypass_lock = false);
    ApiResult restartDevice(bool bypass_lock = false);
    ApiResult factoryReset(bool bypass_lock = false);

    uint32_t bootId() const { return boot_id_; }
    LogManager& logManager() { return logs_; }

private:
    static void onClockEvent(const ClockEvent& ev, void* ctx);
    static void onPostShow(int64_t show_end_mono_us, int64_t next_slot_mono_us, void* ctx);

    void pushLedConfigLocked();
    void scheduleRestart(bool factory_reset);
    ApiResult applyAndSaveConfigLocked(const DeviceConfig& candidate, const char* detail, bool check_lock);

    uint32_t boot_id_ = 1;
    int8_t reset_btn_pin_ = 0;

    mutable void* mutex_ = nullptr;  // SemaphoreHandle_t
    DeviceConfig cfg_{};
    ConfigStore store_{};
    DisciplinedClock clock_{};
    LedScheduler scheduler_{};
    LogManager logs_{};

#if CLAPPER_STAGE >= 2
    WifiManager wifi_{};
    SntpClient sntp_{};
#endif

    int64_t last_missed_summary_us_ = 0;
    int64_t btn_press_start_us_ = 0;
    bool btn_triggered_ = false;
    bool pending_restart_ = false;
    int64_t restart_at_mono_us_ = 0;
};

}  // namespace clapper
