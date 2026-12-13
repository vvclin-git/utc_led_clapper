#include "app_controller.h"
#include "usb_serial.h"

#if CLAPPER_STAGE >= 3
#include "web_server.h"
#endif

#include <Arduino.h>

namespace {

clapper::AppController g_controller;
clapper::UsbSerial g_usb;

#if CLAPPER_STAGE >= 3
clapper::WebServerManager g_web;
#endif

}  // namespace

void setup() {
    Serial.begin(115200);
    delay(200);

    g_controller.begin(
        static_cast<uint8_t>(CLAPPER_LED_PIN),
        static_cast<int8_t>(CLAPPER_MARKER_PIN),
        static_cast<int8_t>(CLAPPER_RESET_BTN_PIN)
    );
    g_usb.begin(&g_controller);

#if CLAPPER_STAGE >= 3
    g_web.begin(&g_controller);
#endif
}

void loop() {
    g_controller.housekeepingTick();
    delay(50);
}
