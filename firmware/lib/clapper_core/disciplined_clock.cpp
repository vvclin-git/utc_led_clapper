#include "disciplined_clock.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace clapper {

namespace {

inline int64_t mulDiv1e6(int64_t val, int64_t num) {
    const int64_t q = val / 1000000LL;
    const int64_t r = val % 1000000LL;
    return q * num + (r * num) / 1000000LL;
}

inline int64_t mul1e6DivCeil(int64_t abs_err_us, int64_t ppm) {
    const int64_t q = abs_err_us / ppm;
    const int64_t r = abs_err_us % ppm;
    return q * 1000000LL + (r * 1000000LL + ppm - 1LL) / ppm;
}

inline int64_t computeSlewApplied(
    bool slewing,
    int64_t mono_us,
    int64_t slew_start_mono_us,
    int64_t slew_target_delta_us,
    int64_t slew_ppm
) {
    if (!slewing || slew_target_delta_us == 0 || slew_ppm <= 0) {
        return 0;
    }
    if (mono_us <= slew_start_mono_us) {
        return 0;
    }
    const int64_t elapsed_us = mono_us - slew_start_mono_us;
    const int64_t abs_target = std::llabs(slew_target_delta_us);
    const int64_t mag = mulDiv1e6(elapsed_us, slew_ppm);
    const int64_t clamped = std::min(abs_target, mag);
    return (slew_target_delta_us > 0) ? clamped : -clamped;
}

}  // namespace

int64_t ClockSnapshot::slewAppliedUs(int64_t mono_us) const {
    return computeSlewApplied(slewing, mono_us, slew_start_mono_us, slew_target_delta_us, slew_ppm);
}

int64_t ClockSnapshot::utcAtMonoUs(int64_t mono_us) const {
    return mono_us + base_offset_us + slewAppliedUs(mono_us);
}

int64_t ClockSnapshot::monoUsForUtc(int64_t target_utc_us) const {
    if (!slewing || slew_target_delta_us == 0 || slew_ppm <= 0) {
        return target_utc_us - base_offset_us;
    }

    const int64_t end_mono_us = slew_start_mono_us + slew_duration_us;
    const int64_t utc_at_start = slew_start_mono_us + base_offset_us;
    const int64_t utc_at_end = end_mono_us + base_offset_us + slew_target_delta_us;

    if (target_utc_us <= utc_at_start) {
        return target_utc_us - base_offset_us;
    }
    if (target_utc_us >= utc_at_end) {
        return target_utc_us - (base_offset_us + slew_target_delta_us);
    }

    // Invert: du = dm + sign * (dm * slew_ppm / 1e6)
    const int64_t du = target_utc_us - utc_at_start;
    const int64_t sign = (slew_target_delta_us > 0) ? 1 : -1;
    const int64_t denom = 1000000LL + sign * slew_ppm;
    const int64_t dm = (du / denom) * 1000000LL + ((du % denom) * 1000000LL) / denom;
    int64_t m = slew_start_mono_us + dm;

    // Fine-tune within +/- 2 us for integer division rounding.
    while (utcAtMonoUs(m) < target_utc_us) {
        ++m;
    }
    while (m > slew_start_mono_us && utcAtMonoUs(m - 1) >= target_utc_us) {
        --m;
    }
    return m;
}

DisciplinedClock::DisciplinedClock(const ClockConfigParams& params) : params_(params) {}

void DisciplinedClock::configure(const ClockConfigParams& params) {
    params_ = params;
}

void DisciplinedClock::setSyncing(bool syncing) {
    if (syncing && state_ == ClockState::UNSYNCED) {
        state_ = ClockState::SYNCING;
    } else if (!syncing && state_ == ClockState::SYNCING) {
        state_ = ClockState::UNSYNCED;
    }
}

