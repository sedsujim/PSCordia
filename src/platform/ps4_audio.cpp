#include "pscordia/platform/ps4_audio.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/platform/orbis_audio_in_abi.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#ifdef __PS4__
#include <orbis/AudioOut.h>
#endif

namespace pscordia {

Ps4Audio::Ps4Audio()
    : micRing_(std::make_unique<SpscRingBuffer<int16_t, 16384>>()),
      playbackRing_(std::make_unique<SpscRingBuffer<int16_t, 32768>>()),
      streamPlaybackRing_(std::make_unique<SpscRingBuffer<int16_t, 32768>>()) {}

Ps4Audio::~Ps4Audio() {
    shutdown();
}

bool Ps4Audio::init(int32_t userId, const AudioConfig& cfg) {
    if (running_.load()) {
        return true;
    }

    userId_ = userId;
    inputGain_ = cfg.inputGain;
    outputVolume_ = cfg.outputVolume;
    muted_.store(cfg.startMuted, std::memory_order_relaxed);
    prevMicSample_ = 0;
    lastOutL_ = 0;
    lastOutR_ = 0;
    micRing_->clear();
    playbackRing_->clear();
    streamPlaybackRing_->clear();

#ifdef __PS4__
    sceAudioOutInit();

    std::array<int32_t, 3> order {
        static_cast<int32_t>(cfg.outputPort),
        static_cast<int32_t>(AudioOutPortPreference::Bgm),
        static_cast<int32_t>(AudioOutPortPreference::Main)
    };

    for (size_t i = 0; i < order.size(); ++i) {
        const int32_t portType = order[i];
        bool duplicate = false;
        for (size_t j = 0; j < i; ++j) {
            if (order[j] == portType) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }

        outHandle_ = sceAudioOutOpen(
            userId_,
            static_cast<OrbisAudioOutPort>(portType),
            0,
            kHwGrainSamples,
            kSampleRate,
            ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
        if (outHandle_ >= 0) {
            int32_t vols[8] = { 32768, 32768, 32768, 32768, 32768, 32768, 32768, 32768 };
            sceAudioOutSetVolume(outHandle_, 0x3, vols);
            spkOpen_.store(true);
            char buf[96];
            std::snprintf(buf, sizeof(buf), "libSceAudioOut opened (port_type=%d, 48kHz stereo)", portType);
            PSC_LOG_INFO("AUD", buf);
            break;
        }
    }

    if (outHandle_ < 0) {
        PSC_LOG_WARN("AUD", "All sceAudioOutOpen attempts failed");
    }

    sceAudioInInit();
    inSampleRate_ = 16000;
    inHandle_ = sceAudioInOpen(userId_, PS4_AUDIO_IN_PORT_TYPE_VOICE, 0, kHwGrainSamples, 16000, 0);
    if (inHandle_ < 0) {
        inSampleRate_ = kSampleRate;
        inHandle_ = sceAudioInOpen(userId_, 1u /* GENERAL */, 0, kHwGrainSamples, kSampleRate, 0);
    }
    if (inHandle_ >= 0) {
        micOpen_.store(true);
        char buf[96];
        std::snprintf(buf, sizeof(buf), "libSceAudioIn opened (%uHz mono, handle=%d)",
                      static_cast<unsigned>(inSampleRate_), inHandle_);
        PSC_LOG_INFO("AUD", buf);
    } else {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sceAudioInOpen failed: 0x%08X", static_cast<unsigned>(inHandle_));
        PSC_LOG_WARN("AUD", buf);
    }
#endif

    running_.store(true);
    captureThread_.start([this]() { captureLoop(); }, 256u * 1024u);
    playbackThread_.start([this]() { playbackLoop(); }, 256u * 1024u);
    return true;
}

void Ps4Audio::shutdown() {
    if (!running_.exchange(false)) {
        return;
    }

    if (captureThread_.joinable()) {
        captureThread_.join();
    }
    if (playbackThread_.joinable()) {
        playbackThread_.join();
    }

#ifdef __PS4__
    if (inHandle_ >= 0) {
        sceAudioInClose(inHandle_);
        inHandle_ = -1;
    }
    if (outHandle_ >= 0) {
        sceAudioOutClose(outHandle_);
        outHandle_ = -1;
    }
#endif
    micOpen_.store(false);
    spkOpen_.store(false);
}

bool Ps4Audio::readMicFrame48kMono(int16_t* dst960) {
    if (!dst960) {
        return false;
    }
    constexpr size_t kMaxMicBacklog = static_cast<size_t>(kOpusFrameSamples) * 3u;
    const size_t avail = micRing_->availableRead();
    if (avail > kMaxMicBacklog) {
        micRing_->discard(avail - static_cast<size_t>(kOpusFrameSamples));
    }
    if (micRing_->availableRead() < static_cast<size_t>(kOpusFrameSamples)) {
        return false;
    }
    micRing_->pop(dst960, kOpusFrameSamples);
    return true;
}

bool Ps4Audio::writePlaybackFrame48kStereo(const int16_t* src960Stereo) {
    if (!src960Stereo) {
        return false;
    }
    constexpr size_t stereoSamples = static_cast<size_t>(kOpusFrameSamples) * 2;
    return playbackRing_->push(src960Stereo, stereoSamples) == stereoSamples;
}

bool Ps4Audio::writeStreamPlaybackFrame48kStereo(const int16_t* src960Stereo) {
    if (!src960Stereo) {
        return false;
    }
    constexpr size_t stereoSamples = static_cast<size_t>(kOpusFrameSamples) * 2;
    return streamPlaybackRing_->push(src960Stereo, stereoSamples) == stereoSamples;
}

void Ps4Audio::setMuted(bool muted) {
    muted_.store(muted, std::memory_order_relaxed);
    if (muted) {
        micRms_.store(0.0f, std::memory_order_relaxed);
    }
}

void Ps4Audio::captureLoop() {
    int16_t grain[kHwGrainSamples] {};

    while (running_.load(std::memory_order_relaxed)) {
#ifdef __PS4__
        if (inHandle_ >= 0) {
            const int32_t rc = sceAudioInInput(inHandle_, grain);
            if (rc < 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
        } else {
            std::memset(grain, 0, sizeof(grain));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#else
        std::memset(grain, 0, sizeof(grain));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif

        if (muted_.load(std::memory_order_relaxed)) {
            std::memset(grain, 0, sizeof(grain));
            micRms_.store(0.0f, std::memory_order_relaxed);
        } else {
            double sumSq = 0.0;
            for (int i = 0; i < kHwGrainSamples; ++i) {
                float s = static_cast<float>(grain[i]) * inputGain_;
                s = std::max(-32768.0f, std::min(32767.0f, s));
                grain[i] = static_cast<int16_t>(s);
                const float norm = s / 32768.0f;
                sumSq += static_cast<double>(norm) * static_cast<double>(norm);
            }
            const float rms = static_cast<float>(std::sqrt(sumSq / kHwGrainSamples));
            micRms_.store(rms, std::memory_order_relaxed);
        }

        if (inSampleRate_ == 16000) {
            int16_t up48k[kHwGrainSamples * 3];
            int32_t prev = prevMicSample_;
            for (int i = 0; i < kHwGrainSamples; ++i) {
                const int32_t cur = grain[i];
                up48k[i * 3 + 0] = static_cast<int16_t>((prev * 2 + cur) / 3);
                up48k[i * 3 + 1] = static_cast<int16_t>((prev + cur * 2) / 3);
                up48k[i * 3 + 2] = static_cast<int16_t>(cur);
                prev = cur;
            }
            prevMicSample_ = grain[kHwGrainSamples - 1];
            micRing_->push(up48k, static_cast<size_t>(kHwGrainSamples) * 3u);
        } else {
            micRing_->push(grain, kHwGrainSamples);
        }
    }
}

void Ps4Audio::playbackLoop() {
    int16_t grainStereo[kHwGrainSamples * 2] {};
    int16_t streamStereo[kHwGrainSamples * 2] {};

    while (running_.load(std::memory_order_relaxed)) {
        constexpr size_t stereoCount = static_cast<size_t>(kHwGrainSamples) * 2;
        constexpr size_t kMaxPlayBacklog = static_cast<size_t>(kOpusFrameSamples) * 2u * 7u;
        constexpr size_t kTargetPlayBacklog = static_cast<size_t>(kOpusFrameSamples) * 2u * 3u;
        const size_t avail = playbackRing_->availableRead();
        if (avail > kMaxPlayBacklog) {
            playbackRing_->discard(avail - kTargetPlayBacklog);
        }

        const size_t streamAvail = streamPlaybackRing_->availableRead();
        if (streamAvail > kMaxPlayBacklog) {
            streamPlaybackRing_->discard(streamAvail - kTargetPlayBacklog);
        }

        bool hasVoice = false;
        if (playbackRing_->availableRead() >= stereoCount) {
            playbackRing_->pop(grainStereo, stereoCount);
            if (outputVolume_ != 1.0f) {
                for (size_t i = 0; i < stereoCount; ++i) {
                    float s = static_cast<float>(grainStereo[i]) * outputVolume_;
                    grainStereo[i] = static_cast<int16_t>(std::max(-32768.0f, std::min(32767.0f, s)));
                }
            }
            hasVoice = true;
        } else {
            std::memset(grainStereo, 0, sizeof(grainStereo));
        }

        bool hasStream = false;
        if (streamPlaybackRing_->availableRead() >= stereoCount) {
            streamPlaybackRing_->pop(streamStereo, stereoCount);
            for (size_t i = 0; i < stereoCount; ++i) {
                float ss = static_cast<float>(streamStereo[i]);
                if (outputVolume_ != 1.0f) {
                    ss *= outputVolume_;
                }
                const int32_t mixed = static_cast<int32_t>(grainStereo[i]) + static_cast<int32_t>(ss);
                grainStereo[i] = static_cast<int16_t>(std::max<int32_t>(-32768, std::min<int32_t>(32767, mixed)));
            }
            hasStream = true;
        }

        if (hasVoice || hasStream) {
            lastOutL_ = grainStereo[stereoCount - 2];
            lastOutR_ = grainStereo[stereoCount - 1];
        } else {
            if (lastOutL_ != 0 || lastOutR_ != 0) {
                constexpr int kRampFrames = 32;
                const int rampFrames = std::min(kRampFrames, kHwGrainSamples);
                for (int i = 0; i < rampFrames; ++i) {
                    const float gain = static_cast<float>(rampFrames - 1 - i) / static_cast<float>(rampFrames);
                    grainStereo[i * 2 + 0] = static_cast<int16_t>(static_cast<float>(lastOutL_) * gain);
                    grainStereo[i * 2 + 1] = static_cast<int16_t>(static_cast<float>(lastOutR_) * gain);
                }
                if (rampFrames < kHwGrainSamples) {
                    std::memset(grainStereo + rampFrames * 2, 0,
                                static_cast<size_t>(kHwGrainSamples - rampFrames) * 2u * sizeof(int16_t));
                }
                lastOutL_ = 0;
                lastOutR_ = 0;
            } else {
                std::memset(grainStereo, 0, sizeof(grainStereo));
            }
        }

#ifdef __PS4__
        if (outHandle_ >= 0) {
            sceAudioOutOutput(outHandle_, grainStereo);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif
    }
}

}  // namespace pscordia
