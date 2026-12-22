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
#include <fcntl.h>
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

int64_t nowSystemMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

}  // namespace

VoiceEngine::VoiceEngine(const AppConfig& config, Ps4Audio& audio)
    : config_(config), audio_(audio) {
    initPs4Crypto();
}

VoiceEngine::~VoiceEngine() {
    disconnect();
}

void VoiceEngine::setCallbacks(VoiceCallbacks callbacks) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    callbacks_ = std::move(callbacks);
}

void VoiceEngine::updateConfig(const AppConfig& config) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    config_ = config;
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

void VoiceEngine::onVoiceStateUpdate(const std::string& guildId,
                                     const std::string& channelId,
                                     const std::string& selfUserId,
                                     const std::string& sessionId) {
    if (channelId.empty()) {
        disconnect();
        return;
    }

    bool started = false;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        guildId_ = guildId;
        channelId_ = channelId;
        selfUserId_ = selfUserId;
        sessionId_ = sessionId;
        started = tryStartIfReadyLocked();
    }
    if (started && callbacks_.onStatus) {
        callbacks_.onStatus(VoiceStatus::Connecting, false);
    }
}

void VoiceEngine::onVoiceServerUpdate(const std::string& guildId,
                                      const std::string& endpoint,
                                      const std::string& token) {
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!guildId_.empty() && guildId_ != guildId) {
            return;
        }
        guildId_ = guildId;
        endpoint_ = endpoint;
        voiceToken_ = token;
        started = tryStartIfReadyLocked();
    }
    if (started && callbacks_.onStatus) {
        callbacks_.onStatus(VoiceStatus::Connecting, false);
    }
}

bool VoiceEngine::tryStartIfReadyLocked() {
    if (sessionId_.empty() || endpoint_.empty() || voiceToken_.empty() || selfUserId_.empty()) {
        return false;
    }
    if (running_.load()) {
        return false;
    }

    running_.store(true);
    status_.store(VoiceStatus::Connecting);
    gwThread_.start([this]() { gatewayLoop(); });
    return true;
}

void VoiceEngine::disconnect() {
    stopThreads();

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        guildId_.clear();
        channelId_.clear();
        sessionId_.clear();
        endpoint_.clear();
        voiceToken_.clear();
        ssrcToUser_.clear();
        speakers_.clear();
    }

    status_.store(VoiceStatus::Disconnected);
    daveActive_.store(false);
    rxRms_.store(0.0f, std::memory_order_relaxed);
    if (callbacks_.onStatus) {
        callbacks_.onStatus(VoiceStatus::Disconnected, false);
    }
    if (callbacks_.onSpeakersChanged) {
        callbacks_.onSpeakersChanged({});
    }
}

