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

constexpr size_t kMaxQueuedPackets = 16;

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
    clientConnected_.store(false);
    std::lock_guard<std::mutex> lock(queueMutex_);
    queue_.clear();
}

void VideoFrameServer::publishCompressedFrame(uint32_t codecId, const uint8_t* data, size_t len) {
    if (!data || len == 0 || !running_.load(std::memory_order_relaxed)) {
        return;
    }
    if (!clientConnected_.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(queueMutex_);
        queue_.clear();
        return;
    }

    std::lock_guard<std::mutex> lock(queueMutex_);
    while (queue_.size() >= kMaxQueuedPackets) {
        queue_.pop_front();
    }
    EncodedVideoPacket pkt;
    pkt.codecId = codecId;
    pkt.data.assign(data, data + len);
    queue_.push_back(std::move(pkt));
}

void VideoFrameServer::runLoop() {
    int clientFd = -1;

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
                clientConnected_.store(true, std::memory_order_relaxed);
                PSC_LOG_INFO("VID-IPC", "Video UI client connected");
            }
        }

        if (clientFd < 0) {
            clientConnected_.store(false, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            continue;
        }

        EncodedVideoPacket pkt;
        bool hasPkt = false;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            if (!queue_.empty()) {
                pkt = std::move(queue_.front());
                queue_.pop_front();
                hasPkt = true;
            }
        }

        if (!hasPkt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }

        const uint32_t hdr[3] {
            kVideoPacketMagic,
            pkt.codecId,
            static_cast<uint32_t>(pkt.data.size())
        };
        const bool ok = sendExact(clientFd, reinterpret_cast<const uint8_t*>(hdr), sizeof(hdr)) &&
                        sendExact(clientFd, pkt.data.data(), pkt.data.size());
        if (!ok) {
            close(clientFd);
            clientFd = -1;
            clientConnected_.store(false, std::memory_order_relaxed);
        }
    }

    clientConnected_.store(false, std::memory_order_relaxed);
    if (clientFd >= 0) {
        close(clientFd);
    }
}

}  // namespace pscordia
