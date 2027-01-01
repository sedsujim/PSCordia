#include "pscordia/voice/voice_engine.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/platform/ps4_random.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <mbedtls/gcm.h>
#include <netdb.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <opus/opus.h>
#include <sodium.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace pscordia {

namespace {

uint16_t readBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t readBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void writeBe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

void writeBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

uint64_t parseSnowflake(const std::string& s) {
    if (s.empty()) {
        return 0;
    }
    return std::strtoull(s.c_str(), nullptr, 10);
}

bool encryptVoiceAes256Gcm(const uint8_t key[32],
                           const uint8_t nonce12[12],
                           const uint8_t* aad,
                           size_t aadLen,
                           const uint8_t* plain,
                           size_t plainLen,
                           uint8_t* cipherOut,
                           uint8_t tagOut[16]) {
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_crypt_and_tag(
            &ctx, MBEDTLS_GCM_ENCRYPT, plainLen, nonce12, 12, aad, aadLen, plain, cipherOut, 16, tagOut);
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
}

bool decryptVoiceAes256Gcm(const uint8_t key[32],
                           const uint8_t nonce12[12],
                           const uint8_t* aad,
                           size_t aadLen,
                           const uint8_t* cipher,
                           size_t cipherLen,
                           const uint8_t tag[16],
                           uint8_t* plainOut) {
    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_auth_decrypt(
            &ctx, cipherLen, nonce12, 12, aad, aadLen, tag, 16, cipher, plainOut);
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
}

bool parseVoiceStrictUint16(const nlohmann::json& obj, const char* key, uint16_t& out) {
    if (!obj.contains(key)) {
        return false;
    }
    const auto& v = obj[key];
    if (v.is_boolean() || !v.is_number_integer()) {
        return false;
    }
    if (v.is_number_unsigned()) {
        const uint64_t n = v.get<uint64_t>();
        if (n > 65535ULL) {
            return false;
        }
        out = static_cast<uint16_t>(n);
        return true;
    }
    const int64_t n = v.get<int64_t>();
    if (n < 0 || n > 65535) {
        return false;
    }
    out = static_cast<uint16_t>(n);
    return true;
}

bool parseVoiceStrictUint32(const nlohmann::json& obj, const char* key, uint32_t& out) {
    if (!obj.contains(key)) {
        return false;
    }
    const auto& v = obj[key];
    if (v.is_boolean() || !v.is_number_integer()) {
        return false;
    }
    if (v.is_number_unsigned()) {
        const uint64_t n = v.get<uint64_t>();
        if (n > 0xFFFFFFFFULL) {
            return false;
        }
        out = static_cast<uint32_t>(n);
        return true;
    }
    const int64_t n = v.get<int64_t>();
    if (n < 0 || n > 0xFFFFFFFFLL) {
        return false;
    }
    out = static_cast<uint32_t>(n);
    return true;
}

bool parseVoiceStrictPort(const nlohmann::json& obj, const char* key, uint16_t& out) {
    if (!parseVoiceStrictUint16(obj, key, out)) {
        return false;
    }
    return out >= 1;
}

bool parseVoiceStrictString(const nlohmann::json& obj, const char* key, std::string& out) {
    if (!obj.contains(key) || !obj[key].is_string()) {
        return false;
    }
    out = obj[key].get<std::string>();
    return true;
}

bool parseVoiceStrictInt(const nlohmann::json& obj, const char* key, int& out) {
    if (!obj.contains(key)) {
        return false;
    }
    const auto& v = obj[key];
    if (v.is_boolean() || !v.is_number_integer()) {
        return false;
    }
    const int64_t n = v.get<int64_t>();
    if (n < -2147483648LL || n > 2147483647LL) {
        return false;
    }
    out = static_cast<int>(n);
    return true;
}

std::string selectVoiceTransportMode(const nlohmann::json& readyData, bool& outUseAes256Gcm) {
    if (!readyData.contains("modes") || !readyData["modes"].is_array()) {
        return {};
    }
    bool hasXChaCha = false;
    bool hasAesGcm = false;
    for (const auto& m : readyData["modes"]) {
        if (!m.is_string()) {
            continue;
        }
        const std::string ms = m.get<std::string>();
        if (ms == "aead_xchacha20_poly1305_rtpsize") {
            hasXChaCha = true;
        } else if (ms == "aead_aes256_gcm_rtpsize") {
            hasAesGcm = true;
        }
    }
    if (hasAesGcm) {
        outUseAes256Gcm = true;
        return "aead_aes256_gcm_rtpsize";
    }
    if (hasXChaCha) {
        outUseAes256Gcm = false;
        return "aead_xchacha20_poly1305_rtpsize";
    }
    return {};
}

bool extractValidatedSecretKey(const nlohmann::json& d, uint8_t outKey[32]) {
    if (!d.contains("secret_key") || !d["secret_key"].is_array() || d["secret_key"].size() != 32) {
        return false;
    }
    for (size_t i = 0; i < 32; ++i) {
        const auto& el = d["secret_key"][i];
        if (el.is_boolean() || !el.is_number_integer()) {
            return false;
        }
        const int64_t v = el.get<int64_t>();
        if (v < 0 || v > 255) {
            return false;
        }
        outKey[i] = static_cast<uint8_t>(v);
    }
    return true;
}

int64_t nowSystemMs() {
#ifdef __PS4__
    struct timespec ts {};
    if (clock_gettime(4 /* FreeBSD/Orbis CLOCK_MONOTONIC */, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec / 1000000L);
    }
#endif
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  // namespace

VoiceEngine::VoiceEngine(const AppConfig& config, Ps4Audio& audio)
    : config_(config), audio_(audio), vadThreshold_(config.audio.vadThreshold) {
    initPs4Crypto();
}

VoiceEngine::~VoiceEngine() {
    clearCallbacks();
    shutdownSilent();
}

void VoiceEngine::setCallbacks(VoiceCallbacks callbacks) {
    std::lock_guard<std::mutex> lock(cbMutex_);
    callbacks_ = std::move(callbacks);
}

void VoiceEngine::clearCallbacks() {
    std::lock_guard<std::mutex> lock(cbMutex_);
    callbacks_ = VoiceCallbacks{};
}

void VoiceEngine::updateConfig(const AppConfig& config) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    config_ = config;
    vadThreshold_.store(config.audio.vadThreshold, std::memory_order_relaxed);
}

std::string VoiceEngine::activeGuildId() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return guildId_;
}

std::string VoiceEngine::activeChannelId() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return channelId_;
}

std::vector<VoiceSpeaker> VoiceEngine::speakers() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    std::vector<VoiceSpeaker> out;
    out.reserve(speakers_.size());
    for (const auto& kv : speakers_) {
        VoiceSpeaker copy = kv.second;
        auto vit = userVolumes_.find(copy.userId);
        copy.localVolume = (vit != userVolumes_.end()) ? vit->second : 100;
        auto mit = userLocalMuted_.find(copy.userId);
        copy.localMuted = (mit != userLocalMuted_.end()) ? mit->second : false;
        out.push_back(std::move(copy));
    }
    return out;
}

void VoiceEngine::setUserVolume(const std::string& userId, int volumePercent) {
    if (userId.empty()) {
        return;
    }
    const int clamped = std::max(0, std::min(200, volumePercent));
    std::lock_guard<std::mutex> lock(stateMutex_);
    userVolumes_[userId] = clamped;
}

void VoiceEngine::setUserLocalMute(const std::string& userId, bool muted) {
    if (userId.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(stateMutex_);
    userLocalMuted_[userId] = muted;
}

int VoiceEngine::getUserVolume(const std::string& userId) const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    auto it = userVolumes_.find(userId);
    return (it != userVolumes_.end()) ? it->second : 100;
}

bool VoiceEngine::isUserLocalMuted(const std::string& userId) const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    auto it = userLocalMuted_.find(userId);
    return (it != userLocalMuted_.end()) ? it->second : false;
}

void VoiceEngine::notifyStatus(VoiceStatus st, bool daveAct) {
    VoiceCallbacks cb;
    {
        std::lock_guard<std::mutex> lock(cbMutex_);
        cb = callbacks_;
    }
    if (cb.onStatus) {
        cb.onStatus(st, daveAct);
    }
}

