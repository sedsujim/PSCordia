#include "pscordia/voice/stream_engine.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/platform/ps4_random.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <opus/opus.h>
#include <sodium.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#if PSCORDIA_ENABLE_VIDEO
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#endif

namespace pscordia {

namespace {

constexpr uint8_t kPtOpus = 120;
constexpr uint8_t kPtH264 = 101;
constexpr uint8_t kPtVp8 = 103;
constexpr size_t kMaxRtpPayload = 1150;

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

int64_t nowStreamMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

uint64_t parseStreamSnowflake(const std::string& s) {
    if (s.empty()) {
        return 0;
    }
    return std::strtoull(s.c_str(), nullptr, 10);
}

}  // namespace

StreamEngine::StreamEngine(const AppConfig& config, Ps4Audio& audio, VideoFrameServer& videoServer)
    : config_(config), audio_(audio), videoServer_(videoServer) {
    initPs4Crypto();
}

StreamEngine::~StreamEngine() {
    stop();
}

void StreamEngine::setStatusCallback(StatusCallback cb) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    statusCb_ = std::move(cb);
}

void StreamEngine::updateConfig(const AppConfig& config) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    config_ = config;
}

std::string StreamEngine::activeStreamKey() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return streamKey_;
}

std::string StreamEngine::activeStreamLabel() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return streamLabel_;
}

void StreamEngine::notifyStatus(StreamStatus st) {
    status_.store(st, std::memory_order_relaxed);
    StatusCallback cb;
    std::string skey;
    std::string slabel;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        cb = statusCb_;
        skey = streamKey_;
        slabel = streamLabel_;
    }
    if (cb) {
        cb(st, skey, slabel);
    }
}

void StreamEngine::beginWatch(const std::string& streamKey,
                              const std::string& label,
                              const std::string& selfUserId,
                              const std::string& voiceSessionId,
                              const std::string& streamerUserId) {
    stop();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        mode_ = Mode::Watching;
        streamKey_ = streamKey;
        streamLabel_ = label.empty() ? streamerUserId : label;
        selfUserId_ = selfUserId;
        voiceSessionId_ = voiceSessionId;
        streamerUserId_ = streamerUserId;
        rtcServerId_.clear();
        endpoint_.clear();
        streamToken_.clear();
    }
    notifyStatus(StreamStatus::Connecting);
}

void StreamEngine::beginBroadcast(const std::string& streamKey,
                                  const std::string& selfUserId,
                                  const std::string& voiceSessionId) {
    stop();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        mode_ = Mode::Broadcasting;
        streamKey_ = streamKey;
        streamLabel_ = "PS4 720p H.264";
        selfUserId_ = selfUserId;
        voiceSessionId_ = voiceSessionId;
        streamerUserId_ = selfUserId;
        rtcServerId_.clear();
        endpoint_.clear();
        streamToken_.clear();
    }
    notifyStatus(StreamStatus::Connecting);
}

void StreamEngine::onStreamCreate(const std::string& streamKey, const std::string& rtcServerId) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (mode_ == Mode::None || (!streamKey_.empty() && streamKey_ != streamKey)) {
        return;
    }
    streamKey_ = streamKey;
    rtcServerId_ = rtcServerId;
    tryStartIfReadyLocked();
}

void StreamEngine::onStreamServerUpdate(const std::string& streamKey,
                                        const std::string& endpoint,
                                        const std::string& token) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (mode_ == Mode::None || (!streamKey_.empty() && streamKey_ != streamKey)) {
        return;
    }
    streamKey_ = streamKey;
    endpoint_ = endpoint;
    streamToken_ = token;
    tryStartIfReadyLocked();
}

void StreamEngine::tryStartIfReadyLocked() {
    if (running_.load() || mode_ == Mode::None) {
        return;
    }
    if (rtcServerId_.empty() || endpoint_.empty() || streamToken_.empty() ||
        voiceSessionId_.empty() || selfUserId_.empty()) {
        return;
    }
    running_.store(true);
    gwThread_.start([this]() { gatewayLoop(); });
}

