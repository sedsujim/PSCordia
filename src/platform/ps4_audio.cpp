#include "pscordia/platform/ps4_audio.hpp"
#include "pscordia/core/logger.hpp"
#include "pscordia/platform/orbis_audio_in_abi.h"
#include "pscordia/platform/orbis_audio_out_abi.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <thread>
#include <vector>

#ifdef __PS4__
#include <orbis/libkernel.h>
#endif

namespace pscordia {

namespace {

#ifndef PS4_AUDIO_OUT_PARAM_FORMAT_S16_STEREO
#define PS4_AUDIO_OUT_PARAM_FORMAT_S16_STEREO 1u
#endif
#ifndef PS4_AUDIO_IN_PORT_TYPE_VOICE
#define PS4_AUDIO_IN_PORT_TYPE_VOICE 0u
#endif

constexpr int32_t kSystemUserId = 0xFF;
constexpr uint32_t kMixToMainAttr = 0x00020000u;
constexpr uint32_t kPortFullErr = 0x80260005u;

uint64_t nowAudioUs() {
#ifdef __PS4__
    struct timespec ts {};
    if (clock_gettime(4 /* FreeBSD/Orbis CLOCK_MONOTONIC */, &ts) == 0) {
        return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
               static_cast<uint64_t>(ts.tv_nsec / 1000L);
    }
#endif
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

#ifndef __PS4__
std::atomic<const Ps4Audio::HostAudioMockOps*> gHostMockOps{nullptr};
#endif

#ifdef __PS4__
struct DynamicAudioApi {
    using AudioOutInitFn = int32_t (*)(void);
    using AudioOutOpenFn = int32_t (*)(int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t);
    using AudioOutSetVolFn = int32_t (*)(int32_t, int32_t, int32_t*);
    using AudioOutOutputFn = int32_t (*)(int32_t, const void*);
    using AudioOutCloseFn = int32_t (*)(int32_t);
    using AudioOutGetPortStateFn = int32_t (*)(int32_t, void*);

    using AudioInInitFn = int32_t (*)(void);
    using AudioInOpenFn = int32_t (*)(int32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using AudioInInputFn = int32_t (*)(int32_t, void*);
    using AudioInCloseFn = int32_t (*)(int32_t);

    AudioOutInitFn outInit = nullptr;
    AudioOutOpenFn outOpen = nullptr;
    AudioOutSetVolFn outSetVolume = nullptr;
    AudioOutOutputFn outOutput = nullptr;
    AudioOutCloseFn outClose = nullptr;
    AudioOutGetPortStateFn outGetPortState = nullptr;

    AudioInInitFn inInit = nullptr;
    AudioInOpenFn inOpen = nullptr;
    AudioInInputFn inInput = nullptr;
    AudioInCloseFn inClose = nullptr;

    bool loadedOut = false;
    bool loadedIn = false;

#if defined(PSCORDIA_STATIC_ORBIS_AUDIO) && (PSCORDIA_STATIC_ORBIS_AUDIO == 1)
    static int32_t staticOutInit() { return sceAudioOutInit(); }
    static int32_t staticOutOpen(int32_t userId, int32_t portType, int32_t index, uint32_t len, uint32_t freq, uint32_t param) {
        return sceAudioOutOpen(userId, portType, index, len, freq, param);
    }
    static int32_t staticOutSetVolume(int32_t handle, int32_t flag, int32_t* vol) {
        return sceAudioOutSetVolume(handle, flag, vol);
    }
    static int32_t staticOutOutput(int32_t handle, const void* ptr) {
        return sceAudioOutOutput(handle, ptr);
    }
    static int32_t staticOutClose(int32_t handle) {
        return sceAudioOutClose(handle);
    }
    static int32_t staticInInit() { return sceAudioInInit(); }
    static int32_t staticInOpen(int32_t userId, uint32_t type, uint32_t index, uint32_t len, uint32_t freq, uint32_t param) {
        return sceAudioInOpen(userId, type, index, len, freq, param);
    }
    static int32_t staticInInput(int32_t handle, void* ptr) {
        return sceAudioInInput(handle, ptr);
    }
    static int32_t staticInClose(int32_t handle) {
        return sceAudioInClose(handle);
    }

    void ensureLoaded(bool needMic) {
        if (!loadedOut) {
            outInit = &staticOutInit;
            outOpen = &staticOutOpen;
            outSetVolume = &staticOutSetVolume;
            outOutput = &staticOutOutput;
            outClose = &staticOutClose;
            // Intentionally leave outGetPortState null: sceAudioOutGetPortState crashes (CE-34878-0) on FW 9.00/10.x (see 0d5a7ec).
            outGetPortState = nullptr;
            loadedOut = true;
            PSC_LOG_INFO("AUD", "Using statically linked libSceAudioOut imports");
        }
        if (needMic && !loadedIn) {
            inInit = &staticInInit;
            inOpen = &staticInOpen;
            inInput = &staticInInput;
            inClose = &staticInClose;
            loadedIn = true;
            PSC_LOG_INFO("AUD", "Using statically linked libSceAudioIn imports");
        }
    }
#else
    void ensureLoaded(bool needMic) {
        const char* sb = sceKernelGetFsSandboxRandomWord();

        if (!loadedOut) {
            std::vector<std::string> outPaths;
            if (sb && sb[0] != '\0') {
                outPaths.push_back(std::string("/") + sb + "/common/lib/libSceAudioOut.sprx");
            }
            outPaths.push_back("/system/common/lib/libSceAudioOut.sprx");
            outPaths.push_back("libSceAudioOut.sprx");

            int32_t outMod = -1;
            for (const auto& p : outPaths) {
                const int32_t rc = static_cast<int32_t>(
                    sceKernelLoadStartModule(p.c_str(), 0, nullptr, 0, nullptr, nullptr));
                if (rc >= 0) {
                    outMod = rc;
                    break;
                }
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
                // Intentionally leave outGetPortState null: sceAudioOutGetPortState crashes (CE-34878-0) on FW 9.00/10.x (see 0d5a7ec).
                outGetPortState = nullptr;
                loadedOut = (outInit && outOpen && outSetVolume && outOutput && outClose);
                PSC_LOG_INFO("AUD", std::string("libSceAudioOut.sprx mod=") + std::to_string(outMod) +
                             " resolved=" + (loadedOut ? "1" : "0"));
            } else {
                PSC_LOG_WARN("AUD", "libSceAudioOut.sprx load failed");
            }
        }

        if (needMic && !loadedIn) {
            std::vector<std::string> inPaths;
            if (sb && sb[0] != '\0') {
                inPaths.push_back(std::string("/") + sb + "/common/lib/libSceAudioIn.sprx");
            }
            inPaths.push_back("/system/common/lib/libSceAudioIn.sprx");
            inPaths.push_back("libSceAudioIn.sprx");

            int32_t inMod = -1;
            for (const auto& p : inPaths) {
                const int32_t rc = static_cast<int32_t>(
                    sceKernelLoadStartModule(p.c_str(), 0, nullptr, 0, nullptr, nullptr));
                if (rc >= 0) {
                    inMod = rc;
                    break;
                }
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
                PSC_LOG_WARN("AUD", "libSceAudioIn.sprx load failed");
            }
        }
    }
#endif
};

DynamicAudioApi gAudioApi;
#endif

}  // namespace

#ifndef __PS4__
void Ps4Audio::setHostAudioMockOps(const HostAudioMockOps* ops) {
    gHostMockOps.store(ops, std::memory_order_release);
}
#endif

Ps4Audio::Ps4Audio()
    : micRing_(std::make_unique<SpscRingBuffer<int16_t, 16384>>()),
      playbackRing_(std::make_unique<SpscRingBuffer<int16_t, 32768>>()),
      streamPlaybackRing_(std::make_unique<SpscRingBuffer<int16_t, 32768>>()) {}

Ps4Audio::~Ps4Audio() {
    shutdown();
}

bool Ps4Audio::hasHwAudio() const {
#ifdef __PS4__
    return true;
#else
    return activeMockOps_ != nullptr;
#endif
}

bool Ps4Audio::hasHwOutOpen() const {
#ifdef __PS4__
    return gAudioApi.outOpen != nullptr;
#else
    return activeMockOps_ && activeMockOps_->outOpen != nullptr;
#endif
}

bool Ps4Audio::hasHwOutClose() const {
#ifdef __PS4__
    return gAudioApi.outClose != nullptr;
#else
    return activeMockOps_ && activeMockOps_->outClose != nullptr;
#endif
}

bool Ps4Audio::hasHwOutOutput() const {
#ifdef __PS4__
    return gAudioApi.outOutput != nullptr;
#else
    return activeMockOps_ && activeMockOps_->outOutput != nullptr;
#endif
}

bool Ps4Audio::hasHwOutGetPortState() const {
#ifdef __PS4__
    return gAudioApi.outGetPortState != nullptr;
#else
    return activeMockOps_ && activeMockOps_->outGetPortState != nullptr;
#endif
}

bool Ps4Audio::hasHwInInput() const {
#ifdef __PS4__
    return gAudioApi.inInput != nullptr;
#else
    return activeMockOps_ && activeMockOps_->inInput != nullptr;
#endif
}

int32_t Ps4Audio::hwOutOpen(int32_t userId, int32_t portType, int32_t index, uint32_t len, uint32_t freq, uint32_t param) {
#ifdef __PS4__
    return gAudioApi.outOpen ? gAudioApi.outOpen(userId, portType, index, len, freq, param) : -1;
#else
    return (activeMockOps_ && activeMockOps_->outOpen)
        ? activeMockOps_->outOpen(userId, portType, index, len, freq, param) : -1;
#endif
}

int32_t Ps4Audio::hwOutSetVolume(int32_t handle, int32_t flag, int32_t* vols) {
#ifdef __PS4__
    return gAudioApi.outSetVolume ? gAudioApi.outSetVolume(handle, flag, vols) : 0;
#else
    return (activeMockOps_ && activeMockOps_->outSetVolume)
        ? activeMockOps_->outSetVolume(handle, flag, vols) : 0;
#endif
}

int32_t Ps4Audio::hwOutGetPortState(int32_t handle, void* state) {
#ifdef __PS4__
    return gAudioApi.outGetPortState ? gAudioApi.outGetPortState(handle, state) : -1;
#else
    return (activeMockOps_ && activeMockOps_->outGetPortState)
        ? activeMockOps_->outGetPortState(handle, state) : -1;
#endif
}

int32_t Ps4Audio::hwOutOutput(int32_t handle, const void* ptr) {
#ifdef __PS4__
    return gAudioApi.outOutput ? gAudioApi.outOutput(handle, ptr) : -1;
#else
    return (activeMockOps_ && activeMockOps_->outOutput)
        ? activeMockOps_->outOutput(handle, ptr) : -1;
#endif
}

int32_t Ps4Audio::hwOutClose(int32_t handle) {
#ifdef __PS4__
    return gAudioApi.outClose ? gAudioApi.outClose(handle) : 0;
#else
    return (activeMockOps_ && activeMockOps_->outClose)
        ? activeMockOps_->outClose(handle) : 0;
#endif
}

int32_t Ps4Audio::hwInInput(int32_t handle, void* ptr) {
#ifdef __PS4__
    return gAudioApi.inInput ? gAudioApi.inInput(handle, ptr) : -1;
#else
    return (activeMockOps_ && activeMockOps_->inInput)
        ? activeMockOps_->inInput(handle, ptr) : -1;
#endif
}

int32_t Ps4Audio::hwInClose(int32_t handle) {
#ifdef __PS4__
    return gAudioApi.inClose ? gAudioApi.inClose(handle) : 0;
#else
    return (activeMockOps_ && activeMockOps_->inClose)
        ? activeMockOps_->inClose(handle) : 0;
#endif
}

bool Ps4Audio::tryOpenSingleCandidate(int32_t targetUserId,
                                      int32_t portType,
                                      bool allowUnrouted,
                                      bool& outSawPortFull) {
    outSawPortFull = false;
    if (!hasHwOutOpen()) {
        return false;
    }
    // Hard role invariant (AUD-1): foreground UI / embedded mode NEVER opens singleton BGM (1).
    if (!isBackgroundDaemon_ && portType == static_cast<int32_t>(AudioOutPortPreference::Bgm)) {
        return false;
    }

    const std::array<uint32_t, 2> grainLengths =
        (portType == static_cast<int32_t>(AudioOutPortPreference::Voice))
            ? std::array<uint32_t, 2>{ 512u, 256u }
            : std::array<uint32_t, 2>{ 256u, 512u };

    int32_t h = -1;
    uint32_t chosenParam = PS4_AUDIO_OUT_PARAM_FORMAT_S16_STEREO;
    uint32_t chosenGrain = kHwGrainSamples;

    for (uint32_t grainLen : grainLengths) {
        int32_t rc = -1;
        if (portType == static_cast<int32_t>(AudioOutPortPreference::Personal)) {
            chosenParam = PS4_AUDIO_OUT_PARAM_FORMAT_S16_STEREO | kMixToMainAttr;
            rc = hwOutOpen(targetUserId, portType, 0, grainLen, kSampleRate, chosenParam);
            if (rc < 0) {
                outSawPortFull |= (static_cast<uint32_t>(rc) == kPortFullErr);
                chosenParam = PS4_AUDIO_OUT_PARAM_FORMAT_S16_STEREO;
                rc = hwOutOpen(targetUserId, portType, 0, grainLen, kSampleRate, chosenParam);
            }
        } else {
            chosenParam = PS4_AUDIO_OUT_PARAM_FORMAT_S16_STEREO;
            rc = hwOutOpen(targetUserId, portType, 0, grainLen, kSampleRate, chosenParam);
        }
        if (rc >= 0) {
            h = rc;
            chosenGrain = grainLen;
            break;
        }
        outSawPortFull |= (static_cast<uint32_t>(rc) == kPortFullErr);
        char ebuf[128];
        std::snprintf(ebuf, sizeof(ebuf),
                      "sceAudioOutOpen(u=0x%X port=%d g=%u) failed: 0x%08X",
                      static_cast<unsigned>(targetUserId), portType,
                      static_cast<unsigned>(grainLen), static_cast<unsigned>(rc));
        PSC_LOG_WARN("AUD", ebuf);
    }

    if (h < 0) {
        return false;
    }

    int32_t volRc = 0;
    {
        int32_t vols[8] = { 32768, 32768, 32768, 32768, 32768, 32768, 32768, 32768 };
        volRc = hwOutSetVolume(h, 0x3, vols);
    }

    uint16_t stateOutput = 0;
    uint8_t stateCh = 0;
    int16_t stateVol = 0;
    int32_t stateRc = -1;
    if (hasHwOutGetPortState()) {
        alignas(8) uint8_t rawSt[64] {};
        stateRc = hwOutGetPortState(h, rawSt);
        if (stateRc >= 0) {
            std::memcpy(&stateOutput, rawSt + 0, sizeof(stateOutput));
            std::memcpy(&stateCh, rawSt + 2, sizeof(stateCh));
            std::memcpy(&stateVol, rawSt + 4, sizeof(stateVol));
        }
    }

    const bool isHeadsetOrBgmPort =
        (portType == static_cast<int32_t>(AudioOutPortPreference::Voice) ||
         portType == static_cast<int32_t>(AudioOutPortPreference::Personal) ||
         portType == static_cast<int32_t>(AudioOutPortPreference::Bgm));
    const bool confirmedUnrouted = isHeadsetOrBgmPort && stateRc >= 0 && stateOutput == 0;
    if (confirmedUnrouted && !allowUnrouted) {
        char buf[160];
        std::snprintf(
            buf, sizeof(buf),
            "AudioOut port=%d user=0x%X opened unrouted (stateOut=0); closing to try fallback",
            portType, static_cast<unsigned>(targetUserId));
        PSC_LOG_WARN("AUD", buf);
        if (hasHwOutClose()) {
            hwOutClose(h);
        }
        return false;
    }

    outHandle_ = h;
    outGrainSamples_ = static_cast<int>(chosenGrain);
    activePortType_.store(portType, std::memory_order_relaxed);
    activeUserId_.store(targetUserId, std::memory_order_relaxed);
    lastVolRc_.store(volRc, std::memory_order_relaxed);
    lastStateOutput_.store(stateOutput, std::memory_order_relaxed);
    lastStateChannels_.store(stateCh, std::memory_order_relaxed);
    lastStateVolume_.store(stateVol, std::memory_order_relaxed);
    outRouted_.store(!confirmedUnrouted, std::memory_order_release);
    spkOpen_.store(true, std::memory_order_release);

    char buf[260];
    std::snprintf(
        buf, sizeof(buf),
        "libSceAudioOut opened (reqPort=%d port=%d grain=%u h=0x%08X u=0x%X param=0x%X volRc=0x%X stOut=0x%X ch=%u stVol=%d routed=%d bg=%d)",
        requestedPortType_.load(std::memory_order_relaxed),
        portType, static_cast<unsigned>(chosenGrain), static_cast<unsigned>(outHandle_),
        static_cast<unsigned>(targetUserId), static_cast<unsigned>(chosenParam),
        static_cast<unsigned>(volRc), static_cast<unsigned>(stateOutput),
        static_cast<unsigned>(stateCh), static_cast<int>(stateVol),
        confirmedUnrouted ? 0 : 1, isBackgroundDaemon_ ? 1 : 0);
    PSC_LOG_INFO("AUD", buf);
    return true;
}

bool Ps4Audio::openOutputPortForRole(bool allowUnroutedFallback, bool interruptible) {
    if (!hasHwOutOpen()) {
        return false;
    }

    auto sleepInterruptibleMs = [&](int totalMs) {
        for (int done = 0; done < totalMs; done += 15) {
            if (interruptible && !running_.load(std::memory_order_acquire)) {
                break;
            }
            const int step = std::min(15, totalMs - done);
            std::this_thread::sleep_for(std::chrono::milliseconds(step));
        }
    };

    auto tryOpenWithBgmRetry = [&](int32_t targetUserId, int32_t portType, bool allowUnrouted) -> bool {
        const unsigned maxRounds = (portType == static_cast<int32_t>(AudioOutPortPreference::Bgm)) ? 4u : 1u;
        for (unsigned round = 0; round < maxRounds; ++round) {
            if (interruptible && !running_.load(std::memory_order_acquire)) {
                return false;
            }
            bool sawFull = false;
            if (tryOpenSingleCandidate(targetUserId, portType, allowUnrouted, sawFull)) {
                return true;
            }
            if (!sawFull || round + 1u >= maxRounds) {
                break;
            }
            sleepInterruptibleMs(60);
        }
        return false;
    };

    struct PortCandidate {
        int32_t userId;
        int32_t portType;
    };
#ifdef __PS4__
    // Without sceAudioOutGetPortState on PS4, prefer universally routed ports first so HDMI/TV & headsets both work.
    const std::array<PortCandidate, 5> bgCandidates {{
        { userId_, static_cast<int32_t>(AudioOutPortPreference::Personal) },
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main) },
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Bgm) },
        { userId_, static_cast<int32_t>(AudioOutPortPreference::Voice) },
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Aux) }
    }};
    const std::array<PortCandidate, 4> fgCandidates {{
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main) },
        { userId_, static_cast<int32_t>(AudioOutPortPreference::Personal) },
        { userId_, static_cast<int32_t>(AudioOutPortPreference::Voice) },
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Aux) }
    }};
