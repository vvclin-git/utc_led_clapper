#include "app_controller.h"

#include <Arduino.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace clapper {

namespace {

const char* resetReasonName(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON: return "power_on";
        case ESP_RST_SW: return "software";
        case ESP_RST_PANIC: return "panic";
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT: return "watchdog";
        case ESP_RST_BROWNOUT: return "brownout";
        default: return "other";
    }
}

const char* ledColorName(LedColor c) {
    switch (c) {
        case LedColor::RED: return "red";
        case LedColor::BLUE: return "blue";
        case LedColor::WHITE: return "white";
        case LedColor::GREEN:
        default:
            return "green";
    }
}

bool parseLedColor(const char* s, LedColor& out) {
    if (s == nullptr) return false;
    if (strcasecmp(s, "green") == 0 || strcasecmp(s, "g") == 0) { out = LedColor::GREEN; return true; }
    if (strcasecmp(s, "red") == 0 || strcasecmp(s, "r") == 0) { out = LedColor::RED; return true; }
    if (strcasecmp(s, "blue") == 0 || strcasecmp(s, "b") == 0) { out = LedColor::BLUE; return true; }
    if (strcasecmp(s, "white") == 0 || strcasecmp(s, "w") == 0) { out = LedColor::WHITE; return true; }
    return false;
}

const char* operatingModeName(OperatingMode m) {
    switch (m) {
        case OperatingMode::UTC: return "utc";
        case OperatingMode::TEST_SINGLE_PIXEL: return "single_pixel";
        case OperatingMode::TEST_ALL_ON: return "all_on";
        case OperatingMode::TEST_ALL_OFF: return "all_off";
        case OperatingMode::TEST_CHECKERBOARD: return "checkerboard";
        case OperatingMode::TEST_STATIC_CODE: return "static_code";
        case OperatingMode::TEST_ORIENTATION: return "orientation";
        default: return "utc";
    }
}

bool parseOperatingMode(const char* s, OperatingMode& out) {
    if (s == nullptr) return false;
    if (strcasecmp(s, "utc") == 0) { out = OperatingMode::UTC; return true; }
    if (strcasecmp(s, "single_pixel") == 0) { out = OperatingMode::TEST_SINGLE_PIXEL; return true; }
    if (strcasecmp(s, "all_on") == 0) { out = OperatingMode::TEST_ALL_ON; return true; }
    if (strcasecmp(s, "all_off") == 0) { out = OperatingMode::TEST_ALL_OFF; return true; }
    if (strcasecmp(s, "checkerboard") == 0) { out = OperatingMode::TEST_CHECKERBOARD; return true; }
    if (strcasecmp(s, "static_code") == 0) { out = OperatingMode::TEST_STATIC_CODE; return true; }
    if (strcasecmp(s, "orientation") == 0) { out = OperatingMode::TEST_ORIENTATION; return true; }
    return false;
}

bool parseSourceMode(const char* s, TimeSourceMode& out) {
    if (s == nullptr) return false;
    if (strcasecmp(s, "NTP_ONLY") == 0) { out = TimeSourceMode::NTP_ONLY; return true; }
    if (strcasecmp(s, "USB_ONLY") == 0) { out = TimeSourceMode::USB_ONLY; return true; }
    if (strcasecmp(s, "NTP_PREFERRED") == 0) { out = TimeSourceMode::NTP_PREFERRED; return true; }
    if (strcasecmp(s, "USB_PREFERRED") == 0) { out = TimeSourceMode::USB_PREFERRED; return true; }
    return false;
}

}  // namespace

void AppController::onClockEvent(const ClockEvent& ev, void* ctx) {
    auto* self = static_cast<AppController*>(ctx);
    self->logs_.logEvent(
        ev.uptime_us,
        ev.utc_valid,
        ev.utc_us,
        ev.segment_id,
        ev.type,
        ev.param1,
        ev.param2,
        ev.detail
    );
}

void AppController::onPostShow(int64_t show_end_mono_us, int64_t next_slot_mono_us, void* ctx) {
    auto* self = static_cast<AppController*>(ctx);
    self->logs_.notifyPostShowWindow(show_end_mono_us, next_slot_mono_us);
}

void AppController::begin(uint8_t led_pin, int8_t marker_pin, int8_t reset_btn_pin) {
    reset_btn_pin_ = reset_btn_pin;
    if (reset_btn_pin_ >= 0) {
        pinMode(reset_btn_pin_, INPUT_PULLUP);
    }

    mutex_ = xSemaphoreCreateMutex();
    store_.begin(cfg_, boot_id_);
    clock_.configure(toClockConfigParams(cfg_));

    const bool enable_flash = (CLAPPER_STAGE >= 2);
    logs_.begin(boot_id_, enable_flash);
    logs_.setRecordingLock(cfg_.recording_lock);
    logs_.logEvent(
        esp_timer_get_time(),
        false,
        0,
        0,
        LogEventType::BOOT,
        static_cast<int64_t>(esp_reset_reason()),
        CLAPPER_STAGE,
        resetReasonName(esp_reset_reason())
    );

    LedRuntimeConfig led_cfg{};
    led_cfg.brightness = cfg_.brightness;
    led_cfg.color = cfg_.color;
    led_cfg.rate_hz = cfg_.rate_hz;
    led_cfg.orient = toMatrixOrientation(cfg_);
    led_cfg.mode = cfg_.mode;
    led_cfg.static_code = cfg_.static_code;
    led_cfg.max_current_ma = cfg_.max_current_ma;

    scheduler_.publishClockSnapshot(clock_.snapshot());
    scheduler_.begin(led_pin, marker_pin, led_cfg, &AppController::onPostShow, this);

#if CLAPPER_STAGE >= 2
    wifi_.begin(this);
    sntp_.begin(this);
#endif

    last_missed_summary_us_ = esp_timer_get_time();
}

