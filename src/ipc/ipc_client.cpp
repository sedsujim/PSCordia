#include "pscordia/ipc/ipc_client.hpp"
#include "pscordia/core/logger.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace pscordia {

IpcClient::~IpcClient() {
    disconnect();
}

void IpcClient::disconnect() {
    if (sockFd_ >= 0) {
        close(sockFd_);
        sockFd_ = -1;
    }
    connected_ = false;
    rxBuffer_.clear();
}

bool IpcClient::tryConnect() {
    disconnect();

    sockFd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (sockFd_ < 0) {
        return false;
    }

    int yes = 1;
    setsockopt(sockFd_, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
    setsockopt(sockFd_, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif

    // Timeout corto de conexión para no congelar el arranque UI si el daemon está apagado
    timeval tv { 0, 150000 };
    setsockopt(sockFd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(sockFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(sockFd_);
        sockFd_ = -1;
        return false;
    }

    const int fl = fcntl(sockFd_, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(sockFd_, F_SETFL, fl | O_NONBLOCK);
    }

    connected_ = true;
    PSC_LOG_INFO("IPC-UI", "Connected to pscordiad on 127.0.0.1:" + std::to_string(port_));
    return true;
}

void IpcClient::update(uint64_t nowMs) {
    if (!connected_) {
        if (lastConnectAttemptMs_ == 0 || (nowMs - lastConnectAttemptMs_) >= 2000) {
            lastConnectAttemptMs_ = nowMs;
            tryConnect();
        }
        return;
    }

    char buf[4096];
    while (true) {
        const ssize_t n = recv(sockFd_, buf, sizeof(buf), 0);
        if (n > 0) {
            rxBuffer_.append(buf, static_cast<size_t>(n));
        } else if (n == 0) {
            PSC_LOG_WARN("IPC-UI", "Disconnected from pscordiad");
            disconnect();
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            disconnect();
            return;
        }
    }

    size_t nlPos = std::string::npos;
    while ((nlPos = rxBuffer_.find('\n')) != std::string::npos) {
        std::string line = rxBuffer_.substr(0, nlPos);
        rxBuffer_.erase(0, nlPos + 1);
        if (line.empty()) {
            continue;
        }
        try {
            rxEvents_.push_back(nlohmann::json::parse(line));
        } catch (...) {
        }
    }
}

bool IpcClient::sendCommand(const nlohmann::json& cmd) {
    if (!connected_ || sockFd_ < 0) {
        return false;
    }
    const std::string line = cmd.dump() + "\n";
    size_t sent = 0;
    while (sent < line.size()) {
#ifdef MSG_NOSIGNAL
        const ssize_t n = send(sockFd_, line.data() + sent, line.size() - sent, MSG_NOSIGNAL);
#else
        const ssize_t n = send(sockFd_, line.data() + sent, line.size() - sent, 0);
#endif
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            continue;
        } else {
            disconnect();
            return false;
        }
    }
    return true;
}

bool IpcClient::popEvent(nlohmann::json& outEvent) {
    if (rxEvents_.empty()) {
        return false;
    }
    outEvent = std::move(rxEvents_.front());
    rxEvents_.pop_front();
    return true;
}

}  // namespace pscordia
