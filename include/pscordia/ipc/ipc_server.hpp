#pragma once

#include "pscordia/core/thread_util.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace pscordia {

/**
 * Servidor TCP loopback (127.0.0.1:41907) NDJSON del daemon pscordiad.
 * Permite conectar, cerrar o reconectar la UI (.pkg) sin interrumpir llamadas activas.
 */
class IpcServer {
public:
    using CommandHandler = std::function<void(int clientFd, const nlohmann::json& cmd)>;

    IpcServer() = default;
    ~IpcServer();

    IpcServer(const IpcServer&) = delete;
    IpcServer& operator=(const IpcServer&) = delete;

    bool start(uint16_t port, CommandHandler onCommand);
    void stop();
    uint16_t port() const { return port_; }

    void broadcast(const nlohmann::json& eventObj);
    void sendTo(int clientFd, const nlohmann::json& eventObj);
    size_t clientCount() const;

private:
    struct ClientConn {
        int fd = -1;
        std::string rxBuffer;
    };

    void acceptAndPollLoop();
    void dropClientLocked(size_t idx);
    static bool sendLine(int fd, const std::string& line);

    int listenFd_ = -1;
    uint16_t port_ = 41907;
    std::atomic<bool> running_{false};
    CommandHandler onCommand_;
    LargeStackThread thread_;

    mutable std::mutex clientsMutex_;
    std::vector<ClientConn> clients_;
};

}  // namespace pscordia