void AppController::housekeepingTick() {
    const int64_t now_us = esp_timer_get_time();

    if (pending_restart_ && now_us >= restart_at_mono_us_) {
        ESP.restart();
    }

    // Check BOOT button 5 s hold for Wi-Fi / AP recovery (Spec 2.1)
    if (reset_btn_pin_ >= 0) {
        if (digitalRead(reset_btn_pin_) == LOW) {
            if (btn_press_start_us_ == 0) {
                btn_press_start_us_ = now_us;
                btn_triggered_ = false;
            } else if (!btn_triggered_ && (now_us - btn_press_start_us_) >= 5000000LL) {
                btn_triggered_ = true;
                resetWifi(true);
            }
        } else {
            btn_press_start_us_ = 0;
            btn_triggered_ = false;
        }
    }

    // Advance clock state machine & push snapshot to Core 1
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    bool utc_valid = false;
    int64_t utc_us = 0;
    uint32_t seg_id = 0;
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        clock_.tick(now_us, &AppController::onClockEvent, this);
        scheduler_.publishClockSnapshot(clock_.snapshot());
        utc_valid = clock_.hasValidUtc();
        utc_us = utc_valid ? clock_.nowUtcUs(now_us) : 0;
        seg_id = clock_.segmentId();
        xSemaphoreGive(mtx);
    }

    // D18/D23: Per-minute UPDATE_MISSED summary
    if ((now_us - last_missed_summary_us_) >= 60000000LL) {
        last_missed_summary_us_ = now_us;
        const uint32_t missed = scheduler_.takeMissedWindowCount();
        if (missed > 0) {
            logs_.logEvent(
                now_us,
                utc_valid,
                utc_us,
                seg_id,
                LogEventType::UPDATE_MISSED,
                static_cast<int64_t>(missed),
                0,
                "1min"
            );
        }
    }
}

DeviceConfig AppController::getConfigCopy() const {
    DeviceConfig copy{};
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        copy = cfg_;
        xSemaphoreGive(mtx);
    }
    return copy;
}

bool AppController::verifyAdminPassword(const char* password) const {
    const DeviceConfig cfg = getConfigCopy();
    return ConfigStore::verifyAdminPassword(cfg, password);
}

bool AppController::isRecordingLocked() const {
    return logs_.isRecordingLocked();
}

void AppController::pushLedConfigLocked() {
    LedRuntimeConfig led_cfg{};
    led_cfg.brightness = cfg_.brightness;
    led_cfg.color = cfg_.color;
    led_cfg.rate_hz = cfg_.rate_hz;
    led_cfg.orient = toMatrixOrientation(cfg_);
    led_cfg.mode = cfg_.mode;
    led_cfg.static_code = cfg_.static_code;
    led_cfg.max_current_ma = cfg_.max_current_ma;
    scheduler_.pushConfig(led_cfg);
}

void AppController::fillTimeJson(JsonDocument& doc) const {
    const int64_t now_us = esp_timer_get_time();
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        const bool valid = clock_.hasValidUtc();
        const int64_t utc_us = valid ? clock_.nowUtcUs(now_us) : 0;
        char utc_iso[32] = "";
        if (valid) {
            formatUtcIsoUs(utc_us, utc_iso, sizeof(utc_iso));
        }

        doc["clock_state"] = clockStateName(clock_.state());
        doc["utc_valid"] = valid;
        doc["utc_iso"] = utc_iso;
        doc["utc_ms"] = valid ? (utc_us / 1000LL) : 0;
        doc["utc_us"] = valid ? utc_us : 0;
        doc["uptime_us"] = now_us;
        doc["segment_id"] = clock_.segmentId();
        doc["slewing"] = clock_.isSlewing();
        doc["source"] = timeSourceName(clock_.activeSource());
        doc["source_mode"] = timeSourceModeName(cfg_.source_mode);
        doc["u_sync_us"] = valid ? clock_.uSyncUs() : -1;
        doc["u_drift_us"] = valid ? clock_.uDriftUs(now_us) : -1;
        doc["u_total_us"] = valid ? clock_.uTotalUs(now_us) : -1;
        doc["holdover_elapsed_ms"] = clock_.holdoverElapsedUs(now_us) / 1000LL;
        doc["holdover_limit_s"] = computeHoldoverLimitSeconds(cfg_);
        doc["last_sync_age_s"] = clock_.lastSyncMonoUs() > 0
            ? ((now_us - clock_.lastSyncMonoUs()) / 1000000LL)
            : -1;
        doc["last_correction_us"] = clock_.lastCorrectionUs();
        doc["ntp_server_1"] = String(cfg_.ntp_server_1);
        doc["ntp_server_2"] = String(cfg_.ntp_server_2);
        doc["ntp_interval_s"] = cfg_.ntp_interval_s;
        doc["assumed_ppm"] = cfg_.assumed_ppm;
        doc["holdover_drift_budget_ms"] = cfg_.holdover_drift_budget_ms;
        doc["max_u_sync_ms"] = cfg_.max_u_sync_ms;
        xSemaphoreGive(mtx);
    }

#if CLAPPER_STAGE >= 2
    SntpStatus sntp_st{};
    sntp_.getStatus(sntp_st);
    JsonObject sntp_obj = doc["sntp"].to<JsonObject>();
    sntp_obj["syncing"] = sntp_st.sync_in_progress;
    sntp_obj["last_ok"] = sntp_st.last_sync_ok;
    sntp_obj["last_server"] = sntp_st.last_server;
    sntp_obj["last_error"] = sntp_st.last_error;
    sntp_obj["last_rtt_us"] = sntp_st.last_rtt_us;
    sntp_obj["last_u_sync_us"] = sntp_st.last_u_sync_us;
    sntp_obj["ok_count"] = sntp_st.ok_count;
    sntp_obj["fail_count"] = sntp_st.fail_count;
