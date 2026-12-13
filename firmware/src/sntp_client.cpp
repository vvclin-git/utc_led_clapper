#include "sntp_client.h"

#if CLAPPER_STAGE >= 2

#include "app_controller.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <cstdio>
#include <cstring>

namespace clapper {

namespace {

constexpr uint16_t NTP_PORT = 123;
constexpr size_t BURST_SAMPLES = 4;
constexpr int64_t SAMPLE_TIMEOUT_US = 800000;  // 800 ms per UDP packet
constexpr uint32_t INTER_SAMPLE_DELAY_MS = 60;

}  // namespace

void SntpClient::begin(AppController* controller) {
    controller_ = controller;
    mutex_ = xSemaphoreCreateMutex();
    TaskHandle_t handle = nullptr;
    xTaskCreatePinnedToCore(
        &SntpClient::taskEntry,
        "sntp_client",
        4096,
        this,
        3,
        &handle,
        0  // Core 0
    );
    task_handle_ = handle;
}

void SntpClient::triggerSyncNow() {
    manual_requested_.store(true, std::memory_order_release);
    if (task_handle_ != nullptr) {
        xTaskNotifyGive(static_cast<TaskHandle_t>(task_handle_));
    }
}

void SntpClient::getStatus(SntpStatus& out) const {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = status_;
        xSemaphoreGive(mtx);
    }
}

void SntpClient::taskEntry(void* arg) {
    static_cast<SntpClient*>(arg)->runLoop();
}

bool SntpClient::queryServerBurst(
    const char* host,
    int64_t max_u_sync_us,
    NtpBurstResult& out,
    char* err_out,
    size_t err_len
) {
    out = NtpBurstResult{};
    if (host == nullptr || std::strlen(host) == 0) {
        std::snprintf(err_out, err_len, "empty_host");
        return false;
    }

    IPAddress server_ip;
    if (!WiFi.hostByName(host, server_ip)) {
        std::snprintf(err_out, err_len, "dns_failed");
        return false;
    }

    WiFiUDP udp;
    if (!udp.begin(0)) {
        std::snprintf(err_out, err_len, "udp_bind_failed");
        return false;
    }

    NtpSample samples[BURST_SAMPLES]{};
    for (size_t i = 0; i < BURST_SAMPLES; ++i) {
        uint8_t req[NTP_PACKET_SIZE]{};
        const uint64_t nonce =
            (static_cast<uint64_t>(esp_random()) << 32) |
            static_cast<uint64_t>(esp_random());
        buildNtpRequest(req, nonce);

        const int64_t t1 = esp_timer_get_time();
        if (udp.beginPacket(server_ip, NTP_PORT) != 1) {
            continue;
        }
        udp.write(req, NTP_PACKET_SIZE);
        if (udp.endPacket() != 1) {
            continue;
        }

        while ((esp_timer_get_time() - t1) < SAMPLE_TIMEOUT_US) {
            const int pkt_len = udp.parsePacket();
            if (pkt_len >= static_cast<int>(NTP_PACKET_SIZE)) {
                const int64_t t4 = esp_timer_get_time();
                uint8_t resp[NTP_PACKET_SIZE]{};
                const int read_len = udp.read(resp, NTP_PACKET_SIZE);
                if (read_len == static_cast<int>(NTP_PACKET_SIZE)) {
                    const NtpSample s = parseNtpReply(resp, NTP_PACKET_SIZE, nonce, t1, t4);
                    if (s.valid) {
                        samples[i] = s;
                        break;
                    }
                }
            }
            vTaskDelay(pdMS_TO_TICKS(2));
        }

        if (i + 1U < BURST_SAMPLES) {
            vTaskDelay(pdMS_TO_TICKS(INTER_SAMPLE_DELAY_MS));
        }
    }

    udp.stop();

    out = selectBestNtpSample(samples, BURST_SAMPLES, max_u_sync_us);
    if (!out.ok) {
        if (out.rejected_high_uncertainty) {
            std::snprintf(err_out, err_len, "u_sync_too_high_%lldus", static_cast<long long>(out.best.u_sync_us));
        } else {
            std::snprintf(err_out, err_len, "no_valid_reply");
        }
        return false;
    }
    return true;
}

