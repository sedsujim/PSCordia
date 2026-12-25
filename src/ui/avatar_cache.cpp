#include "pscordia/ui/avatar_cache.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <curl/curl.h>
#include <png.h>
#include <thread>

namespace pscordia {

namespace {

constexpr size_t kMaxDownloadBytes = 256u * 1024u;
constexpr size_t kMaxCachedTextures = 48;

size_t curlWriteVec(char* ptr, size_t size, size_t nmemb, void* userdata) {
    const size_t total = size * nmemb;
    auto* vec = static_cast<std::vector<uint8_t>*>(userdata);
    if (!vec || vec->size() + total > kMaxDownloadBytes) {
        return 0;
    }
    vec->insert(vec->end(), reinterpret_cast<uint8_t*>(ptr), reinterpret_cast<uint8_t*>(ptr) + total);
    return total;
}

struct PngMemReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t offset = 0;
};

void pngReadCallback(png_structp pngPtr, png_bytep outBytes, png_size_t bytesToRead) {
    auto* r = static_cast<PngMemReader*>(png_get_io_ptr(pngPtr));
    if (!r || r->offset + bytesToRead > r->size) {
        png_error(pngPtr, "PNG EOF");
        return;
    }
    std::memcpy(outBytes, r->data + r->offset, bytesToRead);
    r->offset += bytesToRead;
}

void applyCircularAlphaMask(std::vector<uint8_t>& rgba, int w, int h) {
    if (w <= 0 || h <= 0) {
        return;
    }
    const float cx = (static_cast<float>(w) - 1.0f) * 0.5f;
    const float cy = (static_cast<float>(h) - 1.0f) * 0.5f;
    const float radius = std::min(static_cast<float>(w), static_cast<float>(h)) * 0.5f - 1.0f;
    const float inner = std::max(0.0f, radius - 1.6f);

    for (int y = 0; y < h; ++y) {
        const float dy = static_cast<float>(y) - cy;
        for (int x = 0; x < w; ++x) {
            const float dx = static_cast<float>(x) - cx;
            const float dist = std::sqrt(dx * dx + dy * dy);
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
            if (dist >= radius) {
                rgba[idx + 0] = 0;
                rgba[idx + 1] = 0;
                rgba[idx + 2] = 0;
                rgba[idx + 3] = 0;
            } else if (dist > inner) {
                const float t = (radius - dist) / (radius - inner);
                const float alpha = static_cast<float>(rgba[idx + 3]) * std::max(0.0f, std::min(1.0f, t));
                rgba[idx + 3] = static_cast<uint8_t>(alpha);
            }
        }
    }
}

bool decodePngToCircularRgba(const std::vector<uint8_t>& raw, int& outW, int& outH, std::vector<uint8_t>& outRgba) {
    if (raw.size() < 8 || png_sig_cmp(const_cast<png_bytep>(raw.data()), 0, 8) != 0) {
        return false;
    }

    png_structp pngPtr = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!pngPtr) {
        return false;
    }
    png_infop infoPtr = png_create_info_struct(pngPtr);
    if (!infoPtr) {
        png_destroy_read_struct(&pngPtr, nullptr, nullptr);
        return false;
    }

    std::vector<png_bytep> rowPtrs;
    if (setjmp(png_jmpbuf(pngPtr))) {
        png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);
        return false;
    }

    PngMemReader mem{raw.data(), raw.size(), 0};
    png_set_read_fn(pngPtr, &mem, pngReadCallback);
    png_read_info(pngPtr, infoPtr);

    const png_uint_32 width = png_get_image_width(pngPtr, infoPtr);
    const png_uint_32 height = png_get_image_height(pngPtr, infoPtr);
    const png_byte colorType = png_get_color_type(pngPtr, infoPtr);
    const png_byte bitDepth = png_get_bit_depth(pngPtr, infoPtr);

    if (width == 0 || height == 0 || width > 512 || height > 512) {
        png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);
        return false;
    }

    if (bitDepth == 16) {
        png_set_strip_16(pngPtr);
    }
    if (colorType == PNG_COLOR_TYPE_PALETTE) {
        png_set_palette_to_rgb(pngPtr);
    }
    if (colorType == PNG_COLOR_TYPE_GRAY && bitDepth < 8) {
        png_set_expand_gray_1_2_4_to_8(pngPtr);
    }
    if (png_get_valid(pngPtr, infoPtr, PNG_INFO_tRNS)) {
        png_set_tRNS_to_alpha(pngPtr);
    }
    if (colorType == PNG_COLOR_TYPE_RGB ||
        colorType == PNG_COLOR_TYPE_GRAY ||
        colorType == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(pngPtr, 0xFF, PNG_FILLER_AFTER);
    }
    if (colorType == PNG_COLOR_TYPE_GRAY ||
        colorType == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(pngPtr);
    }

    png_read_update_info(pngPtr, infoPtr);

    outW = static_cast<int>(width);
    outH = static_cast<int>(height);
    const size_t rowBytes = static_cast<size_t>(width) * 4u;
    outRgba.resize(rowBytes * static_cast<size_t>(height));
    rowPtrs.resize(height);
    for (png_uint_32 y = 0; y < height; ++y) {
        rowPtrs[y] = outRgba.data() + static_cast<size_t>(y) * rowBytes;
    }

    png_read_image(pngPtr, rowPtrs.data());
    png_destroy_read_struct(&pngPtr, &infoPtr, nullptr);

    applyCircularAlphaMask(outRgba, outW, outH);
    return true;
}

}  // namespace

