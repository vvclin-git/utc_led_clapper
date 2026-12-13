#include "usb_serial.h"

#include "app_controller.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cctype>
#include <cstdlib>
#include <cstring>

namespace clapper {

namespace {

constexpr size_t LINE_BUF_MAX = 512;

void sendJsonLine(const JsonDocument& doc) {
    serializeJson(doc, Serial);
    Serial.write('\n');
}

void sendError(const char* cmd, const char* err, JsonVariantConst id_var = JsonVariantConst()) {
    JsonDocument doc;
    if (!id_var.isNull()) doc["id"] = id_var;
    doc["ok"] = false;
    if (cmd != nullptr) doc["cmd"] = cmd;
    doc["error"] = err;
    sendJsonLine(doc);
}

}  // namespace

void UsbSerial::begin(AppController* controller) {
    controller_ = controller;
    TaskHandle_t handle = nullptr;
    xTaskCreatePinnedToCore(
        &UsbSerial::taskEntry,
        "usb_serial",
        10240,
        this,
        3,
        &handle,
        0  // Core 0
    );
    task_handle_ = handle;
}

void UsbSerial::taskEntry(void* arg) {
    static_cast<UsbSerial*>(arg)->runLoop();
}

void UsbSerial::handleLine(const char* raw_line) {
    const int64_t rx_mono_us = esp_timer_get_time();

    // Trim leading/trailing whitespace
    while (*raw_line && std::isspace(static_cast<unsigned char>(*raw_line))) {
        ++raw_line;
    }
    if (*raw_line == '\0') {
        return;
    }

    JsonDocument req;
    bool is_json = (raw_line[0] == '{');
    if (is_json) {
        DeserializationError err = deserializeJson(req, raw_line);
        if (err) {
            sendError(nullptr, "invalid_json");
            return;
        }
    }

    char cmd_buf[32]{};
    char arg1_buf[64]{};
    char arg2_buf[64]{};

    if (is_json) {
        const char* c = req["cmd"] | "";
        std::snprintf(cmd_buf, sizeof(cmd_buf), "%s", c);
    } else {
        // Parse space-separated plain text command
        const int n = std::sscanf(raw_line, "%31s %63s %63s", cmd_buf, arg1_buf, arg2_buf);
        if (n < 1) {
            return;
        }
    }
    for (char* p = cmd_buf; *p; ++p) {
        *p = static_cast<char>(std::toupper(static_cast<unsigned char>(*p)));
    }

    JsonVariantConst id_var = is_json ? req["id"].as<JsonVariantConst>() : JsonVariantConst();

    auto replyOkBase = [&](JsonDocument& doc) {
        if (!id_var.isNull()) doc["id"] = id_var;
        doc["ok"] = true;
        doc["cmd"] = cmd_buf;
    };

    if (std::strcmp(cmd_buf, "PING") == 0) {
        JsonDocument doc;
        replyOkBase(doc);
        doc["rx_mono_us"] = rx_mono_us;
        doc["tx_mono_us"] = esp_timer_get_time();
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "GET_TIME") == 0) {
        JsonDocument doc;
        replyOkBase(doc);
        controller_->fillTimeJson(doc);
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "GET_STATUS") == 0) {
        JsonDocument doc;
        controller_->fillStatusJson(doc);
        if (!id_var.isNull()) doc["id"] = id_var;
        doc["cmd"] = cmd_buf;
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "GET_CONFIG") == 0) {
        JsonDocument doc;
        replyOkBase(doc);
        controller_->fillConfigJson(doc);
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "SET_TIME") == 0) {
        int64_t utc_us = 0;
        int64_t u_sync_us = 5000;
        if (is_json) {
            if (req["epoch_us"].is<int64_t>()) {
                utc_us = req["epoch_us"].as<int64_t>();
            } else if (req["epoch_ms"].is<int64_t>()) {
                utc_us = req["epoch_ms"].as<int64_t>() * 1000LL;
            } else {
                sendError(cmd_buf, "missing epoch_ms or epoch_us", id_var);
                return;
            }
            if (req["u_sync_us"].is<int64_t>()) {
                u_sync_us = req["u_sync_us"].as<int64_t>();
            }
        } else {
            if (arg1_buf[0] == '\0') {
                sendError(cmd_buf, "usage: SET_TIME <epoch_ms> [u_sync_us]", id_var);
                return;
            }
            utc_us = std::strtoll(arg1_buf, nullptr, 10) * 1000LL;
            if (arg2_buf[0] != '\0') {
                u_sync_us = std::strtoll(arg2_buf, nullptr, 10);
            }
        }

        const SyncApplyResult res = controller_->submitSyncSample(
            utc_us,
            rx_mono_us,
            u_sync_us,
            TimeSource::USB,
            "usb"
        );
        JsonDocument doc;
        if (!id_var.isNull()) doc["id"] = id_var;
        doc["ok"] = res.accepted;
        doc["cmd"] = cmd_buf;
        doc["accepted"] = res.accepted;
        doc["reject_reason"] = static_cast<int>(res.reject_reason);
        doc["error_us"] = res.error_us;
        doc["started_slew"] = res.started_slew;
        doc["started_step_blank"] = res.started_step_blank;
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "SYNC_NTP") == 0) {
        const ApiResult r = controller_->requestNtpSync();
        if (!r.ok) {
            sendError(cmd_buf, r.error, id_var);
            return;
        }
        JsonDocument doc;
        replyOkBase(doc);
        doc["status"] = "pending";
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "LOCK") == 0) {
        bool target_lock = true;
        if (is_json) {
            if (!req["locked"].is<bool>()) {
                sendError(cmd_buf, "missing boolean locked", id_var);
                return;
            }
            target_lock = req["locked"].as<bool>();
        } else {
            if (strcasecmp(arg1_buf, "ON") == 0 || std::strcmp(arg1_buf, "1") == 0) {
                target_lock = true;
            } else if (strcasecmp(arg1_buf, "OFF") == 0 || std::strcmp(arg1_buf, "0") == 0) {
                target_lock = false;
            } else {
                sendError(cmd_buf, "usage: LOCK ON|OFF", id_var);
                return;
            }
        }
        const ApiResult r = controller_->setRecordingLock(target_lock, "usb");
        JsonDocument doc;
        replyOkBase(doc);
        doc["ok"] = r.ok;
        doc["recording_lock"] = target_lock;
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "TEST_OFFSET") == 0) {
        int64_t delta_us = 0;
        if (is_json) {
            if (req["delta_us"].is<int64_t>()) {
                delta_us = req["delta_us"].as<int64_t>();
            } else if (req["delta_ms"].is<int64_t>()) {
                delta_us = req["delta_ms"].as<int64_t>() * 1000LL;
            } else {
                sendError(cmd_buf, "missing delta_ms or delta_us", id_var);
                return;
            }
        } else {
            if (arg1_buf[0] == '\0') {
                sendError(cmd_buf, "usage: TEST_OFFSET <delta_ms>", id_var);
                return;
            }
            delta_us = std::strtoll(arg1_buf, nullptr, 10) * 1000LL;
        }
        const SyncApplyResult res = controller_->injectTestOffset(delta_us);
        JsonDocument doc;
        if (!id_var.isNull()) doc["id"] = id_var;
        doc["ok"] = res.accepted;
        doc["cmd"] = cmd_buf;
        doc["delta_us"] = delta_us;
        doc["started_slew"] = res.started_slew;
        doc["started_step_blank"] = res.started_step_blank;
        doc["reject_reason"] = static_cast<int>(res.reject_reason);
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "GET_LOGS") == 0) {
        const char* fmt = is_json ? (req["format"] | "json") : (arg1_buf[0] ? arg1_buf : "json");
        if (strcasecmp(fmt, "csv") == 0) {
            JsonDocument hdr;
            replyOkBase(hdr);
            hdr["format"] = "csv";
            hdr["begin"] = true;
            sendJsonLine(hdr);
            controller_->streamLogsCsv([](const char* data, size_t len) {
                Serial.write(reinterpret_cast<const uint8_t*>(data), len);
            });
            Serial.println("---END_CSV---");
            return;
        }
        size_t limit = is_json ? (req["limit"] | 64) : (arg1_buf[0] ? std::strtoul(arg1_buf, nullptr, 10) : 64);
        JsonDocument doc;
        replyOkBase(doc);
        controller_->fillLogsJson(doc, limit);
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "RESET_WIFI") == 0) {
        const ApiResult r = controller_->resetWifi(true);  // USB trusted recovery
        JsonDocument doc;
        replyOkBase(doc);
        doc["ok"] = r.ok;
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "RESTART") == 0) {
        const ApiResult r = controller_->restartDevice(true);
        JsonDocument doc;
        replyOkBase(doc);
        doc["ok"] = r.ok;
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "FACTORY_RESET") == 0) {
        const bool confirmed = is_json
            ? req["confirm"].as<bool>()
            : (strcasecmp(arg1_buf, "CONFIRM") == 0);
        if (!confirmed) {
            sendError(cmd_buf, "confirmation required (FACTORY_RESET CONFIRM)", id_var);
            return;
        }
        const ApiResult r = controller_->factoryReset(true);
        JsonDocument doc;
        replyOkBase(doc);
        doc["ok"] = r.ok;
        sendJsonLine(doc);
        return;
    }

    if (std::strcmp(cmd_buf, "STREAM") == 0) {
        bool en = is_json ? req["enabled"].as<bool>() : (strcasecmp(arg1_buf, "ON") == 0);
        stream_enabled_ = en;
        JsonDocument doc;
        replyOkBase(doc);
        doc["streaming"] = stream_enabled_;
        sendJsonLine(doc);
        return;
    }

    sendError(cmd_buf, "unknown_command", id_var);
}

void UsbSerial::runLoop() {
    char buf[LINE_BUF_MAX]{};
    size_t pos = 0;

    for (;;) {
        while (Serial.available() > 0) {
            const int ch = Serial.read();
            if (ch < 0) break;
            if (ch == '\r') continue;
            if (ch == '\n') {
                buf[pos] = '\0';
                if (pos > 0) {
                    handleLine(buf);
                }
                pos = 0;
            } else if (pos + 1U < LINE_BUF_MAX) {
                buf[pos++] = static_cast<char>(ch);
            } else {
                // Overflow: reset line
                pos = 0;
                sendError(nullptr, "line_too_long");
            }
        }

        if (stream_enabled_) {
            const int64_t now_us = esp_timer_get_time();
            if ((now_us - last_stream_us_) >= 1000000LL) {
                last_stream_us_ = now_us;
                JsonDocument doc;
                doc["event"] = "telemetry";
                controller_->fillTimeJson(doc);
                sendJsonLine(doc);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

}  // namespace clapper
