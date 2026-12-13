#pragma once

#include "config_model.h"
#include "disciplined_clock.h"
#include "glyphs.h"
#include "power_budget.h"
#include "protocol.h"

#include <atomic>
#include <cstdint>

namespace clapper {

struct LedRuntimeConfig {
    uint8_t brightness = DEFAULT_BRIGHTNESS;
    LedColor color = LedColor::GREEN;
    uint8_t rate_hz = 10;
    MatrixOrientation orient{};
    OperatingMode mode = OperatingMode::UTC;
    uint64_t static_code = 0;
    uint16_t max_current_ma = MAX_CURRENT_MA;
};

constexpr size_t LATENESS_RING_CAP = 256;

struct LedStatsSnapshot {
    uint64_t last_code = 0;
    uint16_t last_counter = 0;
    uint32_t last_segment_id = 0;
    uint64_t last_slot_utc_ms = 0;
    bool displaying_utc = false;
    ClockState displayed_clock_state = ClockState::UNSYNCED;

    uint32_t emitted_frames = 0;
    uint32_t missed_slots = 0;
    uint32_t missed_window_count = 0;  // Accumulated for per-minute summary

    int32_t last_lateness_us = 0;
    int32_t max_lateness_us = 0;
    uint32_t last_tx_us = 0;
    uint32_t max_tx_us = 0;

    uint32_t estimated_ma = QUIESCENT_MA_TOTAL;
    bool power_scaled = false;

    uint32_t lateness_count = 0;
    int32_t lateness_samples_us[LATENESS_RING_CAP]{};
    RgbFrame preview_frame{};
};

struct LatenessPercentiles {
    int32_t p50_us = 0;
    int32_t p95_us = 0;
    int32_t p99_us = 0;
    int32_t max_us = 0;
    uint32_t sample_count = 0;
};

using PostShowCallback = void (*)(int64_t show_end_mono_us, int64_t next_slot_mono_us, void* ctx);

class LedScheduler {
public:
    LedScheduler() = default;

    void begin(
        uint8_t led_pin,
        int8_t marker_pin,
        const LedRuntimeConfig& initial_cfg,
        PostShowCallback post_show_cb = nullptr,
        void* post_show_ctx = nullptr
    );

    // Core 0 -> Core 1 non-blocking updates
    void publishClockSnapshot(const ClockSnapshot& snap);
    void pushConfig(const LedRuntimeConfig& cfg);

    // Core 0 lock-free read of Core 1 stats
    void readStats(LedStatsSnapshot& out) const;
    static LatenessPercentiles computePercentiles(const LedStatsSnapshot& stats);

    // Consumes and resets missed_window_count atomically for per-minute log summary.
    uint32_t takeMissedWindowCount();

private:
    static void taskEntry(void* arg);
    void runLoop();

    void readClockSnapshot(ClockSnapshot& out) const;
    void publishStats(const LedStatsSnapshot& st);

    uint8_t led_pin_ = 14;
    int8_t marker_pin_ = 15;
    PostShowCallback post_show_cb_ = nullptr;
    void* post_show_ctx_ = nullptr;

    void* config_queue_ = nullptr;  // QueueHandle_t
    void* task_handle_ = nullptr;   // TaskHandle_t

    // Seqlock for ClockSnapshot (Core 0 writer -> Core 1 reader)
    std::atomic<uint32_t> clock_seq_{0};
    ClockSnapshot clock_buf_{};

    // Seqlock for LedStatsSnapshot (Core 1 writer -> Core 0 reader)
    mutable std::atomic<uint32_t> stats_seq_{0};
    LedStatsSnapshot stats_buf_{};

    std::atomic<uint32_t> missed_window_accum_{0};
};

}  // namespace clapper
