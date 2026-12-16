#include "pscordia/ipc/ipc_protocol.hpp"

namespace pscordia {
namespace ipc {

nlohmann::json makeCmdGetState() {
    return {{"cmd", "get_state"}};
}

nlohmann::json makeCmdSelectGuild(const std::string& guildId) {
    return {{"cmd", "select_guild"}, {"guild_id", guildId}};
}

nlohmann::json makeCmdSelectChannel(const std::string& guildId, const std::string& channelId) {
    return {{"cmd", "select_channel"}, {"guild_id", guildId}, {"channel_id", channelId}};
}

nlohmann::json makeCmdSendMessage(const std::string& channelId, const std::string& content) {
    return {{"cmd", "send_message"}, {"channel_id", channelId}, {"content", content}};
}

nlohmann::json makeCmdJoinVoice(const std::string& guildId, const std::string& channelId) {
    return {{"cmd", "join_voice"}, {"guild_id", guildId}, {"channel_id", channelId}};
}

nlohmann::json makeCmdLeaveVoice() {
    return {{"cmd", "leave_voice"}};
}

nlohmann::json makeCmdSetMute(bool muted) {
    return {{"cmd", "set_mute"}, {"muted", muted}};
}

nlohmann::json makeCmdReloadConfig() {
    return {{"cmd", "reload_config"}};
}

nlohmann::json makeCmdGetLogs() {
    return {{"cmd", "get_logs"}};
}

nlohmann::json makeCmdWatchStream(const std::string& streamKey) {
    return {{"cmd", "watch_stream"}, {"stream_key", streamKey}};
}

nlohmann::json makeCmdStartGoLive() {
    return {{"cmd", "start_go_live"}};
}

nlohmann::json makeCmdStopStream() {
    return {{"cmd", "stop_stream"}};
}

nlohmann::json makeCmdSetUserVolume(const std::string& userId, int volumePercent) {
    return {{"cmd", "set_user_volume"}, {"user_id", userId}, {"volume", volumePercent}};
}

nlohmann::json makeCmdSetUserLocalMute(const std::string& userId, bool muted) {
    return {{"cmd", "set_user_local_mute"}, {"user_id", userId}, {"muted", muted}};
}

nlohmann::json makeEventStateSnapshot(const DaemonStateSnapshot& s) {
    nlohmann::json j = {
        {"event", "state_snapshot"},
        {"config_loaded", s.configLoaded},
        {"config_error", s.configError},
        {"gateway_status", static_cast<int>(s.gatewayStatus)},
        {"voice_status", static_cast<int>(s.voiceStatus)},
        {"dave_enabled", s.daveEnabled},
        {"dave_active", s.daveActive},
        {"mic_muted", s.micMuted},
        {"mic_rms", s.micRms},
        {"rx_rms", s.rxRms},
        {"self_user", toJson(s.selfUser)},
        {"active_guild_id", s.activeGuildId},
        {"active_channel_id", s.activeChannelId},
        {"voice_guild_id", s.voiceGuildId},
        {"voice_channel_id", s.voiceChannelId},
        {"voice_channel_name", s.voiceChannelName},
        {"guilds", nlohmann::json::array()},
        {"channels", nlohmann::json::array()},
        {"messages", nlohmann::json::array()},
        {"speakers", nlohmann::json::array()},
        {"logs", s.recentLogs},
        {"stream_status", static_cast<int>(s.streamStatus)},
        {"active_stream_key", s.activeStreamKey},
        {"active_stream_label", s.activeStreamLabel},
        {"available_streams", nlohmann::json::array()}
    };

    for (const auto& g : s.guilds) j["guilds"].push_back(toJson(g));
    for (const auto& c : s.channels) j["channels"].push_back(toJson(c));
    for (const auto& m : s.messages) j["messages"].push_back(toJson(m));
    for (const auto& sp : s.speakers) j["speakers"].push_back(toJson(sp));
    for (const auto& st : s.availableStreams) j["available_streams"].push_back(toJson(st));
    return j;
}

nlohmann::json makeEventGatewayStatus(ConnectionStatus status, const UserSelf* selfUser) {
    nlohmann::json j = {
        {"event", "gateway_status"},
        {"status", static_cast<int>(status)}
    };
    if (selfUser) {
        j["self_user"] = toJson(*selfUser);
    }
    return j;
}

nlohmann::json makeEventGuilds(const std::vector<Guild>& guilds) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& g : guilds) {
        arr.push_back(toJson(g));
    }
    return {{"event", "guilds"}, {"guilds", arr}};
}