void StreamEngine::stop() {
    stopThreads();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        mode_ = Mode::None;
        streamKey_.clear();
        streamLabel_.clear();
        streamerUserId_.clear();
        rtcServerId_.clear();
        endpoint_.clear();
        streamToken_.clear();
    }
    if (status_.load() != StreamStatus::Idle) {
        notifyStatus(StreamStatus::Idle);
    }
}

void StreamEngine::stopThreads() {
    running_.store(false);
    udpReady_.store(false);
    capture_.stop();
    sws_.close(1000);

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

    if (opusDec_) {
        opus_decoder_destroy(static_cast<OpusDecoder*>(opusDec_));
        opusDec_ = nullptr;
    }

#if PSCORDIA_ENABLE_VIDEO
    if (ffPkt_) {
        auto* pkt = static_cast<AVPacket*>(ffPkt_);
        av_packet_free(&pkt);
        ffPkt_ = nullptr;
    }
    if (ffFrame_) {
        auto* fr = static_cast<AVFrame*>(ffFrame_);
        av_frame_free(&fr);
        ffFrame_ = nullptr;
    }
    if (ffYuvFrame_) {
        auto* fr = static_cast<AVFrame*>(ffYuvFrame_);
        av_frame_free(&fr);
        ffYuvFrame_ = nullptr;
    }
    if (ffSws_) {
        sws_freeContext(static_cast<SwsContext*>(ffSws_));
        ffSws_ = nullptr;
    }
    if (ffCodecCtx_) {
        auto* ctx = static_cast<AVCodecContext*>(ffCodecCtx_);
        avcodec_free_context(&ctx);
        ffCodecCtx_ = nullptr;
    }
    ffActiveCodecId_ = 0;
    ffSwsW_ = 0;
    ffSwsH_ = 0;
    ffSwsFmt_ = -1;
#endif

    frameAssembly_.clear();
    assemblyHasTs_ = false;
    dave_.shutdown();
}

void StreamEngine::gatewayLoop() {
    std::string ep;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        ep = endpoint_;
    }

    const std::string wssUrl = "wss://" + ep + "/?v=8";
    std::string err;
    const std::string caPath = resolveCaBundlePath();
    if (!sws_.connect(wssUrl, caPath, config_.verifyTls, "PSCordia/0.1", err)) {
        PSC_LOG_ERROR("STREAM", "Stream WS connect failed: " + err);
        notifyStatus(StreamStatus::Error);
        running_.store(false);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        nlohmann::json ident = {
            {"op", 0},
            {"d", {
                {"server_id", rtcServerId_},
                {"user_id", selfUserId_},
                {"session_id", voiceSessionId_},
                {"token", streamToken_},
                {"video", true},
                {"streams", nlohmann::json::array({{
                    {"type", "screen"},
                    {"rid", "100"},
                    {"quality", 100}
                }})},
                {"max_dave_protocol_version", DaveSession::maxProtocolVersion()}
            }}
        };
        sws_.sendText(ident.dump());
        PSC_LOG_INFO("STREAM", "Sent Stream OP 0 Identify rtc_server_id=" + rtcServerId_);
    }

    remoteVideoSsrc_ = 0;
    decodedVideoFrames_ = 0;
    sentVideoFrames_ = 0;
    lastDecodedFrameMs_ = 0;
    lastPliSentMs_ = 0;

    int64_t lastHbMs = nowStreamMs();

    while (running_.load(std::memory_order_relaxed) && sws_.isConnected()) {
        WsFrame frame;
        const int rc = sws_.pollFrame(frame, 20);
        if (rc > 0) {
            if (frame.opcode == WsOpcode::Text) {
                const std::string txt(frame.payload.begin(), frame.payload.end());
                handleStreamText(txt);
            } else if (frame.opcode == WsOpcode::Binary) {
                handleStreamBinary(frame.payload);
            }
        } else if (rc < 0) {
            PSC_LOG_WARN("STREAM", "Stream WS closed code=" + std::to_string(frame.closeCode));
            break;
        }

        const int64_t nowMs = nowStreamMs();
        if (nowMs < lastHbMs) {
            lastHbMs = nowMs;
        } else if ((nowMs - lastHbMs) >= heartbeatIntervalMs_) {
            nlohmann::json hb = {
                {"op", 3},
                {"d", {{"t", static_cast<uint64_t>(nowMs)}, {"seq_ack", voiceSeq_}}}
            };
            sws_.sendText(hb.dump());
            lastHbMs = nowMs;
        }
    }

    running_.store(false);
    udpReady_.store(false);
    capture_.stop();
    if (status_.load() != StreamStatus::Idle) {
        notifyStatus(StreamStatus::Idle);
    }
}

