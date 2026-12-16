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
#include <orbis/libkernel.h>
#endif

namespace pscordia {

namespace {

#ifdef __PS4__
struct DynamicAudioApi {
    using AudioOutInitFn = int32_t (*)(void);
    using AudioOutOpenFn = int32_t (*)(int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t);
    using AudioOutSetVolFn = int32_t (*)(int32_t, int32_t, int32_t*);
    using AudioOutOutputFn = int32_t (*)(int32_t, const void*);
    using AudioOutCloseFn = int32_t (*)(int32_t);

    using AudioInInitFn = int32_t (*)(void);
    using AudioInOpenFn = int32_t (*)(int32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using AudioInInputFn = int32_t (*)(int32_t, void*);
    using AudioInCloseFn = int32_t (*)(int32_t);

    AudioOutInitFn outInit = nullptr;
    AudioOutOpenFn outOpen = nullptr;
    AudioOutSetVolFn outSetVolume = nullptr;
    AudioOutOutputFn outOutput = nullptr;
    AudioOutCloseFn outClose = nullptr;

    AudioInInitFn inInit = nullptr;
    AudioInOpenFn inOpen = nullptr;
    AudioInInputFn inInput = nullptr;
    AudioInCloseFn inClose = nullptr;

    bool loadedOut = false;
    bool loadedIn = false;

    void ensureLoaded() {
        if (!loadedOut) {
            int32_t outMod = static_cast<int32_t>(
                sceKernelLoadStartModule("/system/common/lib/libSceAudioOut.sprx", 0, nullptr, 0, nullptr, nullptr));
            if (outMod < 0) {
                outMod = static_cast<int32_t>(
                    sceKernelLoadStartModule("libSceAudioOut.sprx", 0, nullptr, 0, nullptr, nullptr));
            }
            if (outMod >= 0) {
                auto resolveOut = [&](const char* sym) -> void* {
                    void* p = nullptr;
                    sceKernelDlsym(outMod, sym, &p);
                    return p;
                };
                outInit = reinterpret_cast<AudioOutInitFn>(resolveOut("sceAudioOutInit"));
                outOpen = reinterpret_cast<AudioOutOpenFn>(resolveOut("sceAudioOutOpen"));
                outSetVolume = reinterpret_cast<AudioOutSetVolFn>(resolveOut("sceAudioOutSetVolume"));
                outOutput = reinterpret_cast<AudioOutOutputFn>(resolveOut("sceAudioOutOutput"));
                outClose = reinterpret_cast<AudioOutCloseFn>(resolveOut("sceAudioOutClose"));
                loadedOut = (outInit && outOpen && outSetVolume && outOutput && outClose);
                PSC_LOG_INFO("AUD", std::string("libSceAudioOut.sprx mod=") + std::to_string(outMod) +
                             " resolved=" + (loadedOut ? "1" : "0"));
            } else {
                char buf[80];
                std::snprintf(buf, sizeof(buf), "libSceAudioOut.sprx load failed: 0x%08X", static_cast<unsigned>(outMod));
                PSC_LOG_WARN("AUD", buf);
            }
        }

        if (!loadedIn) {
            int32_t inMod = static_cast<int32_t>(
                sceKernelLoadStartModule("/system/common/lib/libSceAudioIn.sprx", 0, nullptr, 0, nullptr, nullptr));
            if (inMod < 0) {
                inMod = static_cast<int32_t>(
                    sceKernelLoadStartModule("libSceAudioIn.sprx", 0, nullptr, 0, nullptr, nullptr));
            }
            if (inMod >= 0) {
                auto resolveIn = [&](const char* sym) -> void* {
                    void* p = nullptr;
                    sceKernelDlsym(inMod, sym, &p);
                    return p;
                };
                inInit = reinterpret_cast<AudioInInitFn>(resolveIn("sceAudioInInit"));
                inOpen = reinterpret_cast<AudioInOpenFn>(resolveIn("sceAudioInOpen"));
                inInput = reinterpret_cast<AudioInInputFn>(resolveIn("sceAudioInInput"));
                inClose = reinterpret_cast<AudioInCloseFn>(resolveIn("sceAudioInClose"));
                loadedIn = (inInit && inOpen && inInput && inClose);
                PSC_LOG_INFO("AUD", std::string("libSceAudioIn.sprx mod=") + std::to_string(inMod) +
                             " resolved=" + (loadedIn ? "1" : "0"));
            } else {
                char buf[80];
                std::snprintf(buf, sizeof(buf), "libSceAudioIn.sprx load failed: 0x%08X", static_cast<unsigned>(inMod));
                PSC_LOG_WARN("AUD", buf);
            }
        }
    }
};

DynamicAudioApi gAudioApi;
#endif

}  // namespace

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
    gAudioApi.ensureLoaded();