AvatarCache::~AvatarCache() {
    shutdown();
}

void AvatarCache::start(bool verifyTls) {
    if (running_.exchange(true)) {
        return;
    }
    verifyTls_ = verifyTls;
    if (!worker_.start([this]() { workerLoop(); }, 256u * 1024u)) {
        running_.store(false);
    }
}

void AvatarCache::shutdown() {
    running_.store(false);
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard<std::mutex> lk(reqMutex_);
        pendingJobs_.clear();
        requestedHash_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(readyMutex_);
        readyQueue_.clear();
    }
    for (auto& kv : textures_) {
        if (kv.second.texture) {
            SDL_DestroyTexture(kv.second.texture);
        }
    }
    textures_.clear();
    lruOrder_.clear();
}

void AvatarCache::request(const std::string& userId, const std::string& avatarHash) {
    if (userId.empty() || avatarHash.empty() || !running_.load(std::memory_order_relaxed)) {
        return;
    }
    auto texIt = textures_.find(userId);
    if (texIt != textures_.end() && texIt->second.hash == avatarHash) {
        return;
    }

    std::lock_guard<std::mutex> lk(reqMutex_);
    auto reqIt = requestedHash_.find(userId);
    if (reqIt != requestedHash_.end() && reqIt->second == avatarHash) {
        return;
    }
    requestedHash_[userId] = avatarHash;
    if (pendingJobs_.size() < 64) {
        pendingJobs_.push_back(PendingJob{userId, avatarHash});
    }
}

SDL_Texture* AvatarCache::get(const std::string& userId) const {
    auto it = textures_.find(userId);
    return (it != textures_.end()) ? it->second.texture : nullptr;
}

void AvatarCache::pumpUploads(SDL_Renderer* renderer) {
    if (!renderer) {
        return;
    }
    std::deque<ReadyAvatar> batch;
    {
        std::lock_guard<std::mutex> lk(readyMutex_);
        batch.swap(readyQueue_);
    }

    for (const auto& item : batch) {
        if (item.width <= 0 || item.height <= 0 || item.rgba.empty()) {
            continue;
        }
        // Use ARGB8888 (exact same pixel format SDL_ttf produces on PS4 ScePigletv2VSH)
        // to avoid white-square RGBA32 upload issues on OpenOrbis GLES2.
        SDL_Surface* surf = SDL_CreateRGBSurface(
            0, item.width, item.height, 32,
            0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u);
        if (!surf) {
            continue;
        }
        const size_t pxCount = static_cast<size_t>(item.width) * static_cast<size_t>(item.height);
        auto* dstPixels = static_cast<uint32_t*>(surf->pixels);
        const uint8_t* src = item.rgba.data();
        for (size_t i = 0; i < pxCount; ++i) {
            const uint32_t r = src[i * 4 + 0];
            const uint32_t g = src[i * 4 + 1];
            const uint32_t b = src[i * 4 + 2];
            const uint32_t a = src[i * 4 + 3];
            dstPixels[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
        SDL_Texture* tex = SDL_CreateTextureFromSurface(renderer, surf);
        SDL_FreeSurface(surf);
        if (!tex) {
            continue;
        }
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);

        auto it = textures_.find(item.userId);
        if (it != textures_.end()) {
            if (it->second.texture) {
                SDL_DestroyTexture(it->second.texture);
            }
            it->second.hash = item.avatarHash;
            it->second.texture = tex;
        } else {
            if (textures_.size() >= kMaxCachedTextures && !lruOrder_.empty()) {
                const std::string victim = lruOrder_.front();
                lruOrder_.erase(lruOrder_.begin());
                auto vit = textures_.find(victim);
                if (vit != textures_.end()) {
                    if (vit->second.texture) {
                        SDL_DestroyTexture(vit->second.texture);
                    }
                    textures_.erase(vit);
                }
            }
            textures_[item.userId] = TextureEntry{item.avatarHash, tex};
            lruOrder_.push_back(item.userId);
        }
    }
}

void AvatarCache::workerLoop() {
    const std::string caPath = resolveCaBundlePath();

    while (running_.load(std::memory_order_relaxed)) {
        PendingJob job;
        bool hasJob = false;
        {
            std::lock_guard<std::mutex> lk(reqMutex_);
            if (!pendingJobs_.empty()) {
                job = std::move(pendingJobs_.front());
                pendingJobs_.pop_front();
                hasJob = true;
            }
        }

        if (!hasJob) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            continue;
        }

        CURL* curl = curl_easy_init();
        if (!curl) {
            continue;
        }

        const std::string url = "https://cdn.discordapp.com/avatars/" + job.userId + "/" +
                                job.avatarHash + ".png?size=128";
        std::vector<uint8_t> body;
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "PSCordia/0.1");
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curlWriteVec);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        if (!verifyTls_) {
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
        } else if (!caPath.empty()) {
            curl_easy_setopt(curl, CURLOPT_CAINFO, caPath.c_str());
        }

        const CURLcode res = curl_easy_perform(curl);
        long httpCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
        curl_easy_cleanup(curl);

        if (res == CURLE_OK && httpCode == 200 && !body.empty()) {
            ReadyAvatar ready;
            ready.userId = job.userId;
            ready.avatarHash = job.avatarHash;
            if (decodePngToCircularRgba(body, ready.width, ready.height, ready.rgba)) {
                std::lock_guard<std::mutex> lk(readyMutex_);
                if (readyQueue_.size() < 32) {
                    readyQueue_.push_back(std::move(ready));
                }
            }
        }
    }
}

}  // namespace pscordia
