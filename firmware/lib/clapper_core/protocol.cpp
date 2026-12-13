#include "protocol.h"

namespace clapper {

uint8_t calculateCrc8(const uint8_t* data, size_t length) {
    uint8_t crc = 0x00;
    for (size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; ++bit) {
            if (crc & 0x80U) {
                crc = static_cast<uint8_t>((crc << 1) ^ 0x07U);
            } else {
                crc = static_cast<uint8_t>(crc << 1);
            }
        }
    }
    return crc;
}

uint64_t slotBoundaryMs(uint64_t utc_us, uint32_t tick_ms) {
    if (tick_ms == 0) {
        tick_ms = 100;
    }
    const uint64_t tick_us = static_cast<uint64_t>(tick_ms) * 1000ULL;
    return (utc_us / tick_us) * static_cast<uint64_t>(tick_ms);
}

uint64_t encodeTimeCode(uint64_t slot_utc_ms, uint16_t counter) {
    const uint64_t payload =
        ((slot_utc_ms & UTC_MASK) << 12) |
        static_cast<uint64_t>(counter & COUNTER_MASK);

    uint8_t payload_bytes[7]{};
    for (int i = 0; i < 7; ++i) {
        payload_bytes[i] = static_cast<uint8_t>((payload >> ((6 - i) * 8)) & 0xFFU);
    }

    const uint8_t crc = calculateCrc8(payload_bytes, sizeof(payload_bytes));
    return (payload << 8) | static_cast<uint64_t>(crc);
}

bool decodeTimeCode(uint64_t code, uint64_t& utc_ms_out, uint16_t& counter_out) {
    uint8_t bytes[8]{};
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<uint8_t>((code >> ((7 - i) * 8)) & 0xFFU);
    }
    if (calculateCrc8(bytes, 7) != bytes[7]) {
        return false;
    }
    const uint64_t utc_ms = (code >> 20) & UTC_MASK;
    if (utc_ms < MIN_VALID_UTC_MS) {
        return false;
    }
    utc_ms_out = utc_ms;
    counter_out = static_cast<uint16_t>((code >> 8) & COUNTER_MASK);
    return true;
}

uint16_t mapLogicalToPhysical(
    uint8_t row,
    uint8_t col,
    const MatrixOrientation& orient
) {
    uint8_t r = row & 0x07U;
    uint8_t c = col & 0x07U;

    if (orient.mirror_x) {
        c = static_cast<uint8_t>(MATRIX_WIDTH - 1U - c);
    }
    if (orient.mirror_y) {
        r = static_cast<uint8_t>(MATRIX_HEIGHT - 1U - r);
    }

    uint8_t rr = r;
    uint8_t cc = c;
    switch (orient.rotation_deg_idx & 0x03U) {
        case 1:  // 90 deg CW
            rr = c;
            cc = static_cast<uint8_t>(MATRIX_WIDTH - 1U - r);
            break;
        case 2:  // 180 deg
            rr = static_cast<uint8_t>(MATRIX_HEIGHT - 1U - r);
            cc = static_cast<uint8_t>(MATRIX_WIDTH - 1U - c);
            break;
        case 3:  // 270 deg CW
            rr = static_cast<uint8_t>(MATRIX_HEIGHT - 1U - c);
            cc = r;
            break;
        case 0:
        default:
            break;
    }

    if (orient.serpentine && (rr % 2U == 1U)) {
        cc = static_cast<uint8_t>(MATRIX_WIDTH - 1U - cc);
    }
    return static_cast<uint16_t>(rr * MATRIX_WIDTH + cc);
}

Rgb colorFromEnum(LedColor color, uint8_t brightness) {
    switch (color) {
        case LedColor::RED:
            return Rgb{brightness, 0, 0};
        case LedColor::BLUE:
            return Rgb{0, 0, brightness};
        case LedColor::WHITE:
            return Rgb{brightness, brightness, brightness};
        case LedColor::GREEN:
        default:
            return Rgb{0, brightness, 0};
    }
}

void renderBitmaskToFrame(
    uint64_t mask,
    Rgb on_color,
    const MatrixOrientation& orient,
    RgbFrame& out
) {
    for (uint16_t i = 0; i < LED_COUNT; ++i) {
        out.px[i] = Rgb{0, 0, 0};
    }
    for (uint8_t row = 0; row < MATRIX_HEIGHT; ++row) {
        for (uint8_t col = 0; col < MATRIX_WIDTH; ++col) {
            const uint8_t logical_index = static_cast<uint8_t>(row * MATRIX_WIDTH + col);
            const uint8_t bit_index = static_cast<uint8_t>(63U - logical_index);
            const bool bit_value = ((mask >> bit_index) & 1ULL) != 0ULL;
            if (bit_value) {
                const uint16_t phys = mapLogicalToPhysical(row, col, orient);
                out.px[phys] = on_color;
            }
        }
    }
}

void renderCodeToFrame(
    uint64_t code,
    LedColor color,
    uint8_t brightness,
    const MatrixOrientation& orient,
    RgbFrame& out
) {
    renderBitmaskToFrame(code, colorFromEnum(color, brightness), orient, out);
}

}  // namespace clapper