    if (gAudioApi.loadedOut) {
        const int32_t outInitRc = gAudioApi.outInit();
        {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "sceAudioOutInit rc=0x%08X", static_cast<unsigned>(outInitRc));
            PSC_LOG_INFO("AUD", buf);
        }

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

            const int32_t h = gAudioApi.outOpen(
                userId_,
                portType,
                0,
                kHwGrainSamples,
                kSampleRate,
                ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
            if (h >= 0) {
                outHandle_ = h;
                int32_t vols[8] = { 32768, 32768, 32768, 32768, 32768, 32768, 32768, 32768 };
                gAudioApi.outSetVolume(outHandle_, 0x3, vols);
                spkOpen_.store(true);
                char buf[96];
                std::snprintf(buf, sizeof(buf), "libSceAudioOut opened (user=0x%X port_type=%d, 48kHz stereo)",
                              static_cast<unsigned>(userId_), portType);
                PSC_LOG_INFO("AUD", buf);
                break;
            } else {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "sceAudioOutOpen(user=0x%X port=%d) failed: 0x%08X",
                              static_cast<unsigned>(userId_), portType, static_cast<unsigned>(h));
                PSC_LOG_WARN("AUD", buf);
            }
        }

        if (outHandle_ < 0) {
            constexpr int32_t kSystemUserId = 0xFF;
            for (int32_t sysPort : { static_cast<int32_t>(AudioOutPortPreference::Bgm),
                                     static_cast<int32_t>(AudioOutPortPreference::Voice) }) {
                const int32_t h = gAudioApi.outOpen(
                    kSystemUserId,
                    sysPort,
                    0,
                    kHwGrainSamples,
                    kSampleRate,
                    ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
                if (h >= 0) {
                    outHandle_ = h;
                    int32_t vols[8] = { 32768, 32768, 32768, 32768, 32768, 32768, 32768, 32768 };
                    gAudioApi.outSetVolume(outHandle_, 0x3, vols);
                    spkOpen_.store(true);
                    char buf[96];
                    std::snprintf(buf, sizeof(buf), "libSceAudioOut opened (user=0xFF port_type=%d)", sysPort);
                    PSC_LOG_INFO("AUD", buf);
                    break;
                } else {
                    char buf[96];
                    std::snprintf(buf, sizeof(buf), "sceAudioOutOpen(user=0xFF port=%d) failed: 0x%08X",
                                  sysPort, static_cast<unsigned>(h));
                    PSC_LOG_WARN("AUD", buf);
                }
            }
        }

        if (outHandle_ < 0) {
            PSC_LOG_WARN("AUD", "All sceAudioOutOpen attempts failed");
        }
    }

    if (gAudioApi.loadedIn) {
        const int32_t inInitRc = gAudioApi.inInit();
        {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "sceAudioInInit rc=0x%08X", static_cast<unsigned>(inInitRc));
            PSC_LOG_INFO("AUD", buf);
        }
        inSampleRate_ = 16000;
        inHandle_ = gAudioApi.inOpen(userId_, PS4_AUDIO_IN_PORT_TYPE_VOICE, 0, kHwGrainSamples, 16000, 0);
        if (inHandle_ < 0) {
            inSampleRate_ = kSampleRate;
            inHandle_ = gAudioApi.inOpen(userId_, 1u /* GENERAL */, 0, kHwGrainSamples, kSampleRate, 0);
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
    if (inHandle_ >= 0 && gAudioApi.inClose) {
        gAudioApi.inClose(inHandle_);
        inHandle_ = -1;
    }
    if (outHandle_ >= 0 && gAudioApi.outClose) {
        gAudioApi.outClose(outHandle_);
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
        if (inHandle_ >= 0 && gAudioApi.inInput) {
            const int32_t rc = gAudioApi.inInput(inHandle_, grain);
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
        if (outHandle_ >= 0 && gAudioApi.outOutput) {
            gAudioApi.outOutput(outHandle_, grainStereo);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif
    }
}

}  // namespace pscordia
