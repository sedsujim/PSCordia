#pragma once

#include "pscordia/core/config.hpp"
#include "pscordia/core/thread_util.hpp"
#include "pscordia/discord/auth_profile.hpp"
#include "pscordia/discord/models.hpp"
#include "pscordia/discord/tls_websocket.hpp"

#include <atomic>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pscordia {

struct PeerVoiceState {
    std::string guildId;
    std::string channelId;
    std::string userId;
    std::string username;
    std::string avatar;
    bool selfMute = false;
    bool selfDeaf = false;
    bool selfStream = false;
};

struct GatewayCallbacks {
    std::function<void(ConnectionStatus)> onStatus;
    std::function<void(const UserSelf&, const std::vector<Guild>&)> onReady;
    std::function<void(const Message&)> onMessageCreate;
    std::function<void(const std::string& guildId,
                       const std::string& channelId,
                       const std::string& userId,
                       const std::string& sessionId)> onVoiceStateUpdate;
    std::function<void(const std::string& guildId,
                       const std::string& endpoint,
                       const std::string& token)> onVoiceServerUpdate;
    std::function<void(const PeerVoiceState&)> onPeerVoiceStateUpdate;
    std::function<void(const std::string& streamKey,
                       const std::string& rtcServerId,
                       const std::string& rtcChannelId)> onStreamCreate;
    std::function<void(const std::string& streamKey,
                       const std::string& endpoint,
                       const std::string& token)> onStreamServerUpdate;
    std::function<void(const std::string& streamKey)> onStreamDelete;
    std::function<void(const std::string&)> onError;
    std::function<void(const std::string& guildId, const std::vector<Channel>&)> onGuildChannels;
    std::function<void(const std::string& newToken)> onAuthTokenRefresh;
};

class GatewayClient {
public:
    explicit GatewayClient(const AppConfig& config);
    ~GatewayClient();

    GatewayClient(const GatewayClient&) = delete;
    GatewayClient& operator=(const GatewayClient&) = delete;

    void start(GatewayCallbacks callbacks);
    void stop();
    void updateConfig(const AppConfig& config);

    void sendVoiceStateUpdate(const std::string& guildId,
                              const std::string& channelId,
                              bool selfMute,
                              bool selfDeaf);
    void sendStreamCreate(const std::string& guildId, const std::string& channelId);
    void sendStreamDelete(const std::string& streamKey);
    void sendStreamWatch(const std::string& streamKey);
    void sendStreamSetPaused(const std::string& streamKey, bool paused);
    void sendPresenceUpdate(const std::string& gameName,
                            const std::string& applicationId,
                            int64_t startEpochMs);
    void clearPresence();

private:
    void runLoop();
    void handlePayload(const std::vector<uint8_t>& rawPayload);
    void handleLargePayloadSax(const std::vector<uint8_t>& rawPayload);
    void cacheUserProfile(const std::string& uid, const std::string& displayName, const std::string& avatar);
    void cacheMemberObject(const nlohmann::json& memberObj);
    void emitVoiceStates(const std::string& guildId, const nlohmann::json& voiceStates);
    void enqueueOutbound(const std::string& jsonText);
    void flushOutbound();

    AppConfig config_;
    AuthProfile auth_;
    GatewayCallbacks callbacks_;

    TlsWebSocket ws_;
    std::atomic<bool> running_{false};
    LargeStackThread worker_;

    std::mutex txMutex_;
    std::deque<std::string> txQueue_;

    struct CachedUserProfile {
        std::string displayName;
        std::string avatar;
    };
    std::unordered_map<std::string, CachedUserProfile> userProfiles_;

    int heartbeatIntervalMs_ = 41250;
    int64_t lastSeq_ = -1;
    std::string selfUserId_;
};

}  // namespace pscordia
