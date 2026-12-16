#pragma once

#include "pscordia/ipc/ipc_protocol.hpp"
#include "pscordia/ipc/video_frame_bridge.hpp"

#include <SDL.h>
#include <SDL_ttf.h>
#include <string>

namespace pscordia {

enum class UiPane {
    Guilds = 0,
    Channels = 1,
    Messages = 2
};

struct UiViewState {
    bool daemonConnected = false;
    bool daemonIsExternal = false;
    DaemonStateSnapshot snapshot;
    UiPane activePane = UiPane::Guilds;
    int selectedGuildIdx = 0;
    int selectedChannelIdx = 0;
    int messageScrollOffset = 0;
    bool showLogOverlay = false;
    bool showStreamOverlay = false;
    int selectedStreamIdx = 0;
    bool watchingStreamRequested = false;
    bool watchingVideo = false;
    uint32_t videoW = 0;
    uint32_t videoH = 0;
    std::string bannerError;
};

class AppUi {
public:
    static constexpr int kWidth = 1920;
    static constexpr int kHeight = 1080;

    AppUi() = default;
    ~AppUi();

    AppUi(const AppUi&) = delete;
    AppUi& operator=(const AppUi&) = delete;

    bool init(const std::string& fontPath, const std::string& logoBmpPath);
    void shutdown();

    void updateVideoFrame(const Yuv420Frame& frame);
    void render(const UiViewState& state);

private:
    void drawRect(int x, int y, int w, int h, SDL_Color color);
    void drawOutline(int x, int y, int w, int h, SDL_Color color);
    void drawText(const std::string& text, int x, int y, SDL_Color color, TTF_Font* font, int maxW = 0);

    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    TTF_Font* fontSmall_ = nullptr;
    TTF_Font* fontRegular_ = nullptr;
    TTF_Font* fontTitle_ = nullptr;
    SDL_Texture* logoTex_ = nullptr;
    SDL_Texture* videoTex_ = nullptr;
    int videoTexW_ = 0;
    int videoTexH_ = 0;
};

}  // namespace pscordia
