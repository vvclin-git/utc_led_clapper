#include "log_manager.h"

#include <Arduino.h>
#include <FS.h>
#include <LittleFS.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <vector>

namespace clapper {

namespace {

constexpr char LOG_FILE_A[] = "/log_a.bin";
constexpr char LOG_FILE_B[] = "/log_b.bin";
constexpr int64_t FLASH_WRITE_HEADROOM_US = 40000;  // >= 40 ms before next slot (protects 50 Hz / 20 ms slots)
constexpr size_t PREERASE_THRESHOLD_RECORDS = (LOG_RECORDS_PER_FILE * 3U) / 4U;  // 75%
constexpr size_t FLASH_QUEUE_DEPTH = 128;

inline bool hasFlashWriteHeadroom(int64_t next_slot_us, int64_t now_us) {
    return (next_slot_us == 0) ||
           ((now_us - next_slot_us) > 500000) ||
           ((next_slot_us - now_us) >= FLASH_WRITE_HEADROOM_US);
}

inline const char* filePathForIdx(uint8_t idx) {
    return (idx == 0U) ? LOG_FILE_A : LOG_FILE_B;
}

bool shouldPersistEvent(LogEventType type) {
    switch (type) {
        case LogEventType::BOOT:
        case LogEventType::WIFI_CONNECTED:
        case LogEventType::WIFI_DISCONNECTED:
        case LogEventType::NTP_SYNC_OK:
        case LogEventType::NTP_SYNC_FAIL:
        case LogEventType::USB_SYNC_OK:
        case LogEventType::USB_SYNC_FAIL:
        case LogEventType::SLEW_START:
        case LogEventType::SLEW_END:
        case LogEventType::CLOCK_STEP:
        case LogEventType::SEGMENT_CHANGE:
        case LogEventType::HOLDOVER_START:
        case LogEventType::HOLDOVER_EXPIRED:
        case LogEventType::CONFIG_CHANGED:
        case LogEventType::LOCK_CHANGED:
            return true;
        case LogEventType::UPDATE_MISSED:
        case LogEventType::FLASH_STALL:
            // Keep warning events RAM-only by default so a flash stall can never
            // recursively enqueue another flash write; user can still flush manually.
            return false;
        case LogEventType::NONE:
        default:
            return false;
    }
}

void readValidRecordsFromFile(const char* path, std::vector<LogRecord>& out, size_t& raw_count) {
    raw_count = 0;
    if (!LittleFS.exists(path)) {
        return;
    }
    File f = LittleFS.open(path, FILE_READ);
    if (!f) {
        return;
    }
    LogRecord rec{};
    while (f.available() >= static_cast<int>(sizeof(LogRecord))) {
        const size_t n = f.read(reinterpret_cast<uint8_t*>(&rec), sizeof(LogRecord));
        if (n != sizeof(LogRecord)) {
            break;
        }
        ++raw_count;
        if (validateLogRecord(rec)) {
            out.push_back(rec);
        }
    }
    f.close();
}

}  // namespace

void LogManager::begin(uint32_t boot_id, bool enable_flash) {
    boot_id_ = boot_id;
    flash_enabled_ = enable_flash;
    mutex_ = xSemaphoreCreateMutex();

    if (flash_enabled_) {
        if (!LittleFS.begin(true, "/littlefs", 8, "littlefs")) {
            flash_enabled_ = false;
        } else {
            loadFromFlash();
            write_queue_ = xQueueCreate(FLASH_QUEUE_DEPTH, sizeof(LogRecord));
            TaskHandle_t task = nullptr;
            xTaskCreatePinnedToCore(
                &LogManager::writerTaskEntry,
                "log_writer",
                4096,
                this,
                2,
                &task,
                0  // Core 0
            );
            writer_task_ = task;
        }
    }
}

void LogManager::loadFromFlash() {
    std::vector<LogRecord> a_recs;
    std::vector<LogRecord> b_recs;
    size_t raw_a = 0;
    size_t raw_b = 0;
    readValidRecordsFromFile(LOG_FILE_A, a_recs, raw_a);
    readValidRecordsFromFile(LOG_FILE_B, b_recs, raw_b);

    uint32_t max_seq_a = 0;
    uint32_t max_seq_b = 0;
    for (const auto& r : a_recs) {
        if (r.seq > max_seq_a) max_seq_a = r.seq;
    }
    for (const auto& r : b_recs) {
        if (r.seq > max_seq_b) max_seq_b = r.seq;
    }

    if (max_seq_b > max_seq_a) {
        active_file_idx_ = 1;
        active_file_records_ = raw_b;
        standby_erased_ = (raw_a == 0);
    } else {
        active_file_idx_ = 0;
        active_file_records_ = raw_a;
        standby_erased_ = (raw_b == 0);
    }

    const uint32_t max_seq = std::max(max_seq_a, max_seq_b);
    next_seq_.store(max_seq + 1U, std::memory_order_relaxed);
    persisted_count_.store(static_cast<uint32_t>(a_recs.size() + b_recs.size()), std::memory_order_relaxed);

    // Populate RAM ring with the newest records sorted by seq
    std::vector<LogRecord> merged;
    merged.reserve(a_recs.size() + b_recs.size());
    merged.insert(merged.end(), a_recs.begin(), a_recs.end());
    merged.insert(merged.end(), b_recs.begin(), b_recs.end());
    std::sort(merged.begin(), merged.end(), [](const LogRecord& x, const LogRecord& y) {
        return x.seq < y.seq;
    });

    const size_t start = merged.size() > LOG_RAM_CAPACITY ? (merged.size() - LOG_RAM_CAPACITY) : 0;
    for (size_t i = start; i < merged.size(); ++i) {
        ram_ring_.push(merged[i]);
    }
}

void LogManager::logEvent(
    int64_t uptime_us,
    bool utc_valid,
    int64_t utc_us,
    uint32_t segment_id,
    LogEventType type,
    int64_t param1,
    int64_t param2,
    const char* detail
) {
    const uint32_t seq = next_seq_.fetch_add(1U, std::memory_order_relaxed);
    const LogRecord rec = makeLogRecord(
        seq,
        boot_id_,
        uptime_us,
        utc_valid,
        utc_us,
        segment_id,
        type,
        param1,
        param2,
        detail
    );

    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        ram_ring_.push(rec);
        xSemaphoreGive(mtx);
    }

