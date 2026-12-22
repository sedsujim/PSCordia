#include "pscordia/discord/remote_auth.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/discord/auth_profile.hpp"
#include "pscordia/discord/qrcodegen.hpp"
#include "pscordia/discord/tls_websocket.hpp"
#include "pscordia/platform/ps4_random.hpp"

#include <chrono>
#include <cstring>
#include <curl/curl.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#include <nlohmann/json.hpp>
#include <vector>

namespace pscordia {

namespace {

constexpr const char* kRemoteAuthGatewayUrl = "wss://remote-auth-gateway.discord.gg/?v=2";
constexpr const char* kRemoteAuthLoginUrl = "https://discord.com/api/v9/users/@me/remote-auth/login";
constexpr const char* kDiscordExperimentsUrl = "https://discord.com/api/v9/experiments";

std::string base64UrlNoPad(const uint8_t* data, size_t len) {
    std::string b64 = AuthProfile::base64Encode(std::string(reinterpret_cast<const char*>(data), len));
    for (char& c : b64) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    while (!b64.empty() && b64.back() == '=') {
        b64.pop_back();
    }
    return b64;
}

bool base64Decode(const std::string& in, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve((in.size() * 3) / 4);

    auto val = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };

    uint32_t accum = 0;
    int bits = -8;
    for (unsigned char c : in) {
        if (c == '=') break;
        const int v = val(c);
        if (v < 0) continue;
        accum = (accum << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<uint8_t>((accum >> bits) & 0xFFu));
            bits -= 8;
        }
    }
    return !out.empty();
}

size_t curlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    const size_t total = size * nmemb;
    out->append(ptr, total);
    return total;
}

struct RsaSession {
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_pk_context pk;
    bool ready = false;

    RsaSession() {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        mbedtls_pk_init(&pk);
    }

    ~RsaSession() {
        mbedtls_pk_free(&pk);
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
    }

    bool generate(std::string& outEncodedSpkiB64, std::string& outError) {
        mbedtls_entropy_add_source(
            &entropy,
            &mbedtlsPs4EntropySource,
            nullptr,
            32,
            MBEDTLS_ENTROPY_SOURCE_STRONG);

        const char* pers = "pscordia_remote_auth_rsa";
        int rc = mbedtls_ctr_drbg_seed(
            &drbg,
            mbedtls_entropy_func,
            &entropy,
            reinterpret_cast<const unsigned char*>(pers),
            std::strlen(pers));
        if (rc != 0) {
            outError = "ctr_drbg_seed failed";
            return false;
        }

        rc = mbedtls_pk_setup(&pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA));
        if (rc != 0) {
            outError = "pk_setup(RSA) failed";
            return false;
        }

        mbedtls_rsa_context* rsa = mbedtls_pk_rsa(pk);
        rc = mbedtls_rsa_gen_key(rsa, mbedtls_ctr_drbg_random, &drbg, 2048, 65537);
        if (rc != 0) {
            outError = "RSA-2048 keygen failed";
            return false;
        }

#if MBEDTLS_VERSION_MAJOR >= 3
        rc = mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA256);
        if (rc != 0) {
            outError = "rsa_set_padding(OAEP-SHA256) failed";
            return false;
        }
#else
        mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA256);
#endif

        unsigned char derBuf[1024] {};
        const int derLen = mbedtls_pk_write_pubkey_der(&pk, derBuf, sizeof(derBuf));
        if (derLen <= 0) {
            outError = "pk_write_pubkey_der failed";
            return false;
        }

        const unsigned char* derStart = derBuf + sizeof(derBuf) - static_cast<size_t>(derLen);
        outEncodedSpkiB64 = AuthProfile::base64Encode(
            std::string(reinterpret_cast<const char*>(derStart), static_cast<size_t>(derLen)));
        ready = true;
        return true;
    }

    bool decryptOaepSha256(const std::string& b64Cipher, std::vector<uint8_t>& outPlain) {
        if (!ready) {
            return false;
        }
        std::vector<uint8_t> cipher;
        if (!base64Decode(b64Cipher, cipher)) {
            return false;
        }

        mbedtls_rsa_context* rsa = mbedtls_pk_rsa(pk);
        const size_t expectedLen = mbedtls_rsa_get_len(rsa);
        if (cipher.size() != expectedLen) {
            return false;
        }

        unsigned char plainBuf[512] {};
        size_t olen = 0;
#if MBEDTLS_VERSION_MAJOR >= 3
        const int rc = mbedtls_rsa_rsaes_oaep_decrypt(
            rsa,
            mbedtls_ctr_drbg_random,
            &drbg,
            nullptr,
            0,
            &olen,
            cipher.data(),
            plainBuf,
            sizeof(plainBuf));
#else
        const int rc = mbedtls_rsa_rsaes_oaep_decrypt(
            rsa,
            mbedtls_ctr_drbg_random,
            &drbg,
            MBEDTLS_RSA_PRIVATE,
            nullptr,
            0,
            &olen,
            cipher.data(),
            plainBuf,
            sizeof(plainBuf));
#endif
        if (rc != 0) {
            return false;
        }
        outPlain.assign(plainBuf, plainBuf + olen);
        return true;
    }
};

