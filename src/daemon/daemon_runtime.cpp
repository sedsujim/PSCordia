#include "pscordia/daemon/daemon_runtime.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/discord/gateway_client.hpp"
#include "pscordia/discord/models.hpp"
#include "pscordia/discord/rest_client.hpp"
#include "pscordia/ipc/ipc_protocol.hpp"
#include "pscordia/ipc/ipc_server.hpp"
#include "pscordia/ipc/video_frame_bridge.hpp"
#include "pscordia/platform/ps4_audio.hpp"
#include "pscordia/platform/ps4_game_tracker.hpp"
#include "pscordia/platform/ps4_random.hpp"
#include "pscordia/voice/dave_session.hpp"
#include "pscordia/voice/stream_engine.hpp"
#include "pscordia/voice/voice_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifdef __PS4__
extern "C" {
int32_t sceUserServiceGetForegroundUser(int32_t* userId);
}
#endif

namespace pscordia {

namespace {

struct DaemonTask {
    int clientFd = -1;
    nlohmann::json cmd;
};

}  // namespace

DaemonRuntime::~DaemonRuntime() {
    stop();
}

bool DaemonRuntime::start(int32_t userId, bool manageAudio, bool isEmbedded) {
    if (running_.exchange(true)) {
        return true;
    }
    userId_ = userId;
    manageAudio_ = manageAudio;
    isEmbedded_ = isEmbedded;
    PSC_LOG_INFO("DAEMON", std::string("Spawning DaemonRuntime worker thread (embedded=") +
                           (isEmbedded_ ? "1" : "0") + ")...");
    if (!worker_.start([this]() { runLoop(); }, 1024u * 1024u)) {
        PSC_LOG_ERROR("DAEMON", "DaemonRuntime worker_.start() failed");
        running_.store(false);
        return false;
    }
    PSC_LOG_INFO("DAEMON", "DaemonRuntime worker thread started");
    return true;
}

void DaemonRuntime::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void DaemonRuntime::runLoop() {
  try {
    PSC_LOG_INFO("DAEMON", "[1/8] runLoop entered -> initPs4Crypto");
    initPs4Crypto();

    PSC_LOG_INFO("DAEMON", "[2/8] loadConfigWithFallback");
    AppConfig config;
    std::string loadedPath;
    std::string cfgErr;
    const bool configOk = loadConfigWithFallback(config, loadedPath, cfgErr);

    PSC_LOG_INFO("DAEMON", "DaemonRuntime starting (DAVE compiled=" + std::string(DaveSession::isCompiledWithDave() ? "YES" : "NO") + ")");

    if (!configOk) {
        PSC_LOG_ERROR("DAEMON", cfgErr);
    } else {
        PSC_LOG_INFO("DAEMON", "Loaded config from " + loadedPath);
    }

    PSC_LOG_INFO("DAEMON", "[3/8] Ps4Audio::init");
    auto audio = std::make_unique<Ps4Audio>();
    if (manageAudio_) {
        AudioConfig initAudioCfg = config.audio;
        // In sandboxed embedded mode (PKG-only without PSCD00002), MAIN (0xFF) is universally
        // supported across FW 9.00/10.01/11.00/12.52 without requiring VSH VOICE permissions.
        if (isEmbedded_ && !configOk) {
            initAudioCfg.outputPort = AudioOutPortPreference::Main;
        }
        audio->init(userId_, initAudioCfg);
    }

    PSC_LOG_INFO("DAEMON", "[4/8] Creating RestClient");
    auto rest = std::make_unique<RestClient>(config);
    PSC_LOG_INFO("DAEMON", "[5/8] Creating VoiceEngine, VideoFrameServer & StreamEngine");
    auto videoServer = std::make_unique<VideoFrameServer>();
    videoServer->start(kDefaultVideoPort);
    auto voice = std::make_unique<VoiceEngine>(config, *audio);
    auto stream = std::make_unique<StreamEngine>(config, *audio, *videoServer);
    PSC_LOG_INFO("DAEMON", "[6/8] Creating GatewayClient & IpcServer");
    auto gateway = std::make_unique<GatewayClient>(config);
    auto ipcServer = std::make_unique<IpcServer>();

    std::mutex stateMutex;
    DaemonStateSnapshot state;
    std::string voiceSessionId;
    ActiveGameInfo activeGame;
    Ps4GameTracker gameTracker;
    if (!isEmbedded_) {
        gameTracker.init();
    }
    state.configLoaded = configOk;
    state.configError = cfgErr;
    state.daveEnabled = DaveSession::isCompiledWithDave();
    state.micMuted = audio->isMuted();

    std::unordered_map<std::string, std::vector<Channel>> channelCache;
    std::unordered_map<std::string, std::vector<Message>> messageCache;
    std::unordered_map<std::string, PeerVoiceState> voicePeers;

    std::mutex taskMutex;
    std::deque<DaemonTask> taskQueue;

    auto buildMergedSpeakersLocked = [&](const std::vector<VoiceSpeaker>& engineSpeakers) -> std::vector<VoiceSpeaker> {
        std::unordered_map<std::string, VoiceSpeaker> merged;

        if (!state.voiceChannelId.empty()) {
            for (const auto& kv : voicePeers) {
                const auto& p = kv.second;
                if (p.channelId != state.voiceChannelId) {
                    continue;
                }
                VoiceSpeaker vs;
                vs.userId = p.userId;
                vs.displayName = p.username.empty() ? p.userId : p.username;
                vs.avatar = p.avatar;
                vs.selfMute = p.selfMute;
                vs.selfDeaf = p.selfDeaf;
                vs.selfStream = p.selfStream;
                vs.localVolume = voice->getUserVolume(p.userId);
                vs.localMuted = voice->isUserLocalMuted(p.userId);
                merged[p.userId] = std::move(vs);
            }

            if (!state.selfUser.id.empty()) {
                auto& selfEntry = merged[state.selfUser.id];
                selfEntry.userId = state.selfUser.id;
                const std::string selfName = state.selfUser.globalName.empty()
                    ? state.selfUser.username : state.selfUser.globalName;
                if (!selfName.empty()) {
                    selfEntry.displayName = selfName;
                } else if (selfEntry.displayName.empty()) {
                    selfEntry.displayName = state.selfUser.id;
                }
                if (!state.selfUser.avatar.empty()) {
                    selfEntry.avatar = state.selfUser.avatar;
                }
                const bool muted = audio->isMuted();
                selfEntry.selfMute = muted;
                selfEntry.speaking = !muted && (audio->currentMicRms() >= config.audio.vadThreshold);
                selfEntry.selfStream = (state.streamStatus == StreamStatus::Broadcasting);
                selfEntry.localVolume = 100;
                selfEntry.localMuted = muted;
            }
        }

        for (const auto& esp : engineSpeakers) {
            if (esp.userId.empty()) {
                continue;
            }
            auto& entry = merged[esp.userId];
            entry.userId = esp.userId;
            if (entry.displayName.empty()) {
                entry.displayName = esp.displayName.empty() ? esp.userId : esp.displayName;
            }
            if (esp.ssrc != 0) {
                entry.ssrc = esp.ssrc;
            }
            if (esp.userId != state.selfUser.id) {
                entry.speaking = esp.speaking;
                entry.localVolume = esp.localVolume;
                entry.localMuted = esp.localMuted;
            }
        }

        std::vector<VoiceSpeaker> out;
        out.reserve(merged.size());
        for (auto& kv : merged) {
            out.push_back(std::move(kv.second));
        }
        std::sort(out.begin(), out.end(), [&](const VoiceSpeaker& a, const VoiceSpeaker& b) {
            const bool aSelf = (!state.selfUser.id.empty() && a.userId == state.selfUser.id);
            const bool bSelf = (!state.selfUser.id.empty() && b.userId == state.selfUser.id);
            if (aSelf != bSelf) {
                return aSelf;  // Mostrar al propio usuario o mantener orden estable
            }
            if (a.selfStream != b.selfStream) {
                return a.selfStream;
            }
            return a.displayName < b.displayName;
        });
        return out;
    };

    auto buildSnapshotLocked = [&]() -> DaemonStateSnapshot {
        DaemonStateSnapshot s = state;
        s.micRms = audio->currentMicRms();
        s.rxRms = voice->currentRxRms();
        s.micMuted = audio->isMuted();
        s.daveActive = voice->isDaveActive();
        s.speakers = buildMergedSpeakersLocked(voice->speakers());
        s.recentLogs = Logger::instance().recentLines(60);
        return s;
    };

    voice->setCallbacks(VoiceCallbacks{
        [&](VoiceStatus vst, bool daveAct) {
            std::string gid, cid, cname;
            const bool muted = audio->isMuted();
            std::vector<VoiceSpeaker> mergedSpk;
            {
                std::lock_guard<std::mutex> lk(stateMutex);
                state.voiceStatus = vst;
                state.daveActive = daveAct;
                gid = state.voiceGuildId;
                cid = state.voiceChannelId;
                cname = state.voiceChannelName;
                if (vst == VoiceStatus::Disconnected) {
                    state.voiceGuildId.clear();
                    state.voiceChannelId.clear();
                    state.voiceChannelName.clear();
                    state.speakers.clear();
                } else {
                    mergedSpk = buildMergedSpeakersLocked(voice->speakers());
                    state.speakers = mergedSpk;
                }
            }
            ipcServer->broadcast(ipc::makeEventVoiceStatus(vst, gid, cid, cname, muted, daveAct));
            ipcServer->broadcast(ipc::makeEventVoiceSpeakers(mergedSpk, audio->currentMicRms(), voice->currentRxRms()));
        },
        [&](const std::vector<VoiceSpeaker>& spk) {
            std::vector<VoiceSpeaker> mergedSpk;
            {
                std::lock_guard<std::mutex> lk(stateMutex);
                mergedSpk = buildMergedSpeakersLocked(spk);
                state.speakers = mergedSpk;
            }
            ipcServer->broadcast(ipc::makeEventVoiceSpeakers(mergedSpk, audio->currentMicRms(), voice->currentRxRms()));
        }
    });

    stream->setStatusCallback([&](StreamStatus sst, const std::string& skey, const std::string& slabel) {
        {
            std::lock_guard<std::mutex> lk(stateMutex);
            state.streamStatus = sst;
            state.activeStreamKey = skey;
            state.activeStreamLabel = slabel;
        }
        if (sst == StreamStatus::Broadcasting && !skey.empty() && gateway) {
            gateway->sendStreamSetPaused(skey, false);
        }
        ipcServer->broadcast(ipc::makeEventStreamStatus(sst, skey, slabel));
    });
    stream->setErrorCallback([&](const std::string& errMsg) {
        ipcServer->broadcast(ipc::makeEventError(errMsg));
    });

    auto wireGatewayCallbacks = [&]() -> GatewayCallbacks {
        return GatewayCallbacks{
            [&](ConnectionStatus st) {
                UserSelf selfCopy;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    state.gatewayStatus = st;
                    selfCopy = state.selfUser;
                }
                ipcServer->broadcast(ipc::makeEventGatewayStatus(st, &selfCopy));
            },
            [&](const UserSelf& self, const std::vector<Guild>& gwGuilds) {
                std::vector<Guild> finalGuilds = gwGuilds;
                if (finalGuilds.empty()) {
                    std::string err;
                    rest->getGuilds(finalGuilds, err);
                }
                ActiveGameInfo curGame;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    channelCache.clear();
                    state.selfUser = self;
                    state.guilds = finalGuilds;
                    state.gatewayStatus = ConnectionStatus::Connected;
                    curGame = activeGame;
                }
                ipcServer->broadcast(ipc::makeEventGatewayStatus(ConnectionStatus::Connected, &self));
                ipcServer->broadcast(ipc::makeEventGuilds(finalGuilds));
                if (!curGame.name.empty()) {
                    gateway->sendPresenceUpdate(curGame.name, curGame.applicationId, curGame.startEpochMs);
                }
            },
            [&](const Message& msg) {
                bool isActiveChan = false;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    auto& vec = messageCache[msg.channelId];
                    vec.push_back(msg);
                    if (vec.size() > 60) {
                        vec.erase(vec.begin());
                    }
                    if (state.activeChannelId == msg.channelId) {
                        state.messages = vec;
                        isActiveChan = true;
                    }
                }
                if (isActiveChan) {
                    ipcServer->broadcast(ipc::makeEventMessageCreate(msg));
                }
            },
            [&](const std::string& gid, const std::string& cid, const std::string& uid, const std::string& sid) {
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    voiceSessionId = cid.empty() ? "" : sid;
                }
                if (cid.empty()) {
                    stream->stop();
                }
                voice->onVoiceStateUpdate(gid, cid, uid, sid);
            },
            [&](const std::string& gid, const std::string& ep, const std::string& tok) {
                voice->onVoiceServerUpdate(gid, ep, tok);
            },
            [&](const PeerVoiceState& ev) {
                std::vector<ActiveStream> copyStreams;
                bool streamsChanged = false;
                bool peerRelevant = false;
                std::vector<VoiceSpeaker> mergedSpk;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    if (!ev.userId.empty()) {
                        auto prevIt = voicePeers.find(ev.userId);
                        const bool wasInVoiceChan = (!state.voiceChannelId.empty() && prevIt != voicePeers.end() &&
                                                     prevIt->second.channelId == state.voiceChannelId);
                        const bool nowInVoiceChan = (!state.voiceChannelId.empty() && ev.channelId == state.voiceChannelId);
                        peerRelevant = wasInVoiceChan || nowInVoiceChan;

                        if (ev.channelId.empty()) {
                            voicePeers.erase(ev.userId);
                        } else {
                            voicePeers[ev.userId] = ev;
                        }
                    }

                    if (ev.selfStream && !ev.guildId.empty() && !ev.channelId.empty()) {
                        const std::string skey = "guild:" + ev.guildId + ":" + ev.channelId + ":" + ev.userId;
                        bool found = false;
                        for (auto& existing : state.availableStreams) {
                            if (existing.userId == ev.userId) {
                                if (existing.streamKey != skey || existing.username != ev.username) {
                                    existing.streamKey = skey;
                                    existing.guildId = ev.guildId;
                                    existing.channelId = ev.channelId;
                                    existing.username = ev.username;
                                    streamsChanged = true;
                                }
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            state.availableStreams.push_back(
                                ActiveStream{skey, ev.guildId, ev.channelId, ev.userId, ev.username});
                            streamsChanged = true;
                        }
                    } else {
                        const size_t before = state.availableStreams.size();
                        state.availableStreams.erase(
                            std::remove_if(state.availableStreams.begin(), state.availableStreams.end(),
                                           [&](const ActiveStream& a) { return a.userId == ev.userId; }),
                            state.availableStreams.end());
                        streamsChanged = (state.availableStreams.size() != before);
                    }
                    if (streamsChanged) {
                        copyStreams = state.availableStreams;
                    }
                    if (peerRelevant) {
                        mergedSpk = buildMergedSpeakersLocked(voice->speakers());
                        state.speakers = mergedSpk;
                    }
                }
                if (streamsChanged) {
                    ipcServer->broadcast(ipc::makeEventActiveStreams(copyStreams));
                }
                if (peerRelevant) {
                    ipcServer->broadcast(ipc::makeEventVoiceSpeakers(mergedSpk, audio->currentMicRms(), voice->currentRxRms()));
                }
            },
            [&](const std::string& skey, const std::string& rtcServerId, const std::string& rtcChannelId) {
                stream->onStreamCreate(skey, rtcServerId, rtcChannelId);
            },
            [&](const std::string& skey, const std::string& ep, const std::string& tok) {
                stream->onStreamServerUpdate(skey, ep, tok);
            },
            [&](const std::string& skey) {
                if (stream->activeStreamKey() == skey) {
                    stream->stop();
                }
            },
            [&](const std::string& errMsg) {
                ipcServer->broadcast(ipc::makeEventError(errMsg));
            },
            [&](const std::string& gid, const std::vector<Channel>& chans) {
                if (gid.empty() || chans.empty()) {
                    return;
                }
                bool isActive = false;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    channelCache[gid] = chans;
                    if (state.activeGuildId == gid) {
                        state.channels = chans;
                        isActive = true;
                    }
                }
                if (isActive) {
                    ipcServer->broadcast(ipc::makeEventChannels(gid, chans));
                }
            },
            [&](const std::string& newToken) {
                if (newToken.empty() || newToken == config.token) {
                    return;
                }
                PSC_LOG_INFO("DAEMON", "Discord rotated auth_token in READY; updating REST/Voice/Gateway & saving config");
                config.token = newToken;
                rest->updateConfig(config);
                voice->updateConfig(config);
                stream->updateConfig(config);
                gateway->updateConfig(config);
                const std::string savePath = loadedPath.empty() ? kDefaultConfigPath : loadedPath;
                std::string saveErr;
                if (!saveConfig(savePath, config, saveErr)) {
                    PSC_LOG_WARN("DAEMON", "Failed to save rotated auth_token: " + saveErr);
                }
            }
        };
    };

    if (configOk) {
        PSC_LOG_INFO("DAEMON", "[7/8] Starting GatewayClient");
        gateway->start(wireGatewayCallbacks());
    }

    PSC_LOG_INFO("DAEMON", "[8/8] Starting IpcServer");
    ipcServer->start(config.ipcPort, [&](int clientFd, const nlohmann::json& cmd) {
        std::lock_guard<std::mutex> lk(taskMutex);
        taskQueue.push_back(DaemonTask{clientFd, cmd});
    });

    PSC_LOG_INFO("DAEMON", "DaemonRuntime entering main event loop");
    auto lastTelemetry = std::chrono::system_clock::now();
    auto lastGamePoll = lastTelemetry - std::chrono::seconds(5);

    while (running_.load(std::memory_order_relaxed)) {
        std::deque<DaemonTask> batch;
        {
            std::lock_guard<std::mutex> lk(taskMutex);
            batch.swap(taskQueue);
        }

        for (const auto& t : batch) {
            const std::string cmd = t.cmd.value("cmd", "");
            if (cmd == "get_state") {
                PSC_LOG_INFO("DAEMON", "Handling get_state command");
                std::lock_guard<std::mutex> lk(stateMutex);
                ipcServer->sendTo(t.clientFd, ipc::makeEventStateSnapshot(buildSnapshotLocked()));
            } else if (cmd == "select_guild") {
                const std::string gid = t.cmd.value("guild_id", "");
                if (gid.empty()) continue;

                std::vector<Channel> chans;
                std::string err;
                bool ok = false;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    auto it = channelCache.find(gid);
                    if (it != channelCache.end()) {
                        chans = it->second;
                        ok = true;
                    }
                }
                auto hasNumericDmName = [](const std::vector<Channel>& list) -> bool {
                    for (const auto& c : list) {
                        if (c.name.size() >= 15) {
                            bool allDigits = true;
                            for (char ch : c.name) {
                                if (ch != ',' && ch != ' ' && (ch < '0' || ch > '9')) {
                                    allDigits = false;
                                    break;
                                }
                            }
                            if (allDigits) return true;
                        }
                    }
                    return false;
                };
                if (!ok || (gid == "@me" && hasNumericDmName(chans))) {
                    std::vector<Channel> fresh;
                    if (gid == "@me") {
                        if (rest->getDmChannels(fresh, err) && !fresh.empty()) {
                            chans = std::move(fresh);
                            ok = true;
                        }
                    } else {
                        ok = rest->getGuildChannels(gid, chans, err);
                    }
                }
                if (ok) {
                    {
                        std::lock_guard<std::mutex> lk(stateMutex);
                        channelCache[gid] = chans;
                        state.activeGuildId = gid;
                        state.channels = chans;
                    }
                    ipcServer->broadcast(ipc::makeEventChannels(gid, chans));
                } else {
                    ipcServer->sendTo(t.clientFd, ipc::makeEventError(err));
                }
            } else if (cmd == "select_channel") {
                const std::string gid = t.cmd.value("guild_id", "");
                const std::string cid = t.cmd.value("channel_id", "");
                if (cid.empty()) continue;

                std::vector<Message> msgs;
                std::string err;
                if (rest->getChannelMessages(cid, 30, msgs, err)) {
                    {
                        std::lock_guard<std::mutex> lk(stateMutex);
                        if (!gid.empty()) state.activeGuildId = gid;
                        state.activeChannelId = cid;
                        messageCache[cid] = msgs;
                        state.messages = msgs;
                    }
                    ipcServer->broadcast(ipc::makeEventMessages(cid, msgs));
                } else {
                    ipcServer->sendTo(t.clientFd, ipc::makeEventError(err));
                }
            } else if (cmd == "send_message") {
                const std::string cid = t.cmd.value("channel_id", "");
                const std::string content = t.cmd.value("content", "");
                std::string err;
                if (!cid.empty() && !content.empty()) {
                    if (!rest->sendMessage(cid, content, err)) {
                        ipcServer->sendTo(t.clientFd, ipc::makeEventError("No se pudo enviar mensaje: " + err));
                    }
                }
            } else if (cmd == "join_voice") {
                const std::string gid = t.cmd.value("guild_id", "");
                const std::string cid = t.cmd.value("channel_id", "");
                if (!gid.empty() && !cid.empty()) {
#ifdef __PS4__
                    if (manageAudio_) {
                        int32_t fgUid = 0;
                        if (sceUserServiceGetForegroundUser(&fgUid) >= 0 && fgUid > 0 && fgUid != userId_) {
                            char ubuf[96];
                            std::snprintf(ubuf, sizeof(ubuf),
                                          "Active PS4 user changed 0x%08X -> 0x%08X; re-opening Ps4Audio",
                                          static_cast<unsigned>(userId_), static_cast<unsigned>(fgUid));
                            PSC_LOG_INFO("DAEMON", ubuf);
                            userId_ = fgUid;
                            const bool prevMute = audio->isMuted();
                            audio->shutdown();
                            audio->init(userId_, config.audio);
                            audio->setMuted(prevMute);
                        }
                    }
#endif
                    std::string cname = cid;
                    {
                        std::lock_guard<std::mutex> lk(stateMutex);
                        for (const auto& c : state.channels) {
                            if (c.id == cid) {
                                cname = c.name;
                                break;
                            }
                        }
                        state.voiceGuildId = gid;
                        state.voiceChannelId = cid;
                        state.voiceChannelName = cname;
                        state.voiceStatus = VoiceStatus::Connecting;
                    }
                    gateway->sendVoiceStateUpdate(gid, cid, audio->isMuted(), false);
                    ipcServer->broadcast(ipc::makeEventVoiceStatus(
                        VoiceStatus::Connecting, gid, cid, cname, audio->isMuted(), voice->isDaveActive()));
                }
            } else if (cmd == "leave_voice") {
                const std::string activeKey = stream->activeStreamKey();
                if (!activeKey.empty()) {
                    gateway->sendStreamDelete(activeKey);
                }
                stream->stop();
                std::string gid;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    gid = state.voiceGuildId;
                }
                if (!gid.empty()) {
                    gateway->sendVoiceStateUpdate(gid, "", audio->isMuted(), false);
                }
                voice->disconnect();
            } else if (cmd == "watch_stream") {
                const std::string skey = t.cmd.value("stream_key", "");
                std::string selfUid, sid, vcid, label, streamerUid;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    selfUid = state.selfUser.id;
                    sid = voiceSessionId;
                    vcid = state.voiceChannelId;
                    for (const auto& a : state.availableStreams) {
                        if (a.streamKey == skey) {
                            label = a.username;
                            streamerUid = a.userId;
                            break;
                        }
                    }
                }
                if (skey.empty() || vcid.empty() || sid.empty()) {
                    ipcServer->sendTo(t.clientFd, ipc::makeEventError("Conecta primero a un canal de voz"));
                } else {
                    if (streamerUid.empty()) {
                        const size_t colonPos = skey.rfind(':');
                        streamerUid = (colonPos != std::string::npos) ? skey.substr(colonPos + 1) : "";
                    }
                    if (label.empty()) {
                        label = streamerUid;
                    }
                    if (config.accountType == AccountType::Bot) {
                        ipcServer->sendTo(t.clientFd, ipc::makeEventError(
                            "Aviso: Discord requiere account_type=user en config.json para Watch Stream/Go Live"));
                    }
                    stream->beginWatch(skey, label, selfUid, sid, streamerUid);
                    gateway->sendStreamWatch(skey);
                }
            } else if (cmd == "start_go_live") {
                std::string gid, cid, selfUid, sid;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    gid = state.voiceGuildId;
                    cid = state.voiceChannelId;
                    selfUid = state.selfUser.id;
                    sid = voiceSessionId;
                }
                if (gid.empty() || cid.empty() || selfUid.empty() || sid.empty()) {
                    ipcServer->sendTo(t.clientFd, ipc::makeEventError("Conecta primero a un canal de voz"));
                } else {
                    if (config.accountType == AccountType::Bot) {
                        ipcServer->sendTo(t.clientFd, ipc::makeEventError(
                            "Aviso: Discord bloquea Go Live en cuentas Bot; usa account_type=user en config.json"));
                    }
                    const std::string skey = "guild:" + gid + ":" + cid + ":" + selfUid;
                    stream->beginBroadcast(skey, selfUid, sid);
                    gateway->sendStreamCreate(gid, cid);
                }
            } else if (cmd == "stop_stream") {
                const std::string activeKey = stream->activeStreamKey();
                if (!activeKey.empty()) {
                    gateway->sendStreamDelete(activeKey);
                }
                stream->stop();
            } else if (cmd == "set_mute") {
                const bool muted = t.cmd.value("muted", false);
                audio->setMuted(muted);
                std::string gid, cid, cname;
                VoiceStatus vst = VoiceStatus::Disconnected;
                std::vector<VoiceSpeaker> mergedSpk;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    state.micMuted = muted;
                    gid = state.voiceGuildId;
                    cid = state.voiceChannelId;
                    cname = state.voiceChannelName;
                    vst = state.voiceStatus;
                    mergedSpk = buildMergedSpeakersLocked(voice->speakers());
                    state.speakers = mergedSpk;
                }
                if (!gid.empty() && !cid.empty()) {
                    gateway->sendVoiceStateUpdate(gid, cid, muted, false);
                }
                ipcServer->broadcast(ipc::makeEventVoiceStatus(
                    vst, gid, cid, cname, muted, voice->isDaveActive()));
                ipcServer->broadcast(ipc::makeEventVoiceSpeakers(mergedSpk, audio->currentMicRms(), voice->currentRxRms()));
            } else if (cmd == "set_user_volume") {
                const std::string uid = t.cmd.value("user_id", "");
                const int vol = t.cmd.value("volume", 100);
                voice->setUserVolume(uid, vol);
                std::vector<VoiceSpeaker> mergedSpk;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    mergedSpk = buildMergedSpeakersLocked(voice->speakers());
                    state.speakers = mergedSpk;
                }
                ipcServer->broadcast(ipc::makeEventVoiceSpeakers(mergedSpk, audio->currentMicRms(), voice->currentRxRms()));
            } else if (cmd == "set_user_local_mute") {
                const std::string uid = t.cmd.value("user_id", "");
                const bool muted = t.cmd.value("muted", false);
                voice->setUserLocalMute(uid, muted);
                std::vector<VoiceSpeaker> mergedSpk;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    mergedSpk = buildMergedSpeakersLocked(voice->speakers());
                    state.speakers = mergedSpk;
                }
                ipcServer->broadcast(ipc::makeEventVoiceSpeakers(mergedSpk, audio->currentMicRms(), voice->currentRxRms()));
            } else if (cmd == "reload_config") {
                AppConfig newCfg;
                std::string path, err;
                if (loadConfigWithFallback(newCfg, path, err)) {
                    const bool audioPortChanged = (newCfg.audio.outputPort != config.audio.outputPort);
                    const bool tokenChanged = (newCfg.token != config.token ||
                                               newCfg.accountType != config.accountType ||
                                               newCfg.gatewayUrl != config.gatewayUrl ||
                                               newCfg.userAgent != config.userAgent);
                    config = newCfg;
                    if (manageAudio_ && audioPortChanged) {
                        PSC_LOG_INFO("DAEMON", std::string("Re-opening Ps4Audio for port=") +
                                     audioOutPortToString(config.audio.outputPort));
                        audio->shutdown();
                        audio->init(userId_, config.audio);
                    }
                    rest->updateConfig(config);
                    voice->updateConfig(config);
                    stream->updateConfig(config);
                    gateway->updateConfig(config);
                    if (tokenChanged || state.gatewayStatus == ConnectionStatus::Error ||
                        state.gatewayStatus == ConnectionStatus::Disconnected) {
                        gateway->stop();
                        gateway->start(wireGatewayCallbacks());
                    }
                    std::lock_guard<std::mutex> lk(stateMutex);
                    state.configLoaded = true;
                    state.configError.clear();
                    ipcServer->broadcast(ipc::makeEventStateSnapshot(buildSnapshotLocked()));
                } else {
                    ipcServer->sendTo(t.clientFd, ipc::makeEventError(err));
                }
            } else if (cmd == "get_logs") {
                ipcServer->sendTo(t.clientFd, ipc::makeEventLogs(Logger::instance().recentLines(60)));
            } else if (cmd == "shutdown_daemon") {
                PSC_LOG_INFO("DAEMON", "Received shutdown_daemon command; exiting cleanly");
                running_.store(false);
                break;
            }
        }

        const auto now = std::chrono::system_clock::now();
        const auto telElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTelemetry).count();
        if (telElapsedMs < 0) {
            lastTelemetry = now;
        } else if (ipcServer->clientCount() > 0 && telElapsedMs >= 150) {
            lastTelemetry = now;
            if (voice->status() == VoiceStatus::Connected || voice->status() == VoiceStatus::Handshaking) {
                std::vector<VoiceSpeaker> mergedSpk;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    mergedSpk = buildMergedSpeakersLocked(voice->speakers());
                    state.speakers = mergedSpk;
                }
                ipcServer->broadcast(ipc::makeEventVoiceSpeakers(mergedSpk, audio->currentMicRms(), voice->currentRxRms()));
            }
        }

        const auto gameElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastGamePoll).count();
        if (gameElapsedMs < 0) {
            lastGamePoll = now;
        } else if (!isEmbedded_ && gameElapsedMs >= 5000) {
            lastGamePoll = now;
            const int64_t nowEpochMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
            ActiveGameInfo curGame;
            if (gameTracker.poll(nowEpochMs, curGame)) {
                bool gwConnected = false;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    activeGame = curGame;
                    gwConnected = (state.gatewayStatus == ConnectionStatus::Connected);
                }
                if (!curGame.name.empty()) {
                    PSC_LOG_INFO("PRESENCE", "Active PS4 game: " + curGame.name +
                                             " (title_id=" + curGame.titleId +
                                             ", app_id=" + (curGame.applicationId.empty() ? std::string("none") : curGame.applicationId) + ")");
                    if (gwConnected) {
                        gateway->sendPresenceUpdate(curGame.name, curGame.applicationId, curGame.startEpochMs);
                    }
                } else {
                    PSC_LOG_INFO("PRESENCE", "No active PS4 game -> clearing Discord presence");
                    if (gwConnected) {
                        gateway->clearPresence();
                    }
                }
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }

    PSC_LOG_INFO("DAEMON", "DaemonRuntime stopping...");
    ipcServer->stop();
    stream->stop();
    videoServer->stop();
    voice->disconnect();
    gateway->stop();
    if (manageAudio_) {
        audio->shutdown();
    }
  } catch (const std::exception& ex) {
    PSC_LOG_ERROR("DAEMON", std::string("Unhandled exception in runLoop: ") + ex.what());
  } catch (...) {
    PSC_LOG_ERROR("DAEMON", "Unknown exception in runLoop");
  }
}

}  // namespace pscordia
