#include "pscordia/ui/app_ui.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace pscordia {

namespace {

constexpr SDL_Color kColHeader     { 20, 21, 25, 255 };
constexpr SDL_Color kColRail       { 30, 31, 34, 255 };
constexpr SDL_Color kColSidebar    { 43, 45, 49, 255 };
constexpr SDL_Color kColChat       { 49, 51, 56, 255 };
constexpr SDL_Color kColCard       { 35, 36, 40, 255 };
constexpr SDL_Color kColStageBg    { 18, 19, 23, 255 };
constexpr SDL_Color kColStageCard  { 33, 35, 42, 255 };
constexpr SDL_Color kColBlurple    { 88, 101, 242, 255 };
constexpr SDL_Color kColGreen      { 35, 165, 90, 255 };
constexpr SDL_Color kColRed        { 242, 63, 67, 255 };
constexpr SDL_Color kColYellow     { 240, 178, 50, 255 };
constexpr SDL_Color kColText       { 242, 243, 245, 255 };
constexpr SDL_Color kColMuted      { 148, 155, 164, 255 };
constexpr SDL_Color kColBorder     { 63, 65, 71, 255 };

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
        drawRect(440, 400, 1040, 240, kColCard);
        drawThickOutline(440, 400, 1040, 240, 3, kColBlurple);
        const std::string who = snap.activeStreamLabel.empty() ? std::string("Amigo") : snap.activeStreamLabel;
        drawText("Conectando al stream de @" + who + "...", 480, 442, kColText, fontTitle_, 960);
        drawText("Esperando primer keyframe H.264/VP8 (DAVE E2EE)...", 480, 498, kColMuted, fontRegular_, 960);
        if (!state.bannerError.empty()) {
            drawText(state.bannerError, 480, 540, kColRed, fontSmall_, 960);
        }
        drawText("[Circulo] Volver al Grid   |   [Triangulo] Cerrar Stream", 480, 588, kColYellow, fontSmall_, 960);
    }

    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    drawRect(0, 0, kWidth, 52, SDL_Color{15, 16, 20, 210});
    const std::string resTag = (state.watchingVideo && state.videoW > 0 && state.videoH > 0)
        ? (" (" + std::to_string(state.videoW) + "x" + std::to_string(state.videoH) + ")")
        : std::string(" (conectando...)");
    const std::string hud = "SPOTLIGHT: @" +
        (snap.activeStreamLabel.empty() ? std::string("Amigo") : snap.activeStreamLabel) +
        resTag + "   |   [Circulo] Volver al Grid   |   [Cuadrado] Mute Mic   |   [Triangulo] Detener Stream";
    drawText(hud, 28, 14, kColText, fontRegular_);
    SDL_RenderPresent(renderer_);
}