bool exchangeRemoteAuthTicket(const AppConfig& cfg,
                              const AuthProfile& auth,
                              const std::string& ticket,
                              std::string& outEncryptedToken,
                              std::string& outError) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        outError = "curl_easy_init failed";
        return false;
    }

    const std::string locale = cfg.locale.empty() ? std::string("en-US") : cfg.locale;
    const std::string caPath = resolveCaBundlePath();

    // Enable libcurl's in-memory cookie jar so __dcfduid / __sdcfduid / _cfuvid from /experiments
    // are automatically attached to the subsequent POST /users/@me/remote-auth/login request.
    curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (cfg.verifyTls && !caPath.empty()) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_CAINFO, caPath.c_str());
    } else {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }

    // Step 1: Pre-flight GET /api/v9/experiments to obtain Discord X-Fingerprint & session cookies.
    std::string fingerprint;
    {
        std::string expResp;
        curl_slist* expHeaders = nullptr;
        expHeaders = curl_slist_append(expHeaders, "Accept: */*");
        expHeaders = curl_slist_append(expHeaders, "Accept-Language: en-US,en;q=0.9");
        expHeaders = curl_slist_append(expHeaders, ("User-Agent: " + auth.userAgent()).c_str());
        expHeaders = curl_slist_append(expHeaders, ("X-Super-Properties: " + auth.superPropertiesBase64()).c_str());
        expHeaders = curl_slist_append(expHeaders, ("X-Discord-Locale: " + locale).c_str());
        expHeaders = curl_slist_append(expHeaders, "Referer: https://discord.com/login");
        expHeaders = curl_slist_append(expHeaders, "Sec-Fetch-Dest: empty");
        expHeaders = curl_slist_append(expHeaders, "Sec-Fetch-Mode: cors");
        expHeaders = curl_slist_append(expHeaders, "Sec-Fetch-Site: same-origin");

        curl_easy_setopt(curl, CURLOPT_URL, kDiscordExperimentsUrl);
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, expHeaders);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &expResp);

        const CURLcode expRes = curl_easy_perform(curl);
        long expCode = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &expCode);
        curl_slist_free_all(expHeaders);

        if (expRes == CURLE_OK && expCode >= 200 && expCode < 300) {
            try {
                auto ej = nlohmann::json::parse(expResp);
                fingerprint = ej.value("fingerprint", "");
            } catch (...) {
            }
        }
        PSC_LOG_INFO("QRAUTH", "Pre-flight /experiments HTTP " + std::to_string(expCode) +
                               " fp=" + (fingerprint.empty() ? std::string("none") : std::string("ok")));
    }

    // Step 2: POST /api/v9/users/@me/remote-auth/login with X-Fingerprint + browser headers + cookies.
    const std::string body = nlohmann::json{{"ticket", ticket}}.dump();
    std::string response;

    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: */*");
    headers = curl_slist_append(headers, "Accept-Language: en-US,en;q=0.9");
    headers = curl_slist_append(headers, ("User-Agent: " + auth.userAgent()).c_str());
    headers = curl_slist_append(headers, ("X-Super-Properties: " + auth.superPropertiesBase64()).c_str());
    headers = curl_slist_append(headers, ("X-Discord-Locale: " + locale).c_str());
    headers = curl_slist_append(headers, "X-Discord-Timezone: UTC");
    if (!fingerprint.empty()) {
        headers = curl_slist_append(headers, ("X-Fingerprint: " + fingerprint).c_str());
    }
    headers = curl_slist_append(headers, "Origin: https://discord.com");
    headers = curl_slist_append(headers, "Referer: https://discord.com/login");
    headers = curl_slist_append(headers, "Sec-Fetch-Dest: empty");
    headers = curl_slist_append(headers, "Sec-Fetch-Mode: cors");
    headers = curl_slist_append(headers, "Sec-Fetch-Site: same-origin");

    curl_easy_setopt(curl, CURLOPT_URL, kRemoteAuthLoginUrl);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);

    const CURLcode res = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        outError = std::string("Ticket exchange failed: ") + curl_easy_strerror(res);
        return false;
    }
    if (httpCode < 200 || httpCode >= 300) {
        PSC_LOG_ERROR("QRAUTH", "Ticket exchange HTTP " + std::to_string(httpCode) +
                                " body=" + response.substr(0, 320));
        try {
            auto ej = nlohmann::json::parse(response);
            if (ej.contains("captcha_key") || ej.contains("captcha_service")) {
                outError = "Discord required CAPTCHA for QR login on this IP/account. Retry or paste token in /data/pscordia/config.json";
                return false;
            }
            if (ej.contains("message") && ej["message"].is_string() && !ej["message"].get<std::string>().empty()) {
                outError = "Discord HTTP " + std::to_string(httpCode) + ": " + ej["message"].get<std::string>();
                return false;
            }
        } catch (...) {
        }
        outError = "Discord ticket exchange HTTP " + std::to_string(httpCode);
        return false;
    }

    try {
        auto j = nlohmann::json::parse(response);
        outEncryptedToken = j.value("encrypted_token", "");
        if (outEncryptedToken.empty()) {
            outError = "No encrypted_token in Discord response";
            return false;
        }
        return true;
    } catch (const std::exception& ex) {
        outError = std::string("Invalid JSON in ticket exchange: ") + ex.what();
        return false;
    }
}

std::string parseUsernameFromUserPayload(const std::string& decrypted) {
    // Format: "<user_id>:<discriminator>:<avatar_hash>:<username>"
    const size_t lastColon = decrypted.rfind(':');
    if (lastColon != std::string::npos && lastColon + 1 < decrypted.size()) {
        return decrypted.substr(lastColon + 1);
    }
    return {};
}

}  // namespace

RemoteAuthClient::~RemoteAuthClient() {
    stop();
}

void RemoteAuthClient::start(const AppConfig& baseConfig) {
    stop();
    {
        std::lock_guard<std::mutex> lk(mutex_);
        snap_ = RemoteAuthSnapshot{};
        snap_.status = RemoteAuthStatus::GeneratingKeys;
        snap_.statusDetail = "Generating RSA-2048 keypair...";
    }
    running_.store(true, std::memory_order_relaxed);
    if (!worker_.start([this, baseConfig]() { workerLoop(baseConfig); }, 1024u * 1024u)) {
        running_.store(false, std::memory_order_relaxed);
        setState(RemoteAuthStatus::Error, "Failed to start QR login thread");
    }
}

void RemoteAuthClient::stop() {
    running_.store(false, std::memory_order_relaxed);
    if (worker_.joinable()) {
        worker_.join();
    }
}

RemoteAuthSnapshot RemoteAuthClient::snapshot() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return snap_;
}

std::string RemoteAuthClient::consumeToken() {
    std::lock_guard<std::mutex> lk(mutex_);
    std::string out = std::move(snap_.token);
    snap_.token.clear();
    return out;
}

void RemoteAuthClient::setState(RemoteAuthStatus st, const std::string& detail) {
    std::lock_guard<std::mutex> lk(mutex_);
    snap_.status = st;
    if (!detail.empty()) {
        snap_.statusDetail = detail;
    }
}

void RemoteAuthClient::workerLoop(AppConfig baseConfig) {
    try {
        initPs4Crypto();
        baseConfig.accountType = AccountType::User;
        AuthProfile auth(baseConfig);

        PSC_LOG_INFO("QRAUTH", "Generating RSA-2048 keypair for Discord Remote Auth v2...");
        RsaSession rsa;
        std::string encodedPubKey;
        std::string err;
        if (!rsa.generate(encodedPubKey, err)) {
            PSC_LOG_ERROR("QRAUTH", err);
            setState(RemoteAuthStatus::Error, err);
            running_.store(false);
            return;
        }
        if (!running_.load(std::memory_order_relaxed)) {
            return;
        }

        setState(RemoteAuthStatus::Connecting, "Connecting to Discord Remote Auth...");
        TlsWebSocket ws;
        const std::string caPath = resolveCaBundlePath();
        if (!ws.connect(kRemoteAuthGatewayUrl, caPath, baseConfig.verifyTls, auth.userAgent(), err)) {
            PSC_LOG_ERROR("QRAUTH", "Remote Auth WS connect failed: " + err);
            setState(RemoteAuthStatus::Error, err);
            running_.store(false);
            return;
        }
        PSC_LOG_INFO("QRAUTH", "Connected to Discord Remote Auth v2 gateway");

        int heartbeatMs = 41250;
        auto lastHb = std::chrono::system_clock::now();

        while (running_.load(std::memory_order_relaxed) && ws.isConnected()) {
            WsFrame frame;
            const int rc = ws.pollFrame(frame, 100);
            if (rc > 0 && frame.opcode == WsOpcode::Text) {
                const std::string raw(frame.payload.begin(), frame.payload.end());
                nlohmann::json j;
                try {
                    j = nlohmann::json::parse(raw);
                } catch (...) {
                    continue;
                }

                const std::string op = j.value("op", "");
                if (op == "hello") {
                    heartbeatMs = j.value("heartbeat_interval", 41250);
                    lastHb = std::chrono::system_clock::now();
                    nlohmann::json initMsg = {
                        {"op", "init"},
                        {"encoded_public_key", encodedPubKey}
                    };
                    ws.sendText(initMsg.dump());
                    PSC_LOG_INFO("QRAUTH", "Sent init with RSA-2048 SPKI public key");
                } else if (op == "nonce_proof") {
                    const std::string encNonce = j.value("encrypted_nonce", "");
                    std::vector<uint8_t> plainNonce;
                    if (!rsa.decryptOaepSha256(encNonce, plainNonce)) {
                        PSC_LOG_ERROR("QRAUTH", "Failed to decrypt encrypted_nonce");
                        setState(RemoteAuthStatus::Error, "RSA nonce decryption failed");
                        break;
                    }
                    uint8_t digest[32] {};
#if MBEDTLS_VERSION_MAJOR >= 3
                    mbedtls_sha256(plainNonce.data(), plainNonce.size(), digest, 0);
#else
                    mbedtls_sha256_ret(plainNonce.data(), plainNonce.size(), digest, 0);
#endif
                    const std::string proof = base64UrlNoPad(digest, sizeof(digest));
                    nlohmann::json reply = {
                        {"op", "nonce_proof"},
                        {"proof", proof}
                    };
                    ws.sendText(reply.dump());
                    PSC_LOG_INFO("QRAUTH", "Sent SHA-256 nonce_proof");
                } else if (op == "pending_remote_init") {
                    const std::string fp = j.value("fingerprint", "");
                    if (!fp.empty()) {
                        const std::string qrUrl = "https://discord.com/ra/" + fp;
                        const auto qr = qrcodegen::QrCode::encodeText(qrUrl.c_str(), qrcodegen::QrCode::Ecc::LOW);
                        const int sz = qr.getSize();
                        std::vector<uint8_t> mods(static_cast<size_t>(sz * sz), 0);
                        for (int y = 0; y < sz; ++y) {
                            for (int x = 0; x < sz; ++x) {
                                mods[static_cast<size_t>(y * sz + x)] = qr.getModule(x, y) ? 1u : 0u;
                            }
                        }
                        {
                            std::lock_guard<std::mutex> lk(mutex_);
                            snap_.status = RemoteAuthStatus::ReadyForScan;
                            snap_.qrUrl = qrUrl;
                            snap_.qrSize = sz;
                            snap_.qrModules = std::move(mods);
                            snap_.statusDetail = "Scan with the Discord mobile app";
                        }
                        PSC_LOG_INFO("QRAUTH", "QR code ready (" + std::to_string(sz) + "x" + std::to_string(sz) + ")");
                    }
                } else if (op == "pending_ticket") {
                    const std::string encUser = j.value("encrypted_user_payload", "");
                    std::vector<uint8_t> plainUser;
                    std::string uname;
                    if (!encUser.empty() && rsa.decryptOaepSha256(encUser, plainUser)) {
                        uname = parseUsernameFromUserPayload(
                            std::string(plainUser.begin(), plainUser.end()));
                    }
                    {
                        std::lock_guard<std::mutex> lk(mutex_);
                        snap_.status = RemoteAuthStatus::ScannedWaitingConfirm;
                        snap_.scannedUsername = uname;
                        snap_.statusDetail = uname.empty()
                            ? "Scanned! Tap 'Yes, log me in' on your phone."
                            : ("Scanned by @" + uname + " — confirm login on your phone.");
                    }
                    PSC_LOG_INFO("QRAUTH", "QR scanned by @" + uname);
                } else if (op == "pending_login") {
                    const std::string ticket = j.value("ticket", "");
                    setState(RemoteAuthStatus::ExchangingTicket, "Completing Discord login...");
                    std::string encToken;
                    std::string exErr;
                    if (!exchangeRemoteAuthTicket(baseConfig, auth, ticket, encToken, exErr)) {
                        PSC_LOG_ERROR("QRAUTH", exErr);
                        setState(RemoteAuthStatus::Error, exErr);
                        break;
                    }
                    std::vector<uint8_t> plainToken;
                    if (!rsa.decryptOaepSha256(encToken, plainToken) || plainToken.empty()) {
                        PSC_LOG_ERROR("QRAUTH", "Failed to decrypt encrypted_token");
                        setState(RemoteAuthStatus::Error, "Token decryption failed");
                        break;
                    }
                    {
                        std::lock_guard<std::mutex> lk(mutex_);
                        snap_.token.assign(plainToken.begin(), plainToken.end());
                        snap_.status = RemoteAuthStatus::Success;
                        snap_.statusDetail = "Signed in! Saving session...";
                    }
                    PSC_LOG_INFO("QRAUTH", "Remote Auth v2 login succeeded!");
                    break;
                } else if (op == "finish") {
                    const std::string encToken = j.value("encrypted_token", "");
                    std::vector<uint8_t> plainToken;
                    if (!encToken.empty() && rsa.decryptOaepSha256(encToken, plainToken) && !plainToken.empty()) {
                        std::lock_guard<std::mutex> lk(mutex_);
                        snap_.token.assign(plainToken.begin(), plainToken.end());
                        snap_.status = RemoteAuthStatus::Success;
                        snap_.statusDetail = "Signed in! Saving session...";
                        PSC_LOG_INFO("QRAUTH", "Remote Auth finish login succeeded!");
                        break;
                    }
                } else if (op == "cancel") {
                    PSC_LOG_WARN("QRAUTH", "Login canceled on mobile device");
                    setState(RemoteAuthStatus::Canceled, "Login canceled on phone. Press [X] for a new QR.");
                    break;
                }
            } else if (rc < 0) {
                const auto curSt = snapshot().status;
                if (curSt != RemoteAuthStatus::Success &&
                    curSt != RemoteAuthStatus::Canceled &&
                    curSt != RemoteAuthStatus::Error) {
                    PSC_LOG_WARN("QRAUTH", "Remote Auth WS closed code=" + std::to_string(frame.closeCode));
                    setState(RemoteAuthStatus::Expired, "QR expired. Press [X] to generate a new QR code.");
                }
                break;
            }

            const auto now = std::chrono::system_clock::now();
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastHb).count();
            if (elapsed < 0) {
                lastHb = now;
            } else if (elapsed >= heartbeatMs) {
                ws.sendText("{\"op\":\"heartbeat\"}");
                lastHb = now;
            }
        }

        ws.close(1000);
    } catch (const std::exception& ex) {
        PSC_LOG_ERROR("QRAUTH", std::string("Exception: ") + ex.what());
        setState(RemoteAuthStatus::Error, ex.what());
    } catch (...) {
        PSC_LOG_ERROR("QRAUTH", "Unknown exception in RemoteAuthClient");
        setState(RemoteAuthStatus::Error, "Unexpected QR auth error");
    }

    running_.store(false, std::memory_order_relaxed);
}

}  // namespace pscordia
