#pragma once

#include "pscordia/core/config.hpp"
#include "pscordia/core/thread_util.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace pscordia {

enum class RemoteAuthStatus {
    Idle = 0,
    GeneratingKeys = 1,
    Connecting = 2,
    ReadyForScan = 3,
    ScannedWaitingConfirm = 4,
    ExchangingTicket = 5,
    Success = 6,
    Canceled = 7,
    Expired = 8,
    Error = 9
};

struct RemoteAuthSnapshot {
    RemoteAuthStatus status = RemoteAuthStatus::Idle;
    std::string qrUrl;
    int qrSize = 0;
    std::vector<uint8_t> qrModules;  // qrSize * qrSize (1 = dark module, 0 = light)
    std::string scannedUsername;
    std::string statusDetail;
    std::string token;
};

/**
 * Native Discord Remote Auth v2 client (QR code login) for PS4.
 * Runs inside the UI process using mbedTLS RSA-2048 OAEP-SHA256 + TlsWebSocket + libcurl
 * so the background daemon keeps its strict 12 MB FMEM footprint.
 */
class RemoteAuthClient {
public:
    RemoteAuthClient() = default;
    ~RemoteAuthClient();

    RemoteAuthClient(const RemoteAuthClient&) = delete;
    RemoteAuthClient& operator=(const RemoteAuthClient&) = delete;

    void start(const AppConfig& baseConfig);
    void stop();

    bool isRunning() const { return running_.load(std::memory_order_relaxed); }
    RemoteAuthSnapshot snapshot() const;
    std::string consumeToken();

private:
    void workerLoop(AppConfig baseConfig);
    void setState(RemoteAuthStatus st, const std::string& detail = "");

    std::atomic<bool> running_{false};
    LargeStackThread worker_;

    mutable std::mutex mutex_;
    RemoteAuthSnapshot snap_;
};

}  // namespace pscordia
