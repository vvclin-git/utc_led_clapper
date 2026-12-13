#pragma once

#include <cstddef>
#include <cstdint>

namespace clapper {

constexpr uint32_t LOG_RECORD_MAGIC = 0x43544B4CUL;  // "CTKL"
constexpr uint8_t LOG_FLAG_UTC_VALID = 0x01;
constexpr size_t LOG_FILE_BYTES = 32768;             // D18/D23: 2 x 32 KB rotating files
constexpr size_t LOG_RECORD_SIZE = 64;
constexpr size_t LOG_RECORDS_PER_FILE = LOG_FILE_BYTES / LOG_RECORD_SIZE;  // 512

enum class LogEventType : uint16_t {
    NONE = 0,
    BOOT = 1,
    WIFI_CONNECTED = 2,
    WIFI_DISCONNECTED = 3,
    NTP_SYNC_OK = 4,
    NTP_SYNC_FAIL = 5,
    USB_SYNC_OK = 6,
    USB_SYNC_FAIL = 7,
    SLEW_START = 8,
    SLEW_END = 9,
    CLOCK_STEP = 10,
    SEGMENT_CHANGE = 11,
    HOLDOVER_START = 12,
    HOLDOVER_EXPIRED = 13,
    CONFIG_CHANGED = 14,
    LOCK_CHANGED = 15,
    UPDATE_MISSED = 16,
    FLASH_STALL = 17,
};

#pragma pack(push, 1)
struct LogRecord {
    uint32_t magic;        // 4
    uint32_t seq;          // 4 -> 8
    uint32_t boot_id;      // 4 -> 12
    int64_t uptime_us;     // 8 -> 20
    int64_t utc_us;        // 8 -> 28
    uint32_t segment_id;   // 4 -> 32
    uint16_t event_type;   // 2 -> 34
    uint8_t flags;         // 1 -> 35
    uint8_t reserved;      // 1 -> 36
    int64_t param1;        // 8 -> 44
    int64_t param2;        // 8 -> 52
    char detail[8];        // 8 -> 60
    uint32_t crc32;        // 4 -> 64
};
#pragma pack(pop)

static_assert(sizeof(LogRecord) == LOG_RECORD_SIZE, "LogRecord must be exactly 64 bytes");

uint32_t calculateCrc32(const uint8_t* data, size_t len);

void finalizeLogRecord(LogRecord& rec);
bool validateLogRecord(const LogRecord& rec);

LogRecord makeLogRecord(
    uint32_t seq,
    uint32_t boot_id,
    int64_t uptime_us,
    bool utc_valid,
    int64_t utc_us,
    uint32_t segment_id,
    LogEventType type,
    int64_t param1 = 0,
    int64_t param2 = 0,
    const char* detail = nullptr
);

const char* eventTypeName(LogEventType type);

// Formats ISO-8601 UTC string (YYYY-MM-DDTHH:MM:SS.uuuuuuZ) into buf (needs >= 32 bytes).
bool formatUtcIsoUs(int64_t utc_us, char* buf, size_t buf_len);

// Formats a LogRecord as one CSV line (without trailing newline).
size_t formatRecordCsvLine(const LogRecord& rec, char* buf, size_t buf_len);

// Fixed-capacity RAM ring buffer for high-rate / recent diagnostics.
template <size_t Capacity>
class LogRingBuffer {
public:
    void clear() {
        head_ = 0;
        count_ = 0;
    }

    void push(const LogRecord& rec) {
        buf_[head_] = rec;
        head_ = (head_ + 1U) % Capacity;
        if (count_ < Capacity) {
            ++count_;
        }
    }

    size_t size() const { return count_; }
    constexpr size_t capacity() const { return Capacity; }

    // Index 0 = oldest in ring, size()-1 = newest.
    bool getOldestFirst(size_t index, LogRecord& out) const {
        if (index >= count_) {
            return false;
        }
        const size_t start = (count_ == Capacity) ? head_ : 0U;
        out = buf_[(start + index) % Capacity];
        return true;
    }

private:
    LogRecord buf_[Capacity]{};
    size_t head_ = 0;
    size_t count_ = 0;
};

}  // namespace clapper
