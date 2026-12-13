#include "power_budget.h"

namespace clapper {

uint32_t estimateFrameCurrentMa(const RgbFrame& frame) {
    uint32_t channel_sum = 0;
    for (uint16_t i = 0; i < LED_COUNT; ++i) {
        channel_sum += static_cast<uint32_t>(frame.px[i].r) +
                       static_cast<uint32_t>(frame.px[i].g) +
                       static_cast<uint32_t>(frame.px[i].b);
    }
    // Each channel at 255 draws ~20 mA; integer ceiling:
    const uint32_t active_ma = (channel_sum * 20U + 254U) / 255U;
    return QUIESCENT_MA_TOTAL + active_ma;
}

bool applyPowerBudget(RgbFrame& frame, uint32_t max_ma) {
    if (max_ma <= QUIESCENT_MA_TOTAL) {
        for (uint16_t i = 0; i < LED_COUNT; ++i) {
            frame.px[i] = Rgb{0, 0, 0};
        }
        return true;
    }

    const uint32_t est = estimateFrameCurrentMa(frame);
    if (est <= max_ma) {
        return false;
    }

    uint32_t channel_sum = 0;
    for (uint16_t i = 0; i < LED_COUNT; ++i) {
        channel_sum += static_cast<uint32_t>(frame.px[i].r) +
                       static_cast<uint32_t>(frame.px[i].g) +
                       static_cast<uint32_t>(frame.px[i].b);
    }
    if (channel_sum == 0) {
        return false;
    }

    const uint32_t allowed_active_ma = max_ma - QUIESCENT_MA_TOTAL;
    // Target: sum * 20 <= allowed_active_ma * 255  => max_sum = (allowed_active_ma * 255) / 20
    const uint32_t max_channel_sum = (allowed_active_ma * 255U) / 20U;

    // Scale with floor arithmetic and verify ceiling estimate does not exceed max_ma.
    uint32_t num = max_channel_sum;
    const uint32_t den = channel_sum;
    for (uint16_t i = 0; i < LED_COUNT; ++i) {
        frame.px[i].r = static_cast<uint8_t>((static_cast<uint32_t>(frame.px[i].r) * num) / den);
        frame.px[i].g = static_cast<uint8_t>((static_cast<uint32_t>(frame.px[i].g) * num) / den);
        frame.px[i].b = static_cast<uint8_t>((static_cast<uint32_t>(frame.px[i].b) * num) / den);
    }

    // Due to ceiling (+254)/255 in estimateFrameCurrentMa, clamp down by 1 step if needed.
    while (estimateFrameCurrentMa(frame) > max_ma) {
        bool changed = false;
        for (uint16_t i = 0; i < LED_COUNT; ++i) {
            if (frame.px[i].r > 0) { --frame.px[i].r; changed = true; }
            if (frame.px[i].g > 0) { --frame.px[i].g; changed = true; }
            if (frame.px[i].b > 0) { --frame.px[i].b; changed = true; }
        }
        if (!changed) break;
    }

    return true;
}

}  // namespace clapper
