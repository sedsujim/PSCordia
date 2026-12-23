#pragma once

#include "pscordia/core/thread_util.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace pscordia {

using H264FrameCallback = std::function<void(const uint8_t* annexBData, size_t len, bool isKeyframe, uint64_t pts90k)>;
using CaptureErrorCallback = std::function<void(const std::string&)>;

/**
 * Captura hardware H.264 de pantalla/juego en PS4 (720p):
 * 1) Intenta módulo nativo /system/common/lib/libSceAvcap.sprx (VCE hardware).
 * 2) Si Avcap requiere contexto privilegiado externo, hace fallback a MPEG-TS en 127.0.0.1:5900
 *    (compatible con payloads ps4-stream-720p).
 */
class Ps4VideoCapture {
public:
    Ps4VideoCapture() = default;
    ~Ps4VideoCapture();

    Ps4VideoCapture(const Ps4VideoCapture&) = delete;
    Ps4VideoCapture& operator=(const Ps4VideoCapture&) = delete;

    bool start(int width, int height, int fps, int bitrateKbps, H264FrameCallback cb, CaptureErrorCallback onError = nullptr);
    void stop();
    void requestKeyframe();

    bool isRunning() const { return running_.load(std::memory_order_relaxed); }
    std::string backendName() const;

private:
    void captureLoop();
    bool runAvcapBackend();
    bool runMpegTsFallback();

    int width_ = 1280;
    int height_ = 720;
    int fps_ = 30;
    int bitrateKbps_ = 3500;
    H264FrameCallback callback_;
    CaptureErrorCallback errorCb_;

    std::atomic<bool> running_{false};
    std::atomic<bool> keyframeRequested_{true};
    std::string backendName_;
    std::string lastAvcapError_;
    LargeStackThread worker_;
};

}  // namespace pscordia
