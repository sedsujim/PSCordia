#pragma once

#include <cstdint>
#include <deque>
#include <nlohmann/json.hpp>
#include <string>

namespace pscordia {

/**
 * Cliente TCP no bloqueante usado por PSCordia.pkg para controlar pscordiad (127.0.0.1:41907).
 */
class IpcClient {
public:
    IpcClient() = default;
    ~IpcClient();

    IpcClient(const IpcClient&) = delete;
    IpcClient& operator=(const IpcClient&) = delete;

    void setPort(uint16_t port) { port_ = port; }
    bool isConnected() const { return connected_; }

    // Intenta conectar (con backoff de 2s) y lee eventos pendientes sin bloquear el hilo de UI.
    void update(uint64_t nowMs);
    void disconnect();

    bool sendCommand(const nlohmann::json& cmd);
    bool popEvent(nlohmann::json& outEvent);

private:
    bool tryConnect();

    int sockFd_ = -1;
    uint16_t port_ = 41907;
    bool connected_ = false;
    uint64_t lastConnectAttemptMs_ = 0;

    std::string rxBuffer_;
    std::deque<nlohmann::json> rxEvents_;
};

}  // namespace pscordia
