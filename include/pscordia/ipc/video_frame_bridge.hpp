#pragma once

#include "pscordia/core/thread_util.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace pscordia {

constexpr uint16_t kDefaultVideoPort = 41908;
constexpr uint32_t kVideoPacketMagic = 0x50535643u;  // "PSVC"

struct Yuv420Frame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t seq = 0;
    std::vector<uint8_t> y;
    std::vector<uint8_t> u;
    std::vector<uint8_t> v;
};

struct EncodedVideoPacket {
    uint32_t codecId = 0;  // 101=H264, 103=VP8
    std::vector<uint8_t> data;
};

/**
 * Servidor TCP binario sobre localhost para reenviar Access Units comprimidos (H.264/VP8)
 * desde el daemon (StreamEngine) hacia la UI (VideoDecoderClient + FFmpeg + SDL2).
 */
class VideoFrameServer {
public:
    VideoFrameServer() = default;
    ~VideoFrameServer();

    VideoFrameServer(const VideoFrameServer&) = delete;
    VideoFrameServer& operator=(const VideoFrameServer&) = delete;

    bool start(uint16_t port = kDefaultVideoPort);
    void stop();

    void publishCompressedFrame(uint32_t codecId, const uint8_t* data, size_t len);

private:
    void runLoop();

    uint16_t port_ = kDefaultVideoPort;
    int listenFd_ = -1;
    std::atomic<bool> running_{false};
    std::atomic<bool> clientConnected_{false};
    LargeStackThread worker_;

    std::mutex queueMutex_;
    std::deque<EncodedVideoPacket> queue_;
};

}  // namespace pscordia
