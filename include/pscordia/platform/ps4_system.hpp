#pragma once

#include <cstdint>

namespace pscordia {

class Ps4System {
public:
    Ps4System() = default;
    ~Ps4System();

    Ps4System(const Ps4System&) = delete;
    Ps4System& operator=(const Ps4System&) = delete;

    bool init();
    void shutdown();
    void hideSplash();
    void bootstrapDataAssets();

    int32_t userId() const { return userId_; }
    bool isNetworkReady() const { return netReady_; }

private:
    bool initialized_ = false;
    bool netReady_ = false;
    int32_t userId_ = 0;
};

}  // namespace pscordia