nlohmann::json makeEventChannels(const std::string& guildId, const std::vector<Channel>& channels) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& c : channels) {
        arr.push_back(toJson(c));
    }
    return {{"event", "channels"}, {"guild_id", guildId}, {"channels", arr}};
}

nlohmann::json makeEventMessages(const std::string& channelId, const std::vector<Message>& messages) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : messages) {
        arr.push_back(toJson(m));
    }
    return {{"event", "messages"}, {"channel_id", channelId}, {"messages", arr}};
}

nlohmann::json makeEventMessageCreate(const Message& msg) {
    return {{"event", "message_create"}, {"message", toJson(msg)}};
}

nlohmann::json makeEventVoiceStatus(VoiceStatus status,
                                    const std::string& guildId,
                                    const std::string& channelId,
                                    const std::string& channelName,
                                    bool micMuted,
                                    bool daveActive) {
    return {
        {"event", "voice_status"},
        {"status", static_cast<int>(status)},
        {"guild_id", guildId},
        {"channel_id", channelId},
        {"channel_name", channelName},
        {"mic_muted", micMuted},
        {"dave_active", daveActive}
    };
}

nlohmann::json makeEventVoiceSpeakers(const std::vector<VoiceSpeaker>& speakers, float micRms, float rxRms) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& s : speakers) {
        arr.push_back(toJson(s));
    }
    return {{"event", "voice_speaking"}, {"speakers", arr}, {"mic_rms", micRms}, {"rx_rms", rxRms}};
}

nlohmann::json makeEventLogs(const std::vector<std::string>& lines) {
    return {{"event", "logs"}, {"logs", lines}};
}

nlohmann::json makeEventStreamStatus(StreamStatus status,
                                     const std::string& streamKey,
                                     const std::string& label) {
    return {
        {"event", "stream_status"},
        {"status", static_cast<int>(status)},
        {"stream_key", streamKey},
        {"label", label}
    };
}

nlohmann::json makeEventActiveStreams(const std::vector<ActiveStream>& streams) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& st : streams) {
        arr.push_back(toJson(st));
    }
    return {{"event", "active_streams"}, {"streams", arr}};
}

nlohmann::json makeEventError(const std::string& message) {
    return {{"event", "error"}, {"message", message}};
}

DaemonStateSnapshot parseStateSnapshot(const nlohmann::json& j) {
    DaemonStateSnapshot s;
    s.configLoaded = j.value("config_loaded", false);
    s.configError = j.value("config_error", "");
    s.gatewayStatus = static_cast<ConnectionStatus>(j.value("gateway_status", 0));
    s.voiceStatus = static_cast<VoiceStatus>(j.value("voice_status", 0));
    s.daveEnabled = j.value("dave_enabled", false);
    s.daveActive = j.value("dave_active", false);
    s.micMuted = j.value("mic_muted", false);
    s.micRms = j.value("mic_rms", 0.0f);
    s.rxRms = j.value("rx_rms", 0.0f);

    if (j.contains("self_user") && j["self_user"].is_object()) {
        s.selfUser = userSelfFromJson(j["self_user"]);
    }
    s.activeGuildId = j.value("active_guild_id", "");
    s.activeChannelId = j.value("active_channel_id", "");
    s.voiceGuildId = j.value("voice_guild_id", "");
    s.voiceChannelId = j.value("voice_channel_id", "");
    s.voiceChannelName = j.value("voice_channel_name", "");

    if (j.contains("guilds") && j["guilds"].is_array()) {
        for (const auto& item : j["guilds"]) s.guilds.push_back(guildFromJson(item));
    }
    if (j.contains("channels") && j["channels"].is_array()) {
        for (const auto& item : j["channels"]) s.channels.push_back(channelFromJson(item));
    }
    if (j.contains("messages") && j["messages"].is_array()) {
        for (const auto& item : j["messages"]) s.messages.push_back(messageFromJson(item));
    }
    if (j.contains("speakers") && j["speakers"].is_array()) {
        for (const auto& item : j["speakers"]) s.speakers.push_back(voiceSpeakerFromJson(item));
    }
    if (j.contains("logs") && j["logs"].is_array()) {
        for (const auto& item : j["logs"]) {
            if (item.is_string()) s.recentLogs.push_back(item.get<std::string>());
        }
    }
    s.streamStatus = static_cast<StreamStatus>(j.value("stream_status", 0));
    s.activeStreamKey = j.value("active_stream_key", "");
    s.activeStreamLabel = j.value("active_stream_label", "");
    if (j.contains("available_streams") && j["available_streams"].is_array()) {
        for (const auto& item : j["available_streams"]) {
            s.availableStreams.push_back(activeStreamFromJson(item));
        }
    }
    return s;
}

}  // namespace ipc
}  // namespace pscordia
