#include "pscordia/ui/app_ui.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace pscordia {

namespace {

// Modern dark console palette (midnight navy + Discord blurple accents)
constexpr SDL_Color kColHeader      { 14, 16, 23, 255 };
constexpr SDL_Color kColRail        { 19, 22, 31, 255 };
constexpr SDL_Color kColSidebar     { 25, 29, 41, 255 };
constexpr SDL_Color kColChat        { 30, 35, 48, 255 };
constexpr SDL_Color kColCard        { 22, 26, 37, 255 };
constexpr SDL_Color kColCardHover   { 34, 40, 56, 255 };
constexpr SDL_Color kColStageBg     { 12, 14, 20, 255 };
constexpr SDL_Color kColStageCard   { 23, 27, 38, 255 };
constexpr SDL_Color kColBlurple     { 88, 101, 242, 255 };
constexpr SDL_Color kColBlurpleSoft { 42, 49, 98, 255 };
constexpr SDL_Color kColGreen       { 35, 165, 90, 255 };
constexpr SDL_Color kColGreenSoft   { 22, 56, 38, 255 };
constexpr SDL_Color kColRed         { 242, 63, 67, 255 };
constexpr SDL_Color kColRedSoft     { 78, 26, 32, 255 };
constexpr SDL_Color kColYellow      { 240, 178, 50, 255 };
constexpr SDL_Color kColYellowSoft  { 66, 52, 22, 255 };
constexpr SDL_Color kColText        { 243, 246, 252, 255 };
constexpr SDL_Color kColMuted       { 152, 163, 184, 255 };
constexpr SDL_Color kColSubtle      { 104, 114, 136, 255 };
constexpr SDL_Color kColBorder      { 46, 53, 72, 255 };
constexpr SDL_Color kColAccentText  { 165, 178, 255, 255 };

inline const char* tr(bool es, const char* enText, const char* esText) {
    return es ? esText : enText;
}

const char* localizedConnStatus(ConnectionStatus st, bool es) {
    switch (st) {
        case ConnectionStatus::Disconnected: return tr(es, "Offline", "Desconectado");
        case ConnectionStatus::Connecting:   return tr(es, "Connecting...", "Conectando...");
        case ConnectionStatus::Connected:    return tr(es, "Online", "Conectado");
        case ConnectionStatus::Reconnecting: return tr(es, "Reconnecting...", "Reconectando...");
        case ConnectionStatus::Error:        return tr(es, "Auth/Net Error", "Error");
    }
    return tr(es, "Offline", "Desconectado");
}

const char* localizedVoiceStatus(VoiceStatus st, bool es) {
    switch (st) {
        case VoiceStatus::Disconnected: return tr(es, "Voice Idle", "Voz inactiva");
        case VoiceStatus::Connecting:   return tr(es, "Joining Voice...", "Conectando voz...");
        case VoiceStatus::Handshaking:  return tr(es, "DAVE / UDP...", "Negociando DAVE...");
        case VoiceStatus::Connected:    return tr(es, "Voice Connected", "En llamada");
        case VoiceStatus::Error:        return tr(es, "Voice Error", "Error de voz");
    }
    return tr(es, "Voice Idle", "Voz inactiva");
}

const char* localizedStreamStatus(StreamStatus st, bool es) {
    switch (st) {
        case StreamStatus::Idle:         return tr(es, "Stream Idle", "Stream inactivo");
        case StreamStatus::Connecting:   return tr(es, "Connecting stream...", "Conectando stream...");
        case StreamStatus::Watching:     return tr(es, "Watching stream", "Viendo stream");
        case StreamStatus::Broadcasting: return tr(es, "Go Live Active", "Go Live activo");
        case StreamStatus::Error:        return tr(es, "Stream Error", "Error de stream");
    }
    return tr(es, "Stream Idle", "Stream inactivo");
}

const char* portDisplayLabel(AudioOutPortPreference p) {
    switch (p) {
        case AudioOutPortPreference::Voice:    return "VOICE (Headset / Chat)";
        case AudioOutPortPreference::Main:     return "MAIN (TV / HDMI + All)";
        case AudioOutPortPreference::Bgm:      return "BGM (Background Audio)";
        case AudioOutPortPreference::Personal: return "PERSONAL (User Output)";
    }
    return "VOICE";
}

SDL_Color avatarColorForId(const std::string& uid) {
    static constexpr SDL_Color kPalette[6] {
        { 88, 101, 242, 255 },
        { 35, 165, 90, 255 },
        { 235, 69, 158, 255 },
        { 230, 126, 34, 255 },
        { 26, 188, 156, 255 },
        { 240, 178, 50, 255 }
    };
    size_t h = 0;
    for (unsigned char c : uid) {
        h = h * 33u + c;
    }
    return kPalette[h % 6];
}

std::string extractStreamUserId(const std::string& streamKey) {
    const size_t pos = streamKey.rfind(':');
    return (pos != std::string::npos && pos + 1 < streamKey.size())
        ? streamKey.substr(pos + 1)
        : std::string{};
}

}  // namespace

AppUi::~AppUi() {
    shutdown();
}

bool AppUi::init(const std::string& fontPath, const std::string& logoBmpPath) {
    PSC_LOG_INFO("UI", "Calling SDL_Init(SDL_INIT_VIDEO)...");
    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        PSC_LOG_ERROR("UI", std::string("SDL_Init failed: ") + SDL_GetError());
        return false;
    }

    PSC_LOG_INFO("UI", "Calling TTF_Init()...");
    if (TTF_Init() < 0) {
        PSC_LOG_ERROR("UI", std::string("TTF_Init failed: ") + TTF_GetError());
        return false;
    }

    PSC_LOG_INFO("UI", "Creating 1920x1080 SDL_Window...");
    window_ = SDL_CreateWindow("PSCordia", 0, 0, kWidth, kHeight, 0);
    if (!window_) {
        PSC_LOG_ERROR("UI", std::string("SDL_CreateWindow failed: ") + SDL_GetError());
        return false;
    }

    PSC_LOG_INFO("UI", "Creating SDL_Renderer...");
    renderer_ = SDL_CreateRenderer(window_, 0, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer_) {
        PSC_LOG_WARN("UI", std::string("Primary SDL_CreateRenderer failed: ") + SDL_GetError());
        renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_ACCELERATED);
    }
    if (!renderer_) {
        PSC_LOG_WARN("UI", std::string("Fallback accelerated renderer failed: ") + SDL_GetError());
        renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!renderer_) {
        PSC_LOG_ERROR("UI", std::string("SDL_CreateRenderer failed: ") + SDL_GetError());
        return false;
    }

    fontSmall_ = TTF_OpenFont(fontPath.c_str(), 16);
    fontRegular_ = TTF_OpenFont(fontPath.c_str(), 20);
    fontTitle_ = TTF_OpenFont(fontPath.c_str(), 26);
    if (!fontRegular_) {
        PSC_LOG_WARN("UI", "Failed to load font: " + fontPath);
    }

    SDL_Surface* bmp = SDL_LoadBMP(logoBmpPath.c_str());
    if (bmp) {
        logoTex_ = SDL_CreateTextureFromSurface(renderer_, bmp);
        SDL_FreeSurface(bmp);
    } else {
        PSC_LOG_WARN("UI", "Could not load logo.bmp: " + logoBmpPath);
    }

    PSC_LOG_INFO("UI", "SDL2 1080p UI ready");
    return true;
}

