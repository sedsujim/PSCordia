#include "pscordia/ui/app_ui.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace pscordia {

namespace {

// Official Discord Desktop Dark Theme Palette (1:1 RGB)
constexpr SDL_Color kColRail        { 30, 31, 34, 255 };    // #1e1f22 (Far-left server rail)
constexpr SDL_Color kColSidebar     { 43, 45, 49, 255 };    // #2b2d31 (Channels / DMs sidebar)
constexpr SDL_Color kColUserBar     { 35, 36, 40, 255 };    // #232428 (Bottom user & voice dock)
constexpr SDL_Color kColChat        { 49, 51, 56, 255 };    // #313338 (Main chat canvas)
constexpr SDL_Color kColInput       { 56, 58, 64, 255 };    // #383a40 (Message input box)
constexpr SDL_Color kColHover       { 64, 66, 73, 255 };    // #404249 (Selected/hovered channel pill)
constexpr SDL_Color kColModalBg     { 43, 45, 49, 255 };    // #2b2d31 (Discord modal surface)
constexpr SDL_Color kColCard        { 35, 36, 40, 255 };    // #232428 (Inner card)
constexpr SDL_Color kColStageBg     { 20, 21, 24, 255 };    // #141518 (Voice Stage dark backdrop)
constexpr SDL_Color kColStageCard   { 35, 36, 40, 255 };    // #232428 (Voice Stage tile)
constexpr SDL_Color kColDivider     { 59, 61, 68, 255 };    // #3b3d44 (Subtle divider)
constexpr SDL_Color kColHairline    { 31, 32, 35, 255 };    // #1f2023 (Header shadow line)

constexpr SDL_Color kColBlurple     { 88, 101, 242, 255 };  // #5865f2
constexpr SDL_Color kColBlurpleSoft { 55, 62, 118, 255 };
constexpr SDL_Color kColGreen       { 35, 165, 90, 255 };   // #23a55a
constexpr SDL_Color kColGreenSoft   { 28, 68, 46, 255 };
constexpr SDL_Color kColRed         { 218, 55, 60, 255 };   // #da373c
constexpr SDL_Color kColRedSoft     { 82, 30, 34, 255 };
constexpr SDL_Color kColYellow      { 240, 178, 50, 255 };  // #f0b232
constexpr SDL_Color kColYellowSoft  { 72, 57, 25, 255 };

constexpr SDL_Color kColText        { 242, 243, 245, 255 }; // #f2f3f5
constexpr SDL_Color kColBody        { 219, 222, 225, 255 }; // #dbdee1
constexpr SDL_Color kColMuted       { 148, 155, 164, 255 }; // #949ba4
constexpr SDL_Color kColSubtle      { 114, 118, 125, 255 }; // #72767d
constexpr SDL_Color kColAccentText  { 181, 189, 255, 255 };

inline const char* tr(bool es, const char* enText, const char* esText) {
    return es ? esText : enText;
}

inline float lerpF(float a, float b, float t) {
    return a + (b - a) * t;
}

inline Uint8 scaleAlpha(Uint8 baseAlpha, float factor) {
    const float v = std::max(0.0f, std::min(255.0f, static_cast<float>(baseAlpha) * factor));
    return static_cast<Uint8>(v);
}

inline SDL_Color withAlpha(SDL_Color c, float factor) {
    c.a = scaleAlpha(c.a, factor);
    return c;
}

const char* localizedConnStatus(ConnectionStatus st, bool es) {
    switch (st) {
        case ConnectionStatus::Disconnected: return tr(es, "Offline", "Desconectado");
        case ConnectionStatus::Connecting:   return tr(es, "Connecting...", "Conectando...");
        case ConnectionStatus::Connected:    return tr(es, "Online", "En linea");
        case ConnectionStatus::Reconnecting: return tr(es, "Reconnecting...", "Reconectando...");
        case ConnectionStatus::Error:        return tr(es, "Auth Error", "Error Auth");
    }
    return tr(es, "Offline", "Desconectado");
}

const char* localizedVoiceStatus(VoiceStatus st, bool es) {
    switch (st) {
        case VoiceStatus::Disconnected: return tr(es, "Voice Idle", "Voz inactiva");
        case VoiceStatus::Connecting:   return tr(es, "Joining Voice...", "Conectando voz...");
        case VoiceStatus::Handshaking:  return tr(es, "DAVE / UDP...", "Negociando DAVE...");
        case VoiceStatus::Connected:    return tr(es, "Voice Connected", "Voz Conectada");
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
    static constexpr SDL_Color kPalette[8] {
        { 88, 101, 242, 255 },  // Blurple
        { 35, 165, 90, 255 },   // Green
        { 235, 69, 158, 255 },  // Fuchsia
        { 230, 126, 34, 255 },  // Orange
        { 26, 188, 156, 255 },  // Teal
        { 240, 178, 50, 255 },  // Gold
        { 155, 89, 182, 255 },  // Purple
        { 52, 152, 219, 255 }   // Sky Blue
    };
    size_t h = 0;
    for (unsigned char c : uid) {
        h = h * 33u + c;
    }
    return kPalette[h % 8];
}

std::string guildInitials(const std::string& name) {
    std::string out;
    bool nextWord = true;
    for (unsigned char c : name) {
        if (std::isspace(c) || c == '-' || c == '_' || c == '/') {
            nextWord = true;
            continue;
        }
        if (nextWord && std::isalnum(c)) {
            out.push_back(static_cast<char>(std::toupper(c)));
            nextWord = false;
            if (out.size() == 2) {
                break;
            }
        }
    }
    if (out.empty()) {
        for (unsigned char c : name) {
            if (std::isalnum(c)) {
                out.push_back(static_cast<char>(std::toupper(c)));
                if (out.size() == 2) break;
            }
        }
    }
    return out.empty() ? std::string("S") : out;
}

std::string cleanDiscordTextForFont(const std::string& raw,
                                      const std::vector<Channel>* channels = nullptr) {
    // 1) Replace Discord custom emojis (<a:name:123> / <:name:123>) and channel mentions (<#123>)
    std::string expanded;
    expanded.reserve(raw.size());
    for (size_t i = 0; i < raw.size();) {
        if (raw[i] == '<' && i + 3 < raw.size()) {
            const size_t close = raw.find('>', i + 1);
            if (close != std::string::npos && (close - i) <= 64) {
                const std::string inner = raw.substr(i + 1, close - i - 1);
                if (inner.rfind(":", 0) == 0 || inner.rfind("a:", 0) == 0) {
                    const size_t p1 = inner.find(':');
                    const size_t p2 = (p1 != std::string::npos) ? inner.find(':', p1 + 1) : std::string::npos;
                    if (p2 != std::string::npos && p2 > p1 + 1) {
                        expanded += ":" + inner.substr(p1 + 1, p2 - p1 - 1) + ":";
                        i = close + 1;
                        continue;
                    }
                } else if (inner.size() > 1 && inner[0] == '#') {
                    const std::string cid = inner.substr(1);
                    std::string resolved = "#channel";
                    if (channels) {
                        for (const auto& ch : *channels) {
                            if (ch.id == cid && !ch.name.empty()) {
                                resolved = "#" + ch.name;
                                break;
                            }
                        }
                    }
                    expanded += resolved;
                    i = close + 1;
                    continue;
                }
            }
        }
        expanded.push_back(raw[i++]);
    }

    // 2) Strip 4-byte Unicode emoji (U+10000+) & U+FE0F / U+200D that DejaVuSans renders as tofu boxes
    std::string out;
    out.reserve(expanded.size());
    for (size_t i = 0; i < expanded.size();) {
        const uint8_t c = static_cast<uint8_t>(expanded[i]);
        if (c < 0x80u) {
            out.push_back(static_cast<char>(c));
            ++i;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < expanded.size()) {
            out.push_back(expanded[i]);
            out.push_back(expanded[i + 1]);
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < expanded.size()) {
            const uint32_t cp = ((static_cast<uint32_t>(c) & 0x0Fu) << 12) |
                                ((static_cast<uint32_t>(static_cast<uint8_t>(expanded[i + 1])) & 0x3Fu) << 6) |
                                (static_cast<uint32_t>(static_cast<uint8_t>(expanded[i + 2])) & 0x3Fu);
            if (cp == 0x200Du || (cp >= 0xFE00u && cp <= 0xFE0Fu) ||
                (cp >= 0x2600u && cp <= 0x27BFu)) {
                i += 3;
            } else {
                out.push_back(expanded[i]);
                out.push_back(expanded[i + 1]);
                out.push_back(expanded[i + 2]);
                i += 3;
            }
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < expanded.size()) {
            i += 4;
        } else {
            ++i;
        }
    }
    return out;
}

std::string formatShortTime(const std::string& isoTs) {
    // ISO-8601 "2026-12-22T23:14:05.123000+00:00" -> "23:14"
    const size_t tPos = isoTs.find('T');
    if (tPos != std::string::npos && tPos + 6 <= isoTs.size()) {
        return isoTs.substr(tPos + 1, 5);
    }
    return {};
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

    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);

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

    PSC_LOG_INFO("UI", "SDL2 1080p Discord UI ready");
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
    if (!renderer_ || w <= 0 || h <= 0) return;
    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    SDL_Rect r { x, y, w, h };
    SDL_RenderFillRect(renderer_, &r);
}

void AppUi::drawRoundedRect(int x, int y, int w, int h, int radius, SDL_Color color) {
    if (!renderer_ || w <= 0 || h <= 0) return;
    const int r = std::max(0, std::min(radius, std::min(w, h) / 2));
    if (r <= 1) {
        drawRect(x, y, w, h, color);
        return;
    }

    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    // Center band
    if (h > 2 * r) {
        SDL_Rect mid { x, y + r, w, h - 2 * r };
        SDL_RenderFillRect(renderer_, &mid);
    }
    // Rounded top & bottom caps via scanlines
    const int r2 = r * r;
    for (int dy = 0; dy < r; ++dy) {
        const int distY = r - dy;
        const int dx = static_cast<int>(std::sqrt(static_cast<double>(r2 - distY * distY)) + 0.5);
        const int inset = r - dx;
        const int lineW = w - 2 * inset;
        if (lineW > 0) {
            SDL_RenderDrawLine(renderer_, x + inset, y + dy, x + inset + lineW - 1, y + dy);
            SDL_RenderDrawLine(renderer_, x + inset, y + h - 1 - dy, x + inset + lineW - 1, y + h - 1 - dy);
        }
    }
}

void AppUi::drawRoundedOutline(int x, int y, int w, int h, int radius, SDL_Color color) {
    if (!renderer_ || w <= 1 || h <= 1) return;
    const int r = std::max(0, std::min(radius, std::min(w, h) / 2));
    if (r <= 1) {
        drawOutline(x, y, w, h, color);
        return;
    }
    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    // Straight edges
    SDL_RenderDrawLine(renderer_, x + r, y, x + w - 1 - r, y);
    SDL_RenderDrawLine(renderer_, x + r, y + h - 1, x + w - 1 - r, y + h - 1);
    SDL_RenderDrawLine(renderer_, x, y + r, x, y + h - 1 - r);
    SDL_RenderDrawLine(renderer_, x + w - 1, y + r, x + w - 1, y + h - 1 - r);
    // Corner arcs
    const int r2 = r * r;
    for (int dy = 0; dy <= r; ++dy) {
        const int distY = r - dy;
        const int dx = static_cast<int>(std::sqrt(static_cast<double>(r2 - distY * distY)) + 0.5);
        const int inset = r - dx;
        SDL_RenderDrawPoint(renderer_, x + inset, y + dy);
        SDL_RenderDrawPoint(renderer_, x + w - 1 - inset, y + dy);
        SDL_RenderDrawPoint(renderer_, x + inset, y + h - 1 - dy);
        SDL_RenderDrawPoint(renderer_, x + w - 1 - inset, y + h - 1 - dy);
    }
}

void AppUi::drawOutline(int x, int y, int w, int h, SDL_Color color) {
    if (!renderer_ || w <= 0 || h <= 0) return;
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
    if (!renderer_ || radius <= 0) return;
    SDL_SetRenderDrawColor(renderer_, color.r, color.g, color.b, color.a);
    const int r2 = radius * radius;
    for (int dy = -radius; dy <= radius; ++dy) {
        const int span = static_cast<int>(std::sqrt(static_cast<double>(r2 - dy * dy)) + 0.5);
        SDL_RenderDrawLine(renderer_, cx - span, cy + dy, cx + span, cy + dy);
    }
}

void AppUi::drawBadge(int x, int y, int w, int h, SDL_Color bg, SDL_Color border,
                      const std::string& label, SDL_Color fg) {
    drawRoundedRect(x, y, w, h, h / 2, bg);
    drawRoundedOutline(x, y, w, h, h / 2, border);
    drawText(label, x + 13, y + (h - 20) / 2, fg, fontSmall_, std::max(1, w - 22));
}

int AppUi::measureTextWidth(const std::string& text, TTF_Font* font) {
    if (!font || text.empty()) return 0;
    int w = 0, h = 0;
    if (TTF_SizeUTF8(font, text.c_str(), &w, &h) == 0) {
        return w;
    }
    return static_cast<int>(text.size()) * 10;
}

void AppUi::drawText(const std::string& text, int x, int y, SDL_Color color, TTF_Font* font, int maxW) {
    if (!font || text.empty() || !renderer_) return;
    SDL_Surface* surf = (maxW > 0)
        ? TTF_RenderUTF8_Blended_Wrapped(font, text.c_str(), color, static_cast<Uint32>(maxW))
        : TTF_RenderUTF8_Blended(font, text.c_str(), color);
    if (!surf) return;
    SDL_Texture* tex = SDL_CreateTextureFromSurface(renderer_, surf);
    if (tex) {
        SDL_SetTextureAlphaMod(tex, color.a);
        SDL_Rect dst { x, y, surf->w, surf->h };
        SDL_RenderCopy(renderer_, tex, nullptr, &dst);
        SDL_DestroyTexture(tex);
    }
    SDL_FreeSurface(surf);
}

void AppUi::updateVideoFrame(const Yuv420Frame& frame) {
    if (!renderer_ || frame.width == 0 || frame.height == 0) return;
    const int w = static_cast<int>(frame.width);
    const int h = static_cast<int>(frame.height);
    if (!videoTex_ || videoTexW_ != w || videoTexH_ != h) {
        if (videoTex_) {
            SDL_DestroyTexture(videoTex_);
            videoTex_ = nullptr;
        }
        videoTex_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_IYUV, SDL_TEXTUREACCESS_STREAMING, w, h);
        videoTexW_ = w;
        videoTexH_ = h;
    }
    if (videoTex_) {
        SDL_UpdateYUVTexture(videoTex_, nullptr,
                             frame.y.data(), w,
                             frame.u.data(), w / 2,
                             frame.v.data(), w / 2);
    }
}