void VoiceEngine::stopThreads() {
    running_.store(false);
    udpReady_.store(false);
    vws_.close(1000);

    if (gwThread_.joinable()) {
        gwThread_.join();
    }
    if (mediaThread_.joinable()) {
        mediaThread_.join();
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

void VoiceEngine::gatewayLoop() {
    std::string ep;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        ep = endpoint_;
    }

    // Quitar puerto si viene incluido y conectar al Voice Gateway v8
    const std::string wssUrl = "wss://" + ep + "/?v=8";
    std::string err;
    const std::string caPath = resolveCaBundlePath();
    if (!vws_.connect(wssUrl, caPath, config_.verifyTls, "PSCordia/0.1", err)) {
        PSC_LOG_ERROR("VOICE", "Voice WS connect failed: " + err);
        status_.store(VoiceStatus::Error);
        if (callbacks_.onStatus) {
            callbacks_.onStatus(VoiceStatus::Error, false);
        }
        running_.store(false);
        return;
    }

    status_.store(VoiceStatus::Handshaking);
    if (callbacks_.onStatus) {
        callbacks_.onStatus(VoiceStatus::Handshaking, false);
    }

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        nlohmann::json ident = {
            {"op", 0},
            {"d", {
                {"server_id", guildId_},
                {"user_id", selfUserId_},
                {"session_id", sessionId_},
                {"token", voiceToken_},
                {"max_dave_protocol_version", DaveSession::maxProtocolVersion()}
            }}
        };
        vws_.sendText(ident.dump());
        PSC_LOG_INFO("VOICE", "Sent Voice OP 0 Identify (max_dave=" + std::to_string(DaveSession::maxProtocolVersion()) + ")");
    }

    {
        std::lock_guard<std::mutex> lock(voiceTxMutex_);
        voiceTxQueue_.clear();
    }
    rxDecodedCount_ = 0;
    rxAeadFailCount_ = 0;
    rxDaveFailCount_ = 0;

    auto lastHb = std::chrono::system_clock::now();
    bool loggedFirstVoiceHb = false;

    while (running_.load(std::memory_order_relaxed) && vws_.isConnected()) {
        flushVoiceText();

        WsFrame frame;
        const int rc = vws_.pollFrame(frame, 10);
        if (rc > 0) {
            if (frame.opcode == WsOpcode::Text) {
                const std::string txt(frame.payload.begin(), frame.payload.end());
                handleVoiceText(txt);
            } else if (frame.opcode == WsOpcode::Binary) {
                handleVoiceBinary(frame.payload);
            }
        } else if (rc < 0) {
            PSC_LOG_WARN("VOICE", "Voice WS closed code=" + std::to_string(frame.closeCode) + " " + frame.closeReason);
            if (frame.closeCode == 4017) {
                PSC_LOG_ERROR("VOICE", "Close 4017: DAVE E2EE obligatorio en este canal");
            }
            break;
        }

        const auto now = std::chrono::system_clock::now();
        const auto hbElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastHb).count();
        if (hbElapsedMs < 0) {
            lastHb = now;
        } else if (hbElapsedMs >= heartbeatIntervalMs_) {
            const uint64_t nonce = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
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
            lastHb = now;
        }
    }

    running_.store(false);
    udpReady_.store(false);
    if (status_.load() != VoiceStatus::Disconnected) {
        status_.store(VoiceStatus::Disconnected);
        if (callbacks_.onStatus) {
            callbacks_.onStatus(VoiceStatus::Disconnected, false);
        }
    }
}

