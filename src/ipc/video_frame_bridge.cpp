#include "pscordia/ipc/video_frame_bridge.hpp"
#include "pscordia/core/logger.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace pscordia {

namespace {

bool sendExact(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        const ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recvExact(int fd, uint8_t* dst, size_t len, const std::atomic<bool>& running) {
    size_t got = 0;
    while (got < len && running.load(std::memory_order_relaxed)) {
        const ssize_t n = recv(fd, dst + got, len - got, 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return got == len;
}

void copyPlaneTight(const uint8_t* src, int stride, uint32_t w, uint32_t h, std::vector<uint8_t>& dst) {
    dst.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (uint32_t row = 0; row < h; ++row) {
        std::memcpy(dst.data() + static_cast<size_t>(row) * w,
                    src + static_cast<size_t>(row) * static_cast<size_t>(stride),
                    w);
    }
}

}  // namespace

VideoFrameServer::~VideoFrameServer() {
    stop();
}

bool VideoFrameServer::start(uint16_t port) {
    if (running_.exchange(true)) {
        return true;
    }
    port_ = port;

    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) {
        running_.store(false);
        return false;
    }

    int opt = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    const int fl = fcntl(listenFd_, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(listenFd_, F_SETFL, fl | O_NONBLOCK);
    }

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || listen(listenFd_, 2) < 0) {
        close(listenFd_);
        listenFd_ = -1;
        running_.store(false);
        return false;
    }

    if (!worker_.start([this]() { runLoop(); }, 256u * 1024u)) {
        close(listenFd_);
        listenFd_ = -1;
        running_.store(false);
        return false;
    }
    PSC_LOG_INFO("VID-IPC", "VideoFrameServer listening on 127.0.0.1:" + std::to_string(port_));
    return true;
}

void VideoFrameServer::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (listenFd_ >= 0) {
        close(listenFd_);
        listenFd_ = -1;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void VideoFrameServer::publishFrame(uint32_t width,
                                    uint32_t height,
                                    const uint8_t* yPtr,
                                    int yStride,
                                    const uint8_t* uPtr,
                                    int uStride,
                                    const uint8_t* vPtr,
                                    int vStride) {
    if (width == 0 || height == 0 || !yPtr || !uPtr || !vPtr) {
        return;
    }
    std::lock_guard<std::mutex> lock(frameMutex_);
    pending_.width = width;
    pending_.height = height;
    copyPlaneTight(yPtr, yStride, width, height, pending_.y);
    copyPlaneTight(uPtr, uStride, width / 2u, height / 2u, pending_.u);
    copyPlaneTight(vPtr, vStride, width / 2u, height / 2u, pending_.v);
    ++pending_.seq;
}

void VideoFrameServer::runLoop() {
    int clientFd = -1;
    uint64_t lastSentSeq = 0;

    while (running_.load(std::memory_order_relaxed)) {
        if (listenFd_ >= 0) {
            const int newFd = accept(listenFd_, nullptr, nullptr);
            if (newFd >= 0) {
                if (clientFd >= 0) {
                    close(clientFd);
                }
                clientFd = newFd;
                int nodelay = 1;
                setsockopt(clientFd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
                lastSentSeq = 0;
            }
        }

        if (clientFd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            continue;
        }

        Yuv420Frame copyFrame;
        bool hasNew = false;
        {
            std::lock_guard<std::mutex> lock(frameMutex_);
            if (pending_.seq != lastSentSeq && pending_.width > 0 && pending_.height > 0) {
                copyFrame = pending_;
                lastSentSeq = pending_.seq;
                hasNew = true;
            }
        }

        if (!hasNew) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        uint32_t hdr[3] { kVideoFrameMagic, copyFrame.width, copyFrame.height };
        const bool ok = sendExact(clientFd, reinterpret_cast<const uint8_t*>(hdr), sizeof(hdr)) &&
                        sendExact(clientFd, copyFrame.y.data(), copyFrame.y.size()) &&
                        sendExact(clientFd, copyFrame.u.data(), copyFrame.u.size()) &&
                        sendExact(clientFd, copyFrame.v.data(), copyFrame.v.size());
        if (!ok) {
            close(clientFd);
            clientFd = -1;
        }
    }

    if (clientFd >= 0) {
        close(clientFd);
    }
}

VideoFrameClient::~VideoFrameClient() {
    stopThread();
}

void VideoFrameClient::setActive(bool active) {
    const bool prev = active_.exchange(active, std::memory_order_relaxed);
    if (active && !prev) {
        startThread();
    } else if (!active && prev) {
        stopThread();
    }
}

void VideoFrameClient::startThread() {
    if (running_.exchange(true)) {
        return;
    }
    if (!worker_.start([this]() { runLoop(); }, 256u * 1024u)) {
        running_.store(false);
    }
}

void VideoFrameClient::stopThread() {
    running_.store(false);
    if (worker_.joinable()) {
        worker_.join();
    }
}

bool VideoFrameClient::takeLatestFrame(Yuv420Frame& out) {
    std::lock_guard<std::mutex> lock(frameMutex_);
    if (!hasNewFrame_) {
        return false;
    }
    out = std::move(latest_);
    hasNewFrame_ = false;
    return true;
}

void VideoFrameClient::runLoop() {
    while (running_.load(std::memory_order_relaxed)) {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }

        timeval tv { 2, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port_);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

        if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            close(fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            continue;
        }

        while (running_.load(std::memory_order_relaxed)) {
            uint32_t hdr[3] {};
            if (!recvExact(fd, reinterpret_cast<uint8_t*>(hdr), sizeof(hdr), running_)) {
                break;
            }
            const uint32_t magic = hdr[0];
            const uint32_t w = hdr[1];
            const uint32_t h = hdr[2];
            if (magic != kVideoFrameMagic || w == 0 || h == 0 || w > 3840 || h > 2160) {
                break;
            }

            Yuv420Frame frame;
            frame.width = w;
            frame.height = h;
            frame.y.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
            frame.u.resize((static_cast<size_t>(w) / 2u) * (static_cast<size_t>(h) / 2u));
            frame.v.resize((static_cast<size_t>(w) / 2u) * (static_cast<size_t>(h) / 2u));

            if (!recvExact(fd, frame.y.data(), frame.y.size(), running_) ||
                !recvExact(fd, frame.u.data(), frame.u.size(), running_) ||
                !recvExact(fd, frame.v.data(), frame.v.size(), running_)) {
                break;
            }

            std::lock_guard<std::mutex> lock(frameMutex_);
            frame.seq = latest_.seq + 1;
            latest_ = std::move(frame);
            hasNewFrame_ = true;
        }

        close(fd);
    }
}

}  // namespace pscordia
