#pragma once

#include <cstdint>

namespace pscordia {

class Ps4System {
public:
    Ps4System() = default;
    ~Ps4System();

    Ps4System(const Ps4System&) = delete;
    Ps4System& operator=(const Ps4System&) = delete;

    // Debe llamarse DESPUES de AppUi::init() (SDL_Init(SDL_INIT_VIDEO) ya carga
    // SYSTEM_SERVICE, USER_SERVICE, PAD y AUDIOOUT e inicializa UserService).
    bool initAfterSdl();
    void shutdown();
    void bootstrapDataAssets();
    bool isDaemonInstalled(const char* titleId) const;
    bool tryLaunchDaemon(const char* titleId);
    [[noreturn]] void exitApp();

    int32_t userId() const { return userId_; }
    bool isNetworkReady() const { return netReady_; }

private:
    bool initialized_ = false;
    bool netReady_ = false;
    int32_t userId_ = 0;
};

}  // namespace pscordia