#else
    const std::array<PortCandidate, 5> bgCandidates {{
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Bgm) },
        { userId_, static_cast<int32_t>(AudioOutPortPreference::Personal) },
        { userId_, static_cast<int32_t>(AudioOutPortPreference::Voice) },
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main) },
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Aux) }
    }};
    const std::array<PortCandidate, 4> fgCandidates {{
        { userId_, static_cast<int32_t>(AudioOutPortPreference::Voice) },
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main) },
        { userId_, static_cast<int32_t>(AudioOutPortPreference::Personal) },
        { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Aux) }
    }};
#endif

    if (isBackgroundDaemon_) {
        for (const auto& cand : bgCandidates) {
            if (tryOpenWithBgmRetry(cand.userId, cand.portType, false)) {
                return true;
            }
        }
        if (allowUnroutedFallback) {
            bool ignoredFull = false;
            return tryOpenSingleCandidate(kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main), true, ignoredFull);
        }
    } else {
        for (const auto& cand : fgCandidates) {
            if (tryOpenWithBgmRetry(cand.userId, cand.portType, false)) {
                return true;
            }
        }
        if (allowUnroutedFallback) {
            bool ignoredFull = false;
            return tryOpenSingleCandidate(userId_, static_cast<int32_t>(AudioOutPortPreference::Voice), true, ignoredFull);
        }
    }
    return false;
}