void AppUi::renderVoiceStageGrid(const UiViewState& state, const AvatarCache* avatars) {
    const auto& snap = state.snapshot;
    SDL_SetRenderDrawColor(renderer_, kColStageBg.r, kColStageBg.g, kColStageBg.b, 255);
    SDL_RenderClear(renderer_);

    // 1. Barra superior estilo Stage (0..68)
    drawRect(0, 0, kWidth, 68, kColHeader);
    drawFilledCircle(36, 34, 9, snap.voiceStatus == VoiceStatus::Connected ? kColGreen : kColYellow);

    const std::string chTitle = (snap.voiceChannelName.empty() ? std::string("Canal de Voz") : snap.voiceChannelName) +
                                " (" + std::to_string(snap.speakers.size()) + ")";
    drawText(chTitle, 58, 18, kColText, fontTitle_, 420);

    // Badges de Daemon y DAVE
    drawRect(490, 18, 128, 32, state.daemonIsExternal ? kColGreen : kColYellow);
    drawText(state.daemonIsExternal ? "2do Plano" : "Embebido", 506, 24, SDL_Color{15, 16, 20, 255}, fontSmall_);

    drawRect(632, 18, 118, 32, snap.daveActive ? kColGreen : kColBorder);
    drawText(snap.daveActive ? "DAVE: ON" : "DAVE: ...", 652, 24,
             snap.daveActive ? SDL_Color{15, 16, 20, 255} : kColText, fontSmall_);

    // Medidores RX y TX en vivo
    drawText("RX", 800, 24, kColMuted, fontSmall_);
    drawRect(834, 24, 180, 18, kColRail);
    drawOutline(834, 24, 180, 18, kColBorder);
    const int rxFill = static_cast<int>(std::min(1.0f, snap.rxRms * 10.0f) * 176.0f);
    if (rxFill > 0) {
        drawRect(836, 26, rxFill, 14, kColGreen);
    }

    drawText("TX", 1044, 24, kColMuted, fontSmall_);
    drawRect(1078, 24, 180, 18, kColRail);
    drawOutline(1078, 24, 180, 18, kColBorder);
    const int txFill = (!snap.micMuted) ? static_cast<int>(std::min(1.0f, snap.micRms * 12.0f) * 176.0f) : 0;
    if (txFill > 0) {
        drawRect(1080, 26, txFill, 14, kColBlurple);
    }

    drawText(snap.micMuted ? "MIC: MUTE" : "MIC: LIVE",
             1296, 20, snap.micMuted ? kColRed : kColGreen, fontRegular_);
    drawText("[L2] Canales / Chat", 1680, 24, kColMuted, fontSmall_);

    // 2. Cuadrícula 3x2 de participantes (y = 84..972)
    constexpr int kGridTop = 84;
    constexpr int kMarginX = 34;
    constexpr int kGap = 20;
    constexpr int kCardW = 604;
    constexpr int kCardH = 432;

    const std::string activeStreamerUid = extractStreamUserId(snap.activeStreamKey);
    const int totalPeers = static_cast<int>(snap.speakers.size());
    const int selIdx = (totalPeers > 0) ? std::max(0, std::min(state.selectedParticipantIdx, totalPeers - 1)) : 0;
    const int pageStart = (selIdx / 6) * 6;

    if (totalPeers == 0) {
        drawRect(460, 420, 1000, 180, kColStageCard);
        drawThickOutline(460, 420, 1000, 180, 2, kColBorder);
        drawText("Conectado al canal de voz...", 500, 465, kColText, fontTitle_, 920);
        drawText("Esperando participantes del canal (o pulsa [L2] para ver canales/chat).",
                 500, 520, kColMuted, fontRegular_, 920);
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

            drawRect(cx, cy, kCardW, kCardH, kColStageCard);

            if (renderVideoHere) {
                const int boxX = cx + 10;
                const int boxY = cy + 10;
                const int boxW = kCardW - 20;
                const int boxH = kCardH - 64;
                const float sx = static_cast<float>(boxW) / static_cast<float>(videoTexW_);
                const float sy = static_cast<float>(boxH) / static_cast<float>(videoTexH_);
                const float s = std::min(sx, sy);
                const int dw = static_cast<int>(static_cast<float>(videoTexW_) * s);
                const int dh = static_cast<int>(static_cast<float>(videoTexH_) * s);
                SDL_Rect dst { boxX + (boxW - dw) / 2, boxY + (boxH - dh) / 2, dw, dh };
                SDL_RenderCopy(renderer_, videoTex_, nullptr, &dst);
            } else {
                const int avCx = cx + kCardW / 2;
                const int avCy = cy + (kCardH - 42) / 2;
                constexpr int kAvatarRadius = 82;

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

            // Badges superiores de tarjeta
            if (hasLiveStream) {
                drawRect(cx + 16, cy + 14, renderVideoHere ? 176 : 74, 30, kColRed);
                const std::string liveTxt = renderVideoHere
                    ? ("LIVE " + std::to_string(state.videoW) + "x" + std::to_string(state.videoH))
                    : std::string("LIVE");
                drawText(liveTxt, cx + 26, cy + 19, kColText, fontSmall_);
            }

            int badgeRight = cx + kCardW - 16;
            if (sp.selfMute || sp.localMuted) {
                badgeRight -= 80;
                drawRect(badgeRight, cy + 14, 80, 30, kColRed);
                drawText("MUTE", badgeRight + 16, cy + 19, kColText, fontSmall_);
                badgeRight -= 10;
            }
            if (!isSelf && sp.localVolume != 100) {
                const std::string vTxt = std::to_string(sp.localVolume) + "%";
                badgeRight -= 74;
                drawRect(badgeRight, cy + 14, 74, 30, kColYellow);
                drawText(vTxt, badgeRight + 14, cy + 19, SDL_Color{15, 16, 20, 255}, fontSmall_);
            }

            // Pill inferior con nombre del usuario
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            drawRect(cx + 14, cy + kCardH - 50, kCardW - 28, 36, SDL_Color{15, 16, 20, 215});
            std::string cardName = sp.displayName.empty() ? sp.userId : sp.displayName;
            if (isSelf) {
                cardName += " (Tu)";
            }
            if (hasLiveStream && !renderVideoHere) {
                cardName += "  [X Ver Stream]";
            }
            drawText(cardName.substr(0, 40), cx + 26, cy + kCardH - 42, kColText, fontSmall_, kCardW - 52);

            // Borde de tarjeta: hablando / seleccionado
            if (isSelected && isSpeaking) {
                drawThickOutline(cx, cy, kCardW, kCardH, 4, kColGreen);
                drawThickOutline(cx + 5, cy + 5, kCardW - 10, kCardH - 10, 2, kColBlurple);
            } else if (isSpeaking) {
                drawThickOutline(cx, cy, kCardW, kCardH, 4, kColGreen);
            } else if (isSelected) {
                drawThickOutline(cx, cy, kCardW, kCardH, 4, kColBlurple);
            } else {
                drawOutline(cx, cy, kCardW, kCardH, kColBorder);
            }
        }
    }

    // 3. Footer de controles (984..1080)
    drawRect(0, 984, kWidth, 96, kColHeader);
    drawRect(0, 984, kWidth, 2, kColBorder);

    if (totalPeers > 0) {
        const auto& sel = snap.speakers[static_cast<size_t>(selIdx)];
        const bool isSelSelf = (!snap.selfUser.id.empty() && sel.userId == snap.selfUser.id);
        const std::string selLine = "Seleccionado: " + (sel.displayName.empty() ? sel.userId : sel.displayName) +
            (isSelSelf
                ? (snap.micMuted ? " (Tu)   |   Mic: MUTEADO [Tri/Cuad]" : " (Tu)   |   Mic: ACTIVO [Tri/Cuad]")
                : ("   |   Vol: " + std::to_string(sel.localVolume) + "% [L1-/R1+]   |   [Tri] " +
                   (sel.localMuted ? "Desmutear" : "Mute Usuario") + "   |   [X] Spotlight/Ver"));
        drawText(selLine, 34, 996, kColText, fontRegular_, kWidth - 68);
    }
    const std::string pageInfo = (totalPeers > 6)
        ? ("Pag " + std::to_string((selIdx / 6) + 1) + "/" + std::to_string(((totalPeers - 1) / 6) + 1) + "   |   ")
        : std::string{};
    drawText(pageInfo + "[D-Pad] Mover   [Cuad] Mute Mic   [L2] Canales/Chat   [R2] Streams   [Circ] Salir Voz   [OPT] Logs",
             34, 1034, kColMuted, fontSmall_, kWidth - 68);

    if (!state.bannerError.empty()) {
        drawRect(34, 78, kWidth - 68, 40, kColRed);
        drawText(state.bannerError, 48, 86, kColText, fontSmall_, kWidth - 96);
    }

    renderOverlays(state);
    SDL_RenderPresent(renderer_);
}

