#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/daemon/daemon_runtime.hpp"
#include "pscordia/discord/remote_auth.hpp"
#include "pscordia/ipc/ipc_client.hpp"
#include "pscordia/ipc/ipc_protocol.hpp"
#include "pscordia/ui/video_decoder_client.hpp"
#include "pscordia/platform/ps4_daemon_installer.hpp"
#include "pscordia/platform/ps4_ime.hpp"
#include "pscordia/platform/ps4_pad.hpp"
#include "pscordia/platform/ps4_system.hpp"
#include "pscordia/ui/app_ui.hpp"
#include "pscordia/ui/avatar_cache.hpp"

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
    const bool hasValidConfig = loadConfigWithFallback(localCfg, loadedPath, cfgErr);
    Logger::instance().setFilePath(kDefaultUiLogPath, localCfg.logToFile);

    Ps4Pad pad;
    pad.init(sys.userId());

    Ps4Ime ime;

    IpcClient ipcClient;
    ipcClient.setPort(localCfg.ipcPort);

    VideoDecoderClient videoClient;
    videoClient.setPort(kDefaultVideoPort);

    AvatarCache avatarCache;
    avatarCache.start(localCfg.verifyTls);

    RemoteAuthClient remoteAuth;
    DaemonRuntime embeddedDaemon;
    const uint64_t uiStartMs = SDL_GetTicks64();

    UiViewState view;
    view.uiSpanish = (localCfg.uiLanguage == "es");
    view.autoOpenStage = localCfg.autoOpenStage;
    view.audioOutputPort = localCfg.audio.outputPort;
    view.startMuted = localCfg.audio.startMuted;
    bool running = true;
    bool wasConnected = false;
    bool triedDaemonLaunch = false;
    bool pendingConfigReload = false;

    enum class ImeTarget {
        None,
        ChatMessage,
        LoginEmail,
        LoginPassword,
        LoginMfaCode
    };
    ImeTarget imeTarget = ImeTarget::None;

    auto applyNewLoginToken = [&](const std::string& newTok, AccountType acct, const std::string& ua) {
        if (newTok.empty()) return;
        AppConfig diskCfg;
        std::string diskPath, diskErr;
        if (loadConfigWithFallback(diskCfg, diskPath, diskErr)) {
            localCfg = diskCfg;
            loadedPath = diskPath;
        }
        localCfg.token = newTok;
        localCfg.accountType = acct;
        if (!ua.empty()) {
            localCfg.userAgent = ua;
        }
        localCfg.clientBuildNumber = 480000;
        localCfg.gatewayUrl = (acct == AccountType::Bot)
            ? "wss://gateway.discord.gg/?v=10&encoding=json"
            : "wss://gateway.discord.gg/?v=9&encoding=json";
        localCfg.restBaseUrl = (acct == AccountType::Bot)
            ? "https://discord.com/api/v10"
            : "https://discord.com/api/v9";
        localCfg.uiLanguage = view.uiSpanish ? "es" : "en";
        localCfg.autoOpenStage = view.autoOpenStage;
        localCfg.audio.outputPort = view.audioOutputPort;
        localCfg.audio.startMuted = view.startMuted;

        const std::string targetPath = loadedPath.empty() ? kDefaultConfigPath : loadedPath;
        std::string saveErr;
        if (saveConfig(targetPath, localCfg, saveErr)) {
            PSC_LOG_INFO("UI-MAIN", "Saved Discord session token to " + targetPath);
            view.bannerError.clear();
            view.loginPassword.clear();
            view.loginMfaTicket.clear();
            view.loginStatusText.clear();
            view.loginStatusIsError = false;
            view.showQrLoginOverlay = false;
            remoteAuth.stop();
            if (view.daemonConnected) {
                ipcClient.sendCommand(ipc::makeCmdReloadConfig());
            } else {
                pendingConfigReload = true;
            }
        } else {
            view.loginStatusText = saveErr;
            view.loginStatusIsError = true;
        }
    };

    auto openQrLogin = [&]() {
        view.showSettingsOverlay = false;
        view.showLogOverlay = false;
        view.showStreamOverlay = false;
        view.showQrLoginOverlay = true;
        view.loginStatusIsError = false;
        remoteAuth.start(localCfg);
    };

    if (!hasValidConfig) {
        openQrLogin();
    }

    const bool daemonInstalled = sys.isDaemonInstalled("PSCD00002");
    if (!daemonInstalled) {
        triedDaemonLaunch = true;
    }

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
            }
        }

        const uint64_t nowMs = SDL_GetTicks64();
        ipcClient.update(nowMs);
        if (daemonInstalled && !ipcClient.isConnected() && !triedDaemonLaunch && (nowMs - uiStartMs) >= 500) {
            triedDaemonLaunch = true;
            sys.tryLaunchDaemon("PSCD00002");
        }
        const uint64_t fallbackDelayMs = daemonInstalled ? 5000u : 200u;
        if (!ipcClient.isConnected() && !embeddedDaemon.isRunning() && (nowMs - uiStartMs) >= fallbackDelayMs) {
            PSC_LOG_INFO("UI-MAIN", "Starting embedded DaemonRuntime (no external PSCD00002 connected)");
            embeddedDaemon.start(sys.userId(), true, true);
        }
        view.daemonConnected = ipcClient.isConnected();
        view.daemonIsExternal = view.daemonConnected && !embeddedDaemon.isRunning();

        if (view.daemonConnected && !wasConnected) {
            if (pendingConfigReload) {
                ipcClient.sendCommand(ipc::makeCmdReloadConfig());
                pendingConfigReload = false;
            }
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
                if (view.snapshot.voiceStatus == VoiceStatus::Connected && view.autoOpenStage) {
                    view.voiceStageMode = true;
                }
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
                if (view.selectedGuildIdx > static_cast<int>(view.snapshot.guilds.size())) {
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
                const VoiceStatus prevVs = view.snapshot.voiceStatus;
                view.snapshot.voiceStatus = static_cast<VoiceStatus>(ipcEv.value("status", 0));
                view.snapshot.voiceGuildId = ipcEv.value("guild_id", "");
                view.snapshot.voiceChannelId = ipcEv.value("channel_id", "");
                view.snapshot.voiceChannelName = ipcEv.value("channel_name", "");
                view.snapshot.micMuted = ipcEv.value("mic_muted", false);
                view.snapshot.daveActive = ipcEv.value("dave_active", false);
                if (prevVs != VoiceStatus::Connected && view.snapshot.voiceStatus == VoiceStatus::Connected) {
                    if (view.autoOpenStage) {
                        view.voiceStageMode = true;
                    }
                    view.selectedParticipantIdx = 0;
                } else if (view.snapshot.voiceStatus == VoiceStatus::Disconnected) {
                    view.voiceStageMode = false;
                    view.spotlightMode = false;
                }
            } else if (evName == "voice_speaking") {
                view.snapshot.micRms = ipcEv.value("mic_rms", 0.0f);
                view.snapshot.rxRms = ipcEv.value("rx_rms", 0.0f);
                view.snapshot.speakers.clear();
                if (ipcEv.contains("speakers") && ipcEv["speakers"].is_array()) {
                    for (const auto& item : ipcEv["speakers"]) {
                        view.snapshot.speakers.push_back(voiceSpeakerFromJson(item));
                    }
                }
                if (view.selectedParticipantIdx >= static_cast<int>(view.snapshot.speakers.size())) {
                    view.selectedParticipantIdx = std::max(0, static_cast<int>(view.snapshot.speakers.size()) - 1);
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
                    view.spotlightMode = false;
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

        if (!view.snapshot.selfUser.id.empty() && !view.snapshot.selfUser.avatar.empty()) {
            avatarCache.request(view.snapshot.selfUser.id, view.snapshot.selfUser.avatar);
        }
        for (const auto& sp : view.snapshot.speakers) {
            if (!sp.userId.empty() && !sp.avatar.empty()) {
                avatarCache.request(sp.userId, sp.avatar);
            }
        }
        avatarCache.pumpUploads(ui.renderer());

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

        if (view.showQrLoginOverlay) {
            view.qrAuth = remoteAuth.snapshot();
            if (view.qrAuth.status == RemoteAuthStatus::Success) {
                const AccountType newAcct = remoteAuth.consumeAccountType();
                const std::string newUa = remoteAuth.consumeUserAgent();
                const std::string newTok = remoteAuth.consumeToken();
                remoteAuth.stop();
                applyNewLoginToken(newTok, newAcct, newUa);
            }
        }

        // Procesar teclado virtual PS4 si está abierto
        if (ime.isRunning()) {
            std::string composed;
            const ImeState imeSt = ime.poll(composed);
            if (imeSt == ImeState::Confirmed) {
                if (imeTarget == ImeTarget::ChatMessage) {
                    if (!composed.empty() && !view.snapshot.activeChannelId.empty()) {
                        ipcClient.sendCommand(ipc::makeCmdSendMessage(view.snapshot.activeChannelId, composed));
                    }
                } else if (imeTarget == ImeTarget::LoginEmail) {
                    view.loginEmail = composed;
                    view.loginMfaTicket.clear();
                    view.loginStatusText.clear();
                    view.loginStatusIsError = false;
                } else if (imeTarget == ImeTarget::LoginPassword) {
                    view.loginPassword = composed;
                    view.loginMfaTicket.clear();
                    view.loginStatusText.clear();
                    view.loginStatusIsError = false;
                } else if (imeTarget == ImeTarget::LoginMfaCode && !composed.empty() && !view.loginMfaTicket.empty()) {
                    view.loginBusy = true;
                    ui.render(view, &avatarCache);
                    const auto res = submitMfaTotpCode(localCfg, view.loginMfaTicket, composed);
                    view.loginBusy = false;
                    if (res.outcome == DirectLoginOutcome::Success) {
                        applyNewLoginToken(res.token, AccountType::User, "");
                    } else {
                        view.loginStatusText = res.error;
                        view.loginStatusIsError = true;
                    }
                }
                imeTarget = ImeTarget::None;
            } else if (imeSt == ImeState::Canceled || imeSt == ImeState::Error) {
                imeTarget = ImeTarget::None;
            }
        } else {
            pad.update();

            const bool inVoiceStage =
                view.voiceStageMode && (view.snapshot.voiceStatus != VoiceStatus::Disconnected);

            if (pad.justPressed(PadButton::Options) && !view.spotlightMode && !view.showQrLoginOverlay) {
                view.showSettingsOverlay = false;
                view.showLogOverlay = !view.showLogOverlay;
                if (view.showLogOverlay && view.daemonConnected) {
                    ipcClient.sendCommand(ipc::makeCmdGetLogs());
                }
            }
            if (pad.justPressed(PadButton::L3) && !view.spotlightMode && !view.showQrLoginOverlay) {
                view.showLogOverlay = false;
                view.showStreamOverlay = false;
                view.showSettingsOverlay = !view.showSettingsOverlay;
                view.settingsNotice.clear();
            }
            if (pad.justPressed(PadButton::R3) && !view.spotlightMode) {
                if (view.showQrLoginOverlay) {
                    remoteAuth.stop();
                    view.showQrLoginOverlay = false;
                } else {
                    openQrLogin();
                }
            }

            if (view.showQrLoginOverlay) {
                if (pad.justPressed(PadButton::Circle)) {
                    remoteAuth.stop();
                    view.loginPassword.clear();
                    view.loginMfaTicket.clear();
                    view.showQrLoginOverlay = false;
                } else if (pad.justPressed(PadButton::R1)) {
                    remoteAuth.start(localCfg);
                } else if (pad.justPressed(PadButton::Square)) {
                    imeTarget = ImeTarget::LoginEmail;
                    ime.open(sys.userId(),
                             view.uiSpanish ? "Discord - Correo o Telefono" : "Discord - Email or Phone",
                             "user@example.com",
                             view.loginEmail, 160);
                } else if (pad.justPressed(PadButton::Triangle)) {
                    imeTarget = ImeTarget::LoginPassword;
                    ime.open(sys.userId(),
                             view.uiSpanish ? "Discord - Contrasena" : "Discord - Password",
                             view.uiSpanish ? "Tu contrasena..." : "Your password...",
                             "", 160);
                } else if (pad.justPressed(PadButton::Cross)) {
                    if (!view.loginMfaTicket.empty()) {
                        imeTarget = ImeTarget::LoginMfaCode;
                        ime.open(sys.userId(),
                                 view.uiSpanish ? "Codigo 2FA de Discord (6 digitos)" : "Discord 2FA Code (6 digits)",
                                 "123456", "", 16);
                    } else if (!view.loginEmail.empty() && !view.loginPassword.empty()) {
                        view.loginBusy = true;
                        view.loginStatusText = view.uiSpanish
                            ? "Conectando con Discord..." : "Signing in to Discord...";
                        view.loginStatusIsError = false;
                        ui.render(view, &avatarCache);

                        const auto res = loginWithEmailPassword(localCfg, view.loginEmail, view.loginPassword);
                        view.loginBusy = false;
                        if (res.outcome == DirectLoginOutcome::Success) {
                            applyNewLoginToken(res.token, AccountType::User, "");
                        } else if (res.outcome == DirectLoginOutcome::NeedsMfa) {
                            view.loginMfaTicket = res.mfaTicket;
                            view.loginStatusText = view.uiSpanish
                                ? "Cuenta con 2FA! Ingresa tu codigo de 6 digitos..."
                                : "2FA enabled! Enter your 6-digit authenticator code...";
                            view.loginStatusIsError = false;
                            imeTarget = ImeTarget::LoginMfaCode;
                            ime.open(sys.userId(),
                                     view.uiSpanish ? "Codigo 2FA de Discord (6 digitos)" : "Discord 2FA Code (6 digits)",
                                     "123456", "", 16);
                        } else {
                            view.loginStatusText = res.error;
                            view.loginStatusIsError = true;
                        }
                    } else {
                        view.loginStatusText = view.uiSpanish
                            ? "Primero escribe Correo [Cuadrado] y Contrasena [Triangulo], o escanea el QR Wi-Fi."
                            : "Enter Email [Square] and Password [Triangle] first, or scan the Wi-Fi QR on the right.";
                        view.loginStatusIsError = true;
                    }
                }
            } else if (view.showSettingsOverlay) {
                if (pad.justPressed(PadButton::Circle)) {
                    view.showSettingsOverlay = false;
                } else if (pad.justPressed(PadButton::Up)) {
                    view.selectedSettingIdx = (view.selectedSettingIdx + 6) % 7;
                } else if (pad.justPressed(PadButton::Down)) {
                    view.selectedSettingIdx = (view.selectedSettingIdx + 1) % 7;
                } else if (pad.justPressed(PadButton::Left) || pad.justPressed(PadButton::Right) ||
                           pad.justPressed(PadButton::Cross)) {
                    const int dir = pad.justPressed(PadButton::Left) ? -1 : 1;
                    if (view.selectedSettingIdx == 0) {
                        view.uiSpanish = !view.uiSpanish;
                        localCfg.uiLanguage = view.uiSpanish ? "es" : "en";
                    } else if (view.selectedSettingIdx == 1) {
                        view.autoOpenStage = !view.autoOpenStage;
                        localCfg.autoOpenStage = view.autoOpenStage;
                    } else if (view.selectedSettingIdx == 2) {
                        constexpr AudioOutPortPreference kPorts[4] = {
                            AudioOutPortPreference::Voice,
                            AudioOutPortPreference::Main,
                            AudioOutPortPreference::Bgm,
                            AudioOutPortPreference::Personal
                        };
                        int cur = 0;
                        for (int pi = 0; pi < 4; ++pi) {
                            if (kPorts[pi] == view.audioOutputPort) { cur = pi; break; }
                        }
                        view.audioOutputPort = kPorts[(cur + dir + 4) % 4];
                        localCfg.audio.outputPort = view.audioOutputPort;
                    } else if (view.selectedSettingIdx == 3) {
                        view.startMuted = !view.startMuted;
                        localCfg.audio.startMuted = view.startMuted;
                    } else if (view.selectedSettingIdx == 4 && pad.justPressed(PadButton::Cross)) {
                        openQrLogin();
                    } else if (view.selectedSettingIdx == 5 && pad.justPressed(PadButton::Cross)) {
                        std::string instMsg;
                        installBundledDaemonViaGoldHenFtp(instMsg, view.uiSpanish);
                        view.settingsNotice = instMsg;
                    } else if (view.selectedSettingIdx == 6 && pad.justPressed(PadButton::Cross)) {
                        AppConfig diskCfg;
                        std::string diskPath, diskErr;
                        if (loadConfigWithFallback(diskCfg, diskPath, diskErr)) {
                            localCfg = diskCfg;
                            loadedPath = diskPath;
                        }
                        localCfg.uiLanguage = view.uiSpanish ? "es" : "en";
                        localCfg.autoOpenStage = view.autoOpenStage;
                        localCfg.audio.outputPort = view.audioOutputPort;
                        localCfg.audio.startMuted = view.startMuted;

                        const std::string targetPath = loadedPath.empty() ? kDefaultConfigPath : loadedPath;
                        std::string saveErr;
                        if (saveConfig(targetPath, localCfg, saveErr)) {
                            view.settingsNotice = view.uiSpanish
                                ? "Ajustes guardados y aplicados."
                                : "Settings saved and applied.";
                            if (view.daemonConnected) {
                                ipcClient.sendCommand(ipc::makeCmdReloadConfig());
                            }
                        } else {
                            view.settingsNotice = saveErr;
                        }
                    }
                }
            } else if (view.spotlightMode) {
                if (pad.justPressed(PadButton::Circle)) {
                    view.spotlightMode = false;
                } else if (pad.justPressed(PadButton::Square) && view.daemonConnected) {
                    ipcClient.sendCommand(ipc::makeCmdSetMute(!view.snapshot.micMuted));
                } else if (pad.justPressed(PadButton::Triangle) && view.daemonConnected) {
                    ipcClient.sendCommand(ipc::makeCmdStopStream());
                    view.spotlightMode = false;
                    view.watchingStreamRequested = false;
                    view.watchingVideo = false;
                }
            } else if (view.showLogOverlay) {
                if (pad.justPressed(PadButton::Circle)) {
                    view.showLogOverlay = false;
                }
            } else if (view.showStreamOverlay) {
                if (pad.justPressed(PadButton::Circle) || pad.justPressed(PadButton::Square) ||
                    (inVoiceStage && pad.justPressed(PadButton::R2))) {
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
                        view.spotlightMode = true;
                    }
                }
            } else if (inVoiceStage) {
                const int peerCount = static_cast<int>(view.snapshot.speakers.size());
                if (peerCount > 0) {
                    if (pad.justPressed(PadButton::Left) && view.selectedParticipantIdx > 0) {
                        --view.selectedParticipantIdx;
                    } else if (pad.justPressed(PadButton::Right) && view.selectedParticipantIdx + 1 < peerCount) {
                        ++view.selectedParticipantIdx;
                    } else if (pad.justPressed(PadButton::Up) && view.selectedParticipantIdx - 3 >= 0) {
                        view.selectedParticipantIdx -= 3;
                    } else if (pad.justPressed(PadButton::Down) && view.selectedParticipantIdx + 3 < peerCount) {
                        view.selectedParticipantIdx += 3;
                    }

                    const int selIdx = std::max(0, std::min(view.selectedParticipantIdx, peerCount - 1));
                    auto& selPeer = view.snapshot.speakers[static_cast<size_t>(selIdx)];
                    const bool isSelf = (!view.snapshot.selfUser.id.empty() &&
                                         selPeer.userId == view.snapshot.selfUser.id);

                    if (view.daemonConnected && !isSelf) {
                        if (pad.justPressed(PadButton::L1)) {
                            const int nextVol = std::max(0, selPeer.localVolume - 10);
                            selPeer.localVolume = nextVol;
                            ipcClient.sendCommand(ipc::makeCmdSetUserVolume(selPeer.userId, nextVol));
                        } else if (pad.justPressed(PadButton::R1)) {
                            const int nextVol = std::min(200, selPeer.localVolume + 10);
                            selPeer.localVolume = nextVol;
                            ipcClient.sendCommand(ipc::makeCmdSetUserVolume(selPeer.userId, nextVol));
                        }
                    }

                    if (pad.justPressed(PadButton::Triangle) && view.daemonConnected) {
                        if (isSelf) {
                            ipcClient.sendCommand(ipc::makeCmdSetMute(!view.snapshot.micMuted));
                        } else {
                            const bool nextMute = !selPeer.localMuted;
                            selPeer.localMuted = nextMute;
                            ipcClient.sendCommand(ipc::makeCmdSetUserLocalMute(selPeer.userId, nextMute));
                        }
                    }

                    if (pad.justPressed(PadButton::Cross) && view.daemonConnected) {
                        std::string foundKey;
                        std::string foundLabel = selPeer.displayName;
                        for (const auto& st : view.snapshot.availableStreams) {
                            if (st.userId == selPeer.userId) {
                                foundKey = st.streamKey;
                                if (!st.username.empty()) {
                                    foundLabel = st.username;
                                }
                                break;
                            }
                        }
                        if (!foundKey.empty()) {
                            if (view.snapshot.activeStreamKey != foundKey ||
                                view.snapshot.streamStatus != StreamStatus::Watching) {
                                view.snapshot.activeStreamLabel = foundLabel;
                                ipcClient.sendCommand(ipc::makeCmdWatchStream(foundKey));
                                view.watchingStreamRequested = true;
                                view.watchingVideo = false;
                            }
                            view.spotlightMode = true;
                        } else if (view.watchingVideo || view.snapshot.streamStatus == StreamStatus::Watching) {
                            view.spotlightMode = true;
                        }
                    }
                }

                if (pad.justPressed(PadButton::Square) && view.daemonConnected) {
                    ipcClient.sendCommand(ipc::makeCmdSetMute(!view.snapshot.micMuted));
                }
                if (pad.justPressed(PadButton::L2)) {
                    view.voiceStageMode = false;
                }
                if (pad.justPressed(PadButton::R2) && view.daemonConnected) {
                    if (view.snapshot.streamStatus == StreamStatus::Broadcasting) {
                        ipcClient.sendCommand(ipc::makeCmdStopStream());
                    } else if (view.snapshot.voiceStatus == VoiceStatus::Connected) {
                        ipcClient.sendCommand(ipc::makeCmdStartGoLive());
                    } else {
                        view.bannerError = view.uiSpanish
                            ? "Conecta a un canal de voz antes de usar Go Live"
                            : "Join a voice channel before using Go Live";
                    }
                }
                if (pad.justPressed(PadButton::Circle) && view.daemonConnected) {
                    ipcClient.sendCommand(ipc::makeCmdLeaveVoice());
                    view.voiceStageMode = false;
                    view.spotlightMode = false;
                }
            } else {
                if (pad.justPressed(PadButton::Triangle) && view.daemonConnected) {
                    ipcClient.sendCommand(ipc::makeCmdSetMute(!view.snapshot.micMuted));
                }
                if (pad.justPressed(PadButton::Square)) {
                    view.showStreamOverlay = !view.showStreamOverlay;
                    view.selectedStreamIdx = 0;
                }
                if (pad.justPressed(PadButton::L2) && view.snapshot.voiceStatus != VoiceStatus::Disconnected) {
                    view.voiceStageMode = true;
                }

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
                        view.bannerError = view.uiSpanish
                            ? "Conecta a un canal de voz antes de usar Go Live"
                            : "Join a voice channel before using Go Live";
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
                    } else if (view.activePane == UiPane::Channels && !view.snapshot.channels.empty()) {
                        if (view.selectedChannelIdx > 0) {
                            --view.selectedChannelIdx;
                        } else {
                            // Wrap to bottom so Voice Channels are 1 press away even in 100+ channel servers!
                            view.selectedChannelIdx = static_cast<int>(view.snapshot.channels.size()) - 1;
                        }
                    } else if (view.activePane == UiPane::Messages &&
                               view.messageScrollOffset + 1 < static_cast<int>(view.snapshot.messages.size())) {
                        ++view.messageScrollOffset;
                    }
                }

                if (pad.justPressed(PadButton::Down)) {
                    // Rail index 0 = DMs (@me); 1..N = snapshot.guilds[0..N-1]
                    if (view.activePane == UiPane::Guilds &&
                        view.selectedGuildIdx < static_cast<int>(view.snapshot.guilds.size())) {
                        ++view.selectedGuildIdx;
                    } else if (view.activePane == UiPane::Channels && !view.snapshot.channels.empty()) {
                        if (view.selectedChannelIdx + 1 < static_cast<int>(view.snapshot.channels.size())) {
                            ++view.selectedChannelIdx;
                        } else {
                            view.selectedChannelIdx = 0;
                        }
                    } else if (view.activePane == UiPane::Messages && view.messageScrollOffset > 0) {
                        --view.messageScrollOffset;
                    }
                }

                if (pad.justPressed(PadButton::Cross) && view.daemonConnected) {
                    if (view.activePane == UiPane::Guilds) {
                        view.bannerError.clear();
                        if (view.selectedGuildIdx == 0) {
                            ipcClient.sendCommand(ipc::makeCmdSelectGuild("@me"));
                            view.activePane = UiPane::Channels;
                        } else if (view.selectedGuildIdx > 0 &&
                                   view.selectedGuildIdx <= static_cast<int>(view.snapshot.guilds.size())) {
                            const auto& g = view.snapshot.guilds[static_cast<size_t>(view.selectedGuildIdx - 1)];
                            ipcClient.sendCommand(ipc::makeCmdSelectGuild(g.id));
                            view.activePane = UiPane::Channels;
                        }
                    } else if (view.activePane == UiPane::Channels &&
                               view.selectedChannelIdx >= 0 &&
                               view.selectedChannelIdx < static_cast<int>(view.snapshot.channels.size())) {
                        view.bannerError.clear();
                        const auto& ch = view.snapshot.channels[static_cast<size_t>(view.selectedChannelIdx)];
                        if (ch.isVoiceLike()) {
                            ipcClient.sendCommand(ipc::makeCmdJoinVoice(view.snapshot.activeGuildId, ch.id));
                        } else {
                            ipcClient.sendCommand(ipc::makeCmdSelectChannel(view.snapshot.activeGuildId, ch.id));
                            view.activePane = UiPane::Messages;
                        }
                    } else if (view.activePane == UiPane::Messages && !view.snapshot.activeChannelId.empty()) {
                        imeTarget = ImeTarget::ChatMessage;
                        ime.open(sys.userId(),
                                 view.uiSpanish ? "PSCordia - Enviar mensaje" : "PSCordia - Send Message",
                                 view.uiSpanish ? "Escribe tu mensaje..." : "Type your message...",
                                 "", 500);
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

        ui.render(view, &avatarCache);
        SDL_Delay(16);
    }

    // Al cerrar la UI, solo desconectamos el socket local; si hay daemon externo, la llamada sigue activa.
    remoteAuth.stop();
    avatarCache.shutdown();
    videoClient.setActive(false);
    ipcClient.disconnect();
    embeddedDaemon.stop();
    ui.shutdown();
    pad.shutdown();
    sys.exitApp();
}
