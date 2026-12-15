#include "pscordia/platform/ps4_ime.hpp"
#include "pscordia/core/logger.hpp"

#include <cstring>

#ifdef __PS4__
#include <orbis/ImeDialog.h>
#endif

namespace pscordia {

std::vector<uint16_t> Ps4Ime::utf8ToUtf16(const std::string& utf8) {
    std::vector<uint16_t> out;
    size_t i = 0;
    const size_t n = utf8.size();
    while (i < n) {
        uint32_t cp = 0;
        const uint8_t c = static_cast<uint8_t>(utf8[i]);
        if (c < 0x80) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(utf8[i + 1]) & 0x3F);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            cp = ((c & 0x0F) << 12) |
                 ((static_cast<uint8_t>(utf8[i + 1]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(utf8[i + 2]) & 0x3F);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            cp = ((c & 0x07) << 18) |
                 ((static_cast<uint8_t>(utf8[i + 1]) & 0x3F) << 12) |
                 ((static_cast<uint8_t>(utf8[i + 2]) & 0x3F) << 6) |
                 (static_cast<uint8_t>(utf8[i + 3]) & 0x3F);
            i += 4;
        } else {
            cp = 0xFFFD;
            i += 1;
        }

        if (cp <= 0xFFFF) {
            out.push_back(static_cast<uint16_t>(cp));
        } else {
            cp -= 0x10000;
            out.push_back(static_cast<uint16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<uint16_t>(0xDC00 + (cp & 0x3FF)));
        }
    }
    out.push_back(0);
    return out;
}

std::string Ps4Ime::utf16ToUtf8(const uint16_t* utf16, size_t maxUnits) {
    std::string out;
    if (!utf16) {
        return out;
    }

    for (size_t i = 0; i < maxUnits; ++i) {
        const uint16_t w1 = utf16[i];
        if (w1 == 0) {
            break;
        }
        uint32_t cp = w1;
        if (w1 >= 0xD800 && w1 <= 0xDBFF && (i + 1) < maxUnits) {
            const uint16_t w2 = utf16[i + 1];
            if (w2 >= 0xDC00 && w2 <= 0xDFFF) {
                cp = 0x10000 + (((static_cast<uint32_t>(w1 - 0xD800)) << 10) | (w2 - 0xDC00));
                ++i;
            }
        }

        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

bool Ps4Ime::open(int32_t userId,
                  const std::string& titleUtf8,
                  const std::string& placeholderUtf8,
                  const std::string& initialUtf8,
                  size_t maxChars) {
    if (active_) {
        return false;
    }

    titleUtf16_ = utf8ToUtf16(titleUtf8);
    placeholderUtf16_ = utf8ToUtf16(placeholderUtf8);

    std::vector<uint16_t> init16 = utf8ToUtf16(initialUtf8);
    textBufUtf16_.assign(maxChars + 1, 0);
    const size_t copyCount = init16.size() < textBufUtf16_.size() ? init16.size() : textBufUtf16_.size();
    std::memcpy(textBufUtf16_.data(), init16.data(), copyCount * sizeof(uint16_t));
    textBufUtf16_.back() = 0;

#ifdef __PS4__
    OrbisImeDialogSetting setting {};
    std::memset(&setting, 0, sizeof(setting));
    setting.userId = static_cast<uint32_t>(userId);
    setting.type = ORBIS_TYPE_DEFAULT;
    setting.supportedLanguages = 0;
    setting.enterLabel = ORBIS_BUTTON_LABEL_SEND;
    setting.inputMethod = ORBIS__DEFAULT;
    setting.filter = nullptr;
    setting.option = 0;
    setting.maxTextLength = static_cast<uint32_t>(maxChars);
    setting.inputTextBuffer = reinterpret_cast<wchar_t*>(textBufUtf16_.data());
    setting.posx = 0.0f;
    setting.posy = 0.0f;
    setting.horizontalAlignment = ORBIS_H_CENTER;
    setting.verticalAlignment = ORBIS_V_CENTER;
    setting.placeholder = reinterpret_cast<const wchar_t*>(placeholderUtf16_.data());
    setting.title = reinterpret_cast<const wchar_t*>(titleUtf16_.data());

    const int32_t rc = sceImeDialogInit(&setting, nullptr);
    if (rc < 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sceImeDialogInit failed: 0x%08X", static_cast<unsigned>(rc));
        PSC_LOG_ERROR("IME", buf);
        return false;
    }
    active_ = true;
    return true;
#else
    (void)userId;
    active_ = true;
    return true;
#endif
}

ImeState Ps4Ime::poll(std::string& outTextUtf8) {
    if (!active_) {
        return ImeState::Idle;
    }

#ifdef __PS4__
    const OrbisDialogStatus st = sceImeDialogGetStatus();
    if (st == ORBIS_DIALOG_STATUS_RUNNING || st == ORBIS_DIALOG_STATUS_NONE) {
        return ImeState::Running;
    }

    OrbisDialogResult res {};
    std::memset(&res, 0, sizeof(res));
    sceImeDialogGetResult(&res);
    sceImeDialogTerm();
    active_ = false;

    if (res.endstatus == ORBIS_DIALOG_OK) {
        outTextUtf8 = utf16ToUtf8(textBufUtf16_.data(), textBufUtf16_.size());
        return ImeState::Confirmed;
    }
    return ImeState::Canceled;
#else
    active_ = false;
    outTextUtf8 = utf16ToUtf8(textBufUtf16_.data(), textBufUtf16_.size());
    return ImeState::Canceled;
#endif
}

void Ps4Ime::abort() {
    if (!active_) {
        return;
    }
#ifdef __PS4__
    sceImeDialogAbort();
    sceImeDialogTerm();
#endif
    active_ = false;
}

}  // namespace pscordia
