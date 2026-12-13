#include "led_scheduler.h"

#include <Adafruit_NeoPixel.h>
#include <Arduino.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace clapper {

namespace {

constexpr int64_t BUSY_SPIN_LEAD_US = 1500;
constexpr int64_t MIN_POST_SHOW_GAP_US = 2000;

}  // namespace

void LedScheduler::begin(
    uint8_t led_pin,
    int8_t marker_pin,
    const LedRuntimeConfig& initial_cfg,
    PostShowCallback post_show_cb,
    void* post_show_ctx
) {
    led_pin_ = led_pin;
    marker_pin_ = marker_pin;
    post_show_cb_ = post_show_cb;
    post_show_ctx_ = post_show_ctx;

    if (marker_pin_ >= 0) {
        pinMode(marker_pin_, OUTPUT);
        digitalWrite(marker_pin_, LOW);
    }

    QueueHandle_t q = xQueueCreate(1, sizeof(LedRuntimeConfig));
    config_queue_ = q;
    if (q != nullptr) {
        xQueueOverwrite(q, &initial_cfg);
    }

    TaskHandle_t handle = nullptr;
    xTaskCreatePinnedToCore(
        &LedScheduler::taskEntry,
        "led_sched",
        8192,
        this,
        configMAX_PRIORITIES - 2,
        &handle,
        1  // Core 1 dedicated
    );
    task_handle_ = handle;
}

void LedScheduler::publishClockSnapshot(const ClockSnapshot& snap) {
    uint32_t s = clock_seq_.load(std::memory_order_relaxed);
    clock_seq_.store(s + 1U, std::memory_order_release);
    clock_buf_ = snap;
    clock_seq_.store(s + 2U, std::memory_order_release);
}

void LedScheduler::readClockSnapshot(ClockSnapshot& out) const {
    for (int tries = 0; tries < 16; ++tries) {
        const uint32_t s1 = clock_seq_.load(std::memory_order_acquire);
        if ((s1 & 1U) != 0U) {
            continue;
        }
        const ClockSnapshot copy = clock_buf_;
        const uint32_t s2 = clock_seq_.load(std::memory_order_acquire);
        if (s1 == s2) {
            out = copy;
            return;
        }
    }
}

void LedScheduler::pushConfig(const LedRuntimeConfig& cfg) {
    QueueHandle_t q = static_cast<QueueHandle_t>(config_queue_);
    if (q != nullptr) {
        xQueueOverwrite(q, &cfg);
    }
}

void LedScheduler::publishStats(const LedStatsSnapshot& st) {
    uint32_t s = stats_seq_.load(std::memory_order_relaxed);
    stats_seq_.store(s + 1U, std::memory_order_release);
    stats_buf_ = st;
    stats_seq_.store(s + 2U, std::memory_order_release);
}

void LedScheduler::readStats(LedStatsSnapshot& out) const {
    for (int tries = 0; tries < 16; ++tries) {
        const uint32_t s1 = stats_seq_.load(std::memory_order_acquire);
        if ((s1 & 1U) != 0U) {
            continue;
        }
        out = stats_buf_;
        const uint32_t s2 = stats_seq_.load(std::memory_order_acquire);
        if (s1 == s2) {
            return;
        }
    }
}

uint32_t LedScheduler::takeMissedWindowCount() {
    return missed_window_accum_.exchange(0U, std::memory_order_relaxed);
}

LatenessPercentiles LedScheduler::computePercentiles(const LedStatsSnapshot& stats) {
    LatenessPercentiles p{};
    const uint32_t n = std::min<uint32_t>(stats.lateness_count, LATENESS_RING_CAP);
    p.sample_count = n;
    p.max_us = stats.max_lateness_us;
    if (n == 0) {
        return p;
    }
    std::vector<int32_t> tmp(stats.lateness_samples_us, stats.lateness_samples_us + n);
    std::sort(tmp.begin(), tmp.end());
    p.p50_us = tmp[(n - 1U) * 50U / 100U];
    p.p95_us = tmp[(n - 1U) * 95U / 100U];
    p.p99_us = tmp[(n - 1U) * 99U / 100U];
    return p;
}

void LedScheduler::taskEntry(void* arg) {
    static_cast<LedScheduler*>(arg)->runLoop();
}

