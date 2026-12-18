#include "pscordia/core/config.hpp"

#include <cerrno>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sys/stat.h>

namespace pscordia {

namespace {

bool fileIsRegular(const char* path) {
    struct stat st {};
    return path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

AudioOutPortPreference parseOutputPort(const std::string& s) {
    if (s == "bgm" || s == "BGM") {
        return AudioOutPortPreference::Bgm;
    }
    if (s == "main" || s == "MAIN") {
        return AudioOutPortPreference::Main;
    }
    if (s == "personal" || s == "PERSONAL") {
        return AudioOutPortPreference::Personal;
    }
    return AudioOutPortPreference::Voice;
}

}  // namespace

bool ensureDataDirectory(const std::string& dirPath) {
    struct stat st {};
    if (stat(dirPath.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode);
    }
    if (mkdir(dirPath.c_str(), 0777) == 0) {
        return true;
    }
    return errno == EEXIST;
}

std::string resolveCaBundlePath() {
    if (fileIsRegular(kDefaultDataCaBundlePath)) {
        return kDefaultDataCaBundlePath;
    }
    if (fileIsRegular(kDefaultAppCaBundlePath)) {
        return kDefaultAppCaBundlePath;
    }
    return {};
}

bool loadConfig(const std::string& path, AppConfig& outConfig, std::string& outError) {
    outError.clear();

    const auto slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
        ensureDataDirectory(path.substr(0, slash));
    }

    std::ifstream file(path);
    if (!file.is_open()) {
        outError = "No se encontro " + path + ". Copia config.example.json via FTP con tu token.";
        return false;
    }

    nlohmann::json j;
    try {
        file >> j;
    } catch (const std::exception& ex) {
        outError = std::string("JSON invalido en config.json: ") + ex.what();
        return false;
    }

    if (!j.is_object()) {
        outError = "config.json debe ser un objeto JSON.";
        return false;
    }

    outConfig.token = j.value("token", "");
    if (outConfig.token.empty() || outConfig.token == "PUT_YOUR_DISCORD_TOKEN_HERE") {
        outError = "Token vacio o de ejemplo en " + path + ". Configura tu token real.";
        return false;
    }

    const std::string typeStr = j.value("account_type", "user");
    if (typeStr == "bot" || typeStr == "Bot") {
        outConfig.accountType = AccountType::Bot;
    } else if (typeStr == "user" || typeStr == "User") {
        outConfig.accountType = AccountType::User;
    } else {
        outError = "account_type invalido ('" + typeStr + "'). Usa 'user' o 'bot'.";
        return false;
    }

    outConfig.clientBuildNumber = j.value("client_build_number", 350000);
    outConfig.locale = j.value("locale", "es-ES");
    outConfig.gatewayUrl = j.value("gateway_url", "wss://gateway.discord.gg/?v=10&encoding=json");
    outConfig.restBaseUrl = j.value("rest_base_url", "https://discord.com/api/v10");
    outConfig.ipcPort = static_cast<uint16_t>(j.value("ipc_port", 41907));
    outConfig.verifyTls = j.value("verify_tls", true);
    outConfig.logToFile = j.value("log_to_file", true);

    if (j.contains("audio") && j["audio"].is_object()) {
        const auto& a = j["audio"];
        outConfig.audio.outputPort = parseOutputPort(a.value("output_port", "voice"));
        outConfig.audio.inputGain = a.value("input_gain", 1.0f);
        outConfig.audio.outputVolume = a.value("output_volume", 1.0f);
        outConfig.audio.vadThreshold = a.value("vad_threshold", 0.015f);
        outConfig.audio.startMuted = a.value("start_muted", false);
    }

    return true;
}

bool loadConfigWithFallback(AppConfig& outConfig, std::string& outLoadedPath, std::string& outError) {
    ensureDataDirectory(kDefaultDataDir);
    if (fileIsRegular(kDefaultConfigPath)) {
        outLoadedPath = kDefaultConfigPath;
        return loadConfig(kDefaultConfigPath, outConfig, outError);
    }
    if (fileIsRegular(kAltCaseConfigPath)) {
        outLoadedPath = kAltCaseConfigPath;
        return loadConfig(kAltCaseConfigPath, outConfig, outError);
    }
    if (fileIsRegular(kFallbackConfigPath)) {
        outLoadedPath = kFallbackConfigPath;
        return loadConfig(kFallbackConfigPath, outConfig, outError);
    }
    outLoadedPath = kDefaultConfigPath;
    return loadConfig(kDefaultConfigPath, outConfig, outError);
}

}  // namespace pscordia