void AppUi::renderSpotlight(const UiViewState& state) {
    const auto& snap = state.snapshot;
    const bool es = state.uiSpanish;

    SDL_SetRenderDrawColor(renderer_, 8, 9, 12, 255);
    SDL_RenderClear(renderer_);

    if (state.watchingVideo && videoTex_ && videoTexW_ > 0 && videoTexH_ > 0) {
        const float scale = std::min(static_cast<float>(kWidth) / static_cast<float>(videoTexW_),
                                     static_cast<float>(kHeight) / static_cast<float>(videoTexH_));
        const int dstW = static_cast<int>(static_cast<float>(videoTexW_) * scale);
        const int dstH = static_cast<int>(static_cast<float>(videoTexH_) * scale);
        SDL_Rect dst { (kWidth - dstW) / 2, (kHeight - dstH) / 2, dstW, dstH };
        SDL_RenderCopy(renderer_, videoTex_, nullptr, &dst);
    } else {
        drawRoundedRect(540, 410, 840, 220, 18, kColModalBg);
        drawRoundedOutline(540, 410, 840, 220, 18, kColBlurple);
        drawText(tr(es, "Connecting to Discord Go Live Stream...", "Conectando al Stream Go Live de Discord..."),
                 610, 468, kColText, fontTitle_);
        const std::string sub = snap.activeStreamLabel.empty()
            ? tr(es, "Waiting for H.264 keyframes over UDP/DAVE...", "Esperando keyframes H.264 sobre UDP/DAVE...")
            : (std::string(tr(es, "Stream: @", "Stream: @")) + snap.activeStreamLabel);
        drawText(sub, 610, 524, kColMuted, fontRegular_);
    }

    drawRect(0, 0, kWidth, 56, SDL_Color{10, 12, 16, 185});
    drawBadge(24, 12, 108, 32, kColRed, kColRed, "LIVE", kColText);
    const std::string who = snap.activeStreamLabel.empty() ? "Stream" : ("@" + snap.activeStreamLabel);
    drawText(who + (state.watchingVideo
                        ? ("  (" + std::to_string(state.videoW) + "x" + std::to_string(state.videoH) + ")")
                        : ""),
             148, 16, kColText, fontRegular_);

    drawBadge(kWidth - 260, 12, 236, 32,
              snap.micMuted ? kColRedSoft : kColGreenSoft,
              snap.micMuted ? kColRed : kColGreen,
              snap.micMuted ? tr(es, "MIC: MUTED [Sq]", "MICRO: MUTEADO [Cuad]")
                            : tr(es, "MIC: LIVE [Sq]", "MICRO: ACTIVO [Cuad]"),
              snap.micMuted ? kColRed : kColGreen);

    drawRect(0, kHeight - 46, kWidth, 46, SDL_Color{10, 12, 16, 185});
    drawText(tr(es, "[Circle] Back to Stage Grid   |   [Square] Mute Mic   |   [Triangle] Stop Watching",
                "[Circulo] Volver al Stage Grid   |   [Cuadrado] Mutear Micro   |   [Triangulo] Dejar de ver"),
             30, kHeight - 33, kColMuted, fontSmall_);

    SDL_RenderPresent(renderer_);
}

