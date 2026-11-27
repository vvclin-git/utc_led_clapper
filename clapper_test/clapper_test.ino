
#include <WiFi.h>
#include <Adafruit_NeoPixel.h>
#include <time.h>
#include <sys/time.h>
#include <esp_sntp.h>
#include <atomic>

// ============================================================
// User configuration
// ============================================================

#include "wifi_config.h"

const char* NTP_SERVER_1 = "pool.ntp.org";
const char* NTP_SERVER_2 = "time.google.com";

// ============================================================
// Hardware configuration
// ============================================================

constexpr uint8_t LED_PIN = 14;
constexpr uint8_t MATRIX_WIDTH = 8;
constexpr uint8_t MATRIX_HEIGHT = 8;
constexpr uint16_t LED_COUNT = 64;

constexpr uint8_t LED_LEVEL = 16;
constexpr bool SERPENTINE = false;

// ============================================================
// Timing configuration
// ============================================================

constexpr uint32_t UPDATE_INTERVAL_MS = 100;
constexpr uint32_t WIFI_RETRY_MS = 10000;
constexpr uint32_t NTP_SYNC_INTERVAL_MS = 60000;

constexpr uint64_t UTC_MASK = (1ULL << 44) - 1;
constexpr uint16_t COUNTER_MASK = 0x0FFF;

// Reject invalid timestamps before 2024-01-01.
constexpr uint64_t MIN_VALID_UTC_MS = 1704067200000ULL;

// ============================================================
// Global state
// ============================================================

Adafruit_NeoPixel pixels(
    LED_COUNT,
    LED_PIN,
    NEO_GRB + NEO_KHZ800
);

std::atomic<bool> ntpSynced(false);
std::atomic<uint32_t> lastNtpSyncMs(0);

uint16_t frameCounter = 0;

uint64_t lastTimeSlot = UINT64_MAX;

uint32_t lastWiFiRetryMs = 0;
uint32_t lastStatusMs = 0;

bool previousWiFiConnected = false;

// ============================================================
// LED matrix mapping
// ============================================================

uint16_t pixelIndex(uint8_t row, uint8_t col) {
    if (SERPENTINE && (row % 2 == 1)) {
        col = MATRIX_WIDTH - 1 - col;
    }

    return row * MATRIX_WIDTH + col;
}

// ============================================================
// CRC-8
// Polynomial: 0x07
// Initial value: 0x00
// MSB first, no reflection, no final XOR
// ============================================================

uint8_t calculateCRC8(
    const uint8_t* data,
    size_t length
) {
    uint8_t crc = 0x00;

    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];

        for (uint8_t bit = 0; bit < 8; bit++) {
            if (crc & 0x80) {
                crc = (crc << 1) ^ 0x07;
            } else {
                crc <<= 1;
            }
        }
    }

    return crc;
}

// ============================================================
// UTC timestamp
// ============================================================

uint64_t getUtcMilliseconds() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);

    return
        static_cast<uint64_t>(tv.tv_sec) * 1000ULL
        + static_cast<uint64_t>(tv.tv_usec) / 1000ULL;
}

// ============================================================
// NTP synchronization callback
// ============================================================

void onNtpSync(struct timeval* tv) {
    lastNtpSyncMs.store(millis());
    ntpSynced.store(true);
}

// ============================================================
// 64-bit CTK-TIME encoder
//
// Bits 63-20: UTC milliseconds
// Bits 19-8 : Frame counter
// Bits 7-0  : CRC-8
// ============================================================

uint64_t encodeTimeCode(
    uint64_t utcMs,
    uint16_t counter
) {
    uint64_t payload =
        ((utcMs & UTC_MASK) << 12)
        | (counter & COUNTER_MASK);

    uint8_t payloadBytes[7];

    // Convert the 56-bit payload to big-endian bytes.
    for (int i = 0; i < 7; i++) {
        payloadBytes[i] =
            (payload >> ((6 - i) * 8)) & 0xFF;
    }

    uint8_t crc = calculateCRC8(
        payloadBytes,
        sizeof(payloadBytes)
    );

    return (payload << 8) | crc;
}

// ============================================================
// Display time code
// ============================================================

void displayTimeCode(uint64_t code) {
    uint32_t onColor = pixels.Color(
        0,
        LED_LEVEL,
        0
    );

    for (uint8_t row = 0; row < MATRIX_HEIGHT; row++) {
        for (uint8_t col = 0; col < MATRIX_WIDTH; col++) {

            uint8_t logicalIndex =
                row * MATRIX_WIDTH + col;

            uint8_t bitIndex = 63 - logicalIndex;

            bool bitValue =
                ((code >> bitIndex) & 1ULL) != 0;

            pixels.setPixelColor(
                pixelIndex(row, col),
                bitValue ? onColor : 0
            );
        }
    }

    pixels.show();
}