void VoiceEngine::notifySpeakers(const std::vector<VoiceSpeaker>& spk) {
    VoiceCallbacks cb;
    {
        std::lock_guard<std::mutex> lock(cbMutex_);
        cb = callbacks_;
    }
    if (cb.onSpeakersChanged) {
        cb.onSpeakersChanged(spk);
    }
}

void VoiceEngine::onVoiceStateUpdate(const std::string& guildId,
                                     const std::string& channelId,
                                     const std::string& selfUserId,
                                     const std::string& sessionId) {
    if (channelId.empty()) {
        disconnect();
        return;
    }

    bool started = false;
    uint64_t startedGen = 0;
    {
        std::lock_guard<std::mutex> life(lifecycleMutex_);
        if (!running_.load(std::memory_order_acquire) && gwThread_.joinable()) {
            stopThreadsLocked();
        }
        std::lock_guard<std::mutex> lock(stateMutex_);
        guildId_ = guildId;
        channelId_ = channelId;
        selfUserId_ = selfUserId;
        sessionId_ = sessionId;
        started = tryStartIfReadyLocked(startedGen);
    }
    if (started && sessionGen_.load(std::memory_order_acquire) == startedGen) {
        notifyStatus(VoiceStatus::Connecting, false);
    }
}

void VoiceEngine::onVoiceServerUpdate(const std::string& guildId,
                                      const std::string& endpoint,
                                      const std::string& token) {
    bool started = false;
    uint64_t startedGen = 0;
    {
        std::lock_guard<std::mutex> life(lifecycleMutex_);
        if (!running_.load(std::memory_order_acquire) && gwThread_.joinable()) {
            stopThreadsLocked();
        }
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!guildId_.empty() && guildId_ != "@me" && guildId_ != guildId && channelId_ != guildId) {
            return;
        }
        if (guildId_.empty() || guildId_ == "@me") {
            guildId_ = guildId;
        }
        endpoint_ = endpoint;
        voiceToken_ = token;
        started = tryStartIfReadyLocked(startedGen);
    }
    if (started && sessionGen_.load(std::memory_order_acquire) == startedGen) {
        notifyStatus(VoiceStatus::Connecting, false);
    }
}

bool VoiceEngine::tryStartIfReadyLocked(uint64_t& outStartedGen) {
    if (sessionId_.empty() || endpoint_.empty() || voiceToken_.empty() || selfUserId_.empty()) {
        return false;
    }
    if (running_.load(std::memory_order_acquire) || gwThread_.joinable()) {
        return false;
    }

    const uint64_t gen = sessionGen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    outStartedGen = gen;
    running_.store(true, std::memory_order_release);
    status_.store(VoiceStatus::Connecting, std::memory_order_relaxed);
    if (!gwThread_.start([this, gen]() { gatewayLoop(gen); })) {
        running_.store(false, std::memory_order_release);
        status_.store(VoiceStatus::Error, std::memory_order_relaxed);
        return false;
    }
    return true;
}

void VoiceEngine::shutdownSilent() {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    sessionGen_.fetch_add(1, std::memory_order_acq_rel);
    stopThreadsLocked();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        guildId_.clear();
        channelId_.clear();
        sessionId_.clear();
        endpoint_.clear();
        voiceToken_.clear();
        ssrcToUser_.clear();
        speakers_.clear();
        lastSpeakingEventMs_.clear();
    }
    status_.store(VoiceStatus::Disconnected, std::memory_order_relaxed);
    daveActive_.store(false, std::memory_order_relaxed);
    selfSpeaking_.store(false, std::memory_order_relaxed);
    rxRms_.store(0.0f, std::memory_order_relaxed);
}

void VoiceEngine::disconnect() {
    shutdownSilent();
    notifyStatus(VoiceStatus::Disconnected, false);
    notifySpeakers({});
}

void VoiceEngine::stopThreadsLocked() {
    running_.store(false, std::memory_order_release);
    udpReady_.store(false, std::memory_order_release);
    selfSpeaking_.store(false, std::memory_order_relaxed);
    vws_.requestStop();

    if (gwThread_.joinable()) {
        gwThread_.join();
    }
    if (mediaThread_.joinable()) {
        mediaThread_.join();
    }
    vws_.close(1000);
    {
        std::lock_guard<std::mutex> lock(voiceTxMutex_);
        voiceTxQueue_.clear();
    }

    if (udpSock_ >= 0) {
        close(udpSock_);
        udpSock_ = -1;
    }

    if (opusEnc_) {
        opus_encoder_destroy(static_cast<OpusEncoder*>(opusEnc_));
        opusEnc_ = nullptr;
    }
    clearSpeakerStreams();
    phase_ = HandshakePhase::Idle;
    selectedTransportMode_.clear();
    kpState_ = KeyPackageState::Unsent;
    dave_.shutdown();
}

void VoiceEngine::clearSpeakerStreams() {
    for (auto& kv : speakerStreams_) {
        if (kv.second.decoder) {
            opus_decoder_destroy(static_cast<OpusDecoder*>(kv.second.decoder));
        }
    }
    speakerStreams_.clear();
}

void VoiceEngine::gatewayLoop(uint64_t gen) {
    std::string ep;
    bool verifyTls = true;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        ep = endpoint_;
        verifyTls = config_.verifyTls;
    }

    // Quitar puerto si viene incluido y conectar al Voice Gateway v8
    const std::string wssUrl = "wss://" + ep + "/?v=8";
    std::string err;
    const std::string caPath = resolveCaBundlePath();
    if (!vws_.connect(wssUrl, caPath, verifyTls, "PSCordia/0.1", err)) {
        PSC_LOG_ERROR("VOICE", "Voice WS connect failed: " + err);
        status_.store(VoiceStatus::Error);
        if (sessionGen_.load(std::memory_order_acquire) == gen) {
            notifyStatus(VoiceStatus::Error, false);
        }
        running_.store(false);
        return;
    }

    status_.store(VoiceStatus::Handshaking);
    if (sessionGen_.load(std::memory_order_acquire) == gen) {
        notifyStatus(VoiceStatus::Handshaking, false);
    }

    phase_ = HandshakePhase::Idle;
    selectedTransportMode_.clear();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        const std::string effectiveServerId = (!guildId_.empty() && guildId_ != "@me") ? guildId_ : channelId_;
        nlohmann::json ident = {
            {"op", 0},
            {"d", {
                {"server_id", effectiveServerId},
                {"user_id", selfUserId_},
                {"session_id", sessionId_},
                {"token", voiceToken_},
                {"max_dave_protocol_version", DaveSession::maxProtocolVersion()}
            }}
        };
        if (vws_.sendText(ident.dump())) {
            phase_ = HandshakePhase::Identified;
        }
        PSC_LOG_INFO("VOICE", "Sent Voice OP 0 Identify (max_dave=" + std::to_string(DaveSession::maxProtocolVersion()) + ")");
    }

    {
        std::lock_guard<std::mutex> lock(voiceTxMutex_);
        voiceTxQueue_.clear();
    }
    rxDecodedCount_ = 0;
    rxAeadFailCount_ = 0;
    rxDaveFailCount_ = 0;
    mlsInvalidCount_ = 0;
    useAes256Gcm_ = false;

    int64_t lastHbMs = nowSystemMs();
    bool loggedFirstVoiceHb = false;

    while (running_.load(std::memory_order_relaxed) && vws_.isConnected()) {
        flushVoiceText();

        WsFrame frame;
        const int rc = vws_.pollFrame(frame, 10);
        if (rc > 0) {
            if (frame.opcode == WsOpcode::Text) {
                const std::string txt(frame.payload.begin(), frame.payload.end());
                handleVoiceText(txt, gen);
            } else if (frame.opcode == WsOpcode::Binary) {
                handleVoiceBinary(frame.payload, gen);
            }
        } else if (rc < 0) {
            PSC_LOG_WARN("VOICE", "Voice WS closed code=" + std::to_string(frame.closeCode) + " " + frame.closeReason);
            if (frame.closeCode == 4017) {
                PSC_LOG_ERROR("VOICE", "Close 4017: DAVE E2EE obligatorio en este canal");
            }
            break;
        }

        const int64_t nowMs = nowSystemMs();
        const int64_t hbElapsedMs = nowMs - lastHbMs;
        if (hbElapsedMs < 0) {
            lastHbMs = nowMs;
        } else if (hbElapsedMs >= heartbeatIntervalMs_) {
            const uint64_t nonce = static_cast<uint64_t>(nowMs);
            nlohmann::json hb = {
                {"op", 3},
                {"d", {
                    {"t", nonce},
                    {"seq_ack", voiceSeq_}
                }}
            };
            vws_.sendText(hb.dump());
            if (!loggedFirstVoiceHb) {
                PSC_LOG_INFO("VOICE", "Sent Voice OP 3 Heartbeat");
                loggedFirstVoiceHb = true;
            }
            lastHbMs = nowMs;
        }
    }

    running_.store(false);
    udpReady_.store(false);
    if (sessionGen_.load(std::memory_order_acquire) == gen &&
        status_.load() != VoiceStatus::Disconnected &&
        status_.load() != VoiceStatus::Error) {
        status_.store(VoiceStatus::Disconnected);
        notifyStatus(VoiceStatus::Disconnected, false);
    }
}