void AppUi::renderVoiceStageGrid(const UiViewState& state, const AvatarCache* avatars) {
    const auto& snap = state.snapshot;
    const bool es = state.uiSpanish;

    SDL_SetRenderDrawColor(renderer_, kColStageBg.r, kColStageBg.g, kColStageBg.b, 255);
    SDL_RenderClear(renderer_);

    // Header
    drawRect(0, 0, kWidth, 72, kColRail);
    drawRect(0, 71, kWidth, 1, kColHairline);
    if (logoTex_) {
        SDL_Rect logoDst { 24, 14, 44, 44 };
        SDL_RenderCopy(renderer_, logoTex_, nullptr, &logoDst);
    }
    const std::string title = snap.voiceChannelName.empty()
        ? tr(es, "Voice Channel", "Canal de Voz")
        : snap.voiceChannelName;
    drawText(title, 84, 19, kColText, fontTitle_, 520);

    drawBadge(640, 20, 176, 32,
              snap.daveActive ? kColGreenSoft : kColYellowSoft,
              snap.daveActive ? kColGreen : kColYellow,
              snap.daveActive ? "DAVE E2EE: ON" : "DAVE: READY",
              snap.daveActive ? kColGreen : kColYellow);
    drawBadge(832, 20, 196, 32,
              state.daemonIsExternal ? kColGreenSoft : kColBlurpleSoft,
              state.daemonIsExternal ? kColGreen : kColBlurple,
              state.daemonIsExternal ? tr(es, "Background Daemon", "Daemon 2do Plano")
                                     : tr(es, "Embedded Mode", "Modo Embebido"),
              state.daemonIsExternal ? kColGreen : kColAccentText);

    // Smoothed TX/RX live audio meters
    drawText("TX", 1180, 25, kColMuted, fontSmall_);
    drawRoundedRect(1214, 29, 130, 12, 6, kColCard);
    const int txW = static_cast<int>(std::min(1.0f, smoothMicRms_ * 12.0f) * 130.0f);
    if (txW > 0 && !snap.micMuted) {
        drawRoundedRect(1214, 29, std::max(10, txW), 12, 6, kColGreen);
    }

    drawText("RX", 1370, 25, kColMuted, fontSmall_);
    drawRoundedRect(1404, 29, 130, 12, 6, kColCard);
    const int rxW = static_cast<int>(std::min(1.0f, smoothRxRms_ * 8.0f) * 130.0f);
    if (rxW > 0) {
        drawRoundedRect(1404, 29, std::max(10, rxW), 12, 6, kColBlurple);
    }

    drawBadge(1564, 20, 166, 32, kColHover, kColDivider,
              tr(es, "[L2] Chat View", "[L2] Vista Chat"), kColText);
    drawBadge(1744, 20, 150, 32, kColHover, kColDivider,
              tr(es, "[L3] Settings", "[L3] Ajustes"), kColText);

    // 3x2 Participant Cards with rounded corners & pulsing speaking glow
    const int totalPeers = static_cast<int>(snap.speakers.size());
    constexpr int kCols = 3;
    constexpr int kPerPage = 6;
    const int page = (totalPeers > 0) ? (std::max(0, state.selectedParticipantIdx) / kPerPage) : 0;
    const int startIdx = page * kPerPage;

    constexpr int kPadX = 48;
    constexpr int kGap = 24;
    constexpr int kCardW = (kWidth - kPadX * 2 - kGap * (kCols - 1)) / kCols;
    constexpr int kCardH = 384;
    constexpr int kGridTop = 104;

    if (totalPeers == 0) {
        drawRoundedRect(540, 380, 840, 220, 18, kColStageCard);
        drawRoundedOutline(540, 380, 840, 220, 18, kColDivider);
        drawText(tr(es, "Connected to Voice Channel", "Conectado al Canal de Voz"),
                 660, 446, kColText, fontTitle_);
        drawText(tr(es, "Waiting for participants... Press [L2] to return to Chat.",
                    "Esperando participantes... Pulsa [L2] para volver al Chat."),
                 610, 504, kColMuted, fontRegular_);
    } else {
        for (int slot = 0; slot < kPerPage && (startIdx + slot) < totalPeers; ++slot) {
            const int idx = startIdx + slot;
            const auto& sp = snap.speakers[static_cast<size_t>(idx)];
            const int col = slot % kCols;
            const int row = slot / kCols;
            const int cx = kPadX + col * (kCardW + kGap);
            const int cy = kGridTop + row * (kCardH + kGap);
            const bool isSel = (idx == state.selectedParticipantIdx);
            const bool isSelf = (!snap.selfUser.id.empty() && sp.userId == snap.selfUser.id);

            drawRoundedRect(cx, cy, kCardW, kCardH, 18, isSel ? kColSidebar : kColStageCard);
            if (sp.speaking) {
                drawRoundedOutline(cx, cy, kCardW, kCardH, 18, kColGreen);
                drawRoundedOutline(cx + 1, cy + 1, kCardW - 2, kCardH - 2, 17, kColGreen);
            } else if (isSel) {
                drawRoundedOutline(cx, cy, kCardW, kCardH, 18, kColBlurple);
                drawRoundedOutline(cx + 1, cy + 1, kCardW - 2, kCardH - 2, 17, kColBlurple);
            } else {
                drawRoundedOutline(cx, cy, kCardW, kCardH, 18, kColDivider);
            }

            // Circular Avatar with animated speaking ring
            const int avCenterX = cx + kCardW / 2;
            const int avCenterY = cy + 138;
            constexpr int kAvRadius = 64;
            if (sp.speaking) {
                const float pulse = 0.5f + 0.5f * std::sin(animTime_ * 8.0f);
                const int pulseR = kAvRadius + 8 + static_cast<int>(pulse * 7.0f);
                drawFilledCircle(avCenterX, avCenterY, pulseR,
                                 SDL_Color{35, 165, 90, static_cast<Uint8>(70 + pulse * 60)});
                drawFilledCircle(avCenterX, avCenterY, kAvRadius + 6, kColGreen);
            } else if (isSel) {
                drawFilledCircle(avCenterX, avCenterY, kAvRadius + 4, kColBlurple);
            }

            SDL_Texture* avTex = avatars ? avatars->get(sp.userId) : nullptr;
            if (avTex) {
                SDL_Rect avDst { avCenterX - kAvRadius, avCenterY - kAvRadius, kAvRadius * 2, kAvRadius * 2 };
                SDL_RenderCopy(renderer_, avTex, nullptr, &avDst);
            } else {
                drawFilledCircle(avCenterX, avCenterY, kAvRadius, avatarColorForId(sp.userId));
                std::string initial = sp.displayName.empty() ? "?" : sp.displayName.substr(0, 1);
                initial[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(initial[0])));
                drawText(initial, avCenterX - 9, avCenterY - 15, kColText, fontTitle_);
            }

            // LIVE badge
            if (sp.selfStream) {
                drawBadge(cx + kCardW - 122, cy + 16, 102, 30, kColRed, kColRed, "LIVE [X]", kColText);
            }
            if (isSelf) {
                drawBadge(cx + 18, cy + 16, 86, 30, kColBlurpleSoft, kColBlurple, tr(es, "YOU", "TU"), kColAccentText);
            }

            // Name & Volume
            std::string nameStr = sp.displayName.empty() ? sp.userId : sp.displayName;
            if (nameStr.size() > 24) nameStr = nameStr.substr(0, 23) + ".";
            const int nameW = measureTextWidth(nameStr, fontRegular_);
            drawText(nameStr, cx + std::max(20, (kCardW - nameW) / 2), cy + 226, kColText, fontRegular_, kCardW - 40);

            if (sp.localMuted || sp.selfMute) {
                drawBadge(cx + (kCardW - 150) / 2, cy + 266, 150, 30,
                          kColRedSoft, kColRed,
                          sp.localMuted ? tr(es, "LOCAL MUTE", "MUTE LOCAL")
                                        : tr(es, "MIC MUTED", "SILENCIADO"),
                          kColRed);
            } else if (sp.speaking) {
                drawBadge(cx + (kCardW - 134) / 2, cy + 266, 134, 30,
                          kColGreenSoft, kColGreen, tr(es, "SPEAKING", "HABLANDO"), kColGreen);
            }

            if (!isSelf) {
                const int barX = cx + 44;
                const int barY = cy + 328;
                const int barW = kCardW - 88;
                drawRoundedRect(barX, barY, barW, 10, 5, kColRail);
                const int fillW = static_cast<int>((static_cast<float>(std::max(0, std::min(200, sp.localVolume))) / 200.0f) * barW);
                if (fillW > 0) {
                    drawRoundedRect(barX, barY, std::max(8, fillW), 10, 5,
                                    sp.localMuted ? kColRed : kColBlurple);
                }
                drawText(std::string(tr(es, "Vol: ", "Vol: ")) + std::to_string(sp.localVolume) + "% [L1/R1]",
                         barX, barY - 24, kColMuted, fontSmall_);
            }
        }
    }

    // Bottom Dock
    drawRect(0, kHeight - 86, kWidth, 86, kColRail);
    drawRect(0, kHeight - 86, kWidth, 1, kColHairline);
    drawBadge(28, kHeight - 66, 224, 44,
              snap.micMuted ? kColRedSoft : kColGreenSoft,
              snap.micMuted ? kColRed : kColGreen,
              snap.micMuted ? tr(es, "MIC MUTED [Square]", "MICRO MUTEADO [Cuad]")
                            : tr(es, "MIC LIVE [Square]", "MICRO ACTIVO [Cuad]"),
              snap.micMuted ? kColRed : kColGreen);

    drawText(tr(es, "[D-Pad] Select   |   [L1/R1] User Vol   |   [Tri] Mute User   |   [X] Watch Stream   |   [R2] Go Live   |   [L2] Chat   |   [Circle] Leave Voice",
                "[D-Pad] Elegir   |   [L1/R1] Vol Usuario   |   [Tri] Mute Usuario   |   [X] Ver Stream   |   [R2] Go Live   |   [L2] Chat   |   [Circulo] Salir Voz"),
             280, kHeight - 54, kColMuted, fontSmall_, kWidth - 310);

    renderOverlays(state);
    SDL_RenderPresent(renderer_);
}

