#pragma once

#include <cstddef>
#include <cstdint>

namespace clapper {

class AppController;

class UsbSerial {
public:
    UsbSerial() = default;

    void begin(AppController* controller);

private:
    static void taskEntry(void* arg);
    void runLoop();
    void handleLine(const char* line);

    AppController* controller_ = nullptr;
    void* task_handle_ = nullptr;
    bool stream_enabled_ = false;
    int64_t last_stream_us_ = 0;
};

}  // namespace clapper