void VoiceEngine::handleVoiceText(const std::string& rawJson, uint64_t gen) {
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(rawJson);
    } catch (...) {
        return;
    }

    try {
    if (!j.is_object()) {
        return;
    }
    if (j.contains("seq") && j["seq"].is_number_integer() && !j["seq"].is_boolean()) {
        voiceSeq_ = j["seq"].get<int64_t>();
    }

    int op = -1;
    if (!parseVoiceStrictInt(j, "op", op)) {
        return;
    }
    const auto& d = j.contains("d") ? j["d"] : nlohmann::json::object();

    auto failClosed = [&]() {
        dave_.markFailed();
        udpReady_.store(false);
        daveActive_.store(false);
        status_.store(VoiceStatus::Error);
        if (sessionGen_.load(std::memory_order_acquire) == gen) {
            notifyStatus(VoiceStatus::Error, false);
        }
        vws_.requestStop();
    };

    if (op == 8) {  // Hello
        int hbMs = 13750;
        if (d.is_object() && parseVoiceStrictInt(d, "heartbeat_interval", hbMs) && hbMs >= 1000) {
            heartbeatIntervalMs_ = hbMs;
        }
    } else if (op == 2) {  // Ready
        if (phase_ != HandshakePhase::Identified || !d.is_object()) {
            PSC_LOG_WARN("VOICE", "Ignoring out-of-phase or malformed Voice OP 2 Ready");
            return;
        }
        uint32_t newSsrc = 0;
        std::string newIp;
        uint16_t newPort = 0;
        bool newUseAes = false;
        const std::string chosenMode = selectVoiceTransportMode(d, newUseAes);
        if (!parseVoiceStrictUint32(d, "ssrc", newSsrc) || newSsrc == 0 ||
            !parseVoiceStrictString(d, "ip", newIp) || newIp.empty() ||
            !parseVoiceStrictPort(d, "port", newPort) ||
            chosenMode.empty()) {
            PSC_LOG_ERROR("VOICE", "Invalid Voice OP 2 Ready fields or unsupported AEAD mode");
            status_.store(VoiceStatus::Error);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(VoiceStatus::Error, false);
            }
            vws_.requestStop();
            return;
        }

        selfSsrc_ = newSsrc;
        serverIp_ = newIp;
        serverPort_ = newPort;
        useAes256Gcm_ = newUseAes;

        std::string extIp;
        uint16_t extPort = 0;
        if (!performUdpDiscovery(serverIp_, serverPort_, selfSsrc_, extIp, extPort)) {
            PSC_LOG_ERROR("VOICE", "UDP IP discovery failed; aborting voice handshake (M8)");
            status_.store(VoiceStatus::Error);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(VoiceStatus::Error, false);
            }
            vws_.requestStop();
            return;
        }

        nlohmann::json sel = {
            {"op", 1},
            {"d", {
                {"protocol", "udp"},
                {"data", {
                    {"address", extIp},
                    {"port", extPort},
                    {"mode", chosenMode}
                }}
            }}
        };
        if (!vws_.sendText(sel.dump())) {
            status_.store(VoiceStatus::Error);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(VoiceStatus::Error, false);
            }
            vws_.requestStop();
            return;
        }
        selectedTransportMode_ = chosenMode;
        phase_ = HandshakePhase::ReadySentSelect;
        PSC_LOG_INFO("VOICE", "Sent OP 1 Select Protocol (" + chosenMode + ") ext=" + extIp + ":" + std::to_string(extPort));
    } else if (op == 4) {  // Session Description
        if (phase_ != HandshakePhase::ReadySentSelect || !d.is_object()) {
            PSC_LOG_WARN("VOICE", "Ignoring out-of-phase or malformed Voice OP 4");
            return;
        }
        uint8_t validatedKey[32] {};
        if (!extractValidatedSecretKey(d, validatedKey)) {
            PSC_LOG_ERROR("VOICE", "Invalid or missing 32-byte secret_key in Voice OP 4");
            std::memset(secretKey_, 0, sizeof(secretKey_));
            udpReady_.store(false);
            status_.store(VoiceStatus::Error);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(VoiceStatus::Error, false);
            }
            vws_.requestStop();
            return;
        }
        std::string negotiatedMode;
        if (!parseVoiceStrictString(d, "mode", negotiatedMode) ||
            negotiatedMode.empty() || negotiatedMode != selectedTransportMode_) {
            PSC_LOG_ERROR("VOICE", "Voice OP 4 mode mismatch: got='" + negotiatedMode +
                         "' expected='" + selectedTransportMode_ + "'");
            std::memset(secretKey_, 0, sizeof(secretKey_));
            udpReady_.store(false);
            status_.store(VoiceStatus::Error);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(VoiceStatus::Error, false);
            }
            vws_.requestStop();
            return;
        }
        uint16_t daveVer = 0;
        if (!parseVoiceStrictUint16(d, "dave_protocol_version", daveVer) ||
            daveVer > DaveSession::maxProtocolVersion()) {
            PSC_LOG_ERROR("VOICE", "Invalid or unsupported dave_protocol_version in Voice OP 4 (fail-closed)");
            std::memset(secretKey_, 0, sizeof(secretKey_));
            udpReady_.store(false);
            status_.store(VoiceStatus::Error);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(VoiceStatus::Error, false);
            }
            vws_.requestStop();
            return;
        }

        useAes256Gcm_ = (negotiatedMode == "aead_aes256_gcm_rtpsize");
        std::memcpy(secretKey_, validatedKey, sizeof(secretKey_));
        kpState_ = KeyPackageState::Unsent;
        if (daveVer > 0) {
            std::string uid;
            std::string cid;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                uid = selfUserId_;
                cid = channelId_;
            }
            if (!dave_.init(daveVer, parseSnowflake(cid), uid, selfSsrc_)) {
                // Fail-closed: never enable UDP if mandatory DAVE E2EE init failed (C3).
                PSC_LOG_ERROR("VOICE", "Mandatory DAVE init failed; aborting voice connection (fail-closed)");
                std::memset(secretKey_, 0, sizeof(secretKey_));
                failClosed();
                return;
            }
            daveActive_.store(dave_.isReadyToEncrypt() && !dave_.isPassthroughAuthorized());
            if (dave_.hasExternalSender()) {
                if (!sendDaveKeyPackage()) {
                    PSC_LOG_ERROR("VOICE", "Failed sending initial DAVE OP 26 KeyPackage; failing closed");
                    std::memset(secretKey_, 0, sizeof(secretKey_));
                    failClosed();
                    return;
                }
                kpState_ = KeyPackageState::Sent;
            }
        } else {
            dave_.prepareProtocolTransition(0, 0);
            daveActive_.store(false);
        }

        // Inicializar Opus Encoder (48kHz, mono VOIP)
        int opusErr = 0;
        opusEnc_ = opus_encoder_create(Ps4Audio::kSampleRate, 1, OPUS_APPLICATION_VOIP, &opusErr);
        if (opusEnc_ && opusErr == OPUS_OK) {
            auto* enc = static_cast<OpusEncoder*>(opusEnc_);
            opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));
            opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
            opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
            opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
            opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5));
            opus_encoder_ctl(enc, OPUS_SET_DTX(0));
        }

        phase_ = HandshakePhase::SessionReady;
        udpReady_.store(true);
        status_.store(VoiceStatus::Connected);
        if (sessionGen_.load(std::memory_order_acquire) == gen) {
            notifyStatus(VoiceStatus::Connected, daveActive_.load());
        }

        if (!mediaThread_.joinable()) {
            if (!mediaThread_.start([this]() { mediaLoop(); })) {
                PSC_LOG_ERROR("VOICE", "Failed to start VoiceEngine mediaThread");
                udpReady_.store(false);
                status_.store(VoiceStatus::Error);
                if (sessionGen_.load(std::memory_order_acquire) == gen) {
                    notifyStatus(VoiceStatus::Error, false);
                }
                vws_.requestStop();
                return;
            }
        }
        PSC_LOG_INFO("VOICE", "Voice connected! mode=" + negotiatedMode +
                     " daveVer=" + std::to_string(daveVer) +
                     " daveReady=" + std::string(daveActive_.load() ? "ON" : "PENDING/OFF"));
    } else if (op == 5) {  // Speaking
        if (!d.is_object()) {
            return;
        }
        std::string uid;
        uint32_t ssrc = 0;
        int speakingFlags = 0;
        parseVoiceStrictString(d, "user_id", uid);
        parseVoiceStrictUint32(d, "ssrc", ssrc);
        parseVoiceStrictInt(d, "speaking", speakingFlags);
        if (!uid.empty()) {
            dave_.addRecognizedUser(uid);
            std::lock_guard<std::mutex> lock(stateMutex_);
            if (ssrc != 0) {
                ssrcToUser_[ssrc] = uid;
            }
            auto& sp = speakers_[uid];
            sp.userId = uid;
            // Leave displayName empty until a real profile name is resolved (GRID-01).
            sp.ssrc = ssrc;
            sp.speaking = (speakingFlags != 0);
            lastSpeakingEventMs_[uid] = nowSystemMs();
        }
        notifySpeakers(speakers());
    } else if (op == 11) {  // Clients Connect
        if (d.is_object() && d.contains("user_ids") && d["user_ids"].is_array()) {
            for (const auto& u : d["user_ids"]) {
                if (u.is_string()) {
                    dave_.addRecognizedUser(u.get<std::string>());
                }
            }
        }
    } else if (op == 12) {  // Client Connect (single user_id in some gateway payloads)
        std::string uid;
        if (d.is_object() && parseVoiceStrictString(d, "user_id", uid) && !uid.empty()) {
            dave_.addRecognizedUser(uid);
        }
    } else if (op == 13) {  // Client Disconnect
        std::string uid;
        if (d.is_object() && parseVoiceStrictString(d, "user_id", uid) && !uid.empty()) {
            dave_.removeRecognizedUser(uid);
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                speakers_.erase(uid);
            }
            notifySpeakers(speakers());
        }
    } else if (op == 21) {  // dave_protocol_prepare_transition
        if (phase_ != HandshakePhase::SessionReady) {
            PSC_LOG_WARN("DAVE", "Ignoring out-of-phase Voice OP 21");
            return;
        }
        uint16_t tid = 0;
        uint16_t protoVer = 0;
        if (!d.is_object() ||
            !parseVoiceStrictUint16(d, "transition_id", tid) ||
            !parseVoiceStrictUint16(d, "protocol_version", protoVer) ||
            protoVer > DaveSession::maxProtocolVersion()) {
            PSC_LOG_WARN("DAVE", "Rejecting malformed Voice OP 21 Prepare Transition (fail-closed)");
            return;
        }
        pendingTransitionId_ = tid;
        pendingTransitionVersion_ = protoVer;
        PSC_LOG_INFO("DAVE", "RX OP 21 Prepare Transition id=" + std::to_string(tid) +
                     " ver=" + std::to_string(protoVer));
        if (protoVer > 0 && !dave_.isInitialized()) {
            std::string uid;
            std::string cid;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                uid = selfUserId_;
                cid = channelId_;
            }
            if (!dave_.init(protoVer, parseSnowflake(cid), uid, selfSsrc_)) {
                PSC_LOG_ERROR("DAVE", "Failed lazy DAVE init on OP 21; failing closed");
                failClosed();
                return;
            }
        }
        dave_.prepareProtocolTransition(tid, protoVer);
        if (tid == 0) {
            daveActive_.store(!dave_.isPassthroughAuthorized() && !dave_.hasFailed() && dave_.isReadyToEncrypt());
        } else if (!sendReadyForTransition(tid)) {
            PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 23 on OP 21; failing closed");
            failClosed();
            return;
        }
    } else if (op == 22) {  // dave_protocol_execute_transition
        if (phase_ != HandshakePhase::SessionReady) {
            PSC_LOG_WARN("DAVE", "Ignoring out-of-phase Voice OP 22");
            return;
        }
        uint16_t tid = 0;
        if (!d.is_object() || !parseVoiceStrictUint16(d, "transition_id", tid)) {
            return;
        }
        const DaveTransitionResult tres = dave_.executeTransition(tid);
        if (tres == DaveTransitionResult::InstallFailed) {
            PSC_LOG_ERROR("DAVE", "Voice OP 22 failed installing TX ratchet id=" + std::to_string(tid) + "; failing closed");
            failClosed();
            return;
        }
        daveActive_.store(!dave_.isPassthroughAuthorized() && !dave_.hasFailed() && dave_.isReadyToEncrypt());
        PSC_LOG_INFO("DAVE", "RX OP 22 Execute Transition id=" + std::to_string(tid) +
                     " applied=" + (tres == DaveTransitionResult::Applied ? "1" : "0") +
                     " daveActive=" + (daveActive_.load() ? "1" : "0"));
    } else if (op == 24) {  // dave_protocol_prepare_epoch
        if (phase_ != HandshakePhase::SessionReady) {
            PSC_LOG_WARN("DAVE", "Ignoring out-of-phase Voice OP 24");
            return;
        }
        if (!d.is_object() || !d.contains("epoch") || d["epoch"].is_boolean() || !d["epoch"].is_number_integer()) {
            return;
        }
        const int64_t epochVal = d["epoch"].get<int64_t>();
        uint16_t protoVer = 0;
        if (epochVal < 0 || !parseVoiceStrictUint16(d, "protocol_version", protoVer) ||
            protoVer > DaveSession::maxProtocolVersion()) {
            return;
        }
        const uint64_t epoch = static_cast<uint64_t>(epochVal);
        if (epoch >= 1 && protoVer > 0) {
            bool didChangeSession = false;
            if (!dave_.isInitialized() || dave_.protocolVersion() != protoVer) {
                std::string uid;
                std::string cid;
                {
                    std::lock_guard<std::mutex> lock(stateMutex_);
                    uid = selfUserId_;
                    cid = channelId_;
                }
                if (!dave_.init(protoVer, parseSnowflake(cid), uid, selfSsrc_)) {
                    failClosed();
                    return;
                }
                didChangeSession = true;
            } else if (epoch == 1) {
                dave_.reset();
                didChangeSession = true;
            }
            if (didChangeSession) {
                daveActive_.store(false);
                if (sessionGen_.load(std::memory_order_acquire) == gen) {
                    notifyStatus(status_.load(std::memory_order_relaxed), false);
                }
                kpState_ = KeyPackageState::Unsent;
                if (!sendDaveKeyPackage()) {
                    PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 26 on OP 24; failing closed");
                    failClosed();
                    return;
                }
                kpState_ = KeyPackageState::Sent;
            }
        }
    }
    } catch (const nlohmann::json::exception& e) {
        PSC_LOG_WARN("VOICE", std::string("Ignoring malformed Voice JSON payload: ") + e.what());
    }
}