bool Ps4Audio::init(int32_t userId,
                    const AudioConfig& cfg,
                    bool enableMicCapture,
                    bool isBackgroundDaemon) {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    std::unique_lock<std::shared_mutex> ringLock(ringLifecycleMutex_);
#ifndef __PS4__
    activeMockOps_ = gHostMockOps.load(std::memory_order_acquire);
#endif
    userId_ = userId;
    isBackgroundDaemon_ = isBackgroundDaemon;
    micCaptureEnabled_ = enableMicCapture;
    outGrainSamples_ = kHwGrainSamples;
    setGainAndVolume(cfg.inputGain, cfg.outputVolume);
    muted_.store(cfg.startMuted, std::memory_order_relaxed);
    prevMicSample_ = 0;
    micDcPrevIn_ = 0.0f;
    micDcPrevOut_ = 0.0f;
    lastOutL_ = 0;
    lastOutR_ = 0;
    outHealth_.store(OutputHealth::Pending, std::memory_order_release);
    outRouted_.store(false, std::memory_order_release);
    captureThreadRunning_.store(false, std::memory_order_release);
    playbackLiveness_.store(0, std::memory_order_relaxed);
    playbackProgress_.store(0, std::memory_order_relaxed);
    playbackFramesPlayed_.store(0, std::memory_order_relaxed);
    playbackDroppedFrames_.store(0, std::memory_order_relaxed);
    capPreGainRms_.store(0.0f, std::memory_order_relaxed);
    capLastRc_.store(0, std::memory_order_relaxed);
    capFailStreak_.store(0, std::memory_order_relaxed);
    capCalls_.store(0, std::memory_order_relaxed);
    capSuccesses_.store(0, std::memory_order_relaxed);
    capLastEnterUs_.store(0, std::memory_order_relaxed);
    capLastReturnUs_.store(0, std::memory_order_relaxed);
    capLastOkUs_.store(0, std::memory_order_relaxed);
    capDroppedFrames_.store(0, std::memory_order_relaxed);
    capSampleRate_.store(16000, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> wl(capWinMutex_);
        capWinLastErrRc_ = 0;
        capWinMaxFailStreak_ = 0;
        capWinErrCount_ = 0;
        capWinMaxCallUs_ = 0;
    }
    {
        std::lock_guard<std::mutex> rq(relayQueueMutex_);
        relayPcmQueue_.clear();
        activeRelayGen_ = 0;
        relayGenPlayedFrames_ = 0;
        relayGenDroppedFrames_ = 0;
    }
    const int32_t autoReqPort = isBackgroundDaemon
        ? static_cast<int32_t>(AudioOutPortPreference::Bgm)
        : static_cast<int32_t>(AudioOutPortPreference::Voice);
    requestedPortType_.store(autoReqPort, std::memory_order_relaxed);
    activePortType_.store(-1, std::memory_order_relaxed);
    activeUserId_.store(0, std::memory_order_relaxed);
    lastVolRc_.store(0, std::memory_order_relaxed);
    lastOutRc_.store(0, std::memory_order_relaxed);
    lastStateOutput_.store(0, std::memory_order_relaxed);
    lastStateChannels_.store(0, std::memory_order_relaxed);
    lastStateVolume_.store(0, std::memory_order_relaxed);
    lastPeak_.store(0, std::memory_order_relaxed);
    voiceGrainCount_.store(0, std::memory_order_relaxed);
    micRing_->clear();
    playbackRing_->clear();
    streamPlaybackRing_->clear();

#ifdef __PS4__
    gAudioApi.ensureLoaded(enableMicCapture);

    if (gAudioApi.loadedOut) {
        const int32_t outInitRc = gAudioApi.outInit();
        {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "sceAudioOutInit rc=0x%08X", static_cast<unsigned>(outInitRc));
            PSC_LOG_INFO("AUD", buf);
        }
        if (!openOutputPortForRole(true, false)) {
            PSC_LOG_WARN("AUD", "All sceAudioOutOpen attempts failed");
        }
    }

    if (enableMicCapture && gAudioApi.loadedIn) {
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
        capSampleRate_.store(inSampleRate_, std::memory_order_relaxed);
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
#else
    if (activeMockOps_) {
        if (activeMockOps_->outInit) {
            (void)activeMockOps_->outInit();
        }
        if (activeMockOps_->outOpen) {
            if (!openOutputPortForRole(true, false)) {
                PSC_LOG_WARN("AUD", "All mock AudioOut open attempts failed");
            }
        }
        if (enableMicCapture && activeMockOps_->inOpen) {
            if (activeMockOps_->inInit) {
                (void)activeMockOps_->inInit();
            }
            inSampleRate_ = 16000;
            inHandle_ = activeMockOps_->inOpen(userId_, PS4_AUDIO_IN_PORT_TYPE_VOICE, 0, kHwGrainSamples, 16000, 0);
            if (inHandle_ < 0) {
                inSampleRate_ = kSampleRate;
                inHandle_ = activeMockOps_->inOpen(userId_, 1u /* GENERAL */, 0, kHwGrainSamples, kSampleRate, 0);
            }
            capSampleRate_.store(inSampleRate_, std::memory_order_relaxed);
            if (inHandle_ >= 0) {
                micOpen_.store(true);
            }
        }
    }
#endif

    if (hasHwAudio()) {
        // Stay Pending until the first aligned silence probe succeeds; Failed if no handle opened (AUD-3).
        outHealth_.store(outHandle_ >= 0 ? OutputHealth::Pending : OutputHealth::Failed, std::memory_order_release);
    } else {
        outRouted_.store(true, std::memory_order_release);
        outHealth_.store(OutputHealth::Pending, std::memory_order_release);
    }
    running_.store(true, std::memory_order_release);
    bool capStarted = false;
    if (enableMicCapture) {
        capStarted = captureThread_.start([this]() { captureLoop(); }, 256u * 1024u);
        if (!capStarted) {
            if (inHandle_ >= 0) {
                hwInClose(inHandle_);
                inHandle_ = -1;
            }
            micOpen_.store(false, std::memory_order_relaxed);
            PSC_LOG_WARN("AUD", "Capture thread failed to start; running in listen-only mode");
        }
    }
    const bool pbStarted = playbackThread_.start([this]() { playbackLoop(); }, 256u * 1024u);
    if (!pbStarted) {
        // Roll back opened ports & capture thread when playback thread fails (A1).
        running_.store(false, std::memory_order_release);
        outHealth_.store(OutputHealth::Failed, std::memory_order_release);
        if (capStarted && captureThread_.joinable()) {
            captureThread_.join();
        }
        if (inHandle_ >= 0) {
            hwInClose(inHandle_);
            inHandle_ = -1;
        }
        if (outHandle_ >= 0) {
            hwOutClose(outHandle_);
            outHandle_ = -1;
        }
        micOpen_.store(false, std::memory_order_relaxed);
        spkOpen_.store(false, std::memory_order_relaxed);
        outRouted_.store(false, std::memory_order_release);
        PSC_LOG_ERROR("AUD", "Playback thread failed to start; rolled back audio handles");
        return false;
    }
    char threadBuf[96];
    std::snprintf(threadBuf, sizeof(threadBuf), "Audio threads started: capture=%d playback=%d",
                  capStarted ? 1 : 0, pbStarted ? 1 : 0);
    PSC_LOG_INFO("AUD", threadBuf);
    return true;
}