// ============================================================
// Wi-Fi management
// ============================================================

void setupWiFi() {
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);

    Serial.printf(
        "[WiFi] Connecting to %s\n",
        WIFI_SSID
    );

    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    lastWiFiRetryMs = millis();
}

void maintainWiFi() {
    bool connected = WiFi.status() == WL_CONNECTED;

    if (connected && !previousWiFiConnected) {
        Serial.print("[WiFi] Connected. IP: ");
        Serial.println(WiFi.localIP());
    }

    if (!connected && previousWiFiConnected) {
        Serial.println("[WiFi] Connection lost.");
    }

    previousWiFiConnected = connected;

    if (!connected) {
        uint32_t now = millis();

        if (now - lastWiFiRetryMs >= WIFI_RETRY_MS) {
            lastWiFiRetryMs = now;

            Serial.println("[WiFi] Reconnecting...");
            WiFi.reconnect();
        }
    }
}

// ============================================================
// NTP configuration
// ============================================================

void setupNTP() {
    sntp_set_time_sync_notification_cb(onNtpSync);

    // Configure UTC without a timezone offset.
    configTime(
        0,
        0,
        NTP_SERVER_1,
        NTP_SERVER_2
    );

    sntp_set_sync_interval(NTP_SYNC_INTERVAL_MS);

    Serial.println("[NTP] Waiting for synchronization.");
}

// ============================================================
// Serial debug output
// ============================================================

void printTimeCode(
    uint64_t utcMs,
    uint16_t counter,
    uint64_t code,
    uint32_t displayUs,
    uint32_t slotOffsetMs
) {
    time_t seconds = utcMs / 1000ULL;
    struct tm utcTime;

    gmtime_r(&seconds, &utcTime);

    char timeString[32];

    strftime(
        timeString,
        sizeof(timeString),
        "%Y-%m-%dT%H:%M:%S",
        &utcTime
    );

    uint32_t ntpAgeMs =
        millis() - lastNtpSyncMs.load();

    Serial.printf(
        "UTC=%s.%03uZ"
        " | Counter=%04u"
        " | Code=%016llX"
        " | LED_us=%lu"
        " | SlotOffset_ms=%lu"
        " | NTP_age_s=%lu"
        " | WiFi=%s\n",

        timeString,
        static_cast<unsigned>(utcMs % 1000ULL),
        static_cast<unsigned>(counter),
        static_cast<unsigned long long>(code),
        static_cast<unsigned long>(displayUs),
        static_cast<unsigned long>(slotOffsetMs),
        static_cast<unsigned long>(ntpAgeMs / 1000),
        WiFi.status() == WL_CONNECTED
            ? "OK" : "OFFLINE"
    );
}

// ============================================================
// Setup
// ============================================================

void setup() {
    Serial.begin(115200);
    delay(500);

    Serial.println();
    Serial.println("================================");
    Serial.println("CTK-TIME Firmware v0.1");
    Serial.println("ESP32-S3 + WS2812B 8x8");
    Serial.println("================================");

    pixels.begin();
    pixels.clear();
    pixels.show();

    setupWiFi();
    setupNTP();
}

// ============================================================
// Main loop
// ============================================================

void loop() {
    maintainWiFi();

    uint64_t utcMs = getUtcMilliseconds();

    // Keep the LED matrix blank until UTC is valid.
    if (!ntpSynced.load() || utcMs < MIN_VALID_UTC_MS) {

        if (millis() - lastStatusMs >= 1000) {
            lastStatusMs = millis();

            Serial.println(
                "[NTP] Waiting for valid UTC..."
            );
        }

        delay(10);
        return;
    }

    // Align updates to UTC 100 ms time slots.
    uint64_t timeSlot =
        utcMs / UPDATE_INTERVAL_MS;

    if (timeSlot == lastTimeSlot) {
        delay(1);
        return;
    }

    // Measure the actual encoding and display time.
    uint32_t startUs = micros();

    utcMs = getUtcMilliseconds();
    timeSlot = utcMs / UPDATE_INTERVAL_MS;

    lastTimeSlot = timeSlot;

    uint32_t slotOffsetMs =
        utcMs % UPDATE_INTERVAL_MS;

    uint64_t code = encodeTimeCode(
        utcMs,
        frameCounter
    );

    displayTimeCode(code);

    uint32_t displayUs = micros() - startUs;

    printTimeCode(
        utcMs,
        frameCounter,
        code,
        displayUs,
        slotOffsetMs
    );

    // Wrap the 12-bit counter from 4095 back to 0.
    frameCounter =
        (frameCounter + 1) & COUNTER_MASK;
}
