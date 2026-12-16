#pragma once

#include "pscordia/core/thread_util.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace pscordia {

constexpr uint16_t kDefaultVideoPort = 41908;
constexpr uint32_t kVideoFrameMagic = 0x50535646u;  // "PSVF"

struct Yuv420Frame {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t seq = 0;
    std::vector<uint8_t> y;
    std::vector<uint8_t> u;
    std::vector<uint8_t> v;
};

/**
 * Servidor TCP binario de 1-slot sobre localhost para enviar el último frame YUV420P
 * decodificado desde el daemon (StreamEngine) hacia la UI (AppUi SDL2).
 */
class VideoFrameServer {
public:
    VideoFrameServer() = default;
    ~VideoFrameServer();

    VideoFrameServer(const VideoFrameServer&) = delete;
    VideoFrameServer& operator=(const VideoFrameServer&) = delete;

    bool start(uint16_t port = kDefaultVideoPort);
    void stop();

    void publishFrame(uint32_t width,
                      uint32_t height,
                      const uint8_t* yPtr,
                      int yStride,
                      const uint8_t* uPtr,
                      int uStride,
                      const uint8_t* vPtr,
                      int vStride);

private:
    void runLoop();

    uint16_t port_ = kDefaultVideoPort;
    int listenFd_ = -1;
    std::atomic<bool> running_{false};
    LargeStackThread worker_;

    std::mutex frameMutex_;
    Yuv420Frame pending_;
};

/**
 * Cliente TCP no bloqueante para recibir el último frame YUV420P en el hilo de render UI.
 */
class VideoFrameClient {
public:
    VideoFrameClient() = default;
    ~VideoFrameClient();

    VideoFrameClient(const VideoFrameClient&) = delete;
    VideoFrameClient& operator=(const VideoFrameClient&) = delete;

    void setPort(uint16_t port) { port_ = port; }
    void setActive(bool active);
    bool takeLatestFrame(Yuv420Frame& out);

private:
    void startThread();
    void stopThread();
    void runLoop();

    uint16_t port_ = kDefaultVideoPort;
    std::atomic<bool> active_{false};
    std::atomic<bool> running_{false};
    LargeStackThread worker_;

    std::mutex frameMutex_;
    Yuv420Frame latest_;
    bool hasNewFrame_ = false;
};

}  // namespace pscordia