void VoiceEngine::handleVoiceText(const std::string& rawJson) {
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(rawJson);
    } catch (...) {
        return;
    }

    if (j.contains("seq") && j["seq"].is_number_integer()) {
        voiceSeq_ = j["seq"].get<int64_t>();
    }

    const int op = j.value("op", -1);
    const auto& d = j.contains("d") ? j["d"] : nlohmann::json::object();

    if (op == 8) {  // Hello
        heartbeatIntervalMs_ = d.value("heartbeat_interval", 13750);
    } else if (op == 2) {  // Ready
        selfSsrc_ = d.value("ssrc", static_cast<uint32_t>(0));
        serverIp_ = d.value("ip", "");
        serverPort_ = static_cast<uint16_t>(d.value("port", 0));

        std::string extIp;
        uint16_t extPort = 0;
        if (!performUdpDiscovery(serverIp_, serverPort_, selfSsrc_, extIp, extPort)) {
            PSC_LOG_ERROR("VOICE", "UDP IP discovery failed");
            return;
        }

        nlohmann::json sel = {
            {"op", 1},
            {"d", {
                {"protocol", "udp"},
                {"data", {
                    {"address", extIp},
                    {"port", extPort},
                    {"mode", "aead_xchacha20_poly1305_rtpsize"}
                }}
            }}
        };
        vws_.sendText(sel.dump());
        PSC_LOG_INFO("VOICE", "Sent OP 1 Select Protocol (aead_xchacha20_poly1305_rtpsize) ext=" + extIp + ":" + std::to_string(extPort));
    } else if (op == 4) {  // Session Description
        if (d.contains("secret_key") && d["secret_key"].is_array() && d["secret_key"].size() >= 32) {
            for (size_t i = 0; i < 32; ++i) {
                secretKey_[i] = static_cast<uint8_t>(d["secret_key"][i].get<int>());
            }
        }
        const uint16_t daveVer = static_cast<uint16_t>(d.value("dave_protocol_version", 0));
        if (daveVer > 0) {
            std::string uid;
            std::string cid;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                uid = selfUserId_;
                cid = channelId_;
            }
            if (dave_.init(daveVer, parseSnowflake(cid), uid, selfSsrc_)) {
                daveActive_.store(true);
                sendDaveKeyPackage();
            }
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

        udpReady_.store(true);
        status_.store(VoiceStatus::Connected);
        if (callbacks_.onStatus) {
            callbacks_.onStatus(VoiceStatus::Connected, daveActive_.load());
        }

        if (!mediaThread_.joinable()) {
            mediaThread_.start([this]() { mediaLoop(); });
        }
        PSC_LOG_INFO("VOICE", "Voice connected! dave=" + std::string(daveActive_.load() ? "ON" : "OFF"));
    } else if (op == 5) {  // Speaking
        const std::string uid = d.value("user_id", "");
        const uint32_t ssrc = d.value("ssrc", static_cast<uint32_t>(0));
        const int speakingFlags = d.value("speaking", 0);
        if (!uid.empty()) {
            dave_.addRecognizedUser(uid);
            std::lock_guard<std::mutex> lock(stateMutex_);
            if (ssrc != 0) {
                ssrcToUser_[ssrc] = uid;
            }
            auto& sp = speakers_[uid];
            sp.userId = uid;
            if (sp.displayName.empty()) {
                sp.displayName = uid;
            }
            sp.ssrc = ssrc;
            sp.speaking = (speakingFlags != 0);
        }
        if (callbacks_.onSpeakersChanged) {
            callbacks_.onSpeakersChanged(speakers());
        }
    } else if (op == 11) {  // Clients Connect
        if (d.contains("user_ids") && d["user_ids"].is_array()) {
            for (const auto& u : d["user_ids"]) {
                if (u.is_string()) {
                    dave_.addRecognizedUser(u.get<std::string>());
                }
            }
        }
    } else if (op == 12) {  // Client Connect (single user_id in some gateway payloads)
        const std::string uid = d.value("user_id", "");
        if (!uid.empty()) {
            dave_.addRecognizedUser(uid);
        }
    } else if (op == 13) {  // Client Disconnect
        const std::string uid = d.value("user_id", "");
        if (!uid.empty()) {
            dave_.removeRecognizedUser(uid);
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                speakers_.erase(uid);
            }
            if (callbacks_.onSpeakersChanged) {
                callbacks_.onSpeakersChanged(speakers());
            }
        }
    } else if (op == 21) {  // dave_protocol_prepare_transition
        pendingTransitionId_ = static_cast<uint16_t>(d.value("transition_id", 0));
        const uint16_t ver = static_cast<uint16_t>(d.value("protocol_version", 0));
        if (ver > 0 && !dave_.isActive()) {
            std::string uid;
            std::string cid;
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                uid = selfUserId_;
                cid = channelId_;
            }
            if (dave_.init(ver, parseSnowflake(cid), uid, selfSsrc_)) {
                daveActive_.store(true);
            }
        }
        sendReadyForTransition(pendingTransitionId_);
    } else if (op == 22) {  // dave_protocol_execute_transition
        // Transición aplicada tras OP 23
    } else if (op == 24) {  // dave_protocol_prepare_epoch
        const uint64_t epoch = d.value("epoch", static_cast<uint64_t>(0));
        if (epoch == 1) {
            dave_.reset();
            sendDaveKeyPackage();
        }
    }
}

