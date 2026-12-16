#include "pscordia/discord/models.hpp"

namespace pscordia {

const char* connectionStatusLabel(ConnectionStatus status) {
    switch (status) {
        case ConnectionStatus::Disconnected: return "Desconectado";
        case ConnectionStatus::Connecting:   return "Conectando...";
        case ConnectionStatus::Connected:    return "Conectado";
        case ConnectionStatus::Reconnecting: return "Reconectando...";
        case ConnectionStatus::Error:        return "Error";
    }
    return "Desconectado";
}

const char* voiceStatusLabel(VoiceStatus status) {
    switch (status) {
        case VoiceStatus::Disconnected: return "Voz inactiva";
        case VoiceStatus::Connecting:   return "Conectando voz...";
        case VoiceStatus::Handshaking:  return "Negociando DAVE/UDP...";
        case VoiceStatus::Connected:    return "En llamada";
        case VoiceStatus::Error:        return "Error de voz";
    }
    return "Voz inactiva";
}

const char* streamStatusLabel(StreamStatus status) {
    switch (status) {
        case StreamStatus::Idle:         return "Stream inactivo";
        case StreamStatus::Connecting:   return "Conectando stream...";
        case StreamStatus::Watching:     return "Viendo stream";
        case StreamStatus::Broadcasting: return "Go Live activo";
        case StreamStatus::Error:        return "Error de stream";
    }
    return "Stream inactivo";
}

nlohmann::json toJson(const UserSelf& u) {
    return {
        {"id", u.id},
        {"username", u.username},
        {"global_name", u.globalName},
        {"discriminator", u.discriminator},
        {"avatar", u.avatar}
    };
}

UserSelf userSelfFromJson(const nlohmann::json& j) {
    UserSelf u;
    u.id = j.value("id", "");
    u.username = j.value("username", "");
    u.globalName = j.value("global_name", "");
    u.discriminator = j.value("discriminator", "0");
    u.avatar = j.value("avatar", "");
    return u;
}

nlohmann::json toJson(const Guild& g) {
    return {{"id", g.id}, {"name", g.name}};
}

Guild guildFromJson(const nlohmann::json& j) {
    Guild g;
    g.id = j.value("id", "");
    g.name = j.value("name", "");
    return g;
}

nlohmann::json toJson(const Channel& c) {
    return {
        {"id", c.id},
        {"guild_id", c.guildId},
        {"name", c.name},
        {"type", static_cast<int>(c.type)},
        {"position", c.position}
    };
}

Channel channelFromJson(const nlohmann::json& j) {
    Channel c;
    c.id = j.value("id", "");
    c.guildId = j.value("guild_id", "");
    c.name = j.value("name", "");
    c.type = static_cast<ChannelType>(j.value("type", -1));
    c.position = j.value("position", 0);
    return c;
}

nlohmann::json toJson(const Message& m) {
    return {
        {"id", m.id},
        {"channel_id", m.channelId},
        {"author_id", m.authorId},
        {"author_name", m.authorName},
        {"content", m.content},
        {"timestamp", m.timestamp}
    };
}

Message messageFromJson(const nlohmann::json& j) {
    Message m;
    m.id = j.value("id", "");
    m.channelId = j.value("channel_id", "");
    m.authorId = j.value("author_id", "");
    m.authorName = j.value("author_name", "");
    m.content = j.value("content", "");
    m.timestamp = j.value("timestamp", "");
    return m;
}

nlohmann::json toJson(const VoiceSpeaker& s) {
    return {
        {"user_id", s.userId},
        {"display_name", s.displayName},
        {"avatar", s.avatar},
        {"ssrc", s.ssrc},
        {"speaking", s.speaking},
        {"self_mute", s.selfMute},
        {"self_deaf", s.selfDeaf},
        {"self_stream", s.selfStream},
        {"local_volume", s.localVolume},
        {"local_muted", s.localMuted}
    };
}

VoiceSpeaker voiceSpeakerFromJson(const nlohmann::json& j) {
    VoiceSpeaker s;
    s.userId = j.value("user_id", "");
    s.displayName = j.value("display_name", "");
    s.avatar = j.value("avatar", "");
    s.ssrc = j.value("ssrc", static_cast<uint32_t>(0));
    s.speaking = j.value("speaking", false);
    s.selfMute = j.value("self_mute", false);
    s.selfDeaf = j.value("self_deaf", false);
    s.selfStream = j.value("self_stream", false);
    s.localVolume = j.value("local_volume", 100);
    s.localMuted = j.value("local_muted", false);
    return s;
}

nlohmann::json toJson(const ActiveStream& s) {
    return {
        {"stream_key", s.streamKey},
        {"guild_id", s.guildId},
        {"channel_id", s.channelId},
        {"user_id", s.userId},
        {"username", s.username}
    };
}

ActiveStream activeStreamFromJson(const nlohmann::json& j) {
    ActiveStream s;
    s.streamKey = j.value("stream_key", "");
    s.guildId = j.value("guild_id", "");
    s.channelId = j.value("channel_id", "");
    s.userId = j.value("user_id", "");
    s.username = j.value("username", "");
    return s;
}

}  // namespace pscordia