void AppUi::renderSettingsOverlay(const UiViewState& state) {
    const bool es = state.uiSpanish;
    const float f = overlayFade_;
    const int slideY = static_cast<int>((1.0f - f) * 18.0f);

    drawRect(0, 0, kWidth, kHeight, SDL_Color{10, 11, 14, scaleAlpha(195, f)});

    constexpr int kBoxX = 410;
    const int kBoxY = 104 + slideY;
    constexpr int kBoxW = 1100;
    constexpr int kBoxH = 872;

    drawRoundedRect(kBoxX, kBoxY, kBoxW, kBoxH, 16, withAlpha(kColModalBg, f));
    drawRoundedOutline(kBoxX, kBoxY, kBoxW, kBoxH, 16, withAlpha(kColBlurple, f));

    drawText(tr(es, "USER SETTINGS", "AJUSTES DE USUARIO"), kBoxX + 42, kBoxY + 26, withAlpha(kColText, f), fontTitle_);
    drawText(tr(es, "Saved to /data/pscordia/config.json and applied live",
                "Guardado en /data/pscordia/config.json y aplicado al instante"),
             kBoxX + 42, kBoxY + 62, withAlpha(kColMuted, f), fontSmall_, kBoxW - 84);
    drawRect(kBoxX + 42, kBoxY + 92, kBoxW - 84, 1, withAlpha(kColDivider, f));

    struct SettingRow {
        const char* labelEn;
        const char* labelEs;
        std::string value;
        int style;  // 0=normal, 1=login/green, 2=save/blurple, 3=daemon/amber
    };

    const SettingRow rows[7] = {
        { "Interface Language", "Idioma de la Interfaz",
          es ? "Espanol (ES)" : "English (EN)", 0 },
        { "Voice Stage Grid (Auto-Open)", "Voice Stage Grid (Abrir automatico)",
          state.autoOpenStage ? tr(es, "ON (Show Grid on Join)", "SI (Mostrar Grid al entrar)")
                              : tr(es, "OFF (Stay in Chat)", "NO (Quedarse en Chat)"),
          0 },
        { "PS4 Audio Output Port", "Puerto de Salida de Audio PS4",
          portDisplayLabel(state.audioOutputPort), 0 },
        { "Start Microphone Muted", "Iniciar Microfono Silenciado",
          state.startMuted ? tr(es, "ON", "SI") : tr(es, "OFF", "NO"), 0 },
        { "Discord Account Login (Email / Wi-Fi QR)", "Iniciar sesion Discord (Correo / Wi-Fi QR)",
          tr(es, "Press [X]", "Pulsa [X]"), 1 },
        { "Background Daemon (PSCD00002)", "Daemon 2do Plano (PSCD00002)",
          state.daemonIsExternal
              ? tr(es, "Active — [X] Update", "Activo — [X] Actualizar")
              : tr(es, "[X] Install (GoldHEN FTP)", "[X] Instalar (FTP GoldHEN)"),
          3 },
        { "Save & Apply Settings", "Guardar y Aplicar Ajustes",
          tr(es, "Press [X]", "Pulsa [X]"), 2 }
    };

    int ry = kBoxY + 112;
    for (int i = 0; i < 7; ++i) {
        const bool isSel = (state.selectedSettingIdx == i);
        const int rowH = (rows[i].style != 0) ? 62 : 66;
        SDL_Color bg = isSel ? kColHover : kColCard;
        SDL_Color borderCol = isSel ? kColBlurple : kColDivider;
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

        drawRoundedRect(kBoxX + 42, ry, kBoxW - 84, rowH, 10, withAlpha(bg, f));
        drawRoundedOutline(kBoxX + 42, ry, kBoxW - 84, rowH, 10, withAlpha(borderCol, f));

        const SDL_Color fg = (rows[i].style == 3 && isSel) ? SDL_Color{18, 19, 22, 255} : kColText;
        const SDL_Color valFg = (rows[i].style == 3 && isSel)
            ? SDL_Color{18, 19, 22, 255}
            : ((rows[i].style != 0) ? kColText : kColAccentText);

        drawText(tr(es, rows[i].labelEn, rows[i].labelEs),
                 kBoxX + 66, ry + (rowH - 22) / 2, withAlpha(fg, f), fontRegular_, 550);
        drawText(rows[i].value,
                 kBoxX + 630, ry + (rowH - 22) / 2, withAlpha(valFg, f), fontRegular_, 390);
        ry += rowH + 12;
    }

    if (!state.settingsNotice.empty()) {
        drawRoundedRect(kBoxX + 42, kBoxY + kBoxH - 102, kBoxW - 84, 42, 8, withAlpha(kColGreenSoft, f));
        drawText(state.settingsNotice, kBoxX + 58, kBoxY + kBoxH - 92, withAlpha(kColGreen, f), fontSmall_, kBoxW - 116);
    }

    drawText(tr(es, "[Up/Down] Select   |   [Left/Right or X] Change / Action   |   [Circle / L3] Close",
                "[Arriba/Abajo] Elegir   |   [Izq/Der o X] Cambiar / Accion   |   [Circulo / L3] Cerrar"),
             kBoxX + 42, kBoxY + kBoxH - 42, withAlpha(kColSubtle, f), fontSmall_, kBoxW - 84);
}

void AppUi::renderQrLoginOverlay(const UiViewState& state) {
    const bool es = state.uiSpanish;
    const auto& qa = state.qrAuth;
    const float f = overlayFade_;
    const int slideY = static_cast<int>((1.0f - f) * 20.0f);

    drawRect(0, 0, kWidth, kHeight, SDL_Color{12, 13, 16, scaleAlpha(220, f)});

    constexpr int kBoxX = 240;
    const int kBoxY = 120 + slideY;
    constexpr int kBoxW = 1440;
    constexpr int kBoxH = 830;

    drawRoundedRect(kBoxX, kBoxY, kBoxW, kBoxH, 18, withAlpha(kColModalBg, f));
    drawRoundedOutline(kBoxX, kBoxY, kBoxW, kBoxH, 18, withAlpha(kColBlurple, f));

    // Left Column (x = kBoxX + 52 .. + 810): Official Discord Email + Password (+ 2FA) Login
    constexpr int kLeftX = kBoxX + 52;
    constexpr int kLeftW = 736;

    if (logoTex_) {
        SDL_Rect logoDst { kLeftX, kBoxY + 42, 52, 52 };
        SDL_RenderCopy(renderer_, logoTex_, nullptr, &logoDst);
    }
    drawText(tr(es, "Welcome back!", "Bienvenido de nuevo!"),
             kLeftX + 68, kBoxY + 42, withAlpha(kColText, f), fontTitle_);
    drawText(tr(es, "Sign in directly with your Discord email & password, or scan the Wi-Fi QR on the right.",
                "Inicia sesion directo con tu correo y contrasena de Discord, o escanea el QR por Wi-Fi."),
             kLeftX + 68, kBoxY + 76, withAlpha(kColMuted, f), fontSmall_, kLeftW - 68);

    // Email Field
    drawText(tr(es, "EMAIL OR PHONE NUMBER   [Square to type]", "CORREO O TELEFONO   [Cuadrado para escribir]"),
             kLeftX, kBoxY + 150, withAlpha(kColMuted, f), fontSmall_);
    drawRoundedRect(kLeftX, kBoxY + 178, kLeftW, 56, 10, withAlpha(kColRail, f));
    drawRoundedOutline(kLeftX, kBoxY + 178, kLeftW, 56, 10,
                       withAlpha(state.loginEmail.empty() ? kColDivider : kColBlurple, f));
    drawText(state.loginEmail.empty()
                 ? tr(es, "Press [Square] to enter your email...", "Pulsa [Cuadrado] para escribir tu correo...")
                 : state.loginEmail,
             kLeftX + 18, kBoxY + 194,
             withAlpha(state.loginEmail.empty() ? kColSubtle : kColText, f), fontRegular_, kLeftW - 36);

    // Password Field (masked with dots)
    drawText(tr(es, "PASSWORD   [Triangle to type]", "CONTRASENA   [Triangulo para escribir]"),
             kLeftX, kBoxY + 260, withAlpha(kColMuted, f), fontSmall_);
    drawRoundedRect(kLeftX, kBoxY + 288, kLeftW, 56, 10, withAlpha(kColRail, f));
    drawRoundedOutline(kLeftX, kBoxY + 288, kLeftW, 56, 10,
                       withAlpha(state.loginPassword.empty() ? kColDivider : kColBlurple, f));
    std::string maskedPw;
    if (!state.loginPassword.empty()) {
        maskedPw.assign(std::min<size_t>(state.loginPassword.size(), 36), '*');
    }
    drawText(maskedPw.empty()
                 ? tr(es, "Press [Triangle] to enter your password...", "Pulsa [Triangulo] para escribir tu contrasena...")
                 : maskedPw,
             kLeftX + 18, kBoxY + 304,
             withAlpha(maskedPw.empty() ? kColSubtle : kColText, f), fontRegular_, kLeftW - 36);

    // Primary Sign In Button ([X])
    const bool readyToSign = !state.loginEmail.empty() && !state.loginPassword.empty();
    drawRoundedRect(kLeftX, kBoxY + 374, kLeftW, 58, 10,
                    withAlpha(readyToSign ? kColBlurple : kColBlurpleSoft, f));
    const char* btnLabel = !state.loginMfaTicket.empty()
        ? tr(es, "[X] Enter 2FA Authenticator Code", "[X] Ingresar codigo 2FA (6 digitos)")
        : (state.loginBusy
               ? tr(es, "Signing in to Discord...", "Iniciando sesion en Discord...")
               : tr(es, "[X] Log In with Email & Password", "[X] Iniciar sesion con Correo y Contrasena"));
    const int btnW = measureTextWidth(btnLabel, fontRegular_);
    drawText(btnLabel, kLeftX + std::max(16, (kLeftW - btnW) / 2), kBoxY + 391,
             withAlpha(kColText, f), fontRegular_);

    // Live Feedback / Security Note Box
    const bool hasErr = state.loginStatusIsError && !state.loginStatusText.empty();
    const bool hasMsg = !state.loginStatusText.empty();
    drawRoundedRect(kLeftX, kBoxY + 462, kLeftW, 132, 12,
                    withAlpha(hasErr ? kColRedSoft : kColCard, f));
    drawRoundedOutline(kLeftX, kBoxY + 462, kLeftW, 132, 12,
                       withAlpha(hasErr ? kColRed : kColDivider, f));
    const std::string statusCopy = hasMsg
        ? state.loginStatusText
        : tr(es, "Your password is NEVER saved to disk — PSCordia only stores the session token returned by Discord. If Discord asks for a CAPTCHA on your IP, use the Wi-Fi QR on the right.",
             "Tu contrasena NUNCA se guarda en disco — PSCordia solo guarda el token de sesion de Discord. Si Discord pide CAPTCHA en tu IP, usa el QR por Wi-Fi de la derecha.");
    drawText(statusCopy, kLeftX + 20, kBoxY + 482,
             withAlpha(hasErr ? kColText : kColMuted, f), fontSmall_, kLeftW - 40);

    // Vertical Separator
    drawRect(kBoxX + 834, kBoxY + 48, 1, kBoxH - 128, withAlpha(kColDivider, f));

    // Right Column: Wi-Fi QR Setup (Zero-CAPTCHA Phone / PC Setup)
    constexpr int kRightX = kBoxX + 884;
    constexpr int kRightW = kBoxW - (kRightX - kBoxX) - 52;
    constexpr int kQrBoxS = 350;
    const int kQrBoxX = kRightX + (kRightW - kQrBoxS) / 2;
    const int kQrBoxY = kBoxY + 62;

    if (qa.status == RemoteAuthStatus::ReadyForScan && qa.qrSize > 0 &&
        qa.qrModules.size() >= static_cast<size_t>(qa.qrSize * qa.qrSize)) {
        drawRoundedRect(kQrBoxX, kQrBoxY, kQrBoxS, kQrBoxS, 16, SDL_Color{255, 255, 255, scaleAlpha(255, f)});
        const int quietPad = 26;
        const int avail = kQrBoxS - quietPad * 2;
        const int cell = std::max(1, avail / qa.qrSize);
        const int qrPx = cell * qa.qrSize;
        const int offX = kQrBoxX + (kQrBoxS - qrPx) / 2;
        const int offY = kQrBoxY + (kQrBoxS - qrPx) / 2;

        SDL_SetRenderDrawColor(renderer_, 18, 19, 22, scaleAlpha(255, f));
        for (int y = 0; y < qa.qrSize; ++y) {
            for (int x = 0; x < qa.qrSize; ++x) {
                if (qa.qrModules[static_cast<size_t>(y * qa.qrSize + x)]) {
                    SDL_Rect modRect { offX + x * cell, offY + y * cell, cell, cell };
                    SDL_RenderFillRect(renderer_, &modRect);
                }
            }
        }
    } else {
        drawRoundedRect(kQrBoxX, kQrBoxY, kQrBoxS, kQrBoxS, 16, withAlpha(kColCard, f));
        drawRoundedOutline(kQrBoxX, kQrBoxY, kQrBoxS, kQrBoxS, 16, withAlpha(kColDivider, f));
        drawText(qa.status == RemoteAuthStatus::Success
                     ? tr(es, "Signed in!", "Sesion iniciada!")
                     : tr(es, "Starting Wi-Fi QR...", "Iniciando QR Wi-Fi..."),
                 kQrBoxX + 74, kQrBoxY + 158, withAlpha(kColText, f), fontRegular_);
    }

    const char* qrTitle = tr(es, "Log in with Wi-Fi QR Code", "Iniciar sesion con QR Wi-Fi");
    const int qtW = measureTextWidth(qrTitle, fontTitle_);
    drawText(qrTitle, kRightX + std::max(0, (kRightW - qtW) / 2), kQrBoxY + kQrBoxS + 26,
             withAlpha(kColText, f), fontTitle_);

    if (!qa.qrUrl.empty()) {
        const int uW = measureTextWidth(qa.qrUrl, fontRegular_);
        drawText(qa.qrUrl, kRightX + std::max(0, (kRightW - uW) / 2), kQrBoxY + kQrBoxS + 68,
                 withAlpha(kColAccentText, f), fontRegular_);
    }

    drawText(tr(es, "Scan with your phone camera (or open the URL on PC on the same Wi-Fi). Zero FTP and zero Discord CAPTCHA.",
                "Escanea con la camara de tu telefono (o abre el link en tu PC en el mismo Wi-Fi). Sin FTP ni CAPTCHA."),
             kRightX + 12, kQrBoxY + kQrBoxS + 108, withAlpha(kColMuted, f), fontSmall_, kRightW - 24);

    // Footer bar inside modal
    drawRect(kBoxX + 48, kBoxY + kBoxH - 68, kBoxW - 96, 1, withAlpha(kColDivider, f));
    drawText(tr(es, "[Square] Email   |   [Triangle] Password   |   [X] Log In   |   [R1] Refresh QR   |   [Circle] Close",
                "[Cuadrado] Correo   |   [Triangulo] Contrasena   |   [X] Entrar   |   [R1] Renovar QR   |   [Circulo] Cerrar"),
             kBoxX + 48, kBoxY + kBoxH - 46, withAlpha(kColSubtle, f), fontSmall_, kBoxW - 96);
}