    if (flash_enabled_ && write_queue_ != nullptr && shouldPersistEvent(type)) {
        QueueHandle_t q = static_cast<QueueHandle_t>(write_queue_);
        xQueueSend(q, &rec, 0);
    }
}

void LogManager::notifyPostShowWindow(int64_t show_end_mono_us, int64_t next_slot_mono_us) {
    if (!flash_enabled_ || writer_task_ == nullptr) {
        return;
    }
    if (next_slot_mono_us - show_end_mono_us < FLASH_WRITE_HEADROOM_US) {
        return;
    }
    window_next_slot_us_.store(next_slot_mono_us, std::memory_order_release);
    xTaskNotifyGive(static_cast<TaskHandle_t>(writer_task_));
}

void LogManager::setRecordingLock(bool locked) {
    recording_lock_.store(locked, std::memory_order_relaxed);
    if (!locked && flash_enabled_ && writer_task_ != nullptr) {
        xTaskNotifyGive(static_cast<TaskHandle_t>(writer_task_));
    }
}

size_t LogManager::getRecentRecords(LogRecord* out, size_t max_out) const {
    if (out == nullptr || max_out == 0) {
        return 0;
    }
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return 0;
    }
    const size_t total = ram_ring_.size();
    const size_t n = std::min(total, max_out);
    const size_t start = total - n;
    for (size_t i = 0; i < n; ++i) {
        ram_ring_.getOldestFirst(start + i, out[i]);
    }
    xSemaphoreGive(mtx);
    return n;
}

void LogManager::forEachAllRecords(const std::function<void(const LogRecord&)>& visitor) const {
    std::vector<LogRecord> all;
    if (flash_enabled_) {
        SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
        if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
            size_t dummy = 0;
            readValidRecordsFromFile(LOG_FILE_A, all, dummy);
            readValidRecordsFromFile(LOG_FILE_B, all, dummy);
            xSemaphoreGive(mtx);
        }
    }

    // Merge RAM ring records not already present in flash (deduplicated by seq)
    std::vector<uint32_t> flash_seqs;
    flash_seqs.reserve(all.size());
    for (const auto& r : all) {
        flash_seqs.push_back(r.seq);
    }
    std::sort(flash_seqs.begin(), flash_seqs.end());

    std::vector<LogRecord> ram_copy(LOG_RAM_CAPACITY);
    const size_t ram_n = getRecentRecords(ram_copy.data(), LOG_RAM_CAPACITY);
    for (size_t i = 0; i < ram_n; ++i) {
        if (!std::binary_search(flash_seqs.begin(), flash_seqs.end(), ram_copy[i].seq)) {
            all.push_back(ram_copy[i]);
        }
    }

    std::sort(all.begin(), all.end(), [](const LogRecord& x, const LogRecord& y) {
        return x.seq < y.seq;
    });

    for (const auto& r : all) {
        visitor(r);
    }
}

