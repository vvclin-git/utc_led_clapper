#pragma once

#include "protocol.h"

#include <cstdint>

namespace clapper {

constexpr uint8_t DEFAULT_BRIGHTNESS = 16;  // Spec correction: validated default
constexpr uint8_t MAX_BRIGHTNESS = 64;      // D4/D5 allowed range: 0..64
constexpr uint32_t MAX_CURRENT_MA = 500;    // D4/D5 software current cap
constexpr uint32_t QUIESCENT_MA_TOTAL = 64; // ~1 mA per WS2812B

// Returns conservative integer ceiling estimate in milliamps.
uint32_t estimateFrameCurrentMa(const RgbFrame& frame);

// Scales all RGB values uniformly if estimated current exceeds max_ma.
// Returns true if scaling was applied.
bool applyPowerBudget(RgbFrame& frame, uint32_t max_ma = MAX_CURRENT_MA);

}  // namespace clapper