void AppUi::renderOverlays(const UiViewState& state) {
    const auto& snap = state.snapshot;
    const bool es = state.uiSpanish;
    const float f = overlayFade_;
    const int slideY = static_cast<int>((1.0f - f) * 16.0f);

    if (state.showQrLoginOverlay) {
        renderQrLoginOverlay(state);
        return;
    }

    if (state.showSettingsOverlay) {
        renderSettingsOverlay(state);
        return;
    }

    if (state.showStreamOverlay && !state.showLogOverlay) {
        drawRect(0, 0, kWidth, kHeight, SDL_Color{10, 11, 14, scaleAlpha(190, f)});
        drawRoundedRect(300, 160 + slideY, 1320, 740, 16, withAlpha(kColModalBg, f));
        drawRoundedOutline(300, 160 + slideY, 1320, 740, 16, withAlpha(kColBlurple, f));
        drawText(tr(es, "AVAILABLE STREAMS (Press [X] for Spotlight)",
                    "STREAMS DISPONIBLES (Pulsa [X] para Spotlight)"),
                 340, 192 + slideY, withAlpha(kColText, f), fontTitle_, 1240);

        if (snap.availableStreams.empty()) {
            drawText(tr(es, "No active streams detected in this server.",
                        "No hay streams activos detectados en este servidor."),
                     340, 290 + slideY, withAlpha(kColYellow, f), fontRegular_, 1240);
            drawText(tr(es, "If a friend is already streaming, make sure you are in the same server or ask them to restart Go Live.",
                        "Si un amigo ya estaba transmitiendo, verifica que este en el mismo servidor o reinicia su stream."),
                     340, 340 + slideY, withAlpha(kColMuted, f), fontRegular_, 1240);
            drawText(tr(es, "[R2 / Square / Circle] Close", "[R2 / Cuadrado / Circulo] Cerrar"),
                     340, 844 + slideY, withAlpha(kColSubtle, f), fontSmall_, 1240);
        } else {
            int sy = 264 + slideY;
            for (size_t i = 0; i < snap.availableStreams.size() && sy < 800 + slideY; ++i) {
                const auto& st = snap.availableStreams[i];
                const bool isSel = (static_cast<int>(i) == state.selectedStreamIdx);
                drawRoundedRect(340, sy, 1240, 56, 10, withAlpha(isSel ? kColBlurple : kColCard, f));
                const bool sameChan = (!st.channelId.empty() && st.channelId == snap.voiceChannelId);
                const std::string rowText = "@" + (st.username.empty() ? st.userId : st.username) +
                    (sameChan ? tr(es, "   [IN YOUR CHANNEL]", "   [EN TU CANAL]") : "");
                drawText(rowText, 368, sy + 16, withAlpha(kColText, f), fontRegular_, 1180);
                sy += 68;
            }
            drawText(tr(es, "[Up/Down] Select   |   [X] Watch in Spotlight   |   [Circle / R2] Close",
                        "[Arriba/Abajo] Elegir   |   [X] Ver en Spotlight   |   [Circulo / R2] Cerrar"),
                     340, 844 + slideY, withAlpha(kColSubtle, f), fontSmall_, 1240);
        }
    }

    if (state.showLogOverlay) {
        drawRect(0, 0, kWidth, kHeight, SDL_Color{10, 11, 14, scaleAlpha(200, f)});
        drawRoundedRect(100, 84 + slideY, kWidth - 200, kHeight - 168, 16, withAlpha(kColRail, f));
        drawRoundedOutline(100, 84 + slideY, kWidth - 200, kHeight - 168, 16, withAlpha(kColBlurple, f));
        drawText(tr(es, "DAEMON / UI LOGS (Press [OPTIONS] or [Circle] to close)",
                    "LOGS DEL DAEMON / UI (Pulsa [OPTIONS] o [Circulo] para cerrar)"),
                 132, 108 + slideY, withAlpha(kColYellow, f), fontTitle_);

        int ly = 158 + slideY;
        const size_t nLogs = snap.recentLogs.size();
        const size_t first = nLogs > 35 ? (nLogs - 35) : 0;
        for (size_t i = first; i < nLogs && ly < kHeight - 106 + slideY; ++i) {
            drawText(snap.recentLogs[i], 132, ly, withAlpha(kColBody, f), fontSmall_, kWidth - 264);
            ly += 22;
        }
    }
}