void AppUi::shutdown() {
    if (videoTex_) {
        SDL_DestroyTexture(videoTex_);
        videoTex_ = nullptr;
        videoTexW_ = 0;
        videoTexH_ = 0;
    }
    if (logoTex_) {
        SDL_DestroyTexture(logoTex_);
        logoTex_ = nullptr;
    }
    if (fontSmall_) {
        TTF_CloseFont(fontSmall_);
        fontSmall_ = nullptr;
    }
    if (fontRegular_) {
        TTF_CloseFont(fontRegular_);
        fontRegular_ = nullptr;
    }
    if (fontTitle_) {
        TTF_CloseFont(fontTitle_);
        fontTitle_ = nullptr;
    }
    if (renderer_) {
        SDL_DestroyRenderer(renderer_);
        renderer_ = nullptr;
    }
    if (window_) {
        SDL_DestroyWindow(window_);
        window_ = nullptr;
    }
    TTF_Quit();
    SDL_Quit();
}

void AppUi::drawRect(int x, int y, int w, int h, SDL_Color color) {
    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    SDL_Rect r { x, y, w, h };
    SDL_RenderFillRect(renderer_, &r);
}

void AppUi::drawOutline(int x, int y, int w, int h, SDL_Color color) {
    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    SDL_Rect r { x, y, w, h };
    SDL_RenderDrawRect(renderer_, &r);
}

void AppUi::drawThickOutline(int x, int y, int w, int h, int thickness, SDL_Color color) {
    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    for (int i = 0; i < thickness; ++i) {
        SDL_Rect r { x + i, y + i, std::max(1, w - 2 * i), std::max(1, h - 2 * i) };
        SDL_RenderDrawRect(renderer_, &r);
    }
}

void AppUi::drawFilledCircle(int cx, int cy, int radius, SDL_Color color) {
    if (!renderer_ || radius <= 0) {
        return;
    }
    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    for (int dy = -radius; dy <= radius; ++dy) {
        const int span = static_cast<int>(std::sqrt(static_cast<double>(radius * radius - dy * dy)));
        SDL_RenderDrawLine(renderer_, cx - span, cy + dy, cx + span, cy + dy);
    }
}

void AppUi::drawBadge(int x, int y, int w, int h, SDL_Color bg, SDL_Color border,
                      const std::string& label, SDL_Color fg) {
    drawRect(x, y, w, h, bg);
    drawOutline(x, y, w, h, border);
    drawText(label, x + 12, y + (h - 20) / 2, fg, fontSmall_, std::max(1, w - 20));
}

void AppUi::drawText(const std::string& text, int x, int y, SDL_Color color, TTF_Font* font, int maxW) {
    if (!font || text.empty() || !renderer_) {
        return;
    }
    SDL_Surface* surf = (maxW > 0)
        ? TTF_RenderUTF8_Blended_Wrapped(font, text.c_str(), color, static_cast<Uint32>(maxW))
        : TTF_RenderUTF8_Blended(font, text.c_str(), color);
    if (!surf) {
        return;
    }
    SDL_Texture* tex = SDL_CreateTextureFromSurface(renderer_, surf);
    if (tex) {
        SDL_Rect dst { x, y, surf->w, surf->h };
        SDL_RenderCopy(renderer_, tex, nullptr, &dst);
        SDL_DestroyTexture(tex);
    }
    SDL_FreeSurface(surf);
}

void AppUi::updateVideoFrame(const Yuv420Frame& frame) {
    if (!renderer_ || frame.width == 0 || frame.height == 0) {
        return;
    }
    const int w = static_cast<int>(frame.width);
    const int h = static_cast<int>(frame.height);
    if (!videoTex_ || videoTexW_ != w || videoTexH_ != h) {
        if (videoTex_) {
            SDL_DestroyTexture(videoTex_);
            videoTex_ = nullptr;
        }
        videoTex_ = SDL_CreateTexture(
            renderer_,
            SDL_PIXELFORMAT_IYUV,
            SDL_TEXTUREACCESS_STREAMING,
            w,
            h);
        videoTexW_ = w;
        videoTexH_ = h;
    }
    if (videoTex_) {
        SDL_UpdateYUVTexture(
            videoTex_,
            nullptr,
            frame.y.data(), w,
            frame.u.data(), w / 2,
            frame.v.data(), w / 2);
    }
}

void AppUi::renderSpotlight(const UiViewState& state) {
    const auto& snap = state.snapshot;
    const bool es = state.uiSpanish;

    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);

    if (state.watchingVideo && videoTex_ && videoTexW_ > 0 && videoTexH_ > 0) {
        const float scaleX = static_cast<float>(kWidth) / static_cast<float>(videoTexW_);
        const float scaleY = static_cast<float>(kHeight) / static_cast<float>(videoTexH_);
        const float scale = std::min(scaleX, scaleY);
        const int dstW = static_cast<int>(static_cast<float>(videoTexW_) * scale);
        const int dstH = static_cast<int>(static_cast<float>(videoTexH_) * scale);
        SDL_Rect dst { (kWidth - dstW) / 2, (kHeight - dstH) / 2, dstW, dstH };
        SDL_RenderCopy(renderer_, videoTex_, nullptr, &dst);
    } else {
        drawRect(440, 390, 1040, 250, kColCard);
        drawThickOutline(440, 390, 1040, 250, 2, kColBlurple);
        const std::string who = snap.activeStreamLabel.empty()
            ? std::string(tr(es, "Friend", "Amigo"))
            : snap.activeStreamLabel;
        drawText(std::string(tr(es, "Connecting to @", "Conectando al stream de @")) + who + "...",
                 480, 434, kColText, fontTitle_, 960);
        drawText(tr(es, "Waiting for first H.264/VP8 keyframe (DAVE E2EE)...",
                    "Esperando primer keyframe H.264/VP8 (DAVE E2EE)..."),
                 480, 490, kColMuted, fontRegular_, 960);
        if (!state.bannerError.empty()) {
            drawText(state.bannerError, 480, 534, kColRed, fontSmall_, 960);
        }
        drawText(tr(es, "[Circle] Back   |   [Triangle] Stop Stream",
                    "[Circulo] Volver   |   [Triangulo] Cerrar Stream"),
                 480, 586, kColYellow, fontSmall_, 960);
    }

    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    drawRect(0, 0, kWidth, 54, SDL_Color{12, 14, 20, 220});
    const std::string resTag = (state.watchingVideo && state.videoW > 0 && state.videoH > 0)
        ? (" (" + std::to_string(state.videoW) + "x" + std::to_string(state.videoH) + ")")
        : std::string(tr(es, " (connecting...)", " (conectando...)"));
    const std::string hud = "SPOTLIGHT: @" +
        (snap.activeStreamLabel.empty() ? std::string(tr(es, "Friend", "Amigo")) : snap.activeStreamLabel) +
        resTag + tr(es,
                    "   |   [Circle] Back   |   [Square] Mute Mic   |   [Triangle] Stop Stream",
                    "   |   [Circulo] Volver   |   [Cuadrado] Mute Mic   |   [Triangulo] Detener Stream");
    drawText(hud, 28, 15, kColText, fontRegular_);
    SDL_RenderPresent(renderer_);
}

