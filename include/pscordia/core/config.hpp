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
    int clientBuildNumber = 480000;
    std::string userAgent;  // Optional: mirrored from phone/PC browser via Wi-Fi QR setup
    std::string locale = "en-US";
    std::string uiLanguage = "en";
    bool autoOpenStage = true;
    std::string gatewayUrl = "wss://gateway.discord.gg/?v=9&encoding=json";
    std::string restBaseUrl = "https://discord.com/api/v9";
    std::string proxyUrl;   // Optional HTTP/SOCKS5 proxy (e.g. "http://192.168.1.50:8080") for blocked regions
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

const char* audioOutPortToString(AudioOutPortPreference port);
bool loadConfig(const std::string& path, AppConfig& outConfig, std::string& outError);
bool loadConfigWithFallback(AppConfig& outConfig, std::string& outLoadedPath, std::string& outError);
bool saveConfig(const std::string& path, const AppConfig& config, std::string& outError);
bool ensureDataDirectory(const std::string& dirPath);
std::string resolveCaBundlePath();

}  // namespace pscordia
