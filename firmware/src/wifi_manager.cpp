#include "wifi_manager.h"

#if CLAPPER_STAGE >= 2

#include "app_controller.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace clapper {

namespace {

constexpr uint32_t MIN_BACKOFF_MS = 5000;
constexpr uint32_t MAX_BACKOFF_MS = 60000;
constexpr int64_t CONNECT_TIMEOUT_US = 15000000;  // 15 s

}  // namespace

void WifiManager::begin(AppController* controller) {
    controller_ = controller;
    mutex_ = xSemaphoreCreateMutex();

    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);
    WiFi.setSleep(false);

    const DeviceConfig cfg = controller_->getConfigCopy();
    applyNetworkConfig(cfg);

    TaskHandle_t handle = nullptr;
    xTaskCreatePinnedToCore(
        &WifiManager::taskEntry,
        "wifi_mgr",
        4096,
        this,
        2,
        &handle,
        0  // Core 0
    );
    task_handle_ = handle;
}

void WifiManager::startAp(const DeviceConfig& cfg) {
    if (!cfg.ap_enabled) {
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_STA);
        status_.ap_active = false;
        status_.ap_ssid[0] = '\0';
        std::snprintf(status_.ap_ip, sizeof(status_.ap_ip), "0.0.0.0");
        return;
    }

    WiFi.mode(WIFI_AP_STA);
    IPAddress ip(192, 168, 4, 1);
    IPAddress gw(192, 168, 4, 1);
    IPAddress subnet(255, 255, 255, 0);
    WiFi.softAPConfig(ip, gw, subnet);
    const bool ok = WiFi.softAP(cfg.ap_ssid, cfg.ap_password, 1, 0, 4);
    status_.ap_active = ok;
    std::snprintf(status_.ap_ssid, sizeof(status_.ap_ssid), "%s", cfg.ap_ssid);
    std::snprintf(status_.ap_ip, sizeof(status_.ap_ip), "%s", WiFi.softAPIP().toString().c_str());
}

void WifiManager::applyNetworkConfig(const DeviceConfig& cfg) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        startAp(cfg);
        next_retry_mono_us_ = 0;
        backoff_ms_ = MIN_BACKOFF_MS;
        xSemaphoreGive(mtx);
    }
}

bool WifiManager::startAsyncScan(bool recording_locked) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (recording_locked) {
            status_.scan_deferred_locked = true;
            xSemaphoreGive(mtx);
            return false;
        }
        status_.scan_deferred_locked = false;
        if (!status_.scan_in_progress) {
            WiFi.scanDelete();
            const int rc = WiFi.scanNetworks(true, true);
            status_.scan_in_progress = (rc == WIFI_SCAN_RUNNING || rc >= 0);
        }
        xSemaphoreGive(mtx);
        return true;
    }
    return false;
}

void WifiManager::getScanResults(
    std::vector<WifiScanEntry>& out,
    bool& in_progress,
    bool& deferred_locked
) const {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        out = scan_results_;
        in_progress = status_.scan_in_progress;
        deferred_locked = status_.scan_deferred_locked;
        xSemaphoreGive(mtx);
    }
}

bool WifiManager::requestConnectProfile(const char* ssid) {
    if (ssid == nullptr || std::strlen(ssid) == 0) {
        return false;
    }
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        std::snprintf(manual_target_ssid_, sizeof(manual_target_ssid_), "%s", ssid);
        manual_connect_requested_ = true;
        manual_disconnect_requested_ = false;
        next_retry_mono_us_ = 0;
        backoff_ms_ = MIN_BACKOFF_MS;
        xSemaphoreGive(mtx);
        return true;
    }
    return false;
}

void WifiManager::requestDisconnectSta() {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        manual_disconnect_requested_ = true;
        manual_connect_requested_ = false;
        WiFi.disconnect(false, false);
        status_.sta_connected = false;
        status_.sta_connecting = false;
        xSemaphoreGive(mtx);
    }
}

void WifiManager::getStatus(WifiStatus& out) const {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = status_;
        xSemaphoreGive(mtx);
    }
}

void WifiManager::attemptNextProfile(const DeviceConfig& cfg) {
    // Collect active profiles sorted by priority ascending
    std::vector<const WifiProfile*> active;
    for (size_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
        if (cfg.profiles[i].active && std::strlen(cfg.profiles[i].ssid) > 0) {
            active.push_back(&cfg.profiles[i]);
        }
    }
    if (active.empty()) {
        status_.sta_connecting = false;
        return;
    }
    std::sort(active.begin(), active.end(), [](const WifiProfile* a, const WifiProfile* b) {
        return a->priority < b->priority;
    });

    const WifiProfile* chosen = nullptr;
    if (manual_connect_requested_) {
        for (const WifiProfile* p : active) {
            if (std::strcmp(p->ssid, manual_target_ssid_) == 0) {
                chosen = p;
                break;
            }
        }
        manual_connect_requested_ = false;
    }
    if (chosen == nullptr) {
        chosen = active[next_profile_cursor_ % active.size()];
        ++next_profile_cursor_;
    }

    WiFi.disconnect(false, false);
    if (std::strlen(chosen->password) > 0) {
        WiFi.begin(chosen->ssid, chosen->password);
    } else {
        WiFi.begin(chosen->ssid);
    }
    status_.sta_connecting = true;
    std::snprintf(status_.sta_ssid, sizeof(status_.sta_ssid), "%s", chosen->ssid);
    next_retry_mono_us_ = esp_timer_get_time() + CONNECT_TIMEOUT_US;
}

