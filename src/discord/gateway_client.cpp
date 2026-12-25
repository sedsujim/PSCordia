#include "pscordia/discord/gateway_client.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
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
        {"guild_id", (guildId.empty() || guildId == "@me") ? nlohmann::json(nullptr) : nlohmann::json(guildId)},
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
            if (!ws_.connect(config_.gatewayUrl, caPath, config_.verifyTls, auth_.userAgent(), err, config_.proxyUrl)) {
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
                int rc = 0;
                try {
                    rc = ws_.pollFrame(frame, 50);
                } catch (const std::bad_alloc&) {
                    PSC_LOG_ERROR("GW", "Out of memory receiving oversized gateway frame; reconnecting");
                    lastCloseCode = 0;
                    lastCloseReason = "bad_alloc";
                    break;
                }
                if (rc > 0) {
                    if (frame.opcode == WsOpcode::Text) {
                        handlePayload(frame.payload);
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

namespace {

// Zero-DOM SAX extractor for huge Discord Gateway events (READY, READY_SUPPLEMENTAL, GUILD_CREATE).
// Avoids allocating a multi-tens-of-MB nlohmann::json AST inside PS4's constrained gdd daemon FMEM heap.
struct GatewaySaxExtractor {
    enum class Ctx : uint8_t {
        Root,
        D,
        DUser,
        DUsersArr,
        DUsersItem,
        DGuildsArr,
        DGuildItem,
        DGuildProps,
        DGuildChannelsArr,
        DGuildChannelItem,
        DPrivateChansArr,
        DPrivateChanItem,
        DPrivateRecipIdsArr,
        DPrivateRecipObjsArr,
        DPrivateRecipObj,
        DVoiceStatesArr,
        DVoiceStateItem,
        Skip
    };

    struct RawDm {
        std::string id;
        std::string name;
        int type = 1;
        std::vector<std::string> recipientIds;
        std::vector<std::string> recipientNames;
    };

    struct Profile {
        std::string id;
        std::string username;
        std::string globalName;
        std::string avatar;
    };

    std::vector<Ctx> stack;
    std::string curKey;

    int op = -1;
    int64_t seq = -1;
    std::string eventName;

    UserSelf self;
    std::string topGuildId;
    std::string refreshedAuthToken;

    std::vector<Profile> profiles;
    Profile curProfile;

    std::vector<Guild> guilds;
    Guild curGuild;
    bool curGuildUnavailable = false;
    std::vector<PeerVoiceState> curGuildVoiceStates;
    std::vector<Channel> curGuildChannels;
    std::vector<Channel> topGuildChannels;
    std::unordered_map<std::string, std::vector<Channel>> guildChannels;
    Channel curChan;
    bool chanInGuildItem = false;

    std::vector<RawDm> privateChannels;
    RawDm curDm;
    std::string curDmRecipUser;
    std::string curDmRecipGlobal;

    std::vector<PeerVoiceState> voiceStates;
    PeerVoiceState curVs;
    bool vsInGuildItem = false;

    static void sortChannels(std::vector<Channel>& chs) {
        std::sort(chs.begin(), chs.end(), [](const Channel& a, const Channel& b) {
            if (a.isTextLike() != b.isTextLike()) {
                return a.isTextLike();
            }
            return a.position < b.position;
        });
    }

    bool key(std::string& val) {
        if (!stack.empty() && stack.back() != Ctx::Skip) {
            curKey = val;
        }
        return true;
    }

    bool start_object(std::size_t) {
        if (stack.empty()) {
            stack.push_back(Ctx::Root);
            curKey.clear();
            return true;
        }
        const Ctx parent = stack.back();
        Ctx next = Ctx::Skip;
        if (parent == Ctx::Root && curKey == "d") {
            next = Ctx::D;
        } else if (parent == Ctx::D && curKey == "user") {
            next = Ctx::DUser;
        } else if (parent == Ctx::DUsersArr) {
            next = Ctx::DUsersItem;
            curProfile = Profile{};
        } else if (parent == Ctx::DGuildsArr) {
            next = Ctx::DGuildItem;
            curGuild = Guild{};
            curGuildUnavailable = false;
            curGuildVoiceStates.clear();
            curGuildChannels.clear();
        } else if (parent == Ctx::DGuildItem && curKey == "properties") {
            next = Ctx::DGuildProps;
        } else if (parent == Ctx::DGuildChannelsArr) {
            next = Ctx::DGuildChannelItem;
            curChan = Channel{};
            curChan.type = ChannelType::Unknown;
        } else if (parent == Ctx::DPrivateChansArr) {
            next = Ctx::DPrivateChanItem;
            curDm = RawDm{};
        } else if (parent == Ctx::DPrivateRecipObjsArr) {
            next = Ctx::DPrivateRecipObj;
            curDmRecipUser.clear();
            curDmRecipGlobal.clear();
        } else if (parent == Ctx::DVoiceStatesArr) {
            next = Ctx::DVoiceStateItem;
            curVs = PeerVoiceState{};
        }
        stack.push_back(next);
        curKey.clear();
        return true;
    }

    bool end_object() {
        if (stack.empty()) {
            return true;
        }
        const Ctx done = stack.back();
        stack.pop_back();
        if (done == Ctx::DUsersItem) {
            if (!curProfile.id.empty() && profiles.size() < 4096) {
                profiles.push_back(std::move(curProfile));
            }
            curProfile = Profile{};
        } else if (done == Ctx::DGuildChannelItem) {
            if (!curChan.id.empty() && (curChan.isTextLike() || curChan.isVoiceLike()) &&
                curChan.name != "__hidden__") {
                if (curChan.name.empty()) {
                    curChan.name = "canal";
                }
                if (chanInGuildItem) {
                    if (curGuildChannels.size() < 200) {
                        curGuildChannels.push_back(std::move(curChan));
                    }
                } else {
                    if (topGuildChannels.size() < 200) {
                        topGuildChannels.push_back(std::move(curChan));
                    }
                }
            }
            curChan = Channel{};
        } else if (done == Ctx::DPrivateRecipObj) {
            const std::string rn = curDmRecipGlobal.empty() ? curDmRecipUser : curDmRecipGlobal;
            if (!rn.empty()) {
                curDm.recipientNames.push_back(rn);
            }
            curDmRecipUser.clear();
            curDmRecipGlobal.clear();
        } else if (done == Ctx::DPrivateChanItem) {
            if (!curDm.id.empty() && privateChannels.size() < 120) {
                privateChannels.push_back(std::move(curDm));
            }
            curDm = RawDm{};
        } else if (done == Ctx::DVoiceStateItem) {
            if (!curVs.userId.empty()) {
                if (vsInGuildItem) {
                    curGuildVoiceStates.push_back(std::move(curVs));
                } else {
                    voiceStates.push_back(std::move(curVs));
                }
            }
            curVs = PeerVoiceState{};
        } else if (done == Ctx::DGuildItem) {
            if (!curGuildUnavailable && !curGuild.id.empty()) {
                if (curGuild.name.empty()) {
                    curGuild.name = "Servidor";
                }
                for (auto& vs : curGuildVoiceStates) {
                    vs.guildId = curGuild.id;
                    voiceStates.push_back(std::move(vs));
                }
                if (!curGuildChannels.empty()) {
                    for (auto& ch : curGuildChannels) {
                        ch.guildId = curGuild.id;
                    }
                    sortChannels(curGuildChannels);
                    guildChannels[curGuild.id] = std::move(curGuildChannels);
                }
                guilds.push_back(std::move(curGuild));
            }
            curGuildVoiceStates.clear();
            curGuildChannels.clear();
            curGuild = Guild{};
        } else if (done == Ctx::D) {
            if (!topGuildId.empty()) {
                for (auto& vs : voiceStates) {
                    if (vs.guildId.empty()) {
                        vs.guildId = topGuildId;
                    }
                }
                if (!topGuildChannels.empty()) {
                    for (auto& ch : topGuildChannels) {
                        ch.guildId = topGuildId;
                    }
                    sortChannels(topGuildChannels);
                    guildChannels[topGuildId] = std::move(topGuildChannels);
                }
            }
            topGuildChannels.clear();
        }
        curKey.clear();
        return true;
    }

    bool start_array(std::size_t) {
        if (stack.empty()) {
            stack.push_back(Ctx::Skip);
            return true;
        }
        const Ctx parent = stack.back();
        Ctx next = Ctx::Skip;
        if (parent == Ctx::D && curKey == "users") {
            next = Ctx::DUsersArr;
        } else if (parent == Ctx::D && curKey == "guilds") {
            next = Ctx::DGuildsArr;
        } else if (parent == Ctx::D && curKey == "private_channels") {
            next = Ctx::DPrivateChansArr;
        } else if (parent == Ctx::DPrivateChanItem && curKey == "recipient_ids") {
            next = Ctx::DPrivateRecipIdsArr;
        } else if (parent == Ctx::DPrivateChanItem && curKey == "recipients") {
            next = Ctx::DPrivateRecipObjsArr;
        } else if (parent == Ctx::DGuildItem && curKey == "channels") {
            next = Ctx::DGuildChannelsArr;
            chanInGuildItem = true;
        } else if (parent == Ctx::D && curKey == "channels") {
            next = Ctx::DGuildChannelsArr;
            chanInGuildItem = false;
        } else if (parent == Ctx::DGuildItem && curKey == "voice_states") {
            next = Ctx::DVoiceStatesArr;
            vsInGuildItem = true;
        } else if (parent == Ctx::D && curKey == "voice_states") {
            next = Ctx::DVoiceStatesArr;
            vsInGuildItem = false;
        }
        stack.push_back(next);
        curKey.clear();
        return true;
    }

    bool end_array() {
        if (!stack.empty()) {
            if (stack.back() == Ctx::DVoiceStatesArr) {
                vsInGuildItem = false;
            } else if (stack.back() == Ctx::DGuildChannelsArr) {
                chanInGuildItem = false;
            }
            stack.pop_back();
        }
        curKey.clear();
        return true;
    }

    bool string(std::string& val) {
        if (stack.empty()) {
            return true;
        }
        const Ctx c = stack.back();
        if (c == Ctx::Root) {
            if (curKey == "t") {
                eventName = val;
            }
        } else if (c == Ctx::D) {
            if (curKey == "id") {
                topGuildId = val;
            } else if (curKey == "auth_token") {
                refreshedAuthToken = val;
            }
        } else if (c == Ctx::DUser) {
            if (curKey == "id") self.id = val;
            else if (curKey == "username") self.username = val;
            else if (curKey == "global_name") self.globalName = val;
            else if (curKey == "discriminator") self.discriminator = val;
            else if (curKey == "avatar") self.avatar = val;
        } else if (c == Ctx::DUsersItem) {
            if (curKey == "id") curProfile.id = val;
            else if (curKey == "username") curProfile.username = val;
            else if (curKey == "global_name") curProfile.globalName = val;
            else if (curKey == "avatar") curProfile.avatar = val;
        } else if (c == Ctx::DGuildItem) {
            if (curKey == "id") curGuild.id = val;
            else if (curKey == "name" && curGuild.name.empty()) curGuild.name = val;
        } else if (c == Ctx::DGuildProps) {
            if (curKey == "name") curGuild.name = val;
        } else if (c == Ctx::DGuildChannelItem) {
            if (curKey == "id") curChan.id = val;
            else if (curKey == "name") curChan.name = val;
        } else if (c == Ctx::DPrivateChanItem) {
            if (curKey == "id") curDm.id = val;
            else if (curKey == "name") curDm.name = val;
        } else if (c == Ctx::DPrivateRecipIdsArr) {
            if (!val.empty()) curDm.recipientIds.push_back(val);
        } else if (c == Ctx::DPrivateRecipObj) {
            if (curKey == "username") curDmRecipUser = val;
            else if (curKey == "global_name") curDmRecipGlobal = val;
        } else if (c == Ctx::DVoiceStateItem) {
            if (curKey == "user_id") curVs.userId = val;
            else if (curKey == "channel_id") curVs.channelId = val;
        }
        return true;
    }

    bool boolean(bool val) {
        if (stack.empty()) {
            return true;
        }
        const Ctx c = stack.back();
        if (c == Ctx::DGuildItem) {
            if (curKey == "unavailable") {
                curGuildUnavailable = val;
            }
        } else if (c == Ctx::DVoiceStateItem) {
            if (curKey == "self_mute" || curKey == "mute") {
                curVs.selfMute = curVs.selfMute || val;
            } else if (curKey == "self_deaf" || curKey == "deaf") {
                curVs.selfDeaf = curVs.selfDeaf || val;
            } else if (curKey == "self_stream") {
                curVs.selfStream = val;
            }
        }
        return true;
    }

    bool number_integer(nlohmann::json::number_integer_t val) {
        if (stack.empty()) return true;
        const Ctx c = stack.back();
        if (c == Ctx::Root) {
            if (curKey == "op") op = static_cast<int>(val);
            else if (curKey == "s") seq = static_cast<int64_t>(val);
        } else if (c == Ctx::DGuildChannelItem) {
            if (curKey == "type") curChan.type = static_cast<ChannelType>(static_cast<int>(val));
            else if (curKey == "position") curChan.position = static_cast<int>(val);
        } else if (c == Ctx::DPrivateChanItem) {
            if (curKey == "type") curDm.type = static_cast<int>(val);
        }
        return true;
    }

    bool number_unsigned(nlohmann::json::number_unsigned_t val) {
        if (stack.empty()) return true;
        const Ctx c = stack.back();
        if (c == Ctx::Root) {
            if (curKey == "op") op = static_cast<int>(val);
            else if (curKey == "s") seq = static_cast<int64_t>(val);
        } else if (c == Ctx::DGuildChannelItem) {
            if (curKey == "type") curChan.type = static_cast<ChannelType>(static_cast<int>(val));
            else if (curKey == "position") curChan.position = static_cast<int>(val);
        } else if (c == Ctx::DPrivateChanItem) {
            if (curKey == "type") curDm.type = static_cast<int>(val);
        }
        return true;
    }

    bool number_float(nlohmann::json::number_float_t, const std::string&) { return true; }
    bool null() { return true; }
    bool binary(nlohmann::json::binary_t&) { return true; }

    template <typename Exception>
    bool parse_error(std::size_t, const std::string&, const Exception&) {
        return false;
    }
};

}  // namespace

void GatewayClient::handleLargePayloadSax(const std::vector<uint8_t>& rawPayload) {
    PSC_LOG_INFO("GW", "Streaming large gateway payload via SAX (" + std::to_string(rawPayload.size()) + " bytes)");
    GatewaySaxExtractor sax;
    sax.stack.reserve(32);
    if (!nlohmann::json::sax_parse(rawPayload, &sax)) {
        PSC_LOG_WARN("GW", "SAX parse failed on large payload (" + std::to_string(rawPayload.size()) + " bytes)");
        return;
    }

    if (sax.seq >= 0) {
        lastSeq_ = sax.seq;
    }
    if (sax.op != 0) {
        return;
    }

    if (sax.eventName == "READY") {
        userProfiles_.clear();
        if (sax.self.discriminator.empty()) {
            sax.self.discriminator = "0";
        }
        selfUserId_ = sax.self.id;
        const std::string disp = sax.self.globalName.empty() ? sax.self.username : sax.self.globalName;
        cacheUserProfile(sax.self.id, disp, sax.self.avatar);

        for (const auto& p : sax.profiles) {
            const std::string name = p.globalName.empty() ? p.username : p.globalName;
            cacheUserProfile(p.id, name, p.avatar);
        }

        size_t totalChans = 0;
        for (const auto& kv : sax.guildChannels) {
            totalChans += kv.second.size();
        }
        PSC_LOG_INFO("GW", "READY (SAX) user=" + sax.self.username +
                           " guilds=" + std::to_string(sax.guilds.size()) +
                           " channels=" + std::to_string(totalChans) +
                           " profiles=" + std::to_string(sax.profiles.size()));
        if (!sax.refreshedAuthToken.empty() && callbacks_.onAuthTokenRefresh) {
            callbacks_.onAuthTokenRefresh(sax.refreshedAuthToken);
        }
        if (callbacks_.onStatus) {
            callbacks_.onStatus(ConnectionStatus::Connected);
        }
        if (callbacks_.onReady) {
            callbacks_.onReady(sax.self, sax.guilds);
        }
        if (callbacks_.onGuildChannels) {
            for (const auto& kv : sax.guildChannels) {
                callbacks_.onGuildChannels(kv.first, kv.second);
            }
            if (!sax.privateChannels.empty()) {
                std::vector<Channel> dmChans;
                dmChans.reserve(sax.privateChannels.size());
                int dmIdx = 0;
                for (const auto& raw : sax.privateChannels) {
                    Channel c;
                    c.id = raw.id;
                    c.guildId = "@me";
                    c.type = static_cast<ChannelType>(raw.type);
                    c.position = dmIdx++;
                    if (!raw.name.empty()) {
                        c.name = raw.name;
                    } else if (!raw.recipientNames.empty()) {
                        for (size_t ri = 0; ri < raw.recipientNames.size(); ++ri) {
                            if (ri > 0) c.name += ", ";
                            c.name += raw.recipientNames[ri];
                        }
                    } else if (!raw.recipientIds.empty()) {
                        for (size_t ri = 0; ri < raw.recipientIds.size(); ++ri) {
                            if (ri > 0) c.name += ", ";
                            auto pit = userProfiles_.find(raw.recipientIds[ri]);
                            c.name += (pit != userProfiles_.end() && !pit->second.displayName.empty())
                                ? pit->second.displayName
                                : raw.recipientIds[ri];
                        }
                    } else {
                        c.name = "DM";
                    }
                    if (!c.id.empty() && c.isTextLike()) {
                        dmChans.push_back(std::move(c));
                    }
                }
                if (!dmChans.empty()) {
                    callbacks_.onGuildChannels("@me", dmChans);
                }
            }
        }
        if (callbacks_.onPeerVoiceStateUpdate) {
            for (auto& vs : sax.voiceStates) {
                auto it = userProfiles_.find(vs.userId);
                vs.username = (it != userProfiles_.end() && !it->second.displayName.empty())
                    ? it->second.displayName : vs.userId;
                vs.avatar = (it != userProfiles_.end()) ? it->second.avatar : "";
                callbacks_.onPeerVoiceStateUpdate(vs);
            }
        }
    } else if (sax.eventName == "READY_SUPPLEMENTAL") {
        int discoveredStreams = 0;
        if (callbacks_.onPeerVoiceStateUpdate) {
            for (auto& vs : sax.voiceStates) {
                if (vs.selfStream) {
                    ++discoveredStreams;
                }
                auto it = userProfiles_.find(vs.userId);
                vs.username = (it != userProfiles_.end() && !it->second.displayName.empty())
                    ? it->second.displayName : vs.userId;
                vs.avatar = (it != userProfiles_.end()) ? it->second.avatar : "";
                callbacks_.onPeerVoiceStateUpdate(vs);
            }
        }
        PSC_LOG_INFO("GW", "READY_SUPPLEMENTAL (SAX) peers=" + std::to_string(sax.voiceStates.size()) +
                           " streams=" + std::to_string(discoveredStreams));
    } else if (sax.eventName == "GUILD_CREATE") {
        if (callbacks_.onGuildChannels) {
            for (const auto& kv : sax.guildChannels) {
                callbacks_.onGuildChannels(kv.first, kv.second);
            }
            if (!sax.privateChannels.empty()) {
                std::vector<Channel> dmChans;
                dmChans.reserve(sax.privateChannels.size());
                int dmIdx = 0;
                for (const auto& raw : sax.privateChannels) {
                    Channel c;
                    c.id = raw.id;
                    c.guildId = "@me";
                    c.type = static_cast<ChannelType>(raw.type);
                    c.position = dmIdx++;
                    if (!raw.name.empty()) {
                        c.name = raw.name;
                    } else if (!raw.recipientNames.empty()) {
                        for (size_t ri = 0; ri < raw.recipientNames.size(); ++ri) {
                            if (ri > 0) c.name += ", ";
                            c.name += raw.recipientNames[ri];
                        }
                    } else if (!raw.recipientIds.empty()) {
                        for (size_t ri = 0; ri < raw.recipientIds.size(); ++ri) {
                            if (ri > 0) c.name += ", ";
                            auto pit = userProfiles_.find(raw.recipientIds[ri]);
                            c.name += (pit != userProfiles_.end() && !pit->second.displayName.empty())
                                ? pit->second.displayName
                                : raw.recipientIds[ri];
                        }
                    } else {
                        c.name = "DM";
                    }
                    if (!c.id.empty() && c.isTextLike()) {
                        dmChans.push_back(std::move(c));
                    }
                }
                if (!dmChans.empty()) {
                    callbacks_.onGuildChannels("@me", dmChans);
                }
            }
        }
        if (callbacks_.onPeerVoiceStateUpdate) {
            for (auto& vs : sax.voiceStates) {
                auto it = userProfiles_.find(vs.userId);
                vs.username = (it != userProfiles_.end() && !it->second.displayName.empty())
                    ? it->second.displayName : vs.userId;
                vs.avatar = (it != userProfiles_.end()) ? it->second.avatar : "";
                callbacks_.onPeerVoiceStateUpdate(vs);
            }
        }
    } else {
        PSC_LOG_INFO("GW", "Skipped oversized event via SAX: " + sax.eventName);
    }
}

void GatewayClient::handlePayload(const std::vector<uint8_t>& rawPayload) {
    try {
        // Any payload >= 48 KB (multi-server READY, READY_SUPPLEMENTAL, GUILD_CREATE)
        // is parsed via zero-DOM SAX streaming so peak RAM stays under ~100 KB.
        if (rawPayload.size() >= 48u * 1024u) {
            handleLargePayloadSax(rawPayload);
            return;
        }

        nlohmann::json j;
        try {
            j = nlohmann::json::parse(rawPayload.begin(), rawPayload.end());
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
        std::string osTag = "unknown";
        std::string brTag = "unknown";
        if (ident.contains("d") && ident["d"].contains("properties") && ident["d"]["properties"].is_object()) {
            osTag = ident["d"]["properties"].value("os", "unknown");
            brTag = ident["d"]["properties"].value("browser", "unknown");
        }
        PSC_LOG_INFO("GW", "Sent OP 2 Identify (os=" + osTag + " browser=" + brTag + ")");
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
        std::vector<std::pair<std::string, std::vector<Channel>>> deferredChannels;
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
                    if (gItem.contains("channels") && gItem["channels"].is_array()) {
                        std::vector<Channel> gChans;
                        for (const auto& ch : gItem["channels"]) {
                            if (!ch.is_object()) continue;
                            Channel c;
                            c.id = ch.value("id", "");
                            c.guildId = g.id;
                            c.name = ch.value("name", "canal");
                            c.type = static_cast<ChannelType>(ch.value("type", -1));
                            c.position = ch.value("position", 0);
                            if (!c.id.empty() && (c.isTextLike() || c.isVoiceLike())) {
                                gChans.push_back(std::move(c));
                            }
                        }
                        if (!gChans.empty()) {
                            GatewaySaxExtractor::sortChannels(gChans);
                            deferredChannels.emplace_back(g.id, std::move(gChans));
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
        if (d.contains("auth_token") && d["auth_token"].is_string()) {
            const std::string rotated = d["auth_token"].get<std::string>();
            if (!rotated.empty() && callbacks_.onAuthTokenRefresh) {
                callbacks_.onAuthTokenRefresh(rotated);
            }
        }
        if (callbacks_.onStatus) {
            callbacks_.onStatus(ConnectionStatus::Connected);
        }
        if (callbacks_.onReady) {
            callbacks_.onReady(self, guilds);
        }
        if (callbacks_.onGuildChannels) {
            for (const auto& kv : deferredChannels) {
                callbacks_.onGuildChannels(kv.first, kv.second);
            }
            if (d.contains("private_channels") && d["private_channels"].is_array()) {
                std::vector<Channel> dmChans;
                int dmIdx = 0;
                for (const auto& dm : d["private_channels"]) {
                    if (!dm.is_object()) continue;
                    Channel c;
                    c.id = dm.value("id", "");
                    c.guildId = "@me";
                    c.type = static_cast<ChannelType>(dm.value("type", 1));
                    c.position = dmIdx++;
                    if (dm.contains("name") && dm["name"].is_string() && !dm["name"].get<std::string>().empty()) {
                        c.name = dm["name"].get<std::string>();
                    } else if (dm.contains("recipients") && dm["recipients"].is_array()) {
                        for (const auto& r : dm["recipients"]) {
                            if (!r.is_object()) continue;
                            std::string rn = (r.contains("global_name") && r["global_name"].is_string() && !r["global_name"].get<std::string>().empty())
                                ? r["global_name"].get<std::string>()
                                : r.value("username", "");
                            if (!rn.empty()) {
                                if (!c.name.empty()) c.name += ", ";
                                c.name += rn;
                            }
                        }
                    } else if (dm.contains("recipient_ids") && dm["recipient_ids"].is_array()) {
                        for (const auto& rid : dm["recipient_ids"]) {
                            if (!rid.is_string()) continue;
                            const std::string idStr = rid.get<std::string>();
                            auto pit = userProfiles_.find(idStr);
                            if (!c.name.empty()) c.name += ", ";
                            c.name += (pit != userProfiles_.end() && !pit->second.displayName.empty())
                                ? pit->second.displayName
                                : idStr;
                        }
                    }
                    if (c.name.empty()) c.name = "DM";
                    if (!c.id.empty() && c.isTextLike()) {
                        dmChans.push_back(std::move(c));
                    }
                }
                if (!dmChans.empty()) {
                    callbacks_.onGuildChannels("@me", dmChans);
                }
            }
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
        if (!gid.empty() && callbacks_.onGuildChannels && d.contains("channels") && d["channels"].is_array()) {
            std::vector<Channel> gChans;
            for (const auto& ch : d["channels"]) {
                if (!ch.is_object()) continue;
                Channel c;
                c.id = ch.value("id", "");
                c.guildId = gid;
                c.name = ch.value("name", "canal");
                c.type = static_cast<ChannelType>(ch.value("type", -1));
                c.position = ch.value("position", 0);
                if (!c.id.empty() && (c.isTextLike() || c.isVoiceLike())) {
                    gChans.push_back(std::move(c));
                }
            }
            if (!gChans.empty()) {
                GatewaySaxExtractor::sortChannels(gChans);
                callbacks_.onGuildChannels(gid, gChans);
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
    } catch (const std::bad_alloc&) {
        PSC_LOG_WARN("GW", "Out of memory handling gateway payload (" + std::to_string(rawPayload.size()) + " bytes)");
    } catch (const std::exception& ex) {
        PSC_LOG_WARN("GW", std::string("Error handling gateway payload: ") + ex.what());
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
