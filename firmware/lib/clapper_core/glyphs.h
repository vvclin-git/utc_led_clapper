#pragma once

#include "protocol.h"

#include <cstdint>

namespace clapper {

enum class StateGlyph : uint8_t {
    UNSYNCED = 0,
    SYNCING = 1,
    EXPIRED = 2,
    STEP_BLANK = 3,
};

enum class OperatingMode : uint8_t {
    UTC = 0,
    TEST_SINGLE_PIXEL = 1,
    TEST_ALL_ON = 2,
    TEST_ALL_OFF = 3,
    TEST_CHECKERBOARD = 4,
    TEST_STATIC_CODE = 5,
    TEST_ORIENTATION = 6,
};

constexpr uint8_t SYNCING_CHASE_STEPS = 28;

// Returns the 64-bit logical mask (MSB = row 0 col 0) for a state glyph at anim_step.
uint64_t stateGlyphMask(StateGlyph glyph, uint32_t anim_step);

// Returns the RGB color used for a state glyph (dim, non-timecode colors).
Rgb stateGlyphColor(StateGlyph glyph);

// Renders a non-timecode state glyph with power budget enforcement.
void renderStateGlyph(
    StateGlyph glyph,
    uint32_t anim_step,
    const MatrixOrientation& orient,
    uint32_t max_current_ma,
    RgbFrame& out
);

// Renders a diagnostic test mode pattern with power budget enforcement.
void renderTestMode(
    OperatingMode mode,
    uint32_t anim_step,
    LedColor color,
    uint8_t brightness,
    uint64_t static_code,
    const MatrixOrientation& orient,
    uint32_t max_current_ma,
    RgbFrame& out
);

}  // namespace clapper