#endif
}

void AppController::fillLedJson(JsonDocument& doc) const {
    const DeviceConfig cfg = getConfigCopy();
    auto st = std::make_unique<LedStatsSnapshot>();
    scheduler_.readStats(*st);
    const LatenessPercentiles pct = LedScheduler::computePercentiles(*st);

    doc["brightness"] = cfg.brightness;
    doc["max_brightness"] = MAX_BRIGHTNESS;
    doc["color"] = ledColorName(cfg.color);
    doc["rate_hz"] = cfg.rate_hz;
    doc["tick_ms"] = tickMsFromRateHz(cfg.rate_hz);
    doc["serpentine"] = cfg.serpentine;
    doc["rotation_deg"] = cfg.rotation_deg_idx * 90;
    doc["mirror_x"] = cfg.mirror_x;
    doc["mirror_y"] = cfg.mirror_y;
    doc["mode"] = operatingModeName(cfg.mode);

    char hex_buf[20]{};
    std::snprintf(hex_buf, sizeof(hex_buf), "%016llX", static_cast<unsigned long long>(st->last_code));
    doc["last_code_hex"] = hex_buf;
    std::snprintf(hex_buf, sizeof(hex_buf), "%016llX", static_cast<unsigned long long>(cfg.static_code));
    doc["static_code_hex"] = hex_buf;

    doc["counter"] = st->last_counter;
    doc["displaying_utc"] = st->displaying_utc;
    doc["emitted_frames"] = st->emitted_frames;
    doc["missed_slots"] = st->missed_slots;
    doc["estimated_ma"] = st->estimated_ma;
    doc["max_current_ma"] = cfg.max_current_ma;
    doc["power_scaled"] = st->power_scaled;
    doc["last_tx_us"] = st->last_tx_us;
    doc["max_tx_us"] = st->max_tx_us;
    doc["lateness_p50_us"] = pct.p50_us;
    doc["lateness_p95_us"] = pct.p95_us;
    doc["lateness_p99_us"] = pct.p99_us;
    doc["lateness_max_us"] = pct.max_us;
    doc["lateness_samples"] = pct.sample_count;

    JsonArray px_arr = doc["preview"].to<JsonArray>();
    for (uint16_t i = 0; i < LED_COUNT; ++i) {
        uint32_t rgb24 = (static_cast<uint32_t>(st->preview_frame.px[i].r) << 16) |
                         (static_cast<uint32_t>(st->preview_frame.px[i].g) << 8) |
                         static_cast<uint32_t>(st->preview_frame.px[i].b);
        px_arr.add(rgb24);
    }
}

void AppController::fillStatusJson(JsonDocument& doc) const {
    DeviceConfig cfg = getConfigCopy();
    doc["ok"] = true;
    doc["firmware_version"] = CLAPPER_FW_VERSION;
    doc["stage"] = CLAPPER_STAGE;
    doc["device_id"] = cfg.device_id;
    doc["boot_id"] = boot_id_;
    doc["uptime_s"] = esp_timer_get_time() / 1000000LL;
    doc["reset_reason"] = resetReasonName(esp_reset_reason());
    doc["free_heap"] = ESP.getFreeHeap();
    doc["recording_lock"] = cfg.recording_lock;
    doc["default_admin_pw_in_use"] = cfg.default_admin_pw_in_use;
    doc["default_ap_pw_in_use"] = cfg.default_ap_pw_in_use;
    doc["flash_stalls"] = logs_.flashStallCount();
    doc["last_flash_write_us"] = logs_.lastFlashWriteUs();
    doc["max_flash_write_us"] = logs_.maxFlashWriteUs();
    doc["persisted_logs"] = logs_.persistedRecordCount();

    JsonDocument time_doc;
    fillTimeJson(time_doc);
    doc["time"] = time_doc.as<JsonVariant>();

    JsonDocument led_doc;
    fillLedJson(led_doc);
    doc["led"] = led_doc.as<JsonVariant>();

#if CLAPPER_STAGE >= 2
    WifiStatus wst{};
    wifi_.getStatus(wst);
    JsonObject w = doc["wifi"].to<JsonObject>();
    w["ap_enabled"] = cfg.ap_enabled;
    w["ap_active"] = wst.ap_active;
    w["ap_ssid"] = wst.ap_ssid;
    w["ap_ip"] = wst.ap_ip;
    w["ap_clients"] = wst.ap_clients;
    w["sta_connected"] = wst.sta_connected;
    w["sta_connecting"] = wst.sta_connecting;
    w["sta_ssid"] = wst.sta_ssid;
    w["sta_ip"] = wst.sta_ip;
    w["sta_rssi"] = wst.sta_rssi;
    w["last_error"] = wst.last_error;
    w["scan_in_progress"] = wst.scan_in_progress;
#endif
}