void StreamEngine::handleStreamText(const std::string& rawJson) {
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

    if (op == 8) {
        heartbeatIntervalMs_ = d.value("heartbeat_interval", 13750);
    } else if (op == 2) {  // Ready
        selfSsrc_ = d.value("ssrc", static_cast<uint32_t>(0));
        videoSsrc_ = selfSsrc_ + 1;
        rtxSsrc_ = selfSsrc_ + 2;
        serverIp_ = d.value("ip", "");
        serverPort_ = static_cast<uint16_t>(d.value("port", 0));

        std::string extIp;
        uint16_t extPort = 0;
        if (!performUdpDiscovery(serverIp_, serverPort_, selfSsrc_, extIp, extPort)) {
            PSC_LOG_ERROR("STREAM", "Stream UDP discovery failed");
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
                }},
                {"codecs", nlohmann::json::array({
                    {{"name", "opus"}, {"type", "audio"}, {"priority", 1000}, {"payload_type", kPtOpus}},
                    {{"name", "H264"}, {"type", "video"}, {"priority", 1000}, {"payload_type", kPtH264}, {"rtx_payload_type", 102}, {"encode", true}, {"decode", true}},
                    {{"name", "VP8"}, {"type", "video"}, {"priority", 2000}, {"payload_type", kPtVp8}, {"rtx_payload_type", 104}, {"encode", false}, {"decode", true}}
                })}
            }}
        };
        sws_.sendText(sel.dump());
        PSC_LOG_INFO("STREAM", "Sent Stream OP 1 Select Protocol (H264/VP8 + DAVE)");
    } else if (op == 4) {  // Session Description
        if (d.contains("secret_key") && d["secret_key"].is_array() && d["secret_key"].size() >= 32) {
            for (size_t i = 0; i < 32; ++i) {
                secretKey_[i] = static_cast<uint8_t>(d["secret_key"][i].get<int>());
            }
        }

        const uint16_t daveVer = static_cast<uint16_t>(d.value("dave_protocol_version", 0));
        Mode modeCopy = Mode::None;
        std::string uid;
        std::string rtcId;
        std::string targetUid;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            modeCopy = mode_;
            uid = selfUserId_;
            rtcId = rtcServerId_;
            targetUid = streamerUserId_;
        }

        if (daveVer > 0) {
            if (!targetUid.empty()) {
                dave_.addRecognizedUser(targetUid);
            }
            if (dave_.init(daveVer, parseStreamSnowflake(rtcId), uid, selfSsrc_)) {
                if (modeCopy == Mode::Broadcasting) {
                    dave_.assignVideoSsrc(videoSsrc_, 4 /* DAVE_CODEC_H264 */);
                }
                sendDaveKeyPackage();
            }
        }

        udpReady_.store(true);

        if (modeCopy == Mode::Watching) {
            nlohmann::json wants = {
                {"op", 15},
                {"d", {{"any", 100}}}
            };
            sws_.sendText(wants.dump());
            notifyStatus(StreamStatus::Watching);
        } else if (modeCopy == Mode::Broadcasting) {
            nlohmann::json vidOp = {
                {"op", 12},
                {"d", {
                    {"audio_ssrc", selfSsrc_},
                    {"video_ssrc", videoSsrc_},
                    {"rtx_ssrc", rtxSsrc_},
                    {"streams", nlohmann::json::array({{
                        {"type", "video"},
                        {"rid", "100"},
                        {"ssrc", videoSsrc_},
                        {"rtx_ssrc", rtxSsrc_},
                        {"active", true},
                        {"quality", 100},
                        {"max_resolution", {{"type", "fixed"}, {"width", 1280}, {"height", 720}}},
                        {"max_framerate", 30},
                        {"max_bitrate", 3500000}
                    }})}
                }}
            };
            sws_.sendText(vidOp.dump());
            capture_.start(1280, 720, 30, 3500, [this](const uint8_t* data, size_t len, bool /*isKf*/, uint64_t pts90k) {
                publishEncodedH264(data, len, pts90k);
            });
            notifyStatus(StreamStatus::Broadcasting);
        }

        if (!mediaThread_.joinable()) {
            mediaThread_.start([this]() { mediaLoop(); }, 1024u * 1024u);
        }
        PSC_LOG_INFO("STREAM", "Stream session ready (daveVer=" + std::to_string(daveVer) + ")");
    } else if (op == 11) {
        if (d.contains("user_ids") && d["user_ids"].is_array()) {
            for (const auto& u : d["user_ids"]) {
                if (u.is_string()) {
                    dave_.addRecognizedUser(u.get<std::string>());
                }
            }
        }
    } else if (op == 12) {  // Client Connect / Remote Video SSRC
        const std::string uid = d.value("user_id", "");
        if (!uid.empty()) {
            dave_.addRecognizedUser(uid);
        }
        const uint32_t vssrc = d.value("video_ssrc", static_cast<uint32_t>(0));
        if (vssrc != 0) {
            remoteVideoSsrc_ = vssrc;
            PSC_LOG_INFO("STREAM", "Remote video_ssrc=" + std::to_string(vssrc) + " user=" + uid);
            sendRtcpPli(vssrc);
        }
    } else if (op == 13) {
        const std::string uid = d.value("user_id", "");
        if (!uid.empty()) {
            dave_.removeRecognizedUser(uid);
        }
    } else if (op == 21) {
        const uint16_t tid = static_cast<uint16_t>(d.value("transition_id", 0));
        sendReadyForTransition(tid);
    } else if (op == 24) {
        if (d.value("epoch", static_cast<uint64_t>(0)) == 1) {
            dave_.reset();
            sendDaveKeyPackage();
        }
    }
}