void AppUi::renderVoiceStageGrid(const UiViewState& state, const AvatarCache* avatars) {
    const auto& snap = state.snapshot;
    const bool es = state.uiSpanish;

    SDL_SetRenderDrawColor(renderer_, kColStageBg.r, kColStageBg.g, kColStageBg.b, 255);
    SDL_RenderClear(renderer_);

    // 1. Clean Top Bar (0..70)
    drawRect(0, 0, kWidth, 70, kColHeader);
    drawRect(0, 69, kWidth, 1, kColBorder);
    drawFilledCircle(36, 35, 8, snap.voiceStatus == VoiceStatus::Connected ? kColGreen : kColYellow);

    const std::string chTitle =
        (snap.voiceChannelName.empty() ? std::string(tr(es, "Voice Channel", "Canal de Voz")) : snap.voiceChannelName) +
        " (" + std::to_string(snap.speakers.size()) + ")";
    drawText(chTitle, 58, 19, kColText, fontTitle_, 410);

    // Sleek status pills
    drawBadge(484, 19, 140, 32,
              state.daemonIsExternal ? kColGreenSoft : kColYellowSoft,
              state.daemonIsExternal ? kColGreen : kColYellow,
              state.daemonIsExternal ? tr(es, "Background", "2do Plano") : tr(es, "Embedded", "Embebido"),
              state.daemonIsExternal ? kColGreen : kColYellow);

    drawBadge(636, 19, 126, 32,
              snap.daveActive ? kColBlurpleSoft : kColCard,
              snap.daveActive ? kColBlurple : kColBorder,
              snap.daveActive ? "DAVE E2EE" : "DAVE: ...",
              snap.daveActive ? kColAccentText : kColMuted);

    // Live RX / TX meters
    drawText("RX", 802, 25, kColSubtle, fontSmall_);
    drawRect(834, 27, 176, 14, kColRail);
    drawOutline(834, 27, 176, 14, kColBorder);
    const int rxFill = static_cast<int>(std::min(1.0f, snap.rxRms * 10.0f) * 172.0f);
    if (rxFill > 0) {
        drawRect(836, 29, rxFill, 10, kColGreen);
    }

    drawText("TX", 1038, 25, kColSubtle, fontSmall_);
    drawRect(1070, 27, 176, 14, kColRail);
    drawOutline(1070, 27, 176, 14, kColBorder);
    const int txFill = (!snap.micMuted) ? static_cast<int>(std::min(1.0f, snap.micRms * 12.0f) * 172.0f) : 0;
    if (txFill > 0) {
        drawRect(1072, 29, txFill, 10, kColBlurple);
    }

    drawBadge(1278, 19, 134, 32,
              snap.micMuted ? kColRedSoft : kColGreenSoft,
              snap.micMuted ? kColRed : kColGreen,
              snap.micMuted ? tr(es, "MIC MUTED", "MIC MUTE") : tr(es, "MIC LIVE", "MIC ACTIVO"),
              snap.micMuted ? kColRed : kColGreen);

    drawText(tr(es, "[L2] Chat   [L3] Settings", "[L2] Chat   [L3] Ajustes"),
             1620, 24, kColMuted, fontSmall_);

    // 2. 3x2 Participant Grid (y = 88..976)
    constexpr int kGridTop = 88;
    constexpr int kMarginX = 36;
    constexpr int kGap = 20;
    constexpr int kCardW = 602;
    constexpr int kCardH = 428;

    const std::string activeStreamerUid = extractStreamUserId(snap.activeStreamKey);
    const int totalPeers = static_cast<int>(snap.speakers.size());
    const int selIdx = (totalPeers > 0) ? std::max(0, std::min(state.selectedParticipantIdx, totalPeers - 1)) : 0;
    const int pageStart = (selIdx / 6) * 6;

    if (totalPeers == 0) {
        drawRect(440, 410, 1040, 180, kColStageCard);
        drawThickOutline(440, 410, 1040, 180, 2, kColBorder);
        drawText(tr(es, "Connected to voice channel...", "Conectado al canal de voz..."),
                 480, 454, kColText, fontTitle_, 960);
        drawText(tr(es, "Waiting for participants (press [L2] anytime to view channels/chat).",
                    "Esperando participantes (pulsa [L2] en cualquier momento para ver canales/chat)."),
                 480, 512, kColMuted, fontRegular_, 960);
    } else {
        for (int slot = 0; slot < 6 && (pageStart + slot) < totalPeers; ++slot) {
            const int idx = pageStart + slot;
            const auto& sp = snap.speakers[static_cast<size_t>(idx)];
            const int col = slot % 3;
            const int row = slot / 3;
            const int cx = kMarginX + col * (kCardW + kGap);
            const int cy = kGridTop + row * (kCardH + kGap);

            const bool isSelf = (!snap.selfUser.id.empty() && sp.userId == snap.selfUser.id);
            const bool isSelected = (idx == selIdx);
            const bool isSpeaking = sp.speaking && !sp.selfMute && !sp.localMuted;

            bool hasLiveStream = sp.selfStream;
            if (!hasLiveStream) {
                for (const auto& avSt : snap.availableStreams) {
                    if (avSt.userId == sp.userId) {
                        hasLiveStream = true;
                        break;
                    }
                }
            }
            const bool renderVideoHere =
                state.watchingVideo && videoTex_ && videoTexW_ > 0 && videoTexH_ > 0 &&
                !activeStreamerUid.empty() && sp.userId == activeStreamerUid;

            drawRect(cx, cy, kCardW, kCardH, isSelected ? kColCardHover : kColStageCard);

            if (renderVideoHere) {
                const int boxX = cx + 10;
                const int boxY = cy + 10;
                const int boxW = kCardW - 20;
                const int boxH = kCardH - 70;
                const float sx = static_cast<float>(boxW) / static_cast<float>(videoTexW_);
                const float sy = static_cast<float>(boxH) / static_cast<float>(videoTexH_);
                const float s = std::min(sx, sy);
                const int dw = static_cast<int>(static_cast<float>(videoTexW_) * s);
                const int dh = static_cast<int>(static_cast<float>(videoTexH_) * s);
                SDL_Rect dst { boxX + (boxW - dw) / 2, boxY + (boxH - dh) / 2, dw, dh };
                SDL_RenderCopy(renderer_, videoTex_, nullptr, &dst);
            } else {
                const int avCx = cx + kCardW / 2;
                const int avCy = cy + (kCardH - 52) / 2;
                constexpr int kAvatarRadius = 78;

                if (isSpeaking) {
                    drawFilledCircle(avCx, avCy, kAvatarRadius + 8, kColGreen);
                } else if (isSelected) {
                    drawFilledCircle(avCx, avCy, kAvatarRadius + 5, kColBlurple);
                }

                SDL_Texture* avTex = avatars ? avatars->get(sp.userId) : nullptr;
                if (avTex) {
                    SDL_Rect avDst { avCx - kAvatarRadius, avCy - kAvatarRadius, kAvatarRadius * 2, kAvatarRadius * 2 };
                    SDL_RenderCopy(renderer_, avTex, nullptr, &avDst);
                } else {
                    drawFilledCircle(avCx, avCy, kAvatarRadius, avatarColorForId(sp.userId));
                    std::string initial = "?";
                    if (!sp.displayName.empty()) {
                        initial = std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(sp.displayName[0]))));
                    }
                    drawText(initial, avCx - 9, avCy - 16, kColText, fontTitle_);
                }
            }

            // Card Top Badges
            if (hasLiveStream) {
                drawRect(cx + 16, cy + 14, renderVideoHere ? 176 : 74, 28, kColRed);
                const std::string liveTxt = renderVideoHere
                    ? ("LIVE " + std::to_string(state.videoW) + "x" + std::to_string(state.videoH))
                    : std::string("LIVE");
                drawText(liveTxt, cx + 26, cy + 18, kColText, fontSmall_);
            }

            int badgeRight = cx + kCardW - 16;
            if (sp.selfMute || sp.localMuted) {
                badgeRight -= 82;
                drawBadge(badgeRight, cy + 14, 82, 28, kColRedSoft, kColRed, "MUTE", kColRed);
                badgeRight -= 10;
            }
            if (!isSelf && sp.localVolume != 100) {
                const std::string vTxt = std::to_string(sp.localVolume) + "%";
                badgeRight -= 74;
                drawBadge(badgeRight, cy + 14, 74, 28, kColYellowSoft, kColYellow, vTxt, kColYellow);
            }

            // Bottom Name & Volume Bar
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            drawRect(cx + 14, cy + kCardH - 58, kCardW - 28, 44, SDL_Color{12, 14, 20, 225});
            std::string cardName = sp.displayName.empty() ? sp.userId : sp.displayName;
            if (isSelf) {
                cardName += tr(es, " (You)", " (Tu)");
            }
            if (hasLiveStream && !renderVideoHere) {
                cardName += tr(es, "  [X Watch]", "  [X Ver]");
            }
            drawText(cardName.substr(0, 42), cx + 26, cy + kCardH - 52, kColText, fontSmall_, kCardW - 52);

            // Thin volume bar under name
            const int barX = cx + 26;
            const int barY = cy + kCardH - 22;
            const int barW = kCardW - 52;
            drawRect(barX, barY, barW, 4, kColRail);
            const int fillPct = isSelf ? (snap.micMuted ? 0 : 100) : (sp.localMuted ? 0 : sp.localVolume);
            const int fillW = (barW * std::max(0, std::min(200, fillPct))) / 200;
            if (fillW > 0) {
                drawRect(barX, barY, fillW, 4, isSpeaking ? kColGreen : kColBlurple);
            }

            // Card Border
            if (isSelected && isSpeaking) {
                drawThickOutline(cx, cy, kCardW, kCardH, 3, kColGreen);
                drawThickOutline(cx + 4, cy + 4, kCardW - 8, kCardH - 8, 2, kColBlurple);
            } else if (isSpeaking) {
                drawThickOutline(cx, cy, kCardW, kCardH, 3, kColGreen);
            } else if (isSelected) {
                drawThickOutline(cx, cy, kCardW, kCardH, 3, kColBlurple);
            } else {
                drawOutline(cx, cy, kCardW, kCardH, kColBorder);
            }
        }
    }

    // 3. Clean Footer Bar (984..1080)
    drawRect(0, 984, kWidth, 96, kColHeader);
    drawRect(0, 984, kWidth, 1, kColBorder);

    if (totalPeers > 0) {
        const auto& sel = snap.speakers[static_cast<size_t>(selIdx)];
        const bool isSelSelf = (!snap.selfUser.id.empty() && sel.userId == snap.selfUser.id);
        const std::string selLine = std::string(tr(es, "Selected: ", "Seleccionado: ")) +
            (sel.displayName.empty() ? sel.userId : sel.displayName) +
            (isSelSelf
                ? (snap.micMuted
                    ? tr(es, " (You)   |   Mic: MUTED [Tri/Sq]", " (Tu)   |   Mic: MUTEADO [Tri/Cuad]")
                    : tr(es, " (You)   |   Mic: LIVE [Tri/Sq]", " (Tu)   |   Mic: ACTIVO [Tri/Cuad]"))
                : (std::string("   |   Vol: ") + std::to_string(sel.localVolume) + "% [L1-/R1+]   |   [Tri] " +
                   (sel.localMuted ? tr(es, "Unmute", "Desmutear") : tr(es, "Local Mute", "Mute Usuario")) +
                   tr(es, "   |   [X] Spotlight", "   |   [X] Spotlight")));
        drawText(selLine, 36, 996, kColText, fontRegular_, kWidth - 72);
    }
    const std::string pageInfo = (totalPeers > 6)
        ? (std::string(tr(es, "Page ", "Pag ")) + std::to_string((selIdx / 6) + 1) + "/" +
           std::to_string(((totalPeers - 1) / 6) + 1) + "   |   ")
        : std::string{};
    drawText(pageInfo + tr(es,
                           "[D-Pad] Select   [Sq] Mic Mute   [L2] Chat   [R2] Streams   [L3] Settings   [Circle] Leave   [OPT] Logs",
                           "[D-Pad] Mover   [Cuad] Mic   [L2] Chat   [R2] Streams   [L3] Ajustes   [Circ] Salir   [OPT] Logs"),
             36, 1036, kColSubtle, fontSmall_, kWidth - 72);

    if (!state.bannerError.empty()) {
        drawRect(36, 80, kWidth - 72, 42, kColRedSoft);
        drawOutline(36, 80, kWidth - 72, 42, kColRed);
        drawText(state.bannerError, 52, 90, kColText, fontSmall_, kWidth - 104);
    }

    renderOverlays(state);
    SDL_RenderPresent(renderer_);
}

