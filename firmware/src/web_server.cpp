#include "web_server.h"

#if CLAPPER_STAGE >= 3

#include "app_controller.h"
#include "web_assets.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <mbedtls/base64.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace clapper {

namespace {

constexpr size_t MAX_JSON_BODY_BYTES = 8192;
constexpr size_t MAX_TOKENS = 8;
constexpr int64_t TOKEN_TTL_US = 24LL * 3600LL * 1000000LL;

struct SessionToken {
    bool active = false;
    char token[33]{};
    int64_t expires_mono_us = 0;
};

struct WebImpl {
    AsyncWebServer server{80};
    SessionToken tokens[MAX_TOKENS]{};
    size_t next_slot = 0;

    void issueToken(char out[33]) {
        static constexpr char kHex[] = "0123456789abcdef";
        uint8_t rnd[16]{};
        esp_fill_random(rnd, sizeof(rnd));
        for (size_t i = 0; i < 16; ++i) {
            out[i * 2] = kHex[(rnd[i] >> 4) & 0x0F];
            out[i * 2 + 1] = kHex[rnd[i] & 0x0F];
        }
        out[32] = '\0';
        SessionToken& st = tokens[next_slot % MAX_TOKENS];
        ++next_slot;
        st.active = true;
        std::memcpy(st.token, out, 33);
        st.expires_mono_us = esp_timer_get_time() + TOKEN_TTL_US;
    }

    bool verifyToken(const char* candidate) const {
        if (candidate == nullptr || std::strlen(candidate) != 32) {
            return false;
        }
        const int64_t now_us = esp_timer_get_time();
        for (size_t i = 0; i < MAX_TOKENS; ++i) {
            if (tokens[i].active && now_us < tokens[i].expires_mono_us) {
                uint8_t diff = 0;
                for (size_t j = 0; j < 32; ++j) {
                    diff |= static_cast<uint8_t>(tokens[i].token[j] ^ candidate[j]);
                }
                if (diff == 0) {
                    return true;
                }
            }
        }
        return false;
    }
};

void sendGzipAsset(
    AsyncWebServerRequest* req,
    const char* content_type,
    const uint8_t* data,
    size_t len
) {
    AsyncWebServerResponse* res = req->beginResponse(200, content_type, data, len);
    res->addHeader("Content-Encoding", "gzip");
    res->addHeader("Cache-Control", "no-cache");
    req->send(res);
}

void sendJsonDoc(AsyncWebServerRequest* req, int status, const JsonDocument& doc) {
    String out;
    serializeJson(doc, out);
    req->send(status, "application/json", out);
}

void sendApiResult(AsyncWebServerRequest* req, const ApiResult& r) {
    JsonDocument doc;
    doc["ok"] = r.ok;
    if (!r.ok && std::strlen(r.error) > 0) {
        doc["error"] = r.error;
    }
    sendJsonDoc(req, r.http_status, doc);
}

bool authorizeRequest(AsyncWebServerRequest* req, AppController* ctrl, WebImpl* impl) {
    if (!req->hasHeader("Authorization")) {
        return false;
    }
    const String hdr = req->getHeader("Authorization")->value();
    if (hdr.startsWith("Bearer ")) {
        const String tok = hdr.substring(7);
        return impl->verifyToken(tok.c_str());
    }
    if (hdr.startsWith("Basic ")) {
        const String b64 = hdr.substring(6);
        uint8_t decoded[128]{};
        size_t out_len = 0;
        if (mbedtls_base64_decode(
                decoded,
                sizeof(decoded) - 1,
                &out_len,
                reinterpret_cast<const unsigned char*>(b64.c_str()),
                b64.length()
            ) != 0) {
            return false;
        }
        decoded[out_len] = '\0';
        const char* colon = std::strchr(reinterpret_cast<const char*>(decoded), ':');
        if (colon == nullptr) {
            return false;
        }
        return ctrl->verifyAdminPassword(colon + 1);
    }
    return false;
}

void sendUnauthorized(AsyncWebServerRequest* req) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "unauthorized";
    sendJsonDoc(req, 401, doc);
}

String urlDecode(const String& in) {
    String out;
    out.reserve(in.length());
    for (size_t i = 0; i < in.length(); ++i) {
        const char c = in[i];
        if (c == '%' && i + 2 < in.length()) {
            char hex[3] = {in[i + 1], in[i + 2], '\0'};
            out += static_cast<char>(std::strtoul(hex, nullptr, 16));
            i += 2;
        } else if (c == '+') {
            out += ' ';
        } else {
            out += c;
        }
    }
    return out;
}