void DisciplinedClock::emitEvent(
    ClockEventCallback cb,
    void* ctx,
    LogEventType type,
    int64_t uptime_us,
    bool utc_valid,
    int64_t utc_us,
    int64_t p1,
    int64_t p2,
    const char* detail
) const {
    if (cb == nullptr) {
        return;
    }
    ClockEvent ev{};
    ev.type = type;
    ev.uptime_us = uptime_us;
    ev.utc_valid = utc_valid;
    ev.utc_us = utc_valid ? utc_us : 0;
    ev.segment_id = segment_id_;
    ev.param1 = p1;
    ev.param2 = p2;
    if (detail != nullptr) {
        std::strncpy(ev.detail, detail, sizeof(ev.detail) - 1);
    }
    cb(ev, ctx);
}

void DisciplinedClock::foldSlewAt(
    int64_t mono_us,
    bool emit_end_event,
    ClockEventCallback cb,
    void* ctx
) {
    if (!slewing_) {
        return;
    }
    const int64_t applied = computeSlewApplied(
        slewing_,
        mono_us,
        slew_start_mono_us_,
        slew_target_delta_us_,
        params_.slew_max_ppm
    );
    const int64_t target = slew_target_delta_us_;
    base_offset_us_ += applied;
    slewing_ = false;
    slew_start_mono_us_ = 0;
    slew_target_delta_us_ = 0;
    slew_duration_us_ = 0;

    if (emit_end_event) {
        emitEvent(
            cb,
            ctx,
            LogEventType::SLEW_END,
            mono_us,
            hasValidUtc(),
            nowUtcUs(mono_us),
            applied,
            target,
            applied == target ? "done" : "preempt"
        );
    }
}

void DisciplinedClock::tick(int64_t mono_us, ClockEventCallback cb, void* ctx) {
    // 1. Complete slew if finished
    if (slewing_ && mono_us >= slew_start_mono_us_ + slew_duration_us_) {
        foldSlewAt(mono_us, true, cb, ctx);
    }

    // 2. Complete 1s step blanking
    if (state_ == ClockState::STEP_BLANKING && mono_us >= blank_end_mono_us_) {
        const int64_t before_utc_us = mono_us + base_offset_us_;
        base_offset_us_ = pending_offset_us_;
        const int64_t after_utc_us = mono_us + base_offset_us_;

        u_sync_us_ = pending_u_sync_us_;
        last_sync_mono_us_ = pending_sync_mono_us_;
        last_sync_utc_us_ = pending_sync_utc_us_;
        holdover_start_mono_us_ = 0;
        active_source_ = pending_source_;
        ++segment_id_;
        has_emitted_in_segment_ = false;
        last_emitted_slot_ = 0;
        state_ = ClockState::SYNCED;

        emitEvent(
            cb,
            ctx,
            LogEventType::CLOCK_STEP,
            mono_us,
            true,
            after_utc_us,
            before_utc_us,
            after_utc_us,
            timeSourceName(active_source_)
        );
        emitEvent(
            cb,
            ctx,
            LogEventType::SEGMENT_CHANGE,
            mono_us,
            true,
            after_utc_us,
            static_cast<int64_t>(segment_id_),
            last_correction_us_,
            "step"
        );
        return;
    }

    if (!hasValidUtc()) {
        return;
    }

    // 3. Check holdover entry (if overdue on expected sync interval)
    const int64_t since_sync_us = mono_us - last_sync_mono_us_;
    const int64_t enter_holdover_us =
        static_cast<int64_t>(params_.ntp_interval_s + 30U) * 1000000LL;
    if (state_ == ClockState::SYNCED && since_sync_us > enter_holdover_us) {
        state_ = ClockState::HOLDOVER;
        holdover_start_mono_us_ = mono_us;
        emitEvent(
            cb,
            ctx,
            LogEventType::HOLDOVER_START,
            mono_us,
            true,
            nowUtcUs(mono_us),
            since_sync_us / 1000LL,
            uDriftUs(mono_us),
            "timeout"
        );
    }

    // 4. Check holdover expiration (u_drift >= holdover_drift_budget_us)
    if (uDriftUs(mono_us) >= params_.holdover_drift_budget_us) {
        foldSlewAt(mono_us, true, cb, ctx);
        const int64_t utc_now = nowUtcUs(mono_us);
        state_ = ClockState::EXPIRED;
        emitEvent(
            cb,
            ctx,
            LogEventType::HOLDOVER_EXPIRED,
            mono_us,
            false,
            utc_now,
            uDriftUs(mono_us),
            since_sync_us / 1000LL,
            "drift"
        );
    }
}

