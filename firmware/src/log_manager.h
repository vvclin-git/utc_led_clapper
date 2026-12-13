#pragma once

#include "event_log_format.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace clapper {

constexpr size_t LOG_RAM_CAPACITY = 256;

class LogManager {
public:
    LogManager() = default;

    // Initializes RAM ring, optionally mounts LittleFS and loads persisted records.
    void begin(uint32_t boot_id, bool enable_flash);

    // Enqueues an event record into RAM ring (and flash queue if enable_flash).
    void logEvent(
        int64_t uptime_us,
        bool utc_valid,
        int64_t utc_us,
        uint32_t segment_id,
        LogEventType type,
        int64_t param1 = 0,
        int64_t param2 = 0,
        const char* detail = nullptr
    );

    // Called from LED scheduler right after pixels.show() (D24).
    void notifyPostShowWindow(int64_t show_end_mono_us, int64_t next_slot_mono_us);

    void setRecordingLock(bool locked);
    bool isRecordingLocked() const { return recording_lock_.load(std::memory_order_relaxed); }

    uint32_t flashStallCount() const { return flash_stall_count_.load(std::memory_order_relaxed); }
    uint32_t lastFlashWriteUs() const { return last_flash_write_us_.load(std::memory_order_relaxed); }
    uint32_t maxFlashWriteUs() const { return max_flash_write_us_.load(std::memory_order_relaxed); }
    uint32_t persistedRecordCount() const { return persisted_count_.load(std::memory_order_relaxed); }

    // Copies up to max_out recent records (oldest first) from RAM ring.
    size_t getRecentRecords(LogRecord* out, size_t max_out) const;

    // Streams all valid records (flash + RAM deduplicated by seq, sorted ascending) via callback.
    void forEachAllRecords(const std::function<void(const LogRecord&)>& visitor) const;

    // Clears persisted log files (only when recording_lock is false).
    bool clearFlashLogs();

    // Manually flushes any unpersisted RAM ring records (including RAM-only warnings) to flash.
    // Returns false if flash is disabled or recording_lock is true.
    bool flushRamLogsToFlash(size_t* written_out = nullptr);

private:
    static void writerTaskEntry(void* arg);
    void writerLoop();

    void loadFromFlash();
    void prepareStandbyIfNeeded();
    bool appendRecordToFlash(const LogRecord& rec, int64_t next_slot_mono_us, bool check_stall = true);

    uint32_t boot_id_ = 1;
    bool flash_enabled_ = false;
    std::atomic<bool> recording_lock_{false};
    std::atomic<uint32_t> next_seq_{1};

    mutable void* mutex_ = nullptr;        // SemaphoreHandle_t
    void* write_queue_ = nullptr;          // QueueHandle_t
    void* writer_task_ = nullptr;          // TaskHandle_t

    std::atomic<int64_t> window_next_slot_us_{0};
    std::atomic<uint32_t> flash_stall_count_{0};
    std::atomic<uint32_t> last_flash_write_us_{0};
    std::atomic<uint32_t> max_flash_write_us_{0};
    std::atomic<uint32_t> persisted_count_{0};

    // Active flash file tracking (0 -> /log_a.bin, 1 -> /log_b.bin)
    uint8_t active_file_idx_ = 0;
    size_t active_file_records_ = 0;
    bool standby_erased_ = false;

    LogRingBuffer<LOG_RAM_CAPACITY> ram_ring_{};
};

}  // namespace clapper