void LedScheduler::runLoop() {
    Adafruit_NeoPixel pixels(LED_COUNT, led_pin_, NEO_GRB + NEO_KHZ800);
    pixels.begin();
    pixels.clear();
    pixels.show();

    LedRuntimeConfig cfg{};
    QueueHandle_t q = static_cast<QueueHandle_t>(config_queue_);
    if (q != nullptr) {
        xQueuePeek(q, &cfg, 0);
    }

    ClockSnapshot snap{};
    LedStatsSnapshot st{};

    bool has_emitted_in_seg = false;
    uint32_t active_seg_id = 0;
    uint64_t last_slot_idx = 0;
    uint16_t frame_counter = 0;
    uint32_t anim_step = 0;
    uint32_t ring_idx = 0;

    int64_t next_non_utc_mono_us = esp_timer_get_time() + 100000LL;
    uint64_t scheduled_slot_idx = 0;
    bool scheduled_is_utc = false;

    for (;;) {
        // Apply any queued config at boundary before computing next slot.
        if (q != nullptr) {
            LedRuntimeConfig new_cfg{};
            if (xQueueReceive(q, &new_cfg, 0) == pdTRUE) {
                if (new_cfg.rate_hz != cfg.rate_hz || new_cfg.mode != cfg.mode) {
                    has_emitted_in_seg = false;
                    last_slot_idx = 0;
                }
                cfg = new_cfg;
            }
        }

        readClockSnapshot(snap);
        if (snap.segment_id != active_seg_id) {
            active_seg_id = snap.segment_id;
            has_emitted_in_seg = false;
            last_slot_idx = 0;
        }

        const uint32_t tick_ms = tickMsFromRateHz(cfg.rate_hz);
        const int64_t tick_us = static_cast<int64_t>(tick_ms) * 1000LL;
        const int64_t now_us = esp_timer_get_time();

        int64_t target_mono_us = 0;
        scheduled_is_utc = (cfg.mode == OperatingMode::UTC && snap.hasValidUtc());

        if (scheduled_is_utc) {
            const int64_t now_utc_us = snap.utcAtMonoUs(now_us);
            uint64_t next_slot = static_cast<uint64_t>(now_utc_us / tick_us) + 1ULL;
            if (has_emitted_in_seg && next_slot <= last_slot_idx) {
                next_slot = last_slot_idx + 1ULL;
            }
            scheduled_slot_idx = next_slot;
            const int64_t target_utc_us = static_cast<int64_t>(next_slot) * tick_us;
            target_mono_us = snap.monoUsForUtc(target_utc_us);
        } else {
            if (next_non_utc_mono_us < now_us) {
                const int64_t behind = now_us - next_non_utc_mono_us;
                const int64_t step_us = (cfg.mode == OperatingMode::UTC) ? 100000LL : tick_us;
                next_non_utc_mono_us += ((behind / step_us) + 1LL) * step_us;
            }
            target_mono_us = next_non_utc_mono_us;
        }

        // Sleep coarsely until ~1.5 ms before boundary, then spin for sub-ms precision.
        const int64_t wait_us = target_mono_us - esp_timer_get_time();
        if (wait_us > BUSY_SPIN_LEAD_US + 1000) {
            const TickType_t sleep_ticks = pdMS_TO_TICKS((wait_us - BUSY_SPIN_LEAD_US) / 1000LL);
            if (sleep_ticks > 0) {
                vTaskDelay(sleep_ticks);
            }
        }

        // Re-check clock snapshot right before spin in case a step/slew arrived during sleep.
        readClockSnapshot(snap);
        if (snap.segment_id != active_seg_id) {
            active_seg_id = snap.segment_id;
            has_emitted_in_seg = false;
            last_slot_idx = 0;
        }
        if (cfg.mode == OperatingMode::UTC && !snap.hasValidUtc()) {
            scheduled_is_utc = false;
        } else if (scheduled_is_utc) {
            const int64_t updated_target_mono =
                snap.monoUsForUtc(static_cast<int64_t>(scheduled_slot_idx) * tick_us);
            if (updated_target_mono > esp_timer_get_time() &&
                updated_target_mono - target_mono_us < tick_us) {
                target_mono_us = updated_target_mono;
            }
        }

        while (esp_timer_get_time() < target_mono_us) {
            // Busy-spin to boundary
        }

        const int64_t show_start_us = esp_timer_get_time();
        const int32_t lateness_us = static_cast<int32_t>(show_start_us - target_mono_us);

        // Prepare frame to render
        RgbFrame frame{};
        uint64_t emitted_code = 0;
        uint64_t emitted_slot_ms = 0;
        bool emitted_utc = false;

        if (cfg.mode != OperatingMode::UTC) {
            renderTestMode(
                cfg.mode,
                anim_step++,
                cfg.color,
                cfg.brightness,
                cfg.static_code,
                cfg.orient,
                cfg.max_current_ma,
                frame
            );
            next_non_utc_mono_us = target_mono_us + tick_us;
        } else if (!snap.hasValidUtc()) {
            StateGlyph glyph = StateGlyph::UNSYNCED;
            if (snap.state == ClockState::SYNCING) {
                glyph = StateGlyph::SYNCING;
            } else if (snap.state == ClockState::EXPIRED) {
                glyph = StateGlyph::EXPIRED;
            } else if (snap.state == ClockState::STEP_BLANKING) {
                glyph = StateGlyph::STEP_BLANK;
            }
            renderStateGlyph(glyph, anim_step++, cfg.orient, cfg.max_current_ma, frame);
            next_non_utc_mono_us = target_mono_us + 100000LL;
        } else {
            // UTC timecode mode (D2: encode slot boundary; D9b: monotonic slot > lastSlot)
            const int64_t actual_utc_us = snap.utcAtMonoUs(show_start_us);
            uint64_t actual_slot = static_cast<uint64_t>(actual_utc_us / tick_us);
            if (actual_slot < scheduled_slot_idx) {
                actual_slot = scheduled_slot_idx;
            }

            if (has_emitted_in_seg && actual_slot <= last_slot_idx) {
                // D9b guard: never emit non-monotonic slot
                continue;
            }

            if (has_emitted_in_seg && actual_slot > last_slot_idx + 1ULL) {
                const uint32_t missed = static_cast<uint32_t>(actual_slot - last_slot_idx - 1ULL);
                st.missed_slots += missed;
                missed_window_accum_.fetch_add(missed, std::memory_order_relaxed);
            }

            has_emitted_in_seg = true;
            last_slot_idx = actual_slot;

            emitted_slot_ms = actual_slot * static_cast<uint64_t>(tick_ms);
            emitted_code = encodeTimeCode(emitted_slot_ms, frame_counter);
            const uint8_t capped_bright =
                cfg.brightness > MAX_BRIGHTNESS ? MAX_BRIGHTNESS : cfg.brightness;
            renderCodeToFrame(emitted_code, cfg.color, capped_bright, cfg.orient, frame);
            emitted_utc = true;
        }

        const bool scaled = applyPowerBudget(frame, cfg.max_current_ma);
        const uint32_t est_ma = estimateFrameCurrentMa(frame);

        for (uint16_t i = 0; i < LED_COUNT; ++i) {
            pixels.setPixelColor(i, pixels.Color(frame.px[i].r, frame.px[i].g, frame.px[i].b));
        }

        if (marker_pin_ >= 0) {
            digitalWrite(marker_pin_, HIGH);
        }
        pixels.show();
        if (marker_pin_ >= 0) {
            digitalWrite(marker_pin_, LOW);
        }

        const int64_t show_end_us = esp_timer_get_time();
        const uint32_t tx_us = static_cast<uint32_t>(show_end_us - show_start_us);

        // Update stats snapshot
        st.displayed_clock_state = snap.state;
        st.displaying_utc = emitted_utc;
        st.last_segment_id = active_seg_id;
        st.last_tx_us = tx_us;
        if (tx_us > st.max_tx_us) {
            st.max_tx_us = tx_us;
        }
        st.estimated_ma = est_ma;
        st.power_scaled = scaled;
        st.preview_frame = frame;

        if (emitted_utc) {
            st.last_code = emitted_code;
            st.last_counter = frame_counter;
            st.last_slot_utc_ms = emitted_slot_ms;
            ++st.emitted_frames;
            frame_counter = static_cast<uint16_t>((frame_counter + 1U) & COUNTER_MASK);

            st.last_lateness_us = lateness_us;
            if (lateness_us > st.max_lateness_us) {
                st.max_lateness_us = lateness_us;
            }
            st.lateness_samples_us[ring_idx] = lateness_us;
            ring_idx = (ring_idx + 1U) % LATENESS_RING_CAP;
            if (st.lateness_count < LATENESS_RING_CAP) {
                ++st.lateness_count;
            }
        } else {
            st.last_code = (cfg.mode == OperatingMode::TEST_STATIC_CODE) ? cfg.static_code : 0ULL;
        }

        publishStats(st);

        // Notify Core-0 flash writer about the post-show safe window (D24).
        if (post_show_cb_ != nullptr) {
            const int64_t next_slot_mono = scheduled_is_utc
                ? snap.monoUsForUtc(static_cast<int64_t>(last_slot_idx + 1ULL) * tick_us)
                : next_non_utc_mono_us;
            if (next_slot_mono - show_end_us > MIN_POST_SHOW_GAP_US) {
                post_show_cb_(show_end_us, next_slot_mono, post_show_ctx_);
            }
        }
    }
}

}  // namespace clapper