void onJsonBody(
    AsyncWebServerRequest* req,
    uint8_t* data,
    size_t len,
    size_t index,
    size_t total,
    std::function<void(AsyncWebServerRequest*, JsonVariantConst)> handler
) {
    if (total > MAX_JSON_BODY_BYTES) {
        if (req->_tempObject != nullptr) {
            delete static_cast<std::string*>(req->_tempObject);
            req->_tempObject = nullptr;
        }
        JsonDocument err;
        err["ok"] = false;
        err["error"] = "payload_too_large";
        sendJsonDoc(req, 413, err);
        return;
    }

    if (index == 0) {
        auto* buf = new std::string();
        buf->reserve(total);
        req->_tempObject = buf;
    }
    auto* buf = static_cast<std::string*>(req->_tempObject);
    if (buf != nullptr && len > 0) {
        buf->append(reinterpret_cast<const char*>(data), len);
    }
    if (index + len >= total) {
        std::string body_str = buf ? std::move(*buf) : std::string();
        delete buf;
        req->_tempObject = nullptr;

        JsonDocument doc;
        if (!body_str.empty()) {
            DeserializationError derr = deserializeJson(doc, body_str);
            if (derr) {
                JsonDocument err;
                err["ok"] = false;
                err["error"] = "invalid_json";
                sendJsonDoc(req, 400, err);
                return;
            }
        } else {
            doc.to<JsonObject>();
        }
        handler(req, doc.as<JsonVariantConst>());
    }
}

void registerJsonPost(
    WebImpl* impl,
    AppController* ctrl,
    const char* uri,
    bool require_auth,
    std::function<void(AsyncWebServerRequest*, JsonVariantConst)> handler
) {
    impl->server.on(
        uri,
        HTTP_POST,
        [require_auth, ctrl, impl, handler](AsyncWebServerRequest* req) {
            // Handle empty-body POSTs
            if (req->contentLength() == 0) {
                if (require_auth && !authorizeRequest(req, ctrl, impl)) {
                    sendUnauthorized(req);
                    return;
                }
                JsonDocument empty_doc;
                empty_doc.to<JsonObject>();
                handler(req, empty_doc.as<JsonVariantConst>());
            }
        },
        nullptr,
        [require_auth, ctrl, impl, handler](
            AsyncWebServerRequest* req,
            uint8_t* data,
            size_t len,
            size_t index,
            size_t total
        ) {
            onJsonBody(req, data, len, index, total, [=](AsyncWebServerRequest* r, JsonVariantConst body) {
                if (require_auth && !authorizeRequest(r, ctrl, impl)) {
                    sendUnauthorized(r);
                    return;
                }
                handler(r, body);
            });
        }
    );
}

}  // namespace

