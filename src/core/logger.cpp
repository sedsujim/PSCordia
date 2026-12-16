#include "pscordia/core/logger.hpp"

#include <cstdio>
#include <ctime>
#include <fstream>

#ifdef __PS4__
#include <orbis/libkernel.h>
#endif

namespace pscordia {

namespace {

const char* levelToStr(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "DBG";
        case LogLevel::Info:  return "INF";
        case LogLevel::Warn:  return "WRN";
        case LogLevel::Error: return "ERR";
    }
    return "INF";
}

}  // namespace

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

void Logger::setFilePath(const std::string& path, bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (logFile_.is_open()) {
        logFile_.close();
    }
    filePath_ = path;
    fileEnabled_ = enabled && !path.empty();
    if (fileEnabled_) {
        logFile_.open(filePath_, std::ios::app);
    }
}

void Logger::log(LogLevel level, const std::string& tag, const std::string& message) {
    std::time_t now = std::time(nullptr);
    std::tm tmNow {};
#if defined(_WIN32)
    localtime_s(&tmNow, &now);
#else
    localtime_r(&now, &tmNow);
#endif

    char timeBuf[16] = {0};
    std::snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d:%02d", tmNow.tm_hour, tmNow.tm_min, tmNow.tm_sec);

    std::string formatted = std::string("[") + timeBuf + "][" + levelToStr(level) + "][" + tag + "] " + message;

    std::lock_guard<std::mutex> lock(mutex_);
    std::printf("%s\n", formatted.c_str());
#ifdef __PS4__
    sceKernelDebugOutText(0, (formatted + "\n").c_str());
#endif

    history_.push_back(formatted);
    while (history_.size() > kMaxHistoryLines) {
        history_.pop_front();
    }

    if (fileEnabled_) {
        if (!logFile_.is_open()) {
            logFile_.open(filePath_, std::ios::app);
        }
        if (logFile_.is_open()) {
            logFile_ << formatted << '\n';
            logFile_.flush();
        }
    }
}

std::vector<std::string> Logger::recentLines(size_t maxCount) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    const size_t total = history_.size();
    const size_t start = total > maxCount ? (total - maxCount) : 0;
    out.reserve(total - start);
    for (size_t i = start; i < total; ++i) {
        out.push_back(history_[i]);
    }
    return out;
}

}  // namespace pscordia