void Ps4Audio::shutdown() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        if (captureThread_.joinable()) {
            captureThread_.join();
        }
        if (playbackThread_.joinable()) {
            playbackThread_.join();
        }
        return;
    }
    outHealth_.store(OutputHealth::Pending, std::memory_order_release);
    outRouted_.store(false, std::memory_order_release);

    if (captureThread_.joinable()) {
        captureThread_.join();
    }
    if (playbackThread_.joinable()) {
        playbackThread_.join();
    }

    // Drain any external ring reader/writer without holding ringLifecycleMutex_ during join().
    std::unique_lock<std::shared_mutex> ringLock(ringLifecycleMutex_);
    micRing_->clear();
    playbackRing_->clear();
    streamPlaybackRing_->clear();
    {
        std::lock_guard<std::mutex> rq(relayQueueMutex_);
        relayPcmQueue_.clear();
        activeRelayGen_ = 0;
        relayGenPlayedFrames_ = 0;
        relayGenDroppedFrames_ = 0;
    }

    if (inHandle_ >= 0) {
        hwInClose(inHandle_);
        inHandle_ = -1;
    }
    if (outHandle_ >= 0) {
        hwOutClose(outHandle_);
        outHandle_ = -1;
    }
    micOpen_.store(false);
    captureThreadRunning_.store(false, std::memory_order_release);
    spkOpen_.store(false);
#ifndef __PS4__
    activeMockOps_ = nullptr;
#endif
}

bool Ps4Audio::readMicFrame48kMono(int16_t* dst960) {
    if (!dst960 || !running_.load(std::memory_order_acquire)) {
        return false;
    }
    std::shared_lock<std::shared_mutex> ringLock(ringLifecycleMutex_);
    if (!running_.load(std::memory_order_relaxed)) {
        return false;
    }
    if (micRing_->availableRead() < static_cast<size_t>(kOpusFrameSamples)) {
        return false;
    }
    return micRing_->pop(dst960, kOpusFrameSamples) == static_cast<size_t>(kOpusFrameSamples);
}

bool Ps4Audio::writePlaybackFrame48kStereo(const int16_t* src960Stereo) {
    if (!src960Stereo || !running_.load(std::memory_order_acquire)) {
        return false;
    }
    std::shared_lock<std::shared_mutex> ringLock(ringLifecycleMutex_);
    if (!running_.load(std::memory_order_relaxed)) {
        return false;
    }
    constexpr size_t stereoSamples = static_cast<size_t>(kOpusFrameSamples) * 2;
    return playbackRing_->push(src960Stereo, stereoSamples) == stereoSamples;
}

bool Ps4Audio::writeStreamPlaybackFrame48kStereo(const int16_t* src960Stereo) {
    if (!src960Stereo || !running_.load(std::memory_order_acquire)) {
        return false;
    }
    std::shared_lock<std::shared_mutex> ringLock(ringLifecycleMutex_);
    if (!running_.load(std::memory_order_relaxed)) {
        return false;
    }
    constexpr size_t stereoSamples = static_cast<size_t>(kOpusFrameSamples) * 2;
    return streamPlaybackRing_->push(src960Stereo, stereoSamples) == stereoSamples;
}

bool Ps4Audio::writeRawStereoSamples(const int16_t* srcStereo, size_t stereoSampleCount) {
    if (!srcStereo || stereoSampleCount == 0 || !running_.load(std::memory_order_acquire)) {
        return false;
    }
    std::shared_lock<std::shared_mutex> ringLock(ringLifecycleMutex_);
    if (!running_.load(std::memory_order_relaxed)) {
        return false;
    }
    return playbackRing_->push(srcStereo, stereoSampleCount) == stereoSampleCount;
}

uint64_t Ps4Audio::beginRelaySession() {
    std::lock_guard<std::mutex> rq(relayQueueMutex_);
    const uint64_t gen = ++relayGenCounter_;
    activeRelayGen_ = gen;
    relayPcmQueue_.clear();
    relayGenPlayedFrames_ = 0;
    relayGenDroppedFrames_ = 0;
    return gen;
}

void Ps4Audio::endRelaySession(uint64_t gen) {
    if (gen == 0) {
        return;
    }
    std::lock_guard<std::mutex> rq(relayQueueMutex_);
    if (activeRelayGen_ == gen) {
        relayPcmQueue_.clear();
        activeRelayGen_ = ++relayGenCounter_;
        relayGenPlayedFrames_ = 0;
        relayGenDroppedFrames_ = 0;
    }
}

bool Ps4Audio::writeRelayStereoSamples(uint64_t gen, const int16_t* srcStereo, size_t stereoSampleCount) {
    if (gen == 0 || !srcStereo || stereoSampleCount == 0 || !running_.load(std::memory_order_acquire)) {
        return false;
    }
    constexpr size_t kMaxRelayBacklog = static_cast<size_t>(kOpusFrameSamples) * 2u * 3u;
    constexpr size_t kTargetRelayBacklog = static_cast<size_t>(kOpusFrameSamples) * 2u * 1u;
    std::lock_guard<std::mutex> rq(relayQueueMutex_);
    if (!running_.load(std::memory_order_relaxed) || gen != activeRelayGen_) {
        return false;
    }
    for (size_t i = 0; i < stereoSampleCount; ++i) {
        relayPcmQueue_.push_back(srcStereo[i]);
    }
    if (relayPcmQueue_.size() > kMaxRelayBacklog) {
        const size_t dropSamples = relayPcmQueue_.size() - kTargetRelayBacklog;
        for (size_t i = 0; i < dropSamples; ++i) {
            relayPcmQueue_.pop_front();
        }
        relayGenDroppedFrames_ += static_cast<uint64_t>(dropSamples / 2u);
    }
    return true;
}