void VoiceEngine::handleVoiceBinary(const std::vector<uint8_t>& bin, uint64_t gen) {
    // Formato Server->Client: [0:2] seq (BE), [2] opcode (uint8), [3:] payload
    if (bin.size() < 3) {
        return;
    }
    voiceSeq_ = readBe16(bin.data());
    const uint8_t op = bin[2];
    const uint8_t* payload = bin.data() + 3;
    const size_t payloadLen = bin.size() - 3;

    auto failClosed = [&]() {
        dave_.markFailed();
        udpReady_.store(false);
        daveActive_.store(false);
        status_.store(VoiceStatus::Error);
        if (sessionGen_.load(std::memory_order_acquire) == gen) {
            notifyStatus(VoiceStatus::Error, false);
        }
        vws_.requestStop();
    };

    if (op == 25) {  // dave_mls_external_sender_package
        PSC_LOG_INFO("DAVE", "RX OP 25 External Sender (" + std::to_string(payloadLen) + "B)");
        dave_.setExternalSender(payload, payloadLen);
        if (kpState_ == KeyPackageState::Unsent) {
            if (!sendDaveKeyPackage()) {
                PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 26 after OP 25; failing closed");
                failClosed();
                return;
            }
            kpState_ = KeyPackageState::Sent;
        }
    } else if (op == 27) {  // dave_mls_proposals
        PSC_LOG_INFO("DAVE", "RX OP 27 Proposals (" + std::to_string(payloadLen) + "B)");
        const auto cw = dave_.processProposals(payload, payloadLen);
        if (!cw.empty()) {
            flushVoiceText();
            std::vector<uint8_t> out(1 + cw.size());
            out[0] = 28;  // dave_mls_commit_welcome
            std::memcpy(out.data() + 1, cw.data(), cw.size());
            if (!vws_.sendBinary(out.data(), out.size())) {
                PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 28 Commit/Welcome; failing closed");
                failClosed();
                return;
            }
        }
    } else if (op == 29 && payloadLen > 2) {  // dave_mls_announce_commit_transition
        const uint16_t transitionId = readBe16(payload);
        const DaveCommitStatus res = dave_.processCommit(transitionId, payload + 2, payloadLen - 2);
        PSC_LOG_INFO("DAVE", "RX OP 29 Commit transition=" + std::to_string(transitionId) +
                     " status=" + std::to_string(static_cast<int>(res)));
        if (res == DaveCommitStatus::Applied) {
            mlsInvalidCount_ = 0;
            kpState_ = KeyPackageState::Confirmed;
            if (transitionId == 0) {
                daveActive_.store(!dave_.isPassthroughAuthorized() && !dave_.hasFailed() && dave_.isReadyToEncrypt());
            } else if (!sendReadyForTransition(transitionId)) {
                PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 23 after OP 29; failing closed");
                failClosed();
                return;
            }
        } else if (res == DaveCommitStatus::Ignored) {
            // Ignored commits must not emit OP 23 or OP 31 (A5).
        } else if (mlsInvalidCount_ < 3) {
            ++mlsInvalidCount_;
            PSC_LOG_WARN("DAVE", "OP 29 Commit failed; sending OP 31 and resetting MLS (" +
                         std::to_string(mlsInvalidCount_) + "/3)");
            if (!sendInvalidCommitWelcome(transitionId)) {
                PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 31 after OP 29; failing closed");
                failClosed();
                return;
            }
            dave_.reset();
            daveActive_.store(false);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(status_.load(std::memory_order_relaxed), false);
            }
            kpState_ = KeyPackageState::Unsent;
            if (!sendDaveKeyPackage()) {
                PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 26 after OP 31; failing closed");
                failClosed();
                return;
            }
            kpState_ = KeyPackageState::Sent;
        } else {
            PSC_LOG_ERROR("DAVE", "OP 29 Commit failed >3 times; failing closed and closing voice WS");
            failClosed();
        }
    } else if (op == 30 && payloadLen > 2) {  // dave_mls_welcome
        const uint16_t transitionId = readBe16(payload);
        const bool ok = dave_.processWelcome(transitionId, payload + 2, payloadLen - 2);
        PSC_LOG_INFO("DAVE", "RX OP 30 Welcome transition=" + std::to_string(transitionId) + " ok=" + (ok ? "1" : "0"));
        if (ok) {
            mlsInvalidCount_ = 0;
            kpState_ = KeyPackageState::Confirmed;
            if (transitionId == 0) {
                daveActive_.store(!dave_.isPassthroughAuthorized() && !dave_.hasFailed() && dave_.isReadyToEncrypt());
            } else if (!sendReadyForTransition(transitionId)) {
                PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 23 after OP 30; failing closed");
                failClosed();
                return;
            }
        } else if (mlsInvalidCount_ < 3) {
            ++mlsInvalidCount_;
            PSC_LOG_WARN("DAVE", "OP 30 Welcome failed; sending OP 31 and resetting MLS (" +
                         std::to_string(mlsInvalidCount_) + "/3)");
            if (!sendInvalidCommitWelcome(transitionId)) {
                PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 31 after OP 30; failing closed");
                failClosed();
                return;
            }
            dave_.reset();
            daveActive_.store(false);
            if (sessionGen_.load(std::memory_order_acquire) == gen) {
                notifyStatus(status_.load(std::memory_order_relaxed), false);
            }
            kpState_ = KeyPackageState::Unsent;
            if (!sendDaveKeyPackage()) {
                PSC_LOG_ERROR("DAVE", "Failed sending Voice OP 26 after OP 31; failing closed");
                failClosed();
                return;
            }
            kpState_ = KeyPackageState::Sent;
        } else {
            PSC_LOG_ERROR("DAVE", "OP 30 Welcome failed >3 times; failing closed and closing voice WS");
            failClosed();
        }
    }
}

