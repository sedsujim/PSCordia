#include "pscordia/discord/gateway_client.hpp"
#include "pscordia/core/logger.hpp"

#include <chrono>
#include <nlohmann/json.hpp>
#include <thread>
#include <unordered_map>

namespace pscordia {

GatewayClient::GatewayClient(const AppConfig& config)
    : config_(config), auth_(config) {}

GatewayClient::~GatewayClient() {
    stop();
}

void GatewayClient::start(GatewayCallbacks callbacks) {
    if (running_.exchange(true)) {
        return;
    }
    callbacks_ = std::move(callbacks);
    worker_.start([this]() { runLoop(); }, 1024u * 1024u);
}

void GatewayClient::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    ws_.close(1000);
    if (worker_.joinable()) {
        worker_.join();
    }
}

void GatewayClient::enqueueOutbound(const std::string& jsonText) {
    std::lock_guard<std::mutex> lock(txMutex_);
    txQueue_.push_back(jsonText);
}

void GatewayClient::flushOutbound() {
    std::deque<std::string> batch;
    {
        std::lock_guard<std::mutex> lock(txMutex_);
        batch.swap(txQueue_);
    }
    for (const auto& msg : batch) {
        if (!ws_.sendText(msg)) {
            break;
        }
    }
}

void GatewayClient::sendVoiceStateUpdate(const std::string& guildId,
                                         const std::string& channelId,
                                         bool selfMute,
                                         bool selfDeaf) {
    nlohmann::json d = {
        {"guild_id", guildId},
        {"channel_id", channelId.empty() ? nlohmann::json(nullptr) : nlohmann::json(channelId)},
        {"self_mute", selfMute},
        {"self_deaf", selfDeaf}
    };
    nlohmann::json payload = {{"op", 4}, {"d", d}};
    enqueueOutbound(payload.dump());
}

void GatewayClient::sendStreamCreate(const std::string& guildId, const std::string& channelId) {
    nlohmann::json payload = {
        {"op", 18},
        {"d", {
            {"type", "guild"},
            {"guild_id", guildId},
            {"channel_id", channelId},
            {"preferred_region", nullptr}
        }}
    };
    enqueueOutbound(payload.dump());
}

void GatewayClient::sendStreamDelete(const std::string& streamKey) {
    nlohmann::json payload = {
        {"op", 19},
        {"d", {{"stream_key", streamKey}}}
    };
    enqueueOutbound(payload.dump());
}

void GatewayClient::sendStreamWatch(const std::string& streamKey) {
    nlohmann::json payload = {
        {"op", 20},
        {"d", {{"stream_key", streamKey}}}
    };
    enqueueOutbound(payload.dump());
}

void GatewayClient::sendStreamSetPaused(const std::string& streamKey, bool paused) {
    nlohmann::json payload = {
        {"op", 22},
        {"d", {{"stream_key", streamKey}, {"paused", paused}}}
    };
    enqueueOutbound(payload.dump());
}

