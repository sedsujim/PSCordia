#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace pscordia {

struct ActiveGameInfo {
    std::string titleId;
    std::string name;
    std::string applicationId;
    int64_t startEpochMs = 0;
};

class Ps4GameTracker {
public:
    void init();

    // Consulta el juego PS4 en primer plano y acumula tiempo jugado local.
    // Retorna true si el juego activo cambió desde la última llamada.
    bool poll(int64_t nowEpochMs, ActiveGameInfo& outCurrent);

    ActiveGameInfo current() const;

private:
    struct CustomGameOverride {
        std::string name;
        std::string applicationId;
    };

    struct PlaytimeEntry {
        std::string name;
        uint64_t seconds = 0;
    };

    void ensureDynamicApis();
    std::string detectForegroundTitleId();
    bool isIgnoredTitleId(const std::string& titleId) const;
    void resolveGameInfo(const std::string& titleId, std::string& outName, std::string& outAppId) const;
    void loadCustomOverrides();
    void loadTitleCache();
    void saveTitleCache() const;
    void loadPlaytime();
    void savePlaytime() const;
    bool lookupDetectableIndex(const std::string& normTitle, std::string& outName, std::string& outAppId) const;
    void accumulatePlaytimeLocked(int64_t nowEpochMs);

    mutable std::mutex mutex_;
    bool initialized_ = false;
    bool apisResolved_ = false;
    ActiveGameInfo active_;
    int64_t lastTickMs_ = 0;
    int64_t lastSaveMs_ = 0;

    std::unordered_map<std::string, CustomGameOverride> customOverrides_;
    mutable std::unordered_map<std::string, std::string> titleCache_;
    std::unordered_map<std::string, PlaytimeEntry> playtime_;
};

}  // namespace pscordia
