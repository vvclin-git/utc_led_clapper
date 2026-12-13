#include "glyphs.h"

#include "power_budget.h"

namespace clapper {

namespace {

// 28 outer-perimeter coordinates in clockwise order starting at (0,0).
constexpr uint8_t kPerimeterRow[SYNCING_CHASE_STEPS] = {
    0, 0, 0, 0, 0, 0, 0, 0,
    1, 2, 3, 4, 5, 6, 7,
    7, 7, 7, 7, 7, 7, 7,
    6, 5, 4, 3, 2, 1,
};
constexpr uint8_t kPerimeterCol[SYNCING_CHASE_STEPS] = {
    0, 1, 2, 3, 4, 5, 6, 7,
    7, 7, 7, 7, 7, 7, 7,
    6, 5, 4, 3, 2, 1, 0,
    0, 0, 0, 0, 0, 0,
};

inline uint64_t bitAt(uint8_t row, uint8_t col) {
    const uint8_t logical_idx = static_cast<uint8_t>((row & 7U) * 8U + (col & 7U));
    return 1ULL << (63U - logical_idx);
}

}  // namespace

uint64_t stateGlyphMask(StateGlyph glyph, uint32_t anim_step) {
    switch (glyph) {
        case StateGlyph::UNSYNCED:
            // Center 2x2 block: verified never CRC-8 valid in any D4 orientation.
            return bitAt(3, 3) | bitAt(3, 4) | bitAt(4, 3) | bitAt(4, 4);

        case StateGlyph::SYNCING: {
            // 2-pixel clockwise perimeter chase: verified never CRC-8 valid for any step or D4 orientation.
            const uint32_t i0 = anim_step % SYNCING_CHASE_STEPS;
            const uint32_t i1 = (i0 + 1U) % SYNCING_CHASE_STEPS;
            return bitAt(kPerimeterRow[i0], kPerimeterCol[i0]) |
                   bitAt(kPerimeterRow[i1], kPerimeterCol[i1]);
        }

        case StateGlyph::EXPIRED:
            // Four corner markers: verified never CRC-8 valid in any D4 orientation.
            return bitAt(0, 0) | bitAt(0, 7) | bitAt(7, 0) | bitAt(7, 7);

        case StateGlyph::STEP_BLANK:
        default:
            return 0ULL;
    }
}

Rgb stateGlyphColor(StateGlyph glyph) {
    switch (glyph) {
        case StateGlyph::UNSYNCED:
            // Dim amber
            return Rgb{16, 8, 0};
        case StateGlyph::SYNCING:
            // Dim warm amber-cyan chase (all channels distinct and dim)
            return Rgb{12, 8, 2};
        case StateGlyph::EXPIRED:
            // Dim red corners
            return Rgb{16, 0, 0};
        case StateGlyph::STEP_BLANK:
        default:
            return Rgb{0, 0, 0};
    }
}

void renderStateGlyph(
    StateGlyph glyph,
    uint32_t anim_step,
    const MatrixOrientation& orient,
    uint32_t max_current_ma,
    RgbFrame& out
) {
    uint64_t mask = stateGlyphMask(glyph, anim_step);
    Rgb color = stateGlyphColor(glyph);
    // Gentle pulse on UNSYNCED every 2nd step (alternates 16/8 and 8/4, never off).
    if (glyph == StateGlyph::UNSYNCED && (anim_step % 2U == 1U)) {
        color = Rgb{8, 4, 0};
    }
    renderBitmaskToFrame(mask, color, orient, out);
    applyPowerBudget(out, max_current_ma);
}

void renderTestMode(
    OperatingMode mode,
    uint32_t anim_step,
    LedColor color,
    uint8_t brightness,
    uint64_t static_code,
    const MatrixOrientation& orient,
    uint32_t max_current_ma,
    RgbFrame& out
) {
    if (brightness > MAX_BRIGHTNESS) {
        brightness = MAX_BRIGHTNESS;
    }
    const Rgb c = colorFromEnum(color, brightness);

    switch (mode) {
        case OperatingMode::TEST_SINGLE_PIXEL: {
            const uint8_t idx = static_cast<uint8_t>(anim_step % LED_COUNT);
            const uint8_t row = idx / MATRIX_WIDTH;
            const uint8_t col = idx % MATRIX_WIDTH;
            renderBitmaskToFrame(bitAt(row, col), c, orient, out);
            break;
        }
        case OperatingMode::TEST_ALL_ON:
            renderBitmaskToFrame(0xFFFFFFFFFFFFFFFFULL, c, orient, out);
            break;
        case OperatingMode::TEST_ALL_OFF:
            renderBitmaskToFrame(0ULL, c, orient, out);
            break;
        case OperatingMode::TEST_CHECKERBOARD:
            renderBitmaskToFrame(0xAA55AA55AA55AA55ULL, c, orient, out);
            break;
        case OperatingMode::TEST_STATIC_CODE:
            renderCodeToFrame(static_code, color, brightness, orient, out);
            break;
        case OperatingMode::TEST_ORIENTATION: {
            // Asymmetric arrow/L shape pointing to logical Top-Left (0,0) and Top edge.
            uint64_t mask = 0ULL;
            for (uint8_t r = 0; r < 6; ++r) mask |= bitAt(r, 0);
            for (uint8_t c_idx = 0; c_idx < 4; ++c_idx) mask |= bitAt(0, c_idx);
            mask |= bitAt(1, 1) | bitAt(2, 2);  // Diagonal cue near TL
            renderBitmaskToFrame(mask, c, orient, out);
            break;
        }
        case OperatingMode::UTC:
        default:
            renderBitmaskToFrame(0ULL, c, orient, out);
            break;
    }

    applyPowerBudget(out, max_current_ma);
}

}  // namespace clapper