void GatewayClient::runLoop() {
    PSC_LOG_INFO("GW", "GatewayClient runLoop started");
    try {
        int backoffSec = 2;

        while (running_.load(std::memory_order_relaxed)) {
            if (callbacks_.onStatus) {
                callbacks_.onStatus(ConnectionStatus::Connecting);
            }

            std::string err;
            const std::string caPath = resolveCaBundlePath();
            if (!ws_.connect(config_.gatewayUrl, caPath, config_.verifyTls, auth_.userAgent(), err)) {
                PSC_LOG_ERROR("GW", "Connect failed: " + err);
                if (callbacks_.onStatus) {
                    callbacks_.onStatus(ConnectionStatus::Error);
                }
                if (callbacks_.onError) {
                    callbacks_.onError(err);
                }
                for (int i = 0; i < backoffSec * 10 && running_.load(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                backoffSec = std::min(backoffSec * 2, 30);
                continue;
            }

            backoffSec = 2;
            lastSeq_ = -1;
            heartbeatIntervalMs_ = 41250;
            auto lastHeartbeat = std::chrono::system_clock::now();
            bool identified = false;

            PSC_LOG_INFO("GW", "Connected to Discord Gateway v10");

            while (running_.load(std::memory_order_relaxed) && ws_.isConnected()) {
                flushOutbound();

                WsFrame frame;
                const int rc = ws_.pollFrame(frame, 50);
                if (rc > 0) {
                    if (frame.opcode == WsOpcode::Text) {
                        const std::string txt(frame.payload.begin(), frame.payload.end());
                        handlePayload(txt);
                        identified = true;
                    }
                } else if (rc < 0) {
                    PSC_LOG_WARN("GW", "Gateway closed (code=" + std::to_string(frame.closeCode) + " " + frame.closeReason + ")");
                    break;
                }

                if (identified) {
                    const auto now = std::chrono::system_clock::now();
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastHeartbeat).count();
                    if (elapsed < 0) {
                        lastHeartbeat = now;
                    } else if (elapsed >= heartbeatIntervalMs_) {
                        nlohmann::json hb = {
                            {"op", 1},
                            {"d", lastSeq_ >= 0 ? nlohmann::json(lastSeq_) : nlohmann::json(nullptr)}
                        };
                        ws_.sendText(hb.dump());
                        PSC_LOG_INFO("GW", "Sent OP 1 Heartbeat (seq=" + std::to_string(lastSeq_) + ")");
                        lastHeartbeat = now;
                    }
                }
            }

            ws_.close(1000);
            if (running_.load()) {
                if (callbacks_.onStatus) {
                    callbacks_.onStatus(ConnectionStatus::Reconnecting);
                }
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
        }
    } catch (const std::exception& ex) {
        PSC_LOG_ERROR("GW", std::string("Unhandled exception: ") + ex.what());
    } catch (...) {
        PSC_LOG_ERROR("GW", "Unknown unhandled exception in GatewayClient::runLoop");
    }

    if (callbacks_.onStatus) {
        callbacks_.onStatus(ConnectionStatus::Disconnected);
    }
}

void GatewayClient::handlePayload(const std::string& rawJson) {
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(rawJson);
    } catch (...) {
        return;
    }

    if (j.contains("s") && j["s"].is_number_integer()) {
        lastSeq_ = j["s"].get<int64_t>();
    }

    const int op = j.value("op", -1);
    if (op == 10) {  // Hello
        if (j.contains("d") && j["d"].is_object()) {
            heartbeatIntervalMs_ = j["d"].value("heartbeat_interval", 41250);
        }
        const auto ident = auth_.buildGatewayIdentifyPayload();
        ws_.sendText(ident.dump());
        PSC_LOG_INFO("GW", "Sent OP 2 Identify");
        return;
    }

    if (op == 1) {  // Heartbeat request
        nlohmann::json hb = {{"op", 1}, {"d", lastSeq_ >= 0 ? nlohmann::json(lastSeq_) : nlohmann::json(nullptr)}};
        ws_.sendText(hb.dump());
        return;
    }

    if (op == 7 || op == 9) {  // Reconnect / Invalid session
        PSC_LOG_WARN("GW", "Received OP " + std::to_string(op) + ", reconnecting...");
        ws_.close(4000);
        return;
    }

    if (op != 0 || !j.contains("t") || !j["t"].is_string()) {
        return;
    }

    const std::string eventName = j["t"].get<std::string>();
    const auto& d = j.contains("d") ? j["d"] : nlohmann::json::object();

    if (eventName == "READY") {
        UserSelf self;
        if (d.contains("user") && d["user"].is_object()) {
            const auto& u = d["user"];
            self.id = u.value("id", "");
            self.username = u.value("username", "");
            if (u.contains("global_name") && u["global_name"].is_string()) {
                self.globalName = u["global_name"].get<std::string>();
            }
            self.discriminator = u.value("discriminator", "0");
            selfUserId_ = self.id;
        }

        std::vector<Guild> guilds;
        struct InitialStreamState {
            std::string guildId;
            std::string channelId;
            std::string userId;
        };
        std::vector<InitialStreamState> initialStreams;
        if (d.contains("guilds") && d["guilds"].is_array()) {
            for (const auto& gItem : d["guilds"]) {
                if (gItem.value("unavailable", false)) {
                    continue;
                }
                Guild g;
                g.id = gItem.value("id", "");
                if (gItem.contains("properties") && gItem["properties"].is_object()) {
                    g.name = gItem["properties"].value("name", "Servidor");
                } else {
                    g.name = gItem.value("name", "Servidor");
                }
                if (!g.id.empty()) {
                    if (gItem.contains("voice_states") && gItem["voice_states"].is_array()) {
                        for (const auto& vs : gItem["voice_states"]) {
                            if (vs.value("self_stream", false)) {
                                const std::string uid = vs.value("user_id", "");
                                const std::string cid = (vs.contains("channel_id") && vs["channel_id"].is_string())
                                    ? vs["channel_id"].get<std::string>() : "";
                                if (!uid.empty() && !cid.empty()) {
                                    initialStreams.push_back(InitialStreamState{g.id, cid, uid});
                                }
                            }
                        }
                    }
                    guilds.push_back(std::move(g));
                }
            }
        }

        PSC_LOG_INFO("GW", "READY user=" + self.username + " guilds=" + std::to_string(guilds.size()));
        if (callbacks_.onStatus) {
            callbacks_.onStatus(ConnectionStatus::Connected);
        }
        if (callbacks_.onReady) {
            callbacks_.onReady(self, guilds);
        }
        if (callbacks_.onPeerVoiceStateUpdate) {
            for (const auto& st : initialStreams) {
                callbacks_.onPeerVoiceStateUpdate(st.guildId, st.channelId, st.userId, st.userId, true);
            }
        }
    } else if (eventName == "MESSAGE_CREATE") {
        Message m;
        m.id = d.value("id", "");
        m.channelId = d.value("channel_id", "");
        m.content = d.value("content", "");
        m.timestamp = d.value("timestamp", "");
        if (d.contains("author") && d["author"].is_object()) {
            const auto& a = d["author"];
            m.authorId = a.value("id", "");
            if (a.contains("global_name") && a["global_name"].is_string() && !a["global_name"].get<std::string>().empty()) {
                m.authorName = a["global_name"].get<std::string>();
            } else {
                m.authorName = a.value("username", "Usuario");
            }
        }
        if (callbacks_.onMessageCreate) {
            callbacks_.onMessageCreate(m);
        }
    } else if (eventName == "READY_SUPPLEMENTAL") {
        std::unordered_map<std::string, std::string> memberNames;
        if (d.contains("merged_members") && d["merged_members"].is_array()) {
            for (const auto& guildMembers : d["merged_members"]) {
                if (!guildMembers.is_array()) {
                    continue;
                }
                for (const auto& m : guildMembers) {
                    if (!m.is_object()) {
                        continue;
                    }
                    std::string uid = m.value("user_id", "");
                    std::string uname;
                    if (m.contains("nick") && m["nick"].is_string() && !m["nick"].get<std::string>().empty()) {
                        uname = m["nick"].get<std::string>();
                    }
                    if (m.contains("user") && m["user"].is_object()) {
                        const auto& u = m["user"];
                        if (uid.empty()) {
                            uid = u.value("id", "");
                        }
                        if (uname.empty()) {
                            if (u.contains("global_name") && u["global_name"].is_string() &&
                                !u["global_name"].get<std::string>().empty()) {
                                uname = u["global_name"].get<std::string>();
                            } else if (u.contains("username") && u["username"].is_string()) {
                                uname = u["username"].get<std::string>();
                            }
                        }
                    }
                    if (!uid.empty() && !uname.empty()) {
                        memberNames[uid] = uname;
                    }
                }
            }
        }

        int discovered = 0;
        if (d.contains("guilds") && d["guilds"].is_array() && callbacks_.onPeerVoiceStateUpdate) {
            for (const auto& gItem : d["guilds"]) {
                if (!gItem.is_object()) {
                    continue;
                }
                const std::string gid = gItem.value("id", "");
                if (gid.empty() || !gItem.contains("voice_states") || !gItem["voice_states"].is_array()) {
                    continue;
                }
                for (const auto& vs : gItem["voice_states"]) {
                    if (!vs.value("self_stream", false)) {
                        continue;
                    }
                    const std::string uid = vs.value("user_id", "");
                    const std::string cid = (vs.contains("channel_id") && vs["channel_id"].is_string())
                        ? vs["channel_id"].get<std::string>() : "";
                    if (!uid.empty() && !cid.empty()) {
                        auto it = memberNames.find(uid);
                        const std::string uname = (it != memberNames.end()) ? it->second : uid;
                        callbacks_.onPeerVoiceStateUpdate(gid, cid, uid, uname, true);
                        ++discovered;
                    }
                }
            }
        }
        PSC_LOG_INFO("GW", "READY_SUPPLEMENTAL discovered " + std::to_string(discovered) + " active streams");
    } else if (eventName == "GUILD_CREATE") {
        const std::string gid = d.value("id", "");
        if (!gid.empty() && d.contains("voice_states") && d["voice_states"].is_array() && callbacks_.onPeerVoiceStateUpdate) {
            for (const auto& vs : d["voice_states"]) {
                if (vs.value("self_stream", false)) {
                    const std::string uid = vs.value("user_id", "");
                    const std::string cid = (vs.contains("channel_id") && vs["channel_id"].is_string())
                        ? vs["channel_id"].get<std::string>() : "";
                    if (!uid.empty() && !cid.empty()) {
                        callbacks_.onPeerVoiceStateUpdate(gid, cid, uid, uid, true);
                    }
                }
            }
        }
    } else if (eventName == "VOICE_STATE_UPDATE") {
        const std::string uid = d.value("user_id", "");
        const std::string gid = d.contains("guild_id") && d["guild_id"].is_string() ? d["guild_id"].get<std::string>() : "";
        const std::string cid = d.contains("channel_id") && d["channel_id"].is_string() ? d["channel_id"].get<std::string>() : "";
        const bool selfStream = d.value("self_stream", false);
        std::string uname = uid;
        if (d.contains("member") && d["member"].is_object() &&
            d["member"].contains("user") && d["member"]["user"].is_object()) {
            const auto& u = d["member"]["user"];
            if (u.contains("global_name") && u["global_name"].is_string() && !u["global_name"].get<std::string>().empty()) {
                uname = u["global_name"].get<std::string>();
            } else if (u.contains("username") && u["username"].is_string() && !u["username"].get<std::string>().empty()) {
                uname = u["username"].get<std::string>();
            }
        }
        if (callbacks_.onPeerVoiceStateUpdate && !uid.empty()) {
            callbacks_.onPeerVoiceStateUpdate(gid, cid, uid, uname, selfStream);
        }
        if (uid == selfUserId_) {
            const std::string sid = d.value("session_id", "");
            if (callbacks_.onVoiceStateUpdate) {
                callbacks_.onVoiceStateUpdate(gid, cid, uid, sid);
            }
        }
    } else if (eventName == "VOICE_SERVER_UPDATE") {
        const std::string gid = d.contains("guild_id") && d["guild_id"].is_string() ? d["guild_id"].get<std::string>() : "";
        const std::string ep = d.contains("endpoint") && d["endpoint"].is_string() ? d["endpoint"].get<std::string>() : "";
        const std::string tok = d.value("token", "");
        if (callbacks_.onVoiceServerUpdate) {
            callbacks_.onVoiceServerUpdate(gid, ep, tok);
        }
    } else if (eventName == "STREAM_CREATE") {
        const std::string skey = d.value("stream_key", "");
        const std::string rtcId = d.value("rtc_server_id", "");
        std::string rtcChanId = (d.contains("rtc_channel_id") && d["rtc_channel_id"].is_string())
            ? d["rtc_channel_id"].get<std::string>() : "";
        if (rtcChanId.empty() && d.contains("channel_id") && d["channel_id"].is_string()) {
            rtcChanId = d["channel_id"].get<std::string>();
        }
        PSC_LOG_INFO("GW", "STREAM_CREATE key=" + skey + " rtc_server_id=" + rtcId + " rtc_channel_id=" + rtcChanId);
        if (callbacks_.onStreamCreate && !skey.empty()) {
            callbacks_.onStreamCreate(skey, rtcId, rtcChanId);
        }
    } else if (eventName == "STREAM_SERVER_UPDATE") {
        const std::string skey = d.value("stream_key", "");
        const std::string ep = d.contains("endpoint") && d["endpoint"].is_string() ? d["endpoint"].get<std::string>() : "";
        const std::string tok = d.value("token", "");
        if (callbacks_.onStreamServerUpdate && !skey.empty()) {
            callbacks_.onStreamServerUpdate(skey, ep, tok);
        }
    } else if (eventName == "STREAM_DELETE") {
        const std::string skey = d.value("stream_key", "");
        if (callbacks_.onStreamDelete && !skey.empty()) {
            callbacks_.onStreamDelete(skey);
        }
    }
}

}  // namespace pscordia
