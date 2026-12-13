#include "event_log_format.h"

#include <cstdio>
#include <cstring>

namespace clapper {

uint32_t calculateCrc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFUL;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            if (crc & 1UL) {
                crc = (crc >> 1) ^ 0xEDB88320UL;
            } else {
                crc >>= 1;
            }
        }
    }
    return ~crc;
}

void finalizeLogRecord(LogRecord& rec) {
    rec.magic = LOG_RECORD_MAGIC;
    rec.crc32 = calculateCrc32(
        reinterpret_cast<const uint8_t*>(&rec),
        sizeof(LogRecord) - sizeof(uint32_t)
    );
}

bool validateLogRecord(const LogRecord& rec) {
    if (rec.magic != LOG_RECORD_MAGIC) {
        return false;
    }
    const uint32_t expected = calculateCrc32(
        reinterpret_cast<const uint8_t*>(&rec),
        sizeof(LogRecord) - sizeof(uint32_t)
    );
    return rec.crc32 == expected;
}

LogRecord makeLogRecord(
    uint32_t seq,
    uint32_t boot_id,
    int64_t uptime_us,
    bool utc_valid,
    int64_t utc_us,
    uint32_t segment_id,
    LogEventType type,
    int64_t param1,
    int64_t param2,
    const char* detail
) {
    LogRecord rec{};
    rec.magic = LOG_RECORD_MAGIC;
    rec.seq = seq;
    rec.boot_id = boot_id;
    rec.uptime_us = uptime_us;
    rec.utc_us = utc_valid ? utc_us : 0;
    rec.segment_id = segment_id;
    rec.event_type = static_cast<uint16_t>(type);
    rec.flags = utc_valid ? LOG_FLAG_UTC_VALID : 0;
    rec.reserved = 0;
    rec.param1 = param1;
    rec.param2 = param2;
    std::memset(rec.detail, 0, sizeof(rec.detail));
    if (detail != nullptr) {
        std::strncpy(rec.detail, detail, sizeof(rec.detail) - 1);
    }
    finalizeLogRecord(rec);
    return rec;
}

const char* eventTypeName(LogEventType type) {
    switch (type) {
        case LogEventType::BOOT: return "BOOT";
        case LogEventType::WIFI_CONNECTED: return "WIFI_CONNECTED";
        case LogEventType::WIFI_DISCONNECTED: return "WIFI_DISCONNECTED";
        case LogEventType::NTP_SYNC_OK: return "NTP_SYNC_OK";
        case LogEventType::NTP_SYNC_FAIL: return "NTP_SYNC_FAIL";
        case LogEventType::USB_SYNC_OK: return "USB_SYNC_OK";
        case LogEventType::USB_SYNC_FAIL: return "USB_SYNC_FAIL";
        case LogEventType::SLEW_START: return "SLEW_START";
        case LogEventType::SLEW_END: return "SLEW_END";
        case LogEventType::CLOCK_STEP: return "CLOCK_STEP";
        case LogEventType::SEGMENT_CHANGE: return "SEGMENT_CHANGE";
        case LogEventType::HOLDOVER_START: return "HOLDOVER_START";
        case LogEventType::HOLDOVER_EXPIRED: return "HOLDOVER_EXPIRED";
        case LogEventType::CONFIG_CHANGED: return "CONFIG_CHANGED";
        case LogEventType::LOCK_CHANGED: return "LOCK_CHANGED";
        case LogEventType::UPDATE_MISSED: return "UPDATE_MISSED";
        case LogEventType::FLASH_STALL: return "FLASH_STALL";
        case LogEventType::NONE:
        default:
            return "NONE";
    }
}

namespace {

inline bool isLeapYear(int64_t year) {
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

}  // namespace

bool formatUtcIsoUs(int64_t utc_us, char* buf, size_t buf_len) {
    if (buf == nullptr || buf_len < 32 || utc_us < 0) {
        if (buf && buf_len > 0) buf[0] = '\0';
        return false;
    }
    const int64_t total_s = utc_us / 1000000LL;
    const int64_t rem_us = utc_us % 1000000LL;

    int64_t days = total_s / 86400LL;
    int64_t sec_of_day = total_s % 86400LL;
    const int hour = static_cast<int>(sec_of_day / 3600LL);
    const int minute = static_cast<int>((sec_of_day % 3600LL) / 60LL);
    const int second = static_cast<int>(sec_of_day % 60LL);

    // Howard Hinnant's civil-from-days algorithm (pure integer, timezone-free).
    days += 719468LL;
    const int64_t era = (days >= 0 ? days : days - 146096LL) / 146097LL;
    const uint64_t doe = static_cast<uint64_t>(days - era * 146097LL);
    const uint64_t yoe = (doe - doe / 1460ULL + doe / 36524ULL - doe / 146096ULL) / 365ULL;
    int64_t y = static_cast<int64_t>(yoe) + era * 400LL;
    const uint64_t doy = doe - (365ULL * yoe + yoe / 4ULL - yoe / 100ULL);
    const uint64_t mp = (5ULL * doy + 2ULL) / 153ULL;
    const uint64_t d = doy - (153ULL * mp + 2ULL) / 5ULL + 1ULL;
    const uint64_t m = mp + (mp < 10ULL ? 3ULL : static_cast<uint64_t>(-9));
    y += (m <= 2ULL) ? 1 : 0;
    (void)isLeapYear;

    const int n = std::snprintf(
        buf,
        buf_len,
        "%04lld-%02llu-%02lluT%02d:%02d:%02d.%06lldZ",
        static_cast<long long>(y),
        static_cast<unsigned long long>(m),
        static_cast<unsigned long long>(d),
        hour,
        minute,
        second,
        static_cast<long long>(rem_us)
    );
    return n > 0 && static_cast<size_t>(n) < buf_len;
}

size_t formatRecordCsvLine(const LogRecord& rec, char* buf, size_t buf_len) {
    if (buf == nullptr || buf_len == 0) {
        return 0;
    }
    char utc_iso[32] = "";
    char utc_ms_str[24] = "";
    if ((rec.flags & LOG_FLAG_UTC_VALID) != 0 && rec.utc_us > 0) {
        formatUtcIsoUs(rec.utc_us, utc_iso, sizeof(utc_iso));
        std::snprintf(utc_ms_str, sizeof(utc_ms_str), "%lld", static_cast<long long>(rec.utc_us / 1000LL));
    }

    char detail_safe[9]{};
    std::memcpy(detail_safe, rec.detail, 8);
    detail_safe[8] = '\0';
    for (int i = 0; i < 8; ++i) {
        if (detail_safe[i] == ',' || detail_safe[i] == '\n' || detail_safe[i] == '\r') {
            detail_safe[i] = '_';
        }
    }

    const int n = std::snprintf(
        buf,
        buf_len,
        "%lu,%lu,%lld,%s,%s,%lu,%s,%lld,%lld,%s",
        static_cast<unsigned long>(rec.seq),
        static_cast<unsigned long>(rec.boot_id),
        static_cast<long long>(rec.uptime_us),
        utc_iso,
        utc_ms_str,
        static_cast<unsigned long>(rec.segment_id),
        eventTypeName(static_cast<LogEventType>(rec.event_type)),
        static_cast<long long>(rec.param1),
        static_cast<long long>(rec.param2),
        detail_safe
    );
    if (n < 0) {
        buf[0] = '\0';
        return 0;
    }
    return static_cast<size_t>(n) >= buf_len ? (buf_len - 1U) : static_cast<size_t>(n);
}

}  // namespace clapper