void StreamEngine::handleStreamBinary(const std::vector<uint8_t>& bin) {
    if (bin.size() < 3) {
        return;
    }
    voiceSeq_ = readBe16(bin.data());
    const uint8_t op = bin[2];
    const uint8_t* payload = bin.data() + 3;
    const size_t payloadLen = bin.size() - 3;

    if (op == 25) {
        dave_.setExternalSender(payload, payloadLen);
        sendDaveKeyPackage();
    } else if (op == 27) {
        const auto cw = dave_.processProposals(payload, payloadLen);
        if (!cw.empty()) {
            std::vector<uint8_t> out(1 + cw.size());
            out[0] = 28;
            std::memcpy(out.data() + 1, cw.data(), cw.size());
            sws_.sendBinary(out.data(), out.size());
        }
    } else if (op == 29 && payloadLen > 2) {
        const uint16_t tid = readBe16(payload);
        if (dave_.processCommit(payload + 2, payloadLen - 2)) {
            sendReadyForTransition(tid);
        }
    } else if (op == 30 && payloadLen > 2) {
        const uint16_t tid = readBe16(payload);
        if (dave_.processWelcome(payload + 2, payloadLen - 2)) {
            sendReadyForTransition(tid);
        }
    }
}

void StreamEngine::sendDaveKeyPackage() {
    const auto kp = dave_.getMarshalledKeyPackage();
    if (kp.empty()) {
        return;
    }
    std::vector<uint8_t> out(1 + kp.size());
    out[0] = 26;
    std::memcpy(out.data() + 1, kp.data(), kp.size());
    sws_.sendBinary(out.data(), out.size());
}

void StreamEngine::sendReadyForTransition(uint16_t transitionId) {
    nlohmann::json ready = {
        {"op", 23},
        {"d", {{"transition_id", transitionId}}}
    };
    sws_.sendText(ready.dump());
}