void AppController::fillConfigJson(JsonDocument& doc) const {
    DeviceConfig cfg = getConfigCopy();
    doc["schema_version"] = cfg.schema_version;
    doc["device_id"] = cfg.device_id;
    doc["recording_lock"] = cfg.recording_lock;

    JsonObject led = doc["led"].to<JsonObject>();
    led["brightness"] = cfg.brightness;
    led["color"] = ledColorName(cfg.color);
    led["rate_hz"] = cfg.rate_hz;
    led["serpentine"] = cfg.serpentine;
    led["rotation_deg"] = cfg.rotation_deg_idx * 90;
    led["mirror_x"] = cfg.mirror_x;
    led["mirror_y"] = cfg.mirror_y;
    led["mode"] = operatingModeName(cfg.mode);
    led["max_current_ma"] = cfg.max_current_ma;

    JsonObject tm = doc["time"].to<JsonObject>();
    tm["source_mode"] = timeSourceModeName(cfg.source_mode);
    tm["ntp_server_1"] = cfg.ntp_server_1;
    tm["ntp_server_2"] = cfg.ntp_server_2;
    tm["ntp_interval_s"] = cfg.ntp_interval_s;
    tm["assumed_ppm"] = cfg.assumed_ppm;
    tm["holdover_drift_budget_ms"] = cfg.holdover_drift_budget_ms;
    tm["max_u_sync_ms"] = cfg.max_u_sync_ms;

    JsonObject net = doc["wifi"].to<JsonObject>();
    net["ap_enabled"] = cfg.ap_enabled;
    net["ap_ssid"] = cfg.ap_ssid;
    // Never export passwords or admin credentials!
    JsonArray profs = net["profiles"].to<JsonArray>();
    for (size_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
        if (cfg.profiles[i].active) {
            JsonObject p = profs.add<JsonObject>();
            p["ssid"] = cfg.profiles[i].ssid;
            p["priority"] = cfg.profiles[i].priority;
            p["has_password"] = std::strlen(cfg.profiles[i].password) > 0;
        }
    }
}

void AppController::fillWifiProfilesJson(JsonDocument& doc) const {
    DeviceConfig cfg = getConfigCopy();
    doc["ok"] = true;
    doc["ap_enabled"] = cfg.ap_enabled;
    doc["ap_ssid"] = cfg.ap_ssid;
    JsonArray arr = doc["profiles"].to<JsonArray>();
    for (size_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
        if (cfg.profiles[i].active) {
            JsonObject p = arr.add<JsonObject>();
            p["ssid"] = cfg.profiles[i].ssid;
            p["priority"] = cfg.profiles[i].priority;
            p["has_password"] = std::strlen(cfg.profiles[i].password) > 0;
        }
    }
}

void AppController::fillWifiScanJson(JsonDocument& doc) const {
#if CLAPPER_STAGE >= 2
    std::vector<WifiScanEntry> entries;
    bool in_progress = false;
    bool deferred_locked = false;
    wifi_.getScanResults(entries, in_progress, deferred_locked);
    doc["ok"] = true;
    doc["in_progress"] = in_progress;
    doc["deferred_locked"] = deferred_locked || isRecordingLocked();
    JsonArray arr = doc["networks"].to<JsonArray>();
    for (auto& e : entries) {
        JsonObject o = arr.add<JsonObject>();
        o["ssid"] = e.ssid;
        o["rssi"] = e.rssi;
        o["auth"] = e.auth_mode;
        o["channel"] = e.channel;
    }
#else
    doc["ok"] = false;
    doc["error"] = "wifi_disabled_in_baseline";
#endif
}

void AppController::fillLogsJson(JsonDocument& doc, size_t limit) const {
    if (limit == 0 || limit > LOG_RAM_CAPACITY) {
        limit = LOG_RAM_CAPACITY;
    }
    std::vector<LogRecord> recs(limit);
    const size_t n = logs_.getRecentRecords(recs.data(), limit);
    doc["ok"] = true;
    doc["count"] = n;
    JsonArray arr = doc["events"].to<JsonArray>();
    for (size_t i = 0; i < n; ++i) {
        const auto& r = recs[i];
        JsonObject o = arr.add<JsonObject>();
        o["seq"] = r.seq;
        o["boot_id"] = r.boot_id;
        o["uptime_us"] = r.uptime_us;
        o["utc_valid"] = (r.flags & LOG_FLAG_UTC_VALID) != 0;
        if ((r.flags & LOG_FLAG_UTC_VALID) != 0 && r.utc_us > 0) {
            char iso[32]{};
            formatUtcIsoUs(r.utc_us, iso, sizeof(iso));
            o["utc_iso"] = iso;
            o["utc_ms"] = r.utc_us / 1000LL;
        }
        o["segment_id"] = r.segment_id;
        o["event_type"] = eventTypeName(static_cast<LogEventType>(r.event_type));
        o["param1"] = r.param1;
        o["param2"] = r.param2;
        char d[9]{};
        std::memcpy(d, r.detail, 8);
        o["detail"] = d;
    }
}

void AppController::streamLogsCsv(const std::function<void(const char*, size_t)>& writer) const {
    static constexpr char kHeader[] =
        "seq,boot_id,uptime_us,utc_iso,utc_ms,segment_id,event_type,param1,param2,detail\n";
    writer(kHeader, sizeof(kHeader) - 1);
    logs_.forEachAllRecords([&](const LogRecord& rec) {
        char line[192]{};
        const size_t n = formatRecordCsvLine(rec, line, sizeof(line) - 1);
        line[n] = '\n';
        writer(line, n + 1);
    });
}

void AppController::notifySyncAttemptStarted() {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        clock_.setSyncing(true);
        scheduler_.publishClockSnapshot(clock_.snapshot());
        xSemaphoreGive(mtx);
    }
}

void AppController::notifySyncFailed(TimeSource source, const char* detail) {
    int64_t now_us = esp_timer_get_time();
    bool utc_valid = false;
    int64_t utc_us = 0;
    uint32_t seg_id = 0;

    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        clock_.setSyncing(false);
        scheduler_.publishClockSnapshot(clock_.snapshot());
        utc_valid = clock_.hasValidUtc();
        utc_us = utc_valid ? clock_.nowUtcUs(now_us) : 0;
        seg_id = clock_.segmentId();
        xSemaphoreGive(mtx);
    }

    logs_.logEvent(
        now_us,
        utc_valid,
        utc_us,
        seg_id,
        source == TimeSource::USB ? LogEventType::USB_SYNC_FAIL : LogEventType::NTP_SYNC_FAIL,
        0,
        0,
        detail
    );
}

