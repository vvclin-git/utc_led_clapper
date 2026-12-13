#pragma once

#include "ntp_math.h"

#include <atomic>
#include <cstdint>

namespace clapper {

class AppController;

struct SntpStatus {
    bool sync_in_progress = false;
    bool last_sync_ok = false;
    char last_server[64]{};
    char last_error[64]{};
    int64_t last_attempt_mono_us = 0;
    int64_t last_rtt_us = 0;
    int64_t last_u_sync_us = 0;
    uint8_t last_stratum = 0;
    uint32_t ok_count = 0;
    uint32_t fail_count = 0;
};

class SntpClient {
public:
    SntpClient() = default;

    void begin(AppController* controller);
    void triggerSyncNow();
    void getStatus(SntpStatus& out) const;

private:
    static void taskEntry(void* arg);
    void runLoop();
    bool queryServerBurst(const char* host, int64_t max_u_sync_us, NtpBurstResult& out, char* err_out, size_t err_len);

    AppController* controller_ = nullptr;
    void* task_handle_ = nullptr;   // TaskHandle_t
    mutable void* mutex_ = nullptr; // SemaphoreHandle_t
    std::atomic<bool> manual_requested_{false};
    SntpStatus status_{};
};

}  // namespace clapper