void AppUi::renderOverlays(const UiViewState& state) {
    const auto& snap = state.snapshot;

    if (state.showStreamOverlay && !state.showLogOverlay) {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        drawRect(300, 160, 1320, 760, SDL_Color{24, 25, 30, 245});
        drawOutline(300, 160, 1320, 760, kColBlurple);
        drawText("STREAMS DISPONIBLES (Pulsa [X] para Spotlight)", 340, 192, kColText, fontTitle_, 1240);

        if (snap.availableStreams.empty()) {
            drawText("No hay streams activos detectados en este servidor.",
                     340, 290, kColYellow, fontRegular_, 1240);
            drawText("Si un amigo ya estaba transmitiendo, verifica que este en el mismo servidor o reinicia su stream.",
                     340, 340, kColMuted, fontRegular_, 1240);
            drawText("[R2 / Cuadrado / Circulo] Cerrar",
                     340, 860, kColMuted, fontSmall_, 1240);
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
                    (sameChan ? "   [EN TU CANAL]" : "");
                drawText(rowText, 368, sy + 16, kColText, fontRegular_, 1180);
                sy += 70;
            }
            drawText("[Arriba/Abajo] Elegir   [X] Ver en Spotlight   [Circulo / R2] Cerrar",
                     340, 860, kColMuted, fontSmall_, 1240);
        }
    }

    if (state.showLogOverlay) {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        drawRect(120, 110, kWidth - 240, kHeight - 220, SDL_Color{15, 16, 20, 240});
        drawOutline(120, 110, kWidth - 240, kHeight - 220, kColBlurple);
        drawText("LOGS DEL DAEMON / UI (Pulsa [OPTIONS] para cerrar)", 144, 126, kColYellow, fontTitle_);

        int ly = 174;
        const size_t nLogs = snap.recentLogs.size();
        const size_t first = nLogs > 32 ? (nLogs - 32) : 0;
        for (size_t i = first; i < nLogs && ly < kHeight - 140; ++i) {
            drawText(snap.recentLogs[i], 144, ly, kColText, fontSmall_, kWidth - 290);
            ly += 22;
        }
    }
}