SyncApplyResult AppController::submitSyncSample(
    int64_t measured_utc_us,
    int64_t ref_mono_us,
    int64_t u_sync_us,
    TimeSource source,
    const char* detail
) {
    SyncApplyResult res{};
    const int64_t now_us = esp_timer_get_time();
    bool utc_valid = false;
    int64_t utc_us = 0;
    uint32_t seg_id = 0;

    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        res = clock_.applySyncSample(
            measured_utc_us,
            ref_mono_us,
            u_sync_us,
            source,
            now_us,
            &AppController::onClockEvent,
            this
        );
        scheduler_.publishClockSnapshot(clock_.snapshot());
        utc_valid = clock_.hasValidUtc();
        utc_us = utc_valid ? clock_.nowUtcUs(now_us) : 0;
        seg_id = clock_.segmentId();
        xSemaphoreGive(mtx);
    }

    const LogEventType ev_type = (source == TimeSource::USB)
        ? (res.accepted ? LogEventType::USB_SYNC_OK : LogEventType::USB_SYNC_FAIL)
        : (res.accepted ? LogEventType::NTP_SYNC_OK : LogEventType::NTP_SYNC_FAIL);

    logs_.logEvent(
        now_us,
        utc_valid,
        utc_us,
        seg_id,
        ev_type,
        res.accepted ? res.error_us : static_cast<int64_t>(res.reject_reason),
        u_sync_us,
        detail
    );
    return res;
}

SyncApplyResult AppController::injectTestOffset(int64_t delta_us) {
    SyncApplyResult res{};
    const int64_t now_us = esp_timer_get_time();
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        res = clock_.injectTestOffset(delta_us, now_us, &AppController::onClockEvent, this);
        scheduler_.publishClockSnapshot(clock_.snapshot());
        xSemaphoreGive(mtx);
    }
    return res;
}

ApiResult AppController::requestNtpSync() {
#if CLAPPER_STAGE >= 2
    sntp_.triggerSyncNow();
    return ApiResult{202, true, ""};
#else
    return ApiResult{501, false, "ntp_disabled_in_baseline"};
#endif
}

void AppController::notifyWifiConnected(const char* ssid, const char* ip, int32_t rssi) {
    const int64_t now_us = esp_timer_get_time();
    bool utc_valid = false;
    int64_t utc_us = 0;
    uint32_t seg_id = 0;
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        utc_valid = clock_.hasValidUtc();
        utc_us = utc_valid ? clock_.nowUtcUs(now_us) : 0;
        seg_id = clock_.segmentId();
        xSemaphoreGive(mtx);
    }
    logs_.logEvent(now_us, utc_valid, utc_us, seg_id, LogEventType::WIFI_CONNECTED, rssi, 0, ssid);
    (void)ip;
}

void AppController::notifyWifiDisconnected() {
    const int64_t now_us = esp_timer_get_time();
    bool utc_valid = false;
    int64_t utc_us = 0;
    uint32_t seg_id = 0;
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        clock_.notifyLinkLost(now_us, &AppController::onClockEvent, this);
        scheduler_.publishClockSnapshot(clock_.snapshot());
        utc_valid = clock_.hasValidUtc();
        utc_us = utc_valid ? clock_.nowUtcUs(now_us) : 0;
        seg_id = clock_.segmentId();
        xSemaphoreGive(mtx);
    }
    logs_.logEvent(now_us, utc_valid, utc_us, seg_id, LogEventType::WIFI_DISCONNECTED, 0, 0, "sta");
}

ApiResult AppController::applyAndSaveConfigLocked(
    const DeviceConfig& candidate,
    const char* detail,
    bool check_lock
) {
    if (check_lock && cfg_.recording_lock) {
        return ApiResult{423, false, "recording_locked"};
    }
    const ConfigValidationResult v = validateConfig(candidate);
    if (!v.valid) {
        ApiResult r{400, false, ""};
        std::snprintf(r.error, sizeof(r.error), "%s", v.message);
        return r;
    }

    cfg_ = candidate;
    clock_.configure(toClockConfigParams(cfg_));
    scheduler_.publishClockSnapshot(clock_.snapshot());
    pushLedConfigLocked();
    store_.saveConfig(cfg_, cfg_.recording_lock);

    const int64_t now_us = esp_timer_get_time();
    const bool utc_valid = clock_.hasValidUtc();
    logs_.logEvent(
        now_us,
        utc_valid,
        utc_valid ? clock_.nowUtcUs(now_us) : 0,
        clock_.segmentId(),
        LogEventType::CONFIG_CHANGED,
        0,
        0,
        detail
    );
    return ApiResult{200, true, ""};
}

ApiResult AppController::setRecordingLock(bool locked, const char* source_tag) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    bool utc_valid = false;
    int64_t utc_us = 0;
    uint32_t seg_id = 0;
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        cfg_.recording_lock = locked;
        logs_.setRecordingLock(locked);
        store_.saveRecordingLock(locked);
        if (!locked) {
            store_.flushDeferredIfAny(cfg_);
        }
        utc_valid = clock_.hasValidUtc();
        utc_us = utc_valid ? clock_.nowUtcUs(esp_timer_get_time()) : 0;
        seg_id = clock_.segmentId();
        xSemaphoreGive(mtx);
    }
    logs_.logEvent(
        esp_timer_get_time(),
        utc_valid,
        utc_us,
        seg_id,
        LogEventType::LOCK_CHANGED,
        locked ? 1 : 0,
        0,
        source_tag
    );
    return ApiResult{200, true, ""};
}

