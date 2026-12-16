#pragma once

#include <cstdint>

namespace pscordia {

enum class PadButton : uint32_t {
    None     = 0,
    Up       = 1u << 0,
    Down     = 1u << 1,
    Left     = 1u << 2,
    Right    = 1u << 3,
    Cross    = 1u << 4,
    Circle   = 1u << 5,
    Square   = 1u << 6,
    Triangle = 1u << 7,
    L1       = 1u << 8,
    R1       = 1u << 9,
    Options  = 1u << 10,
    L3       = 1u << 11,
    R3       = 1u << 12,
    L2       = 1u << 13,
    R2       = 1u << 14
};

inline uint32_t operator|(PadButton a, PadButton b) {
    return static_cast<uint32_t>(a) | static_cast<uint32_t>(b);
}

class Ps4Pad {
public:
    Ps4Pad() = default;
    ~Ps4Pad();

    bool init(int32_t userId);
    void shutdown();
    void update();

    bool justPressed(PadButton btn) const;
    bool isHeld(PadButton btn) const;
    void setLightBar(uint8_t r, uint8_t g, uint8_t b);

private:
    bool initialized_ = false;
    int32_t handle_ = -1;
    uint32_t currentMask_ = 0;
    uint32_t prevMask_ = 0;
};

}  // namespace pscordia
