#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pscordia {

enum class ImeState {
    Idle,
    Running,
    Confirmed,
    Canceled,
    Error
};

class Ps4Ime {
public:
    bool open(int32_t userId,
              const std::string& titleUtf8,
              const std::string& placeholderUtf8,
              const std::string& initialUtf8,
              size_t maxChars = 512);

    ImeState poll(std::string& outTextUtf8);
    bool isRunning() const { return active_; }
    void abort();

    static std::vector<uint16_t> utf8ToUtf16(const std::string& utf8);
    static std::string utf16ToUtf8(const uint16_t* utf16, size_t maxUnits);

private:
    bool active_ = false;
    std::vector<uint16_t> titleUtf16_;
    std::vector<uint16_t> placeholderUtf16_;
    std::vector<uint16_t> textBufUtf16_;
};

}  // namespace pscordia
