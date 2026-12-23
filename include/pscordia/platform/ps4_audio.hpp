#pragma once

#include "pscordia/core/config.hpp"
#include "pscordia/core/spsc_ring_buffer.hpp"
#include "pscordia/core/thread_util.hpp"

#include <atomic>
#include <cstdint>
#include <memory>

namespace pscordia {

/**
 * Puente nativo de audio PS4 (48 kHz) ejecutado dentro del daemon persistente pscordiad.
 * Abre libSceAudioOut preferentemente en puerto VOICE/BGM para mezclarse con juegos en primer plano.
 */
class Ps4Audio {
public:
    static constexpr int kSampleRate = 48000;
    static constexpr int kOpusFrameSamples = 960;   // 20 ms @ 48 kHz
    static constexpr int kHwGrainSamples = 256;     // Múltiplo requerido por libSceAudioOut/In

    Ps4Audio();
    ~Ps4Audio();

    Ps4Audio(const Ps4Audio&) = delete;
    Ps4Audio& operator=(const Ps4Audio&) = delete;

    bool init(int32_t userId, const AudioConfig& cfg);
    void shutdown();

    bool readMicFrame48kMono(int16_t* dst960);
    bool writePlaybackFrame48kStereo(const int16_t* src960Stereo);
    bool writeStreamPlaybackFrame48kStereo(const int16_t* src960Stereo);

    void setMuted(bool muted);
    bool isMuted() const { return muted_.load(std::memory_order_relaxed); }
    float currentMicRms() const { return micRms_.load(std::memory_order_relaxed); }
    bool isMicOpen() const { return micOpen_.load(std::memory_order_relaxed); }
    bool isSpeakerOpen() const { return spkOpen_.load(std::memory_order_relaxed); }
    int32_t userId() const { return userId_; }

private:
    void captureLoop();
    void playbackLoop();

    std::atomic<bool> running_{false};
    std::atomic<bool> muted_{false};
    std::atomic<bool> micOpen_{false};
    std::atomic<bool> spkOpen_{false};
    std::atomic<float> micRms_{0.0f};

    int32_t userId_ = 0;
    int32_t inHandle_ = -1;
    int32_t outHandle_ = -1;
    uint32_t inSampleRate_ = 16000;
    int16_t prevMicSample_ = 0;
    int16_t lastOutL_ = 0;
    int16_t lastOutR_ = 0;
    float inputGain_ = 1.0f;
    float outputVolume_ = 1.0f;

    LargeStackThread captureThread_;
    LargeStackThread playbackThread_;

    // Reservados en heap para no saturar el stack en musl
    std::unique_ptr<SpscRingBuffer<int16_t, 16384>> micRing_;
    std::unique_ptr<SpscRingBuffer<int16_t, 32768>> playbackRing_;
    std::unique_ptr<SpscRingBuffer<int16_t, 32768>> streamPlaybackRing_;
};

}  // namespace pscordia