void VoiceEngine::handleVoiceBinary(const std::vector<uint8_t>& bin) {
    // Formato Server->Client: [0:2] seq (BE), [2] opcode (uint8), [3:] payload
    if (bin.size() < 3) {
        return;
    }
    voiceSeq_ = readBe16(bin.data());
    const uint8_t op = bin[2];
    const uint8_t* payload = bin.data() + 3;
    const size_t payloadLen = bin.size() - 3;

    if (op == 25) {  // dave_mls_external_sender_package
        PSC_LOG_INFO("DAVE", "RX OP 25 External Sender (" + std::to_string(payloadLen) + "B)");
        dave_.setExternalSender(payload, payloadLen);
        sendDaveKeyPackage();
    } else if (op == 27) {  // dave_mls_proposals
        PSC_LOG_INFO("DAVE", "RX OP 27 Proposals (" + std::to_string(payloadLen) + "B)");
        const auto cw = dave_.processProposals(payload, payloadLen);
        if (!cw.empty()) {
            std::vector<uint8_t> out(1 + cw.size());
            out[0] = 28;  // dave_mls_commit_welcome
            std::memcpy(out.data() + 1, cw.data(), cw.size());
            vws_.sendBinary(out.data(), out.size());
        }
    } else if (op == 29 && payloadLen > 2) {  // dave_mls_announce_commit_transition
        const uint16_t transitionId = readBe16(payload);
        const bool ok = dave_.processCommit(payload + 2, payloadLen - 2);
        PSC_LOG_INFO("DAVE", "RX OP 29 Commit transition=" + std::to_string(transitionId) + " ok=" + (ok ? "1" : "0"));
        if (ok) {
            sendReadyForTransition(transitionId);
        }
    } else if (op == 30 && payloadLen > 2) {  // dave_mls_welcome
        const uint16_t transitionId = readBe16(payload);
        const bool ok = dave_.processWelcome(payload + 2, payloadLen - 2);
        PSC_LOG_INFO("DAVE", "RX OP 30 Welcome transition=" + std::to_string(transitionId) + " ok=" + (ok ? "1" : "0"));
        if (ok) {
            sendReadyForTransition(transitionId);
        }
    }
}

void VoiceEngine::sendDaveKeyPackage() {
    const auto kp = dave_.getMarshalledKeyPackage();
    if (kp.empty()) {
        return;
    }
    std::vector<uint8_t> out(1 + kp.size());
    out[0] = 26;  // dave_mls_key_package
    std::memcpy(out.data() + 1, kp.data(), kp.size());
    vws_.sendBinary(out.data(), out.size());
}