bool LogManager::clearFlashLogs() {
    if (!flash_enabled_ || isRecordingLocked()) {
        return false;
    }
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(500)) != pdTRUE) {
        return false;
    }
    LittleFS.remove(LOG_FILE_A);
    LittleFS.remove(LOG_FILE_B);
    active_file_idx_ = 0;
    active_file_records_ = 0;
    standby_erased_ = true;
    persisted_count_.store(0U, std::memory_order_relaxed);
    xSemaphoreGive(mtx);
    return true;
}

bool LogManager::flushRamLogsToFlash(size_t* written_out) {
    if (written_out != nullptr) {
        *written_out = 0;
    }
    if (!flash_enabled_ || isRecordingLocked()) {
        return false;
    }
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return false;
    }

    // Collect seq numbers already on flash
    std::vector<LogRecord> existing;
    size_t dummy = 0;
    readValidRecordsFromFile(LOG_FILE_A, existing, dummy);
    readValidRecordsFromFile(LOG_FILE_B, existing, dummy);
    std::vector<uint32_t> flash_seqs;
    flash_seqs.reserve(existing.size());
    for (const auto& r : existing) {
        flash_seqs.push_back(r.seq);
    }
    std::sort(flash_seqs.begin(), flash_seqs.end());

    // Copy RAM ring oldest-first
    std::vector<LogRecord> to_write;
    const size_t ram_n = ram_ring_.size();
    to_write.reserve(ram_n);
    for (size_t i = 0; i < ram_n; ++i) {
        LogRecord rec{};
        if (ram_ring_.getOldestFirst(i, rec) &&
            !std::binary_search(flash_seqs.begin(), flash_seqs.end(), rec.seq)) {
            to_write.push_back(rec);
        }
    }

    // Drain async queue so records flushed here are not written a second time
    QueueHandle_t q = static_cast<QueueHandle_t>(write_queue_);
    if (q != nullptr) {
        LogRecord dropped{};
        while (xQueueReceive(q, &dropped, 0) == pdTRUE) {
        }
    }

    size_t written = 0;
    size_t idx = 0;
    while (idx < to_write.size()) {
        if (active_file_records_ >= LOG_RECORDS_PER_FILE) {
            const uint8_t next_idx = active_file_idx_ ^ 1U;
            const char* next_path = filePathForIdx(next_idx);
            if (!standby_erased_ && LittleFS.exists(next_path)) {
                LittleFS.remove(next_path);
            }
            active_file_idx_ = next_idx;
            active_file_records_ = 0;
            standby_erased_ = false;
        }
        const size_t space = LOG_RECORDS_PER_FILE - active_file_records_;
        const size_t batch = std::min(space, to_write.size() - idx);
        const char* path = filePathForIdx(active_file_idx_);
        File f = LittleFS.open(path, FILE_APPEND);
        if (!f) {
            break;
        }
        size_t batch_written = 0;
        for (size_t k = 0; k < batch; ++k) {
            const size_t n = f.write(reinterpret_cast<const uint8_t*>(&to_write[idx + k]), sizeof(LogRecord));
            if (n != sizeof(LogRecord)) {
                break;
            }
            ++batch_written;
        }
        f.close();
        active_file_records_ += batch_written;
        persisted_count_.fetch_add(static_cast<uint32_t>(batch_written), std::memory_order_relaxed);
        written += batch_written;
        idx += batch_written;
        if (batch_written < batch) {
            break;
        }
    }
    prepareStandbyIfNeeded();
    xSemaphoreGive(mtx);

    if (written_out != nullptr) {
        *written_out = written;
    }
    return true;
}

void LogManager::writerTaskEntry(void* arg) {
    static_cast<LogManager*>(arg)->writerLoop();
}

void LogManager::prepareStandbyIfNeeded() {
    if (isRecordingLocked()) {
        return;  // D24/D26: defer erases & rotation while Recording Lock is ON
    }
    if (!standby_erased_ && active_file_records_ >= PREERASE_THRESHOLD_RECORDS) {
        const uint8_t standby_idx = active_file_idx_ ^ 1U;
        const char* standby_path = filePathForIdx(standby_idx);
        if (LittleFS.exists(standby_path)) {
            LittleFS.remove(standby_path);
        }
        standby_erased_ = true;
    }
}

