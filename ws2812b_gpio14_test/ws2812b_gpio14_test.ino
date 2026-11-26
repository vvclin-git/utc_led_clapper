#include <Adafruit_NeoPixel.h>

constexpr uint8_t ledPin = 14;
constexpr uint16_t ledCount = 64;
constexpr uint8_t testLevel = 16;

Adafruit_NeoPixel pixels(ledCount, ledPin, NEO_GRB + NEO_KHZ800);

void setup() {
  pixels.begin();
  pixels.clear();
  pixels.show();
}

void loop() {
  const uint32_t colors[] = {
    pixels.Color(testLevel, 0, 0),
    pixels.Color(0, testLevel, 0),
    pixels.Color(0, 0, testLevel),
    pixels.Color(0, 0, 0),
  };

  for (const uint32_t color : colors) {
    pixels.setPixelColor(0, color);
    pixels.show();
    delay(1000);
  }
}