void AppUi::renderSettingsOverlay(const UiViewState& state) {
    const bool es = state.uiSpanish;
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    drawRect(0, 0, kWidth, kHeight, SDL_Color{6, 8, 12, 185});

    constexpr int kBoxX = 420;
    constexpr int kBoxY = 108;
    constexpr int kBoxW = 1080;
    constexpr int kBoxH = 864;

    drawRect(kBoxX, kBoxY, kBoxW, kBoxH, kColHeader);
    drawThickOutline(kBoxX, kBoxY, kBoxW, kBoxH, 2, kColBlurple);

    drawText(tr(es, "SETTINGS", "AJUSTES"), kBoxX + 42, kBoxY + 26, kColText, fontTitle_);
    drawText(tr(es, "Changes are saved to /data/pscordia/config.json and applied live",
                "Los cambios se guardan en /data/pscordia/config.json y se aplican al instante"),
             kBoxX + 42, kBoxY + 62, kColMuted, fontSmall_, kBoxW - 84);
    drawRect(kBoxX + 42, kBoxY + 92, kBoxW - 84, 1, kColBorder);

    struct SettingRow {
        const char* labelEn;
        const char* labelEs;
        std::string value;
        int style;  // 0=normal, 1=qr/green, 2=save/blurple, 3=daemon/amber
    };

    const SettingRow rows[7] = {
        { "Interface Language", "Idioma de la Interfaz",
          es ? "Espanol (ES)" : "English (EN)", 0 },
        { "Voice Stage Grid (Auto-Open)", "Voice Stage Grid (Abrir automatico)",
          state.autoOpenStage ? tr(es, "ON (Show Grid on Join)", "SI (Mostrar Grid al entrar)")
                              : tr(es, "OFF (Stay in Classic Chat)", "NO (Quedarse en Chat)"),
          0 },
        { "PS4 Audio Output Port", "Puerto de Salida de Audio PS4",
          portDisplayLabel(state.audioOutputPort), 0 },
        { "Start Microphone Muted", "Iniciar Microfono Silenciado",
          state.startMuted ? tr(es, "ON", "SI") : tr(es, "OFF", "NO"), 0 },
        { "Sign in via Phone / PC (Wi-Fi QR)", "Iniciar sesion por Wi-Fi (QR)",
          tr(es, "Press [X]", "Pulsa [X]"), 1 },
        { "Background Daemon (PSCD00002)", "Daemon 2do Plano (PSCD00002)",
          state.daemonIsExternal
              ? tr(es, "Active — [X] Update", "Activo — [X] Actualizar")
              : tr(es, "[X] Install (GoldHEN FTP)", "[X] Instalar (FTP GoldHEN)"),
          3 },
        { "Save & Apply Settings", "Guardar y Aplicar Ajustes",
          tr(es, "Press [X]", "Pulsa [X]"), 2 }
    };

    int ry = kBoxY + 110;
    for (int i = 0; i < 7; ++i) {
        const bool isSel = (state.selectedSettingIdx == i);
        const int rowH = (rows[i].style != 0) ? 60 : 66;
        SDL_Color bg = isSel ? kColCardHover : kColCard;
        SDL_Color borderCol = isSel ? kColBlurple : kColBorder;
        if (rows[i].style == 1) {
            bg = isSel ? kColGreen : kColGreenSoft;
            borderCol = isSel ? kColText : kColGreen;
        } else if (rows[i].style == 2) {
            bg = isSel ? kColBlurple : kColBlurpleSoft;
            borderCol = isSel ? kColText : kColBlurple;
        } else if (rows[i].style == 3) {
            bg = isSel ? kColYellow : kColYellowSoft;
            borderCol = isSel ? kColText : kColYellow;
        }

        drawRect(kBoxX + 42, ry, kBoxW - 84, rowH, bg);
        if (isSel) {
            drawRect(kBoxX + 42, ry, 5, rowH, (rows[i].style != 0) ? kColText : kColBlurple);
        }
        drawOutline(kBoxX + 42, ry, kBoxW - 84, rowH, borderCol);

        const SDL_Color fg = (rows[i].style == 3 && isSel) ? SDL_Color{12, 14, 20, 255} : kColText;
        const SDL_Color valFg = (rows[i].style == 3 && isSel)
            ? SDL_Color{12, 14, 20, 255}
            : ((rows[i].style != 0) ? kColText : kColAccentText);

        drawText(tr(es, rows[i].labelEn, rows[i].labelEs),
                 kBoxX + 68, ry + (rowH - 22) / 2, fg, fontRegular_, 540);
        drawText(rows[i].value,
                 kBoxX + 615, ry + (rowH - 22) / 2, valFg, fontRegular_, 390);
        ry += rowH + 12;
    }

    if (!state.settingsNotice.empty()) {
        drawText(state.settingsNotice, kBoxX + 42, kBoxY + kBoxH - 92, kColGreen, fontSmall_, kBoxW - 84);
    }

    drawText(tr(es, "[Up/Down] Select   [Left/Right or X] Change / Action   [Circle / L3] Close",
                "[Arriba/Abajo] Elegir   [Izq/Der o X] Cambiar / Accion   [Circulo / L3] Cerrar"),
             kBoxX + 42, kBoxY + kBoxH - 42, kColSubtle, fontSmall_, kBoxW - 84);
}

