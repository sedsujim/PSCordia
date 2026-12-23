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
    AccountType accountType = AccountType::User;
    std::string userAgent;
};

/**
 * Local Wi-Fi QR Web Setup server for PS4 (http://<PS4-LAN-IP>:8088).
 * Lets the user scan a QR code on TV (or open the URL on PC/phone on the same Wi-Fi)
 * to save their Discord token directly into config.json with zero FTP and zero Discord CAPTCHA.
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
    AccountType consumeAccountType() const;
    std::string consumeUserAgent() const;

private:
    void workerLoop(AppConfig baseConfig);
    void setState(RemoteAuthStatus st, const std::string& detail = "");

    std::atomic<bool> running_{false};
    LargeStackThread worker_;

    mutable std::mutex mutex_;
    RemoteAuthSnapshot snap_;
};

enum class DirectLoginOutcome {
    Success = 0,
    NeedsMfa = 1,
    CaptchaRequired = 2,
    Error = 3
};

struct DirectLoginResult {
    DirectLoginOutcome outcome = DirectLoginOutcome::Error;
    std::string token;
    std::string mfaTicket;
    std::string error;
};

/**
 * Direct Discord email + password login (and optional 2FA TOTP step) via HTTPS.
 * Never persists passwords to disk; only returns the resulting Discord session token.
 */
DirectLoginResult loginWithEmailPassword(const AppConfig& cfg,
                                         const std::string& email,
                                         const std::string& password);

DirectLoginResult submitMfaTotpCode(const AppConfig& cfg,
                                    const std::string& mfaTicket,
                                    const std::string& totpCode);

}  // namespace pscordia
