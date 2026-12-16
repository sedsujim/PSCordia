#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace pscordia {

enum class ConnectionStatus : int {
    Disconnected = 0,
    Connecting = 1,
    Connected = 2,
    Reconnecting = 3,
    Error = 4
};

enum class VoiceStatus : int {
    Disconnected = 0,
    Connecting = 1,
    Handshaking = 2,
    Connected = 3,
    Error = 4
};

enum class StreamStatus : int {
    Idle = 0,
    Connecting = 1,
    Watching = 2,
    Broadcasting = 3,
    Error = 4
};

enum class ChannelType : int {
    GuildText = 0,
    DM = 1,
    GuildVoice = 2,
    GroupDM = 3,
    GuildCategory = 4,
    GuildAnnouncement = 5,
    GuildStageVoice = 13,
    Unknown = -1
};

struct UserSelf {
    std::string id;
    std::string username;
    std::string globalName;
    std::string discriminator;
    std::string avatar;
};

struct Guild {
    std::string id;
    std::string name;
};

struct Channel {
    std::string id;
    std::string guildId;
    std::string name;
    ChannelType type = ChannelType::Unknown;
    int position = 0;

    bool isTextLike() const {
        return type == ChannelType::GuildText ||
               type == ChannelType::GuildAnnouncement ||
               type == ChannelType::DM ||
               type == ChannelType::GroupDM;
    }

    bool isVoiceLike() const {
        return type == ChannelType::GuildVoice ||
               type == ChannelType::GuildStageVoice;
    }
};

struct Message {
    std::string id;
    std::string channelId;
    std::string authorId;
    std::string authorName;
    std::string content;
    std::string timestamp;
};

struct VoiceSpeaker {
    std::string userId;
    std::string displayName;
    std::string avatar;
    uint32_t ssrc = 0;
    bool speaking = false;
    bool selfMute = false;
    bool selfDeaf = false;
    bool selfStream = false;
    int localVolume = 100;
    bool localMuted = false;
};

struct ActiveStream {
    std::string streamKey;
    std::string guildId;
    std::string channelId;
    std::string userId;
    std::string username;
};

const char* connectionStatusLabel(ConnectionStatus status);
const char* voiceStatusLabel(VoiceStatus status);
const char* streamStatusLabel(StreamStatus status);

nlohmann::json toJson(const UserSelf& u);
UserSelf userSelfFromJson(const nlohmann::json& j);

nlohmann::json toJson(const Guild& g);
Guild guildFromJson(const nlohmann::json& j);

nlohmann::json toJson(const Channel& c);
Channel channelFromJson(const nlohmann::json& j);

nlohmann::json toJson(const Message& m);
Message messageFromJson(const nlohmann::json& j);

nlohmann::json toJson(const VoiceSpeaker& s);
VoiceSpeaker voiceSpeakerFromJson(const nlohmann::json& j);

nlohmann::json toJson(const ActiveStream& s);
ActiveStream activeStreamFromJson(const nlohmann::json& j);

}  // namespace pscordia