void AppUi::renderQrLoginOverlay(const UiViewState& state) {
    const bool es = state.uiSpanish;
    const auto& qa = state.qrAuth;

    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    drawRect(0, 0, kWidth, kHeight, SDL_Color{6, 8, 12, 210});

    constexpr int kBoxX = 360;
    constexpr int kBoxY = 170;
    constexpr int kBoxW = 1200;
    constexpr int kBoxH = 740;

    drawRect(kBoxX, kBoxY, kBoxW, kBoxH, kColHeader);
    drawThickOutline(kBoxX, kBoxY, kBoxW, kBoxH, 2, kColBlurple);

    // Left panel: QR Code white frame (440x440)
    constexpr int kQrBoxX = kBoxX + 56;
    constexpr int kQrBoxY = kBoxY + 120;
    constexpr int kQrBoxS = 440;

    if (qa.status == RemoteAuthStatus::ReadyForScan && qa.qrSize > 0 &&
        qa.qrModules.size() >= static_cast<size_t>(qa.qrSize * qa.qrSize)) {
        drawRect(kQrBoxX, kQrBoxY, kQrBoxS, kQrBoxS, SDL_Color{255, 255, 255, 255});
        const int quietPad = 34;
        const int avail = kQrBoxS - quietPad * 2;
        const int cell = std::max(1, avail / qa.qrSize);
        const int qrPx = cell * qa.qrSize;
        const int offX = kQrBoxX + (kQrBoxS - qrPx) / 2;
        const int offY = kQrBoxY + (kQrBoxS - qrPx) / 2;

        SDL_SetRenderDrawColor(renderer_, 10, 12, 18, 255);
        for (int y = 0; y < qa.qrSize; ++y) {
            for (int x = 0; x < qa.qrSize; ++x) {
                if (qa.qrModules[static_cast<size_t>(y * qa.qrSize + x)]) {
                    SDL_Rect modRect { offX + x * cell, offY + y * cell, cell, cell };
                    SDL_RenderFillRect(renderer_, &modRect);
                }
            }
        }
    } else {
        drawRect(kQrBoxX, kQrBoxY, kQrBoxS, kQrBoxS, kColCard);
        SDL_Color frameCol = kColBorder;
        if (qa.status == RemoteAuthStatus::ScannedWaitingConfirm ||
            qa.status == RemoteAuthStatus::ExchangingTicket ||
            qa.status == RemoteAuthStatus::Success) {
            frameCol = kColGreen;
        } else if (qa.status == RemoteAuthStatus::Error ||
                   qa.status == RemoteAuthStatus::Canceled ||
                   qa.status == RemoteAuthStatus::Expired) {
            frameCol = kColYellow;
        }
        drawThickOutline(kQrBoxX, kQrBoxY, kQrBoxS, kQrBoxS, 2, frameCol);

        const char* boxMsg = tr(es, "Preparing QR...", "Preparando QR...");
        if (qa.status == RemoteAuthStatus::GeneratingKeys) {
            boxMsg = tr(es, "Generating RSA-2048 keys...", "Generando claves RSA-2048...");
        } else if (qa.status == RemoteAuthStatus::Connecting) {
            boxMsg = tr(es, "Connecting to Discord...", "Conectando con Discord...");
        } else if (qa.status == RemoteAuthStatus::ScannedWaitingConfirm) {
            boxMsg = tr(es, "QR Scanned!\nConfirm on your phone", "QR Escaneado!\nConfirma en tu telefono");
        } else if (qa.status == RemoteAuthStatus::ExchangingTicket) {
            boxMsg = tr(es, "Signing in...", "Iniciando sesion...");
        } else if (qa.status == RemoteAuthStatus::Success) {
            boxMsg = tr(es, "Signed in!", "Sesion iniciada!");
        } else if (qa.status == RemoteAuthStatus::Canceled) {
            boxMsg = tr(es, "Canceled on phone\nPress [X] for a new QR", "Cancelado en el telefono\nPulsa [X] para nuevo QR");
        } else if (qa.status == RemoteAuthStatus::Expired) {
            boxMsg = tr(es, "QR Code Expired\nPress [X] to refresh", "Codigo QR expirado\nPulsa [X] para renovar");
        } else if (qa.status == RemoteAuthStatus::Error) {
            boxMsg = tr(es, "Connection Error\nPress [X] to retry", "Error de conexion\nPulsa [X] para reintentar");
        }
        drawText(boxMsg, kQrBoxX + 44, kQrBoxY + 185, kColText, fontRegular_, kQrBoxS - 88);
    }

    // Right panel: Instructions & Live Status
    constexpr int kInfoX = kQrBoxX + kQrBoxS + 56;
    constexpr int kInfoW = kBoxW - (kInfoX - kBoxX) - 48;

    if (logoTex_) {
        SDL_Rect logoDst { kInfoX, kBoxY + 112, 54, 54 };
        SDL_RenderCopy(renderer_, logoTex_, nullptr, &logoDst);
    }
    drawText(tr(es, "Sign in via Phone / PC (Wi-Fi)", "Inicia sesion por Telefono / PC (Wi-Fi)"),
             kInfoX + 70, kBoxY + 124, kColText, fontTitle_, kInfoW - 70);

    drawText(tr(es, "No FTP, USB, or CAPTCHA needed. Works from any phone or PC on your home Wi-Fi.",
                "Sin FTP, USB ni CAPTCHA. Funciona desde cualquier telefono o PC en tu Wi-Fi."),
             kInfoX, kBoxY + 186, kColMuted, fontRegular_, kInfoW);

    drawRect(kInfoX, kBoxY + 252, kInfoW, 1, kColBorder);

    if (!qa.qrUrl.empty()) {
        drawText(qa.qrUrl, kInfoX, kBoxY + 266, kColAccentText, fontTitle_, kInfoW);
    }

    drawText(tr(es, "1. Scan the QR code with your phone camera (or open the URL on PC).",
                "1. Escanea el QR con la camara de tu telefono (o abre el link en tu PC)."),
             kInfoX, kBoxY + 314, kColText, fontRegular_, kInfoW);
    drawText(tr(es, "2. Paste your Discord token (quick guide included on the page).",
                "2. Pega tu token de Discord (incluye guia rapida en la misma pagina)."),
             kInfoX, kBoxY + 362, kColText, fontRegular_, kInfoW);
    drawText(tr(es, "3. Tap 'Save & Connect' — PSCordia signs in automatically.",
                "3. Pulsa 'Guardar y Conectar' — PSCordia inicia sesion automaticamente."),
             kInfoX, kBoxY + 410, kColText, fontRegular_, kInfoW);

    // Live status card
    SDL_Color stBg = kColBlurpleSoft;
    SDL_Color stBorder = kColBlurple;
    SDL_Color stFg = kColAccentText;
    if (qa.status == RemoteAuthStatus::ScannedWaitingConfirm ||
        qa.status == RemoteAuthStatus::ExchangingTicket ||
        qa.status == RemoteAuthStatus::Success) {
        stBg = kColGreenSoft;
        stBorder = kColGreen;
        stFg = kColGreen;
    } else if (qa.status == RemoteAuthStatus::Error ||
               qa.status == RemoteAuthStatus::Canceled ||
               qa.status == RemoteAuthStatus::Expired) {
        stBg = kColRedSoft;
        stBorder = kColRed;
        stFg = kColRed;
    }

    drawRect(kInfoX, kBoxY + 462, kInfoW, 96, stBg);
    drawOutline(kInfoX, kBoxY + 462, kInfoW, 96, stBorder);
    std::string detail = qa.statusDetail;
    if (detail.empty()) {
        detail = tr(es, "Waiting for QR code...", "Esperando codigo QR...");
    }
    drawText(detail, kInfoX + 20, kBoxY + 482, stFg, fontRegular_, kInfoW - 40);

    // Footer bar inside QR modal
    drawRect(kBoxX + 56, kBoxY + kBoxH - 72, kBoxW - 112, 1, kColBorder);
    drawText(tr(es, "[X] Generate New QR Code   |   [Circle] Close / Use Existing config.json",
                "[X] Generar nuevo codigo QR   |   [Circulo] Cerrar / Usar config.json"),
             kBoxX + 56, kBoxY + kBoxH - 50, kColSubtle, fontSmall_, kBoxW - 112);
}

