#pragma once

#include "pscordia/discord/models.hpp"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace pscordia {

constexpr const char* kIpcLoopbackHost = "127.0.0.1";
constexpr uint16_t kDefaultIpcPort = 41907;
constexpr const char* kDaemonBuildVersion = "1.6.4";

enum class DaemonVersionRelation : uint8_t {
    Unknown = 0,
    Legacy = 1,
    Older = 2,
    Same = 3,
    Newer = 4
};

enum class DaemonVersionFieldState : uint8_t {
    Missing = 0,
    ValidString = 1,
    InvalidType = 2
};

struct DaemonStateSnapshot {
    bool configLoaded = false;
    std::string configError;
    ConnectionStatus gatewayStatus = ConnectionStatus::Disconnected;
    VoiceStatus voiceStatus = VoiceStatus::Disconnected;
    bool daveEnabled = false;
    bool daveActive = false;
    bool isEmbedded = false;
    std::string daemonVersion;
    std::string daemonInstanceId;
    DaemonVersionFieldState daemonVersionFieldState = DaemonVersionFieldState::Missing;
    bool micMuted = false;
    float micRms = 0.0f;
    float rxRms = 0.0f;

    UserSelf selfUser;
    std::string activeGuildId;
    std::string activeChannelId;
    std::string voiceGuildId;
    std::string voiceChannelId;
    std::string voiceChannelName;

    std::vector<Guild> guilds;
    std::vector<Channel> channels;
    std::vector<Message> messages;
    std::vector<VoiceSpeaker> speakers;
    std::vector<std::string> recentLogs;

    StreamStatus streamStatus = StreamStatus::Idle;
    std::string activeStreamKey;
    std::string activeStreamLabel;
    std::vector<ActiveStream> availableStreams;
};

namespace ipc {

nlohmann::json makeCmdGetState();
nlohmann::json makeCmdSelectGuild(const std::string& guildId);
nlohmann::json makeCmdSelectChannel(const std::string& guildId, const std::string& channelId);
nlohmann::json makeCmdSendMessage(const std::string& channelId, const std::string& content);
nlohmann::json makeCmdJoinVoice(const std::string& guildId, const std::string& channelId);
nlohmann::json makeCmdLeaveVoice();
nlohmann::json makeCmdSetMute(bool muted);
nlohmann::json makeCmdReloadConfig();
nlohmann::json makeCmdGetLogs();
nlohmann::json makeCmdWatchStream(const std::string& streamKey);
nlohmann::json makeCmdStartGoLive();
nlohmann::json makeCmdStopStream();
nlohmann::json makeCmdSetUserVolume(const std::string& userId, int volumePercent);
nlohmann::json makeCmdSetUserLocalMute(const std::string& userId, bool muted);
nlohmann::json makeCmdTestAudio();

nlohmann::json makeEventStateSnapshot(const DaemonStateSnapshot& s);
nlohmann::json makeEventGatewayStatus(ConnectionStatus status, const UserSelf* selfUser = nullptr);
nlohmann::json makeEventGuilds(const std::vector<Guild>& guilds);
nlohmann::json makeEventChannels(const std::string& guildId, const std::vector<Channel>& channels);
nlohmann::json makeEventMessages(const std::string& channelId, const std::vector<Message>& messages);
nlohmann::json makeEventMessageCreate(const Message& msg);
nlohmann::json makeEventVoiceStatus(VoiceStatus status,
                                    const std::string& guildId,
                                    const std::string& channelId,
                                    const std::string& channelName,
                                    bool micMuted,
                                    bool daveActive);
nlohmann::json makeEventVoiceSpeakers(const std::vector<VoiceSpeaker>& speakers, float micRms, float rxRms = 0.0f);
nlohmann::json makeEventLogs(const std::vector<std::string>& lines);
nlohmann::json makeEventStreamStatus(StreamStatus status,
                                     const std::string& streamKey,
                                     const std::string& label);
nlohmann::json makeEventActiveStreams(const std::vector<ActiveStream>& streams);
nlohmann::json makeEventAudioDiag(const std::string& status);
nlohmann::json makeEventError(const std::string& message);

DaemonVersionRelation compareDaemonVersion(const std::string& remoteVer,
                                             const std::string& localVer = kDaemonBuildVersion);
DaemonVersionRelation compareDaemonVersion(const DaemonStateSnapshot& snap,
                                             const std::string& localVer = kDaemonBuildVersion);
DaemonStateSnapshot parseStateSnapshot(const nlohmann::json& j);
bool parseStateSnapshotSafe(const nlohmann::json& j, DaemonStateSnapshot& out);

}  // namespace ipc

}  // namespace pscordia