bool VoiceEngine::sendDaveKeyPackage() {
    flushVoiceText();
    const auto kp = dave_.getMarshalledKeyPackage();
    if (kp.empty()) {
        return false;
    }
    std::vector<uint8_t> out(1 + kp.size());
    out[0] = 26;  // dave_mls_key_package
    std::memcpy(out.data() + 1, kp.data(), kp.size());
    return vws_.sendBinary(out.data(), out.size());
}

bool VoiceEngine::sendReadyForTransition(uint16_t transitionId) {
    if (transitionId == 0) {
        return true;
    }
    flushVoiceText();
    nlohmann::json ready = {
        {"op", 23},
        {"d", {{"transition_id", transitionId}}}
    };
    return vws_.sendText(ready.dump());
}

bool VoiceEngine::sendInvalidCommitWelcome(uint16_t transitionId) {
    flushVoiceText();
    nlohmann::json inv = {
        {"op", 31},
        {"d", {{"transition_id", transitionId}}}
    };
    return vws_.sendText(inv.dump());
}

void VoiceEngine::enqueueVoiceText(const std::string& jsonText) {
    std::lock_guard<std::mutex> lock(voiceTxMutex_);
    voiceTxQueue_.push_back(jsonText);
}

void VoiceEngine::flushVoiceText() {
    std::deque<std::string> batch;
    {
        std::lock_guard<std::mutex> lock(voiceTxMutex_);
        batch.swap(voiceTxQueue_);
    }
    for (const auto& msg : batch) {
        if (!vws_.sendText(msg)) {
            break;
        }
    }
}

void VoiceEngine::sendSpeaking(bool speaking) {
    nlohmann::json sp = {
        {"op", 5},
        {"d", {
            {"speaking", speaking ? 1 : 0},
            {"delay", 0},
            {"ssrc", selfSsrc_}
        }}
    };
    enqueueVoiceText(sp.dump());
}

