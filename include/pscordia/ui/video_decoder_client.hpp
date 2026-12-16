#pragma once

#include "pscordia/core/thread_util.hpp"
#include "pscordia/ipc/video_frame_bridge.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>

namespace pscordia {

/**
 * Cliente TCP + decodificador FFmpeg (H.264 / VP8) ejecutado exclusivamente dentro de la UI
 * para mantener pscordiad libre de FFmpeg y dentro del límite de memoria de daemons en PS4.
 */
class VideoDecoderClient {
public:
    VideoDecoderClient() = default;
    ~VideoDecoderClient();

    VideoDecoderClient(const VideoDecoderClient&) = delete;
    VideoDecoderClient& operator=(const VideoDecoderClient&) = delete;

    void setPort(uint16_t port) { port_ = port; }
    void setActive(bool active);
    bool takeLatestFrame(Yuv420Frame& out);

private:
    void startThread();
    void stopThread();
    void runLoop();
    void decodeAndStore(uint32_t codecId, const uint8_t* data, size_t len);
    void releaseDecoder();

    uint16_t port_ = kDefaultVideoPort;
    std::atomic<bool> active_{false};
    std::atomic<bool> running_{false};
    LargeStackThread worker_;

    std::mutex frameMutex_;
    Yuv420Frame latest_;
    bool hasNewFrame_ = false;

    void* ffCodecCtx_ = nullptr;
    void* ffFrame_ = nullptr;
    void* ffYuvFrame_ = nullptr;
    void* ffSws_ = nullptr;
    void* ffPkt_ = nullptr;
    int ffActiveCodecId_ = 0;
    int ffSwsW_ = 0;
    int ffSwsH_ = 0;
    int ffSwsFmt_ = -1;
    uint64_t decodedFrames_ = 0;
    uint64_t rxPackets_ = 0;
};

}  // namespace pscordia