bool StreamEngine::performUdpDiscovery(const std::string& serverIp,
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
    int rcvBuf = 524288;
    setsockopt(udpSock_, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

    uint8_t req[74] {};
    writeBe16(req + 0, 1);
    writeBe16(req + 2, 70);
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

bool StreamEngine::sendAeadRtpPacket(const uint8_t* rtpHdr,
                                     size_t hdrLen,
                                     const uint8_t* payload,
                                     size_t payloadLen) {
    if (udpSock_ < 0 || !udpReady_.load(std::memory_order_relaxed)) {
        return false;
    }

    uint8_t nonce[24] {};
    const uint32_t counter = aeadNonceCounter_.fetch_add(1, std::memory_order_relaxed);
    std::memcpy(nonce, &counter, sizeof(counter));

    std::vector<uint8_t> pkt(hdrLen + payloadLen + crypto_aead_xchacha20poly1305_ietf_ABYTES + 4);
    std::memcpy(pkt.data(), rtpHdr, hdrLen);

    unsigned long long cipherLen = 0;
    if (crypto_aead_xchacha20poly1305_ietf_encrypt(
            pkt.data() + hdrLen,
            &cipherLen,
            payload,
            payloadLen,
            rtpHdr,
            hdrLen,
            nullptr,
            nonce,
            secretKey_) != 0) {
        return false;
    }

    std::memcpy(pkt.data() + hdrLen + cipherLen, nonce, 4);
    pkt.resize(hdrLen + static_cast<size_t>(cipherLen) + 4);

    std::lock_guard<std::mutex> lock(udpSendMutex_);
    return send(udpSock_, pkt.data(), pkt.size(), 0) > 0;
}

void StreamEngine::sendRtcpPli(uint32_t mediaSsrc) {
    if (udpSock_ < 0 || !udpReady_.load(std::memory_order_relaxed) || mediaSsrc == 0) {
        return;
    }
    uint8_t rtcpHdr[8] {};
    rtcpHdr[0] = 0x81;  // V=2, P=0, FMT=1 (PLI)
    rtcpHdr[1] = 206;   // PSFB
    writeBe16(rtcpHdr + 2, 2);
    writeBe32(rtcpHdr + 4, selfSsrc_);

    uint8_t mediaSsrcBe[4] {};
    writeBe32(mediaSsrcBe, mediaSsrc);
    sendAeadRtpPacket(rtcpHdr, sizeof(rtcpHdr), mediaSsrcBe, sizeof(mediaSsrcBe));
    lastPliSentMs_ = nowStreamMs();
}

void StreamEngine::receiveAndProcessUdp(int64_t nowMs) {
    if (udpSock_ < 0) {
        return;
    }

    uint8_t buf[2048];
    while (true) {
        const ssize_t n = recv(udpSock_, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        if (n < 12 + 16 + 4) {
            continue;
        }

        // RTCP packets (PT 200..206)
        if (buf[1] >= 200 && buf[1] <= 206) {
            const uint8_t fmt = buf[0] & 0x1Fu;
            if (buf[1] == 206 && (fmt == 1 || fmt == 4)) {
                capture_.requestKeyframe();
            }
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
            aadLen += 4;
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
        if (mediaLen == 0) {
            continue;
        }

        const uint8_t* media = plain.data() + mediaOffset;
        const uint8_t pt = buf[1] & 0x7Fu;
        const bool marker = (buf[1] & 0x80u) != 0;
        const uint32_t rtpTs = readBe32(buf + 4);
        const uint32_t ssrc = readBe32(buf + 8);

        std::string senderId;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            senderId = streamerUserId_;
        }

        if (pt == kPtOpus) {
            std::vector<uint8_t> opusFrame;
            if (!dave_.decryptOpusFrame(senderId, media, mediaLen, opusFrame)) {
                continue;
            }
            if (!opusDec_) {
                int err = 0;
                opusDec_ = opus_decoder_create(Ps4Audio::kSampleRate, 2, &err);
                if (err != OPUS_OK) {
                    opusDec_ = nullptr;
                }
            }
            if (opusDec_) {
                int16_t pcm[Ps4Audio::kOpusFrameSamples * 2] {};
                if (opus_decode(static_cast<OpusDecoder*>(opusDec_), opusFrame.data(),
                                static_cast<opus_int32>(opusFrame.size()), pcm,
                                Ps4Audio::kOpusFrameSamples, 0) == Ps4Audio::kOpusFrameSamples) {
                    audio_.writePlaybackFrame48kStereo(pcm);
                }
            }
        } else if (pt == kPtH264 || pt == kPtVp8) {
            if (remoteVideoSsrc_ == 0 && ssrc != 0) {
                remoteVideoSsrc_ = ssrc;
            }
            if (!assemblyHasTs_ || assemblyTs_ != rtpTs || assemblyCodec_ != pt) {
                frameAssembly_.clear();
                assemblyTs_ = rtpTs;
                assemblyCodec_ = pt;
                assemblyHasTs_ = true;
            }
            if (pt == kPtH264) {
                handleH264Rtp(media, mediaLen, rtpTs, marker);
            } else {
                handleVp8Rtp(media, mediaLen, rtpTs, marker);
            }
            if (marker && !frameAssembly_.empty()) {
                decodeAndPublishVideoFrame(pt);
                frameAssembly_.clear();
                assemblyHasTs_ = false;
                lastDecodedFrameMs_ = nowMs;
            }
        }
    }
}

void StreamEngine::handleH264Rtp(const uint8_t* media, size_t mediaLen, uint32_t /*rtpTs*/, bool /*marker*/) {
    if (mediaLen < 1) {
        return;
    }
    static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
    const uint8_t nalType = media[0] & 0x1Fu;

    if (nalType >= 1 && nalType <= 23) {
        frameAssembly_.insert(frameAssembly_.end(), kSc, kSc + 4);
        frameAssembly_.insert(frameAssembly_.end(), media, media + mediaLen);
    } else if (nalType == 24) {  // STAP-A
        size_t off = 1;
        while (off + 2 <= mediaLen) {
            const uint16_t sz = readBe16(media + off);
            off += 2;
            if (off + sz > mediaLen) {
                break;
            }
            frameAssembly_.insert(frameAssembly_.end(), kSc, kSc + 4);
            frameAssembly_.insert(frameAssembly_.end(), media + off, media + off + sz);
            off += sz;
        }
    } else if (nalType == 28 && mediaLen >= 2) {  // FU-A
        const bool startBit = (media[1] & 0x80u) != 0;
        if (startBit) {
            const uint8_t origHdr = static_cast<uint8_t>((media[0] & 0xE0u) | (media[1] & 0x1Fu));
            frameAssembly_.insert(frameAssembly_.end(), kSc, kSc + 4);
            frameAssembly_.push_back(origHdr);
        }
        frameAssembly_.insert(frameAssembly_.end(), media + 2, media + mediaLen);
    }
}

void StreamEngine::handleVp8Rtp(const uint8_t* media, size_t mediaLen, uint32_t /*rtpTs*/, bool /*marker*/) {
    if (mediaLen < 2) {
        return;
    }
    size_t off = 1;
    const uint8_t b0 = media[0];
    if (b0 & 0x80u) {  // X bit
        if (off >= mediaLen) return;
        const uint8_t ext = media[off++];
        if (ext & 0x80u) {  // I (PictureID)
            if (off >= mediaLen) return;
            if (media[off] & 0x80u) {
                off += 2;
            } else {
                off += 1;
            }
        }
        if (ext & 0x40u) {  // L (TL0PICIDX)
            off += 1;
        }
        if (ext & 0x30u) {  // T/K (TID/KEYIDX)
            off += 1;
        }
    }
    if (off < mediaLen) {
        frameAssembly_.insert(frameAssembly_.end(), media + off, media + mediaLen);
    }
}

void StreamEngine::decodeAndPublishVideoFrame(int codecType) {
#if PSCORDIA_ENABLE_VIDEO
    std::string senderId;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        senderId = streamerUserId_;
    }

    std::vector<uint8_t> plainVideo;
    if (!dave_.decryptVideoFrame(senderId, frameAssembly_.data(), frameAssembly_.size(), plainVideo)) {
        return;
    }

    const int targetCodecId = (codecType == kPtVp8) ? AV_CODEC_ID_VP8 : AV_CODEC_ID_H264;
    if (!ffCodecCtx_ || ffActiveCodecId_ != targetCodecId) {
        if (ffCodecCtx_) {
            auto* old = static_cast<AVCodecContext*>(ffCodecCtx_);
            avcodec_free_context(&old);
            ffCodecCtx_ = nullptr;
        }
        const AVCodec* codec = avcodec_find_decoder(static_cast<AVCodecID>(targetCodecId));
        if (!codec) {
            return;
        }
        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        if (!ctx) {
            return;
        }
        ctx->thread_count = 2;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        if (avcodec_open2(ctx, codec, nullptr) < 0) {
            avcodec_free_context(&ctx);
            return;
        }
        ffCodecCtx_ = ctx;
        ffActiveCodecId_ = targetCodecId;
        if (!ffPkt_) ffPkt_ = av_packet_alloc();
        if (!ffFrame_) ffFrame_ = av_frame_alloc();
        if (!ffYuvFrame_) ffYuvFrame_ = av_frame_alloc();
    }

    auto* ctx = static_cast<AVCodecContext*>(ffCodecCtx_);
    auto* pkt = static_cast<AVPacket*>(ffPkt_);
    auto* frame = static_cast<AVFrame*>(ffFrame_);
    auto* yuvFrame = static_cast<AVFrame*>(ffYuvFrame_);
    if (!ctx || !pkt || !frame) {
        return;
    }

    av_packet_unref(pkt);
    pkt->data = plainVideo.data();
    pkt->size = static_cast<int>(plainVideo.size());
    if (avcodec_send_packet(ctx, pkt) < 0) {
        return;
    }

    while (avcodec_receive_frame(ctx, frame) == 0) {
        if (frame->width <= 0 || frame->height <= 0) {
            continue;
        }
        if (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) {
            videoServer_.publishFrame(
                static_cast<uint32_t>(frame->width),
                static_cast<uint32_t>(frame->height),
                frame->data[0], frame->linesize[0],
                frame->data[1], frame->linesize[1],
                frame->data[2], frame->linesize[2]);
        } else if (yuvFrame) {
            if (!ffSws_ || ffSwsW_ != frame->width || ffSwsH_ != frame->height || ffSwsFmt_ != frame->format) {
                if (ffSws_) {
                    sws_freeContext(static_cast<SwsContext*>(ffSws_));
                }
                ffSws_ = sws_getContext(
                    frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                    frame->width, frame->height, AV_PIX_FMT_YUV420P,
                    SWS_BILINEAR, nullptr, nullptr, nullptr);
                ffSwsW_ = frame->width;
                ffSwsH_ = frame->height;
                ffSwsFmt_ = frame->format;
                av_frame_unref(yuvFrame);
                yuvFrame->format = AV_PIX_FMT_YUV420P;
                yuvFrame->width = frame->width;
                yuvFrame->height = frame->height;
                av_frame_get_buffer(yuvFrame, 32);
            }
            if (ffSws_) {
                sws_scale(static_cast<SwsContext*>(ffSws_), frame->data, frame->linesize,
                          0, frame->height, yuvFrame->data, yuvFrame->linesize);
                videoServer_.publishFrame(
                    static_cast<uint32_t>(frame->width),
                    static_cast<uint32_t>(frame->height),
                    yuvFrame->data[0], yuvFrame->linesize[0],
                    yuvFrame->data[1], yuvFrame->linesize[1],
                    yuvFrame->data[2], yuvFrame->linesize[2]);
            }
        }
        ++decodedVideoFrames_;
        if (decodedVideoFrames_ == 1 || (decodedVideoFrames_ % 180) == 0) {
            PSC_LOG_INFO("STREAM", "Decoded RX video frames=" + std::to_string(decodedVideoFrames_) +
                         " (" + std::to_string(frame->width) + "x" + std::to_string(frame->height) + ")");
        }
    }
#else
    (void)codecType;
#endif
}

void StreamEngine::publishEncodedH264(const uint8_t* annexBData, size_t len, uint64_t pts90k) {
    if (!running_.load(std::memory_order_relaxed) || !udpReady_.load(std::memory_order_relaxed) ||
        !annexBData || len < 4) {
        return;
    }

    std::vector<uint8_t> daveOut;
    if (!dave_.encryptVideoFrame(videoSsrc_, annexBData, len, daveOut) || daveOut.empty()) {
        return;
    }

    struct NalSpan {
        size_t offset;
        size_t length;
    };
    std::vector<NalSpan> nalus;

    size_t i = 0;
    size_t currentStart = 0;
    bool inNal = false;
    while (i + 2 < daveOut.size()) {
        bool isSc = false;
        size_t scLen = 0;
        if (daveOut[i] == 0 && daveOut[i + 1] == 0 && daveOut[i + 2] == 1) {
            isSc = true;
            scLen = 3;
        } else if (i + 3 < daveOut.size() && daveOut[i] == 0 && daveOut[i + 1] == 0 &&
                   daveOut[i + 2] == 0 && daveOut[i + 3] == 1) {
            isSc = true;
            scLen = 4;
        }

        if (isSc) {
            if (inNal && i > currentStart) {
                nalus.push_back(NalSpan{currentStart, i - currentStart});
            }
            i += scLen;
            currentStart = i;
            inNal = true;
        } else {
            ++i;
        }
    }
    if (inNal && daveOut.size() > currentStart) {
        nalus.push_back(NalSpan{currentStart, daveOut.size() - currentStart});
    } else if (nalus.empty()) {
        nalus.push_back(NalSpan{0, daveOut.size()});
    }

    const uint32_t ts32 = static_cast<uint32_t>(pts90k & 0xFFFFFFFFu);

    for (size_t ni = 0; ni < nalus.size(); ++ni) {
        const uint8_t* nal = daveOut.data() + nalus[ni].offset;
        const size_t nalLen = nalus[ni].length;
        const bool isLastNal = (ni + 1 == nalus.size());
        if (nalLen == 0) {
            continue;
        }

        if (nalLen <= kMaxRtpPayload) {
            uint8_t rtpHdr[12] {};
            rtpHdr[0] = 0x80;
            rtpHdr[1] = static_cast<uint8_t>(kPtH264 | (isLastNal ? 0x80u : 0x00u));
            writeBe16(rtpHdr + 2, videoRtpSeq_++);
            writeBe32(rtpHdr + 4, ts32);
            writeBe32(rtpHdr + 8, videoSsrc_);
            sendAeadRtpPacket(rtpHdr, sizeof(rtpHdr), nal, nalLen);
        } else {
            // RFC 6184 FU-A fragmentation
            const uint8_t nalHdr = nal[0];
            const uint8_t fuIndicator = static_cast<uint8_t>((nalHdr & 0xE0u) | 28u);
            const uint8_t nalType = nalHdr & 0x1Fu;
            size_t pos = 1;
            const size_t maxChunk = kMaxRtpPayload - 2;
            uint8_t fuPkt[kMaxRtpPayload] {};

            while (pos < nalLen) {
                const bool isStart = (pos == 1);
                const size_t chunk = std::min(maxChunk, nalLen - pos);
                const bool isEnd = (pos + chunk >= nalLen);

                fuPkt[0] = fuIndicator;
                fuPkt[1] = static_cast<uint8_t>((isStart ? 0x80u : 0u) | (isEnd ? 0x40u : 0u) | nalType);
                std::memcpy(fuPkt + 2, nal + pos, chunk);

                uint8_t rtpHdr[12] {};
                rtpHdr[0] = 0x80;
                rtpHdr[1] = static_cast<uint8_t>(kPtH264 | ((isLastNal && isEnd) ? 0x80u : 0x00u));
                writeBe16(rtpHdr + 2, videoRtpSeq_++);
                writeBe32(rtpHdr + 4, ts32);
                writeBe32(rtpHdr + 8, videoSsrc_);
                sendAeadRtpPacket(rtpHdr, sizeof(rtpHdr), fuPkt, 2 + chunk);
                pos += chunk;
            }
        }
    }

    ++sentVideoFrames_;
    if (sentVideoFrames_ == 1 || (sentVideoFrames_ % 180) == 0) {
        PSC_LOG_INFO("STREAM", "Sent Go Live H264 frames=" + std::to_string(sentVideoFrames_));
    }
}

void StreamEngine::mediaLoop() {
    while (running_.load(std::memory_order_relaxed)) {
        const int64_t nowMs = nowStreamMs();
        receiveAndProcessUdp(nowMs);

        Mode modeCopy = Mode::None;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            modeCopy = mode_;
        }
        if (modeCopy == Mode::Watching && remoteVideoSsrc_ != 0) {
            if ((nowMs - lastDecodedFrameMs_) > 3000 && (nowMs - lastPliSentMs_) > 2500) {
                sendRtcpPli(remoteVideoSsrc_);
            }
        }

        if (udpSock_ >= 0) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(udpSock_, &rfds);
            timeval tv { 0, 5000 };
            select(udpSock_ + 1, &rfds, nullptr, nullptr, &tv);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

}  // namespace pscordia