bool VoiceEngine::performUdpDiscovery(const std::string& serverIp,
                                      uint16_t serverPort,
                                      uint32_t ssrc,
                                      std::string& outExternalIp,
                                      uint16_t& outExternalPort) {
    if (udpSock_ >= 0) {
        close(udpSock_);
        udpSock_ = -1;
    }

    struct ScopedFd {
        int fd = -1;
        ~ScopedFd() {
            if (fd >= 0) {
                close(fd);
            }
        }
    } sock{socket(AF_INET, SOCK_DGRAM, 0)};
    if (sock.fd < 0) {
        return false;
    }

    sockaddr_in remote {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(serverPort);
    if (inet_pton(AF_INET, serverIp.c_str(), &remote.sin_addr) != 1) {
        return false;
    }

    if (connect(sock.fd, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) < 0) {
        return false;
    }

    timeval tv { 2, 0 };
    setsockopt(sock.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int rcvBuf = 262144;
    setsockopt(sock.fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

    uint8_t req[74] {};
    writeBe16(req + 0, 1);   // Request
    writeBe16(req + 2, 70);  // Length
    writeBe32(req + 4, ssrc);

    if (send(sock.fd, req, sizeof(req), 0) != sizeof(req)) {
        return false;
    }

    uint8_t resp[74] {};
    const ssize_t n = recv(sock.fd, resp, sizeof(resp), 0);
    if (n < 74 || readBe16(resp) != 2) {
        return false;
    }

    resp[71] = '\0';
    outExternalIp = reinterpret_cast<const char*>(resp + 8);
    outExternalPort = readBe16(resp + 72);

    const int fl = fcntl(sock.fd, F_GETFL, 0);
    if (fl < 0 || fcntl(sock.fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        return false;
    }
    udpSock_ = sock.fd;
    sock.fd = -1;
    return true;
}

bool VoiceEngine::encryptAndSendAudio(const uint8_t* opusData, size_t opusLen) {
    if (udpSock_ < 0 || !udpReady_.load(std::memory_order_relaxed)) {
        return false;
    }

    std::vector<uint8_t> davePayload;
    if (!dave_.encryptOpusFrame(selfSsrc_, opusData, opusLen, davePayload)) {
        return false;
    }

    uint8_t rtpHdr[12] {};
    rtpHdr[0] = 0x80;
    rtpHdr[1] = 0x78;
    writeBe16(rtpHdr + 2, rtpSeq_++);
    writeBe32(rtpHdr + 4, rtpTimestamp_);
    writeBe32(rtpHdr + 8, selfSsrc_);

    const uint32_t counter = aeadNonceCounter_++;
    std::vector<uint8_t> pkt(12 + davePayload.size() + 16 + 4);
    std::memcpy(pkt.data(), rtpHdr, 12);

    size_t cipherLen = davePayload.size();
    if (useAes256Gcm_) {
        uint8_t nonce12[12] {};
        std::memcpy(nonce12, &counter, sizeof(counter));
        uint8_t tag[16] {};
        if (!encryptVoiceAes256Gcm(
                secretKey_, nonce12, rtpHdr, 12, davePayload.data(), davePayload.size(), pkt.data() + 12, tag)) {
            return false;
        }
        std::memcpy(pkt.data() + 12 + davePayload.size(), tag, 16);
        cipherLen = davePayload.size() + 16;
        std::memcpy(pkt.data() + 12 + cipherLen, nonce12, 4);
    } else {
        uint8_t nonce[24] {};
        std::memcpy(nonce, &counter, sizeof(counter));
        unsigned long long xCipherLen = 0;
        if (crypto_aead_xchacha20poly1305_ietf_encrypt(
                pkt.data() + 12,
                &xCipherLen,
                davePayload.data(),
                davePayload.size(),
                rtpHdr,
                12,
                nullptr,
                nonce,
                secretKey_) != 0) {
            return false;
        }
        cipherLen = static_cast<size_t>(xCipherLen);
        std::memcpy(pkt.data() + 12 + cipherLen, nonce, 4);
    }
    pkt.resize(12 + cipherLen + 4);

    return send(udpSock_, pkt.data(), pkt.size(), 0) > 0;
}

void VoiceEngine::receiveAndDecodeUdp() {
    if (udpSock_ < 0) {
        return;
    }

    uint8_t buf[2048];
    while (true) {
        const ssize_t n = recv(udpSock_, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        // RTCP packets tienen PT 200..204; Discord Opus RTP usa PT=120 (0x78 / 0xF8 con marker bit)
        if (n < 12 + 16 + 4 || (buf[1] >= 200 && buf[1] <= 204)) {
            continue;
        }

        const bool hasPadding = (buf[0] & 0x20u) != 0;
        const bool hasExt = (buf[0] & 0x10u) != 0;
        const size_t csrcCount = buf[0] & 0x0Fu;
        size_t aadLen = 12 + csrcCount * 4;
        if (hasExt) {
            if (static_cast<size_t>(n) < aadLen + 4 + 16 + 4) {
                continue;
            }
            aadLen += 4;  // En _rtpsize los 4 bytes de header de extensión quedan en claro como AAD
        }

        const size_t total = static_cast<size_t>(n);
        if (total < aadLen + crypto_aead_xchacha20poly1305_ietf_ABYTES + 4) {
            continue;
        }

        const size_t cipherLen = total - aadLen - 4;
        std::vector<uint8_t> plain(cipherLen);
        unsigned long long plainLen = 0;
        bool decOk = false;
        if (useAes256Gcm_) {
            if (cipherLen >= 16) {
                uint8_t nonce12[12] {};
                std::memcpy(nonce12, buf + total - 4, 4);
                const size_t ctLen = cipherLen - 16;
                decOk = decryptVoiceAes256Gcm(
                    secretKey_, nonce12, buf, aadLen, buf + aadLen, ctLen, buf + aadLen + ctLen, plain.data());
                plainLen = static_cast<unsigned long long>(ctLen);
            }
        } else {
            uint8_t nonce[24] {};
            std::memcpy(nonce, buf + total - 4, 4);
            decOk = (crypto_aead_xchacha20poly1305_ietf_decrypt(
                plain.data(),
                &plainLen,
                nullptr,
                buf + aadLen,
                cipherLen,
                buf,
                aadLen,
                nonce,
                secretKey_) == 0);
        }
        if (!decOk) {
            if (rxAeadFailCount_ < 3) {
                PSC_LOG_WARN("VOICE", "UDP AEAD decrypt failed len=" + std::to_string(total) + " pt=" + std::to_string(buf[1]));
            }
            ++rxAeadFailCount_;
            continue;
        }

        size_t mediaOffset = 0;
        if (hasExt) {
            const uint16_t extWords = readBe16(buf + 12 + csrcCount * 4 + 2);
            mediaOffset = static_cast<size_t>(extWords) * 4;
            if (mediaOffset >= plainLen) {
                continue;
            }
        }

        size_t mediaLen = static_cast<size_t>(plainLen) - mediaOffset;
        if (hasPadding && mediaLen > 0) {
            const uint8_t padBytes = plain[static_cast<size_t>(plainLen) - 1];
            if (padBytes > 0 && padBytes < mediaLen) {
                mediaLen -= padBytes;
            }
        }

        const uint16_t rtpSeq = readBe16(buf + 2);
        const uint32_t ssrc = readBe32(buf + 8);
        std::string senderId;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            auto it = ssrcToUser_.find(ssrc);
            if (it != ssrcToUser_.end()) {
                senderId = it->second;
            }
        }

        std::vector<uint8_t> opusFrame;
        if (!dave_.decryptOpusFrame(senderId, plain.data() + mediaOffset, mediaLen, opusFrame)) {
            if (rxDaveFailCount_ < 5) {
                PSC_LOG_WARN("DAVE", "Decrypt failed ssrc=" + std::to_string(ssrc) +
                             " sender='" + senderId + "' len=" + std::to_string(mediaLen));
            }
            ++rxDaveFailCount_;
            continue;
        }

        SpeakerJitterStream& st = speakerStreams_[ssrc];
        if (!st.decoder) {
            int err = 0;
            OpusDecoder* newDec = opus_decoder_create(Ps4Audio::kSampleRate, 2, &err);
            if (newDec && err == OPUS_OK) {
                st.decoder = newDec;
            }
        }

        auto* dec = static_cast<OpusDecoder*>(st.decoder);
        if (!dec) {
            continue;
        }

        int16_t seqDiff = 0;
        if (st.hasLastSeq) {
            seqDiff = static_cast<int16_t>(rtpSeq - st.lastRtpSeq);
            if (seqDiff <= 0) {
                continue;
            }
        }

        constexpr size_t kJitterTargetFrames = 1;  // 20 ms low-latency pre-buffer
        constexpr size_t kJitterMaxFrames = 4;     // 80 ms max cap
        if (st.hasLastSeq && seqDiff == 2 && st.frames.size() < kJitterMaxFrames) {
            std::array<int16_t, Ps4Audio::kOpusFrameSamples * 2> fecPcm {};
            const int fecSamples = opus_decode(
                dec,
                opusFrame.data(),
                static_cast<opus_int32>(opusFrame.size()),
                fecPcm.data(),
                Ps4Audio::kOpusFrameSamples,
                1);
            if (fecSamples == Ps4Audio::kOpusFrameSamples) {
                st.frames.push_back(fecPcm);
            }
        }

        std::array<int16_t, Ps4Audio::kOpusFrameSamples * 2> pcm {};
        const int decodedSamples = opus_decode(
            dec,
            opusFrame.data(),
            static_cast<opus_int32>(opusFrame.size()),
            pcm.data(),
            Ps4Audio::kOpusFrameSamples,
            0);
        if (decodedSamples == Ps4Audio::kOpusFrameSamples) {
            int32_t decodedPeak = 0;
            for (int16_t s : pcm) {
                const int32_t a = s < 0 ? -static_cast<int32_t>(s) : static_cast<int32_t>(s);
                if (a > decodedPeak) {
                    decodedPeak = a;
                }
            }
            const int64_t pktNowMs = nowSystemMs();
            while (st.frames.size() >= kJitterMaxFrames) {
                st.frames.pop_front();
            }
            st.frames.push_back(pcm);
            st.lastRtpSeq = rtpSeq;
            st.hasLastSeq = true;
            st.lastPacketMs = pktNowMs;
            if (decodedPeak > 64) {
                st.lastAudibleMs = pktNowMs;
            }
            if (!st.primed && st.frames.size() >= kJitterTargetFrames) {
                st.primed = true;
            }
            ++rxDecodedCount_;
            if (rxDecodedCount_ == 1 || rxDecodedCount_ == 50 || (rxDecodedCount_ % 250) == 0) {
                PSC_LOG_INFO("VOICE", "RX audio packets decoded=" + std::to_string(rxDecodedCount_) +
                             " ssrc=" + std::to_string(ssrc) +
                             " sender=" + senderId +
                             " peak=" + std::to_string(decodedPeak) +
                             " opus=" + std::to_string(opusFrame.size()) +
                             " streams=" + std::to_string(speakerStreams_.size()));
            }
        }
    }
}

void VoiceEngine::mixAndPushPlaybackTick(int64_t nowMs) {
    constexpr size_t kStereoSamples = static_cast<size_t>(Ps4Audio::kOpusFrameSamples) * 2u;
    constexpr int kMaxPlcFrames = 3;

    int32_t mix[kStereoSamples] {};
    int activeSpeakers = 0;

    std::unordered_map<uint32_t, float> ssrcGains;
    if (!speakerStreams_.empty()) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        for (const auto& kv : speakerStreams_) {
            float gain = 1.0f;
            auto uidIt = ssrcToUser_.find(kv.first);
            if (uidIt != ssrcToUser_.end()) {
                const std::string& uid = uidIt->second;
                auto mutIt = userLocalMuted_.find(uid);
                if (mutIt != userLocalMuted_.end() && mutIt->second) {
                    gain = 0.0f;
                } else {
                    auto volIt = userVolumes_.find(uid);
                    if (volIt != userVolumes_.end()) {
                        gain = static_cast<float>(volIt->second) / 100.0f;
                    }
                }
            }
            ssrcGains[kv.first] = gain;
        }
    }

    for (auto it = speakerStreams_.begin(); it != speakerStreams_.end(); ) {
        SpeakerJitterStream& st = it->second;
        if (st.frames.empty() && st.lastPacketMs > 0 && (nowMs - st.lastPacketMs) > 30000) {
            if (st.decoder) {
                opus_decoder_destroy(static_cast<OpusDecoder*>(st.decoder));
            }
            it = speakerStreams_.erase(it);
            continue;
        }

        if (!st.primed) {
            if (!st.frames.empty() && (nowMs - st.lastPacketMs) >= 20) {
                st.primed = true;
            } else {
                ++it;
                continue;
            }
        }

        const auto gIt = ssrcGains.find(it->first);
        const float gain = (gIt != ssrcGains.end()) ? gIt->second : 1.0f;

        if (!st.frames.empty()) {
            const auto& frame = st.frames.front();
            if (gain > 0.001f) {
                if (gain == 1.0f) {
                    for (size_t i = 0; i < kStereoSamples; ++i) {
                        mix[i] += frame[i];
                    }
                } else {
                    for (size_t i = 0; i < kStereoSamples; ++i) {
                        mix[i] += static_cast<int32_t>(static_cast<float>(frame[i]) * gain);
                    }
                }
            }
            st.frames.pop_front();
            st.consecutiveMisses = 0;
            ++activeSpeakers;
        } else if (st.consecutiveMisses < kMaxPlcFrames && st.decoder) {
            int16_t plcPcm[kStereoSamples] {};
            const int plcSamples = opus_decode(
                static_cast<OpusDecoder*>(st.decoder),
                nullptr,
                0,
                plcPcm,
                Ps4Audio::kOpusFrameSamples,
                0);
            if (plcSamples == Ps4Audio::kOpusFrameSamples) {
                if (gain > 0.001f) {
                    for (size_t i = 0; i < kStereoSamples; ++i) {
                        mix[i] += static_cast<int32_t>(static_cast<float>(plcPcm[i]) * gain);
                    }
                }
                ++activeSpeakers;
            }
            ++st.consecutiveMisses;
        } else {
            st.primed = false;
            st.consecutiveMisses = 0;
        }

        ++it;
    }

    if (activeSpeakers > 0) {
        int16_t outPcm[kStereoSamples] {};
        double sumSq = 0.0;
        for (size_t i = 0; i < kStereoSamples; ++i) {
            int32_t s = mix[i];
            if (s > 32767) {
                s = 32767;
            } else if (s < -32768) {
                s = -32768;
            }
            outPcm[i] = static_cast<int16_t>(s);
            const double norm = static_cast<double>(outPcm[i]) / 32768.0;
            sumSq += norm * norm;
        }
        rxRms_.store(static_cast<float>(std::sqrt(sumSq / static_cast<double>(kStereoSamples))),
                     std::memory_order_relaxed);
        audio_.writePlaybackFrame48kStereo(outPcm);
    } else {
        rxRms_.store(0.0f, std::memory_order_relaxed);
    }

    static int64_t lastStaleCheckMs = 0;
    if (lastStaleCheckMs == 0 || nowMs < lastStaleCheckMs || (nowMs - lastStaleCheckMs) >= 200) {
        lastStaleCheckMs = nowMs;
        bool speakersUpdated = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            for (auto& kv : speakers_) {
                VoiceSpeaker& sp = kv.second;
                if (!sp.speaking || (!selfUserId_.empty() && sp.userId == selfUserId_)) {
                    continue;
                }
                const auto stIt = speakerStreams_.find(sp.ssrc);
                if (stIt != speakerStreams_.end()) {
                    const SpeakerJitterStream& st = stIt->second;
                    const bool audibleTimedOut = (st.lastAudibleMs > 0 && (nowMs - st.lastAudibleMs) > 550);
                    const bool packetTimedOut = (st.lastPacketMs == 0 || (nowMs - st.lastPacketMs) > 550);
                    const auto evIt = lastSpeakingEventMs_.find(sp.userId);
                    const bool evStale = (evIt == lastSpeakingEventMs_.end() || (nowMs - evIt->second) > 1500);
                    if (audibleTimedOut || (packetTimedOut && evStale)) {
                        sp.speaking = false;
                        speakersUpdated = true;
                    }
                } else {
                    const auto evIt = lastSpeakingEventMs_.find(sp.userId);
                    if (evIt == lastSpeakingEventMs_.end() || (nowMs - evIt->second) > 1500) {
                        sp.speaking = false;
                        speakersUpdated = true;
                    }
                }
            }
        }
        if (speakersUpdated) {
            VoiceCallbacks cb;
            {
                std::lock_guard<std::mutex> lock(cbMutex_);
                cb = callbacks_;
            }
            if (cb.onSpeakersChanged) {
                cb.onSpeakersChanged(speakers());
            }
        }
    }
}

void VoiceEngine::mediaLoop() {
    int16_t micPcm[Ps4Audio::kOpusFrameSamples] {};
    uint8_t opusOut[1276] {};
    constexpr uint8_t kOpusSilence[3] { 0xF8, 0xFF, 0xFE };
    bool wasSpeaking = false;
    int vadHangoverFrames = 0;
    int silenceFramesRemaining = 0;
    float noiseFloor = 0.0f;
    bool noiseFloorInit = false;
    int64_t nextMixMs = nowSystemMs() + 20;
    int64_t lastTxDiagMs = nowSystemMs();
    int64_t lastTxDiagPollMs = lastTxDiagMs;
    uint64_t txDiagRingPops = 0;
    uint64_t txDiagVadFrames = 0;
    uint64_t txDiagOpusEnc = 0;
    uint64_t txDiagVoiceSent = 0;
    uint64_t txDiagSilenceSent = 0;
    bool lastCapStale = false;
    bool lastCapBlocked = false;

    while (running_.load(std::memory_order_relaxed)) {
        receiveAndDecodeUdp();

        const int64_t nowMs = nowSystemMs();
        if (nowMs < nextMixMs - 2000) {
            nextMixMs = nowMs + 20;
        } else {
            int ticks = 0;
            while (nowMs >= nextMixMs && ticks < 2) {
                mixAndPushPlaybackTick(nowMs);
                nextMixMs += 20;
                ++ticks;
            }
            if (nowMs > nextMixMs + 60) {
                nextMixMs = nowMs + 20;
            }
        }

        for (int m = 0; m < 2 && audio_.readMicFrame48kMono(micPcm); ++m) {
            ++txDiagRingPops;
            const bool muted = audio_.isMuted();
            float frameRms = 0.0f;
            if (!muted) {
                double sumSq = 0.0;
                for (int i = 0; i < Ps4Audio::kOpusFrameSamples; ++i) {
                    const double norm = static_cast<double>(micPcm[i]) / 32768.0;
                    sumSq += norm * norm;
                }
                frameRms = static_cast<float>(std::sqrt(sumSq / static_cast<double>(Ps4Audio::kOpusFrameSamples)));
                if (!noiseFloorInit) {
                    noiseFloor = std::min(frameRms, 0.05f);
                    noiseFloorInit = true;
                } else if (!wasSpeaking && frameRms < 0.08f) {
                    noiseFloor = (frameRms < noiseFloor)
                        ? (noiseFloor * 0.85f + frameRms * 0.15f)
                        : (noiseFloor * 0.994f + frameRms * 0.006f);
                }
            }
            const float effVad = std::max(vadThreshold_.load(std::memory_order_relaxed), noiseFloor * 2.5f + 0.008f);
            const bool aboveVad = !muted && (frameRms >= effVad);
            if (muted) {
                vadHangoverFrames = 0;
            } else if (aboveVad) {
                vadHangoverFrames = 18;
            } else if (vadHangoverFrames > 0) {
                --vadHangoverFrames;
            }

            const bool activeVoice = !muted && (vadHangoverFrames > 0);
            if (activeVoice) {
                ++txDiagVadFrames;
            }
            selfSpeaking_.store(activeVoice, std::memory_order_relaxed);
            if (activeVoice != wasSpeaking) {
                wasSpeaking = activeVoice;
                if (activeVoice) {
                    silenceFramesRemaining = 0;
                    sendSpeaking(true);
                } else if (muted) {
                    silenceFramesRemaining = 0;
                    sendSpeaking(false);
                } else {
                    silenceFramesRemaining = 5;
                }
            }

            if (activeVoice && opusEnc_) {
                const int encBytes = opus_encode(
                    static_cast<OpusEncoder*>(opusEnc_),
                    micPcm,
                    Ps4Audio::kOpusFrameSamples,
                    opusOut,
                    sizeof(opusOut));
                if (encBytes > 0) {
                    ++txDiagOpusEnc;
                    if (encryptAndSendAudio(opusOut, static_cast<size_t>(encBytes))) {
                        ++txDiagVoiceSent;
                    }
                }
            } else if (silenceFramesRemaining > 0) {
                if (encryptAndSendAudio(kOpusSilence, sizeof(kOpusSilence))) {
                    ++txDiagSilenceSent;
                }
                --silenceFramesRemaining;
                if (silenceFramesRemaining == 0) {
                    sendSpeaking(false);
                }
            }
            // Always advance RTP timestamp by 960 samples (20 ms) even during silence so
            // Discord/WebRTC NetEQ jitter buffers on remote peers never stall after pauses.
            rtpTimestamp_ += Ps4Audio::kOpusFrameSamples;
        }

        // Throttled TX / libSceAudioIn diagnostic telemetry (FW 13.50 / 14.02 triage; no PII or audio).
        // Poll every 250ms so transient errors are latched and emitted rate-limited (1s transition / 5s summary).
        if (nowMs < lastTxDiagMs || nowMs < lastTxDiagPollMs || (nowMs - lastTxDiagPollMs) >= 250) {
            lastTxDiagPollMs = nowMs;
            const Ps4Audio::CaptureDiag peek = audio_.captureDiag();
            const bool transition = (peek.stale != lastCapStale) ||
                                    (peek.blockedInCall != lastCapBlocked) ||
                                    (peek.winErrCount > 0u);
            const bool timeReset = (nowMs < lastTxDiagMs);
            const bool periodicDue = timeReset || ((nowMs - lastTxDiagMs) >= 5000);
            const bool transitionDue = transition && (timeReset || (nowMs - lastTxDiagMs) >= 1000);
            if (periodicDue || transitionDue) {
                const Ps4Audio::CaptureDiag cd = audio_.consumeCaptureDiagWindow();
                lastTxDiagMs = nowMs;
                lastCapStale = cd.stale;
                lastCapBlocked = cd.blockedInCall;
                char tbuf[360];
                std::snprintf(
                    tbuf,
                    sizeof(tbuf),
                    "TXDIAG micOpen=%d thr=%d stale=%d blk=%d rc=0x%08X fail=%u ok=%llu/%llu drop=%llu sr=%u preRms=%.4f rms=%.4f mute=%d pop=%llu vad=%llu enc=%llu txV=%llu txS=%llu winErr=%llu winRc=0x%08X winMaxFail=%u winMaxUs=%llu",
                    cd.micOpen ? 1 : 0,
                    cd.captureThreadRunning ? 1 : 0,
                    cd.stale ? 1 : 0,
                    cd.blockedInCall ? 1 : 0,
                    static_cast<unsigned>(cd.lastRc),
                    cd.failStreak,
                    static_cast<unsigned long long>(cd.successes),
                    static_cast<unsigned long long>(cd.calls),
                    static_cast<unsigned long long>(cd.droppedFrames),
                    cd.sampleRate,
                    cd.preGainRms,
                    cd.postGainRms,
                    audio_.isMuted() ? 1 : 0,
                    static_cast<unsigned long long>(txDiagRingPops),
                    static_cast<unsigned long long>(txDiagVadFrames),
                    static_cast<unsigned long long>(txDiagOpusEnc),
                    static_cast<unsigned long long>(txDiagVoiceSent),
                    static_cast<unsigned long long>(txDiagSilenceSent),
                    static_cast<unsigned long long>(cd.winErrCount),
                    static_cast<unsigned>(cd.winLastErrRc),
                    cd.winMaxFailStreak,
                    static_cast<unsigned long long>(cd.winMaxCallUs));
                PSC_LOG_INFO("VOICE", tbuf);
                txDiagRingPops = 0;
                txDiagVadFrames = 0;
                txDiagOpusEnc = 0;
                txDiagVoiceSent = 0;
                txDiagSilenceSent = 0;
            }
        }

        const int64_t remainingMs = nextMixMs - nowSystemMs();
        const int waitMs = static_cast<int>(std::max<int64_t>(1, std::min<int64_t>(2, remainingMs)));
        if (udpSock_ >= 0) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(udpSock_, &readSet);
            timeval waitTv { 0, waitMs * 1000 };
            select(udpSock_ + 1, &readSet, nullptr, nullptr, &waitTv);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
        }
    }
}

}  // namespace pscordia