uint64_t Ps4Audio::relaySessionFramesPlayed(uint64_t gen) const {
    if (gen == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> rq(relayQueueMutex_);
    return (gen == activeRelayGen_) ? relayGenPlayedFrames_ : 0ULL;
}

uint64_t Ps4Audio::relaySessionDroppedFrames(uint64_t gen) const {
    if (gen == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> rq(relayQueueMutex_);
    return (gen == activeRelayGen_) ? relayGenDroppedFrames_ : 0ULL;
}

void Ps4Audio::setExternalPlaybackSink(ExternalPlaybackSink sink) {
    std::lock_guard<std::mutex> lock(sinkMutex_);
    externalSink_ = std::move(sink);
}

void Ps4Audio::playTestTone() {
    testToneSamplesRemaining_.store(kSampleRate / 4, std::memory_order_release);
    PSC_LOG_INFO("AUD", "Triggered PS4 audio test chime: " + diagnosticStatus());
}

void Ps4Audio::setGainAndVolume(float inputGain, float outputVolume) {
    const float clampedGain = std::max(0.0f, std::min(4.0f, inputGain));
    const float clampedVol = std::max(0.0f, std::min(4.0f, outputVolume));
    inputGain_.store(clampedGain, std::memory_order_relaxed);
    outputVolume_.store(clampedVol, std::memory_order_relaxed);
}

std::string Ps4Audio::diagnosticStatus() const {
    std::lock_guard<std::mutex> lk(diagMutex_);
    return diagSnapshot_;
}

Ps4Audio::CaptureDiag Ps4Audio::captureDiag() const {
    CaptureDiag d;
    const uint64_t nowUs = nowAudioUs();
    d.micOpen = micOpen_.load(std::memory_order_relaxed);
    d.captureThreadRunning = captureThreadRunning_.load(std::memory_order_acquire);
    d.lastRc = capLastRc_.load(std::memory_order_relaxed);
    d.failStreak = capFailStreak_.load(std::memory_order_relaxed);
    d.calls = capCalls_.load(std::memory_order_relaxed);
    d.successes = capSuccesses_.load(std::memory_order_relaxed);
    d.lastEnterUs = capLastEnterUs_.load(std::memory_order_relaxed);
    d.lastReturnUs = capLastReturnUs_.load(std::memory_order_relaxed);
    d.lastOkUs = capLastOkUs_.load(std::memory_order_relaxed);
    d.droppedFrames = capDroppedFrames_.load(std::memory_order_relaxed);
    d.preGainRms = capPreGainRms_.load(std::memory_order_relaxed);
    d.postGainRms = micRms_.load(std::memory_order_relaxed);
    d.sampleRate = capSampleRate_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> wl(capWinMutex_);
        d.winLastErrRc = capWinLastErrRc_;
        d.winMaxFailStreak = capWinMaxFailStreak_;
        d.winErrCount = capWinErrCount_;
        d.winMaxCallUs = capWinMaxCallUs_;
    }
    d.blockedInCall = (d.lastEnterUs > d.lastReturnUs &&
                       nowUs >= d.lastEnterUs &&
                       (nowUs - d.lastEnterUs) > 500000ULL);
    d.stale = d.captureThreadRunning &&
              (d.failStreak > 0u ||
               (d.lastOkUs == 0u && d.calls > 0u) ||
               (d.lastOkUs > 0u && nowUs >= d.lastOkUs && (nowUs - d.lastOkUs) > 500000ULL));
    return d;
}

Ps4Audio::CaptureDiag Ps4Audio::consumeCaptureDiagWindow() {
    CaptureDiag d = captureDiag();
    {
        std::lock_guard<std::mutex> wl(capWinMutex_);
        d.winLastErrRc = capWinLastErrRc_;
        d.winMaxFailStreak = capWinMaxFailStreak_;
        d.winErrCount = capWinErrCount_;
        d.winMaxCallUs = capWinMaxCallUs_;
        capWinLastErrRc_ = 0;
        capWinMaxFailStreak_ = 0;
        capWinErrCount_ = 0;
        capWinMaxCallUs_ = 0;
    }
    return d;
}

void Ps4Audio::setMuted(bool muted) {
    muted_.store(muted, std::memory_order_relaxed);
    if (muted) {
        micRms_.store(0.0f, std::memory_order_relaxed);
    }
}

void Ps4Audio::captureLoop() {
    struct RunFlagGuard {
        std::atomic<bool>& flag;
        explicit RunFlagGuard(std::atomic<bool>& f) : flag(f) {
            flag.store(true, std::memory_order_release);
        }
        ~RunFlagGuard() noexcept {
            flag.store(false, std::memory_order_release);
        }
    } runGuard(captureThreadRunning_);

    int16_t grain[kHwGrainSamples] {};

    while (running_.load(std::memory_order_relaxed)) {
        if (hasHwAudio()) {
            if (inHandle_ >= 0 && hasHwInInput()) {
                const uint64_t enterUs = nowAudioUs();
                capLastEnterUs_.store(enterUs, std::memory_order_relaxed);
                const int32_t rc = hwInInput(inHandle_, grain);
                const uint64_t retUs = nowAudioUs();
                const uint64_t callDurUs = (retUs >= enterUs) ? (retUs - enterUs) : 0ULL;
                capLastReturnUs_.store(retUs, std::memory_order_relaxed);
                capLastRc_.store(rc, std::memory_order_relaxed);
                capCalls_.fetch_add(1, std::memory_order_relaxed);
                if (rc < 0) {
                    const uint32_t newStreak = capFailStreak_.fetch_add(1, std::memory_order_relaxed) + 1u;
                    {
                        std::lock_guard<std::mutex> wl(capWinMutex_);
                        if (callDurUs > capWinMaxCallUs_) {
                            capWinMaxCallUs_ = callDurUs;
                        }
                        capWinLastErrRc_ = rc;
                        ++capWinErrCount_;
                        if (newStreak > capWinMaxFailStreak_) {
                            capWinMaxFailStreak_ = newStreak;
                        }
                    }
                    micRms_.store(0.0f, std::memory_order_relaxed);
                    capPreGainRms_.store(0.0f, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    continue;
                }
                {
                    std::lock_guard<std::mutex> wl(capWinMutex_);
                    if (callDurUs > capWinMaxCallUs_) {
                        capWinMaxCallUs_ = callDurUs;
                    }
                }
                capFailStreak_.store(0, std::memory_order_relaxed);
                capLastOkUs_.store(retUs, std::memory_order_relaxed);
                capSuccesses_.fetch_add(1, std::memory_order_relaxed);
            } else {
                std::memset(grain, 0, sizeof(grain));
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        } else {
            std::memset(grain, 0, sizeof(grain));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        // Compute pre-gain/pre-mute RMS for FW 13.50/14.02 TX diagnostics.
        {
            double preSumSq = 0.0;
            for (int i = 0; i < kHwGrainSamples; ++i) {
                const double norm = static_cast<double>(grain[i]) / 32768.0;
                preSumSq += norm * norm;
            }
            const float preRms = static_cast<float>(std::sqrt(preSumSq / static_cast<double>(kHwGrainSamples)));
            capPreGainRms_.store(preRms, std::memory_order_relaxed);
        }

        if (muted_.load(std::memory_order_relaxed)) {
            std::memset(grain, 0, sizeof(grain));
            micDcPrevIn_ = 0.0f;
            micDcPrevOut_ = 0.0f;
            micRms_.store(0.0f, std::memory_order_relaxed);
        } else {
            const float gain = inputGain_.load(std::memory_order_relaxed);
            double sumSq = 0.0;
            for (int i = 0; i < kHwGrainSamples; ++i) {
                const float x = static_cast<float>(grain[i]);
                const float y = x - micDcPrevIn_ + 0.995f * micDcPrevOut_;
                micDcPrevIn_ = x;
                micDcPrevOut_ = y;
                float s = std::max(-32768.0f, std::min(32767.0f, y * gain));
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
            constexpr size_t expected = static_cast<size_t>(kHwGrainSamples) * 3u;
            const size_t pushed = micRing_->push(up48k, expected);
            if (pushed < expected) {
                capDroppedFrames_.fetch_add(expected - pushed, std::memory_order_relaxed);
            }
        } else {
            constexpr size_t expected = static_cast<size_t>(kHwGrainSamples);
            const size_t pushed = micRing_->push(grain, expected);
            if (pushed < expected) {
                capDroppedFrames_.fetch_add(expected - pushed, std::memory_order_relaxed);
            }
        }
    }
}

bool Ps4Audio::tryRecoverOutputNonBlocking(uint32_t& bgmRecoveryRound, bool& outLogNextHwResume) {
    // Non-blocking scheduled recovery (AUD-3 / AUD-4): zero sleeps so externalSink_ keeps pumping.
    if (!hasHwOutOpen()) {
        return false;
    }
#ifdef __PS4__
    // Without sceAudioOutGetPortState on PS4, match openOutputPortForRole priority so HDMI/TV & headsets both work.
    struct Cand { int32_t uid; int32_t port; };
    if (isBackgroundDaemon_) {
        const std::array<Cand, 5> bgCandidates {{
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Personal) },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main) },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Bgm) },
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Voice) },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Aux) }
        }};
        for (const auto& c : bgCandidates) {
            bool ignoredFull = false;
            if (tryOpenSingleCandidate(c.uid, c.port, false, ignoredFull)) {
                bgmRecoveryRound = 0;
                outLogNextHwResume = true;
                return true;
            }
        }
        bool ignoredFull = false;
        if (tryOpenSingleCandidate(kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main), true, ignoredFull)) {
            bgmRecoveryRound = 0;
            outLogNextHwResume = true;
            return true;
        }
        bgmRecoveryRound = 0;
        return false;
    } else {
        const std::array<Cand, 4> fgCandidates {{
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main) },
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Personal) },
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Voice) },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Aux) }
        }};
        for (const auto& c : fgCandidates) {
            bool ignoredFull = false;
            if (tryOpenSingleCandidate(c.uid, c.port, false, ignoredFull)) {
                outLogNextHwResume = true;
                return true;
            }
        }
        bool ignoredFull = false;
        if (tryOpenSingleCandidate(kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main), true, ignoredFull)) {
            outLogNextHwResume = true;
            return true;
        }
        return false;
    }