void SntpClient::runLoop() {
    int64_t last_auto_sync_us = -1000000000LL;

    for (;;) {
        const DeviceConfig cfg = controller_->getConfigCopy();
        const uint32_t interval_s = cfg.ntp_interval_s > 0 ? cfg.ntp_interval_s : 60U;
        const int64_t interval_us = static_cast<int64_t>(interval_s) * 1000000LL;

        const bool manual = manual_requested_.exchange(false, std::memory_order_acquire);
        const int64_t now_us = esp_timer_get_time();
        const bool due = (now_us - last_auto_sync_us) >= interval_us;

        if ((manual || due) && WiFi.status() == WL_CONNECTED &&
            cfg.source_mode != TimeSourceMode::USB_ONLY) {
            last_auto_sync_us = now_us;

            {
                SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
                if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
                    status_.sync_in_progress = true;
                    status_.last_attempt_mono_us = now_us;
                    xSemaphoreGive(mtx);
                }
            }
            controller_->notifySyncAttemptStarted();

            const int64_t max_u_sync_us = static_cast<int64_t>(cfg.max_u_sync_ms) * 1000LL;
            NtpBurstResult burst{};
            char err_buf[64] = "";
            char used_server[64] = "";

            bool burst_ok = queryServerBurst(cfg.ntp_server_1, max_u_sync_us, burst, err_buf, sizeof(err_buf));
            std::snprintf(used_server, sizeof(used_server), "%s", cfg.ntp_server_1);

            if (!burst_ok && std::strlen(cfg.ntp_server_2) > 0) {
                char err_buf_2[64] = "";
                if (queryServerBurst(cfg.ntp_server_2, max_u_sync_us, burst, err_buf_2, sizeof(err_buf_2))) {
                    burst_ok = true;
                    std::snprintf(used_server, sizeof(used_server), "%s", cfg.ntp_server_2);
                    err_buf[0] = '\0';
                } else {
                    std::snprintf(err_buf, sizeof(err_buf), "%s", err_buf_2);
                }
            }

            if (burst_ok) {
                const SyncApplyResult apply_res = controller_->submitSyncSample(
                    burst.best.utc_at_t4_us,
                    burst.best.t4_mono_us,
                    burst.best.u_sync_us,
                    TimeSource::NTP,
                    used_server
                );

                SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
                if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
                    status_.sync_in_progress = false;
                    status_.last_sync_ok = apply_res.accepted;
                    std::snprintf(status_.last_server, sizeof(status_.last_server), "%s", used_server);
                    status_.last_rtt_us = burst.best.rtt_us;
                    status_.last_u_sync_us = burst.best.u_sync_us;
                    status_.last_stratum = burst.best.stratum;
                    if (apply_res.accepted) {
                        status_.last_error[0] = '\0';
                        ++status_.ok_count;
                    } else {
                        std::snprintf(status_.last_error, sizeof(status_.last_error), "rejected_%d",
                                      static_cast<int>(apply_res.reject_reason));
                        ++status_.fail_count;
                    }
                    xSemaphoreGive(mtx);
                }
            } else {
                controller_->notifySyncFailed(TimeSource::NTP, err_buf);
                SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
                if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
                    status_.sync_in_progress = false;
                    status_.last_sync_ok = false;
                    std::snprintf(status_.last_server, sizeof(status_.last_server), "%s", used_server);
                    std::snprintf(status_.last_error, sizeof(status_.last_error), "%s", err_buf);
                    ++status_.fail_count;
                    xSemaphoreGive(mtx);
                }
            }
        } else if (manual) {
            controller_->notifySyncFailed(
                TimeSource::NTP,
                WiFi.status() != WL_CONNECTED ? "wifi_offline" : "usb_only_mode"
            );
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
}

}  // namespace clapper

#endif