bool LogManager::appendRecordToFlash(const LogRecord& rec, int64_t next_slot_mono_us, bool check_stall) {
    SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
    if (mtx == nullptr || xSemaphoreTake(mtx, pdMS_TO_TICKS(20)) != pdTRUE) {
        return false;
    }

    if (active_file_records_ >= LOG_RECORDS_PER_FILE) {
        if (isRecordingLocked()) {
            // D24/D26: Defer rotation/erase while locked.
            xSemaphoreGive(mtx);
            return false;
        }
        const uint8_t next_idx = active_file_idx_ ^ 1U;
        const char* next_path = filePathForIdx(next_idx);
        if (!standby_erased_ && LittleFS.exists(next_path)) {
            LittleFS.remove(next_path);
        }
        active_file_idx_ = next_idx;
        active_file_records_ = 0;
        standby_erased_ = false;
    }

    const int64_t t0 = esp_timer_get_time();
    const char* path = filePathForIdx(active_file_idx_);
    File f = LittleFS.open(path, FILE_APPEND);
    bool wrote = false;
    if (f) {
        const size_t n = f.write(reinterpret_cast<const uint8_t*>(&rec), sizeof(LogRecord));
        f.close();
        wrote = (n == sizeof(LogRecord));
        if (wrote) {
            ++active_file_records_;
            persisted_count_.fetch_add(1U, std::memory_order_relaxed);
        }
    }

    prepareStandbyIfNeeded();
    const int64_t t1 = esp_timer_get_time();
    xSemaphoreGive(mtx);

    const uint32_t dur_us = static_cast<uint32_t>(t1 - t0);
    last_flash_write_us_.store(dur_us, std::memory_order_relaxed);
    uint32_t prev_max = max_flash_write_us_.load(std::memory_order_relaxed);
    if (dur_us > prev_max) {
        max_flash_write_us_.store(dur_us, std::memory_order_relaxed);
    }

    // D24: Log FLASH_STALL if flash operation overlapped the next slot boundary.
    if (check_stall && next_slot_mono_us > 0 && t0 < next_slot_mono_us && t1 > next_slot_mono_us) {
        flash_stall_count_.fetch_add(1U, std::memory_order_relaxed);
        logEvent(
            t1,
            (rec.flags & LOG_FLAG_UTC_VALID) != 0,
            rec.utc_us,
            rec.segment_id,
            LogEventType::FLASH_STALL,
            static_cast<int64_t>(dur_us),
            t1 - next_slot_mono_us,
            "flash"
        );
    }

    return wrote;
}

void LogManager::writerLoop() {
    QueueHandle_t q = static_cast<QueueHandle_t>(write_queue_);
    for (;;) {
        // Wait for post-show window notification (or 500 ms fallback when LED mode is off)
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));

        if (isRecordingLocked()) {
            // D24/D26: Keep records queued in RAM while Recording Lock is ON
            // to avoid LittleFS metadata compaction stalls during recording.
            continue;
        }

        if (q == nullptr || uxQueueMessagesWaiting(q) == 0) {
            // Still allow standby pre-erase when unlocked and idle inside safe window.
            const int64_t next_slot = window_next_slot_us_.load(std::memory_order_acquire);
            const int64_t now = esp_timer_get_time();
            if (!isRecordingLocked() && hasFlashWriteHeadroom(next_slot, now)) {
                SemaphoreHandle_t mtx = static_cast<SemaphoreHandle_t>(mutex_);
                if (mtx != nullptr && xSemaphoreTake(mtx, pdMS_TO_TICKS(10)) == pdTRUE) {
                    prepareStandbyIfNeeded();
                    xSemaphoreGive(mtx);
                }
            }
            continue;
        }

        const int64_t next_slot = window_next_slot_us_.load(std::memory_order_acquire);
        const int64_t now = esp_timer_get_time();
        if (!hasFlashWriteHeadroom(next_slot, now)) {
            continue;
        }

        LogRecord rec{};
        if (xQueuePeek(q, &rec, 0) == pdTRUE) {
            if (appendRecordToFlash(rec, next_slot)) {
                xQueueReceive(q, &rec, 0);
            }
        }
    }
}

}  // namespace clapper
