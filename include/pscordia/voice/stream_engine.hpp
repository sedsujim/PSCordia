#pragma once

#include "pscordia/core/config.hpp"
#include "pscordia/core/thread_util.hpp"
#include "pscordia/discord/models.hpp"
#include "pscordia/discord/tls_websocket.hpp"
#include "pscordia/ipc/video_frame_bridge.hpp"
#include "pscordia/platform/ps4_audio.hpp"
#include "pscordia/platform/ps4_video_capture.hpp"
#include "pscordia/voice/dave_session.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace pscordia {

/**
 * Motor de Streaming de Discord (Go Live / Watch Stream):
 * - Conexión secundaria al Stream Voice Gateway v8
 * - Negociación de codecs H.264/VP8 + audio Opus + DAVE E2EE
 * - Watch Stream: RTP/RTCP -> DAVE Decrypt -> FFmpeg YUV420P -> VideoFrameServer -> SDL2
 * - Go Live: Ps4VideoCapture (720p H.264 VCE / fallback MPEG-TS) -> DAVE Encrypt -> RFC 6184 RTP -> UDP
 */
class StreamEngine {
public:
    using StatusCallback = std::function<void(StreamStatus, const std::string& streamKey, const std::string& label)>;

    StreamEngine(const AppConfig& config, Ps4Audio& audio, VideoFrameServer& videoServer);
    ~StreamEngine();

    StreamEngine(const StreamEngine&) = delete;
    StreamEngine& operator=(const StreamEngine&) = delete;

    void setStatusCallback(StatusCallback cb);
    void setErrorCallback(std::function<void(const std::string&)> cb);
    void updateConfig(const AppConfig& config);

    void beginWatch(const std::string& streamKey,
                    const std::string& label,
                    const std::string& selfUserId,
                    const std::string& voiceSessionId,
                    const std::string& streamerUserId);

    void beginBroadcast(const std::string& streamKey,
                        const std::string& selfUserId,
                        const std::string& voiceSessionId);

    void onStreamCreate(const std::string& streamKey,
                        const std::string& rtcServerId,
                        const std::string& rtcChannelId);
    void onStreamServerUpdate(const std::string& streamKey,
                              const std::string& endpoint,
                              const std::string& token);

    void stop();

    StreamStatus status() const { return status_.load(std::memory_order_relaxed); }
    std::string activeStreamKey() const;
    std::string activeStreamLabel() const;

private:
    enum class Mode {
        None,
        Watching,
        Broadcasting
    };

    void tryStartIfReadyLocked();
    void stopThreads();
    void gatewayLoop();
    void mediaLoop();

    void handleStreamText(const std::string& rawJson);
    void handleStreamBinary(const std::vector<uint8_t>& bin);
    bool performUdpDiscovery(const std::string& serverIp,
                             uint16_t serverPort,
                             uint32_t ssrc,
                             std::string& outExternalIp,
                             uint16_t& outExternalPort);
    void sendDaveKeyPackage();
    void sendReadyForTransition(uint16_t transitionId);
    void sendMediaSinkWants();
    void notifyStatus(StreamStatus st);

    struct RtpVideoPacket {
        uint16_t seq = 0;
        std::vector<uint8_t> payload;
    };

    struct PendingVideoFrame {
        uint32_t rtpTs = 0;
        uint32_t ssrc = 0;
        uint8_t codecPt = 0;
        int64_t firstPktMs = 0;
        bool hasMarker = false;
        uint16_t markerSeq = 0;
        std::vector<RtpVideoPacket> packets;
    };

    void receiveAndProcessUdp(int64_t nowMs);
    void handleH264Rtp(const uint8_t* media, size_t mediaLen, uint32_t rtpTs, bool marker);
    void handleVp8Rtp(const uint8_t* media, size_t mediaLen, uint32_t rtpTs, bool marker);
    void assembleAndForwardPending(const PendingVideoFrame& pf, int64_t nowMs);
    bool decryptAndForwardVideoFrame(int codecType);
    void sendRtcpPli(uint32_t mediaSsrc);

    void publishEncodedH264(const uint8_t* annexBData, size_t len, uint64_t pts90k);
    bool sendAeadRtpPacket(const uint8_t* rtpHdr,
                           size_t hdrLen,
                           const uint8_t* payload,
                           size_t payloadLen);

    AppConfig config_;
    Ps4Audio& audio_;
    VideoFrameServer& videoServer_;
    StatusCallback statusCb_;
    std::function<void(const std::string&)> errorCb_;

    mutable std::mutex stateMutex_;
    Mode mode_ = Mode::None;
    std::string streamKey_;
    std::string streamLabel_;
    std::string selfUserId_;
    std::string voiceSessionId_;
    std::string streamerUserId_;
    std::string rtcServerId_;
    std::string rtcChannelId_;
    std::string endpoint_;
    std::string streamToken_;

    std::atomic<StreamStatus> status_{StreamStatus::Idle};
    std::atomic<bool> running_{false};
    std::atomic<bool> udpReady_{false};

    TlsWebSocket sws_;
    DaveSession dave_;
    Ps4VideoCapture capture_;
    LargeStackThread gwThread_;
    LargeStackThread mediaThread_;

    int udpSock_ = -1;
    uint32_t selfSsrc_ = 0;
    uint32_t videoSsrc_ = 0;
    uint32_t rtxSsrc_ = 0;
    uint32_t remoteVideoSsrc_ = 0;
    std::string serverIp_;
    uint16_t serverPort_ = 0;
    uint8_t secretKey_[32] {};
    std::atomic<uint32_t> aeadNonceCounter_{1};
    uint16_t videoRtpSeq_ = 1;
    std::mutex udpSendMutex_;

    int heartbeatIntervalMs_ = 13750;
    int64_t voiceSeq_ = -1;

    // Decodificación Opus RX y ensamblaje de frames comprimidos
    void* opusDec_ = nullptr;

    std::vector<PendingVideoFrame> pendingFrames_;
    std::vector<uint8_t> frameAssembly_;
    int assemblyCodec_ = 0;  // 101=H264, 103=VP8
    uint32_t assemblyTs_ = 0;
    bool assemblyHasTs_ = false;
    bool hasForwardedKeyframe_ = false;
    int64_t lastDecodedFrameMs_ = 0;
    int64_t lastPliSentMs_ = 0;
    uint64_t decodedVideoFrames_ = 0;
    uint64_t rxVideoDaveFailCount_ = 0;
    uint32_t rxVideoDiagCount_ = 0;
    uint32_t rxVideoDropCount_ = 0;
    uint32_t pliSentCount_ = 0;
    uint64_t sentVideoFrames_ = 0;
    uint32_t txVideoDaveFailCount_ = 0;
    int pendingDaveTransitionVer_ = -1;
};

}  // namespace pscordia