#else
    if (isBackgroundDaemon_) {
        if (bgmRecoveryRound < 4u) {
            bool sawFull = false;
            if (tryOpenSingleCandidate(kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Bgm), false, sawFull)) {
                bgmRecoveryRound = 0;
                outLogNextHwResume = true;
                return true;
            }
            if (sawFull && bgmRecoveryRound + 1u < 4u) {
                ++bgmRecoveryRound;
                return false;  // Caller schedules next round 60 ms later without sleeping.
            }
            bgmRecoveryRound = 4u;
        }
        // Single non-BGM fallback pass (never re-tries BGM in the same cycle).
        struct Cand { int32_t uid; int32_t port; };
        const std::array<Cand, 4> nonBgm {{
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main) },
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Voice) },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Aux) },
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Personal) }
        }};
        for (const auto& c : nonBgm) {
            bool ignoredFull = false;
            if (tryOpenSingleCandidate(c.uid, c.port, false, ignoredFull)) {
                bgmRecoveryRound = 0;
                outLogNextHwResume = true;
                return true;
            }
        }
        bool ignoredFull = false;
        if (tryOpenSingleCandidate(kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main), true, ignoredFull)) {
            bgmRecoveryRound = 0;
            outLogNextHwResume = true;
            return true;
        }
        bgmRecoveryRound = 0;
        return false;
    } else {
        struct Cand { int32_t uid; int32_t port; };
        const std::array<Cand, 4> fgCandidates {{
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Voice) },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Main) },
            { userId_, static_cast<int32_t>(AudioOutPortPreference::Personal) },
            { kSystemUserId, static_cast<int32_t>(AudioOutPortPreference::Aux) }
        }};
        for (const auto& c : fgCandidates) {
            bool ignoredFull = false;
            if (tryOpenSingleCandidate(c.uid, c.port, false, ignoredFull)) {
                outLogNextHwResume = true;
                return true;
            }
        }
        bool ignoredFull = false;
        if (tryOpenSingleCandidate(userId_, static_cast<int32_t>(AudioOutPortPreference::Voice), true, ignoredFull)) {
            outLogNextHwResume = true;
            return true;
        }
        return false;
    }
#endif
}