void WifiManager::taskEntry(void* arg) {
    static_cast<WifiManager*>(arg)->runLoop();
}

void WifiManager::runLoop() {
    for (;;) {
        const DeviceConfig cfg = controller_->getConfigCopy();
        const int64_t now_us = esp_timer_get_time();

        bool trigger_sync = false;
        bool log_connected = false;
        bool log_disconnected = false;
        char conn_ssid[33]{};
        char conn_ip[20]{};
        int32_t conn_rssi = 0;

        SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
        if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
            // 1. Poll async Wi-Fi scan completion
            if (status_.scan_in_progress) {
                const int scan_rc = WiFi.scanComplete();
                if (scan_rc >= 0) {
                    scan_results_.clear();
                    for (int i = 0; i < scan_rc; ++i) {
                        WifiScanEntry e{};
                        std::snprintf(e.ssid, sizeof(e.ssid), "%s", WiFi.SSID(i).c_str());
                        e.rssi = WiFi.RSSI(i);
                        e.auth_mode = static_cast<uint8_t>(WiFi.encryptionType(i));
                        e.channel = WiFi.channel(i);
                        scan_results_.push_back(e);
                    }
                    WiFi.scanDelete();
                    status_.scan_in_progress = false;
                    status_.last_scan_mono_us = now_us;
                } else if (scan_rc == WIFI_SCAN_FAILED) {
                    status_.scan_in_progress = false;
                    std::snprintf(status_.last_error, sizeof(status_.last_error), "scan_failed");
                }
            }

            // 2. Refresh AP client count
            if (status_.ap_active) {
                status_.ap_clients = WiFi.softAPgetStationNum();
            }

            // 3. Check STA state
            const wl_status_t st = WiFi.status();
            const bool connected = (st == WL_CONNECTED);

            if (connected) {
                status_.sta_connected = true;
                status_.sta_connecting = false;
                status_.sta_rssi = WiFi.RSSI();
                std::snprintf(status_.sta_ssid, sizeof(status_.sta_ssid), "%s", WiFi.SSID().c_str());
                std::snprintf(status_.sta_ip, sizeof(status_.sta_ip), "%s", WiFi.localIP().toString().c_str());
                status_.last_error[0] = '\0';
                backoff_ms_ = MIN_BACKOFF_MS;

                if (!was_sta_connected_) {
                    was_sta_connected_ = true;
                    log_connected = true;
                    trigger_sync = true;
                    std::snprintf(conn_ssid, sizeof(conn_ssid), "%s", status_.sta_ssid);
                    std::snprintf(conn_ip, sizeof(conn_ip), "%s", status_.sta_ip);
                    conn_rssi = status_.sta_rssi;
                }
            } else {
                status_.sta_connected = false;
                status_.sta_ip[0] = '\0';
                status_.sta_rssi = 0;

                if (was_sta_connected_) {
                    was_sta_connected_ = false;
                    log_disconnected = true;
                    std::snprintf(status_.last_error, sizeof(status_.last_error), "sta_lost_%d", static_cast<int>(st));
                    next_retry_mono_us_ = now_us + static_cast<int64_t>(backoff_ms_) * 1000LL;
                }

                if (!manual_disconnect_requested_ && (manual_connect_requested_ || now_us >= next_retry_mono_us_)) {
                    if (st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL) {
                        std::snprintf(status_.last_error, sizeof(status_.last_error),
                                      st == WL_NO_SSID_AVAIL ? "ssid_not_found" : "auth_or_connect_failed");
                    }
                    attemptNextProfile(cfg);
                    if (status_.sta_connecting) {
                        next_retry_mono_us_ = now_us + CONNECT_TIMEOUT_US +
                                              static_cast<int64_t>(backoff_ms_) * 1000LL;
                        backoff_ms_ = std::min(backoff_ms_ * 2U, MAX_BACKOFF_MS);
                    } else {
                        next_retry_mono_us_ = now_us + 10000000LL;
                    }
                }
            }

            xSemaphoreGive(mtx);
        }

        if (log_connected) {
            controller_->notifyWifiConnected(conn_ssid, conn_ip, conn_rssi);
            if (trigger_sync) {
                controller_->requestNtpSync();
            }
        } else if (log_disconnected) {
            controller_->notifyWifiDisconnected();
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

}  // namespace clapper

#endif