void AppUi::render(const UiViewState& state, const AvatarCache* avatars) {
    if (!renderer_) {
        return;
    }

    const auto& snap = state.snapshot;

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

    // 1. Barra superior (72 px)
    drawRect(0, 0, kWidth, 72, kColHeader);
    if (logoTex_) {
        SDL_Rect logoDst { 20, 10, 52, 52 };
        SDL_RenderCopy(renderer_, logoTex_, nullptr, &logoDst);
    }
    drawText("PSCordia", 86, 18, kColText, fontTitle_);

    const std::string dmnText = state.daemonIsExternal
        ? "Daemon: 2do Plano"
        : (state.daemonConnected ? "Daemon: Embebido" : "Daemon: Desconectado");
    const SDL_Color dmnCol = state.daemonIsExternal
        ? kColGreen
        : (state.daemonConnected ? kColYellow : kColRed);
    drawRect(250, 20, 14, 14, dmnCol);
    drawText(dmnText, 272, 16, kColText, fontSmall_);

    const SDL_Color gwCol = (snap.gatewayStatus == ConnectionStatus::Connected)
        ? kColGreen
        : (snap.gatewayStatus == ConnectionStatus::Error ? kColRed : kColYellow);
    drawRect(470, 20, 14, 14, gwCol);
    drawText(std::string("Discord: ") + connectionStatusLabel(snap.gatewayStatus), 492, 16, kColText, fontSmall_);

    if (!snap.selfUser.username.empty()) {
        std::string who = snap.selfUser.globalName.empty() ? snap.selfUser.username : snap.selfUser.globalName;
        if (who.size() > 16) who = who.substr(0, 15) + ".";
        drawText("@" + who, 725, 16, kColMuted, fontSmall_);
    }

    const std::string controlsHint = (snap.voiceStatus != VoiceStatus::Disconnected)
        ? "[L1/R1] Panel  [X] Sel  [Tri] Mute  [Cuad] Streams  [L2] Vista Voz  [Circ] Salir  [OPT] Logs"
        : "[L1/R1] Panel  [X] Sel  [Tri] Mute  [Cuad] Stream  [R2] Go Live  [Circ] Salir  [OPT] Logs";
    drawText(controlsHint, 935, 16, kColMuted, fontSmall_);

    // 2. Columnas principales (y = 72..1080)
    constexpr int kTop = 72;
    constexpr int kRailW = 280;
    constexpr int kChanW = 380;
    constexpr int kChatX = kRailW + kChanW;
    constexpr int kChatW = kWidth - kChatX;

    drawRect(0, kTop, kRailW, kHeight - kTop, kColRail);
    drawRect(kRailW, kTop, kChanW, kHeight - kTop, kColSidebar);
    drawRect(kChatX, kTop, kChatW, kHeight - kTop, kColChat);

    // Servidores (Guilds)
    drawText("SERVIDORES", 20, kTop + 16, kColMuted, fontSmall_);
    if (state.activePane == UiPane::Guilds) {
        drawOutline(8, kTop + 8, kRailW - 16, kHeight - kTop - 16, kColBlurple);
    }

    int gy = kTop + 48;
    for (size_t i = 0; i < snap.guilds.size() && gy < kHeight - 50; ++i) {
        const bool isSel = (static_cast<int>(i) == state.selectedGuildIdx);
        const bool isActive = (snap.guilds[i].id == snap.activeGuildId);
        if (isSel || isActive) {
            drawRect(14, gy, kRailW - 28, 42, isSel ? kColBlurple : kColCard);
        }
        drawText(snap.guilds[i].name.substr(0, 24), 24, gy + 9, kColText, fontRegular_);
        gy += 48;
    }

    // Canales + Caja de Voz Persistente
    drawText("CANALES", kRailW + 20, kTop + 16, kColMuted, fontSmall_);
    if (state.activePane == UiPane::Channels) {
        drawOutline(kRailW + 8, kTop + 8, kChanW - 16, kHeight - kTop - 210, kColBlurple);
    }

    int cy = kTop + 48;
    for (size_t i = 0; i < snap.channels.size() && cy < kHeight - 230; ++i) {
        const auto& ch = snap.channels[i];
        const bool isSel = (static_cast<int>(i) == state.selectedChannelIdx);
        const bool isCurrent = (ch.id == snap.activeChannelId || ch.id == snap.voiceChannelId);
        if (isSel || isCurrent) {
            drawRect(kRailW + 14, cy, kChanW - 28, 38, isSel ? kColBlurple : kColCard);
        }
        const std::string prefix = ch.isVoiceLike() ? "[VOZ] " : "# ";
        drawText((prefix + ch.name).substr(0, 30), kRailW + 24, cy + 7, kColText, fontRegular_);
        cy += 42;
    }

    // Panel inferior de Voz Activa (sigue en segundo plano al abrir juegos)
    constexpr int kVoiceBoxY = kHeight - 196;
    drawRect(kRailW + 10, kVoiceBoxY, kChanW - 20, 184, kColCard);
    drawOutline(kRailW + 10, kVoiceBoxY, kChanW - 20, 184,
                snap.voiceStatus == VoiceStatus::Connected ? kColGreen : kColBorder);

    drawText(voiceStatusLabel(snap.voiceStatus), kRailW + 24, kVoiceBoxY + 12,
             snap.voiceStatus == VoiceStatus::Connected ? kColGreen : kColText, fontRegular_);

    if (!snap.voiceChannelName.empty()) {
        drawText("Canal: " + snap.voiceChannelName, kRailW + 24, kVoiceBoxY + 42, kColMuted, fontSmall_);
    }

    const std::string daveBadge = snap.daveEnabled
        ? (snap.daveActive ? "DAVE E2EE: Activo" : "DAVE E2EE: Listo")
        : "DAVE E2EE: Desactivado (build base)";
    drawText(daveBadge, kRailW + 24, kVoiceBoxY + 66, snap.daveActive ? kColGreen : kColYellow, fontSmall_);

    drawText(snap.micMuted ? "MICRO: MUTEADO [Triangulo]" : "MICRO: ACTIVO [Triangulo]",
             kRailW + 24, kVoiceBoxY + 92, snap.micMuted ? kColRed : kColText, fontSmall_);

    // Medidor RMS del micrófono
    drawRect(kRailW + 24, kVoiceBoxY + 120, kChanW - 68, 10, kColRail);
    const int meterW = static_cast<int>(std::min(1.0f, snap.micRms * 12.0f) * (kChanW - 68));
    if (meterW > 0 && !snap.micMuted) {
        drawRect(kRailW + 24, kVoiceBoxY + 120, meterW, 10, kColGreen);
    }

    std::string spkLine = "Hablando: ";
    int spkCount = 0;
    for (const auto& sp : snap.speakers) {
        if (sp.speaking) {
            if (spkCount > 0) spkLine += ", ";
            spkLine += sp.displayName;
            ++spkCount;
        }
    }
    if (spkCount == 0) spkLine += "-";
    drawText(spkLine, kRailW + 24, kVoiceBoxY + 136, kColMuted, fontSmall_, kChanW - 48);

    if (snap.streamStatus == StreamStatus::Broadcasting) {
        drawText("GO LIVE: EN VIVO 720p [R2 parar]", kRailW + 24, kVoiceBoxY + 160, kColRed, fontSmall_, kChanW - 48);
    } else if (snap.streamStatus == StreamStatus::Connecting || snap.streamStatus == StreamStatus::Watching) {
        drawText(std::string(streamStatusLabel(snap.streamStatus)) + " [Cuadrado]", kRailW + 24, kVoiceBoxY + 160, kColBlurple, fontSmall_, kChanW - 48);
    } else if (!snap.availableStreams.empty()) {
        drawText("Stream: @" + snap.availableStreams[0].username + " [Cuadrado ver]", kRailW + 24, kVoiceBoxY + 160, kColGreen, fontSmall_, kChanW - 48);
    } else if (snap.voiceStatus == VoiceStatus::Connected) {
        drawText("Transmitir juego: [R2] Go Live", kRailW + 24, kVoiceBoxY + 160, kColMuted, fontSmall_, kChanW - 48);
    }

    // Área de Chat
    if (state.activePane == UiPane::Messages) {
        drawOutline(kChatX + 8, kTop + 8, kChatW - 16, kHeight - kTop - 16, kColBlurple);
    }

    if (!state.daemonConnected) {
        drawRect(kChatX + 40, kTop + 40, kChatW - 80, 140, kColCard);
        drawOutline(kChatX + 40, kTop + 40, kChatW - 80, 140, kColYellow);
        drawText("Esperando al daemon en segundo plano (pscordiad) en 127.0.0.1:41907...",
                 kChatX + 60, kTop + 60, kColYellow, fontTitle_);
        drawText("Carga dist/pscordiad.elf via GoldHEN Payload Loader (/data/payloads/) para mantener la voz activa incluso mientras juegas.",
                 kChatX + 60, kTop + 104, kColText, fontRegular_, kChatW - 120);
    } else if (!snap.configLoaded && !snap.configError.empty()) {
        drawRect(kChatX + 40, kTop + 40, kChatW - 80, 120, kColCard);
        drawOutline(kChatX + 40, kTop + 40, kChatW - 80, 120, kColRed);
        drawText("Error de configuracion: " + snap.configError,
                 kChatX + 60, kTop + 64, kColRed, fontRegular_, kChatW - 120);
    } else if (!snap.messages.empty()) {
        int my = kHeight - 130;
        const int total = static_cast<int>(snap.messages.size());
        const int startIdx = std::max(0, std::min(total - 1, total - 1 - state.messageScrollOffset));
        for (int i = startIdx; i >= 0 && my > kTop + 30; --i) {
            const auto& msg = snap.messages[static_cast<size_t>(i)];
            const std::string line = msg.authorName + ": " + msg.content;
            my -= 52;
            drawText(line, kChatX + 26, my, kColText, fontRegular_, kChatW - 60);
        }
    } else {
        drawText("Selecciona un servidor y un canal con el D-Pad + [X]",
                 kChatX + 40, kTop + 48, kColMuted, fontRegular_);
    }

    // Barra inferior de escritura (IME PS4)
    drawRect(kChatX + 20, kHeight - 74, kChatW - 40, 52, kColCard);
    drawOutline(kChatX + 20, kHeight - 74, kChatW - 40, 52, kColBorder);
    drawText("Pulsa [X] para abrir el teclado nativo de PS4 y enviar un mensaje",
             kChatX + 38, kHeight - 59, kColMuted, fontRegular_);

    if (!state.bannerError.empty()) {
        drawRect(kChatX + 20, kTop + 16, kChatW - 40, 40, kColRed);
        drawText(state.bannerError, kChatX + 34, kTop + 24, kColText, fontSmall_);
    }

    renderOverlays(state);
    SDL_RenderPresent(renderer_);
}

}  // namespace pscordia
