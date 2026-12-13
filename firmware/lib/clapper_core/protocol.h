#pragma once

#include <cstddef>
#include <cstdint>

namespace clapper {

constexpr uint8_t MATRIX_WIDTH = 8;
constexpr uint8_t MATRIX_HEIGHT = 8;
constexpr uint16_t LED_COUNT = 64;

constexpr uint64_t UTC_MASK = (1ULL << 44) - 1ULL;
constexpr uint16_t COUNTER_MASK = 0x0FFFU;

// Reject timestamps before 2024-01-01T00:00:00Z.
constexpr uint64_t MIN_VALID_UTC_MS = 1704067200000ULL;

struct Rgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
};

struct RgbFrame {
    Rgb px[LED_COUNT]{};
};

enum class LedColor : uint8_t {
    GREEN = 0,
    RED = 1,
    BLUE = 2,
    WHITE = 3,
};

struct MatrixOrientation {
    bool serpentine = false;       // Spec correction: row-major default (matches v0.1)
    uint8_t rotation_deg_idx = 0;  // 0=0 deg, 1=90 deg CW, 2=180 deg, 3=270 deg CW
    bool mirror_x = false;
    bool mirror_y = false;
};

uint8_t calculateCrc8(const uint8_t* data, size_t length);

uint64_t slotBoundaryMs(uint64_t utc_us, uint32_t tick_ms);

uint64_t encodeTimeCode(uint64_t slot_utc_ms, uint16_t counter);

bool decodeTimeCode(uint64_t code, uint64_t& utc_ms_out, uint16_t& counter_out);

uint16_t mapLogicalToPhysical(
    uint8_t row,
    uint8_t col,
    const MatrixOrientation& orient
);

Rgb colorFromEnum(LedColor color, uint8_t brightness);

void renderBitmaskToFrame(
    uint64_t mask,
    Rgb on_color,
    const MatrixOrientation& orient,
    RgbFrame& out
);

void renderCodeToFrame(
    uint64_t code,
    LedColor color,
    uint8_t brightness,
    const MatrixOrientation& orient,
    RgbFrame& out
);

}  // namespace clapper