void DisciplinedClock::notifyLinkLost(int64_t mono_us, ClockEventCallback cb, void* ctx) {
    if (state_ == ClockState::SYNCED) {
        state_ = ClockState::HOLDOVER;
        holdover_start_mono_us_ = mono_us;
        emitEvent(
            cb,
            ctx,
            LogEventType::HOLDOVER_START,
            mono_us,
            true,
            nowUtcUs(mono_us),
            (mono_us - last_sync_mono_us_) / 1000LL,
            uDriftUs(mono_us),
            "link"
        );
    }
}

bool DisciplinedClock::isSourceAllowed(
    TimeSource source,
    int64_t now_mono_us,
    SyncRejectReason& reason_out
) const {
    if (source == TimeSource::TEST_FAULT) {
        if (!hasValidUtc()) {
            reason_out = SyncRejectReason::INVALID_STATE;
            return false;
        }
        return true;
    }

    switch (params_.source_mode) {
        case TimeSourceMode::NTP_ONLY:
            if (source != TimeSource::NTP) {
                reason_out = SyncRejectReason::SOURCE_DISALLOWED;
                return false;
            }
            return true;

        case TimeSourceMode::USB_ONLY:
            if (source != TimeSource::USB) {
                reason_out = SyncRejectReason::SOURCE_DISALLOWED;
                return false;
            }
            return true;

        case TimeSourceMode::NTP_PREFERRED:
            if (source == TimeSource::USB &&
                state_ == ClockState::SYNCED &&
                active_source_ == TimeSource::NTP &&
                (now_mono_us - last_sync_mono_us_) <= static_cast<int64_t>(params_.ntp_interval_s + 30U) * 1000000LL) {
                reason_out = SyncRejectReason::SOURCE_PREEMPTED;
                return false;
            }
            return true;

        case TimeSourceMode::USB_PREFERRED:
            if (source == TimeSource::NTP &&
                state_ == ClockState::SYNCED &&
                active_source_ == TimeSource::USB &&
                (now_mono_us - last_sync_mono_us_) <= static_cast<int64_t>(params_.ntp_interval_s + 30U) * 1000000LL) {
                reason_out = SyncRejectReason::SOURCE_PREEMPTED;
                return false;
            }
            return true;
    }
    return false;
}