ApiResult AppController::updateLedSettings(JsonVariantConst body) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (cfg_.recording_lock) {
        xSemaphoreGive(mtx);
        return ApiResult{423, false, "recording_locked"};
    }

    DeviceConfig cand = cfg_;
    if (body["brightness"].is<int>()) {
        const int b = body["brightness"].as<int>();
        if (b < 0 || b > MAX_BRIGHTNESS) {
            xSemaphoreGive(mtx);
            return ApiResult{400, false, "brightness must be 0..64"};
        }
        cand.brightness = static_cast<uint8_t>(b);
    }
    if (body["color"].is<const char*>()) {
        if (!parseLedColor(body["color"].as<const char*>(), cand.color)) {
            xSemaphoreGive(mtx);
            return ApiResult{400, false, "invalid color"};
        }
    }
    if (body["rate_hz"].is<int>()) {
        cand.rate_hz = static_cast<uint8_t>(body["rate_hz"].as<int>());
    }
    if (body["serpentine"].is<bool>()) {
        cand.serpentine = body["serpentine"].as<bool>();
    }
    if (body["rotation_deg"].is<int>()) {
        const int rot = body["rotation_deg"].as<int>();
        if (rot != 0 && rot != 90 && rot != 180 && rot != 270) {
            xSemaphoreGive(mtx);
            return ApiResult{400, false, "rotation_deg must be 0, 90, 180, or 270"};
        }
        cand.rotation_deg_idx = static_cast<uint8_t>(rot / 90);
    }
    if (body["mirror_x"].is<bool>()) {
        cand.mirror_x = body["mirror_x"].as<bool>();
    }
    if (body["mirror_y"].is<bool>()) {
        cand.mirror_y = body["mirror_y"].as<bool>();
    }
    if (body["mode"].is<const char*>()) {
        if (!parseOperatingMode(body["mode"].as<const char*>(), cand.mode)) {
            xSemaphoreGive(mtx);
            return ApiResult{400, false, "invalid mode"};
        }
    }
    if (body["static_code_hex"].is<const char*>()) {
        const char* hex = body["static_code_hex"].as<const char*>();
        cand.static_code = std::strtoull(hex, nullptr, 16);
    }
    if (body["max_current_ma"].is<int>()) {
        const int ma = body["max_current_ma"].as<int>();
        if (ma < static_cast<int>(QUIESCENT_MA_TOTAL) || ma > static_cast<int>(MAX_CURRENT_MA)) {
            xSemaphoreGive(mtx);
            return ApiResult{400, false, "max_current_ma must be 64..500"};
        }
        cand.max_current_ma = static_cast<uint16_t>(ma);
    }
    if (body["restore_defaults"].as<bool>()) {
        cand.brightness = DEFAULT_BRIGHTNESS;
        cand.color = LedColor::GREEN;
        cand.rate_hz = 10;
        cand.serpentine = false;
        cand.rotation_deg_idx = 0;
        cand.mirror_x = false;
        cand.mirror_y = false;
        cand.mode = OperatingMode::UTC;
        cand.max_current_ma = MAX_CURRENT_MA;
    }

    const ApiResult res = applyAndSaveConfigLocked(cand, "led", true);
    xSemaphoreGive(mtx);
    return res;
}

ApiResult AppController::updateTimeSettings(JsonVariantConst body) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (cfg_.recording_lock) {
        xSemaphoreGive(mtx);
        return ApiResult{423, false, "recording_locked"};
    }

    DeviceConfig cand = cfg_;
    if (body["source_mode"].is<const char*>()) {
        if (!parseSourceMode(body["source_mode"].as<const char*>(), cand.source_mode)) {
            xSemaphoreGive(mtx);
            return ApiResult{400, false, "invalid source_mode"};
        }
    }
    if (body["ntp_server_1"].is<const char*>()) {
        std::snprintf(cand.ntp_server_1, sizeof(cand.ntp_server_1), "%s", body["ntp_server_1"].as<const char*>());
    }
    if (body["ntp_server_2"].is<const char*>()) {
        std::snprintf(cand.ntp_server_2, sizeof(cand.ntp_server_2), "%s", body["ntp_server_2"].as<const char*>());
    }
    if (body["ntp_interval_s"].is<uint32_t>()) {
        cand.ntp_interval_s = body["ntp_interval_s"].as<uint32_t>();
    }
    if (body["assumed_ppm"].is<uint32_t>()) {
        cand.assumed_ppm = body["assumed_ppm"].as<uint32_t>();
    }
    if (body["holdover_drift_budget_ms"].is<uint32_t>()) {
        cand.holdover_drift_budget_ms = body["holdover_drift_budget_ms"].as<uint32_t>();
    }
    if (body["max_u_sync_ms"].is<uint32_t>()) {
        cand.max_u_sync_ms = body["max_u_sync_ms"].as<uint32_t>();
    }

    const ApiResult res = applyAndSaveConfigLocked(cand, "time", true);
    xSemaphoreGive(mtx);
    return res;
}

