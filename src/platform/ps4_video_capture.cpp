#include "pscordia/platform/ps4_video_capture.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef __PS4__
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>
#endif

namespace pscordia {

namespace {

constexpr size_t kMaxAccumBytes = 512u * 1024u;

int64_t nowCaptureMs() {
#ifdef __PS4__
    struct timespec ts {};
    if (clock_gettime(4 /* FreeBSD/Orbis CLOCK_MONOTONIC */, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec / 1000000L);
    }
#endif
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

const char* describeAvcapError(uint32_t rc) {
    switch (rc) {
        case 0x80a70001u: return "EINVAL: invalid Avcap parameter or state";
        case 0x80a70004u: return "ERESET: encoder reset";
        case 0x80a70008u: return "EBUSY: capture busy";
        case 0x80a70009u: return "EINTR: interrupted";
        case 0x80a7000au: return "UNCONFIRMED_0x80A7000A (pending PS4 trace)";
        default:          return "unknown Avcap error";
    }
}

uint32_t avcapProfileForHeight(int height) {
    if (height <= 360) return 17u;   // 360p60
    if (height <= 540) return 18u;   // 540p60
    if (height <= 720) return 19u;   // 720p60
    return 20u;                      // 1080p60 (PS4 Pro NeoMode)
}

void buildAvcapVideoRequest(uint32_t req[66], int height, int bitrateKbps) {
    std::memset(req, 0, 0x108);
    // Retail PS4 libSceAvcap (RemotePlay usage 0) uses 60fps profiles 17..20.
    // Exact cause of 0x80a7000a on PS4 hardware remains unconfirmed pending trace (M4).
    const uint32_t profile = avcapProfileForHeight(height);
    const uint32_t f = 60u;
    const uint32_t bitrate = static_cast<uint32_t>(std::max(1000, std::min(15000, bitrateKbps))) * 1000u;
    const uint32_t kbps = bitrate / 1000u;

    req[0x04 / 4] = 0u;  // RemotePlay usage 0
    req[0x08 / 4] = profile;
    req[0x0c / 4] = profile;
    req[0x10 / 4] = static_cast<uint32_t>(static_cast<float>(bitrate) / 1.1f);
    req[0x14 / 4] = bitrate;
    req[0x18 / 4] = 0x44u;
    req[0x1c / 4] = f;
    req[0x24 / 4] = 1u;
    req[0x30 / 4] = 9u;
    req[0x34 / 4] = bitrate / 8u / f;
    req[0x38 / 4] = 35u;
    req[0x3c / 4] = 51u;
    req[0x40 / 4] = static_cast<uint32_t>(static_cast<double>(kbps) * 0.262 + 1129.9);
    req[0x44 / 4] = static_cast<uint32_t>(static_cast<double>(kbps) * 0.2103 + 554.98);
    req[0x48 / 4] = bitrate / 8u / f;
    req[0x4c / 4] = (profile == 20u) ? 20u : 25u;
    req[0x50 / 4] = bitrate / f;
    req[0x54 / 4] = f;
}

bool hasAnnexBStartCode(const uint8_t* p, size_t len) {
    if (len >= 3 && p[0] == 0 && p[1] == 0 && p[2] == 1) {
        return true;
    }
    if (len >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) {
        return true;
    }
    return false;
}

void appendAnnexBUnit(std::vector<uint8_t>& out, const uint8_t* data, size_t len) {
    if (!data || len == 0) {
        return;
    }
    if (!hasAnnexBStartCode(data, len)) {
        static constexpr uint8_t kStartCode[4] { 0x00, 0x00, 0x00, 0x01 };
        out.insert(out.end(), kStartCode, kStartCode + 4);
    }
    out.insert(out.end(), data, data + len);
}

struct NalRange {
    size_t start;   // offset of NAL header byte (after start code)
    size_t len;     // length excluding start code
};

void splitAnnexBNals(const uint8_t* buf, size_t len, std::vector<NalRange>& out) {
    out.clear();
    if (!buf || len == 0) {
        return;
    }
    if (!hasAnnexBStartCode(buf, len)) {
        out.push_back(NalRange{0, len});
        return;
    }

    size_t i = 0;
    size_t curStart = 0;
    bool inNal = false;
    while (i + 2 < len) {
        size_t scLen = 0;
        if (i + 3 < len && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
            scLen = 4;
        } else if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            scLen = 3;
        }
        if (scLen > 0) {
            if (inNal && i > curStart) {
                out.push_back(NalRange{curStart, i - curStart});
            }
            i += scLen;
            curStart = i;
            inNal = true;
        } else {
            ++i;
        }
    }
    if (inNal && len > curStart) {
        out.push_back(NalRange{curStart, len - curStart});
    }
}

void scanH264Nals(const uint8_t* buf,
                  size_t len,
                  bool& hasIdr,
                  bool& hasSps,
                  bool& hasPps,
                  std::vector<uint8_t>* cacheSps = nullptr,
                  std::vector<uint8_t>* cachePps = nullptr) {
    hasIdr = false;
    hasSps = false;
    hasPps = false;
    if (!buf || len == 0) {
        return;
    }

    std::vector<NalRange> nals;
    splitAnnexBNals(buf, len, nals);
    for (const auto& nr : nals) {
        if (nr.len == 0) continue;
        const uint8_t* nal = buf + nr.start;
        const uint8_t t = nal[0] & 0x1Fu;
        if (t == 5) {
            hasIdr = true;
        } else if (t == 7) {
            hasSps = true;
            if (cacheSps && nr.len <= 128) {
                cacheSps->assign(nal, nal + nr.len);
            }
        } else if (t == 8) {
            hasPps = true;
            if (cachePps && nr.len <= 128) {
                cachePps->assign(nal, nal + nr.len);
            }
        }
    }
}

void emitNormalizedAccessUnit(const uint8_t* data,
                              size_t len,
                              std::vector<uint8_t>& cachedSps,
                              std::vector<uint8_t>& cachedPps,
                              std::vector<uint8_t>& scratch,
                              const H264FrameCallback& cb,
                              uint64_t pts90k,
                              bool& outHasIdr,
                              bool& outHasSps,
                              bool& outHasPps) {
    outHasIdr = false;
    outHasSps = false;
    outHasPps = false;
    if (!data || len == 0 || !cb) {
        return;
    }
    scanH264Nals(data, len, outHasIdr, outHasSps, outHasPps, &cachedSps, &cachedPps);

    scratch.clear();
    if (outHasIdr) {
        // Strictly emit SPS -> PPS -> remaining NALs (never prepend PPS before an in-AU SPS) (M5).
        std::vector<NalRange> nals;
        splitAnnexBNals(data, len, nals);
        if (outHasSps) {
            for (const auto& nr : nals) {
                if (nr.len > 0 && (data[nr.start] & 0x1Fu) == 7) {
                    appendAnnexBUnit(scratch, data + nr.start, nr.len);
                }
            }
        } else if (!cachedSps.empty()) {
            appendAnnexBUnit(scratch, cachedSps.data(), cachedSps.size());
            outHasSps = true;
        }
        if (outHasPps) {
            for (const auto& nr : nals) {
                if (nr.len > 0 && (data[nr.start] & 0x1Fu) == 8) {
                    appendAnnexBUnit(scratch, data + nr.start, nr.len);
                }
            }
        } else if (!cachedPps.empty()) {
            appendAnnexBUnit(scratch, cachedPps.data(), cachedPps.size());
            outHasPps = true;
        }
        for (const auto& nr : nals) {
            if (nr.len == 0) continue;
            const uint8_t t = data[nr.start] & 0x1Fu;
            if (t == 7 || t == 8) continue;
            appendAnnexBUnit(scratch, data + nr.start, nr.len);
        }
    } else {
        appendAnnexBUnit(scratch, data, len);
    }

    if (!scratch.empty()) {
        cb(scratch.data(), scratch.size(), outHasIdr, pts90k);
    }
}

struct ParsedHttpUrl {
    std::string host;
    uint16_t port = 80;
    std::string path = "/";
};

bool parseHttpUrl(const std::string& url, ParsedHttpUrl& out) {
    static constexpr const char* kPrefix = "http://";
    if (url.rfind(kPrefix, 0) != 0) {
        return false;
    }
    const std::string rest = url.substr(std::strlen(kPrefix));
    if (rest.empty()) {
        return false;
    }
    const size_t slashPos = rest.find('/');
    const std::string authority = (slashPos == std::string::npos) ? rest : rest.substr(0, slashPos);
    out.path = (slashPos == std::string::npos) ? "/" : rest.substr(slashPos);
    if (authority.empty()) {
        return false;
    }
    const size_t colonPos = authority.rfind(':');
    if (colonPos != std::string::npos) {
        out.host = authority.substr(0, colonPos);
        const long p = std::strtol(authority.substr(colonPos + 1).c_str(), nullptr, 10);
        if (p <= 0 || p > 65535) {
            return false;
        }
        out.port = static_cast<uint16_t>(p);
    } else {
        out.host = authority;
        out.port = 80;
    }
    return !out.host.empty();
}

int connectWithTimeout(const std::string& host, uint16_t port, int timeoutMs) {
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        addrinfo hints {};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        const std::string portStr = std::to_string(port);
        if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
            return -1;
        }
        std::memcpy(&addr, res->ai_addr, std::min<size_t>(sizeof(addr), res->ai_addrlen));
        freeaddrinfo(res);
    }

    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc < 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return -1;
        }
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        timeval tv {};
        tv.tv_sec = timeoutMs / 1000;
        tv.tv_usec = (timeoutMs % 1000) * 1000;
        rc = select(fd + 1, nullptr, &wfds, nullptr, &tv);
        if (rc <= 0) {
            close(fd);
            return -1;
        }
        int soErr = 0;
        socklen_t soLen = sizeof(soErr);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &soLen) < 0 || soErr != 0) {
            close(fd);
            return -1;
        }
    }

    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags);
    }
    timeval rtv { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
    return fd;
}