void VoiceEngine::sendReadyForTransition(uint16_t transitionId) {
    nlohmann::json ready = {
        {"op", 23},
        {"d", {{"transition_id", transitionId}}}
    };
    vws_.sendText(ready.dump());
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

    udpSock_ = socket(AF_INET, SOCK_DGRAM, 0);
    if (udpSock_ < 0) {
        return false;
    }

    sockaddr_in remote {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(serverPort);
    if (inet_pton(AF_INET, serverIp.c_str(), &remote.sin_addr) != 1) {
        return false;
    }

    if (connect(udpSock_, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) < 0) {
        return false;
    }

    timeval tv { 2, 0 };
    setsockopt(udpSock_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int rcvBuf = 262144;
    setsockopt(udpSock_, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

    uint8_t req[74] {};
    writeBe16(req + 0, 1);   // Request
    writeBe16(req + 2, 70);  // Length
    writeBe32(req + 4, ssrc);

    if (send(udpSock_, req, sizeof(req), 0) != sizeof(req)) {
        return false;
    }

    uint8_t resp[74] {};
    const ssize_t n = recv(udpSock_, resp, sizeof(resp), 0);
    if (n < 74 || readBe16(resp) != 2) {
        return false;
    }

    resp[71] = '\0';
    outExternalIp = reinterpret_cast<const char*>(resp + 8);
    outExternalPort = readBe16(resp + 72);

    const int fl = fcntl(udpSock_, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(udpSock_, F_SETFL, fl | O_NONBLOCK);
    }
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

    uint8_t nonce[24] {};
    const uint32_t counter = aeadNonceCounter_++;
    std::memcpy(nonce, &counter, sizeof(counter));

    std::vector<uint8_t> pkt(12 + davePayload.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES + 4);
    std::memcpy(pkt.data(), rtpHdr, 12);

    unsigned long long cipherLen = 0;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(
            pkt.data() + 12,
            &cipherLen,
            davePayload.data(),
            davePayload.size(),
            rtpHdr,
            12,
            nullptr,
            nonce,
            secretKey_) != 0) {
        return false;
    }

    std::memcpy(pkt.data() + 12 + cipherLen, nonce, 4);
    pkt.resize(12 + static_cast<size_t>(cipherLen) + 4);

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

        uint8_t nonce[24] {};
        std::memcpy(nonce, buf + total - 4, 4);

        const size_t cipherLen = total - aadLen - 4;
        std::vector<uint8_t> plain(cipherLen);
        unsigned long long plainLen = 0;
        if (crypto_aead_xchacha20poly1305_ietf_decrypt(
                plain.data(),
                &plainLen,
                nullptr,
                buf + aadLen,
                cipherLen,
                buf,
                aadLen,
                nonce,
                secretKey_) != 0) {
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
            if (seqDiff == 0 || seqDiff < -10) {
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
            while (st.frames.size() >= kJitterMaxFrames) {
                st.frames.pop_front();
            }
            st.frames.push_back(pcm);
            st.lastRtpSeq = rtpSeq;
            st.hasLastSeq = true;
            st.lastPacketMs = nowSystemMs();
            if (!st.primed && st.frames.size() >= kJitterTargetFrames) {
                st.primed = true;
            }
            ++rxDecodedCount_;
            if (rxDecodedCount_ == 1 || (rxDecodedCount_ % 250) == 0) {
                PSC_LOG_INFO("VOICE", "RX audio packets decoded=" + std::to_string(rxDecodedCount_) +
                             " ssrc=" + std::to_string(ssrc) +
                             " sender=" + senderId +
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
}

void VoiceEngine::mediaLoop() {
    int16_t micPcm[Ps4Audio::kOpusFrameSamples] {};
    uint8_t opusOut[1276] {};
    constexpr uint8_t kOpusSilence[3] { 0xF8, 0xFF, 0xFE };
    bool wasSpeaking = false;
    int vadHangoverFrames = 0;
    int silenceFramesRemaining = 0;
    int64_t nextMixMs = nowSystemMs() + 20;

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
            const bool muted = audio_.isMuted();
            float frameRms = 0.0f;
            if (!muted) {
                double sumSq = 0.0;
                for (int i = 0; i < Ps4Audio::kOpusFrameSamples; ++i) {
                    const double norm = static_cast<double>(micPcm[i]) / 32768.0;
                    sumSq += norm * norm;
                }
                frameRms = static_cast<float>(std::sqrt(sumSq / static_cast<double>(Ps4Audio::kOpusFrameSamples)));
            }
            const bool aboveVad = !muted && (frameRms >= config_.audio.vadThreshold);
            if (muted) {
                vadHangoverFrames = 0;
            } else if (aboveVad) {
                vadHangoverFrames = 18;
            } else if (vadHangoverFrames > 0) {
                --vadHangoverFrames;
            }

            const bool activeVoice = !muted && (vadHangoverFrames > 0);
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
                    encryptAndSendAudio(opusOut, static_cast<size_t>(encBytes));
                }
            } else if (silenceFramesRemaining > 0) {
                encryptAndSendAudio(kOpusSilence, sizeof(kOpusSilence));
                --silenceFramesRemaining;
                if (silenceFramesRemaining == 0) {
                    sendSpeaking(false);
                }
            }
            // Always advance RTP timestamp by 960 samples (20 ms) even during silence so
            // Discord/WebRTC NetEQ jitter buffers on remote peers never stall after pauses.
            rtpTimestamp_ += Ps4Audio::kOpusFrameSamples;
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
