#include "../lib/clapper_core/config_model.h"
#include "../lib/clapper_core/disciplined_clock.h"
#include "../lib/clapper_core/event_log_format.h"
#include "../lib/clapper_core/glyphs.h"
#include "../lib/clapper_core/ntp_math.h"
#include "../lib/clapper_core/power_budget.h"
#include "../lib/clapper_core/protocol.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace clapper;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

struct EventCapture {
    std::vector<ClockEvent> events;
};

void captureEvent(const ClockEvent& ev, void* ctx) {
    static_cast<EventCapture*>(ctx)->events.push_back(ev);
}

void writeBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    p[3] = static_cast<uint8_t>(v & 0xFFU);
}

void testGoldenVectorsAndProtocol() {
    struct Vector {
        uint64_t utc_ms;
        uint16_t counter;
        uint64_t expected_code;
    };
    const Vector vectors[] = {
        {1795766968900ULL, 787U, 0x1A21C0D624431381ULL},
        {1795766969000ULL, 788U, 0x1A21C0D62A831455ULL},
        {1795766969100ULL, 789U, 0x1A21C0D630C3152CULL},
        {1704067200000ULL, 0U,   0x18CC251F400000F2ULL},
        {1795766969900ULL, 4095U,0x1A21C0D662CFFFBAULL},
        {1795766970000ULL, 0U,   0x1A21C0D66900008BULL},
        {1795766970050ULL, 1U,   0x1A21C0D66C2001E2ULL},
        {1795766970200ULL, 2U,   0x1A21C0D67580026BULL},
        {8796093145608ULL, 2048U,0x8000001E20880074ULL},
    };

    for (const auto& v : vectors) {
        const uint64_t code = encodeTimeCode(v.utc_ms, v.counter);
        CHECK(code == v.expected_code);
        uint64_t dec_ms = 0;
        uint16_t dec_cnt = 0;
        CHECK(decodeTimeCode(code, dec_ms, dec_cnt));
        CHECK(dec_ms == v.utc_ms);
        CHECK(dec_cnt == v.counter);
    }

    // Slot boundary rounding for 5, 10, 20, 50 Hz
    CHECK(slotBoundaryMs(1795766968999999ULL, 100U) == 1795766968900ULL);
    CHECK(slotBoundaryMs(1795766968999999ULL, 50U) == 1795766968950ULL);
    CHECK(slotBoundaryMs(1795766968999999ULL, 200U) == 1795766968800ULL);
    CHECK(slotBoundaryMs(1795766968999999ULL, 20U) == 1795766968980ULL);

    // Reject timestamp below MIN_VALID_UTC_MS
    uint64_t dummy_ms = 0;
    uint16_t dummy_cnt = 0;
    CHECK(!decodeTimeCode(encodeTimeCode(1704067199999ULL, 0U), dummy_ms, dummy_cnt));
}

void testMatrixMappingAndPowerBudget() {
    MatrixOrientation row_major{};
    CHECK(mapLogicalToPhysical(0, 0, row_major) == 0);
    CHECK(mapLogicalToPhysical(1, 0, row_major) == 8);
    CHECK(mapLogicalToPhysical(1, 7, row_major) == 15);

    MatrixOrientation serp{true, 0, false, false};
    CHECK(mapLogicalToPhysical(1, 0, serp) == 15);
    CHECK(mapLogicalToPhysical(1, 7, serp) == 8);

    MatrixOrientation rot90{false, 1, false, false};
    CHECK(mapLogicalToPhysical(0, 0, rot90) == 7);

    // Green at default 16 stays unscaled (< 500 mA)
    RgbFrame f{};
    renderCodeToFrame(0xFFFFFFFFFFFFFFFFULL, LedColor::GREEN, DEFAULT_BRIGHTNESS, row_major, f);
    CHECK(!applyPowerBudget(f, MAX_CURRENT_MA));
    CHECK(estimateFrameCurrentMa(f) <= MAX_CURRENT_MA);

    // All 64 white LEDs at brightness 64 exceeds 500 mA and must scale down <= 500 mA
    renderCodeToFrame(0xFFFFFFFFFFFFFFFFULL, LedColor::WHITE, MAX_BRIGHTNESS, row_major, f);
    CHECK(estimateFrameCurrentMa(f) > MAX_CURRENT_MA);
    CHECK(applyPowerBudget(f, MAX_CURRENT_MA));
    CHECK(estimateFrameCurrentMa(f) <= MAX_CURRENT_MA);
    CHECK(f.px[0].r > 0 && f.px[0].g > 0 && f.px[0].b > 0);
}

