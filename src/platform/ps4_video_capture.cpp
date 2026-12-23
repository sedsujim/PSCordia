#include "pscordia/platform/ps4_video_capture.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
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

int64_t nowCaptureMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void buildAvcapVideoRequest(uint32_t req[66], int height, int fps, int bitrateKbps) {
    std::memset(req, 0, 0x108);
    const uint32_t h = (height == 1080) ? 1080u : 720u;
    const uint32_t f = (fps >= 50) ? 60u : 30u;
    const uint32_t bitrate = static_cast<uint32_t>(std::max(1000, std::min(15000, bitrateKbps))) * 1000u;
    const uint32_t kbps = bitrate / 1000u;

    req[0x04 / 4] = 0u;  // RemotePlay usage 0
    req[0x08 / 4] = (h == 720u) ? 19u : 20u;
    req[0x0c / 4] = req[0x08 / 4];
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
    req[0x4c / 4] = (h == 720u) ? 25u : 20u;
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

void scanH264Nals(const uint8_t* buf, size_t len, bool& hasIdr, bool& hasSps) {
    hasIdr = false;
    hasSps = false;
    if (!buf || len == 0) {
        return;
    }
    if (!hasAnnexBStartCode(buf, len)) {
        const uint8_t t = buf[0] & 0x1Fu;
        hasIdr = (t == 5);
        hasSps = (t == 7);
        return;
    }
    for (size_t i = 0; i + 3 < len; ++i) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            const uint8_t t = buf[i + 3] & 0x1Fu;
            if (t == 5) hasIdr = true;
            if (t == 7) hasSps = true;
        }
    }
}

bool containsKeyframeNalu(const uint8_t* buf, size_t len) {
    bool hasIdr = false;
    bool hasSps = false;
    scanH264Nals(buf, len, hasIdr, hasSps);
    return hasIdr || hasSps;
}

}  // namespace

Ps4VideoCapture::~Ps4VideoCapture() {
    stop();
}

bool Ps4VideoCapture::start(int width, int height, int fps, int bitrateKbps, H264FrameCallback cb, CaptureErrorCallback onError) {
    if (running_.exchange(true)) {
        return true;
    }
    width_ = width > 0 ? width : 1280;
    height_ = height > 0 ? height : 720;
    fps_ = std::max(15, std::min(60, fps));
    bitrateKbps_ = std::max(1000, std::min(15000, bitrateKbps));
    callback_ = std::move(cb);
    errorCb_ = std::move(onError);
    keyframeRequested_.store(true, std::memory_order_relaxed);
    backendName_ = "starting";

    if (!worker_.start([this]() { captureLoop(); }, 512u * 1024u)) {
        running_.store(false);
        backendName_ = "error";
        return false;
    }
    return true;
}

void Ps4VideoCapture::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void Ps4VideoCapture::requestKeyframe() {
    keyframeRequested_.store(true, std::memory_order_relaxed);
}

std::string Ps4VideoCapture::backendName() const {
    return backendName_;
}

void Ps4VideoCapture::captureLoop() {
    if (runAvcapBackend()) {
        return;
    }
    if (!running_.load(std::memory_order_relaxed)) {
        return;
    }
    if (runMpegTsFallback()) {
        return;
    }
    if (running_.load(std::memory_order_relaxed)) {
        const std::string detail = lastAvcapError_.empty() ? "" : (" (" + lastAvcapError_ + ")");
        const std::string msg = "Go Live no pudo abrir Avcap" + detail +
            " — instala Daemon PSCD00002 en [L3] o usa ps4-stream en :5900";
        PSC_LOG_ERROR("VCAP", msg);
        if (errorCb_) {
            errorCb_(msg);
        }
        running_.store(false);
    }
}