void Ps4Audio::playbackLoop() {
    alignas(64) int16_t grainBufs[2][kMaxHwGrainSamples * 2] {};
    alignas(64) int16_t streamStereo[kMaxHwGrainSamples * 2] {};
    int bufIdx = 0;

    int grainFrames = std::max(kHwGrainSamples, std::min(kMaxHwGrainSamples, outGrainSamples_));
    size_t stereoCount = static_cast<size_t>(grainFrames) * 2u;

    uint64_t voiceGrains = 0;
    uint64_t emptyGrains = 0;
    int32_t lastOutRc = 0;
    uint32_t consecutiveOutErrs = 0;
    int32_t periodMaxPeak = 0;
    uint32_t silentStreak = 0;
    uint64_t pacingAnchorUs = 0;
    uint64_t pacedFrames = 0;
    bool prevUsedExternalSink = false;
    bool applyResumeFade = false;
    bool logNextHwResume = false;
    bool needsHandleProbe = hasHwAudio() && (outHandle_ >= 0);
    uint64_t nextDiagUpdateUs = 0;
    uint64_t nextReopenUs = 0;
    uint32_t reopenBackoffMs = 500u;
    uint32_t bgmRecoveryRound = 0;

    auto syncGrainFromHandle = [&]() {
        grainFrames = std::max(kHwGrainSamples, std::min(kMaxHwGrainSamples, outGrainSamples_));
        stereoCount = static_cast<size_t>(grainFrames) * 2u;
        pacingAnchorUs = 0;
        pacedFrames = 0;
    };

    auto publishDiagSnapshot = [&](bool queryPortState) {
        if (hasHwAudio()) {
            if (queryPortState && outHandle_ >= 0 && hasHwOutGetPortState()) {
                alignas(8) uint8_t rawSt[64] {};
                if (hwOutGetPortState(outHandle_, rawSt) >= 0) {
                    uint16_t stateOutput = 0;
                    uint8_t stateCh = 0;
                    int16_t stateVol = 0;
                    std::memcpy(&stateOutput, rawSt + 0, sizeof(stateOutput));
                    std::memcpy(&stateCh, rawSt + 2, sizeof(stateCh));
                    std::memcpy(&stateVol, rawSt + 4, sizeof(stateVol));
                    lastStateOutput_.store(stateOutput, std::memory_order_relaxed);
                    lastStateChannels_.store(stateCh, std::memory_order_relaxed);
                    lastStateVolume_.store(stateVol, std::memory_order_relaxed);

                    // Dynamic routing update for VOICE / PERSONAL (AUD-3).
                    // Never evict BGM/MAIN/AUX on a transient stOut==0 or failed query.
                    const int32_t actPort = activePortType_.load(std::memory_order_relaxed);
                    if (actPort == static_cast<int32_t>(AudioOutPortPreference::Voice) ||
                        actPort == static_cast<int32_t>(AudioOutPortPreference::Personal)) {
                        outRouted_.store(stateOutput != 0, std::memory_order_release);
                    }
                }
            }
            char buf[224];
            std::snprintf(
                buf,
                sizeof(buf),
                "req=%d act=%d g=%d h=0x%08X u=0x%X stOut=0x%X ch=%u stVol=%d outRc=0x%08X pk=%d cnt=%llu",
                requestedPortType_.load(std::memory_order_relaxed),
                activePortType_.load(std::memory_order_relaxed),
                outGrainSamples_,
                static_cast<unsigned>(outHandle_),
                static_cast<unsigned>(activeUserId_.load(std::memory_order_relaxed)),
                static_cast<unsigned>(lastStateOutput_.load(std::memory_order_relaxed)),
                static_cast<unsigned>(lastStateChannels_.load(std::memory_order_relaxed)),
                static_cast<int>(lastStateVolume_.load(std::memory_order_relaxed)),
                static_cast<unsigned>(lastOutRc_.load(std::memory_order_relaxed)),
                lastPeak_.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(voiceGrainCount_.load(std::memory_order_relaxed)));
            std::lock_guard<std::mutex> lk(diagMutex_);
            diagSnapshot_ = buf;
        } else {
            (void)queryPortState;
            std::lock_guard<std::mutex> lk(diagMutex_);
            diagSnapshot_ = "host-stub";
        }
    };

    auto runHandleSilenceProbe = [&]() {
        if (!hasHwAudio() || outHandle_ < 0 || !hasHwOutOutput()) {
            return;
        }
        std::memset(grainBufs[bufIdx], 0, stereoCount * sizeof(int16_t));
        const int32_t probeRc = hwOutOutput(outHandle_, grainBufs[bufIdx]);
        bufIdx ^= 1;
        lastOutRc_.store(probeRc, std::memory_order_relaxed);
        if (probeRc >= 0) {
            outHealth_.store(OutputHealth::Healthy, std::memory_order_release);
            playbackProgress_.fetch_add(1, std::memory_order_relaxed);
            needsHandleProbe = false;
            consecutiveOutErrs = 0;
            reopenBackoffMs = 500u;
            publishDiagSnapshot(true);
        } else {
            if (hasHwOutClose()) {
                hwOutClose(outHandle_);
            }
            outHandle_ = -1;
            spkOpen_.store(false, std::memory_order_relaxed);
            outRouted_.store(false, std::memory_order_release);
            outHealth_.store(OutputHealth::Failed, std::memory_order_release);
            needsHandleProbe = false;
            bgmRecoveryRound = 0;
            nextReopenUs = nowAudioUs() + static_cast<uint64_t>(reopenBackoffMs) * 1000ULL;
            reopenBackoffMs = std::min<uint32_t>(2000u, reopenBackoffMs * 2u);
            publishDiagSnapshot(false);
        }
    };

    if (hasHwAudio()) {
        if (outHandle_ >= 0 && hasHwOutOutput()) {
            runHandleSilenceProbe();
        } else {
            outHealth_.store(OutputHealth::Failed, std::memory_order_release);
        }
    }
    publishDiagSnapshot(true);

    {
        char buf[112];
        std::snprintf(buf, sizeof(buf), "playbackLoop entered (outHandle=0x%08X grain=%d)",
                      static_cast<unsigned>(outHandle_), grainFrames);
        PSC_LOG_INFO("AUD", buf);
    }

    while (running_.load(std::memory_order_relaxed)) {
        playbackLiveness_.fetch_add(1, std::memory_order_relaxed);

        if (hasHwAudio()) {
            // Non-blocking scheduled recovery BEFORE silence/external-sink early continues (AUD-3 / AUD-4).
            if (outHandle_ < 0) {
                outHealth_.store(OutputHealth::Failed, std::memory_order_release);
                outRouted_.store(false, std::memory_order_release);
                const uint64_t retryNowUs = nowAudioUs();
                if (retryNowUs >= nextReopenUs && hasHwOutOpen() && running_.load(std::memory_order_acquire)) {
                    const uint32_t prevRound = bgmRecoveryRound;
                    if (tryRecoverOutputNonBlocking(bgmRecoveryRound, logNextHwResume)) {
                        syncGrainFromHandle();
                        outHealth_.store(OutputHealth::Pending, std::memory_order_release);
                        needsHandleProbe = true;
                        consecutiveOutErrs = 0;
                        reopenBackoffMs = 500u;
                        publishDiagSnapshot(true);
                    } else if (isBackgroundDaemon_ && bgmRecoveryRound > prevRound && bgmRecoveryRound < 4u) {
                        nextReopenUs = retryNowUs + 60000ULL;
                    } else {
                        nextReopenUs = retryNowUs + static_cast<uint64_t>(reopenBackoffMs) * 1000ULL;
                        reopenBackoffMs = std::min<uint32_t>(2000u, reopenBackoffMs * 2u);
                    }
                }
            }
            // Probe EVERY newly opened handle once with aligned silence before idle continue (AUD-3).
            if (outHandle_ >= 0 && needsHandleProbe) {
                runHandleSilenceProbe();
            }
        }

        int16_t* grainStereo = grainBufs[bufIdx];
        constexpr size_t kMaxPlayBacklog = static_cast<size_t>(kOpusFrameSamples) * 2u * 3u;
        constexpr size_t kTargetPlayBacklog = static_cast<size_t>(kOpusFrameSamples) * 2u * 1u;
        const float outVol = outputVolume_.load(std::memory_order_relaxed);
        const size_t avail = playbackRing_->availableRead();
        if (avail > kMaxPlayBacklog) {
            const size_t dropSamples = avail - kTargetPlayBacklog;
            playbackRing_->discard(dropSamples);
            playbackDroppedFrames_.fetch_add(static_cast<uint64_t>(dropSamples / 2u), std::memory_order_relaxed);
        }

        const size_t streamAvail = streamPlaybackRing_->availableRead();
        if (streamAvail > kMaxPlayBacklog) {
            streamPlaybackRing_->discard(streamAvail - kTargetPlayBacklog);
        }

        bool hasVoice = false;
        uint64_t poppedRelayGen = 0;
        {
            std::lock_guard<std::mutex> rq(relayQueueMutex_);
            if (relayPcmQueue_.size() > kMaxPlayBacklog) {
                const size_t dropSamples = relayPcmQueue_.size() - kTargetPlayBacklog;
                for (size_t i = 0; i < dropSamples; ++i) {
                    relayPcmQueue_.pop_front();
                }
                relayGenDroppedFrames_ += static_cast<uint64_t>(dropSamples / 2u);
            }
            if (relayPcmQueue_.size() >= stereoCount) {
                for (size_t i = 0; i < stereoCount; ++i) {
                    grainStereo[i] = relayPcmQueue_.front();
                    relayPcmQueue_.pop_front();
                }
                poppedRelayGen = activeRelayGen_;
                hasVoice = true;
            }
        }
        if (hasVoice) {
            if (outVol != 1.0f) {
                for (size_t i = 0; i < stereoCount; ++i) {
                    float s = static_cast<float>(grainStereo[i]) * outVol;
                    grainStereo[i] = static_cast<int16_t>(std::max(-32768.0f, std::min(32767.0f, s)));
                }
            }
        } else if (playbackRing_->availableRead() >= stereoCount) {
            playbackRing_->pop(grainStereo, stereoCount);
            if (outVol != 1.0f) {
                for (size_t i = 0; i < stereoCount; ++i) {
                    float s = static_cast<float>(grainStereo[i]) * outVol;
                    grainStereo[i] = static_cast<int16_t>(std::max(-32768.0f, std::min(32767.0f, s)));
                }
            }
            hasVoice = true;
        } else {
            std::memset(grainStereo, 0, stereoCount * sizeof(int16_t));
        }

        auto creditRelayFrames = [&](uint64_t gen, uint64_t frames) {
            if (gen == 0) {
                return;
            }
            std::lock_guard<std::mutex> rq(relayQueueMutex_);
            if (gen == activeRelayGen_) {
                relayGenPlayedFrames_ += frames;
            }
        };

        bool hasStream = false;
        if (streamPlaybackRing_->availableRead() >= stereoCount) {
            streamPlaybackRing_->pop(streamStereo, stereoCount);
            for (size_t i = 0; i < stereoCount; ++i) {
                float ss = static_cast<float>(streamStereo[i]);
                if (outVol != 1.0f) {
                    ss *= outVol;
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
                const int rampFrames = std::min(kRampFrames, grainFrames);
                for (int i = 0; i < rampFrames; ++i) {
                    const float gain = static_cast<float>(rampFrames - 1 - i) / static_cast<float>(rampFrames);
                    grainStereo[i * 2 + 0] = static_cast<int16_t>(static_cast<float>(lastOutL_) * gain);
                    grainStereo[i * 2 + 1] = static_cast<int16_t>(static_cast<float>(lastOutR_) * gain);
                }
                if (rampFrames < grainFrames) {
                    std::memset(grainStereo + rampFrames * 2, 0,
                                static_cast<size_t>(grainFrames - rampFrames) * 2u * sizeof(int16_t));
                }
                lastOutL_ = 0;
                lastOutR_ = 0;
            } else {
                std::memset(grainStereo, 0, stereoCount * sizeof(int16_t));
            }
        }

        int toneRem = testToneSamplesRemaining_.load(std::memory_order_acquire);
        if (toneRem > 0) {
            constexpr int kTotalTone = kSampleRate / 4;
            constexpr double kTwoPi = 6.283185307179586;
            if (toneRem == kTotalTone) {
                testToneSamplePos_ = 0;
            }
            const int take = std::min(toneRem, grainFrames);
            for (int i = 0; i < take; ++i, ++testToneSamplePos_) {
                const double freq = (testToneSamplePos_ < (kTotalTone / 2)) ? 587.33 : 880.0;
                double env = 1.0;
                if (testToneSamplePos_ < 480) {
                    env = static_cast<double>(testToneSamplePos_) / 480.0;
                } else if (testToneSamplePos_ > kTotalTone - 1440) {
                    env = static_cast<double>(kTotalTone - testToneSamplePos_) / 1440.0;
                }
                const double s = std::sin(kTwoPi * freq * static_cast<double>(testToneSamplePos_) / static_cast<double>(kSampleRate));
                const int32_t tonePcm = static_cast<int32_t>(s * env * 9500.0);
                const int32_t l = std::max<int32_t>(-32768, std::min<int32_t>(32767, static_cast<int32_t>(grainStereo[i * 2 + 0]) + tonePcm));
                const int32_t r = std::max<int32_t>(-32768, std::min<int32_t>(32767, static_cast<int32_t>(grainStereo[i * 2 + 1]) + tonePcm));
                grainStereo[i * 2 + 0] = static_cast<int16_t>(l);
                grainStereo[i * 2 + 1] = static_cast<int16_t>(r);
            }
            testToneSamplesRemaining_.fetch_sub(take, std::memory_order_release);
        }

        int32_t grainPeak = 0;
        for (size_t i = 0; i < stereoCount; ++i) {
            const int32_t s = grainStereo[i];
            const int32_t a = s < 0 ? -s : s;
            if (a > grainPeak) {
                grainPeak = a;
            }
        }
        if (grainPeak > periodMaxPeak) {
            periodMaxPeak = grainPeak;
        }
        if (grainPeak > 0) {
            ++voiceGrains;
        } else {
            ++emptyGrains;
        }

        const bool isActiveGrain = hasVoice || hasStream || (toneRem > 0) || (grainPeak > 0);
        if (isActiveGrain) {
            silentStreak = 0;
        } else {
            ++silentStreak;
        }

        if (silentStreak > 20u) {
            pacingAnchorUs = 0;
            pacedFrames = 0;
            if (hasHwAudio()) {
                const uint64_t snapNowUs = nowAudioUs();
                if (snapNowUs >= nextDiagUpdateUs) {
                    nextDiagUpdateUs = snapNowUs + 200000ULL;
                    publishDiagSnapshot(true);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
            continue;
        }

        ExternalPlaybackSink sinkCopy;
        {
            std::lock_guard<std::mutex> lock(sinkMutex_);
            sinkCopy = externalSink_;
        }
        if (sinkCopy && sinkCopy(grainStereo, static_cast<uint32_t>(grainFrames))) {
            prevUsedExternalSink = true;
            bufIdx ^= 1;
            playbackProgress_.fetch_add(1, std::memory_order_relaxed);
            if (hasVoice) {
                playbackFramesPlayed_.fetch_add(static_cast<uint64_t>(grainFrames), std::memory_order_relaxed);
                creditRelayFrames(poppedRelayGen, static_cast<uint64_t>(grainFrames));
            }
            voiceGrainCount_.store(voiceGrains, std::memory_order_relaxed);
            if (grainPeak > 0) {
                lastPeak_.store(grainPeak, std::memory_order_relaxed);
            }
            const uint64_t nowUs = nowAudioUs();
            if (pacingAnchorUs == 0 || nowUs < pacingAnchorUs) {
                pacingAnchorUs = nowUs;
                pacedFrames = 0;
            }
            pacedFrames += static_cast<uint64_t>(grainFrames);
            const uint64_t targetUs = pacingAnchorUs + (pacedFrames * 1000000ULL) / static_cast<uint64_t>(kSampleRate);
            if (nowUs > targetUs + 25000ULL) {
                // Re-anchor and wait one grain interval to avoid immediate burst (M10).
                const uint64_t oneGrainUs = (static_cast<uint64_t>(grainFrames) * 1000000ULL) / static_cast<uint64_t>(kSampleRate);
                pacingAnchorUs = nowUs;
                pacedFrames = static_cast<uint64_t>(grainFrames);
                std::this_thread::sleep_for(std::chrono::microseconds(oneGrainUs));
            } else if (targetUs > nowUs) {
                std::this_thread::sleep_for(std::chrono::microseconds(targetUs - nowUs));
            }
            continue;
        }
        if (prevUsedExternalSink) {
            prevUsedExternalSink = false;
            applyResumeFade = true;
            logNextHwResume = true;
        }
        pacingAnchorUs = 0;
        pacedFrames = 0;

        if (applyResumeFade) {
            applyResumeFade = false;
            const int fadeFrames = std::min(32, grainFrames);
            for (int i = 0; i < fadeFrames; ++i) {
                const float g = static_cast<float>(i + 1) / static_cast<float>(fadeFrames);
                grainStereo[i * 2 + 0] = static_cast<int16_t>(static_cast<float>(grainStereo[i * 2 + 0]) * g);
                grainStereo[i * 2 + 1] = static_cast<int16_t>(static_cast<float>(grainStereo[i * 2 + 1]) * g);
            }
        }

        if (hasHwAudio()) {
            if (outHandle_ >= 0 && hasHwOutOutput()) {
                const int32_t outRc = hwOutOutput(outHandle_, grainStereo);
                bufIdx ^= 1;
                lastOutRc_.store(outRc, std::memory_order_relaxed);
                voiceGrainCount_.store(voiceGrains, std::memory_order_relaxed);
                if (grainPeak > 0) {
                    lastPeak_.store(grainPeak, std::memory_order_relaxed);
                }
                if (logNextHwResume) {
                    logNextHwResume = false;
                    uint16_t stOut = 0;
                    uint8_t stCh = 0;
                    int16_t stVol = 0;
                    if (hasHwOutGetPortState()) {
                        alignas(8) uint8_t rawSt[64] {};
                        if (hwOutGetPortState(outHandle_, rawSt) >= 0) {
                            std::memcpy(&stOut, rawSt + 0, sizeof(stOut));
                            std::memcpy(&stCh, rawSt + 2, sizeof(stCh));
                            std::memcpy(&stVol, rawSt + 4, sizeof(stVol));
                        }
                    }
                    char rbuf[200];
                    std::snprintf(
                        rbuf,
                        sizeof(rbuf),
                        "RESUMED BG AudioOut u=0x%X port=%d h=0x%08X outRc=0x%08X stOut=0x%X ch=%u stVol=%d peak=%d",
                        static_cast<unsigned>(activeUserId_.load(std::memory_order_relaxed)),
                        activePortType_.load(std::memory_order_relaxed),
                        static_cast<unsigned>(outHandle_),
                        static_cast<unsigned>(outRc),
                        static_cast<unsigned>(stOut),
                        static_cast<unsigned>(stCh),
                        static_cast<int>(stVol),
                        grainPeak);
                    PSC_LOG_INFO("AUD", rbuf);
                }

                if (outRc < 0) {
                    ++consecutiveOutErrs;
                    if (consecutiveOutErrs >= 10u) {
                        outHealth_.store(OutputHealth::Failed, std::memory_order_release);
                    }
                } else {
                    consecutiveOutErrs = 0;
                    reopenBackoffMs = 500u;
                    outHealth_.store(OutputHealth::Healthy, std::memory_order_release);
                    playbackProgress_.fetch_add(1, std::memory_order_relaxed);
                    if (hasVoice) {
                        playbackFramesPlayed_.fetch_add(static_cast<uint64_t>(grainFrames), std::memory_order_relaxed);
                        creditRelayFrames(poppedRelayGen, static_cast<uint64_t>(grainFrames));
                    }
                }
                const uint64_t snapNowUs = nowAudioUs();
                if (snapNowUs >= nextDiagUpdateUs) {
                    nextDiagUpdateUs = snapNowUs + 200000ULL;
                    publishDiagSnapshot(true);
                }

                const bool firstNonZero = (grainPeak > 0 && voiceGrains == 1);
                const bool periodic = (voiceGrains > 0 && (voiceGrains % 1000ULL) == 0ULL && grainPeak > 0);
                const bool newErr = (outRc < 0 && outRc != lastOutRc);
                if (firstNonZero || periodic || newErr) {
                    char buf[160];
                    std::snprintf(
                        buf,
                        sizeof(buf),
                        "playback stats: handle=0x%08X voice=%llu empty=%llu peak=%d outRc=0x%08X",
                        static_cast<unsigned>(outHandle_),
                        static_cast<unsigned long long>(voiceGrains),
                        static_cast<unsigned long long>(emptyGrains),
                        periodMaxPeak,
                        static_cast<unsigned>(outRc));
                    PSC_LOG_INFO("AUD", buf);
                    periodMaxPeak = 0;
                }
                lastOutRc = outRc;
                const bool immediateResumeReopen = (outRc < 0 && applyResumeFade == false && consecutiveOutErrs == 1u &&
                                                    lastStateOutput_.load(std::memory_order_relaxed) == 0);
                if ((outRc < 0 && (consecutiveOutErrs >= 10u || immediateResumeReopen)) &&
                    hasHwOutClose() && hasHwOutOpen()) {
                    // Schedule non-blocking reopen on next iteration so externalSink_ never stalls (AUD-3 / AUD-4).
                    PSC_LOG_WARN("AUD", "Scheduling AudioOut reopen after output error rc=" + std::to_string(outRc));
                    hwOutClose(outHandle_);
                    outHandle_ = -1;
                    spkOpen_.store(false, std::memory_order_relaxed);
                    outRouted_.store(false, std::memory_order_release);
                    outHealth_.store(OutputHealth::Failed, std::memory_order_release);
                    needsHandleProbe = false;
                    bgmRecoveryRound = 0;
                    nextReopenUs = nowAudioUs() + 50000ULL;
                    publishDiagSnapshot(false);
                }
            } else {
                outHealth_.store(OutputHealth::Failed, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        } else {
            if (logNextHwResume) {
                logNextHwResume = false;
                PSC_LOG_INFO("AUD", "RESUMED BG AudioOut (host) peak=" + std::to_string(grainPeak));
            }
            outHealth_.store(OutputHealth::Healthy, std::memory_order_release);
            playbackProgress_.fetch_add(1, std::memory_order_relaxed);
            if (hasVoice) {
                playbackFramesPlayed_.fetch_add(static_cast<uint64_t>(grainFrames), std::memory_order_relaxed);
                creditRelayFrames(poppedRelayGen, static_cast<uint64_t>(grainFrames));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

bool Ps4Audio::waitForOutputReady(int timeoutMs) {
    const int clampedMs = std::max(0, timeoutMs);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(clampedMs);
    while (running_.load(std::memory_order_acquire)) {
        const OutputHealth h = outHealth_.load(std::memory_order_acquire);
        if (h == OutputHealth::Healthy) {
            return true;
        }
        if (h == OutputHealth::Failed) {
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return outHealth_.load(std::memory_order_acquire) == OutputHealth::Healthy;
}

}  // namespace pscordia