void testGlyphsNeverPassCrcInAnyChannelOrOrientation() {
    const StateGlyph glyphs[] = {StateGlyph::UNSYNCED, StateGlyph::SYNCING, StateGlyph::EXPIRED};

    for (StateGlyph g : glyphs) {
        const uint32_t steps = (g == StateGlyph::SYNCING) ? SYNCING_CHASE_STEPS : 2U;
        for (uint32_t step = 0; step < steps; ++step) {
            for (int mx = 0; mx <= 1; ++mx) {
                for (int my = 0; my <= 1; ++my) {
                    for (uint8_t rot = 0; rot < 4; ++rot) {
                        for (int serp = 0; serp <= 1; ++serp) {
                            MatrixOrientation orient{serp != 0, rot, mx != 0, my != 0};
                            RgbFrame frame{};
                            renderStateGlyph(g, step, orient, MAX_CURRENT_MA, frame);

                            // Read back along row-major grid in each channel: R, G, B, Luma
                            for (int ch = 0; ch < 4; ++ch) {
                                uint64_t extracted = 0;
                                bool any_lit = false;
                                for (uint8_t r = 0; r < 8; ++r) {
                                    for (uint8_t c = 0; c < 8; ++c) {
                                        const Rgb& px = frame.px[r * 8 + c];
                                        double val = 0.0;
                                        if (ch == 0) val = px.r;
                                        else if (ch == 1) val = px.g;
                                        else if (ch == 2) val = px.b;
                                        else val = 0.299 * px.r + 0.587 * px.g + 0.114 * px.b;
                                        if (val > 0.5) {
                                            any_lit = true;
                                            extracted |= 1ULL << (63U - (r * 8U + c));
                                        }
                                    }
                                }
                                if (any_lit) {
                                    uint8_t bytes[8]{};
                                    for (int i = 0; i < 8; ++i) {
                                        bytes[i] = static_cast<uint8_t>((extracted >> ((7 - i) * 8)) & 0xFFU);
                                    }
                                    CHECK(calculateCrc8(bytes, 7) != bytes[7]);
                                }
                                uint64_t ms = 0;
                                uint16_t cnt = 0;
                                CHECK(!decodeTimeCode(extracted, ms, cnt));
                            }
                        }
                    }
                }
            }
        }
    }
}

void testNtpBurstMath() {
    uint8_t req[NTP_PACKET_SIZE]{};
    const uint64_t nonce = 0x1122334455667788ULL;
    buildNtpRequest(req, nonce);
    CHECK(req[0] == 0x23);

    auto makeReply = [&](uint32_t t2_s, uint32_t t2_f, uint32_t t3_s, uint32_t t3_f, uint8_t stratum, uint8_t li) {
        std::vector<uint8_t> pkt(NTP_PACKET_SIZE, 0);
        pkt[0] = static_cast<uint8_t>((li << 6) | (4 << 3) | 4);
        pkt[1] = stratum;
        std::memcpy(pkt.data() + 24, req + 40, 8);  // Originate = tx_nonce
        writeBe32(pkt.data() + 32, t2_s);
        writeBe32(pkt.data() + 36, t2_f);
        writeBe32(pkt.data() + 40, t3_s);
        writeBe32(pkt.data() + 44, t3_f);
        return pkt;
    };

    const uint32_t ntp_sec = static_cast<uint32_t>(1795766969ULL + NTP_EPOCH_OFFSET_S);
    auto good_pkt = makeReply(ntp_sec, 0, ntp_sec, 0x00400000U, 2, 0);  // ~976 us server proc

    NtpSample samples[4]{};
    // Sample 0: RTT 40 ms
    samples[0] = parseNtpReply(good_pkt.data(), good_pkt.size(), nonce, 1000000LL, 1041000LL);
    // Sample 1: RTT 10 ms (best!)
    samples[1] = parseNtpReply(good_pkt.data(), good_pkt.size(), nonce, 2000000LL, 2011000LL);
    // Sample 2: invalid stratum 0 (KoD)
    auto kod_pkt = makeReply(ntp_sec, 0, ntp_sec, 0, 0, 0);
    samples[2] = parseNtpReply(kod_pkt.data(), kod_pkt.size(), nonce, 3000000LL, 3005000LL);
    // Sample 3: wrong nonce
    samples[3] = parseNtpReply(good_pkt.data(), good_pkt.size(), nonce + 1, 4000000LL, 4005000LL);

    CHECK(samples[0].valid);
    CHECK(samples[1].valid);
    CHECK(!samples[2].valid);
    CHECK(!samples[3].valid);

    NtpBurstResult burst = selectBestNtpSample(samples, 4, 25000);
    CHECK(burst.ok);
    CHECK(burst.valid_count == 2);
    CHECK(burst.best.rtt_us == samples[1].rtt_us);
    CHECK(burst.best.u_sync_us < 6000);

    // High uncertainty (> 25 ms) must be rejected
    NtpSample slow[1]{};
    slow[0] = parseNtpReply(good_pkt.data(), good_pkt.size(), nonce, 1000000LL, 1060000LL);  // ~59 ms RTT -> ~29.5 ms u_sync
    NtpBurstResult rej = selectBestNtpSample(slow, 1, 25000);
    CHECK(!rej.ok);
    CHECK(rej.rejected_high_uncertainty);
}