void WebServerManager::begin(AppController* controller) {
    controller_ = controller;
    auto* impl = new WebImpl();
    impl_ = impl;
    AppController* ctrl = controller_;

    // Static embedded web UI assets
    impl->server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
        sendGzipAsset(req, "text/html; charset=utf-8", WEB_INDEX_HTML_GZ, WEB_INDEX_HTML_GZ_LEN);
    });
    impl->server.on("/style.css", HTTP_GET, [](AsyncWebServerRequest* req) {
        sendGzipAsset(req, "text/css; charset=utf-8", WEB_STYLE_CSS_GZ, WEB_STYLE_CSS_GZ_LEN);
    });
    impl->server.on("/app.js", HTTP_GET, [](AsyncWebServerRequest* req) {
        sendGzipAsset(req, "application/javascript; charset=utf-8", WEB_APP_JS_GZ, WEB_APP_JS_GZ_LEN);
    });

    // Open status GETs (D14/D15/D27: status GETs open, secrets stripped)
    impl->server.on("/api/status", HTTP_GET, [ctrl](AsyncWebServerRequest* req) {
        JsonDocument doc;
        ctrl->fillStatusJson(doc);
        sendJsonDoc(req, 200, doc);
    });
    impl->server.on("/api/time", HTTP_GET, [ctrl](AsyncWebServerRequest* req) {
        JsonDocument doc;
        doc["ok"] = true;
        ctrl->fillTimeJson(doc);
        sendJsonDoc(req, 200, doc);
    });
    impl->server.on("/api/led", HTTP_GET, [ctrl](AsyncWebServerRequest* req) {
        JsonDocument doc;
        doc["ok"] = true;
        ctrl->fillLedJson(doc);
        sendJsonDoc(req, 200, doc);
    });
    impl->server.on("/api/config", HTTP_GET, [ctrl](AsyncWebServerRequest* req) {
        JsonDocument doc;
        doc["ok"] = true;
        ctrl->fillConfigJson(doc);
        sendJsonDoc(req, 200, doc);
    });
    impl->server.on("/api/wifi/profiles", HTTP_GET, [ctrl](AsyncWebServerRequest* req) {
        JsonDocument doc;
        ctrl->fillWifiProfilesJson(doc);
        sendJsonDoc(req, 200, doc);
    });
    impl->server.on("/api/wifi/scan", HTTP_GET, [ctrl](AsyncWebServerRequest* req) {
        JsonDocument doc;
        ctrl->fillWifiScanJson(doc);
        sendJsonDoc(req, 200, doc);
    });
    impl->server.on("/api/logs", HTTP_GET, [ctrl](AsyncWebServerRequest* req) {
        String fmt = req->hasParam("format") ? req->getParam("format")->value() : "json";
        if (fmt.equalsIgnoreCase("csv")) {
            AsyncResponseStream* stream = req->beginResponseStream("text/csv; charset=utf-8");
            stream->addHeader("Content-Disposition", "attachment; filename=\"device_log.csv\"");
            ctrl->streamLogsCsv([stream](const char* data, size_t len) {
                stream->write(reinterpret_cast<const uint8_t*>(data), len);
            });
            req->send(stream);
            return;
        }
        size_t limit = req->hasParam("limit") ? static_cast<size_t>(req->getParam("limit")->value().toInt()) : 100;
        JsonDocument doc;
        ctrl->fillLogsJson(doc, limit);
        sendJsonDoc(req, 200, doc);
    });

    // Auth endpoints
    registerJsonPost(impl, ctrl, "/api/auth/login", false, [ctrl, impl](AsyncWebServerRequest* req, JsonVariantConst body) {
        const char* pw = body["password"] | "";
        if (!ctrl->verifyAdminPassword(pw)) {
            sendUnauthorized(req);
            return;
        }
        char token[33]{};
        impl->issueToken(token);
        JsonDocument doc;
        doc["ok"] = true;
        doc["token"] = token;
        sendJsonDoc(req, 200, doc);
    });

    registerJsonPost(impl, ctrl, "/api/auth/password", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        sendApiResult(req, ctrl->changeAdminPassword(body["old_password"] | "", body["new_password"] | ""));
    });

    // Recording Lock (D26)
    registerJsonPost(impl, ctrl, "/api/lock", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        if (!body["locked"].is<bool>()) {
            sendApiResult(req, ApiResult{400, false, "missing locked boolean"});
            return;
        }
        sendApiResult(req, ctrl->setRecordingLock(body["locked"].as<bool>(), "web"));
    });

    // Time endpoints
    impl->server.on("/api/time/sync", HTTP_POST, [ctrl, impl](AsyncWebServerRequest* req) {
        if (!authorizeRequest(req, ctrl, impl)) {
            sendUnauthorized(req);
            return;
        }
        sendApiResult(req, ctrl->requestNtpSync());
    });

    registerJsonPost(impl, ctrl, "/api/time/config", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        sendApiResult(req, ctrl->updateTimeSettings(body));
    });

    // Wi-Fi endpoints
    impl->server.on("/api/wifi/scan", HTTP_POST, [ctrl, impl](AsyncWebServerRequest* req) {
        if (!authorizeRequest(req, ctrl, impl)) {
            sendUnauthorized(req);
            return;
        }
        sendApiResult(req, ctrl->requestWifiScan());
    });

    registerJsonPost(impl, ctrl, "/api/wifi/profiles", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        sendApiResult(req, ctrl->upsertWifiProfile(body));
    });

    registerJsonPost(impl, ctrl, "/api/wifi/profiles/reorder", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        sendApiResult(req, ctrl->reorderWifiProfiles(body));
    });

    impl->server.on("/api/wifi/profiles", HTTP_DELETE, [ctrl, impl](AsyncWebServerRequest* req) {
        if (!authorizeRequest(req, ctrl, impl)) {
            sendUnauthorized(req);
            return;
        }
        String ssid = req->hasParam("ssid") ? req->getParam("ssid")->value() : "";
        sendApiResult(req, ctrl->deleteWifiProfile(ssid.c_str()));
    });

    registerJsonPost(impl, ctrl, "/api/wifi/connect", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        sendApiResult(req, ctrl->requestWifiConnect(body["ssid"] | ""));
    });

    impl->server.on("/api/wifi/disconnect", HTTP_POST, [ctrl, impl](AsyncWebServerRequest* req) {
        if (!authorizeRequest(req, ctrl, impl)) {
            sendUnauthorized(req);
            return;
        }
        sendApiResult(req, ctrl->requestWifiDisconnect());
    });

    registerJsonPost(impl, ctrl, "/api/wifi/ap", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        sendApiResult(req, ctrl->updateApSettings(body));
    });

    // LED endpoints
    registerJsonPost(impl, ctrl, "/api/led", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        sendApiResult(req, ctrl->updateLedSettings(body));
    });
    registerJsonPost(impl, ctrl, "/api/led/test", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        sendApiResult(req, ctrl->updateLedSettings(body));
    });

    // Config import & system maintenance
    impl->server.on("/api/logs/flush", HTTP_POST, [ctrl, impl](AsyncWebServerRequest* req) {
        if (!authorizeRequest(req, ctrl, impl)) {
            sendUnauthorized(req);
            return;
        }
        if (ctrl->logManager().isRecordingLocked()) {
            sendApiResult(req, ApiResult{423, false, "recording_lock_active"});
            return;
        }
        size_t written = 0;
        if (!ctrl->logManager().flushRamLogsToFlash(&written)) {
            sendApiResult(req, ApiResult{500, false, "flush_failed"});
            return;
        }
        JsonDocument doc;
        doc["ok"] = true;
        doc["flushed"] = static_cast<uint32_t>(written);
        doc["persisted_logs"] = ctrl->logManager().persistedRecordCount();
        sendJsonDoc(req, 200, doc);
    });

    impl->server.on("/api/logs/clear", HTTP_POST, [ctrl, impl](AsyncWebServerRequest* req) {
        if (!authorizeRequest(req, ctrl, impl)) {
            sendUnauthorized(req);
            return;
        }
        if (ctrl->logManager().isRecordingLocked()) {
            sendApiResult(req, ApiResult{423, false, "recording_lock_active"});
            return;
        }
        if (!ctrl->logManager().clearFlashLogs()) {
            sendApiResult(req, ApiResult{500, false, "clear_failed"});
            return;
        }
        JsonDocument doc;
        doc["ok"] = true;
        doc["persisted_logs"] = ctrl->logManager().persistedRecordCount();
        sendJsonDoc(req, 200, doc);
    });

    registerJsonPost(impl, ctrl, "/api/config", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        sendApiResult(req, ctrl->importConfig(body));
    });

    impl->server.on("/api/system/restart", HTTP_POST, [ctrl, impl](AsyncWebServerRequest* req) {
        if (!authorizeRequest(req, ctrl, impl)) {
            sendUnauthorized(req);
            return;
        }
        sendApiResult(req, ctrl->restartDevice(false));
    });

    registerJsonPost(impl, ctrl, "/api/system/reset", true, [ctrl](AsyncWebServerRequest* req, JsonVariantConst body) {
        if (!body["confirm"].as<bool>()) {
            sendApiResult(req, ApiResult{400, false, "confirmation required"});
            return;
        }
        sendApiResult(req, ctrl->factoryReset(false));
    });

    // Support RESTful DELETE /api/wifi/profiles/<ssid>
    impl->server.onNotFound([ctrl, impl](AsyncWebServerRequest* req) {
        if (req->method() == HTTP_DELETE && req->url().startsWith("/api/wifi/profiles/")) {
            if (!authorizeRequest(req, ctrl, impl)) {
                sendUnauthorized(req);
                return;
            }
            const String ssid = urlDecode(req->url().substring(std::strlen("/api/wifi/profiles/")));
            sendApiResult(req, ctrl->deleteWifiProfile(ssid.c_str()));
            return;
        }
        req->send(404, "application/json", "{\"ok\":false,\"error\":\"not_found\"}");
    });

    impl->server.begin();
}

}  // namespace clapper

#endif