bool containsCaseInsensitive(const std::string& haystack, const char* needle) {
    const size_t nlen = std::strlen(needle);
    if (nlen == 0 || haystack.size() < nlen) {
        return false;
    }
    for (size_t i = 0; i + nlen <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < nlen; ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

}  // namespace

Ps4VideoCapture::~Ps4VideoCapture() {
    stop();
}

bool Ps4VideoCapture::start(int width,
                            int height,
                            int fps,
                            int bitrateKbps,
                            H264FrameCallback cb,
                            CaptureErrorCallback onError,
                            const std::string& externalSourceUrl,
                            CaptureReadyCallback onReady,
                            CaptureEndedCallback onEnded) {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    if (running_.load(std::memory_order_relaxed)) {
        return true;
    }
    // Always reap a finished worker thread before restarting after a failure (A6).
    if (worker_.joinable()) {
        worker_.join();
    }
    width_ = width > 0 ? width : 1280;
    height_ = height > 0 ? height : 720;
    fps_ = std::max(15, std::min(60, fps));
    bitrateKbps_ = std::max(1000, std::min(15000, bitrateKbps));
    externalSourceUrl_ = externalSourceUrl;
    callback_ = std::move(cb);
    errorCb_ = std::move(onError);
    readyCb_ = std::move(onReady);
    endedCb_ = std::move(onEnded);
    keyframeRequested_.store(true, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> mk(metaMutex_);
        backendName_ = "starting";
        lastAvcapError_.clear();
    }
    running_.store(true, std::memory_order_release);

    if (!worker_.start([this]() { captureLoop(); }, 512u * 1024u)) {
        running_.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> mk(metaMutex_);
        backendName_ = "error";
        return false;
    }
    return true;
}

void Ps4VideoCapture::stop() {
    std::lock_guard<std::mutex> life(lifecycleMutex_);
    running_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.join();
    }
}

void Ps4VideoCapture::requestKeyframe() {
    keyframeRequested_.store(true, std::memory_order_relaxed);
}

std::string Ps4VideoCapture::backendName() const {
    std::lock_guard<std::mutex> mk(metaMutex_);
    return backendName_;
}

void Ps4VideoCapture::captureLoop() {
    auto notifyEnded = [&](CaptureEndReason reason, const std::string& detail) {
        running_.store(false, std::memory_order_release);
        if (endedCb_) {
            endedCb_(reason, detail);
        } else if (reason != CaptureEndReason::Cancelled && reason != CaptureEndReason::Eof && errorCb_) {
            errorCb_(detail);
        }
    };

    const bool hasCustomMpegTs = (externalSourceUrl_.rfind("mpegts://", 0) == 0);
    if (hasCustomMpegTs) {
        std::string rest = externalSourceUrl_.substr(9);
        const size_t slash = rest.find('/');
        if (slash != std::string::npos) rest = rest.substr(0, slash);
        std::string host = "127.0.0.1";
        uint16_t port = 5900;
        const size_t colon = rest.rfind(':');
        if (colon != std::string::npos) {
            const std::string h = rest.substr(0, colon);
            const std::string p = rest.substr(colon + 1);
            if (!h.empty()) host = h;
            const unsigned long pv = std::strtoul(p.c_str(), nullptr, 10);
            if (pv >= 1 && pv <= 65535) port = static_cast<uint16_t>(pv);
        } else if (!rest.empty()) {
            host = rest;
        }
        const CaptureRunOutcome out = runMpegTsFallback(host, port);
        if (out.announcedReady) {
            notifyEnded(out.reason, out.detail);
            return;
        }
        if (running_.load(std::memory_order_relaxed) && out.reason != CaptureEndReason::Cancelled) {
            const std::string msg = "Go Live could not connect to MPEG-TS source: " + externalSourceUrl_ +
                                    (out.detail.empty() ? "" : (" (" + out.detail + ")"));
            PSC_LOG_ERROR("VCAP", msg);
            if (errorCb_) {
                errorCb_(msg);
            }
            notifyEnded(out.reason, msg);
            return;
        }
        notifyEnded(CaptureEndReason::Cancelled, "cancelled");
        return;
    }

    const bool hasCustomHttp = (externalSourceUrl_.rfind("http://", 0) == 0);
    if (hasCustomHttp) {
        const CaptureRunOutcome out = runHttpAnnexBFallback();
        if (out.announcedReady) {
            notifyEnded(out.reason, out.detail);
            return;
        }
        if (running_.load(std::memory_order_relaxed) && out.reason != CaptureEndReason::Cancelled) {
            const std::string msg = "Go Live could not connect to external H.264 source: " + externalSourceUrl_ +
                                    (out.detail.empty() ? "" : (" (" + out.detail + ")"));
            PSC_LOG_ERROR("VCAP", msg);
            if (errorCb_) {
                errorCb_(msg);
            }
            notifyEnded(out.reason, msg);
            return;
        }
        notifyEnded(CaptureEndReason::Cancelled, "cancelled");
        return;
    }

    {
        const CaptureRunOutcome out = runAvcapBackend();
        if (out.announcedReady) {
            notifyEnded(out.reason, out.detail);
            return;
        }
        if (!running_.load(std::memory_order_relaxed)) {
            notifyEnded(CaptureEndReason::Cancelled, "cancelled");
            return;
        }
    }
    {
        const CaptureRunOutcome out = runHttpAnnexBFallback();
        if (out.announcedReady) {
            notifyEnded(out.reason, out.detail);
            return;
        }
        if (!running_.load(std::memory_order_relaxed)) {
            notifyEnded(CaptureEndReason::Cancelled, "cancelled");
            return;
        }
    }
    {
        const CaptureRunOutcome out = runMpegTsFallback();
        if (out.announcedReady) {
            notifyEnded(out.reason, out.detail);
            return;
        }
        if (!running_.load(std::memory_order_relaxed)) {
            notifyEnded(CaptureEndReason::Cancelled, "cancelled");
            return;
        }
    }

    std::string avErr;
    {
        std::lock_guard<std::mutex> mk(metaMutex_);
        avErr = lastAvcapError_;
    }
    const std::string detail = avErr.empty() ? "" : (" [" + avErr + "]");
    const std::string msg = "Go Live could not start capture" + detail +
        " — update/reboot PSCD00002 or provide local H.264 on :8080/video.h264 or MPEG-TS :5900";
    PSC_LOG_ERROR("VCAP", msg);
    if (errorCb_) {
        errorCb_(msg);
    }
    notifyEnded(CaptureEndReason::Error, msg);
}