void AppUi::renderOverlays(const UiViewState& state) {
    const auto& snap = state.snapshot;
    const bool es = state.uiSpanish;

    if (state.showQrLoginOverlay) {
        renderQrLoginOverlay(state);
        return;
    }

    if (state.showSettingsOverlay) {
        renderSettingsOverlay(state);
        return;
    }

    if (state.showStreamOverlay && !state.showLogOverlay) {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        drawRect(0, 0, kWidth, kHeight, SDL_Color{6, 8, 12, 180});
        drawRect(300, 160, 1320, 760, kColHeader);
        drawThickOutline(300, 160, 1320, 760, 2, kColBlurple);
        drawText(tr(es, "AVAILABLE STREAMS (Press [X] for Spotlight)",
                    "STREAMS DISPONIBLES (Pulsa [X] para Spotlight)"),
                 340, 192, kColText, fontTitle_, 1240);

        if (snap.availableStreams.empty()) {
            drawText(tr(es, "No active streams detected in this server.",
                        "No hay streams activos detectados en este servidor."),
                     340, 290, kColYellow, fontRegular_, 1240);
            drawText(tr(es, "If a friend is already streaming, make sure you are in the same server or ask them to restart Go Live.",
                        "Si un amigo ya estaba transmitiendo, verifica que este en el mismo servidor o reinicia su stream."),
                     340, 340, kColMuted, fontRegular_, 1240);
            drawText(tr(es, "[R2 / Square / Circle] Close", "[R2 / Cuadrado / Circulo] Cerrar"),
                     340, 860, kColSubtle, fontSmall_, 1240);
        } else {
            int sy = 264;
            for (size_t i = 0; i < snap.availableStreams.size() && sy < 820; ++i) {
                const auto& st = snap.availableStreams[i];
                const bool isSel = (static_cast<int>(i) == state.selectedStreamIdx);
                drawRect(340, sy, 1240, 58, isSel ? kColBlurple : kColCard);
                if (isSel) {
                    drawOutline(340, sy, 1240, 58, kColText);
                }
                const bool sameChan = (!st.channelId.empty() && st.channelId == snap.voiceChannelId);
                const std::string rowText = "@" + (st.username.empty() ? st.userId : st.username) +
                    (sameChan ? tr(es, "   [IN YOUR CHANNEL]", "   [EN TU CANAL]") : "");
                drawText(rowText, 368, sy + 16, kColText, fontRegular_, 1180);
                sy += 70;
            }
            drawText(tr(es, "[Up/Down] Select   [X] Watch in Spotlight   [Circle / R2] Close",
                        "[Arriba/Abajo] Elegir   [X] Ver en Spotlight   [Circulo / R2] Cerrar"),
                     340, 860, kColSubtle, fontSmall_, 1240);
        }
    }

    if (state.showLogOverlay) {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        drawRect(0, 0, kWidth, kHeight, SDL_Color{6, 8, 12, 185});
        drawRect(110, 100, kWidth - 220, kHeight - 200, kColHeader);
        drawThickOutline(110, 100, kWidth - 220, kHeight - 200, 2, kColBlurple);
        drawText(tr(es, "DAEMON / UI LOGS (Press [OPTIONS] or [Circle] to close)",
                    "LOGS DEL DAEMON / UI (Pulsa [OPTIONS] o [Circulo] para cerrar)"),
                 140, 120, kColYellow, fontTitle_);

        int ly = 170;
        const size_t nLogs = snap.recentLogs.size();
        const size_t first = nLogs > 33 ? (nLogs - 33) : 0;
        for (size_t i = first; i < nLogs && ly < kHeight - 124; ++i) {
            drawText(snap.recentLogs[i], 140, ly, kColText, fontSmall_, kWidth - 280);
            ly += 22;
        }
    }
}

