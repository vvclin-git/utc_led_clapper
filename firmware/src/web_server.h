#pragma once

#include <cstddef>
#include <cstdint>

namespace clapper {

class AppController;

class WebServerManager {
public:
    WebServerManager() = default;

    void begin(AppController* controller);

private:
    AppController* controller_ = nullptr;
    void* impl_ = nullptr;
};

}  // namespace clapper
