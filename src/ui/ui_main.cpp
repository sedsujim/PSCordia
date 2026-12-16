#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/daemon/daemon_runtime.hpp"
#include "pscordia/ipc/ipc_client.hpp"
#include "pscordia/ipc/ipc_protocol.hpp"
#include "pscordia/ui/video_decoder_client.hpp"
#include "pscordia/platform/ps4_ime.hpp"
#include "pscordia/platform/ps4_pad.hpp"
#include "pscordia/platform/ps4_system.hpp"
#include "pscordia/ui/app_ui.hpp"

#include <SDL.h>
#include <algorithm>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>

namespace {

void writeCrashLog(int sig) {
    char buf[48];
    int idx = 0;
    const char prefix[] = "\n[CRASH] signal=";
    for (size_t i = 0; i < sizeof(prefix) - 1; ++i) {
        buf[idx++] = prefix[i];
    }

    int s = sig;
    if (s < 0) {
        buf[idx++] = '-';
        s = -s;
    }
    char num[16];
    int nlen = 0;
    do {
        num[nlen++] = static_cast<char>('0' + (s % 10));
        s /= 10;
    } while (s > 0 && nlen < 16);
    for (int i = nlen - 1; i >= 0; --i) {
        buf[idx++] = num[i];
    }
    buf[idx++] = '\n';

    const int fd = open("/data/pscordia/pscordia_ui.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)write(fd, buf, static_cast<size_t>(idx));
        close(fd);
    }
}

void crashSignalHandler(int sig) {
    writeCrashLog(sig);
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

}  // namespace

int main(int /*argc*/, char* /*argv*/[]) {
    using namespace pscordia;

    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGSEGV, &crashSignalHandler);
    std::signal(SIGABRT, &crashSignalHandler);
    std::signal(SIGBUS, &crashSignalHandler);
    std::signal(SIGILL, &crashSignalHandler);
    std::signal(SIGFPE, &crashSignalHandler);

    ensureDataDirectory(kDefaultDataDir);
    Logger::instance().setFilePath(kDefaultUiLogPath, true);
    PSC_LOG_INFO("UI-MAIN", "PSCordia UI starting...");

    Ps4System sys;
    AppUi ui;
    if (!ui.init(kDefaultFontPath, kDefaultLogoBmpPath)) {
        PSC_LOG_ERROR("UI-MAIN", "AppUi::init failed, exiting cleanly");
        SDL_Delay(1500);
        sys.exitApp();
    }

    sys.initAfterSdl();

    AppConfig localCfg;
    std::string loadedPath;
    std::string cfgErr;
    loadConfigWithFallback(localCfg, loadedPath, cfgErr);
    Logger::instance().setFilePath(kDefaultUiLogPath, localCfg.logToFile);

    Ps4Pad pad;
    pad.init(sys.userId());

    Ps4Ime ime;

    IpcClient ipcClient;
    ipcClient.setPort(localCfg.ipcPort);

    VideoDecoderClient videoClient;
    videoClient.setPort(kDefaultVideoPort);

    DaemonRuntime embeddedDaemon;
    const uint64_t uiStartMs = SDL_GetTicks64();

