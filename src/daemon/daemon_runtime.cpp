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
#include "pscordia/platform/ps4_random.hpp"
#include "pscordia/voice/dave_session.hpp"
#include "pscordia/voice/stream_engine.hpp"
#include "pscordia/voice/voice_engine.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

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

bool DaemonRuntime::start(int32_t userId, bool manageAudio) {
    if (running_.exchange(true)) {
        return true;
    }
    userId_ = userId;
    manageAudio_ = manageAudio;
    PSC_LOG_INFO("DAEMON", "Spawning DaemonRuntime worker thread...");
    if (!worker_.start([this]() { runLoop(); })) {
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
        audio->init(userId_, config.audio);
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
    state.configLoaded = configOk;
    state.configError = cfgErr;
    state.daveEnabled = DaveSession::isCompiledWithDave();
    state.micMuted = audio->isMuted();

    std::unordered_map<std::string, std::vector<Channel>> channelCache;
    std::unordered_map<std::string, std::vector<Message>> messageCache;

    std::mutex taskMutex;
    std::deque<DaemonTask> taskQueue;

    auto buildSnapshotLocked = [&]() -> DaemonStateSnapshot {
        DaemonStateSnapshot s = state;
        s.micRms = audio->currentMicRms();
        s.micMuted = audio->isMuted();
        s.daveActive = voice->isDaveActive();
        s.recentLogs = Logger::instance().recentLines(60);
        return s;
    };

    voice->setCallbacks(VoiceCallbacks{
        [&](VoiceStatus vst, bool daveAct) {
            std::string gid, cid, cname;
            const bool muted = audio->isMuted();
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
                }
            }
            ipcServer->broadcast(ipc::makeEventVoiceStatus(vst, gid, cid, cname, muted, daveAct));
        },
        [&](const std::vector<VoiceSpeaker>& spk) {
            {
                std::lock_guard<std::mutex> lk(stateMutex);
                state.speakers = spk;
            }
            ipcServer->broadcast(ipc::makeEventVoiceSpeakers(spk, audio->currentMicRms()));
        }
    });

    stream->setStatusCallback([&](StreamStatus sst, const std::string& skey, const std::string& slabel) {
        {
            std::lock_guard<std::mutex> lk(stateMutex);
            state.streamStatus = sst;
            state.activeStreamKey = skey;
            state.activeStreamLabel = slabel;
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
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    state.selfUser = self;
                    state.guilds = finalGuilds;
                    state.gatewayStatus = ConnectionStatus::Connected;
                }
                ipcServer->broadcast(ipc::makeEventGatewayStatus(ConnectionStatus::Connected, &self));
                ipcServer->broadcast(ipc::makeEventGuilds(finalGuilds));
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
            [&](const std::string& gid, const std::string& cid, const std::string& uid, const std::string& uname, bool selfStream) {
                std::vector<ActiveStream> copyStreams;
                bool changed = false;
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    if (selfStream && !gid.empty() && !cid.empty()) {
                        const std::string skey = "guild:" + gid + ":" + cid + ":" + uid;
                        bool found = false;
                        for (auto& existing : state.availableStreams) {
                            if (existing.userId == uid) {
                                if (existing.streamKey != skey || existing.username != uname) {
                                    existing.streamKey = skey;
                                    existing.guildId = gid;
                                    existing.channelId = cid;
                                    existing.username = uname;
                                    changed = true;
                                }
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            state.availableStreams.push_back(ActiveStream{skey, gid, cid, uid, uname});
                            changed = true;
                        }
                    } else {
                        const size_t before = state.availableStreams.size();
                        state.availableStreams.erase(
                            std::remove_if(state.availableStreams.begin(), state.availableStreams.end(),
                                           [&](const ActiveStream& a) { return a.userId == uid; }),
                            state.availableStreams.end());
                        changed = (state.availableStreams.size() != before);
                    }
                    if (changed) {
                        copyStreams = state.availableStreams;
                    }
                }
                if (changed) {
                    ipcServer->broadcast(ipc::makeEventActiveStreams(copyStreams));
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
                if (!ok) {
                    ok = rest->getGuildChannels(gid, chans, err);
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
                {
                    std::lock_guard<std::mutex> lk(stateMutex);
                    state.micMuted = muted;
                    gid = state.voiceGuildId;
                    cid = state.voiceChannelId;
                    cname = state.voiceChannelName;
                    vst = state.voiceStatus;
                }
                if (!gid.empty() && !cid.empty()) {
                    gateway->sendVoiceStateUpdate(gid, cid, muted, false);
                }
                ipcServer->broadcast(ipc::makeEventVoiceStatus(
                    vst, gid, cid, cname, muted, voice->isDaveActive()));
            } else if (cmd == "reload_config") {
                AppConfig newCfg;
                std::string path, err;
                if (loadConfigWithFallback(newCfg, path, err)) {
                    config = newCfg;
                    rest->updateConfig(config);
                    voice->updateConfig(config);
                    stream->updateConfig(config);
                    gateway->stop();
                    gateway->start(wireGatewayCallbacks());
                    std::lock_guard<std::mutex> lk(stateMutex);
                    state.configLoaded = true;
                    state.configError.clear();
                    ipcServer->broadcast(ipc::makeEventStateSnapshot(buildSnapshotLocked()));
                } else {
                    ipcServer->sendTo(t.clientFd, ipc::makeEventError(err));
                }
            } else if (cmd == "get_logs") {
                ipcServer->sendTo(t.clientFd, ipc::makeEventLogs(Logger::instance().recentLines(60)));
            }
        }

        const auto now = std::chrono::system_clock::now();
        const auto telElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTelemetry).count();
        if (telElapsedMs < 0) {
            lastTelemetry = now;
        } else if (ipcServer->clientCount() > 0 && telElapsedMs >= 150) {
            lastTelemetry = now;
            if (voice->status() == VoiceStatus::Connected) {
                ipcServer->broadcast(ipc::makeEventVoiceSpeakers(voice->speakers(), audio->currentMicRms()));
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
