#pragma once

#include <cstdint>
#include <string>

namespace pscordia {

enum class AccountType {
    User,
    Bot
};

enum class AudioOutPortPreference : int32_t {
    Main = 0,
    Bgm = 1,
    Voice = 2,
    Personal = 3
};

struct AudioConfig {
    AudioOutPortPreference outputPort = AudioOutPortPreference::Voice;
    float inputGain = 1.0f;
    float outputVolume = 1.0f;
    float vadThreshold = 0.015f;
    bool startMuted = false;
};

struct AppConfig {
    std::string token;
    AccountType accountType = AccountType::User;
    int clientBuildNumber = 350000;
    std::string locale = "es-ES";
    std::string gatewayUrl = "wss://gateway.discord.gg/?v=10&encoding=json";
    std::string restBaseUrl = "https://discord.com/api/v10";
    uint16_t ipcPort = 41907;
    bool verifyTls = true;
    bool logToFile = true;
    AudioConfig audio;
};

constexpr const char* kDefaultDataDir = "/data/pscordia";
constexpr const char* kDefaultConfigPath = "/data/pscordia/config.json";
constexpr const char* kAltCaseConfigPath = "/data/PSCordia/config.json";
constexpr const char* kFallbackConfigPath = "/data/ps4discord/config.json";
constexpr const char* kDefaultDataCaBundlePath = "/data/pscordia/cacert.pem";
constexpr const char* kDefaultAppCaBundlePath = "/app0/assets/cacert.pem";
constexpr const char* kDefaultFontPath = "/app0/assets/fonts/DejaVuSans.ttf";
constexpr const char* kDefaultLogoBmpPath = "/app0/assets/logo.bmp";
constexpr const char* kDefaultDaemonLogPath = "/data/pscordia/pscordiad.log";
constexpr const char* kDefaultUiLogPath = "/data/pscordia/pscordia_ui.log";

bool loadConfig(const std::string& path, AppConfig& outConfig, std::string& outError);
bool loadConfigWithFallback(AppConfig& outConfig, std::string& outLoadedPath, std::string& outError);
bool ensureDataDirectory(const std::string& dirPath);
std::string resolveCaBundlePath();

}  // namespace pscordia
