#include "pscordia/platform/ps4_pad.hpp"
#include "pscordia/core/logger.hpp"

#include <cstdio>

#ifdef __PS4__
#include <orbis/Pad.h>
#endif

namespace pscordia {

Ps4Pad::~Ps4Pad() {
    shutdown();
}

bool Ps4Pad::init(int32_t userId) {
    if (initialized_) {
        return true;
    }
#ifdef __PS4__
    const int32_t initRc = scePadInit();
    if (initRc < 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "scePadInit returned 0x%08X (may already be initialized)", static_cast<unsigned>(initRc));
        PSC_LOG_WARN("PAD", buf);
    }
    handle_ = scePadOpen(userId, ORBIS_PAD_PORT_TYPE_STANDARD, 0, nullptr);
    if (handle_ < 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "scePadOpen failed: 0x%08X", static_cast<unsigned>(handle_));
        PSC_LOG_ERROR("PAD", buf);
        return false;
    }
#else
    (void)userId;
    handle_ = 1;
#endif
    initialized_ = true;
    PSC_LOG_INFO("PAD", "DualShock 4 ready");
    return true;
}

void Ps4Pad::shutdown() {
    if (!initialized_) {
        return;
    }
#ifdef __PS4__
    if (handle_ >= 0) {
        scePadResetLightBar(handle_);
        scePadClose(handle_);
        handle_ = -1;
    }
#endif
    initialized_ = false;
}

void Ps4Pad::update() {
    prevMask_ = currentMask_;
    currentMask_ = 0;

    if (!initialized_) {
        return;
    }

#ifdef __PS4__
    OrbisPadData data {};
    if (scePadReadState(handle_, &data) < 0 || !data.connected) {
        return;
    }

    const uint32_t b = data.buttons;
    if ((b & ORBIS_PAD_BUTTON_UP) || data.leftStick.y < 64)       currentMask_ |= static_cast<uint32_t>(PadButton::Up);
    if ((b & ORBIS_PAD_BUTTON_DOWN) || data.leftStick.y > 192)    currentMask_ |= static_cast<uint32_t>(PadButton::Down);
    if ((b & ORBIS_PAD_BUTTON_LEFT) || data.leftStick.x < 64)     currentMask_ |= static_cast<uint32_t>(PadButton::Left);
    if ((b & ORBIS_PAD_BUTTON_RIGHT) || data.leftStick.x > 192)   currentMask_ |= static_cast<uint32_t>(PadButton::Right);
    if (b & ORBIS_PAD_BUTTON_CROSS)    currentMask_ |= static_cast<uint32_t>(PadButton::Cross);
    if (b & ORBIS_PAD_BUTTON_CIRCLE)   currentMask_ |= static_cast<uint32_t>(PadButton::Circle);
    if (b & ORBIS_PAD_BUTTON_SQUARE)   currentMask_ |= static_cast<uint32_t>(PadButton::Square);
    if (b & ORBIS_PAD_BUTTON_TRIANGLE) currentMask_ |= static_cast<uint32_t>(PadButton::Triangle);
    if (b & ORBIS_PAD_BUTTON_L1)       currentMask_ |= static_cast<uint32_t>(PadButton::L1);
    if (b & ORBIS_PAD_BUTTON_R1)       currentMask_ |= static_cast<uint32_t>(PadButton::R1);
    if (b & ORBIS_PAD_BUTTON_OPTIONS)  currentMask_ |= static_cast<uint32_t>(PadButton::Options);
    if (b & ORBIS_PAD_BUTTON_L3)       currentMask_ |= static_cast<uint32_t>(PadButton::L3);
    if (b & ORBIS_PAD_BUTTON_R3)       currentMask_ |= static_cast<uint32_t>(PadButton::R3);
    if (b & ORBIS_PAD_BUTTON_L2)       currentMask_ |= static_cast<uint32_t>(PadButton::L2);
    if (b & ORBIS_PAD_BUTTON_R2)       currentMask_ |= static_cast<uint32_t>(PadButton::R2);
#endif
}

bool Ps4Pad::justPressed(PadButton btn) const {
    const uint32_t mask = static_cast<uint32_t>(btn);
    return (currentMask_ & mask) != 0 && (prevMask_ & mask) == 0;
}

bool Ps4Pad::isHeld(PadButton btn) const {
    const uint32_t mask = static_cast<uint32_t>(btn);
    return (currentMask_ & mask) != 0;
}

void Ps4Pad::setLightBar(uint8_t r, uint8_t g, uint8_t b) {
#ifdef __PS4__
    if (initialized_ && handle_ >= 0) {
        OrbisPadColor c { r, g, b, 255 };
        scePadSetLightBar(handle_, &c);
    }
#else
    (void)r;
    (void)g;
    (void)b;
#endif
}

}  // namespace pscordia