    UiViewState view;
    bool running = true;
    bool wasConnected = false;
    bool triedDaemonLaunch = false;

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
            }
        }

        const uint64_t nowMs = SDL_GetTicks64();
        ipcClient.update(nowMs);
        if (!ipcClient.isConnected() && !triedDaemonLaunch && (nowMs - uiStartMs) >= 500) {
            triedDaemonLaunch = true;
            sys.tryLaunchDaemon("PSCD00002");
        }
        if (!ipcClient.isConnected() && !embeddedDaemon.isRunning() && (nowMs - uiStartMs) >= 5500) {
            PSC_LOG_INFO("UI-MAIN", "No external pscordiad detected; starting embedded DaemonRuntime fallback");
            embeddedDaemon.start(sys.userId(), true);
        }
        view.daemonConnected = ipcClient.isConnected();
        view.daemonIsExternal = view.daemonConnected && !embeddedDaemon.isRunning();

        if (view.daemonConnected && !wasConnected) {
            ipcClient.sendCommand(ipc::makeCmdGetState());
            PSC_LOG_INFO("UI-MAIN", "Sent initial get_state to daemon");
        }
        wasConnected = view.daemonConnected;

        nlohmann::json ipcEv;
        while (ipcClient.popEvent(ipcEv)) {
            const std::string evName = ipcEv.value("event", "");
            if (evName == "state_snapshot") {
                view.snapshot = ipc::parseStateSnapshot(ipcEv);
                view.bannerError.clear();
            } else if (evName == "gateway_status") {
                view.snapshot.gatewayStatus = static_cast<ConnectionStatus>(ipcEv.value("status", 0));
                if (ipcEv.contains("self_user") && ipcEv["self_user"].is_object()) {
                    view.snapshot.selfUser = userSelfFromJson(ipcEv["self_user"]);
                }
            } else if (evName == "guilds") {
                view.snapshot.guilds.clear();
                if (ipcEv.contains("guilds") && ipcEv["guilds"].is_array()) {
                    for (const auto& item : ipcEv["guilds"]) {
                        view.snapshot.guilds.push_back(guildFromJson(item));
                    }
                }
                if (view.selectedGuildIdx >= static_cast<int>(view.snapshot.guilds.size())) {
                    view.selectedGuildIdx = 0;
                }
            } else if (evName == "channels") {
                view.snapshot.activeGuildId = ipcEv.value("guild_id", view.snapshot.activeGuildId);
                view.snapshot.channels.clear();
                if (ipcEv.contains("channels") && ipcEv["channels"].is_array()) {
                    for (const auto& item : ipcEv["channels"]) {
                        view.snapshot.channels.push_back(channelFromJson(item));
                    }
                }
                view.selectedChannelIdx = 0;
            } else if (evName == "messages") {
                view.snapshot.activeChannelId = ipcEv.value("channel_id", view.snapshot.activeChannelId);
                view.snapshot.messages.clear();
                if (ipcEv.contains("messages") && ipcEv["messages"].is_array()) {
                    for (const auto& item : ipcEv["messages"]) {
                        view.snapshot.messages.push_back(messageFromJson(item));
                    }
                }
                view.messageScrollOffset = 0;
            } else if (evName == "message_create") {
                if (ipcEv.contains("message") && ipcEv["message"].is_object()) {
                    Message m = messageFromJson(ipcEv["message"]);
                    if (m.channelId == view.snapshot.activeChannelId) {
                        view.snapshot.messages.push_back(std::move(m));
                    }
                }
            } else if (evName == "voice_status") {
                view.snapshot.voiceStatus = static_cast<VoiceStatus>(ipcEv.value("status", 0));
                view.snapshot.voiceGuildId = ipcEv.value("guild_id", "");
                view.snapshot.voiceChannelId = ipcEv.value("channel_id", "");
                view.snapshot.voiceChannelName = ipcEv.value("channel_name", "");
                view.snapshot.micMuted = ipcEv.value("mic_muted", false);
                view.snapshot.daveActive = ipcEv.value("dave_active", false);
            } else if (evName == "voice_speaking") {
                view.snapshot.micRms = ipcEv.value("mic_rms", 0.0f);
                view.snapshot.speakers.clear();
                if (ipcEv.contains("speakers") && ipcEv["speakers"].is_array()) {
                    for (const auto& item : ipcEv["speakers"]) {
                        view.snapshot.speakers.push_back(voiceSpeakerFromJson(item));
                    }
                }
            } else if (evName == "logs") {
                view.snapshot.recentLogs.clear();
                if (ipcEv.contains("logs") && ipcEv["logs"].is_array()) {
                    for (const auto& l : ipcEv["logs"]) {
                        if (l.is_string()) view.snapshot.recentLogs.push_back(l.get<std::string>());
                    }
                }
            } else if (evName == "stream_status") {
                view.snapshot.streamStatus = static_cast<StreamStatus>(ipcEv.value("status", 0));
                view.snapshot.activeStreamKey = ipcEv.value("stream_key", "");
                view.snapshot.activeStreamLabel = ipcEv.value("label", "");
                if (view.snapshot.streamStatus == StreamStatus::Idle ||
                    view.snapshot.streamStatus == StreamStatus::Error) {
                    view.watchingStreamRequested = false;
                    view.watchingVideo = false;
                }
            } else if (evName == "active_streams") {
                view.snapshot.availableStreams.clear();
                if (ipcEv.contains("streams") && ipcEv["streams"].is_array()) {
                    for (const auto& item : ipcEv["streams"]) {
                        view.snapshot.availableStreams.push_back(activeStreamFromJson(item));
                    }
                }
                if (view.selectedStreamIdx >= static_cast<int>(view.snapshot.availableStreams.size())) {
                    view.selectedStreamIdx = 0;
                }
            } else if (evName == "error") {
                view.bannerError = ipcEv.value("message", "Error del daemon");
            }
        }

        const bool shouldReceiveVideo =
            view.watchingStreamRequested || (view.snapshot.streamStatus == StreamStatus::Watching);
        videoClient.setActive(shouldReceiveVideo);
        if (shouldReceiveVideo) {
            Yuv420Frame vidFrame;
            if (videoClient.takeLatestFrame(vidFrame)) {
                ui.updateVideoFrame(vidFrame);
                view.watchingVideo = true;
                view.videoW = vidFrame.width;
                view.videoH = vidFrame.height;
            }
        } else {
            view.watchingVideo = false;
        }

        // Procesar teclado virtual PS4 si está abierto
        if (ime.isRunning()) {
            std::string composed;
            const ImeState imeSt = ime.poll(composed);
            if (imeSt == ImeState::Confirmed && !composed.empty() && !view.snapshot.activeChannelId.empty()) {
                ipcClient.sendCommand(ipc::makeCmdSendMessage(view.snapshot.activeChannelId, composed));
            }
        } else {
            pad.update();

            const bool inFullscreenStream =
                view.watchingStreamRequested || (view.snapshot.streamStatus == StreamStatus::Watching);

            if (pad.justPressed(PadButton::Options) && !inFullscreenStream) {
                view.showLogOverlay = !view.showLogOverlay;
                if (view.showLogOverlay && view.daemonConnected) {
                    ipcClient.sendCommand(ipc::makeCmdGetLogs());
                }
            }

            if (pad.justPressed(PadButton::Triangle) && view.daemonConnected) {
                ipcClient.sendCommand(ipc::makeCmdSetMute(!view.snapshot.micMuted));
            }

            if (pad.justPressed(PadButton::Square) && view.daemonConnected) {
                if (inFullscreenStream) {
                    ipcClient.sendCommand(ipc::makeCmdStopStream());
                    view.watchingStreamRequested = false;
                    view.watchingVideo = false;
                } else {
                    view.showStreamOverlay = !view.showStreamOverlay;
                    view.selectedStreamIdx = 0;
                }
            }

            if (inFullscreenStream) {
                if (pad.justPressed(PadButton::Circle) && view.daemonConnected) {
                    ipcClient.sendCommand(ipc::makeCmdStopStream());
                    view.watchingStreamRequested = false;
                    view.watchingVideo = false;
                }
            } else if (view.showStreamOverlay) {
                if (pad.justPressed(PadButton::Circle)) {
                    view.showStreamOverlay = false;
                } else if (pad.justPressed(PadButton::Up) && view.selectedStreamIdx > 0) {
                    --view.selectedStreamIdx;
                } else if (pad.justPressed(PadButton::Down) &&
                           view.selectedStreamIdx + 1 < static_cast<int>(view.snapshot.availableStreams.size())) {
                    ++view.selectedStreamIdx;
                } else if (pad.justPressed(PadButton::Cross) && view.daemonConnected &&
                           !view.snapshot.availableStreams.empty()) {
                    if (view.snapshot.voiceChannelId.empty()) {
                        view.bannerError = "Entra primero a un canal [VOZ] con [X]";
                        view.showStreamOverlay = false;
                    } else {
                        const int idx = std::max(0, std::min(view.selectedStreamIdx,
                            static_cast<int>(view.snapshot.availableStreams.size()) - 1));
                        const auto& st = view.snapshot.availableStreams[static_cast<size_t>(idx)];
                        view.snapshot.activeStreamLabel = st.username.empty() ? st.userId : st.username;
                        ipcClient.sendCommand(ipc::makeCmdWatchStream(st.streamKey));
                        view.showStreamOverlay = false;
                        view.watchingStreamRequested = true;
                        view.watchingVideo = false;
                    }
                }
            } else {
                if (pad.justPressed(PadButton::L1)) {
                    int p = static_cast<int>(view.activePane);
                    view.activePane = static_cast<UiPane>((p + 2) % 3);
                }
                if (pad.justPressed(PadButton::R1)) {
                    int p = static_cast<int>(view.activePane);
                    view.activePane = static_cast<UiPane>((p + 1) % 3);
                }

                if (pad.justPressed(PadButton::R2) && view.daemonConnected) {
                    if (view.snapshot.streamStatus == StreamStatus::Broadcasting) {
                        ipcClient.sendCommand(ipc::makeCmdStopStream());
                    } else if (view.snapshot.voiceStatus == VoiceStatus::Connected) {
                        ipcClient.sendCommand(ipc::makeCmdStartGoLive());
                    } else {
                        view.bannerError = "Conecta a un canal de voz antes de usar Go Live";
                    }
                }

                if (pad.justPressed(PadButton::Circle)) {
                    if (view.snapshot.voiceStatus != VoiceStatus::Disconnected && view.daemonConnected) {
                        ipcClient.sendCommand(ipc::makeCmdLeaveVoice());
                    } else {
                        view.activePane = UiPane::Channels;
                    }
                }

                if (pad.justPressed(PadButton::Up)) {
                    if (view.activePane == UiPane::Guilds && view.selectedGuildIdx > 0) {
                        --view.selectedGuildIdx;
                    } else if (view.activePane == UiPane::Channels && view.selectedChannelIdx > 0) {
                        --view.selectedChannelIdx;
                    } else if (view.activePane == UiPane::Messages &&
                               view.messageScrollOffset + 1 < static_cast<int>(view.snapshot.messages.size())) {
                        ++view.messageScrollOffset;
                    }
                }

                if (pad.justPressed(PadButton::Down)) {
                    if (view.activePane == UiPane::Guilds &&
                        view.selectedGuildIdx + 1 < static_cast<int>(view.snapshot.guilds.size())) {
                        ++view.selectedGuildIdx;
                    } else if (view.activePane == UiPane::Channels &&
                               view.selectedChannelIdx + 1 < static_cast<int>(view.snapshot.channels.size())) {
                        ++view.selectedChannelIdx;
                    } else if (view.activePane == UiPane::Messages && view.messageScrollOffset > 0) {
                        --view.messageScrollOffset;
                    }
                }

                if (pad.justPressed(PadButton::Cross) && view.daemonConnected) {
                    if (view.activePane == UiPane::Guilds &&
                        view.selectedGuildIdx >= 0 &&
                        view.selectedGuildIdx < static_cast<int>(view.snapshot.guilds.size())) {
                        const auto& g = view.snapshot.guilds[static_cast<size_t>(view.selectedGuildIdx)];
                        ipcClient.sendCommand(ipc::makeCmdSelectGuild(g.id));
                        view.activePane = UiPane::Channels;
                    } else if (view.activePane == UiPane::Channels &&
                               view.selectedChannelIdx >= 0 &&
                               view.selectedChannelIdx < static_cast<int>(view.snapshot.channels.size())) {
                        const auto& ch = view.snapshot.channels[static_cast<size_t>(view.selectedChannelIdx)];
                        if (ch.isVoiceLike()) {
                            ipcClient.sendCommand(ipc::makeCmdJoinVoice(view.snapshot.activeGuildId, ch.id));
                        } else {
                            ipcClient.sendCommand(ipc::makeCmdSelectChannel(view.snapshot.activeGuildId, ch.id));
                            view.activePane = UiPane::Messages;
                        }
                    } else if (view.activePane == UiPane::Messages && !view.snapshot.activeChannelId.empty()) {
                        ime.open(sys.userId(), "PSCordia - Enviar mensaje", "Escribe tu mensaje...", "", 500);
                    }
                }
            }
        }

        // LED del DualShock 4 según estado de voz
        if (view.snapshot.micMuted) {
            pad.setLightBar(242, 63, 67);
        } else if (view.snapshot.voiceStatus == VoiceStatus::Connected) {
            pad.setLightBar(35, 165, 90);
        } else {
            pad.setLightBar(88, 101, 242);
        }

        ui.render(view);
        SDL_Delay(16);
    }

    // Al cerrar la UI, solo desconectamos el socket local; si hay daemon externo, la llamada sigue activa.
    videoClient.setActive(false);
    ipcClient.disconnect();
    embeddedDaemon.stop();
    ui.shutdown();
    pad.shutdown();
    sys.exitApp();
}
