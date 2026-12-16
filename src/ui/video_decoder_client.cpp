#include "pscordia/ui/video_decoder_client.hpp"
#include "pscordia/core/logger.hpp"

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if PSCORDIA_ENABLE_VIDEO
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}
#endif

namespace pscordia {

namespace {

constexpr uint32_t kCodecH264 = 101;
constexpr uint32_t kCodecVp8 = 103;
constexpr uint32_t kMaxVideoPacketBytes = 4u * 1024u * 1024u;

bool recvExact(int fd, uint8_t* dst, size_t len, const std::atomic<bool>& running) {
    size_t got = 0;
    while (got < len && running.load(std::memory_order_relaxed)) {
        const ssize_t n = recv(fd, dst + got, len - got, 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return got == len;
}

void copyPlaneTight(const uint8_t* src, int stride, uint32_t w, uint32_t h, std::vector<uint8_t>& dst) {
    dst.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (uint32_t row = 0; row < h; ++row) {
        std::memcpy(dst.data() + static_cast<size_t>(row) * w,
                    src + static_cast<size_t>(row) * static_cast<size_t>(stride),
                    w);
    }
}

}  // namespace

VideoDecoderClient::~VideoDecoderClient() {
    stopThread();
}

void VideoDecoderClient::setActive(bool active) {
    const bool prev = active_.exchange(active, std::memory_order_relaxed);
    if (active && !prev) {
        startThread();
    } else if (!active && prev) {
        stopThread();
    }
}

void VideoDecoderClient::startThread() {
    if (running_.exchange(true)) {
        return;
    }
    if (!worker_.start([this]() { runLoop(); }, 512u * 1024u)) {
        running_.store(false);
    }
}

void VideoDecoderClient::stopThread() {
    running_.store(false);
    if (worker_.joinable()) {
        worker_.join();
    }
    releaseDecoder();
    std::lock_guard<std::mutex> lock(frameMutex_);
    hasNewFrame_ = false;
}

bool VideoDecoderClient::takeLatestFrame(Yuv420Frame& out) {
    std::lock_guard<std::mutex> lock(frameMutex_);
    if (!hasNewFrame_) {
        return false;
    }
    out = std::move(latest_);
    hasNewFrame_ = false;
    return true;
}

void VideoDecoderClient::releaseDecoder() {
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
    decodedFrames_ = 0;
    rxPackets_ = 0;
}

void VideoDecoderClient::decodeAndStore(uint32_t codecId, const uint8_t* data, size_t len) {
#if PSCORDIA_ENABLE_VIDEO
    const int targetCodecId = (codecId == kCodecVp8) ? AV_CODEC_ID_VP8 : AV_CODEC_ID_H264;
    if (!ffCodecCtx_ || ffActiveCodecId_ != targetCodecId) {
        releaseDecoder();
        const AVCodec* codec = avcodec_find_decoder(static_cast<AVCodecID>(targetCodecId));
        if (!codec) {
            PSC_LOG_ERROR("UI-VID", "avcodec_find_decoder failed for codec=" + std::to_string(targetCodecId));
            return;
        }
        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        if (!ctx) {
            PSC_LOG_ERROR("UI-VID", "avcodec_alloc_context3 failed");
            return;
        }
        ctx->thread_count = 1;
        ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
        const int openRc = avcodec_open2(ctx, codec, nullptr);
        if (openRc < 0) {
            PSC_LOG_ERROR("UI-VID", "avcodec_open2 failed rc=" + std::to_string(openRc) +
                          " codec=" + (codec->name ? codec->name : "?"));
            avcodec_free_context(&ctx);
            return;
        }
        ffCodecCtx_ = ctx;
        ffActiveCodecId_ = targetCodecId;
        if (!ffPkt_) ffPkt_ = av_packet_alloc();
        if (!ffFrame_) ffFrame_ = av_frame_alloc();
        if (!ffYuvFrame_) ffYuvFrame_ = av_frame_alloc();
        PSC_LOG_INFO("UI-VID", std::string("Opened FFmpeg decoder: ") + (codec->name ? codec->name : "?"));
    }

    auto* ctx = static_cast<AVCodecContext*>(ffCodecCtx_);
    auto* pkt = static_cast<AVPacket*>(ffPkt_);
    auto* frame = static_cast<AVFrame*>(ffFrame_);
    auto* yuvFrame = static_cast<AVFrame*>(ffYuvFrame_);
    if (!ctx || !pkt || !frame) {
        return;
    }

    av_packet_unref(pkt);
    pkt->data = const_cast<uint8_t*>(data);
    pkt->size = static_cast<int>(len);
    const int sendRc = avcodec_send_packet(ctx, pkt);
    if (sendRc < 0) {
        if (rxPackets_ < 5) {
            PSC_LOG_WARN("UI-VID", "RX pkt #" + std::to_string(rxPackets_) +
                         " codec=" + std::to_string(codecId) +
                         " len=" + std::to_string(len) +
                         " sendRc=" + std::to_string(sendRc));
        }
        ++rxPackets_;
        return;
    }

    const int recvRc = avcodec_receive_frame(ctx, frame);
    if (rxPackets_ < 5) {
        PSC_LOG_INFO("UI-VID", "RX pkt #" + std::to_string(rxPackets_) +
                     " codec=" + std::to_string(codecId) +
                     " len=" + std::to_string(len) +
                     " sendRc=" + std::to_string(sendRc) +
                     " recvRc=" + std::to_string(recvRc));
    }
    ++rxPackets_;

    int curRc = recvRc;
    while (curRc == 0) {
        if (frame->width <= 0 || frame->height <= 0) {
            continue;
        }

        const uint8_t* srcY = nullptr;
        const uint8_t* srcU = nullptr;
        const uint8_t* srcV = nullptr;
        int strideY = 0;
        int strideU = 0;
        int strideV = 0;

        if (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P) {
            srcY = frame->data[0];
            srcU = frame->data[1];
            srcV = frame->data[2];
            strideY = frame->linesize[0];
            strideU = frame->linesize[1];
            strideV = frame->linesize[2];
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
                srcY = yuvFrame->data[0];
                srcU = yuvFrame->data[1];
                srcV = yuvFrame->data[2];
                strideY = yuvFrame->linesize[0];
                strideU = yuvFrame->linesize[1];
                strideV = yuvFrame->linesize[2];
            }
        }

        if (!srcY || !srcU || !srcV) {
            continue;
        }

        Yuv420Frame out;
        out.width = static_cast<uint32_t>(frame->width);
        out.height = static_cast<uint32_t>(frame->height);
        copyPlaneTight(srcY, strideY, out.width, out.height, out.y);
        copyPlaneTight(srcU, strideU, out.width / 2u, out.height / 2u, out.u);
        copyPlaneTight(srcV, strideV, out.width / 2u, out.height / 2u, out.v);

        {
            std::lock_guard<std::mutex> lock(frameMutex_);
            out.seq = latest_.seq + 1;
            latest_ = std::move(out);
            hasNewFrame_ = true;
        }

        ++decodedFrames_;
        if (decodedFrames_ == 1) {
            PSC_LOG_INFO("UI-VID", "Decoded first video frame " + std::to_string(frame->width) +
                         "x" + std::to_string(frame->height));
        } else if ((decodedFrames_ % 180) == 0) {
            PSC_LOG_INFO("UI-VID", "Decoded video frames=" + std::to_string(decodedFrames_) +
                         " (" + std::to_string(frame->width) + "x" + std::to_string(frame->height) + ")");
        }
        curRc = avcodec_receive_frame(ctx, frame);
    }
#else
    (void)codecId;
    (void)data;
    (void)len;
#endif
}

void VideoDecoderClient::runLoop() {
    while (running_.load(std::memory_order_relaxed)) {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            continue;
        }

        timeval tv { 2, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port_);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

        if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            close(fd);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        std::vector<uint8_t> pktBuf;
        while (running_.load(std::memory_order_relaxed)) {
            uint32_t hdr[3] {};
            if (!recvExact(fd, reinterpret_cast<uint8_t*>(hdr), sizeof(hdr), running_)) {
                break;
            }
            const uint32_t magic = hdr[0];
            const uint32_t codecId = hdr[1];
            const uint32_t len = hdr[2];
            if (magic != kVideoPacketMagic || (codecId != kCodecH264 && codecId != kCodecVp8) ||
                len == 0 || len > kMaxVideoPacketBytes) {
                break;
            }

#if PSCORDIA_ENABLE_VIDEO
            pktBuf.resize(len + AV_INPUT_BUFFER_PADDING_SIZE);
            if (!recvExact(fd, pktBuf.data(), len, running_)) {
                break;
            }
            std::memset(pktBuf.data() + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
#else
            pktBuf.resize(len);
            if (!recvExact(fd, pktBuf.data(), len, running_)) {
                break;
            }
#endif

            decodeAndStore(codecId, pktBuf.data(), len);
        }

        close(fd);
    }
}

}  // namespace pscordia