ApiResult AppController::upsertWifiProfile(JsonVariantConst body) {
    const char* ssid = body["ssid"] | "";
    const char* pw = body["password"] | "";
    if (std::strlen(ssid) == 0 || std::strlen(ssid) > 32) {
        return ApiResult{400, false, "ssid must be 1..32 chars"};
    }
    if (std::strlen(pw) > 63) {
        return ApiResult{400, false, "password max 63 chars"};
    }

    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (cfg_.recording_lock) {
        xSemaphoreGive(mtx);
        return ApiResult{423, false, "recording_locked"};
    }

    DeviceConfig cand = cfg_;
    int slot = -1;
    int empty_slot = -1;
    for (int i = 0; i < static_cast<int>(MAX_WIFI_PROFILES); ++i) {
        if (cand.profiles[i].active && std::strcmp(cand.profiles[i].ssid, ssid) == 0) {
            slot = i;
            break;
        }
        if (!cand.profiles[i].active && empty_slot < 0) {
            empty_slot = i;
        }
    }
    if (slot < 0) {
        slot = empty_slot;
    }
    if (slot < 0) {
        xSemaphoreGive(mtx);
        return ApiResult{400, false, "maximum 5 Wi-Fi profiles"};
    }

    cand.profiles[slot].active = true;
    std::snprintf(cand.profiles[slot].ssid, sizeof(cand.profiles[slot].ssid), "%s", ssid);
    if (!body["keep_password"].as<bool>() || std::strlen(pw) > 0) {
        std::snprintf(cand.profiles[slot].password, sizeof(cand.profiles[slot].password), "%s", pw);
    }
    if (body["priority"].is<int>()) {
        cand.profiles[slot].priority = static_cast<uint8_t>(body["priority"].as<int>());
    } else if (slot == empty_slot) {
        cand.profiles[slot].priority = static_cast<uint8_t>(slot);
    }

    const ApiResult res = applyAndSaveConfigLocked(cand, "wifi_add", true);
    xSemaphoreGive(mtx);
    return res;
}

ApiResult AppController::deleteWifiProfile(const char* ssid) {
    if (ssid == nullptr || std::strlen(ssid) == 0) {
        return ApiResult{400, false, "missing ssid"};
    }
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (cfg_.recording_lock) {
        xSemaphoreGive(mtx);
        return ApiResult{423, false, "recording_locked"};
    }

    DeviceConfig cand = cfg_;
    bool found = false;
    for (size_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
        if (cand.profiles[i].active && std::strcmp(cand.profiles[i].ssid, ssid) == 0) {
            cand.profiles[i] = WifiProfile{};
            found = true;
            break;
        }
    }
    if (!found) {
        xSemaphoreGive(mtx);
        return ApiResult{404, false, "profile not found"};
    }

    const ApiResult res = applyAndSaveConfigLocked(cand, "wifi_del", true);
    xSemaphoreGive(mtx);
    return res;
}

ApiResult AppController::reorderWifiProfiles(JsonVariantConst body) {
    JsonArrayConst order = body["order"].as<JsonArrayConst>();
    if (order.isNull()) {
        return ApiResult{400, false, "missing order array"};
    }
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (cfg_.recording_lock) {
        xSemaphoreGive(mtx);
        return ApiResult{423, false, "recording_locked"};
    }

    DeviceConfig cand = cfg_;
    uint8_t pri = 0;
    for (JsonVariantConst item : order) {
        const char* s = item.as<const char*>();
        if (s == nullptr) continue;
        for (size_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
            if (cand.profiles[i].active && std::strcmp(cand.profiles[i].ssid, s) == 0) {
                cand.profiles[i].priority = pri++;
            }
        }
    }
    const ApiResult res = applyAndSaveConfigLocked(cand, "wifi_pri", true);
    xSemaphoreGive(mtx);
    return res;
}

ApiResult AppController::updateApSettings(JsonVariantConst body) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (cfg_.recording_lock) {
        xSemaphoreGive(mtx);
        return ApiResult{423, false, "recording_locked"};
    }

    DeviceConfig cand = cfg_;
    if (body["ap_enabled"].is<bool>()) {
        cand.ap_enabled = body["ap_enabled"].as<bool>();
    }
    if (body["ap_ssid"].is<const char*>()) {
        std::snprintf(cand.ap_ssid, sizeof(cand.ap_ssid), "%s", body["ap_ssid"].as<const char*>());
    }
    if (body["ap_password"].is<const char*>()) {
        const char* pw = body["ap_password"].as<const char*>();
        if (std::strlen(pw) > 0) {
            std::snprintf(cand.ap_password, sizeof(cand.ap_password), "%s", pw);
            cand.default_ap_pw_in_use = (std::strcmp(pw, DEFAULT_AP_PASSWORD) == 0);
        }
    }

    const ApiResult res = applyAndSaveConfigLocked(cand, "ap_cfg", true);
    xSemaphoreGive(mtx);

#if CLAPPER_STAGE >= 2
    if (res.ok) {
        wifi_.applyNetworkConfig(cand);
    }
#endif
    return res;
}

ApiResult AppController::requestWifiScan() {
#if CLAPPER_STAGE >= 2
    if (isRecordingLocked()) {
        return ApiResult{423, false, "recording_locked"};
    }
    wifi_.startAsyncScan(false);
    return ApiResult{202, true, ""};
#else
    return ApiResult{501, false, "wifi_disabled_in_baseline"};
#endif
}

ApiResult AppController::requestWifiConnect(const char* ssid) {
#if CLAPPER_STAGE >= 2
    if (isRecordingLocked()) {
        return ApiResult{423, false, "recording_locked"};
    }
    if (!wifi_.requestConnectProfile(ssid)) {
        return ApiResult{400, false, "invalid ssid"};
    }
    return ApiResult{202, true, ""};
#else
    (void)ssid;
    return ApiResult{501, false, "wifi_disabled_in_baseline"};
#endif
}

ApiResult AppController::requestWifiDisconnect() {
#if CLAPPER_STAGE >= 2
    if (isRecordingLocked()) {
        return ApiResult{423, false, "recording_locked"};
    }
    wifi_.requestDisconnectSta();
    return ApiResult{200, true, ""};
#else
    return ApiResult{501, false, "wifi_disabled_in_baseline"};
#endif
}