bool Ps4VideoCapture::runAvcapBackend() {
#ifndef __PS4__
    return false;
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

    const uint32_t sysRc = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_AV_CAPTURE);
    {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "LoadModuleInternal(AV_CAPTURE)=0x%08X inSandbox=%d",
                      static_cast<unsigned>(sysRc), sceKernelIsInSandbox());
        PSC_LOG_INFO("VCAP", buf);
    }

    int32_t mod = findLoadedAvcapModule();
    int32_t lastLoadRc = static_cast<int32_t>(sysRc);

    if (mod < 0) {
        std::vector<std::string> candidates;
        const char* sb = sceKernelGetFsSandboxRandomWord();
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
        char buf[96];
        std::snprintf(buf, sizeof(buf), "libSceAvcap load failed rc=0x%08X", static_cast<unsigned>(lastLoadRc));
        lastAvcapError_ = buf;
        PSC_LOG_WARN("VCAP", buf);
        return false;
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
        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "Missing sceVshAvcap exports (init=%d open=%d start=%d read=%d getInfo=%d setInfo=%d)",
                      fnInit != nullptr, fnOpen != nullptr, fnStart != nullptr,
                      fnRead != nullptr, fnGetInfo != nullptr, fnSetInfo != nullptr);
        lastAvcapError_ = buf;
        PSC_LOG_WARN("VCAP", buf);
        return false;
    }

    const int initRc = fnInit();
    if (initRc < 0) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "sceVshAvcapInit failed rc=0x%08X", static_cast<unsigned>(initRc));
        lastAvcapError_ = buf;
        PSC_LOG_WARN("VCAP", buf);
        return false;
    }

    uint32_t req[66] {};
    int activeFps = fps_;
    buildAvcapVideoRequest(req, height_, activeFps, bitrateKbps_);

    void* avHandle = nullptr;
    int openRc = -1;
    auto tryOpen = [&]() {
        const int64_t openDeadline = nowCaptureMs() + 1500;
        while (running_.load(std::memory_order_relaxed)) {
            openRc = fnOpen(&avHandle, req);
            if (openRc >= 0 && avHandle) {
                break;
            }
            if (static_cast<uint32_t>(openRc) != 0x80a70008u || nowCaptureMs() >= openDeadline) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    };

    tryOpen();
    if ((openRc < 0 || !avHandle) && activeFps < 60 && running_.load(std::memory_order_relaxed)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "OpenVideoEx(%dfps) rc=0x%08X, retrying 60fps",
                      activeFps, static_cast<unsigned>(openRc));
        PSC_LOG_WARN("VCAP", buf);
        activeFps = 60;
        buildAvcapVideoRequest(req, height_, activeFps, bitrateKbps_);
        tryOpen();
    }

    if (openRc < 0 || !avHandle) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "sceVshAvcapOpenVideoEx failed rc=0x%08X", static_cast<unsigned>(openRc));
        lastAvcapError_ = buf;
        PSC_LOG_WARN("VCAP", buf);
        fnTerm();
        return false;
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

    const int startRc = fnStart(avHandle);
    if (startRc < 0) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "sceVshAvcapStart failed rc=0x%08X", static_cast<unsigned>(startRc));
        lastAvcapError_ = buf;
        PSC_LOG_WARN("VCAP", buf);
        fnClose(avHandle);
        fnTerm();
        return false;
    }

    backendName_ = "libSceAvcap";
    PSC_LOG_INFO("VCAP", "libSceAvcap started (" + std::to_string(height_) + "p @ " +
                 std::to_string(activeFps) + "fps, sps=" + std::to_string(spsLen) +
                 ", pps=" + std::to_string(ppsLen) + ")");

    std::vector<uint8_t> pktBuf(0x80000);  // 512 KB (daemon FMEM friendly)
    std::vector<uint8_t> annexB;
    annexB.reserve(0x40000);
    uint8_t info[0x40] {};
    uint64_t frameCounter = 0;
    uint32_t readErrLogs = 0;
    const int64_t startMs = nowCaptureMs();

    while (running_.load(std::memory_order_relaxed)) {
        if (keyframeRequested_.exchange(false, std::memory_order_relaxed)) {
            fnSetInfo(avHandle, 3, nullptr, 0);
        }

        const int rc = fnRead(avHandle, pktBuf.data(), pktBuf.size(), info, 1);
        if (rc > 0 && static_cast<size_t>(rc) <= pktBuf.size()) {
            bool hasIdr = false;
            bool hasSps = false;
            scanH264Nals(pktBuf.data(), static_cast<size_t>(rc), hasIdr, hasSps);
            ++frameCounter;

            // Never drop P-frames: every P-frame is a reference for the next frame in H.264.
            annexB.clear();
            if (hasIdr && !hasSps && spsLen > 0 && ppsLen > 0) {
                appendAnnexBUnit(annexB, sps, static_cast<size_t>(spsLen));
                appendAnnexBUnit(annexB, pps, static_cast<size_t>(ppsLen));
            }
            appendAnnexBUnit(annexB, pktBuf.data(), static_cast<size_t>(rc));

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
                             " head=[" + std::string(hexBuf) + "]");
            }

            const uint64_t pts90k = static_cast<uint64_t>(std::max<int64_t>(0, nowCaptureMs() - startMs)) * 90ULL;
            if (callback_ && !annexB.empty()) {
                callback_(annexB.data(), annexB.size(), hasIdr, pts90k);
            }
        } else if (static_cast<uint32_t>(rc) == 0x80a70004u) {
            fnSetInfo(avHandle, 3, nullptr, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } else {
            if (rc < 0 && readErrLogs < 5) {
                ++readErrLogs;
                char buf[80];
                std::snprintf(buf, sizeof(buf), "sceVshAvcapReadVideo rc=0x%08X", static_cast<unsigned>(rc));
                PSC_LOG_WARN("VCAP", buf);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    fnStop(avHandle);
    fnClose(avHandle);
    fnTerm();
    PSC_LOG_INFO("VCAP", "libSceAvcap stopped cleanly");
    return true;
#endif
}

bool Ps4VideoCapture::runMpegTsFallback() {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }

    timeval tv { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(5900);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return false;
    }

    backendName_ = "mpegts-127.0.0.1:5900";
    PSC_LOG_INFO("VCAP", "Connected to local MPEG-TS stream source 127.0.0.1:5900");

    std::vector<uint8_t> tsRing;
    tsRing.reserve(65536);
    std::vector<uint8_t> pesAccum;
    pesAccum.reserve(512 * 1024);
    uint8_t rxBuf[16384];
    const int64_t startMs = nowCaptureMs();

    auto flushPesUnit = [&]() {
        if (pesAccum.size() < 9) {
            pesAccum.clear();
            return;
        }
        // PES start code 00 00 01 Ex
        if (pesAccum[0] == 0x00 && pesAccum[1] == 0x00 && pesAccum[2] == 0x01 && (pesAccum[3] & 0xF0u) == 0xE0u) {
            const size_t pesHdrLen = 9u + pesAccum[8];
            if (pesHdrLen < pesAccum.size()) {
                const uint8_t* esData = pesAccum.data() + pesHdrLen;
                const size_t esLen = pesAccum.size() - pesHdrLen;
                const bool isKf = containsKeyframeNalu(esData, esLen);
                const uint64_t pts90k = static_cast<uint64_t>(std::max<int64_t>(0, nowCaptureMs() - startMs)) * 90ULL;
                if (callback_ && esLen > 4) {
                    callback_(esData, esLen, isKf, pts90k);
                }
            }
        }
        pesAccum.clear();
    };

    while (running_.load(std::memory_order_relaxed)) {
        const ssize_t n = recv(fd, rxBuf, sizeof(rxBuf), 0);
        if (n <= 0) {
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
            if (pid != 0x0100u) {
                continue;
            }
            const uint8_t afc = (pkt[3] >> 4) & 0x03u;
            if (afc == 0 || afc == 2) {
                continue;
            }
            size_t payloadOff = 4;
            if (afc == 3) {
                const size_t adaptLen = pkt[4];
                payloadOff = 5 + adaptLen;
                if (payloadOff >= 188) {
                    continue;
                }
            }
            if (pusi && !pesAccum.empty()) {
                flushPesUnit();
            }
            if (pusi || !pesAccum.empty()) {
                pesAccum.insert(pesAccum.end(), pkt + payloadOff, pkt + 188);
            }
        }

        if (pos > 0) {
            tsRing.erase(tsRing.begin(), tsRing.begin() + static_cast<ptrdiff_t>(pos));
        }
    }

    flushPesUnit();
    close(fd);
    return true;
}

}  // namespace pscordia
