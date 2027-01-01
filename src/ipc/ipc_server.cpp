#include "pscordia/ipc/ipc_server.hpp"
#include "pscordia/core/logger.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

namespace pscordia {

namespace {

int64_t ipcNowMs() {
#ifdef __PS4__
    struct timespec ts {};
    if (clock_gettime(4 /* FreeBSD/Orbis CLOCK_MONOTONIC */, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000LL +
               static_cast<int64_t>(ts.tv_nsec / 1000000L);
    }
#endif
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

IpcServer::~IpcServer() {
    stop();
}

bool IpcServer::start(uint16_t port, CommandHandler onCommand) {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    if (listenFd_ >= 0) {
        close(listenFd_);
        listenFd_ = -1;
    }

    port_ = port;
    onCommand_ = std::move(onCommand);

    listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd_ < 0) {
        PSC_LOG_ERROR("IPC", "socket() failed for IpcServer");
        return false;
    }

    int yes = 1;
    setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
    setsockopt(listenFd_, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif

    const int flags = fcntl(listenFd_, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(listenFd_, F_SETFL, flags | O_NONBLOCK);
    }

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        PSC_LOG_ERROR("IPC", std::string("bind(127.0.0.1:") + std::to_string(port_) + ") failed: " + std::strerror(errno));
        close(listenFd_);
        listenFd_ = -1;
        return false;
    }

    if (listen(listenFd_, 4) < 0) {
        PSC_LOG_ERROR("IPC", "listen() failed for IpcServer");
        close(listenFd_);
        listenFd_ = -1;
        return false;
    }

    socklen_t boundLen = sizeof(addr);
    if (getsockname(listenFd_, reinterpret_cast<sockaddr*>(&addr), &boundLen) == 0) {
        port_ = ntohs(addr.sin_port);
    }

    running_.store(true, std::memory_order_release);
    if (!thread_.start([this]() { acceptAndPollLoop(); })) {
        PSC_LOG_ERROR("IPC", "IpcServer thread_.start() failed; closing listen socket");
        running_.store(false, std::memory_order_release);
        close(listenFd_);
        listenFd_ = -1;
        return false;
    }
    PSC_LOG_INFO("IPC", "IpcServer listening on 127.0.0.1:" + std::to_string(port_));
    return true;
}

void IpcServer::stop() {
    running_.store(false, std::memory_order_release);
    if (thread_.joinable()) {
        thread_.join();
    }

    if (listenFd_ >= 0) {
        close(listenFd_);
        listenFd_ = -1;
    }

    std::lock_guard<std::mutex> lock(clientsMutex_);
    for (auto& c : clients_) {
        if (c.fd >= 0) {
            close(c.fd);
        }
    }
    clients_.clear();
}

size_t IpcServer::clientCount() const {
    std::lock_guard<std::mutex> lock(clientsMutex_);
    return clients_.size();
}

bool IpcServer::sendLine(int fd, const std::string& line) {
    constexpr int64_t kSendDeadlineMs = 200;
    const int64_t deadline = ipcNowMs() + kSendDeadlineMs;
    size_t sent = 0;
    while (sent < line.size()) {
#ifdef MSG_NOSIGNAL
        const ssize_t n = send(fd, line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
#else
        const ssize_t n = send(fd, line.data() + sent, line.size() - sent, 0);
#endif
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const int64_t now = ipcNowMs();
            if (now >= deadline) {
                return false;
            }
            const int64_t rem = deadline - now;
            const int waitMs = static_cast<int>(rem > 25 ? 25 : rem);
            pollfd pfd {};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            const int prc = poll(&pfd, 1, waitMs);
            if (prc < 0 && errno != EINTR) {
                return false;
            }
            if (prc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                return false;
            }
        } else {
            return false;
        }
    }
    return true;
}

void IpcServer::broadcast(const nlohmann::json& eventObj) {
    std::string line;
    try {
        line = eventObj.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    } catch (const std::exception& ex) {
        PSC_LOG_ERROR("IPC", std::string("broadcast JSON dump failed: ") + ex.what());
        return;
    }
    std::lock_guard<std::mutex> lock(clientsMutex_);
    for (size_t i = 0; i < clients_.size();) {
        if (!sendLine(clients_[i].fd, line)) {
            dropClientLocked(i);
        } else {
            ++i;
        }
    }
}

void IpcServer::sendTo(int clientFd, const nlohmann::json& eventObj) {
    std::string line;
    try {
        line = eventObj.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    } catch (const std::exception& ex) {
        PSC_LOG_ERROR("IPC", std::string("sendTo JSON dump failed: ") + ex.what());
        return;
    }
    std::lock_guard<std::mutex> lock(clientsMutex_);
    for (size_t i = 0; i < clients_.size(); ++i) {
        if (clients_[i].fd == clientFd) {
            if (!sendLine(clientFd, line)) {
                dropClientLocked(i);
            }
            break;
        }
    }
}

void IpcServer::dropClientLocked(size_t idx) {
    if (idx < clients_.size()) {
        if (clients_[idx].fd >= 0) {
            close(clients_[idx].fd);
        }
        clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(idx));
        PSC_LOG_INFO("IPC", "UI client disconnected (daemon stays active)");
    }
}

void IpcServer::acceptAndPollLoop() {
    while (running_.load(std::memory_order_relaxed)) {
        fd_set readSet;
        FD_ZERO(&readSet);
        FD_SET(listenFd_, &readSet);
        int maxFd = listenFd_;

        {
            std::lock_guard<std::mutex> lock(clientsMutex_);
            for (const auto& c : clients_) {
                if (c.fd >= 0) {
                    FD_SET(c.fd, &readSet);
                    if (c.fd > maxFd) {
                        maxFd = c.fd;
                    }
                }
            }
        }

        timeval tv { 0, 50000 };  // 50 ms
        const int ready = select(maxFd + 1, &readSet, nullptr, nullptr, &tv);
        if (ready <= 0) {
            continue;
        }

        if (FD_ISSET(listenFd_, &readSet)) {
            sockaddr_in cliAddr {};
            socklen_t cliLen = sizeof(cliAddr);
            const int cliFd = accept(listenFd_, reinterpret_cast<sockaddr*>(&cliAddr), &cliLen);
            if (cliFd >= 0) {
                int yes = 1;
                setsockopt(cliFd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
                setsockopt(cliFd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
                const int fl = fcntl(cliFd, F_GETFL, 0);
                if (fl >= 0) {
                    fcntl(cliFd, F_SETFL, fl | O_NONBLOCK);
                }

                PSC_LOG_INFO("IPC", "accept() ok fd=" + std::to_string(cliFd));
                {
                    std::lock_guard<std::mutex> lock(clientsMutex_);
                    clients_.push_back(ClientConn{cliFd, ""});
                }
                PSC_LOG_INFO("IPC", "UI client connected");

                if (onCommand_) {
                    onCommand_(cliFd, nlohmann::json{{"cmd", "get_state"}});
                }
            }
        }

        std::vector<std::pair<int, nlohmann::json>> pendingCmds;
        {
            std::lock_guard<std::mutex> lock(clientsMutex_);
            char buf[4096];
            for (size_t i = 0; i < clients_.size();) {
                const int fd = clients_[i].fd;
                if (!FD_ISSET(fd, &readSet)) {
                    ++i;
                    continue;
                }

                bool alive = true;
                while (true) {
                    const ssize_t n = recv(fd, buf, sizeof(buf), 0);
                    if (n > 0) {
                        clients_[i].rxBuffer.append(buf, static_cast<size_t>(n));
                    } else if (n == 0) {
                        alive = false;
                        break;
                    } else {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            break;
                        }
                        if (errno == EINTR) {
                            continue;
                        }
                        alive = false;
                        break;
                    }
                }

                size_t nlPos = std::string::npos;
                while ((nlPos = clients_[i].rxBuffer.find('\n')) != std::string::npos) {
                    std::string line = clients_[i].rxBuffer.substr(0, nlPos);
                    clients_[i].rxBuffer.erase(0, nlPos + 1);
                    if (line.empty()) {
                        continue;
                    }
                    try {
                        auto j = nlohmann::json::parse(line);
                        pendingCmds.emplace_back(fd, std::move(j));
                    } catch (...) {
                    }
                }

                if (!alive) {
                    dropClientLocked(i);
                } else {
                    ++i;
                }
            }
        }

        if (onCommand_) {
            for (const auto& item : pendingCmds) {
                onCommand_(item.first, item.second);
            }
        }
    }
}

}  // namespace pscordia
