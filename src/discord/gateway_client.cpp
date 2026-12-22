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

void GatewayClient::updateConfig(const AppConfig& config) {
    config_ = config;
    auth_ = AuthProfile(config_);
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

void GatewayClient::sendPresenceUpdate(const std::string& gameName,
                                         const std::string& applicationId,
                                         int64_t startEpochMs) {
    if (gameName.empty()) {
        clearPresence();
        return;
    }

    nlohmann::json activity = {
        {"name", gameName},
        {"type", 0},
        {"platform", "desktop"},
        {"timestamps", {{"start", startEpochMs}}},
        {"created_at", startEpochMs}
    };
    if (!applicationId.empty()) {
        activity["application_id"] = applicationId;
    }

    nlohmann::json payload = {
        {"op", 3},
        {"d", {
            {"since", nullptr},
            {"activities", nlohmann::json::array({activity})},
            {"status", "online"},
            {"afk", false}
        }}
    };
    enqueueOutbound(payload.dump());
    PSC_LOG_INFO("GW", "Sent OP 3 Presence: " + gameName +
                       " (app_id=" + (applicationId.empty() ? std::string("none") : applicationId) + ")");
}

void GatewayClient::clearPresence() {
    nlohmann::json payload = {
        {"op", 3},
        {"d", {
            {"since", nullptr},
            {"activities", nlohmann::json::array()},
            {"status", "online"},
            {"afk", false}
        }}
    };
    enqueueOutbound(payload.dump());
    PSC_LOG_INFO("GW", "Cleared OP 3 Presence");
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

            int lastCloseCode = 0;
            std::string lastCloseReason;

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
                    lastCloseCode = frame.closeCode;
                    lastCloseReason = frame.closeReason;
                    PSC_LOG_WARN("GW", "Gateway closed (code=" + std::to_string(lastCloseCode) + " " + lastCloseReason + ")");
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
            const bool fatalClose = (lastCloseCode == 4004) ||
                                    (lastCloseCode >= 4010 && lastCloseCode <= 4014);
            if (fatalClose) {
                const std::string errMsg = (lastCloseCode == 4004)
                    ? "Discord 4004: Token invalid or revoked. Update config.json & reload/reboot."
                    : ("Discord fatal gateway close (" + std::to_string(lastCloseCode) + "): " + lastCloseReason);
                PSC_LOG_ERROR("GW", errMsg + " (stopping reconnect loop)");
                if (callbacks_.onStatus) {
                    callbacks_.onStatus(ConnectionStatus::Error);
                }
                if (callbacks_.onError) {
                    callbacks_.onError(errMsg);
                }
                running_.store(false);
                break;
            }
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
        userProfiles_.clear();
        UserSelf self;
        if (d.contains("user") && d["user"].is_object()) {
            const auto& u = d["user"];
            self.id = u.value("id", "");
            self.username = u.value("username", "");
            if (u.contains("global_name") && u["global_name"].is_string()) {
                self.globalName = u["global_name"].get<std::string>();
            }
            self.discriminator = u.value("discriminator", "0");
            if (u.contains("avatar") && u["avatar"].is_string()) {
                self.avatar = u["avatar"].get<std::string>();
            }
            selfUserId_ = self.id;
            const std::string disp = self.globalName.empty() ? self.username : self.globalName;
            cacheUserProfile(self.id, disp, self.avatar);
        }

        if (d.contains("users") && d["users"].is_array()) {
            for (const auto& u : d["users"]) {
                if (!u.is_object()) continue;
                const std::string uid = u.value("id", "");
                std::string disp;
                if (u.contains("global_name") && u["global_name"].is_string() && !u["global_name"].get<std::string>().empty()) {
                    disp = u["global_name"].get<std::string>();
                } else if (u.contains("username") && u["username"].is_string()) {
                    disp = u["username"].get<std::string>();
                }
                const std::string av = (u.contains("avatar") && u["avatar"].is_string())
                    ? u["avatar"].get<std::string>() : "";
                cacheUserProfile(uid, disp, av);
            }
        }

        std::vector<Guild> guilds;
        std::vector<std::pair<std::string, nlohmann::json>> deferredVoiceStates;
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
                    if (gItem.contains("members") && gItem["members"].is_array()) {
                        for (const auto& m : gItem["members"]) {
                            cacheMemberObject(m);
                        }
                    }
                    if (gItem.contains("voice_states") && gItem["voice_states"].is_array()) {
                        deferredVoiceStates.emplace_back(g.id, gItem["voice_states"]);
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
        for (const auto& kv : deferredVoiceStates) {
            emitVoiceStates(kv.first, kv.second);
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
        if (d.contains("merged_members") && d["merged_members"].is_array()) {
            for (const auto& guildMembers : d["merged_members"]) {
                if (!guildMembers.is_array()) {
                    continue;
                }
                for (const auto& m : guildMembers) {
                    cacheMemberObject(m);
                }
            }
        }

        int discoveredStreams = 0;
        int discoveredPeers = 0;
        if (d.contains("guilds") && d["guilds"].is_array()) {
            for (const auto& gItem : d["guilds"]) {
                if (!gItem.is_object()) {
                    continue;
                }
                const std::string gid = gItem.value("id", "");
                if (gid.empty() || !gItem.contains("voice_states") || !gItem["voice_states"].is_array()) {
                    continue;
                }
                for (const auto& vs : gItem["voice_states"]) {
                    if (vs.value("self_stream", false)) {
                        ++discoveredStreams;
                    }
                    ++discoveredPeers;
                }
                emitVoiceStates(gid, gItem["voice_states"]);
            }
        }
        PSC_LOG_INFO("GW", "READY_SUPPLEMENTAL peers=" + std::to_string(discoveredPeers) +
                     " streams=" + std::to_string(discoveredStreams));
    } else if (eventName == "GUILD_CREATE") {
        const std::string gid = d.value("id", "");
        if (d.contains("members") && d["members"].is_array()) {
            for (const auto& m : d["members"]) {
                cacheMemberObject(m);
            }
        }
        if (!gid.empty() && d.contains("voice_states") && d["voice_states"].is_array()) {
            emitVoiceStates(gid, d["voice_states"]);
        }
    } else if (eventName == "VOICE_STATE_UPDATE") {
        const std::string uid = d.value("user_id", "");
        const std::string gid = d.contains("guild_id") && d["guild_id"].is_string() ? d["guild_id"].get<std::string>() : "";
        const std::string cid = d.contains("channel_id") && d["channel_id"].is_string() ? d["channel_id"].get<std::string>() : "";
        const bool selfMute = d.value("self_mute", false) || d.value("mute", false);
        const bool selfDeaf = d.value("self_deaf", false) || d.value("deaf", false);
        const bool selfStream = d.value("self_stream", false);

        if (d.contains("member") && d["member"].is_object()) {
            cacheMemberObject(d["member"]);
        }

        if (callbacks_.onPeerVoiceStateUpdate && !uid.empty()) {
            PeerVoiceState pvs;
            pvs.guildId = gid;
            pvs.channelId = cid;
            pvs.userId = uid;
            auto profIt = userProfiles_.find(uid);
            pvs.username = (profIt != userProfiles_.end() && !profIt->second.displayName.empty())
                ? profIt->second.displayName : uid;
            pvs.avatar = (profIt != userProfiles_.end()) ? profIt->second.avatar : "";
            pvs.selfMute = selfMute;
            pvs.selfDeaf = selfDeaf;
            pvs.selfStream = selfStream;
            callbacks_.onPeerVoiceStateUpdate(pvs);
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

void GatewayClient::cacheUserProfile(const std::string& uid,
                                     const std::string& displayName,
                                     const std::string& avatar) {
    if (uid.empty()) {
        return;
    }
    auto it = userProfiles_.find(uid);
    if (it == userProfiles_.end()) {
        if (userProfiles_.size() >= 512) {
            userProfiles_.erase(userProfiles_.begin());
        }
        userProfiles_[uid] = CachedUserProfile{displayName, avatar};
    } else {
        if (!displayName.empty()) {
            it->second.displayName = displayName;
        }
        if (!avatar.empty()) {
            it->second.avatar = avatar;
        }
    }
}

void GatewayClient::cacheMemberObject(const nlohmann::json& m) {
    if (!m.is_object()) {
        return;
    }
    std::string uid = m.value("user_id", "");
    std::string uname;
    std::string av;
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
        if (u.contains("avatar") && u["avatar"].is_string()) {
            av = u["avatar"].get<std::string>();
        }
    }
    cacheUserProfile(uid, uname, av);
}

void GatewayClient::emitVoiceStates(const std::string& guildId, const nlohmann::json& voiceStates) {
    if (!callbacks_.onPeerVoiceStateUpdate || !voiceStates.is_array()) {
        return;
    }
    for (const auto& vs : voiceStates) {
        if (!vs.is_object()) {
            continue;
        }
        const std::string uid = vs.value("user_id", "");
        if (uid.empty()) {
            continue;
        }
        if (vs.contains("member") && vs["member"].is_object()) {
            cacheMemberObject(vs["member"]);
        }
        PeerVoiceState pvs;
        pvs.guildId = guildId;
        pvs.channelId = (vs.contains("channel_id") && vs["channel_id"].is_string())
            ? vs["channel_id"].get<std::string>() : "";
        pvs.userId = uid;
        auto profIt = userProfiles_.find(uid);
        pvs.username = (profIt != userProfiles_.end() && !profIt->second.displayName.empty())
            ? profIt->second.displayName : uid;
        pvs.avatar = (profIt != userProfiles_.end()) ? profIt->second.avatar : "";
        pvs.selfMute = vs.value("self_mute", false) || vs.value("mute", false);
        pvs.selfDeaf = vs.value("self_deaf", false) || vs.value("deaf", false);
        pvs.selfStream = vs.value("self_stream", false);
        callbacks_.onPeerVoiceStateUpdate(pvs);
    }
}

}  // namespace pscordia