ApiResult AppController::importConfig(JsonVariantConst body) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (cfg_.recording_lock) {
        xSemaphoreGive(mtx);
        return ApiResult{423, false, "recording_locked"};
    }

    DeviceConfig cand = cfg_;
    if (body["device_id"].is<const char*>()) {
        std::snprintf(cand.device_id, sizeof(cand.device_id), "%s", body["device_id"].as<const char*>());
    }
    if (body["led"].is<JsonObjectConst>()) {
        JsonObjectConst led = body["led"].as<JsonObjectConst>();
        if (led["brightness"].is<int>()) cand.brightness = static_cast<uint8_t>(led["brightness"].as<int>());
        if (led["color"].is<const char*>()) parseLedColor(led["color"].as<const char*>(), cand.color);
        if (led["rate_hz"].is<int>()) cand.rate_hz = static_cast<uint8_t>(led["rate_hz"].as<int>());
        if (led["serpentine"].is<bool>()) cand.serpentine = led["serpentine"].as<bool>();
        if (led["rotation_deg"].is<int>()) cand.rotation_deg_idx = static_cast<uint8_t>(led["rotation_deg"].as<int>() / 90);
        if (led["mirror_x"].is<bool>()) cand.mirror_x = led["mirror_x"].as<bool>();
        if (led["mirror_y"].is<bool>()) cand.mirror_y = led["mirror_y"].as<bool>();
        if (led["max_current_ma"].is<int>()) cand.max_current_ma = static_cast<uint16_t>(led["max_current_ma"].as<int>());
    }
    if (body["time"].is<JsonObjectConst>()) {
        JsonObjectConst tm = body["time"].as<JsonObjectConst>();
        if (tm["source_mode"].is<const char*>()) parseSourceMode(tm["source_mode"].as<const char*>(), cand.source_mode);
        if (tm["ntp_server_1"].is<const char*>()) std::snprintf(cand.ntp_server_1, sizeof(cand.ntp_server_1), "%s", tm["ntp_server_1"].as<const char*>());
        if (tm["ntp_server_2"].is<const char*>()) std::snprintf(cand.ntp_server_2, sizeof(cand.ntp_server_2), "%s", tm["ntp_server_2"].as<const char*>());
        if (tm["ntp_interval_s"].is<uint32_t>()) cand.ntp_interval_s = tm["ntp_interval_s"].as<uint32_t>();
        if (tm["assumed_ppm"].is<uint32_t>()) cand.assumed_ppm = tm["assumed_ppm"].as<uint32_t>();
        if (tm["holdover_drift_budget_ms"].is<uint32_t>()) cand.holdover_drift_budget_ms = tm["holdover_drift_budget_ms"].as<uint32_t>();
        if (tm["max_u_sync_ms"].is<uint32_t>()) cand.max_u_sync_ms = tm["max_u_sync_ms"].as<uint32_t>();
    }
    if (body["wifi"].is<JsonObjectConst>()) {
        JsonObjectConst net = body["wifi"].as<JsonObjectConst>();
        if (net["ap_enabled"].is<bool>()) cand.ap_enabled = net["ap_enabled"].as<bool>();
        if (net["ap_ssid"].is<const char*>()) std::snprintf(cand.ap_ssid, sizeof(cand.ap_ssid), "%s", net["ap_ssid"].as<const char*>());
    }

    const ApiResult res = applyAndSaveConfigLocked(cand, "import", true);
    xSemaphoreGive(mtx);
    return res;
}

ApiResult AppController::changeAdminPassword(const char* old_pw, const char* new_pw) {
    if (old_pw == nullptr || new_pw == nullptr || std::strlen(new_pw) < 8 || std::strlen(new_pw) > 63) {
        return ApiResult{400, false, "new password must be 8..63 characters"};
    }
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (!ConfigStore::verifyAdminPassword(cfg_, old_pw)) {
        xSemaphoreGive(mtx);
        return ApiResult{401, false, "current password incorrect"};
    }

    DeviceConfig cand = cfg_;
    ConfigStore::hashAdminPassword(new_pw, cand.admin_pw_salt, cand.admin_pw_hash);
    cand.default_admin_pw_in_use = (std::strcmp(new_pw, DEFAULT_ADMIN_PASSWORD) == 0);
    // Security change allowed even if locked, or saved immediately
    const ApiResult res = applyAndSaveConfigLocked(cand, "adm_pw", false);
    xSemaphoreGive(mtx);
    return res;
}

ApiResult AppController::resetWifi(bool bypass_lock) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (!bypass_lock && cfg_.recording_lock) {
        xSemaphoreGive(mtx);
        return ApiResult{423, false, "recording_locked"};
    }
    store_.resetWifiAndEnableAp(cfg_);
    xSemaphoreGive(mtx);

#if CLAPPER_STAGE >= 2
    wifi_.applyNetworkConfig(cfg_);
#endif
    logs_.logEvent(esp_timer_get_time(), false, 0, clock_.segmentId(), LogEventType::CONFIG_CHANGED, 0, 0, "rst_wifi");
    return ApiResult{200, true, ""};
}

void AppController::scheduleRestart(bool /*factory_reset*/) {
    pending_restart_ = true;
    restart_at_mono_us_ = esp_timer_get_time() + 400000LL;
}

ApiResult AppController::restartDevice(bool bypass_lock) {
    if (!bypass_lock && isRecordingLocked()) {
        return ApiResult{423, false, "recording_locked"};
    }
    scheduleRestart(false);
    return ApiResult{202, true, ""};
}

ApiResult AppController::factoryReset(bool bypass_lock) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ApiResult{503, false, "busy"};
    }
    if (!bypass_lock && cfg_.recording_lock) {
        xSemaphoreGive(mtx);
        return ApiResult{423, false, "recording_locked"};
    }
    store_.factoryReset(cfg_);
    logs_.setRecordingLock(false);
    xSemaphoreGive(mtx);
    logs_.clearFlashLogs();
    scheduleRestart(true);
    return ApiResult{202, true, ""};
}

}  // namespace clapper