Ps4VideoCapture::CaptureRunOutcome Ps4VideoCapture::runAvcapBackend() {
#ifndef __PS4__
    lastAvcapError_ = "Avcap unavailable on non-PS4 host";
    return CaptureRunOutcome{false, CaptureEndReason::Error, lastAvcapError_};
#else
    using InitFn = int (*)(void);
    using TermFn = int (*)(void);
    using OpenVideoExFn = int (*)(void**, const void*);
    using StartFn = int (*)(void*);
    using StopFn = int (*)(void*);
    using CloseFn = int (*)(void*);
    using GetInfoFn = int (*)(void*, unsigned, void*, size_t);
    using ReadVideoFn = int (*)(void*, void*, size_t, void*, int);
    using SetInfoFn = int (*)(void*, unsigned, const void*, size_t);
    using HasNeoModeFn = int (*)(void);

    auto probeNeoMode = [&]() -> bool {
        static constexpr int32_t kHandles[] = { 0x2001, 1, 2 };
        for (int32_t h : kHandles) {
            void* sym = nullptr;
            if (sceKernelDlsym(h, "sceKernelHasNeoMode", &sym) >= 0 && sym) {
                auto fn = reinterpret_cast<HasNeoModeFn>(sym);
                const int neo = fn();
                PSC_LOG_INFO("VCAP", "sceKernelHasNeoMode()=" + std::to_string(neo));
                return neo != 0;
            }
        }
        PSC_LOG_INFO("VCAP", "sceKernelHasNeoMode unresolved; assuming base/Slim PS4");
        return false;
    };

    auto findLoadedAvcapModule = [&]() -> int32_t {
        OrbisKernelModule mods[256] {};
        size_t modCount = 0;
        if (sceKernelGetModuleList(mods, 256, &modCount) < 0) {
            return -1;
        }
        if (modCount > 256) modCount = 256;
        for (size_t i = 0; i < modCount; ++i) {
            OrbisKernelModuleInfo mi {};
            mi.size = sizeof(mi);
            if (sceKernelGetModuleInfo(mods[i], &mi) == 0) {
                if (std::strstr(mi.name, "Avcap") != nullptr ||
                    std::strstr(mi.name, "avcap") != nullptr) {
                    PSC_LOG_INFO("VCAP", std::string("Found loaded module: ") + mi.name +
                                 " handle=" + std::to_string(mods[i]));
                    return static_cast<int32_t>(mods[i]);
                }
            }
        }
        return -1;
    };

    const char* sb = sceKernelGetFsSandboxRandomWord();

    // Preload libSceIpmi so libSceAvcap's SceAvCaptureIpc client dependency is resolved.
    {
        std::vector<std::string> ipmiCandidates;
        if (sb && sb[0] != '\0') {
            ipmiCandidates.push_back(std::string("/") + sb + "/common/lib/libSceIpmi.sprx");
        }
        ipmiCandidates.push_back("/system/common/lib/libSceIpmi.sprx");
        ipmiCandidates.push_back("libSceIpmi.sprx");
        for (const auto& ipmiPath : ipmiCandidates) {
            const int32_t rc = static_cast<int32_t>(
                sceKernelLoadStartModule(ipmiPath.c_str(), 0, nullptr, 0, nullptr, nullptr));
            if (rc >= 0) {
                PSC_LOG_INFO("VCAP", "Preloaded " + ipmiPath + " mod=" + std::to_string(rc));
                break;
            }
        }
    }

    const uint32_t sysRc = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AV_CAPTURE);
    {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "LoadModuleInternal(AV_CAPTURE)=0x%08X inSandbox=%d",
                      static_cast<unsigned>(sysRc), sceKernelIsInSandbox());
        PSC_LOG_INFO("VCAP", buf);
    }

    int32_t mod = findLoadedAvcapModule();
    int32_t lastLoadRc = static_cast<int32_t>(sysRc);

    if (mod < 0) {
        std::vector<std::string> candidates;
        if (sb && sb[0] != '\0') {
            const std::string pfx = std::string("/") + sb;
            candidates.push_back(pfx + "/priv/lib/libSceAvcap.sprx");
            candidates.push_back(pfx + "/priv/lib/libSceAvcap2.sprx");
            candidates.push_back(pfx + "/common/lib/libSceAvcap.sprx");
            candidates.push_back(pfx + "/common/lib/libSceAvcap2.sprx");
        }
        candidates.push_back("/system/priv/lib/libSceAvcap.sprx");
        candidates.push_back("/system/priv/lib/libSceAvcap2.sprx");
        candidates.push_back("/system/common/lib/libSceAvcap.sprx");
        candidates.push_back("/system/common/lib/libSceAvcap2.sprx");
        candidates.push_back("libSceAvcap.sprx");
        candidates.push_back("libSceAvcap2.sprx");

        for (const auto& path : candidates) {
            const int32_t rc = static_cast<int32_t>(
                sceKernelLoadStartModule(path.c_str(), 0, nullptr, 0, nullptr, nullptr));
            if (rc >= 0) {
                mod = rc;
                PSC_LOG_INFO("VCAP", "Loaded " + path + " mod=" + std::to_string(mod));
                break;
            }
            lastLoadRc = rc;
        }
    }

    if (mod < 0) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "libSceAvcap load failed rc=0x%08X (inSandbox=%d)",
                      static_cast<unsigned>(lastLoadRc), sceKernelIsInSandbox());
        lastAvcapError_ = buf;
        PSC_LOG_WARN("VCAP", buf);
        return CaptureRunOutcome{false, CaptureEndReason::Error, lastAvcapError_};
    }

    auto resolveSym = [&](const char* name) -> void* {
        void* addr = nullptr;
        sceKernelDlsym(mod, name, &addr);
        return addr;
    };

    auto fnInit = reinterpret_cast<InitFn>(resolveSym("sceVshAvcapInit"));
    auto fnTerm = reinterpret_cast<TermFn>(resolveSym("sceVshAvcapTerm"));
    auto fnOpen = reinterpret_cast<OpenVideoExFn>(resolveSym("sceVshAvcapOpenVideoEx"));
    auto fnStart = reinterpret_cast<StartFn>(resolveSym("sceVshAvcapStart"));
    auto fnStop = reinterpret_cast<StopFn>(resolveSym("sceVshAvcapStop"));
    auto fnClose = reinterpret_cast<CloseFn>(resolveSym("sceVshAvcapClose"));
    auto fnGetInfo = reinterpret_cast<GetInfoFn>(resolveSym("sceVshAvcapGetInfo"));
    auto fnRead = reinterpret_cast<ReadVideoFn>(resolveSym("sceVshAvcapReadVideo"));
    auto fnSetInfo = reinterpret_cast<SetInfoFn>(resolveSym("sceVshAvcapSetInfo"));

    if (!fnInit || !fnTerm || !fnOpen || !fnStart || !fnStop || !fnClose || !fnGetInfo || !fnRead || !fnSetInfo) {
        char buf[180];
        std::snprintf(buf, sizeof(buf),
                      "Missing sceVshAvcap exports (init=%d open=%d start=%d read=%d getInfo=%d setInfo=%d)",
                      fnInit != nullptr, fnOpen != nullptr, fnStart != nullptr,
                      fnRead != nullptr, fnGetInfo != nullptr, fnSetInfo != nullptr);
        lastAvcapError_ = buf;
        PSC_LOG_WARN("VCAP", buf);
        return CaptureRunOutcome{false, CaptureEndReason::Error, lastAvcapError_};
    }

    const int initRc = fnInit();
    if (initRc < 0) {
        const uint32_t u = static_cast<uint32_t>(initRc);
        char buf[180];
        std::snprintf(buf, sizeof(buf), "sceVshAvcapInit failed rc=0x%08X (%s)",
                      static_cast<unsigned>(u), describeAvcapError(u));
        lastAvcapError_ = buf;
        PSC_LOG_WARN("VCAP", buf);
        return CaptureRunOutcome{false, CaptureEndReason::Error, lastAvcapError_};
    }

    int activeW = width_;
    int activeH = height_;
    const int activeFps = 60;
    if (activeH >= 1080 && !probeNeoMode()) {
        PSC_LOG_INFO("VCAP", "1080p requested on non-Pro PS4; clamping to 1280x720@60");
        activeW = 1280;
        activeH = 720;
    }

    uint32_t req[66] {};
    void* avHandle = nullptr;
    int openRc = -1;
    std::string attemptLog;
    const int pidVal = static_cast<int>(getpid());
    const int sandboxVal = sceKernelIsInSandbox();

    auto tryOpenProfile = [&](int w, int h) -> bool {
        buildAvcapVideoRequest(req, h, bitrateKbps_);
        const uint32_t prof = avcapProfileForHeight(h);
        {
            char bbuf[180];
            std::snprintf(bbuf, sizeof(bbuf),
                          "OpenVideoEx try pid=%d sandbox=%d profile=%u (%dx%d@60) bitrateKbps=%d",
                          pidVal, sandboxVal, static_cast<unsigned>(prof), w, h, bitrateKbps_);
            PSC_LOG_INFO("VCAP", bbuf);
        }
        const int64_t openDeadline = nowCaptureMs() + 1500;
        int busyRetries = 0;
        while (running_.load(std::memory_order_relaxed)) {
            avHandle = nullptr;
            openRc = fnOpen(&avHandle, req);
            const uint32_t uRc = static_cast<uint32_t>(openRc);
            const bool validHandle = (openRc >= 0 && avHandle != nullptr);
            const bool isBusyRetry = (uRc == 0x80a70008u && !validHandle);
            const bool willRetry = isBusyRetry && (nowCaptureMs() < openDeadline);
            if (!willRetry || busyRetries == 0) {
                char abuf[220];
                std::snprintf(abuf, sizeof(abuf),
                              "OpenVideoEx result pid=%d profile=%u (%dx%d@60) rc=0x%08X (%s) handleValid=%d busyRetries=%d",
                              pidVal, static_cast<unsigned>(prof), w, h,
                              static_cast<unsigned>(uRc), describeAvcapError(uRc), validHandle ? 1 : 0, busyRetries);
                PSC_LOG_INFO("VCAP", abuf);
            }
            if (validHandle) {
                activeW = w;
                activeH = h;
                return true;
            }
            if (!willRetry) {
                char entry[96];
                std::snprintf(entry, sizeof(entry), "%dp60(p%u)=0x%08X",
                              h, static_cast<unsigned>(prof), static_cast<unsigned>(uRc));
                if (!attemptLog.empty()) attemptLog += "; ";
                attemptLog += entry;
                break;
            }
            ++busyRetries;
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
        if (!running_.load(std::memory_order_relaxed)) {
            if (!attemptLog.empty()) attemptLog += "; ";
            attemptLog += std::to_string(h) + "p60=cancelled";
        }
        return false;
    };

    const int requestedH = activeH;
    bool opened = tryOpenProfile(activeW, requestedH);
    if (!opened && requestedH > 720 && running_.load(std::memory_order_relaxed)) {
        PSC_LOG_WARN("VCAP", "Falling back to 720p60 after " + attemptLog);
        opened = tryOpenProfile(1280, 720);
    }
    if (!opened && static_cast<uint32_t>(openRc) != 0x80a70008u && requestedH > 540 &&
        running_.load(std::memory_order_relaxed)) {
        PSC_LOG_WARN("VCAP", "Falling back to 540p60 after " + attemptLog);
        opened = tryOpenProfile(960, 540);
    }

    if (!opened || !avHandle) {
        const std::string summary = "stage=OpenVideoEx failed [" +
            (attemptLog.empty() ? std::string("cancelled") : attemptLog) + "]";
        lastAvcapError_ = summary;
        PSC_LOG_WARN("VCAP", summary);
        fnTerm();
        return CaptureRunOutcome{false, CaptureEndReason::Error, lastAvcapError_};
    }

    uint8_t sps[128] {};
    uint8_t pps[128] {};
    int spsLen = 0;
    int ppsLen = 0;
    const int64_t infoDeadline = nowCaptureMs() + 1500;
    while (running_.load(std::memory_order_relaxed) && nowCaptureMs() < infoDeadline) {
        if (spsLen <= 0) {
            spsLen = fnGetInfo(avHandle, 1, sps, sizeof(sps));
        }
        if (ppsLen <= 0) {
            ppsLen = fnGetInfo(avHandle, 2, pps, sizeof(pps));
        }
        if (spsLen > 0 && ppsLen > 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    std::vector<uint8_t> cachedSps;
    std::vector<uint8_t> cachedPps;
    if (spsLen > 0 && spsLen <= static_cast<int>(sizeof(sps))) {
        cachedSps.assign(sps, sps + spsLen);
    }
    if (ppsLen > 0 && ppsLen <= static_cast<int>(sizeof(pps))) {
        cachedPps.assign(pps, pps + ppsLen);
    }

    const int startRc = fnStart(avHandle);
    if (startRc < 0) {
        const uint32_t u = static_cast<uint32_t>(startRc);
        char buf[180];
        std::snprintf(buf, sizeof(buf), "stage=Start failed rc=0x%08X (%s)",
                      static_cast<unsigned>(u), describeAvcapError(u));
        lastAvcapError_ = buf;
        PSC_LOG_WARN("VCAP", buf);
        fnClose(avHandle);
        fnTerm();
        return CaptureRunOutcome{false, CaptureEndReason::Error, lastAvcapError_};
    }

    {
        std::lock_guard<std::mutex> mk(metaMutex_);
        backendName_ = "libSceAvcap";
    }
    PSC_LOG_INFO("VCAP", "libSceAvcap started (" + std::to_string(activeW) + "x" +
                 std::to_string(activeH) + " @ " + std::to_string(activeFps) +
                 "fps, sps=" + std::to_string(cachedSps.size()) +
                 ", pps=" + std::to_string(cachedPps.size()) + ")");

    std::vector<uint8_t> pktBuf(kMaxAccumBytes);
    std::vector<uint8_t> annexB;
    annexB.reserve(256u * 1024u);
    uint8_t info[0x40] {};
    uint64_t frameCounter = 0;
    uint32_t readErrLogs = 0;
    uint32_t consecutiveErrs = 0;
    bool announcedReady = false;
    CaptureEndReason endReason = CaptureEndReason::Cancelled;
    int64_t firstFrameMs = 0;
    uint64_t prevPts90k = 0;
    const int64_t openMs = nowCaptureMs();
    int64_t lastFrameMs = openMs;

    while (running_.load(std::memory_order_relaxed)) {
        if (keyframeRequested_.exchange(false, std::memory_order_relaxed)) {
            fnSetInfo(avHandle, 3, nullptr, 0);
        }

        const int rc = fnRead(avHandle, pktBuf.data(), pktBuf.size(), info, 1);
        if (rc > 0 && static_cast<size_t>(rc) <= pktBuf.size()) {
            consecutiveErrs = 0;
            bool hasIdr = false;
            bool hasSps = false;
            bool hasPps = false;
            scanH264Nals(pktBuf.data(), static_cast<size_t>(rc), hasIdr, hasSps, hasPps, &cachedSps, &cachedPps);

            // Gate Go Live readiness on first valid IDR + SPS + PPS (A7).
            if (!announcedReady) {
                if (!(hasIdr && (hasSps || !cachedSps.empty()) && (hasPps || !cachedPps.empty()))) {
                    fnSetInfo(avHandle, 3, nullptr, 0);
                    if ((nowCaptureMs() - openMs) > 3500) {
                        lastAvcapError_ = "stage=ReadVideo timed out waiting for first Avcap IDR+SPS+PPS";
                        endReason = CaptureEndReason::Stalled;
                        break;
                    }
                    continue;
                }
                announcedReady = true;
                firstFrameMs = nowCaptureMs();
                if (readyCb_) {
                    readyCb_("libSceAvcap", activeW, activeH, activeFps);
                }
            }

            ++frameCounter;
            lastFrameMs = nowCaptureMs();

            uint64_t pts90k = static_cast<uint64_t>(std::max<int64_t>(0, lastFrameMs - firstFrameMs)) * 90ULL;
            if (frameCounter > 1 && pts90k <= prevPts90k) {
                pts90k = prevPts90k + 450ULL;
            }
            prevPts90k = pts90k;
            emitNormalizedAccessUnit(
                pktBuf.data(), static_cast<size_t>(rc), cachedSps, cachedPps, annexB, callback_, pts90k, hasIdr, hasSps, hasPps);

            if (frameCounter <= 5) {
                char hexBuf[32] {};
                const size_t nHex = std::min<size_t>(8, annexB.size());
                for (size_t hi = 0; hi < nHex; ++hi) {
                    std::snprintf(hexBuf + hi * 3, sizeof(hexBuf) - hi * 3, "%02X ", annexB[hi]);
                }
                PSC_LOG_INFO("VCAP", "Frame #" + std::to_string(frameCounter) +
                             " raw=" + std::to_string(rc) +
                             " out=" + std::to_string(annexB.size()) +
                             " idr=" + (hasIdr ? "1" : "0") +
                             " sps=" + (hasSps ? "1" : "0") +
                             " pps=" + (hasPps ? "1" : "0") +
                             " head=[" + std::string(hexBuf) + "]");
            }
        } else if (static_cast<uint32_t>(rc) == 0x80a70004u) {
            ++consecutiveErrs;
            fnSetInfo(avHandle, 3, nullptr, 0);
            if (consecutiveErrs >= 30u) {
                lastAvcapError_ = "stage=ReadVideo repeated ERESET (0x80A70004)";
                endReason = CaptureEndReason::Error;
                if (announcedReady && errorCb_) {
                    errorCb_(lastAvcapError_);
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } else if (static_cast<uint32_t>(rc) == 0x80a70009u) {
            // EINTR is a transient interrupt; do not trip persistent-error abort (M4).
            const int64_t nowMs = nowCaptureMs();
            if (!announcedReady && (nowMs - openMs) > 3500) {
                lastAvcapError_ = "stage=ReadVideo EINTR startup timeout";
                endReason = CaptureEndReason::Stalled;
                break;
            }
            if (announcedReady && (nowMs - lastFrameMs) > 5000) {
                lastAvcapError_ = "stage=ReadVideo EINTR stall (>5s without video)";
                endReason = CaptureEndReason::Stalled;
                if (errorCb_) {
                    errorCb_(lastAvcapError_);
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } else {
            if (rc < 0) {
                ++consecutiveErrs;
                if (readErrLogs < 5) {
                    ++readErrLogs;
                    const uint32_t u = static_cast<uint32_t>(rc);
                    char buf[128];
                    std::snprintf(buf, sizeof(buf), "stage=ReadVideo rc=0x%08X (%s)",
                                  static_cast<unsigned>(u), describeAvcapError(u));
                    PSC_LOG_WARN("VCAP", buf);
                }
                if (consecutiveErrs >= 30u) {
                    char buf[128];
                    const uint32_t u = static_cast<uint32_t>(rc);
                    std::snprintf(buf, sizeof(buf), "stage=ReadVideo stopped after 30 errors (last=0x%08X)", static_cast<unsigned>(u));
                    lastAvcapError_ = buf;
                    endReason = CaptureEndReason::Error;
                    if (announcedReady && errorCb_) {
                        errorCb_(lastAvcapError_);
                    }
                    break;
                }
            }
            const int64_t nowMs = nowCaptureMs();
            if (!announcedReady && (nowMs - openMs) > 3500) {
                lastAvcapError_ = "stage=ReadVideo timed out waiting for first Avcap frame";
                endReason = CaptureEndReason::Stalled;
                break;
            }
            if (announcedReady && (nowMs - lastFrameMs) > 5000) {
                lastAvcapError_ = "stage=ReadVideo Avcap stream stalled (>5s without video)";
                endReason = CaptureEndReason::Stalled;
                if (errorCb_) {
                    errorCb_(lastAvcapError_);
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    fnStop(avHandle);
    fnClose(avHandle);
    fnTerm();
    PSC_LOG_INFO("VCAP", "libSceAvcap stopped cleanly");
    return CaptureRunOutcome{announcedReady, endReason, lastAvcapError_};
#endif
}

Ps4VideoCapture::CaptureRunOutcome Ps4VideoCapture::runHttpAnnexBFallback() {
    std::vector<std::string> urls;
    if (externalSourceUrl_.rfind("http://", 0) == 0) {
        urls.push_back(externalSourceUrl_);
    } else {
        urls.push_back("http://127.0.0.1:7520/video.h264");
        urls.push_back("http://127.0.0.1:9999/video.h264");
        urls.push_back("http://127.0.0.1:8080/video.h264");
        urls.push_back("http://127.0.0.1:8888/video.h264");
    }

    int fd = -1;
    ParsedHttpUrl chosen;
    std::string chosenUrl;
    for (const auto& url : urls) {
        if (!running_.load(std::memory_order_relaxed)) {
            return CaptureRunOutcome{false, CaptureEndReason::Cancelled, "cancelled"};
        }
        ParsedHttpUrl parsed;
        if (!parseHttpUrl(url, parsed)) {
            continue;
        }
        const int sock = connectWithTimeout(parsed.host, parsed.port, 1000);
        if (sock < 0) {
            continue;
        }
        const std::string req = "GET " + parsed.path + " HTTP/1.1\r\n"
                                "Host: " + parsed.host + ":" + std::to_string(parsed.port) + "\r\n"
                                "Connection: close\r\n"
                                "User-Agent: PSCordia/1.6\r\n\r\n";
        if (send(sock, req.data(), req.size(), 0) != static_cast<ssize_t>(req.size())) {
            close(sock);
            continue;
        }

        fd = sock;
        chosen = parsed;
        chosenUrl = url;
        break;
    }

    if (fd < 0) {
        return CaptureRunOutcome{false, CaptureEndReason::Error, "connect failed"};
    }

    std::vector<uint8_t> rawBuf;
    rawBuf.reserve(65536);
    uint8_t rxTmp[16384];
    bool headersDone = false;
    bool isChunked = false;
    size_t bodyStart = 0;

    while (!headersDone && running_.load(std::memory_order_relaxed)) {
        const ssize_t n = recv(fd, rxTmp, sizeof(rxTmp), 0);
        if (n <= 0) {
            close(fd);
            return CaptureRunOutcome{false, CaptureEndReason::Error, "HTTP header EOF"};
        }
        rawBuf.insert(rawBuf.end(), rxTmp, rxTmp + n);
        if (rawBuf.size() > 16384) {
            close(fd);
            return CaptureRunOutcome{false, CaptureEndReason::Error, "HTTP header too large"};
        }
        const std::string hdrView(reinterpret_cast<const char*>(rawBuf.data()), rawBuf.size());
        const size_t sep = hdrView.find("\r\n\r\n");
        if (sep != std::string::npos) {
            const std::string headers = hdrView.substr(0, sep);
            const size_t lineEnd = headers.find("\r\n");
            const std::string statusLine = (lineEnd == std::string::npos) ? headers : headers.substr(0, lineEnd);
            if (statusLine.find(" 200") == std::string::npos) {
                PSC_LOG_WARN("VCAP", "HTTP H.264 rejected " + chosenUrl + " status=" + statusLine);
                close(fd);
                return CaptureRunOutcome{false, CaptureEndReason::Error, statusLine};
            }
            isChunked = containsCaseInsensitive(headers, "transfer-encoding: chunked");
            bodyStart = sep + 4;
            headersDone = true;
        }
    }

    if (!headersDone) {
        close(fd);
        return CaptureRunOutcome{false, CaptureEndReason::Cancelled, "cancelled"};
    }

    {
        std::lock_guard<std::mutex> mk(metaMutex_);
        backendName_ = "HTTP H.264";
    }
    PSC_LOG_INFO("VCAP", "Connected to HTTP Annex-B H.264 source: " + chosenUrl +
                 (isChunked ? " (chunked)" : " (raw)"));

    std::vector<uint8_t> byteStream;
    byteStream.reserve(131072);
    std::vector<uint8_t> chunkAccum;
    chunkAccum.reserve(65536);
    std::vector<uint8_t> auBuf;
    auBuf.reserve(131072);
    std::vector<uint8_t> scratch;
    scratch.reserve(131072);
    std::vector<uint8_t> cachedSps;
    std::vector<uint8_t> cachedPps;
    bool auHasVcl = false;
    bool announcedReady = false;
    bool chunkTerminated = false;
    bool chunkMalformed = false;
    uint64_t emittedFrames = 0;
    const uint64_t frameTickStep = static_cast<uint64_t>(90000 / std::max(15, fps_));
    const int64_t openMs = nowCaptureMs();
    int64_t lastValidAuMs = openMs;
    CaptureEndReason endReason = CaptureEndReason::Cancelled;
    std::string endDetail;

    auto flushAu = [&]() {
        if (!auBuf.empty() && auHasVcl) {
            bool hasIdr = false;
            bool hasSps = false;
            bool hasPps = false;
            scanH264Nals(auBuf.data(), auBuf.size(), hasIdr, hasSps, hasPps, &cachedSps, &cachedPps);

            if (!announcedReady) {
                if (hasIdr && (hasSps || !cachedSps.empty()) && (hasPps || !cachedPps.empty())) {
                    announcedReady = true;
                    if (readyCb_) {
                        readyCb_("HTTP H.264", width_, height_, fps_);
                    }
                } else {
                    auBuf.clear();
                    auHasVcl = false;
                    return;
                }
            }

            const uint64_t pts90k = emittedFrames * frameTickStep;
            emitNormalizedAccessUnit(
                auBuf.data(), auBuf.size(), cachedSps, cachedPps, scratch, callback_, pts90k, hasIdr, hasSps, hasPps);
            ++emittedFrames;
            lastValidAuMs = nowCaptureMs();
        }
        auBuf.clear();
        auHasVcl = false;
    };

    auto pushCompleteNal = [&](const uint8_t* nal, size_t nalLen) {
        if (!nal || nalLen == 0) {
            return;
        }
        const uint8_t nalType = nal[0] & 0x1Fu;
        if (nalType == 7 && nalLen <= 128) {
            cachedSps.assign(nal, nal + nalLen);
        } else if (nalType == 8 && nalLen <= 128) {
            cachedPps.assign(nal, nal + nalLen);
        }

        const bool isPrimarySlice = (nalType == 1 || nalType == 5) && nalLen >= 2;
        const bool isNewFrameStart =
            nalType == 9 ||  // AUD
            nalType == 7 ||  // SPS
            nalType == 8 ||  // PPS
            (isPrimarySlice && ((nal[1] & 0x80u) != 0));  // first_mb_in_slice == 0

        if (isNewFrameStart && auHasVcl) {
            flushAu();
        }
        if (auBuf.size() + nalLen + 4 <= kMaxAccumBytes) {
            static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
            auBuf.insert(auBuf.end(), kSc, kSc + 4);
            auBuf.insert(auBuf.end(), nal, nal + nalLen);
            if (isPrimarySlice) {
                auHasVcl = true;
            }
        } else {
            flushAu();
        }
    };

    auto findAnnexBStartCode = [&](const std::vector<uint8_t>& buf, size_t from, size_t& scLen) -> size_t {
        for (size_t i = from; i + 2 < buf.size(); ++i) {
            if (i + 3 < buf.size() && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 && buf[i + 3] == 1) {
                scLen = 4;
                return i;
            }
            if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
                scLen = 3;
                return i;
            }
        }
        scLen = 0;
        return std::string::npos;
    };

    auto drainAnnexBStream = [&](bool flushFinalNal) {
        size_t firstLen = 0;
        size_t firstPos = findAnnexBStartCode(byteStream, 0, firstLen);
        if (firstPos == std::string::npos) {
            if (flushFinalNal || byteStream.size() > kMaxAccumBytes) {
                byteStream.clear();
            } else if (byteStream.size() > 4) {
                byteStream.erase(byteStream.begin(), byteStream.end() - 4);
            }
            return;
        }
        size_t consumed = firstPos;
        while (true) {
            size_t nextLen = 0;
            const size_t nalDataStart = firstPos + firstLen;
            const size_t nextPos = findAnnexBStartCode(byteStream, nalDataStart, nextLen);
            if (nextPos == std::string::npos) {
                if (flushFinalNal && nalDataStart < byteStream.size()) {
                    pushCompleteNal(byteStream.data() + nalDataStart, byteStream.size() - nalDataStart);
                    consumed = byteStream.size();
                }
                break;
            }
            if (nextPos > nalDataStart) {
                pushCompleteNal(byteStream.data() + nalDataStart, nextPos - nalDataStart);
            }
            firstPos = nextPos;
            firstLen = nextLen;
            consumed = firstPos;
        }
        if (consumed > 0) {
            byteStream.erase(byteStream.begin(), byteStream.begin() + static_cast<ptrdiff_t>(consumed));
        }
        if (byteStream.size() > kMaxAccumBytes) {
            byteStream.clear();
        }
    };

    size_t chunkRemaining = 0;
    bool readingTrailers = false;
    size_t trailerBytes = 0;
    auto ingestRawBytes = [&](const uint8_t* ptr, size_t len) {
        if (len == 0 || chunkTerminated || chunkMalformed) return;
        if (!isChunked) {
            byteStream.insert(byteStream.end(), ptr, ptr + len);
            drainAnnexBStream(false);
            return;
        }
        if (chunkAccum.size() + len > kMaxAccumBytes) {
            chunkMalformed = true;
            return;
        }
        chunkAccum.insert(chunkAccum.end(), ptr, ptr + len);
        while (!chunkTerminated && !chunkMalformed) {
            if (readingTrailers) {
                const size_t scanLimit = std::min<size_t>(chunkAccum.size(), 1024u);
                size_t crlf = std::string::npos;
                for (size_t i = 0; i + 1 < scanLimit; ++i) {
                    if (chunkAccum[i] == '\r' && chunkAccum[i + 1] == '\n') {
                        crlf = i;
                        break;
                    }
                }
                if (crlf == std::string::npos) {
                    if (chunkAccum.size() >= 1024u) {
                        chunkMalformed = true;
                    }
                    break;
                }
                chunkAccum.erase(chunkAccum.begin(), chunkAccum.begin() + static_cast<ptrdiff_t>(crlf + 2));
                if (crlf == 0) {
                    readingTrailers = false;
                    chunkTerminated = true;
                    break;
                }
                trailerBytes += crlf + 2;
                if (trailerBytes > 8192u) {
                    chunkMalformed = true;
                    break;
                }
                continue;
            }
            if (chunkRemaining == 0) {
                size_t pos = 0;
                while (pos < chunkAccum.size() && (chunkAccum[pos] == '\r' || chunkAccum[pos] == '\n')) {
                    ++pos;
                }
                if (pos > 0) {
                    chunkAccum.erase(chunkAccum.begin(), chunkAccum.begin() + static_cast<ptrdiff_t>(pos));
                }
                const size_t scanLimit = std::min<size_t>(chunkAccum.size(), 64u);
                size_t crlf = std::string::npos;
                for (size_t i = 0; i + 1 < scanLimit; ++i) {
                    if (chunkAccum[i] == '\r' && chunkAccum[i + 1] == '\n') {
                        crlf = i;
                        break;
                    }
                }
                if (crlf == std::string::npos) {
                    if (chunkAccum.size() >= 64u) {
                        chunkMalformed = true;
                    }
                    break;
                }
                const std::string szLine(reinterpret_cast<const char*>(chunkAccum.data()), crlf);
                if (szLine.empty() || !std::isxdigit(static_cast<unsigned char>(szLine[0]))) {
                    chunkMalformed = true;
                    break;
                }
                char* endPtr = nullptr;
                errno = 0;
                const unsigned long val = std::strtoul(szLine.c_str(), &endPtr, 16);
                if (errno == ERANGE || endPtr == szLine.c_str() || val > kMaxAccumBytes) {
                    chunkMalformed = true;
                    break;
                }
                // RFC 9112: allow optional OWS then end-of-line or ';' chunk extension; reject e.g. "0Z" (A11).
                const char* tail = endPtr;
                while (*tail == ' ' || *tail == '\t') {
                    ++tail;
                }
                if (*tail != '\0' && *tail != ';') {
                    chunkMalformed = true;
                    break;
                }
                chunkAccum.erase(chunkAccum.begin(), chunkAccum.begin() + static_cast<ptrdiff_t>(crlf + 2));
                if (val == 0) {
                    readingTrailers = true;
                    continue;
                }
                chunkRemaining = static_cast<size_t>(val);
            }
            const size_t take = std::min(chunkRemaining, chunkAccum.size());
            if (take == 0) {
                break;
            }
            byteStream.insert(byteStream.end(), chunkAccum.begin(), chunkAccum.begin() + static_cast<ptrdiff_t>(take));
            chunkAccum.erase(chunkAccum.begin(), chunkAccum.begin() + static_cast<ptrdiff_t>(take));
            chunkRemaining -= take;
            drainAnnexBStream(false);
        }
    };

    if (bodyStart < rawBuf.size()) {
        ingestRawBytes(rawBuf.data() + bodyStart, rawBuf.size() - bodyStart);
    }

    bool sawEof = false;
    bool recvError = false;
    while (running_.load(std::memory_order_relaxed) && !chunkTerminated && !chunkMalformed) {
        const ssize_t n = recv(fd, rxTmp, sizeof(rxTmp), 0);
        if (n == 0) {
            sawEof = true;
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                const int64_t nowMs = nowCaptureMs();
                if (!announcedReady && (nowMs - openMs) > 3500) {
                    endReason = CaptureEndReason::Stalled;
                    endDetail = "HTTP source timed out waiting for IDR";
                    break;
                }
                if (announcedReady && (nowMs - lastValidAuMs) > 5000) {
                    endReason = CaptureEndReason::Stalled;
                    endDetail = "HTTP source stalled (>5s without valid video)";
                    break;
                }
                continue;
            }
            recvError = true;
            break;
        }
        ingestRawBytes(rxTmp, static_cast<size_t>(n));
        const int64_t nowMs = nowCaptureMs();
        if (!announcedReady && (nowMs - openMs) > 3500) {
            endReason = CaptureEndReason::Stalled;
            endDetail = "HTTP source delivered bytes without IDR within 3.5s";
            break;
        }
        if (announcedReady && (nowMs - lastValidAuMs) > 5000) {
            endReason = CaptureEndReason::Stalled;
            endDetail = "HTTP source stalled (>5s without valid AU)";
            break;
        }
    }

    // Compute terminal cleanEof AFTER exiting recv loop so split zero-chunks flush exactly once (A11).
    const bool cleanEof = isChunked
        ? (chunkTerminated && !chunkMalformed && !readingTrailers && chunkRemaining == 0)
        : (sawEof && !recvError);
    if (cleanEof) {
        drainAnnexBStream(true);
        flushAu();
        endReason = CaptureEndReason::Eof;
        endDetail = "HTTP EOF";
    } else if (!running_.load(std::memory_order_relaxed)) {
        endReason = CaptureEndReason::Cancelled;
        endDetail = "cancelled";
    } else if (endReason == CaptureEndReason::Cancelled) {
        endReason = CaptureEndReason::Error;
        endDetail = chunkMalformed ? "malformed chunked stream" : "truncated HTTP stream";
    }
    close(fd);
    return CaptureRunOutcome{announcedReady, endReason, endDetail};
}

Ps4VideoCapture::CaptureRunOutcome Ps4VideoCapture::runMpegTsFallback(const std::string& host, uint16_t port) {
    const int fd = connectWithTimeout(host, port, 1000);
    if (fd < 0) {
        return CaptureRunOutcome{false, CaptureEndReason::Error, "MPEG-TS connect failed"};
    }

    const std::string label = "MPEG-TS :" + std::to_string(port);
    {
        std::lock_guard<std::mutex> mk(metaMutex_);
        backendName_ = label;
    }
    PSC_LOG_INFO("VCAP", "Connected to local MPEG-TS stream source " + host + ":" + std::to_string(port));

    std::vector<uint8_t> tsRing;
    tsRing.reserve(65536);
    std::vector<uint8_t> pesAccum;
    pesAccum.reserve(256u * 1024u);
    std::vector<uint8_t> esStream;
    esStream.reserve(131072);
    std::vector<uint8_t> auBuf;
    auBuf.reserve(131072);
    std::vector<uint8_t> scratch;
    scratch.reserve(256u * 1024u);
    std::vector<uint8_t> cachedSps;
    std::vector<uint8_t> cachedPps;
    struct PesPtsMarker {
        uint64_t streamOffset = 0;
        bool hasPts = false;
        uint64_t pts90k = 0;
        bool consumed = false;
    };
    std::deque<PesPtsMarker> pesMarkers;
    uint64_t esBaseOffset = 0;
    uint16_t pmtPid = 0xFFFFu;
    uint16_t videoPid = 0xFFFFu;
    bool hasLastVideoCc = false;
    uint8_t lastVideoCc = 0;
    bool auHasVcl = false;
    bool auHasPts = false;
    uint64_t auPts90k = 0;
    bool hasPrevEmittedPts = false;
    uint64_t prevEmittedPts90k = 0;
    bool announcedReady = false;
    uint64_t emittedFrames = 0;
    const uint64_t frameTickStep = static_cast<uint64_t>(90000 / std::max(15, fps_));
    uint8_t rxBuf[16384];
    const int64_t openMs = nowCaptureMs();
    int64_t lastValidAuMs = openMs;
    CaptureEndReason endReason = CaptureEndReason::Cancelled;
    std::string endDetail;

    auto lookupPtsAt = [&](uint64_t absOffset, bool& outHasPts, uint64_t& outPts) {
        outHasPts = false;
        outPts = 0;
        PesPtsMarker* match = nullptr;
        for (auto& m : pesMarkers) {
            if (m.streamOffset <= absOffset) {
                match = &m;
            } else {
                break;
            }
        }
        // Consume each PES PTS marker once so multiple AUs in one PES advance monotonically (M5).
        if (match && match->hasPts && !match->consumed) {
            outHasPts = true;
            outPts = match->pts90k;
            match->consumed = true;
        }
    };

    auto pruneOldMarkers = [&]() {
        while (pesMarkers.size() > 1 && pesMarkers[1].streamOffset <= esBaseOffset) {
            pesMarkers.pop_front();
        }
    };

    auto flushAu = [&]() {
        if (!auBuf.empty() && auHasVcl) {
            bool hasIdr = false;
            bool hasSps = false;
            bool hasPps = false;
            scanH264Nals(auBuf.data(), auBuf.size(), hasIdr, hasSps, hasPps, &cachedSps, &cachedPps);
            if (!announcedReady) {
                if (hasIdr && (hasSps || !cachedSps.empty()) && (hasPps || !cachedPps.empty())) {
                    announcedReady = true;
                    if (readyCb_) {
                        readyCb_(label, width_, height_, fps_);
                    }
                } else {
                    auBuf.clear();
                    auHasVcl = false;
                    auHasPts = false;
                    return;
                }
            }
            uint64_t pts90k = 0;
            if (auHasPts) {
                pts90k = auPts90k;
            } else if (hasPrevEmittedPts) {
                pts90k = prevEmittedPts90k + frameTickStep;
            } else {
                pts90k = emittedFrames * frameTickStep;
            }
            prevEmittedPts90k = pts90k;
            hasPrevEmittedPts = true;
            emitNormalizedAccessUnit(
                auBuf.data(), auBuf.size(), cachedSps, cachedPps, scratch, callback_, pts90k, hasIdr, hasSps, hasPps);
            ++emittedFrames;
            lastValidAuMs = nowCaptureMs();
        }
        auBuf.clear();
        auHasVcl = false;
        auHasPts = false;
    };

    auto pushEsNal = [&](const uint8_t* nal, size_t nalLen, uint64_t nalAbsOffset) {
        if (!nal || nalLen == 0) return;
        const uint8_t nalType = nal[0] & 0x1Fu;
        if (nalType == 7 && nalLen <= 128) cachedSps.assign(nal, nal + nalLen);
        else if (nalType == 8 && nalLen <= 128) cachedPps.assign(nal, nal + nalLen);
        const bool isPrimarySlice = (nalType == 1 || nalType == 5) && nalLen >= 2;
        const bool isNewFrameStart =
            nalType == 9 || nalType == 7 || nalType == 8 || (isPrimarySlice && ((nal[1] & 0x80u) != 0));
        if (isNewFrameStart && auHasVcl) {
            flushAu();
        }
        // Latch PTS when starting a new AU so subsequent PES headers never overwrite it (M5).
        if (auBuf.empty()) {
            lookupPtsAt(nalAbsOffset, auHasPts, auPts90k);
        }
        if (auBuf.size() + nalLen + 4 <= kMaxAccumBytes) {
            static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
            auBuf.insert(auBuf.end(), kSc, kSc + 4);
            auBuf.insert(auBuf.end(), nal, nal + nalLen);
            if (isPrimarySlice) auHasVcl = true;
        } else {
            auBuf.clear();
            auHasVcl = false;
            auHasPts = false;
        }
    };

    auto drainEsStream = [&](bool flushFinal) {
        auto findSc = [&](size_t from, size_t& scLen) -> size_t {
            for (size_t i = from; i + 2 < esStream.size(); ++i) {
                if (i + 3 < esStream.size() && esStream[i] == 0 && esStream[i + 1] == 0 && esStream[i + 2] == 0 && esStream[i + 3] == 1) {
                    scLen = 4; return i;
                }
                if (esStream[i] == 0 && esStream[i + 1] == 0 && esStream[i + 2] == 1) {
                    scLen = 3; return i;
                }
            }
            scLen = 0; return std::string::npos;
        };
        size_t firstLen = 0;
        size_t firstPos = findSc(0, firstLen);
        if (firstPos == std::string::npos) {
            if (flushFinal || esStream.size() > kMaxAccumBytes) {
                esBaseOffset += esStream.size();
                esStream.clear();
                pruneOldMarkers();
            } else if (esStream.size() > 4) {
                const size_t drop = esStream.size() - 4;
                esStream.erase(esStream.begin(), esStream.end() - 4);
                esBaseOffset += drop;
                pruneOldMarkers();
            }
            return;
        }
        size_t consumed = firstPos;
        while (true) {
            size_t nextLen = 0;
            const size_t nalStart = firstPos + firstLen;
            const size_t nextPos = findSc(nalStart, nextLen);
            if (nextPos == std::string::npos) {
                if (flushFinal && nalStart < esStream.size()) {
                    pushEsNal(esStream.data() + nalStart, esStream.size() - nalStart, esBaseOffset + firstPos);
                    consumed = esStream.size();
                } else if ((esStream.size() - firstPos) > kMaxAccumBytes) {
                    // Drop unterminated ES unit exceeding cap and resync on next IDR (A8).
                    consumed = esStream.size();
                    auBuf.clear();
                    auHasVcl = false;
                    auHasPts = false;
                }
                break;
            }
            if (nextPos > nalStart) {
                pushEsNal(esStream.data() + nalStart, nextPos - nalStart, esBaseOffset + firstPos);
            }
            firstPos = nextPos;
            firstLen = nextLen;
            consumed = firstPos;
        }
        if (consumed > 0) {
            esStream.erase(esStream.begin(), esStream.begin() + static_cast<ptrdiff_t>(consumed));
            esBaseOffset += consumed;
            pruneOldMarkers();
        }
    };

    auto flushPesUnit = [&]() {
        if (pesAccum.size() < 9) {
            pesAccum.clear();
            return;
        }
        if (pesAccum[0] == 0x00 && pesAccum[1] == 0x00 && pesAccum[2] == 0x01 && (pesAccum[3] & 0xF0u) == 0xE0u) {
            const uint8_t flags2 = pesAccum[7];
            const size_t hdrDataLen = pesAccum[8];
            bool hasPts = false;
            uint64_t pesPts = 0;
            if ((flags2 & 0x80u) != 0 && hdrDataLen >= 5 && pesAccum.size() >= 14) {
                const uint8_t* p = pesAccum.data() + 9;
                pesPts =
                    ((static_cast<uint64_t>(p[0] & 0x0Eu)) << 29) |
                    ((static_cast<uint64_t>(p[1])) << 22) |
                    ((static_cast<uint64_t>(p[2] & 0xFEu)) << 14) |
                    ((static_cast<uint64_t>(p[3])) << 7) |
                    ((static_cast<uint64_t>(p[4] & 0xFEu)) >> 1);
                hasPts = true;
            }
            const size_t pesHdrLen = 9u + hdrDataLen;
            if (pesHdrLen < pesAccum.size()) {
                const size_t payloadLen = pesAccum.size() - pesHdrLen;
                // Bound esStream strictly BEFORE insertion (A8).
                if (esStream.size() + payloadLen > kMaxAccumBytes) {
                    esBaseOffset += esStream.size();
                    esStream.clear();
                    auBuf.clear();
                    auHasVcl = false;
                    auHasPts = false;
                    pesMarkers.clear();
                }
                if (payloadLen <= kMaxAccumBytes) {
                    pesMarkers.push_back(PesPtsMarker{esBaseOffset + esStream.size(), hasPts, pesPts});
                    esStream.insert(esStream.end(), pesAccum.begin() + static_cast<ptrdiff_t>(pesHdrLen), pesAccum.end());
                    drainEsStream(false);
                }
            }
        }
        pesAccum.clear();
    };

    while (running_.load(std::memory_order_relaxed)) {
        const ssize_t n = recv(fd, rxBuf, sizeof(rxBuf), 0);
        if (n <= 0) {
            if (n == 0) {
                flushPesUnit();
                drainEsStream(true);
                flushAu();
                endReason = CaptureEndReason::Eof;
                endDetail = "MPEG-TS EOF";
            } else if (errno == EINTR) {
                continue;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                const int64_t nowMs = nowCaptureMs();
                if (!announcedReady && (nowMs - openMs) > 3500) {
                    endReason = CaptureEndReason::Stalled;
                    endDetail = "MPEG-TS startup timeout";
                    break;
                }
                if (announcedReady && (nowMs - lastValidAuMs) > 5000) {
                    endReason = CaptureEndReason::Stalled;
                    endDetail = "MPEG-TS stalled (>5s without valid AU)";
                    break;
                }
                continue;
            } else {
                endReason = CaptureEndReason::Error;
                endDetail = "MPEG-TS recv error";
            }
            break;
        }
        tsRing.insert(tsRing.end(), rxBuf, rxBuf + n);

        size_t pos = 0;
        while (pos + 188 <= tsRing.size()) {
            if (tsRing[pos] != 0x47) {
                ++pos;
                continue;
            }
            const uint8_t* pkt = tsRing.data() + pos;
            pos += 188;

            const bool pusi = (pkt[1] & 0x40u) != 0;
            const uint16_t pid = static_cast<uint16_t>(((pkt[1] & 0x1Fu) << 8) | pkt[2]);
            const uint8_t afc = (pkt[3] >> 4) & 0x03u;
            if (afc == 0 || afc == 2) continue;
            size_t payloadOff = 4;
            if (afc == 3) {
                payloadOff = 5 + pkt[4];
                if (payloadOff >= 188) continue;
            }

            // Parse PAT (PID 0x0000) -> PMT PID -> PMT H.264 stream_type 0x1B (M5).
            if (pid == 0x0000u && pusi && videoPid == 0xFFFFu) {
                size_t sp = payloadOff;
                if (sp < 188) sp += 1 + pkt[sp];
                if (sp + 12 <= 188 && pkt[sp] == 0x00u) {
                    const uint16_t secLen = static_cast<uint16_t>(((pkt[sp + 1] & 0x0Fu) << 8) | pkt[sp + 2]);
                    size_t ent = sp + 8;
                    const size_t end = std::min<size_t>(188, sp + 3 + secLen - 4);
                    while (ent + 4 <= end) {
                        const uint16_t progNum = static_cast<uint16_t>((pkt[ent] << 8) | pkt[ent + 1]);
                        const uint16_t progPid = static_cast<uint16_t>(((pkt[ent + 2] & 0x1Fu) << 8) | pkt[ent + 3]);
                        if (progNum != 0) {
                            pmtPid = progPid;
                            break;
                        }
                        ent += 4;
                    }
                }
                continue;
            }
            if (pmtPid != 0xFFFFu && pid == pmtPid && pusi && videoPid == 0xFFFFu) {
                size_t sp = payloadOff;
                if (sp < 188) sp += 1 + pkt[sp];
                if (sp + 16 <= 188 && pkt[sp] == 0x02u) {
                    const uint16_t secLen = static_cast<uint16_t>(((pkt[sp + 1] & 0x0Fu) << 8) | pkt[sp + 2]);
                    const uint16_t progInfoLen = static_cast<uint16_t>(((pkt[sp + 10] & 0x0Fu) << 8) | pkt[sp + 11]);
                    size_t ent = sp + 12 + progInfoLen;
                    const size_t end = std::min<size_t>(188, sp + 3 + secLen - 4);
                    while (ent + 5 <= end) {
                        const uint8_t streamType = pkt[ent];
                        const uint16_t elemPid = static_cast<uint16_t>(((pkt[ent + 1] & 0x1Fu) << 8) | pkt[ent + 2]);
                        const uint16_t esInfoLen = static_cast<uint16_t>(((pkt[ent + 3] & 0x0Fu) << 8) | pkt[ent + 4]);
                        if (streamType == 0x1Bu) {
                            videoPid = elemPid;
                            break;
                        }
                        ent += 5 + esInfoLen;
                    }
                }
                continue;
            }

            if (videoPid == 0xFFFFu) {
                if ((nowCaptureMs() - openMs) >= 500 && pusi && (188 - payloadOff) >= 4 &&
                    pkt[payloadOff] == 0x00 && pkt[payloadOff + 1] == 0x00 &&
                    pkt[payloadOff + 2] == 0x01 && (pkt[payloadOff + 3] & 0xF0u) == 0xE0u) {
                    videoPid = pid;
                } else {
                    continue;
                }
            } else if (pid != videoPid) {
                continue;
            }

            const uint8_t cc = pkt[3] & 0x0Fu;
            if (hasLastVideoCc && static_cast<uint8_t>((lastVideoCc + 1u) & 0x0Fu) != cc) {
                // Continuity counter discontinuity on video PID: resync cleanly on next PUSI (M5).
                pesAccum.clear();
                esBaseOffset += esStream.size();
                esStream.clear();
                auBuf.clear();
                auHasVcl = false;
                auHasPts = false;
                pesMarkers.clear();
                hasLastVideoCc = false;
                if (!pusi) {
                    continue;
                }
            }
            hasLastVideoCc = true;
            lastVideoCc = cc;

            if (pusi && !pesAccum.empty()) {
                flushPesUnit();
            }
            if (pusi || !pesAccum.empty()) {
                const size_t chunkLen = 188 - payloadOff;
                if (pesAccum.size() + chunkLen <= kMaxAccumBytes) {
                    pesAccum.insert(pesAccum.end(), pkt + payloadOff, pkt + 188);
                } else {
                    flushPesUnit();
                }
            }
        }

        if (pos > 0) {
            tsRing.erase(tsRing.begin(), tsRing.begin() + static_cast<ptrdiff_t>(pos));
        }
        const int64_t nowMs = nowCaptureMs();
        if (!announcedReady && (nowMs - openMs) > 3500) {
            endReason = CaptureEndReason::Stalled;
            endDetail = "MPEG-TS startup timeout waiting for IDR";
            break;
        }
        if (announcedReady && (nowMs - lastValidAuMs) > 5000) {
            endReason = CaptureEndReason::Stalled;
            endDetail = "MPEG-TS stalled (>5s without valid AU)";
            break;
        }
    }

    close(fd);
    return CaptureRunOutcome{announcedReady, endReason, endDetail};
}

}  // namespace pscordia
