#pragma once

#include "pscordia/core/thread_util.hpp"

#include <SDL.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pscordia {

/**
 * Descarga asíncrona y caché de avatares de Discord con recorte circular anti-aliased.
 * Solo corre en pscordia_ui usando libcurl + libpng + SDL2.
 */
class AvatarCache {
public:
    AvatarCache() = default;
    ~AvatarCache();

    AvatarCache(const AvatarCache&) = delete;
    AvatarCache& operator=(const AvatarCache&) = delete;

    void start(bool verifyTls);
    void shutdown();

    void request(const std::string& userId, const std::string& avatarHash);
    void pumpUploads(SDL_Renderer* renderer);
    SDL_Texture* get(const std::string& userId) const;

private:
    struct PendingJob {
        std::string userId;
        std::string avatarHash;
    };

    struct ReadyAvatar {
        std::string userId;
        std::string avatarHash;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> rgba;
    };

    struct TextureEntry {
        std::string hash;
        SDL_Texture* texture = nullptr;
    };

    void workerLoop();

    bool verifyTls_ = false;
    std::atomic<bool> running_{false};
    LargeStackThread worker_;

    mutable std::mutex reqMutex_;
    std::deque<PendingJob> pendingJobs_;
    std::unordered_map<std::string, std::string> requestedHash_;

    std::mutex readyMutex_;
    std::deque<ReadyAvatar> readyQueue_;

    std::unordered_map<std::string, TextureEntry> textures_;
    std::vector<std::string> lruOrder_;
};

}  // namespace pscordia
