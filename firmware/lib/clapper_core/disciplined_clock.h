#pragma once

#include "event_log_format.h"
#include "protocol.h"

#include <cstdint>

namespace clapper {

enum class ClockState : uint8_t {
    UNSYNCED = 0,
    SYNCING = 1,
    SYNCED = 2,
    HOLDOVER = 3,
    EXPIRED = 4,
    STEP_BLANKING = 5,
};

enum class TimeSource : uint8_t {
    NONE = 0,
    NTP = 1,
    USB = 2,
    TEST_FAULT = 3,
};

enum class TimeSourceMode : uint8_t {
    NTP_ONLY = 0,
    USB_ONLY = 1,
    NTP_PREFERRED = 2,
    USB_PREFERRED = 3,
};

enum class SyncRejectReason : uint8_t {
    NONE = 0,
    INVALID_UTC = 1,
    SOURCE_DISALLOWED = 2,
    SOURCE_PREEMPTED = 3,
    HIGH_UNCERTAINTY = 4,
    INVALID_STATE = 5,
};

struct ClockEvent {
    LogEventType type = LogEventType::NONE;
    int64_t uptime_us = 0;
    bool utc_valid = false;
    int64_t utc_us = 0;
    uint32_t segment_id = 0;
    int64_t param1 = 0;
    int64_t param2 = 0;
    char detail[8]{};
};

using ClockEventCallback = void (*)(const ClockEvent& ev, void* ctx);

struct ClockConfigParams {
    TimeSourceMode source_mode = TimeSourceMode::NTP_PREFERRED;
    int64_t slew_threshold_us = 20000;          // D9/D22: <= 20 ms slewed
    int64_t slew_max_ppm = 500;                 // D9/D22: <= 500 ppm
    int64_t step_blank_us = 1000000;            // D9/D22: 1 s blank before step
    int64_t max_u_sync_us = 25000;              // D7/D8/D25: reject if u_sync > 25 ms
    int64_t holdover_drift_budget_us = 10000;   // D7/D25: 10 ms drift budget
    uint32_t assumed_ppm = 20;                  // 20 ppm -> 500 s holdover at 10 ms
    uint32_t ntp_interval_s = 60;               // Spec correction: 60 s
};

// Lock-free snapshot passed from Core 0 to Core 1 LED scheduler.
struct ClockSnapshot {
    ClockState state = ClockState::UNSYNCED;
    TimeSource active_source = TimeSource::NONE;
    uint32_t segment_id = 0;
    int64_t base_offset_us = 0;
    bool slewing = false;
    int64_t slew_start_mono_us = 0;
    int64_t slew_target_delta_us = 0;
    int64_t slew_duration_us = 0;
    int64_t slew_ppm = 500;

    bool hasValidUtc() const {
        return state == ClockState::SYNCED || state == ClockState::HOLDOVER;
    }

    int64_t slewAppliedUs(int64_t mono_us) const;
    int64_t utcAtMonoUs(int64_t mono_us) const;
    int64_t monoUsForUtc(int64_t target_utc_us) const;
};

struct SyncApplyResult {
    bool accepted = false;
    SyncRejectReason reject_reason = SyncRejectReason::NONE;
    bool started_slew = false;
    bool started_step_blank = false;
    int64_t error_us = 0;
};

class DisciplinedClock {
public:
    DisciplinedClock() = default;
    explicit DisciplinedClock(const ClockConfigParams& params);

    void configure(const ClockConfigParams& params);
    const ClockConfigParams& params() const { return params_; }

    // Notify clock that network sync is in progress (only affects UNSYNCED -> SYNCING).
    void setSyncing(bool syncing);

    // Advance holdover/slew/step-blanking state machine.
    void tick(int64_t mono_us, ClockEventCallback cb = nullptr, void* ctx = nullptr);

    // Explicitly transition SYNCED -> HOLDOVER (e.g. Wi-Fi disconnect) if currently SYNCED.
    void notifyLinkLost(int64_t mono_us, ClockEventCallback cb = nullptr, void* ctx = nullptr);

    SyncApplyResult applySyncSample(
        int64_t measured_utc_us,
        int64_t ref_mono_us,
        int64_t u_sync_us,
        TimeSource source,
        int64_t now_mono_us,
        ClockEventCallback cb = nullptr,
        void* ctx = nullptr
    );

    // D29 fault injection: simulates a measured clock jump of delta_us via TEST_FAULT.
    SyncApplyResult injectTestOffset(
        int64_t delta_us,
        int64_t now_mono_us,
        ClockEventCallback cb = nullptr,
        void* ctx = nullptr
    );

    // D9b monotonic emission check within current segment.
    bool canEmitSlot(uint64_t slot, uint32_t& missed_out);
    void resetEmissionTracking();

    ClockState state() const { return state_; }
    TimeSource activeSource() const { return active_source_; }
    uint32_t segmentId() const { return segment_id_; }
    bool isSlewing() const { return slewing_; }
    bool hasValidUtc() const {
        return state_ == ClockState::SYNCED || state_ == ClockState::HOLDOVER;
    }

    int64_t nowUtcUs(int64_t mono_us) const;
    int64_t uSyncUs() const { return u_sync_us_; }
    int64_t uDriftUs(int64_t mono_us) const;
    int64_t uTotalUs(int64_t mono_us) const;
    int64_t lastSyncMonoUs() const { return last_sync_mono_us_; }
    int64_t lastSyncUtcUs() const { return last_sync_utc_us_; }
    int64_t holdoverElapsedUs(int64_t mono_us) const;
    int64_t holdoverLimitUs() const;
    int64_t lastCorrectionUs() const { return last_correction_us_; }

    ClockSnapshot snapshot() const;

private:
    bool isSourceAllowed(TimeSource source, int64_t now_mono_us, SyncRejectReason& reason_out) const;
    void foldSlewAt(int64_t mono_us, bool emit_end_event, ClockEventCallback cb, void* ctx);
    void emitEvent(
        ClockEventCallback cb,
        void* ctx,
        LogEventType type,
        int64_t uptime_us,
        bool utc_valid,
        int64_t utc_us,
        int64_t p1,
        int64_t p2,
        const char* detail
    ) const;

    ClockConfigParams params_{};
    ClockState state_ = ClockState::UNSYNCED;
    TimeSource active_source_ = TimeSource::NONE;
    uint32_t segment_id_ = 0;

    int64_t base_offset_us_ = 0;
    int64_t last_sync_mono_us_ = 0;
    int64_t last_sync_utc_us_ = 0;
    int64_t holdover_start_mono_us_ = 0;
    int64_t u_sync_us_ = 0;
    int64_t last_correction_us_ = 0;

    // Active slew state
    bool slewing_ = false;
    int64_t slew_start_mono_us_ = 0;
    int64_t slew_target_delta_us_ = 0;
    int64_t slew_duration_us_ = 0;

    // Pending step after 1 s blanking
    int64_t blank_end_mono_us_ = 0;
    int64_t pending_offset_us_ = 0;
    int64_t pending_u_sync_us_ = 0;
    int64_t pending_sync_mono_us_ = 0;
    int64_t pending_sync_utc_us_ = 0;
    TimeSource pending_source_ = TimeSource::NONE;

    // D9b monotonic emission tracking
    bool has_emitted_in_segment_ = false;
    uint64_t last_emitted_slot_ = 0;
};

const char* clockStateName(ClockState s);
const char* timeSourceName(TimeSource src);
const char* timeSourceModeName(TimeSourceMode mode);

}  // namespace clapper