SyncApplyResult DisciplinedClock::applySyncSample(
    int64_t measured_utc_us,
    int64_t ref_mono_us,
    int64_t u_sync_us,
    TimeSource source,
    int64_t now_mono_us,
    ClockEventCallback cb,
    void* ctx
) {
    SyncApplyResult res{};

    if (measured_utc_us < static_cast<int64_t>(MIN_VALID_UTC_MS) * 1000LL) {
        res.reject_reason = SyncRejectReason::INVALID_UTC;
        return res;
    }

    SyncRejectReason src_reason = SyncRejectReason::NONE;
    if (!isSourceAllowed(source, now_mono_us, src_reason)) {
        res.reject_reason = src_reason;
        return res;
    }

    if (u_sync_us < 0 || u_sync_us > params_.max_u_sync_us) {
        res.reject_reason = SyncRejectReason::HIGH_UNCERTAINTY;
        return res;
    }

    // Complete/fold any previous tick updates first.
    if (slewing_ && now_mono_us >= slew_start_mono_us_ + slew_duration_us_) {
        foldSlewAt(now_mono_us, true, cb, ctx);
    }

    // Cold start or recovery from EXPIRED / STEP_BLANKING
    if (state_ == ClockState::UNSYNCED ||
        state_ == ClockState::SYNCING ||
        state_ == ClockState::EXPIRED) {
        base_offset_us_ = measured_utc_us - ref_mono_us;
        u_sync_us_ = u_sync_us;
        last_sync_mono_us_ = ref_mono_us;
        last_sync_utc_us_ = measured_utc_us;
        holdover_start_mono_us_ = 0;
        active_source_ = source;
        last_correction_us_ = 0;
        slewing_ = false;
        ++segment_id_;
        has_emitted_in_segment_ = false;
        last_emitted_slot_ = 0;
        state_ = ClockState::SYNCED;

        const int64_t utc_now = nowUtcUs(now_mono_us);
        emitEvent(
            cb,
            ctx,
            LogEventType::CLOCK_STEP,
            now_mono_us,
            true,
            utc_now,
            0,
            utc_now,
            "init"
        );
        emitEvent(
            cb,
            ctx,
            LogEventType::SEGMENT_CHANGE,
            now_mono_us,
            true,
            utc_now,
            static_cast<int64_t>(segment_id_),
            0,
            "init"
        );

        res.accepted = true;
        return res;
    }

    if (state_ == ClockState::STEP_BLANKING) {
        // Update pending step destination while blanking continues.
        pending_offset_us_ = measured_utc_us - ref_mono_us;
        pending_u_sync_us_ = u_sync_us;
        pending_sync_mono_us_ = ref_mono_us;
        pending_sync_utc_us_ = measured_utc_us;
        pending_source_ = source;
        res.accepted = true;
        res.started_step_blank = true;
        return res;
    }

    // Currently SYNCED or HOLDOVER: fold any active slew before evaluating error.
    if (slewing_) {
        foldSlewAt(now_mono_us, true, cb, ctx);
    }

    const int64_t current_utc_us = nowUtcUs(now_mono_us);
    const int64_t target_utc_now_us = measured_utc_us + (now_mono_us - ref_mono_us);
    const int64_t err_us = target_utc_now_us - current_utc_us;
    last_correction_us_ = err_us;
    res.error_us = err_us;
    res.accepted = true;

    if (std::llabs(err_us) <= params_.slew_threshold_us) {
        u_sync_us_ = u_sync_us;
        last_sync_mono_us_ = ref_mono_us;
        last_sync_utc_us_ = measured_utc_us;
        holdover_start_mono_us_ = 0;
        active_source_ = source;
        state_ = ClockState::SYNCED;

        if (err_us != 0 && params_.slew_max_ppm > 0) {
            slewing_ = true;
            slew_start_mono_us_ = now_mono_us;
            slew_target_delta_us_ = err_us;
            slew_duration_us_ = mul1e6DivCeil(std::llabs(err_us), params_.slew_max_ppm);
            res.started_slew = true;

            emitEvent(
                cb,
                ctx,
                LogEventType::SLEW_START,
                now_mono_us,
                true,
                current_utc_us,
                err_us,
                slew_duration_us_,
                timeSourceName(source)
            );
        }
        return res;
    }

    // Offset > 20 ms: blank timecode for 1 s, then step and increment segment ID.
    state_ = ClockState::STEP_BLANKING;
    blank_end_mono_us_ = now_mono_us + params_.step_blank_us;
    pending_offset_us_ = measured_utc_us - ref_mono_us;
    pending_u_sync_us_ = u_sync_us;
    pending_sync_mono_us_ = ref_mono_us;
    pending_sync_utc_us_ = measured_utc_us;
    pending_source_ = source;
    res.started_step_blank = true;
    return res;
}

SyncApplyResult DisciplinedClock::injectTestOffset(
    int64_t delta_us,
    int64_t now_mono_us,
    ClockEventCallback cb,
    void* ctx
) {
    if (!hasValidUtc()) {
        SyncApplyResult res{};
        res.reject_reason = SyncRejectReason::INVALID_STATE;
        return res;
    }
    const int64_t target_utc_us = nowUtcUs(now_mono_us) + delta_us;
    return applySyncSample(
        target_utc_us,
        now_mono_us,
        1000,  // 1 ms synthetic u_sync
        TimeSource::TEST_FAULT,
        now_mono_us,
        cb,
        ctx
    );
}