void AppUi::render(const UiViewState& state, const AvatarCache* avatars) {
    if (!renderer_) {
        return;
    }

    const auto& snap = state.snapshot;
    const bool es = state.uiSpanish;

    if (state.spotlightMode) {
        renderSpotlight(state);
        return;
    }

    if (state.voiceStageMode && snap.voiceStatus != VoiceStatus::Disconnected) {
        renderVoiceStageGrid(state, avatars);
        return;
    }

    SDL_SetRenderDrawColor(renderer_, kColChat.r, kColChat.g, kColChat.b, 255);
    SDL_RenderClear(renderer_);

    // 1. Clean Top Header Bar (0..72)
    drawRect(0, 0, kWidth, 72, kColHeader);
    drawRect(0, 71, kWidth, 1, kColBorder);

    if (logoTex_) {
        SDL_Rect logoDst { 22, 12, 48, 48 };
        SDL_RenderCopy(renderer_, logoTex_, nullptr, &logoDst);
    }
    drawText("PSCordia", 84, 19, kColText, fontTitle_);

    const std::string dmnText = state.daemonIsExternal
        ? tr(es, "Background Daemon", "Daemon 2do Plano")
        : (state.daemonConnected ? tr(es, "Embedded Mode", "Modo Embebido") : tr(es, "Daemon Offline", "Daemon Offline"));
    drawBadge(248, 20, 190, 32,
              state.daemonIsExternal ? kColGreenSoft : (state.daemonConnected ? kColYellowSoft : kColRedSoft),
              state.daemonIsExternal ? kColGreen : (state.daemonConnected ? kColYellow : kColRed),
              dmnText,
              state.daemonIsExternal ? kColGreen : (state.daemonConnected ? kColYellow : kColRed));

    const bool gwOk = (snap.gatewayStatus == ConnectionStatus::Connected);
    const bool gwErr = (snap.gatewayStatus == ConnectionStatus::Error);
    drawBadge(452, 20, 210, 32,
              gwOk ? kColGreenSoft : (gwErr ? kColRedSoft : kColYellowSoft),
              gwOk ? kColGreen : (gwErr ? kColRed : kColYellow),
              std::string("Discord: ") + localizedConnStatus(snap.gatewayStatus, es),
              gwOk ? kColGreen : (gwErr ? kColRed : kColYellow));

    if (!snap.selfUser.username.empty()) {
        std::string who = snap.selfUser.globalName.empty() ? snap.selfUser.username : snap.selfUser.globalName;
        if (who.size() > 20) who = who.substr(0, 19) + ".";
        drawText("@" + who, 686, 25, kColMuted, fontRegular_);
    }

    // Right side of header: clean quick shortcuts (no text clipping!)
    if (snap.voiceStatus != VoiceStatus::Disconnected) {
        drawBadge(1380, 20, 192, 32, kColBlurpleSoft, kColBlurple,
                  tr(es, "[L2] Voice Stage", "[L2] Vista Voz"), kColAccentText);
    }
    drawBadge(1588, 20, 152, 32, kColCard, kColBorder,
              tr(es, "[L3] Settings", "[L3] Ajustes"), kColText);
    drawBadge(1754, 20, 138, 32, kColCard, kColBorder,
              tr(es, "[OPT] Logs", "[OPT] Logs"), kColMuted);

    // 2. Main 3-Column Layout (y = 72..1026) + Bottom Control Footer (1026..1080)
    constexpr int kTop = 72;
    constexpr int kFooterH = 54;
    constexpr int kBodyBottom = kHeight - kFooterH;
    constexpr int kRailW = 288;
    constexpr int kChanW = 392;
    constexpr int kChatX = kRailW + kChanW;
    constexpr int kChatW = kWidth - kChatX;

    drawRect(0, kTop, kRailW, kBodyBottom - kTop, kColRail);
    drawRect(kRailW, kTop, kChanW, kBodyBottom - kTop, kColSidebar);
    drawRect(kChatX, kTop, kChatW, kBodyBottom - kTop, kColChat);
    drawRect(kRailW - 1, kTop, 1, kBodyBottom - kTop, kColBorder);
    drawRect(kChatX - 1, kTop, 1, kBodyBottom - kTop, kColBorder);

    // Column 1: Servers (Guilds)
    drawText(tr(es, "SERVERS", "SERVIDORES"), 22, kTop + 18,
             state.activePane == UiPane::Guilds ? kColAccentText : kColSubtle, fontSmall_);
    if (state.activePane == UiPane::Guilds) {
        drawRect(0, kTop, kRailW - 1, 3, kColBlurple);
    }

    int gy = kTop + 52;
    const int maxVisibleGuilds = std::max(1, (kBodyBottom - 54 - gy) / 50);
    const int guildStart = std::max(0, state.selectedGuildIdx - maxVisibleGuilds + 2);
    for (size_t i = static_cast<size_t>(guildStart); i < snap.guilds.size() && gy < kBodyBottom - 54; ++i) {
        const bool isSel = (static_cast<int>(i) == state.selectedGuildIdx);
        const bool isActive = (snap.guilds[i].id == snap.activeGuildId);
        if (isSel && state.activePane == UiPane::Guilds) {
            drawRect(14, gy, kRailW - 28, 44, kColBlurple);
        } else if (isActive || isSel) {
            drawRect(14, gy, kRailW - 28, 44, kColCardHover);
            drawRect(14, gy, 4, 44, kColBlurple);
        }
        drawText(snap.guilds[i].name.substr(0, 23), 26, gy + 10, kColText, fontRegular_);
        gy += 50;
    }

    // Column 2: Channels + Persistent Voice Card
    drawText(tr(es, "CHANNELS", "CANALES"), kRailW + 22, kTop + 18,
             state.activePane == UiPane::Channels ? kColAccentText : kColSubtle, fontSmall_);
    if (state.activePane == UiPane::Channels) {
        drawRect(kRailW, kTop, kChanW - 1, 3, kColBlurple);
    }

    constexpr int kVoiceBoxH = 192;
    const int kVoiceBoxY = kBodyBottom - kVoiceBoxH - 12;

    int cy = kTop + 52;
    const int maxVisibleChans = std::max(1, (kVoiceBoxY - 46 - cy) / 44);
    const int chanStart = std::max(0, state.selectedChannelIdx - maxVisibleChans + 2);
    for (size_t i = static_cast<size_t>(chanStart); i < snap.channels.size() && cy < kVoiceBoxY - 46; ++i) {
        const auto& ch = snap.channels[i];
        const bool isSel = (static_cast<int>(i) == state.selectedChannelIdx);
        const bool isCurrent = (ch.id == snap.activeChannelId || ch.id == snap.voiceChannelId);
        if (isSel && state.activePane == UiPane::Channels) {
            drawRect(kRailW + 14, cy, kChanW - 28, 40, kColBlurple);
        } else if (isCurrent || isSel) {
            drawRect(kRailW + 14, cy, kChanW - 28, 40, kColCardHover);
            drawRect(kRailW + 14, cy, 4, 40, ch.isVoiceLike() ? kColGreen : kColBlurple);
        }
        const std::string prefix = ch.isVoiceLike() ? tr(es, "[VOICE] ", "[VOZ] ") : "# ";
        drawText((prefix + ch.name).substr(0, 29), kRailW + 26, cy + 8,
                 ch.isVoiceLike() && ch.id == snap.voiceChannelId ? kColGreen : kColText, fontRegular_);
        cy += 44;
    }

    // Persistent Voice Status Card
    drawRect(kRailW + 12, kVoiceBoxY, kChanW - 24, kVoiceBoxH, kColCard);
    drawOutline(kRailW + 12, kVoiceBoxY, kChanW - 24, kVoiceBoxH,
                snap.voiceStatus == VoiceStatus::Connected ? kColGreen : kColBorder);

    drawText(localizedVoiceStatus(snap.voiceStatus, es), kRailW + 26, kVoiceBoxY + 12,
             snap.voiceStatus == VoiceStatus::Connected ? kColGreen : kColText, fontRegular_);

    if (!snap.voiceChannelName.empty()) {
        drawText(std::string(tr(es, "Channel: ", "Canal: ")) + snap.voiceChannelName,
                 kRailW + 26, kVoiceBoxY + 42, kColMuted, fontSmall_, kChanW - 52);
    }

    const std::string daveBadge = snap.daveEnabled
        ? (snap.daveActive ? tr(es, "DAVE E2EE: Active", "DAVE E2EE: Activo")
                           : tr(es, "DAVE E2EE: Ready", "DAVE E2EE: Listo"))
        : tr(es, "DAVE E2EE: Disabled (base)", "DAVE E2EE: Desactivado");
    drawText(daveBadge, kRailW + 26, kVoiceBoxY + 66, snap.daveActive ? kColGreen : kColYellow, fontSmall_);

    drawText(snap.micMuted ? tr(es, "MIC: MUTED [Triangle]", "MICRO: MUTEADO [Triangulo]")
                           : tr(es, "MIC: LIVE [Triangle]", "MICRO: ACTIVO [Triangulo]"),
             kRailW + 26, kVoiceBoxY + 92, snap.micMuted ? kColRed : kColText, fontSmall_);

    // Mic RMS Bar
    drawRect(kRailW + 26, kVoiceBoxY + 120, kChanW - 52, 8, kColRail);
    const int meterW = static_cast<int>(std::min(1.0f, snap.micRms * 12.0f) * (kChanW - 52));
    if (meterW > 0 && !snap.micMuted) {
        drawRect(kRailW + 26, kVoiceBoxY + 120, meterW, 8, kColGreen);
    }

    std::string spkLine = tr(es, "Speaking: ", "Hablando: ");
    int spkCount = 0;
    for (const auto& sp : snap.speakers) {
        if (sp.speaking) {
            if (spkCount > 0) spkLine += ", ";
            spkLine += sp.displayName;
            ++spkCount;
        }
    }
    if (spkCount == 0) spkLine += "-";
    drawText(spkLine, kRailW + 26, kVoiceBoxY + 136, kColMuted, fontSmall_, kChanW - 52);

    if (snap.streamStatus == StreamStatus::Broadcasting) {
        drawText(tr(es, "GO LIVE: 720p [R2 Stop]", "GO LIVE: 720p [R2 parar]"),
                 kRailW + 26, kVoiceBoxY + 162, kColRed, fontSmall_, kChanW - 52);
    } else if (snap.streamStatus == StreamStatus::Connecting || snap.streamStatus == StreamStatus::Watching) {
        drawText(std::string(localizedStreamStatus(snap.streamStatus, es)) +
                     tr(es, " [Square]", " [Cuadrado]"),
                 kRailW + 26, kVoiceBoxY + 162, kColAccentText, fontSmall_, kChanW - 52);
    } else if (!snap.availableStreams.empty()) {
        drawText(std::string("Stream: @") + snap.availableStreams[0].username +
                     tr(es, " [Square Watch]", " [Cuadrado ver]"),
                 kRailW + 26, kVoiceBoxY + 162, kColGreen, fontSmall_, kChanW - 52);
    } else if (snap.voiceStatus == VoiceStatus::Connected) {
        drawText(tr(es, "Stage Grid: [L2]   |   Leave: [Circle]",
                    "Vista Voz: [L2]   |   Salir: [Circulo]"),
                 kRailW + 26, kVoiceBoxY + 162, kColSubtle, fontSmall_, kChanW - 52);
    }

    // Column 3: Chat Canvas
    if (state.activePane == UiPane::Messages) {
        drawRect(kChatX, kTop, kChatW, 3, kColBlurple);
    }

    // Active channel title bar inside chat pane
    std::string activeChanName;
    for (const auto& ch : snap.channels) {
        if (ch.id == snap.activeChannelId) {
            activeChanName = ch.name;
            break;
        }
    }
    drawRect(kChatX, kTop + 3, kChatW, 48, kColCard);
    drawRect(kChatX, kTop + 51, kChatW, 1, kColBorder);
    drawText(activeChanName.empty()
                 ? tr(es, "Select a server and channel", "Selecciona un servidor y canal")
                 : ("# " + activeChanName),
             kChatX + 26, kTop + 14, activeChanName.empty() ? kColSubtle : kColText, fontRegular_);

    const int chatTopY = kTop + 64;
    const int inputBarY = kBodyBottom - 68;

    if (!state.daemonConnected) {
        drawRect(kChatX + 36, chatTopY + 24, kChatW - 72, 146, kColCard);
        drawOutline(kChatX + 36, chatTopY + 24, kChatW - 72, 146, kColYellow);
        drawText(tr(es, "Connecting to background daemon (PSCD00002)...",
                    "Conectando al daemon en segundo plano (PSCD00002)..."),
                 kChatX + 58, chatTopY + 46, kColYellow, fontTitle_, kChatW - 116);
        drawText(tr(es, "If PSCD00002 is not installed in /system/vsh/app/PSCD00002, PSCordia automatically starts in embedded mode after 5 seconds.",
                    "Si PSCD00002 no esta instalado en /system/vsh/app/PSCD00002, PSCordia inicia automaticamente en modo embebido tras 5 segundos."),
                 kChatX + 58, chatTopY + 96, kColMuted, fontRegular_, kChatW - 116);
    } else if (!snap.configLoaded && !snap.configError.empty()) {
        drawRect(kChatX + 36, chatTopY + 24, kChatW - 72, 168, kColCard);
        drawOutline(kChatX + 36, chatTopY + 24, kChatW - 72, 168, kColBlurple);
        drawText(tr(es, "Sign in to Discord", "Inicia sesion en Discord"),
                 kChatX + 58, chatTopY + 44, kColText, fontTitle_, kChatW - 116);
        drawText(tr(es, "Press [R3] (or [L3] Settings) to sign in directly with a Discord QR Code — no manual token needed.",
                    "Pulsa [R3] (o [L3] Ajustes) para iniciar sesion directo con codigo QR de Discord — sin tokens manuales."),
                 kChatX + 58, chatTopY + 86, kColAccentText, fontRegular_, kChatW - 116);
        drawText(snap.configError, kChatX + 58, chatTopY + 140, kColSubtle, fontSmall_, kChatW - 116);
    } else if (!snap.messages.empty()) {
        int my = inputBarY - 18;
        const int total = static_cast<int>(snap.messages.size());
        const int startIdx = std::max(0, std::min(total - 1, total - 1 - state.messageScrollOffset));
        for (int i = startIdx; i >= 0 && my > chatTopY + 40; --i) {
            const auto& msg = snap.messages[static_cast<size_t>(i)];
            my -= 64;
            drawRect(kChatX + 24, my, kChatW - 48, 56, kColCard);
            drawText(msg.authorName, kChatX + 38, my + 6, kColAccentText, fontSmall_, 420);
            drawText(msg.content.substr(0, 140), kChatX + 38, my + 28, kColText, fontRegular_, kChatW - 80);
        }
    } else {
        drawText(tr(es, "Pick a server & channel with D-Pad + [X]. Press [L3] anytime for Settings.",
                    "Elige servidor y canal con D-Pad + [X]. Pulsa [L3] para Ajustes (idioma, Stage Grid, audio)."),
                 kChatX + 36, chatTopY + 28, kColMuted, fontRegular_, kChatW - 72);
    }

    // Clean Message Input Bar
    drawRect(kChatX + 24, inputBarY, kChatW - 48, 52, kColCard);
    drawOutline(kChatX + 24, inputBarY, kChatW - 48, 52,
                state.activePane == UiPane::Messages ? kColBlurple : kColBorder);
    drawText(tr(es, "Press [X] in Chat pane to open the PS4 keyboard and send a message",
                "Pulsa [X] en el panel de Chat para abrir el teclado de PS4 y enviar un mensaje"),
             kChatX + 42, inputBarY + 15, kColSubtle, fontRegular_);

    if (!state.bannerError.empty()) {
        drawRect(kChatX + 24, chatTopY + 8, kChatW - 48, 42, kColRedSoft);
        drawOutline(kChatX + 24, chatTopY + 8, kChatW - 48, 42, kColRed);
        drawText(state.bannerError, kChatX + 38, chatTopY + 18, kColText, fontSmall_, kChatW - 76);
    }

    // 3. Uncluttered Bottom Footer Bar (1026..1080)
    drawRect(0, kBodyBottom, kWidth, kFooterH, kColHeader);
    drawRect(0, kBodyBottom, kWidth, 1, kColBorder);
    drawText(tr(es,
                "[L1/R1] Switch Pane   |   [X] Select / Type   |   [Tri] Mute Mic   |   [Sq] Streams   |   [L2] Voice Stage   |   [L3] Settings   |   [Circle] Back / Leave   |   [OPT] Logs",
                "[L1/R1] Panel   |   [X] Elegir / Escribir   |   [Tri] Mute Mic   |   [Cuad] Streams   |   [L2] Vista Voz   |   [L3] Ajustes   |   [Circ] Volver / Salir   |   [OPT] Logs"),
             28, kBodyBottom + 17, kColSubtle, fontSmall_, kWidth - 56);

    renderOverlays(state);
    SDL_RenderPresent(renderer_);
}

}  // namespace pscordia