void AppUi::render(const UiViewState& state, const AvatarCache* avatars) {
    if (!renderer_) return;

    // Advance 60fps animation timers & smoothed meters
    animTime_ = static_cast<float>(SDL_GetTicks64()) / 1000.0f;
    const auto& snap = state.snapshot;
    const bool es = state.uiSpanish;

    smoothMicRms_ = (snap.micRms > smoothMicRms_)
        ? lerpF(smoothMicRms_, snap.micRms, 0.45f)
        : lerpF(smoothMicRms_, snap.micRms, 0.16f);
    smoothRxRms_ = (snap.rxRms > smoothRxRms_)
        ? lerpF(smoothRxRms_, snap.rxRms, 0.45f)
        : lerpF(smoothRxRms_, snap.rxRms, 0.16f);

    const bool hasOverlay = state.showQrLoginOverlay || state.showSettingsOverlay ||
                            state.showStreamOverlay || state.showLogOverlay;
    if (hasOverlay) {
        if (!lastHadOverlay_) overlayFade_ = 0.0f;
        overlayFade_ = std::min(1.0f, overlayFade_ + 0.14f);
    } else {
        overlayFade_ = 0.0f;
    }
    lastHadOverlay_ = hasOverlay;

    if (state.spotlightMode) {
        renderSpotlight(state);
        return;
    }
    if (state.voiceStageMode && snap.voiceStatus != VoiceStatus::Disconnected) {
        renderVoiceStageGrid(state, avatars);
        return;
    }

    // --------------------------------------------------------------------------
    // 1:1 Discord Desktop 3-Column Layout (1920 x 1080)
    //   Col 1: Server Rail    (x = 0..88,    #1e1f22)
    //   Col 2: Channels / DMs (x = 88..424,  #2b2d31) + User Dock (#232428)
    //   Col 3: Chat Canvas    (x = 424..1920,#313338)
    //   Footer: Slim DS4 Bar  (y = 1042..1080,#1e1f22)
    // --------------------------------------------------------------------------
    constexpr int kRailW = 88;
    constexpr int kSideW = 336;
    constexpr int kChatX = kRailW + kSideW;
    constexpr int kChatW = kWidth - kChatX;
    constexpr int kTopBarH = 60;
    constexpr int kFooterH = 38;
    constexpr int kBodyBottom = kHeight - kFooterH;

    SDL_SetRenderDrawColor(renderer_, kColChat.r, kColChat.g, kColChat.b, 255);
    SDL_RenderClear(renderer_);

    drawRect(0, 0, kRailW, kBodyBottom, kColRail);
    drawRect(kRailW, 0, kSideW, kBodyBottom, kColSidebar);
    drawRect(kChatX, 0, kChatW, kBodyBottom, kColChat);

    // --------------------------------------------------------------------------
    // Column 1: Discord Server Rail (Slot 0 = Direct Messages, Slots 1..N = Guilds)
    // --------------------------------------------------------------------------
    constexpr int kIconSize = 54;
    constexpr int kIconX = (kRailW - kIconSize) / 2;
    constexpr int kDmY = 16;

    const bool dmSelected = (state.selectedGuildIdx == 0);
    const bool dmActive = (snap.activeGuildId == "@me");
    const int dmRadius = (dmSelected || dmActive) ? 16 : 27;

    // Animated left white pill target Y
    float targetRailY = static_cast<float>(kDmY + kIconSize / 2);

    // Slot 0: Discord Direct Messages Home Icon
    drawRoundedRect(kIconX, kDmY, kIconSize, kIconSize, dmRadius,
                    (dmSelected || dmActive) ? kColBlurple : kColChat);
    if (dmSelected && state.activePane == UiPane::Guilds) {
        drawRoundedOutline(kIconX - 2, kDmY - 2, kIconSize + 4, kIconSize + 4, dmRadius + 2, kColText);
    }
    if (logoTex_) {
        SDL_Rect ld { kIconX + 9, kDmY + 9, kIconSize - 18, kIconSize - 18 };
        SDL_RenderCopy(renderer_, logoTex_, nullptr, &ld);
    } else {
        drawText("DM", kIconX + 11, kDmY + 15, kColText, fontRegular_);
    }

    // Discord separator under DM home icon
    drawRoundedRect((kRailW - 36) / 2, kDmY + kIconSize + 12, 36, 2, 1, kColDivider);

    // Slots 1..N: Guild Icons (scrolled smoothly)
    const int guildAreaTop = kDmY + kIconSize + 26;
    constexpr int kGuildStep = 66;
    const int maxVisibleGuilds = std::max(1, (kBodyBottom - 16 - guildAreaTop) / kGuildStep);
    const int selRealGuild = std::max(0, state.selectedGuildIdx - 1);
    const int guildStart = std::max(0, selRealGuild - maxVisibleGuilds + 2);

    std::string hoveredServerTooltip;
    int hoveredTooltipY = kDmY + 10;
    if (dmSelected) {
        hoveredServerTooltip = tr(es, "Direct Messages", "Mensajes Directos");
        hoveredTooltipY = kDmY + 10;
    }

    int gy = guildAreaTop;
    for (size_t i = static_cast<size_t>(guildStart);
         i < snap.guilds.size() && gy + kIconSize < kBodyBottom - 8; ++i) {
        const int railIdx = static_cast<int>(i) + 1;
        const bool isSel = (state.selectedGuildIdx == railIdx);
        const bool isAct = (snap.guilds[i].id == snap.activeGuildId);
        const int radius = (isSel || isAct) ? 16 : 27;

        if (isSel) {
            targetRailY = static_cast<float>(gy + kIconSize / 2);
            hoveredServerTooltip = snap.guilds[i].name;
            hoveredTooltipY = gy + 10;
        }

        const SDL_Color gCol = (isSel || isAct) ? kColBlurple : avatarColorForId(snap.guilds[i].id);
        drawRoundedRect(kIconX, gy, kIconSize, kIconSize, radius, gCol);
        if (isSel && state.activePane == UiPane::Guilds) {
            drawRoundedOutline(kIconX - 2, gy - 2, kIconSize + 4, kIconSize + 4, radius + 2, kColText);
        }
        if (isAct && !isSel) {
            drawRoundedRect(0, gy + 16, 4, 22, 2, kColMuted);
        }

        const std::string ini = guildInitials(snap.guilds[i].name);
        const int iniW = measureTextWidth(ini, fontRegular_);
        drawText(ini, kIconX + (kIconSize - iniW) / 2, gy + 15, kColText, fontRegular_);
        gy += kGuildStep;
    }

    // Smooth animated white pill on left edge of Server Rail
    if (!animInitialized_) {
        animGuildY_ = targetRailY;
    } else {
        animGuildY_ = lerpF(animGuildY_, targetRailY, 0.28f);
    }
    const int pillH = (state.activePane == UiPane::Guilds) ? 40 : 22;
    drawRoundedRect(0, static_cast<int>(animGuildY_) - pillH / 2, 5, pillH, 2, kColText);

    // --------------------------------------------------------------------------
    // Column 2: Channels / DMs Sidebar + Voice Connected Card + Discord User Bar
    // --------------------------------------------------------------------------
    // Top Header of Sidebar
    std::string sideHeader = tr(es, "Direct Messages", "Mensajes Directos");
    if (snap.activeGuildId != "@me" && !snap.activeGuildId.empty()) {
        for (const auto& g : snap.guilds) {
            if (g.id == snap.activeGuildId) {
                sideHeader = g.name;
                break;
            }
        }
    } else if (snap.activeGuildId.empty() && !snap.guilds.empty() && state.selectedGuildIdx > 0 &&
               state.selectedGuildIdx <= static_cast<int>(snap.guilds.size())) {
        sideHeader = snap.guilds[static_cast<size_t>(state.selectedGuildIdx - 1)].name;
    }
    if (sideHeader.size() > 24) sideHeader = sideHeader.substr(0, 23) + ".";
    drawText(sideHeader, kRailW + 18, 17, kColText, fontRegular_, kSideW - 36);
    drawRect(kRailW, kTopBarH - 1, kSideW, 1, kColHairline);

    // Bottom Discord User Bar (anchored above thin console footer)
    constexpr int kUserBarH = 74;
    const int kUserBarY = kBodyBottom - kUserBarH;
    const bool showVoiceDock = (snap.voiceStatus != VoiceStatus::Disconnected);
    constexpr int kVoiceDockH = 128;
    const int kChanListBottom = showVoiceDock ? (kUserBarY - kVoiceDockH - 8) : (kUserBarY - 8);

    // Channels / DMs List
    const bool viewingDms = (snap.activeGuildId == "@me");
    constexpr int kChanStep = 44;
    const int chanTop = kTopBarH + 12;
    const int maxVisibleChans = std::max(1, (kChanListBottom - chanTop) / kChanStep);
    const int chanStart = std::max(0, state.selectedChannelIdx - maxVisibleChans + 2);

    float targetChanY = static_cast<float>(chanTop);
    bool hasChanTarget = false;
    int cy = chanTop;
    for (size_t i = static_cast<size_t>(chanStart);
         i < snap.channels.size() && cy + 38 < kChanListBottom; ++i) {
        const auto& ch = snap.channels[i];
        const bool isSel = (static_cast<int>(i) == state.selectedChannelIdx);
        const bool isCur = (ch.id == snap.activeChannelId || ch.id == snap.voiceChannelId);

        if (isSel) {
            targetChanY = static_cast<float>(cy);
            hasChanTarget = true;
        }
        if (isCur && !isSel) {
            drawRoundedRect(kRailW + 10, cy, kSideW - 20, 38, 8, kColUserBar);
        }
        cy += kChanStep;
    }

    if (hasChanTarget) {
        if (!animInitialized_) {
            animChanY_ = targetChanY;
        } else {
            animChanY_ = lerpF(animChanY_, targetChanY, 0.30f);
        }
        const SDL_Color hiBg = (state.activePane == UiPane::Channels) ? kColHover : kColUserBar;
        drawRoundedRect(kRailW + 10, static_cast<int>(animChanY_), kSideW - 20, 38, 8, hiBg);
        if (state.activePane == UiPane::Channels) {
            drawRoundedRect(kRailW + 10, static_cast<int>(animChanY_) + 6, 4, 26, 2, kColBlurple);
        }
    }

    cy = chanTop;
    for (size_t i = static_cast<size_t>(chanStart);
         i < snap.channels.size() && cy + 38 < kChanListBottom; ++i) {
        const auto& ch = snap.channels[i];
        const bool isSel = (static_cast<int>(i) == state.selectedChannelIdx);
        const bool isVoiceNow = (ch.isVoiceLike() && ch.id == snap.voiceChannelId);
        const bool isActiveText = (!ch.isVoiceLike() && ch.id == snap.activeChannelId);

        if (viewingDms || ch.type == ChannelType::DM || ch.type == ChannelType::GroupDM) {
            // Discord DM Row: mini circular friend avatar + display name
            drawFilledCircle(kRailW + 32, cy + 19, 14, avatarColorForId(ch.id));
            std::string ini = ch.name.empty() ? "@" : ch.name.substr(0, 1);
            ini[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(ini[0])));
            drawText(ini, kRailW + 26, cy + 9, kColText, fontSmall_);
            std::string dmName = ch.name;
            if (dmName.size() > 21) dmName = dmName.substr(0, 20) + ".";
            drawText(dmName, kRailW + 56, cy + 8,
                     (isSel || isActiveText) ? kColText : kColMuted, fontRegular_);
        } else {
            // Server Channel Row: crisp # or Voice icon
            const SDL_Color glyphCol = isVoiceNow ? kColGreen : kColSubtle;
            drawText(ch.isVoiceLike() ? ")))" : "#", kRailW + 20, cy + 8, glyphCol, fontRegular_);
            std::string cname = cleanDiscordTextForFont(ch.name);
            if (cname.empty()) cname = ch.name;
            if (cname.size() > 21) cname = cname.substr(0, 20) + ".";
            drawText(cname, kRailW + (ch.isVoiceLike() ? 52 : 42), cy + 8,
                     isVoiceNow ? kColGreen : ((isSel || isActiveText) ? kColText : kColMuted),
                     fontRegular_);
        }
        cy += kChanStep;
    }

    if (snap.channels.empty() && state.daemonConnected && snap.gatewayStatus == ConnectionStatus::Connected) {
        drawText(viewingDms
                     ? tr(es, "No DMs found yet.", "Sin mensajes directos.")
                     : tr(es, "Select a server with [X]", "Elige un servidor con [X]"),
                 kRailW + 20, chanTop + 12, kColSubtle, fontSmall_, kSideW - 40);
    }

    // Discord Voice Connected Card (sits right above bottom User Bar when active)
    if (showVoiceDock) {
        const int vY = kUserBarY - kVoiceDockH;
        drawRect(kRailW, vY, kSideW, kVoiceDockH, kColUserBar);
        drawRect(kRailW, vY, kSideW, 1, kColHairline);
        drawText(localizedVoiceStatus(snap.voiceStatus, es), kRailW + 16, vY + 12,
                 snap.voiceStatus == VoiceStatus::Connected ? kColGreen : kColYellow, fontRegular_);
        if (snap.daveActive) {
            drawBadge(kRailW + kSideW - 96, vY + 11, 80, 24, kColGreenSoft, kColGreen, "DAVE", kColGreen);
        }
        if (!snap.voiceChannelName.empty()) {
            std::string vc = snap.voiceChannelName;
            if (vc.size() > 26) vc = vc.substr(0, 25) + ".";
            drawText(vc, kRailW + 16, vY + 40, kColMuted, fontSmall_);
        }
        // Live smoothed Mic level bar
        drawRoundedRect(kRailW + 16, vY + 68, kSideW - 32, 8, 4, kColRail);
        const int mw = static_cast<int>(std::min(1.0f, smoothMicRms_ * 12.0f) * (kSideW - 32));
        if (mw > 0 && !snap.micMuted) {
            drawRoundedRect(kRailW + 16, vY + 68, std::max(8, mw), 8, 4, kColGreen);
        }
        const std::string vHint = !snap.availableStreams.empty()
            ? (std::string("LIVE @") + snap.availableStreams[0].username + " [Sq]")
            : tr(es, "[L2] Stage Grid   |   [Circ] Leave", "[L2] Stage Grid   |   [Circ] Salir");
        drawText(vHint, kRailW + 16, vY + 90,
                 !snap.availableStreams.empty() ? kColGreen : kColSubtle, fontSmall_, kSideW - 32);
    }

    // Bottom Discord User Bar (#232428)
    drawRect(kRailW, kUserBarY, kSideW, kUserBarH, kColUserBar);
    drawRect(kRailW, kUserBarY, kSideW, 1, kColHairline);

    const int selfAvX = kRailW + 34;
    const int selfAvY = kUserBarY + 37;
    SDL_Texture* selfTex = (avatars && !snap.selfUser.id.empty()) ? avatars->get(snap.selfUser.id) : nullptr;
    if (selfTex) {
        SDL_Rect dst { selfAvX - 20, selfAvY - 20, 40, 40 };
        SDL_RenderCopy(renderer_, selfTex, nullptr, &dst);
    } else {
        drawFilledCircle(selfAvX, selfAvY, 20,
                         snap.selfUser.id.empty() ? kColBlurple : avatarColorForId(snap.selfUser.id));
        std::string si = snap.selfUser.username.empty() ? "P" : snap.selfUser.username.substr(0, 1);
        si[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(si[0])));
        drawText(si, selfAvX - 6, selfAvY - 12, kColText, fontRegular_);
    }
    // Online status dot with Discord cutout ring
    const bool gwOk = (snap.gatewayStatus == ConnectionStatus::Connected);
    const bool gwErr = (snap.gatewayStatus == ConnectionStatus::Error);
    drawFilledCircle(selfAvX + 15, selfAvY + 15, 8, kColUserBar);
    drawFilledCircle(selfAvX + 15, selfAvY + 15, 5, gwOk ? kColGreen : (gwErr ? kColRed : kColYellow));

    std::string selfDisp = snap.selfUser.globalName.empty() ? snap.selfUser.username : snap.selfUser.globalName;
    if (selfDisp.empty()) selfDisp = tr(es, "Not signed in", "Sin sesion");
    if (selfDisp.size() > 16) selfDisp = selfDisp.substr(0, 15) + ".";
    drawText(selfDisp, kRailW + 66, kUserBarY + 15, kColText, fontRegular_);
    drawText(localizedConnStatus(snap.gatewayStatus, es), kRailW + 66, kUserBarY + 41,
             gwOk ? kColGreen : (gwErr ? kColRed : kColMuted), fontSmall_);

    // Quick Mic & Settings pills on right of user dock
    drawRoundedRect(kRailW + kSideW - 96, kUserBarY + 20, 38, 34, 8,
                    snap.micMuted ? kColRedSoft : kColSidebar);
    drawText(snap.micMuted ? "M!" : "M", kRailW + kSideW - 86, kUserBarY + 27,
             snap.micMuted ? kColRed : kColMuted, fontSmall_);
    drawRoundedRect(kRailW + kSideW - 50, kUserBarY + 20, 38, 34, 8, kColSidebar);
    drawText("L3", kRailW + kSideW - 41, kUserBarY + 27, kColMuted, fontSmall_);

    // --------------------------------------------------------------------------
    // Column 3: Main Discord Chat Canvas (#313338)
    // --------------------------------------------------------------------------
    drawRect(kChatX, 0, kChatW, kTopBarH, kColChat);
    drawRect(kChatX, kTopBarH - 1, kChatW, 1, kColHairline);

    std::string activeChanName;
    bool activeIsDm = viewingDms;
    for (const auto& ch : snap.channels) {
        if (ch.id == snap.activeChannelId) {
            activeChanName = ch.name;
            activeIsDm = (ch.type == ChannelType::DM || ch.type == ChannelType::GroupDM);
            break;
        }
    }
    if (activeChanName.empty()) {
        drawText(tr(es, "Select a server or Direct Message", "Selecciona un servidor o Mensaje Directo"),
                 kChatX + 24, 17, kColSubtle, fontRegular_);
    } else {
        std::string cleanTopChan = cleanDiscordTextForFont(activeChanName);
        if (cleanTopChan.empty()) cleanTopChan = activeChanName;
        drawText(activeIsDm ? "@" : "#", kChatX + 24, 15, kColMuted, fontTitle_);
        drawText(cleanTopChan, kChatX + 52, 17, kColText, fontRegular_, 520);
    }

    // Right status badges inside Chat Top Bar
    if (snap.streamStatus == StreamStatus::Broadcasting) {
        drawBadge(kWidth - 716, 14, 154, 32, kColRedSoft, kColRed,
                  tr(es, "LIVE [R2]", "EN VIVO [R2]"), kColRed);
    } else if (snap.voiceStatus == VoiceStatus::Connected) {
        drawBadge(kWidth - 716, 14, 154, 32, kColHover, kColBlurple,
                  tr(es, "[R2] Go Live", "[R2] Go Live"), kColAccentText);
    }
    drawBadge(kWidth - 548, 14, 186, 32,
              state.daemonIsExternal ? kColGreenSoft : (state.daemonConnected ? kColYellowSoft : kColRedSoft),
              state.daemonIsExternal ? kColGreen : (state.daemonConnected ? kColYellow : kColRed),
              state.daemonIsExternal ? tr(es, "Daemon: Active", "Daemon: Activo")
                                     : (state.daemonConnected ? tr(es, "Embedded Mode", "Modo Embebido")
                                                              : tr(es, "Connecting...", "Conectando...")),
              state.daemonIsExternal ? kColGreen : (state.daemonConnected ? kColYellow : kColRed));
    drawBadge(kWidth - 348, 14, 166, 32, kColHover, kColDivider,
              tr(es, "[R3] Login", "[R3] Sesion"), kColText);
    drawBadge(kWidth - 168, 14, 144, 32, kColHover, kColDivider,
              tr(es, "[OPT] Logs", "[OPT] Logs"), kColMuted);

    const int chatTopY = kTopBarH + 10;
    const int inputBarY = kBodyBottom - 68;

    if (!state.daemonConnected) {
        drawRoundedRect(kChatX + 48, chatTopY + 32, kChatW - 96, 152, 14, kColSidebar);
        drawRoundedOutline(kChatX + 48, chatTopY + 32, kChatW - 96, 152, 14, kColYellow);
        drawText(tr(es, "Starting PSCordia Engine...", "Iniciando motor de PSCordia..."),
                 kChatX + 74, chatTopY + 56, kColYellow, fontTitle_);
        drawText(tr(es, "Looking for background daemon (PSCD00002). If not installed, embedded mode starts automatically in 5 seconds (you can install PSCD00002 anytime from [L3] Settings).",
                    "Buscando daemon en segundo plano (PSCD00002). Si no esta instalado, modo embebido inicia en 5 segundos (puedes instalar PSCD00002 en 1 clic desde [L3] Ajustes)."),
                 kChatX + 74, chatTopY + 102, kColMuted, fontRegular_, kChatW - 148);
    } else if (!snap.configLoaded && !snap.configError.empty()) {
        drawRoundedRect(kChatX + 48, chatTopY + 32, kChatW - 96, 166, 14, kColSidebar);
        drawRoundedOutline(kChatX + 48, chatTopY + 32, kChatW - 96, 166, 14, kColBlurple);
        drawText(tr(es, "Sign in to Discord", "Inicia sesion en Discord"),
                 kChatX + 74, chatTopY + 54, kColText, fontTitle_);
        drawText(tr(es, "Press [R3] to sign in with your Discord Email & Password or Wi-Fi QR Code — no FTP needed.",
                    "Pulsa [R3] para iniciar sesion con tu correo y contrasena de Discord o QR por Wi-Fi — sin FTP."),
                 kChatX + 74, chatTopY + 98, kColAccentText, fontRegular_, kChatW - 148);
        drawText(snap.configError, kChatX + 74, chatTopY + 146, kColSubtle, fontSmall_, kChatW - 148);
    } else if (!snap.messages.empty()) {
        // Real Discord Message Feed with EXACT wrapped surface height (fixes multi-line \n overlaps!)
        // and clip rect so tall messages never bleed over top/bottom bars.
        SDL_Rect chatClip { kChatX, chatTopY, kChatW, inputBarY - chatTopY - 8 };
        SDL_RenderSetClipRect(renderer_, &chatClip);

        int my = inputBarY - 18;
        const int total = static_cast<int>(snap.messages.size());
        const int startIdx = std::max(0, std::min(total - 1, total - 1 - state.messageScrollOffset));
        const int msgTextW = kChatW - 130;

        for (int i = startIdx; i >= 0 && my > chatTopY + 12; --i) {
            const auto& msg = snap.messages[static_cast<size_t>(i)];
            const bool grouped = (i > 0 &&
                                  !msg.authorId.empty() &&
                                  snap.messages[static_cast<size_t>(i - 1)].authorId == msg.authorId);

            std::string bodyText = cleanDiscordTextForFont(msg.content, &snap.channels);
            if (bodyText.empty()) bodyText = msg.content;
            if (bodyText.size() > 600) bodyText = bodyText.substr(0, 597) + "...";

            // Render wrapped body ONCE to get exact pixel height (accounts for \n newlines & wrapping!)
            SDL_Surface* bodySurf = (fontRegular_ && !bodyText.empty())
                ? TTF_RenderUTF8_Blended_Wrapped(fontRegular_, bodyText.c_str(), kColBody, static_cast<Uint32>(msgTextW))
                : nullptr;
            const int bodyH = bodySurf ? std::max(24, bodySurf->h) : 24;
            const int bodyW = bodySurf ? bodySurf->w : 0;
            const int rowH = grouped ? (bodyH + 8) : (bodyH + 40);
            my -= rowH;

            if (!grouped) {
                const int avCx = kChatX + 46;
                const int avCy = my + 24;
                SDL_Texture* avTex = (avatars && !msg.authorId.empty()) ? avatars->get(msg.authorId) : nullptr;
                if (avTex) {
                    SDL_Rect avDst { avCx - 20, avCy - 20, 40, 40 };
                    SDL_RenderCopy(renderer_, avTex, nullptr, &avDst);
                } else {
                    drawFilledCircle(avCx, avCy, 20, avatarColorForId(msg.authorId.empty() ? msg.authorName : msg.authorId));
                    std::string ini = msg.authorName.empty() ? "?" : msg.authorName.substr(0, 1);
                    ini[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(ini[0])));
                    drawText(ini, avCx - 6, avCy - 11, kColText, fontRegular_);
                }
                std::string cleanAuthor = cleanDiscordTextForFont(msg.authorName);
                if (cleanAuthor.empty()) cleanAuthor = msg.authorName;
                const SDL_Color nameCol = (msg.authorId == snap.selfUser.id && !snap.selfUser.id.empty())
                    ? kColAccentText : kColText;
                drawText(cleanAuthor, kChatX + 82, my + 4, nameCol, fontRegular_, 460);
                const std::string shortTs = formatShortTime(msg.timestamp);
                if (!shortTs.empty()) {
                    const int nw = measureTextWidth(cleanAuthor, fontRegular_);
                    drawText(shortTs, kChatX + 94 + std::min(nw, 440), my + 8, kColSubtle, fontSmall_);
                }
                if (bodySurf) {
                    SDL_Texture* bodyTex = SDL_CreateTextureFromSurface(renderer_, bodySurf);
                    if (bodyTex) {
                        SDL_Rect dst { kChatX + 82, my + 30, bodyW, bodySurf->h };
                        SDL_RenderCopy(renderer_, bodyTex, nullptr, &dst);
                        SDL_DestroyTexture(bodyTex);
                    }
                    SDL_FreeSurface(bodySurf);
                }
                my -= 8;  // extra breathing room between distinct authors
            } else {
                if (bodySurf) {
                    SDL_Texture* bodyTex = SDL_CreateTextureFromSurface(renderer_, bodySurf);
                    if (bodyTex) {
                        SDL_Rect dst { kChatX + 82, my + 2, bodyW, bodySurf->h };
                        SDL_RenderCopy(renderer_, bodyTex, nullptr, &dst);
                        SDL_DestroyTexture(bodyTex);
                    }
                    SDL_FreeSurface(bodySurf);
                }
            }
            if (my < chatTopY + 8) break;
        }
        // Discord-style channel welcome banner above messages when there's vertical room
        if (my > chatTopY + 140 && !activeChanName.empty()) {
            std::string cleanBannerChan = cleanDiscordTextForFont(activeChanName);
            if (cleanBannerChan.empty()) cleanBannerChan = activeChanName;
            const int wy = std::max(chatTopY + 24, my - 126);
            drawFilledCircle(kChatX + 54, wy + 28, 28, kColHover);
            drawText(activeIsDm ? "@" : "#", kChatX + 43, wy + 13, kColText, fontTitle_);
            drawText(std::string(tr(es, "Welcome to ", "Bienvenido a ")) +
                         (activeIsDm ? "@" : "#") + cleanBannerChan + "!",
                     kChatX + 98, wy + 6, kColText, fontTitle_, kChatW - 140);
            drawText(activeIsDm
                         ? tr(es, "This is the beginning of your direct message history.",
                              "Este es el comienzo de tu historial de mensajes directos.")
                         : tr(es, "This is the start of the channel. Press [X] in Chat pane to send a message.",
                              "Este es el comienzo del canal. Pulsa [X] en Chat para escribir un mensaje."),
                     kChatX + 98, wy + 40, kColMuted, fontSmall_, kChatW - 140);
            drawRect(kChatX + 26, wy + 80, kChatW - 52, 1, kColDivider);
        }
        SDL_RenderSetClipRect(renderer_, nullptr);
    } else {
        drawText(activeChanName.empty()
                     ? tr(es, "Pick Direct Messages (top icon) or a server on the left with D-Pad + [X].",
                          "Elige Mensajes Directos (icono superior) o un servidor a la izquierda con D-Pad + [X].")
                     : tr(es, "No messages yet. Press [X] in Chat pane to send the first message!",
                          "Aun no hay mensajes. Pulsa [X] en el panel de Chat para enviar el primero!"),
                 kChatX + 34, chatTopY + 32, kColMuted, fontRegular_, kChatW - 68);
    }

    // Floating Server Name Tooltip when navigating the Server Rail
    if (state.activePane == UiPane::Guilds && !hoveredServerTooltip.empty() && !hasOverlay) {
        std::string tip = hoveredServerTooltip;
        if (tip.size() > 28) tip = tip.substr(0, 27) + ".";
        const int tipW = std::min(340, measureTextWidth(tip, fontSmall_) + 28);
        const int tipY = std::max(10, std::min(kBodyBottom - 44, hoveredTooltipY));
        drawRoundedRect(kRailW + 8, tipY, tipW, 34, 8, kColRail);
        drawRoundedOutline(kRailW + 8, tipY, tipW, 34, 8, kColBlurple);
        drawText(tip, kRailW + 22, tipY + 7, kColText, fontSmall_);
    }

    // Discord Rounded Message Input Box (#383a40)
    drawRoundedRect(kChatX + 24, inputBarY, kChatW - 48, 52, 12, kColInput);
    if (state.activePane == UiPane::Messages) {
        drawRoundedOutline(kChatX + 24, inputBarY, kChatW - 48, 52, 12, kColBlurple);
    }
    const std::string inputHint = activeChanName.empty()
        ? tr(es, "Select a text channel or DM, then press [X] to type",
             "Elige un canal de texto o DM y pulsa [X] para escribir")
        : (std::string(tr(es, "Message ", "Enviar mensaje a ")) +
           (activeIsDm ? "@" : "#") + activeChanName +
           tr(es, "   —   Press [X] to open PS4 keyboard", "   —   Pulsa [X] para abrir teclado PS4"));
    drawText(inputHint, kChatX + 42, inputBarY + 15,
             state.activePane == UiPane::Messages ? kColBody : kColSubtle, fontRegular_, kChatW - 88);

    if (!state.bannerError.empty()) {
        drawRoundedRect(kChatX + 24, chatTopY + 4, kChatW - 48, 42, 10, kColRedSoft);
        drawRoundedOutline(kChatX + 24, chatTopY + 4, kChatW - 48, 42, 10, kColRed);
        drawText(state.bannerError, kChatX + 40, chatTopY + 14, kColText, fontSmall_, kChatW - 80);
    }

    // Slim Bottom DualShock 4 Legend Bar
    drawRect(0, kBodyBottom, kWidth, kFooterH, kColRail);
    drawRect(0, kBodyBottom, kWidth, 1, kColHairline);
    drawText(tr(es,
                "[L1/R1] Pane  |  [X] Select/Type  |  [Tri] Mute  |  [Sq] Streams  |  [R2] Go Live  |  [L2] Stage  |  [L3] Settings  |  [R3] Login  |  [Circ] Back  |  [OPT] Logs",
                "[L1/R1] Panel  |  [X] Elegir/Escr  |  [Tri] Mute  |  [Cuad] Streams  |  [R2] Go Live  |  [L2] Stage  |  [L3] Ajustes  |  [R3] Sesion  |  [Circ] Salir  |  [OPT] Logs"),
             24, kBodyBottom + 10, kColSubtle, fontSmall_, kWidth - 48);

    animInitialized_ = true;
    renderOverlays(state);
    SDL_RenderPresent(renderer_);
}

}  // namespace pscordia