void testDisciplinedClockSlewStepHoldoverAndArbitration() {
    ClockConfigParams params{};
    DisciplinedClock clk(params);
    EventCapture cap;

    const int64_t base_utc_us = 1795766968000000LL;
    int64_t t_mono = 10000000LL;  // 10 s uptime

    // Initial sync
    SyncApplyResult r0 = clk.applySyncSample(base_utc_us, t_mono, 2000, TimeSource::NTP, t_mono, captureEvent, &cap);
    CHECK(r0.accepted);
    CHECK(clk.state() == ClockState::SYNCED);
    CHECK(clk.segmentId() == 1U);
    CHECK(clk.nowUtcUs(t_mono) == base_utc_us);

    // +15 ms offset -> slewed at <= 500 ppm (30 s duration)
    t_mono += 1000000LL;
    cap.events.clear();
    SyncApplyResult r1 = clk.injectTestOffset(15000, t_mono, captureEvent, &cap);
    CHECK(r1.accepted && r1.started_slew && !r1.started_step_blank);
    CHECK(clk.isSlewing());
    CHECK(cap.events.size() == 1 && cap.events[0].type == LogEventType::SLEW_START);

    // Verify snapshot inversion monoUsForUtc during slew
    ClockSnapshot snap = clk.snapshot();
    const int64_t target_utc = snap.utcAtMonoUs(t_mono + 10000000LL);
    const int64_t inv_mono = snap.monoUsForUtc(target_utc);
    CHECK(std::llabs(inv_mono - (t_mono + 10000000LL)) <= 2);

    // Advance 30.1 s -> slew finishes and emits SLEW_END
    t_mono += 30100000LL;
    cap.events.clear();
    clk.tick(t_mono, captureEvent, &cap);
    CHECK(!clk.isSlewing());
    CHECK(cap.events.size() == 1 && cap.events[0].type == LogEventType::SLEW_END);
    CHECK(clk.nowUtcUs(t_mono) == base_utc_us + 1000000LL + 15000LL + 30100000LL);

    // +50 ms offset -> STEP_BLANKING for 1 s, then CLOCK_STEP + segment_id increment
    cap.events.clear();
    const int64_t utc_before_step = clk.nowUtcUs(t_mono);
    SyncApplyResult r2 = clk.injectTestOffset(50000, t_mono, captureEvent, &cap);
    CHECK(r2.accepted && r2.started_step_blank);
    CHECK(clk.state() == ClockState::STEP_BLANKING);
    CHECK(!clk.hasValidUtc());

    // Halfway through 1 s blanking: still blanked
    clk.tick(t_mono + 500000LL, captureEvent, &cap);
    CHECK(clk.state() == ClockState::STEP_BLANKING);

    // After 1.0 s blanking: step completes, segment_id becomes 2
    t_mono += 1000000LL;
    clk.tick(t_mono, captureEvent, &cap);
    CHECK(clk.state() == ClockState::SYNCED);
    CHECK(clk.segmentId() == 2U);
    CHECK(clk.nowUtcUs(t_mono) == utc_before_step + 1000000LL + 50000LL);
    CHECK(cap.events.size() == 2);
    CHECK(cap.events[0].type == LogEventType::CLOCK_STEP);
    CHECK(cap.events[1].type == LogEventType::SEGMENT_CHANGE);

    // -50 ms backward step -> also 1 s blanking then segment_id = 3
    cap.events.clear();
    SyncApplyResult r3 = clk.injectTestOffset(-50000, t_mono, captureEvent, &cap);
    CHECK(r3.accepted && r3.started_step_blank);
    t_mono += 1000000LL;
    clk.tick(t_mono, captureEvent, &cap);
    CHECK(clk.segmentId() == 3U);

    // D9b monotonic emission
    uint32_t missed = 0;
    CHECK(clk.canEmitSlot(100, missed));
    CHECK(!clk.canEmitSlot(100, missed));  // duplicate rejected
    CHECK(!clk.canEmitSlot(99, missed));   // backward rejected
    CHECK(clk.canEmitSlot(103, missed));
    CHECK(missed == 2);

    // High uncertainty > 25 ms rejected
    SyncApplyResult r_bad = clk.applySyncSample(base_utc_us, t_mono, 26000, TimeSource::NTP, t_mono, captureEvent, &cap);
    CHECK(!r_bad.accepted && r_bad.reject_reason == SyncRejectReason::HIGH_UNCERTAINTY);

    // Holdover & expiration at u_drift >= 10 ms (500 s at 20 ppm)
    t_mono += 100000000LL;  // +100 s (> 60+30s -> HOLDOVER)
    cap.events.clear();
    clk.tick(t_mono, captureEvent, &cap);
    CHECK(clk.state() == ClockState::HOLDOVER);
    CHECK(cap.events.size() == 1 && cap.events[0].type == LogEventType::HOLDOVER_START);

    t_mono += 405000000LL;  // total 505 s -> u_drift = 10.1 ms >= 10 ms -> EXPIRED
    cap.events.clear();
    clk.tick(t_mono, captureEvent, &cap);
    CHECK(clk.state() == ClockState::EXPIRED);
    CHECK(!clk.hasValidUtc());
    CHECK(cap.events.size() == 1 && cap.events[0].type == LogEventType::HOLDOVER_EXPIRED);

    // D17 Source arbitration modes
    ClockConfigParams p_ntp_only{};
    p_ntp_only.source_mode = TimeSourceMode::NTP_ONLY;
    DisciplinedClock c_ntp(p_ntp_only);
    CHECK(c_ntp.applySyncSample(base_utc_us, 1000, 1000, TimeSource::USB, 1000).reject_reason ==
          SyncRejectReason::SOURCE_DISALLOWED);
    CHECK(c_ntp.applySyncSample(base_utc_us, 1000, 1000, TimeSource::NTP, 1000).accepted);
}

