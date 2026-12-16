#pragma once

#include <cstddef>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace pscordia {

enum class LogLevel {
    Debug,
    Info,
    Warn,
    Error
};

class Logger {
public:
    static Logger& instance();

    void setFilePath(const std::string& path, bool enabled);
    void log(LogLevel level, const std::string& tag, const std::string& message);

    std::vector<std::string> recentLines(size_t maxCount = 60) const;

private:
    Logger() = default;

    mutable std::mutex mutex_;
    std::deque<std::string> history_;
    std::string filePath_;
    bool fileEnabled_ = false;
    std::ofstream logFile_;
    static constexpr size_t kMaxHistoryLines = 200;
};

#define PSC_LOG_INFO(tag, msg)  ::pscordia::Logger::instance().log(::pscordia::LogLevel::Info, (tag), (msg))
#define PSC_LOG_WARN(tag, msg)  ::pscordia::Logger::instance().log(::pscordia::LogLevel::Warn, (tag), (msg))
#define PSC_LOG_ERROR(tag, msg) ::pscordia::Logger::instance().log(::pscordia::LogLevel::Error, (tag), (msg))

}  // namespace pscordia