bool DisciplinedClock::canEmitSlot(uint64_t slot, uint32_t& missed_out) {
    missed_out = 0;
    if (!hasValidUtc()) {
        return false;
    }
    if (!has_emitted_in_segment_) {
        has_emitted_in_segment_ = true;
        last_emitted_slot_ = slot;
        return true;
    }
    if (slot <= last_emitted_slot_) {
        return false;
    }
    if (slot > last_emitted_slot_ + 1ULL) {
        const uint64_t diff = slot - last_emitted_slot_ - 1ULL;
        missed_out = diff > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(diff);
    }
    last_emitted_slot_ = slot;
    return true;
}

void DisciplinedClock::resetEmissionTracking() {
    has_emitted_in_segment_ = false;
    last_emitted_slot_ = 0;
}

int64_t DisciplinedClock::nowUtcUs(int64_t mono_us) const {
    return mono_us + base_offset_us_ +
           computeSlewApplied(
               slewing_,
               mono_us,
               slew_start_mono_us_,
               slew_target_delta_us_,
               params_.slew_max_ppm
           );
}

int64_t DisciplinedClock::uDriftUs(int64_t mono_us) const {
    if (!hasValidUtc() && state_ != ClockState::EXPIRED) {
        return 0;
    }
    if (mono_us <= last_sync_mono_us_) {
        return 0;
    }
    const int64_t elapsed_us = mono_us - last_sync_mono_us_;
    return mulDiv1e6(elapsed_us, static_cast<int64_t>(params_.assumed_ppm));
}

int64_t DisciplinedClock::uTotalUs(int64_t mono_us) const {
    if (!hasValidUtc()) {
        return -1;
    }
    return u_sync_us_ + uDriftUs(mono_us);
}

int64_t DisciplinedClock::holdoverElapsedUs(int64_t mono_us) const {
    if (state_ != ClockState::HOLDOVER || holdover_start_mono_us_ <= 0 || mono_us < holdover_start_mono_us_) {
        return 0;
    }
    return mono_us - holdover_start_mono_us_;
}

int64_t DisciplinedClock::holdoverLimitUs() const {
    if (params_.assumed_ppm == 0) {
        return 0;
    }
    return (static_cast<int64_t>(params_.holdover_drift_budget_us) * 1000000LL) /
           static_cast<int64_t>(params_.assumed_ppm);
}

ClockSnapshot DisciplinedClock::snapshot() const {
    ClockSnapshot snap{};
    snap.state = state_;
    snap.active_source = active_source_;
    snap.segment_id = segment_id_;
    snap.base_offset_us = base_offset_us_;
    snap.slewing = slewing_;
    snap.slew_start_mono_us = slew_start_mono_us_;
    snap.slew_target_delta_us = slew_target_delta_us_;
    snap.slew_duration_us = slew_duration_us_;
    snap.slew_ppm = params_.slew_max_ppm;
    return snap;
}

const char* clockStateName(ClockState s) {
    switch (s) {
        case ClockState::UNSYNCED: return "UNSYNCED";
        case ClockState::SYNCING: return "SYNCING";
        case ClockState::SYNCED: return "SYNCED";
        case ClockState::HOLDOVER: return "HOLDOVER";
        case ClockState::EXPIRED: return "EXPIRED";
        case ClockState::STEP_BLANKING: return "STEP_BLANKING";
        default: return "UNKNOWN";
    }
}

const char* timeSourceName(TimeSource src) {
    switch (src) {
        case TimeSource::NTP: return "NTP";
        case TimeSource::USB: return "USB";
        case TimeSource::TEST_FAULT: return "TEST_FAULT";
        case TimeSource::NONE:
        default:
            return "NONE";
    }
}

const char* timeSourceModeName(TimeSourceMode mode) {
    switch (mode) {
        case TimeSourceMode::NTP_ONLY: return "NTP_ONLY";
        case TimeSourceMode::USB_ONLY: return "USB_ONLY";
        case TimeSourceMode::NTP_PREFERRED: return "NTP_PREFERRED";
        case TimeSourceMode::USB_PREFERRED: return "USB_PREFERRED";
        default: return "UNKNOWN";
    }
}

}  // namespace clapper