void testLogFormatAndConfigValidation() {
    LogRecord rec = makeLogRecord(42, 3, 12345678, true, 1795766968900000LL, 2, LogEventType::CLOCK_STEP, -50, 50, "ntp");
    CHECK(validateLogRecord(rec));
    rec.param1 += 1;
    CHECK(!validateLogRecord(rec));
    finalizeLogRecord(rec);
    CHECK(validateLogRecord(rec));

    char line[192]{};
    CHECK(formatRecordCsvLine(rec, line, sizeof(line)) > 0);

    DeviceConfig cfg{};
    CHECK(validateConfig(cfg).valid);

    // D25: ntp_interval_s * 2 >= holdover_limit_s (500 s default -> >= 250 s must fail)
    cfg.ntp_interval_s = 250;
    CHECK(!validateConfig(cfg).valid);
    cfg.ntp_interval_s = 249;
    CHECK(validateConfig(cfg).valid);

    cfg.brightness = 65;
    CHECK(!validateConfig(cfg).valid);
    cfg.brightness = 16;
    cfg.rate_hz = 50;
    CHECK(validateConfig(cfg).valid);
    CHECK(tickMsFromRateHz(50) == 20U);
    cfg.rate_hz = 15;
    CHECK(!validateConfig(cfg).valid);
}

}  // namespace

int main() {
    testGoldenVectorsAndProtocol();
    testMatrixMappingAndPowerBudget();
    testGlyphsNeverPassCrcInAnyChannelOrOrientation();
    testNtpBurstMath();
    testDisciplinedClockSlewStepHoldoverAndArbitration();
    testLogFormatAndConfigValidation();

    if (g_failures == 0) {
        std::printf("ALL C++ CLAPPER_CORE TESTS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "%d TEST FAILURES\n", g_failures);
    return 1;
}
