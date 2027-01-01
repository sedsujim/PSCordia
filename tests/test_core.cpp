#include "pscordia/core/config.hpp"
#include "pscordia/core/spsc_ring_buffer.hpp"
#include "pscordia/daemon/daemon_runtime.hpp"
#include "pscordia/discord/curl_tls.hpp"
#include "pscordia/discord/tls_websocket.hpp"
#include "pscordia/ipc/audio_frame_bridge.hpp"
#include "pscordia/ipc/ipc_protocol.hpp"
#include "pscordia/ipc/ipc_server.hpp"
#include "pscordia/ipc/video_frame_bridge.hpp"
#include "pscordia/platform/ps4_audio.hpp"
#include "pscordia/platform/ps4_daemon_installer.hpp"
#include "pscordia/platform/ps4_video_capture.hpp"
#include "pscordia/ui/chat_image_cache.hpp"
#include "pscordia/ui/chat_image_util.hpp"
#include "pscordia/voice/dave_session.hpp"
#include "pscordia/voice/stream_engine.hpp"
#include "pscordia/voice/voice_engine.hpp"
#include "pscordia_audio_host.h"

#include <SDL.h>
#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <png.h>
#include <poll.h>
#include <pthread.h>
#include <sodium.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

std::atomic<uint64_t> gFakeClockUs{1000000ULL};

uint64_t fakeClockNowUs() {
    return gFakeClockUs.load(std::memory_order_acquire);
}

int countOpenFds() {
    DIR* dir = opendir("/proc/self/fd");
    if (!dir) return -1;
    int count = 0;
    while (readdir(dir) != nullptr) {
        ++count;
    }
    closedir(dir);
    return count;
}

uint16_t pickClosedLoopbackPort() {
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    assert(s >= 0);
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const uint16_t port = ntohs(addr.sin_port);
    close(s);
    return port;
}

void writeBe16Test(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<uint8_t>(v & 0xFF);
}

void writeBe32Test(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

void encodePts90k(uint64_t pts, uint8_t out[5]) {
    out[0] = static_cast<uint8_t>(0x21u | (((pts >> 30) & 0x07u) << 1));
    const uint16_t p1 = static_cast<uint16_t>((pts >> 15) & 0x7FFFu);
    out[1] = static_cast<uint8_t>((p1 >> 7) & 0xFFu);
    out[2] = static_cast<uint8_t>(((p1 & 0x7Fu) << 1) | 0x01u);
    const uint16_t p2 = static_cast<uint16_t>(pts & 0x7FFFu);
    out[3] = static_cast<uint8_t>((p2 >> 7) & 0xFFu);
    out[4] = static_cast<uint8_t>(((p2 & 0x7Fu) << 1) | 0x01u);
}

void appendTsPacket(std::vector<uint8_t>& out, uint16_t pid, bool pusi, uint8_t cc, const uint8_t* payload, size_t len) {
    uint8_t pkt[188];
    std::memset(pkt, 0xFF, sizeof(pkt));
    pkt[0] = 0x47;
    pkt[1] = static_cast<uint8_t>((pusi ? 0x40u : 0x00u) | ((pid >> 8) & 0x1Fu));
    pkt[2] = static_cast<uint8_t>(pid & 0xFFu);
    if (len == 184) {
        pkt[3] = static_cast<uint8_t>(0x10u | (cc & 0x0Fu));
        std::memcpy(pkt + 4, payload, 184);
    } else {
        const size_t padTotal = 184 - len;
        pkt[3] = static_cast<uint8_t>(0x30u | (cc & 0x0Fu));
        pkt[4] = static_cast<uint8_t>(padTotal - 1);
        if (padTotal >= 2) {
            pkt[5] = 0x00;
        }
        std::memcpy(pkt + 4 + padTotal, payload, len);
    }
    out.insert(out.end(), pkt, pkt + 188);
}

std::vector<uint8_t> buildSinglePesMpegTs(uint64_t pts90k, const std::vector<uint8_t>& esAnnexB) {
    std::vector<uint8_t> ts;
    // PAT (PID 0x0000 -> PMT PID 0x0100)
    uint8_t pat[17] = {
        0x00,                   // pointer_field
        0x00, 0xB0, 0x0D,       // table_id=0, section_length=13
        0x00, 0x01, 0xC1, 0x00, 0x00,
        0x00, 0x01, 0xE1, 0x00, // program 1 -> PMT PID 0x0100
        0x00, 0x00, 0x00, 0x00  // CRC placeholder
    };
    appendTsPacket(ts, 0x0000, true, 0, pat, sizeof(pat));

    // PMT (PID 0x0100 -> H.264 stream_type 0x1B on PID 0x0101)
    uint8_t pmt[22] = {
        0x00,                   // pointer_field
        0x02, 0xB0, 0x12,       // table_id=2, section_length=18
        0x00, 0x01, 0xC1, 0x00, 0x00,
        0xE1, 0x01, 0xF0, 0x00, // PCR PID=0x0101, program_info_len=0
        0x1B, 0xE1, 0x01, 0xF0, 0x00, // H.264 PID=0x0101, es_info_len=0
        0x00, 0x00, 0x00, 0x00  // CRC placeholder
    };
    appendTsPacket(ts, 0x0100, true, 0, pmt, sizeof(pmt));

    // Single PES packet carrying ALL 8 AUs with one PTS marker.
    std::vector<uint8_t> pes;
    pes.push_back(0x00); pes.push_back(0x00); pes.push_back(0x01); pes.push_back(0xE0);
    pes.push_back(0x00); pes.push_back(0x00); // unbounded video PES
    pes.push_back(0x80); pes.push_back(0x80); pes.push_back(0x05);
    uint8_t ptsBytes[5] {};
    encodePts90k(pts90k, ptsBytes);
    pes.insert(pes.end(), ptsBytes, ptsBytes + 5);
    pes.insert(pes.end(), esAnnexB.begin(), esAnnexB.end());

    uint8_t cc = 0;
    size_t off = 0;
    while (off < pes.size()) {
        const size_t chunk = std::min<size_t>(184, pes.size() - off);
        appendTsPacket(ts, 0x0101, off == 0, cc, pes.data() + off, chunk);
        off += chunk;
        cc = static_cast<uint8_t>((cc + 1) & 0x0Fu);
    }
    return ts;
}

void pngWriteMemTest(png_structp pngPtr, png_bytep data, png_size_t len) {
    auto* out = static_cast<std::vector<uint8_t>*>(png_get_io_ptr(pngPtr));
    out->insert(out->end(), data, data + len);
}

std::vector<uint8_t> encodeTestRgbaPng(int w, int h) {
    std::vector<uint8_t> out;
    png_structp pngPtr = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    assert(pngPtr != nullptr);
    png_infop infoPtr = png_create_info_struct(pngPtr);
    assert(infoPtr != nullptr);
    assert(setjmp(png_jmpbuf(pngPtr)) == 0);
    png_set_write_fn(pngPtr, &out, &pngWriteMemTest, nullptr);
    png_set_IHDR(pngPtr, infoPtr, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h),
                 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(pngPtr, infoPtr);
    std::vector<uint8_t> pixels(static_cast<size_t>(w * h * 4), 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>((y * w + x) * 4);
            pixels[i + 0] = static_cast<uint8_t>(50 + x * 40);
            pixels[i + 1] = static_cast<uint8_t>(100 + y * 30);
            pixels[i + 2] = 200;
            pixels[i + 3] = 255;
        }
    }
    std::vector<png_bytep> rows(static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        rows[static_cast<size_t>(y)] = pixels.data() + static_cast<size_t>(y * w * 4);
    }
    png_write_image(pngPtr, rows.data());
    png_write_end(pngPtr, nullptr);
    png_destroy_write_struct(&pngPtr, &infoPtr);
    return out;
}

uint32_t testCrc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

std::vector<uint8_t> buildSyntheticPngBomb(uint32_t w, uint32_t h) {
    static constexpr uint8_t kSig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    std::vector<uint8_t> out(kSig, kSig + 8);
    uint8_t ihdr[17] {};
    ihdr[0] = 'I'; ihdr[1] = 'H'; ihdr[2] = 'D'; ihdr[3] = 'R';
    writeBe32Test(ihdr + 4, w);
    writeBe32Test(ihdr + 8, h);
    ihdr[12] = 8; // bit depth
    ihdr[13] = 6; // RGBA
    const uint32_t crc = testCrc32(ihdr, sizeof(ihdr));
    uint8_t lenBe[4] {};
    writeBe32Test(lenBe, 13u);
    uint8_t crcBe[4] {};
    writeBe32Test(crcBe, crc);
    out.insert(out.end(), lenBe, lenBe + 4);
    out.insert(out.end(), ihdr, ihdr + sizeof(ihdr));
    out.insert(out.end(), crcBe, crcBe + 4);
    return out;
}

}  // namespace

namespace pscordia {

struct VoiceEngineTestAccess {
    static void setSessionReady(VoiceEngine& ve, uint32_t ssrc) {
        ve.phase_ = VoiceEngine::HandshakePhase::SessionReady;
        ve.selfSsrc_ = ssrc;
    }
    static uint32_t selfSsrc(const VoiceEngine& ve) { return ve.selfSsrc_; }
    static void injectText(VoiceEngine& ve, const std::string& json) {
        ve.handleVoiceText(json, ve.sessionGen_.load(std::memory_order_acquire));
    }
};

struct ChatImageCacheTestAccess {
    static void setRunningFlag(ChatImageCache& c, bool v) {
        c.running_.store(v, std::memory_order_release);
    }
    static bool decodeImageBytes(const std::vector<uint8_t>& body,
                                 int maxW,
                                 int maxH,
                                 int& outW,
                                 int& outH,
                                 std::vector<uint8_t>& outRgba) {
        return ChatImageCache::decodeImageBytes(body, maxW, maxH, outW, outH, outRgba);
    }
    static size_t pendingCount(const ChatImageCache& c) {
        std::lock_guard<std::mutex> lk(c.reqMutex_);
        return c.pendingJobs_.size();
    }
    static size_t inFlightCount(const ChatImageCache& c) {
        std::lock_guard<std::mutex> lk(c.reqMutex_);
        return c.inFlightKeys_.size();
    }
    static bool isInFlight(const ChatImageCache& c, const std::string& key) {
        std::lock_guard<std::mutex> lk(c.reqMutex_);
        return c.inFlightKeys_.count(key) > 0;
    }
    static void popOnePending(ChatImageCache& c) {
        std::lock_guard<std::mutex> lk(c.reqMutex_);
        if (!c.pendingJobs_.empty()) {
            c.pendingJobs_.pop_front();
        }
    }
    static void markFailed(ChatImageCache& c, const std::string& key, const std::string& url) {
        c.markFailed(key, url);
    }
    static void enqueueReady(ChatImageCache& c,
                             const std::string& key,
                             const std::string& url,
                             int w,
                             int h,
                             std::vector<uint8_t> rgba) {
        {
            std::lock_guard<std::mutex> lk(c.reqMutex_);
            c.inFlightKeys_.insert(key);
        }
        std::lock_guard<std::mutex> lk(c.readyMutex_);
        c.readyBytes_ += rgba.size();
        c.readyQueue_.push_back(ChatImageCache::ReadyImage{key, url, w, h, std::move(rgba)});
    }
    static size_t totalTextureBytes(const ChatImageCache& c) { return c.totalTextureBytes_; }
};

struct StreamEngineTestAccess {
    static void setSessionReady(StreamEngine& se, uint32_t ssrc) {
        se.phase_ = StreamEngine::HandshakePhase::SessionReady;
        se.selfSsrc_ = ssrc;
    }
    static void setBroadcasting(StreamEngine& se, uint32_t vssrc, const uint8_t key[32]) {
        se.mode_ = StreamEngine::Mode::Broadcasting;
        se.videoSsrc_ = vssrc;
        se.useAes256Gcm_ = false;
        std::memcpy(se.secretKey_, key, 32);
    }
    static uint32_t selfSsrc(const StreamEngine& se) { return se.selfSsrc_; }
    static void injectText(StreamEngine& se, const std::string& json) {
        se.handleStreamText(json, se.sessionGen_.load(std::memory_order_acquire));
    }
    static void markDropped(StreamEngine& se, uint32_t ts) { se.markVideoTsDropped(ts); }
    static bool isDropped(const StreamEngine& se, uint32_t ts) { return se.isVideoTsDropped(ts); }
    static void testPurgeMissingFront(StreamEngine& se) {
        se.resetRxWindow(1001u);
        se.hasLastCompletedSeq_ = true;
        se.lastCompletedSeq_ = 102u;
        StreamEngine::PendingVideoFrame pf;
        pf.rtpTs = 9000u;
        pf.ssrc = 1001u;
        pf.codecPt = 101u;
        pf.firstPktMs = 100;
        pf.hasMarker = true;
        pf.markerSeq = 104u;
        StreamEngine::RtpVideoPacket p;
        p.seq = 104u;
        p.payload = { 0x41, 0x9A, 0x01, 0x00 };
        pf.totalBytes = p.payload.size();
        pf.packets.push_back(std::move(p));
        se.pendingFrames_.push_back(std::move(pf));
        se.purgeExpiredPendingFrames(200);
        assert(se.pendingFrames_.empty());
        assert(se.needKeyframeAfterLoss_ == true);
        assert(se.rxVideoDropCount_ == 1);
        assert(se.decodedVideoFrames_ == 0);
    }
    static bool validateFuAAndStapA(StreamEngine& se) {
        // 1. FU-A with S=1 && E=1 must be rejected.
        StreamEngine::PendingVideoFrame fua;
        fua.codecPt = 101u;
        fua.hasMarker = true;
        fua.markerSeq = 10u;
        fua.packets.push_back(StreamEngine::RtpVideoPacket{ 10u, { 0x7C, 0xC5, 0x88, 0x84 } });
        if (se.isVideoFrameCompleteAndValid(fua)) return false;

        // 2. Malformed STAP-A must invalidate the entire frame.
        StreamEngine::PendingVideoFrame stap;
        stap.codecPt = 101u;
        stap.hasMarker = true;
        stap.markerSeq = 20u;
        stap.packets.push_back(StreamEngine::RtpVideoPacket{ 20u, { 0x78, 0x00, 0x10, 0x65, 0x88 } });
        if (se.isVideoFrameCompleteAndValid(stap)) return false;

        return true;
    }
    static void injectEncryptedFir(StreamEngine& se, uint32_t senderSsrc, uint32_t targetSsrc, uint8_t firSeq, int64_t nowMs) {
        uint8_t rtcp[20] {};
        rtcp[0] = 0x84; // V=2, FMT=4 (FIR)
        rtcp[1] = 206;  // PSFB
        writeBe16Test(rtcp + 2, 4); // (4+1)*4 = 20 bytes
        writeBe32Test(rtcp + 4, senderSsrc);
        writeBe32Test(rtcp + 8, targetSsrc);
        writeBe32Test(rtcp + 12, targetSsrc);
        rtcp[16] = firSeq;

        uint8_t nonce[24] {};
        writeBe32Test(nonce, static_cast<uint32_t>(firSeq + senderSsrc));
        std::vector<uint8_t> pkt(8 + (12 + 16) + 4);
        std::memcpy(pkt.data(), rtcp, 8);
        unsigned long long cLen = 0;
        assert(crypto_aead_xchacha20poly1305_ietf_encrypt(
            pkt.data() + 8, &cLen, rtcp + 8, 12, rtcp, 8, nullptr, nonce, se.secretKey_) == 0);
        std::memcpy(pkt.data() + 8 + cLen, nonce, 4);
        se.handleIncomingRtcp(pkt.data(), pkt.size(), nowMs);
    }
    static size_t firPairCount(const StreamEngine& se) { return se.lastFirSeqByPair_.size(); }
    static int64_t lastRxPliHandledMs(const StreamEngine& se) { return se.lastRxPliHandledMs_; }
};

}  // namespace pscordia

int main() {
    using namespace pscordia;

    // 1. SpscRingBuffer round-trip
    SpscRingBuffer<int16_t, 1024> rb;
    int16_t in[256];
    int16_t out[256];
    for (int i = 0; i < 256; ++i) in[i] = static_cast<int16_t>(i - 128);
    assert(rb.push(in, 256) == 256);
    assert(rb.availableRead() == 256);
    assert(rb.pop(out, 256) == 256);
    assert(std::memcmp(in, out, sizeof(in)) == 0);

    // 2. IPC State Snapshot round-trip
    DaemonStateSnapshot s;
    s.configLoaded = true;
    s.gatewayStatus = ConnectionStatus::Connected;
    s.voiceStatus = VoiceStatus::Connected;
    s.daveEnabled = true;
    s.daveActive = true;
    s.selfUser.id = "123";
    s.selfUser.username = "ps4player";
    s.guilds.push_back(Guild{"1", "PSCordia Guild"});
    s.channels.push_back(Channel{"10", "1", "general", ChannelType::GuildText, 0});
    s.channels.push_back(Channel{"20", "1", "Sala PS4", ChannelType::GuildVoice, 1});

    const auto jsonSnap = ipc::makeEventStateSnapshot(s);
    const auto parsed = ipc::parseStateSnapshot(jsonSnap);
    assert(parsed.configLoaded == true);
    assert(parsed.gatewayStatus == ConnectionStatus::Connected);
    assert(parsed.voiceStatus == VoiceStatus::Connected);
    assert(parsed.guilds.size() == 1 && parsed.guilds[0].name == "PSCordia Guild");
    assert(parsed.channels.size() == 2 && parsed.channels[1].isVoiceLike());

    // 3. StreamConfig presets & save/load round-trip
    assert(std::strcmp(streamQualityToString(StreamQualityPreset::Balanced720p60), "720p60") == 0);
    assert(std::strcmp(streamQualityToString(StreamQualityPreset::LowBandwidth720p60), "720p60_low") == 0);
    assert(std::strcmp(streamQualityToString(StreamQualityPreset::Smooth540p60), "540p60") == 0);
    assert(std::strcmp(streamQualityToString(StreamQualityPreset::Pro1080p60), "1080p60") == 0);
    assert(parseStreamQuality("720p60_low") == StreamQualityPreset::LowBandwidth720p60);
    assert(parseStreamQuality("540p60") == StreamQualityPreset::Smooth540p60);
    assert(parseStreamQuality("1080p60") == StreamQualityPreset::Pro1080p60);
    assert(parseStreamQuality("unknown_value") == StreamQualityPreset::Balanced720p60);

    int w = 0, h = 0, fps = 0, kbps = 0;
    resolveStreamQualityParams(StreamQualityPreset::Pro1080p60, w, h, fps, kbps);
    assert(w == 1920 && h == 1080 && fps == 60 && kbps == 6000);
    resolveStreamQualityParams(StreamQualityPreset::Smooth540p60, w, h, fps, kbps);
    assert(w == 960 && h == 540 && fps == 60 && kbps == 2000);

    const std::string tmpCfg = "pscordia_test_stream_cfg.json";
    {
        AppConfig cfg;
        cfg.token = "dummy_test_token";
        cfg.stream.quality = StreamQualityPreset::LowBandwidth720p60;
        cfg.stream.externalSourceUrl = "http://127.0.0.1:8080/video.h264";
        std::string err;
        assert(saveConfig(tmpCfg, cfg, err));

        AppConfig loaded;
        assert(loadConfig(tmpCfg, loaded, err));
        assert(loaded.stream.quality == StreamQualityPreset::LowBandwidth720p60);
        assert(loaded.stream.externalSourceUrl == "http://127.0.0.1:8080/video.h264");
    }
    {
        std::ofstream legacy(tmpCfg, std::ios::binary | std::ios::trunc);
        legacy << R"({"token":"legacy_tok","account_type":"user"})";
        legacy.close();
        AppConfig loaded;
        std::string err;
        assert(loadConfig(tmpCfg, loaded, err));
        assert(loaded.stream.quality == StreamQualityPreset::Balanced720p60);
        assert(loaded.stream.externalSourceUrl.empty());
        assert(loaded.audio.vadThreshold > 0.021f && loaded.audio.vadThreshold < 0.023f);
    }

    // 4. Default Voice port, all 5 audio port round-trips & audio_diag IPC event
    assert(AppConfig{}.audio.outputPort == AudioOutPortPreference::Voice);
    {
        std::ofstream legacyNoPort(tmpCfg, std::ios::binary | std::ios::trunc);
        legacyNoPort << R"({"token":"legacy_tok","account_type":"user","audio":{}})";
        legacyNoPort.close();
        AppConfig loaded;
        std::string err;
        assert(loadConfig(tmpCfg, loaded, err));
        assert(loaded.audio.outputPort == AudioOutPortPreference::Voice);
    }
    assert(std::strcmp(audioOutPortToString(AudioOutPortPreference::Aux), "aux") == 0);
    {
        constexpr AudioOutPortPreference kAllPorts[5] = {
            AudioOutPortPreference::Voice,
            AudioOutPortPreference::Main,
            AudioOutPortPreference::Bgm,
            AudioOutPortPreference::Personal,
            AudioOutPortPreference::Aux
        };
        for (AudioOutPortPreference port : kAllPorts) {
            AppConfig pCfg;
            pCfg.token = "dummy_port_token";
            pCfg.audio.outputPort = port;
            std::string err;
            assert(saveConfig(tmpCfg, pCfg, err));

            AppConfig loaded;
            assert(loadConfig(tmpCfg, loaded, err));
            assert(loaded.audio.outputPort == port);
        }
    }
    {
        const auto diagEv = ipc::makeEventAudioDiag("req=127 act=127 pk=1024");
        assert(diagEv.value("event", "") == "audio_diag");
        assert(diagEv.value("status", "") == "req=127 act=127 pk=1024");
    }

    // 5. Message avatar/guildId & notificationsEnabled round-trip
    {
        Message m{"9001", "8001", "7001", "zenjitsu.", "hola!", "2026-12-26T22:00:00.000Z", "a_hash123", "6001"};
        const auto mj = toJson(m);
        const auto mp = messageFromJson(mj);
        assert(mp.authorAvatar == "a_hash123");
        assert(mp.guildId == "6001");
    }
    {
        AppConfig nCfg;
        assert(nCfg.notificationsEnabled == true);
        nCfg.token = "dummy_notif_token";
        nCfg.notificationsEnabled = false;
        std::string err;
        assert(saveConfig(tmpCfg, nCfg, err));

        AppConfig loaded;
        assert(loadConfig(tmpCfg, loaded, err));
        assert(loaded.notificationsEnabled == false);
    }
    std::remove(tmpCfg.c_str());

    // 6. M1: Single volume scaling through Ps4Audio relay (10000 -> 5000 -> 5000, NOT 2500)
    {
        Ps4Audio daemonAudio;
        Ps4Audio uiAudio;
        AudioConfig daemonCfg;
        daemonCfg.outputVolume = 0.5f;
        AudioConfig uiCfg;
        uiCfg.outputVolume = 1.0f;

        std::atomic<int> firstRelayedSample{0};
        std::atomic<bool> gotRelayed{false};
        std::atomic<int> finalUiSample{0};
        std::atomic<bool> gotUiOutput{false};

        uiAudio.setExternalPlaybackSink([&](const int16_t* pcm, uint32_t frames) {
            if (frames > 0 && pcm[0] != 0 && !gotUiOutput.load(std::memory_order_acquire)) {
                finalUiSample.store(pcm[0], std::memory_order_relaxed);
                gotUiOutput.store(true, std::memory_order_release);
            }
            return true;
        });
        daemonAudio.setExternalPlaybackSink([&](const int16_t* pcm, uint32_t frames) {
            if (frames > 0 && pcm[0] != 0 && !gotRelayed.load(std::memory_order_acquire)) {
                firstRelayedSample.store(pcm[0], std::memory_order_relaxed);
                gotRelayed.store(true, std::memory_order_release);
            }
            return uiAudio.writeRawStereoSamples(pcm, static_cast<size_t>(frames) * 2u);
        });
        assert(uiAudio.init(1, uiCfg, false, false));
        assert(daemonAudio.init(1, daemonCfg, false, true));

        std::vector<int16_t> frame(Ps4Audio::kOpusFrameSamples * 2u, 10000);
        assert(daemonAudio.writePlaybackFrame48kStereo(frame.data()));
        for (int i = 0; i < 100 && (!gotRelayed.load(std::memory_order_acquire) || !gotUiOutput.load(std::memory_order_acquire)); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(gotRelayed.load(std::memory_order_acquire));
        assert(firstRelayedSample.load(std::memory_order_relaxed) == 5000);
        assert(gotUiOutput.load(std::memory_order_acquire));
        assert(finalUiSample.load(std::memory_order_relaxed) == 5000);

        daemonAudio.setExternalPlaybackSink(nullptr);
        uiAudio.setExternalPlaybackSink(nullptr);
        daemonAudio.shutdown();
        uiAudio.shutdown();
    }

    // 7. A1/M2: AudioFrameServer ephemeral port & lease expiry (<=75ms internal lease)
    {
        AudioFrameServer srv;
        assert(srv.start(0));
        const uint16_t testAudioPort = srv.boundPort();
        assert(testAudioPort > 0);

        const int cfd = socket(AF_INET, SOCK_STREAM, 0);
        assert(cfd >= 0);
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(testAudioPort);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(cfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

        const uint32_t ack[2] { kAudioAckMagic, 1u };
        assert(send(cfd, ack, sizeof(ack), 0) == static_cast<ssize_t>(sizeof(ack)));
        for (int i = 0; i < 40 && !srv.hasClient(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(srv.hasClient());

        // Stop sending ACKs; lease must expire quickly (~75ms internal lease).
        const auto startWait = std::chrono::steady_clock::now();
        while (srv.hasClient()) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - startWait).count();
            assert(elapsed <= 200);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(!srv.hasClient());
        close(cfd);
        srv.stop();
    }

    // 8. A6/A7/A11: Capture restart after failure + HTTP 8-NAL burst final-NAL EOF + monotonic PTS
    {
        Ps4VideoCapture cap;
        std::atomic<bool> sawErr{false};
        assert(cap.start(
            1280, 720, 60, 4000,
            [](const uint8_t*, size_t, bool, uint64_t) {},
            [&](const std::string&) { sawErr.store(true); },
            "http://127.0.0.1:1/unreachable.h264",
            nullptr));
        for (int i = 0; i < 100 && !sawErr.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(sawErr.load());
        for (int i = 0; i < 50 && cap.isRunning(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(!cap.isRunning());

        // Build a loopback HTTP server sending SPS + PPS + IDR + 7 non-IDR slices (8 VCL AUs) + EOF.
        const int lsock = socket(AF_INET, SOCK_STREAM, 0);
        assert(lsock >= 0);
        int opt = 1;
        setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in laddr {};
        laddr.sin_family = AF_INET;
        laddr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &laddr.sin_addr);
        assert(bind(lsock, reinterpret_cast<sockaddr*>(&laddr), sizeof(laddr)) == 0);
        assert(listen(lsock, 1) == 0);
        socklen_t alen = sizeof(laddr);
        assert(getsockname(lsock, reinterpret_cast<sockaddr*>(&laddr), &alen) == 0);
        const uint16_t httpPort = ntohs(laddr.sin_port);

        std::thread httpSrv([lsock]() {
            const int c = accept(lsock, nullptr, nullptr);
            if (c >= 0) {
                char req[512];
                (void)recv(c, req, sizeof(req), 0);
                std::vector<uint8_t> body;
                auto pushNal = [&](std::initializer_list<uint8_t> bytes) {
                    static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
                    body.insert(body.end(), kSc, kSc + 4);
                    body.insert(body.end(), bytes.begin(), bytes.end());
                };
                pushNal({0x67, 0x42, 0x00, 0x1F}); // SPS (NAL 7)
                pushNal({0x68, 0xCE, 0x3C, 0x80}); // PPS (NAL 8)
                pushNal({0x65, 0x88, 0x84, 0x00}); // IDR (NAL 5, first_mb=0)
                for (int k = 0; k < 7; ++k) {
                    pushNal({0x41, 0x9A, static_cast<uint8_t>(k), 0x00}); // non-IDR (NAL 1, first_mb=0)
                }
                const std::string hdr =
                    "HTTP/1.1 200 OK\r\nContent-Type: video/h264\r\nConnection: close\r\n\r\n";
                (void)send(c, hdr.data(), hdr.size(), 0);
                (void)send(c, body.data(), body.size(), 0);
                close(c);
            }
            close(lsock);
        });

        std::atomic<int> readyCount{0};
        std::atomic<int> auCount{0};
        std::vector<uint64_t> ptsList;
        const bool restarted = cap.start(
            1280, 720, 60, 4000,
            [&](const uint8_t*, size_t, bool, uint64_t pts90k) {
                ptsList.push_back(pts90k);
                auCount.fetch_add(1);
            },
            nullptr,
            "http://127.0.0.1:" + std::to_string(httpPort) + "/video.h264",
            [&](const std::string&, int, int, int) { readyCount.fetch_add(1); });
        assert(restarted);
        for (int i = 0; i < 200 && cap.isRunning(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        httpSrv.join();
        cap.stop();

        assert(readyCount.load() == 1);
        assert(auCount.load() == 8);
        assert(ptsList.size() == 8);
        for (size_t i = 1; i < ptsList.size(); ++i) {
            assert(ptsList[i] > ptsList[i - 1]);
        }
        assert(ptsList[0] == 0 && ptsList[1] == 1500);
    }

    // 9. A1: Repeated PSAK counter with active PCM MUST NOT renew lease; 32-bit wraparound DOES renew.
    {
        AudioFrameServer srv;
        assert(srv.start(0));
        const uint16_t port = srv.boundPort();
        const int cfd = socket(AF_INET, SOCK_STREAM, 0);
        assert(cfd >= 0);
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(cfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

        const uint32_t initAck[2] { kAudioAckMagic, 0xFFFFFFFEu };
        assert(send(cfd, initAck, sizeof(initAck), 0) == static_cast<ssize_t>(sizeof(initAck)));
        for (int i = 0; i < 40 && !srv.hasClient(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(srv.hasClient());

        // Wraparound 0xFFFFFFFE -> 0 MUST be accepted as forward progress.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const uint32_t wrapAck[2] { kAudioAckMagic, 0u };
        assert(send(cfd, wrapAck, sizeof(wrapAck), 0) == static_cast<ssize_t>(sizeof(wrapAck)));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        assert(srv.hasClient());

        // Publish non-zero PCM grain and repeat stale seq=0 6x every 25ms (150ms > 75ms lease).
        std::vector<int16_t> pcm(256u * 2u, 1234);
        srv.publishStereoGrain(pcm.data(), 256u);
        for (int i = 0; i < 6; ++i) {
            (void)send(cfd, wrapAck, sizeof(wrapAck), MSG_NOSIGNAL);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        assert(!srv.hasClient());
        close(cfd);
        srv.stop();
    }

    // 10. C3 / A4: DaveSession fails closed without MLS & invalidates pre-reset transition IDs.
    {
        DaveSession dave;
        assert(!dave.init(1, 12345ULL, "1001", 777u));
        assert(dave.hasFailed());
        std::vector<uint8_t> out;
        const uint8_t sample[4] { 1, 2, 3, 4 };
        assert(!dave.encryptOpusFrame(777u, sample, sizeof(sample), out));

        DaveSession daveReset;
        daveReset.prepareProtocolTransition(17, 0);
        daveReset.reset();
        assert(daveReset.executeTransition(17) == DaveTransitionResult::IgnoredStale);
        assert(!daveReset.isPassthroughAuthorized());
    }

    // 11. A7 / A11: Chunked HTTP H.264 with split zero-chunk delivers 8/8 frames (PTS 0..10500) + EOF.
    {
        const int lsock = socket(AF_INET, SOCK_STREAM, 0);
        assert(lsock >= 0);
        int opt = 1;
        setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in laddr {};
        laddr.sin_family = AF_INET;
        laddr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &laddr.sin_addr);
        assert(bind(lsock, reinterpret_cast<sockaddr*>(&laddr), sizeof(laddr)) == 0);
        assert(listen(lsock, 1) == 0);
        socklen_t alen = sizeof(laddr);
        assert(getsockname(lsock, reinterpret_cast<sockaddr*>(&laddr), &alen) == 0);
        const uint16_t httpPort = ntohs(laddr.sin_port);

        std::thread chunkSrv([lsock]() {
            const int c = accept(lsock, nullptr, nullptr);
            if (c >= 0) {
                char req[512];
                (void)recv(c, req, sizeof(req), 0);
                std::vector<uint8_t> body;
                auto pushNal = [&](std::initializer_list<uint8_t> bytes) {
                    static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
                    body.insert(body.end(), kSc, kSc + 4);
                    body.insert(body.end(), bytes.begin(), bytes.end());
                };
                pushNal({0x67, 0x42, 0x00, 0x1F});
                pushNal({0x68, 0xCE, 0x3C, 0x80});
                pushNal({0x65, 0x88, 0x84, 0x00});
                for (int k = 0; k < 7; ++k) {
                    pushNal({0x41, 0x9A, static_cast<uint8_t>(k), 0x00});
                }
                char lenHex[32];
                std::snprintf(lenHex, sizeof(lenHex), "%lx\r\n", static_cast<unsigned long>(body.size()));
                const std::string hdr =
                    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: video/h264\r\n\r\n";
                (void)send(c, hdr.data(), hdr.size(), 0);
                (void)send(c, lenHex, std::strlen(lenHex), 0);
                (void)send(c, body.data(), body.size(), 0);
                (void)send(c, "\r\n0\r", 4, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                (void)send(c, "\n\r\n", 3, 0);
                close(c);
            }
            close(lsock);
        });

        Ps4VideoCapture cap;
        std::atomic<int> readyCount{0};
        std::atomic<bool> sawEof{false};
        std::vector<uint64_t> ptsList;
        assert(cap.start(
            1280, 720, 60, 4000,
            [&](const uint8_t*, size_t, bool, uint64_t pts90k) { ptsList.push_back(pts90k); },
            nullptr,
            "http://127.0.0.1:" + std::to_string(httpPort) + "/video.h264",
            [&](const std::string&, int, int, int) { readyCount.fetch_add(1); },
            [&](CaptureEndReason reason, const std::string&) {
                if (reason == CaptureEndReason::Eof) sawEof.store(true);
            }));
        for (int i = 0; i < 200 && cap.isRunning(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        chunkSrv.join();
        cap.stop();

        assert(readyCount.load() == 1);
        assert(sawEof.load());
        assert(ptsList.size() == 8);
        assert(ptsList[0] == 0 && ptsList[7] == 10500);
    }

    // 12. C2: 6 failed TlsWebSocket::connect() calls must not leak file descriptors.
    {
        const uint16_t closedPort = pickClosedLoopbackPort();
        const int fdsBefore = countOpenFds();
        assert(fdsBefore > 0);
        for (int i = 0; i < 6; ++i) {
            TlsWebSocket ws;
            std::string err;
            const bool ok = ws.connect(
                "wss://127.0.0.1:" + std::to_string(closedPort) + "/",
                "",
                false,
                "PSCordia-Test/1.0",
                err);
            assert(!ok);
        }
        const int fdsAfter = countOpenFds();
        assert(fdsAfter == fdsBefore);
    }

    // 13. TLS adicional: verifyTls=true with missing or corrupt CA bundle must abort before handshake.
    {
        const int fdsBefore = countOpenFds();
        assert(fdsBefore > 0);
        const int lsock = socket(AF_INET, SOCK_STREAM, 0);
        assert(lsock >= 0);
        int opt = 1;
        setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in laddr {};
        laddr.sin_family = AF_INET;
        laddr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &laddr.sin_addr);
        assert(bind(lsock, reinterpret_cast<sockaddr*>(&laddr), sizeof(laddr)) == 0);
        assert(listen(lsock, 2) == 0);
        socklen_t alen = sizeof(laddr);
        assert(getsockname(lsock, reinterpret_cast<sockaddr*>(&laddr), &alen) == 0);
        const uint16_t tlsPort = ntohs(laddr.sin_port);

        std::atomic<int> receivedBytes{0};
        std::thread srv([lsock, &receivedBytes]() {
            for (int k = 0; k < 2; ++k) {
                const int c = accept(lsock, nullptr, nullptr);
                if (c >= 0) {
                    char buf[64];
                    timeval tv { 0, 200000 };
                    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                    const ssize_t n = recv(c, buf, sizeof(buf), 0);
                    if (n > 0) receivedBytes.fetch_add(static_cast<int>(n));
                    close(c);
                }
            }
            close(lsock);
        });

        {
            TlsWebSocket ws;
            std::string err;
            assert(!ws.connect(
                "wss://127.0.0.1:" + std::to_string(tlsPort) + "/",
                "/nonexistent/pscordia_missing_ca.pem",
                true,
                "PSCordia-Test/1.0",
                err));
            assert(err.find("CA bundle") != std::string::npos);
        }
        const std::string badCa = "pscordia_test_bad_ca.pem";
        {
            std::ofstream f(badCa, std::ios::binary | std::ios::trunc);
            f << "not a valid pem cert\n";
        }
        {
            TlsWebSocket ws;
            std::string err;
            assert(!ws.connect(
                "wss://127.0.0.1:" + std::to_string(tlsPort) + "/",
                badCa,
                true,
                "PSCordia-Test/1.0",
                err));
            assert(err.find("CA bundle") != std::string::npos);
        }
        std::remove(badCa.c_str());
        srv.join();
        assert(receivedBytes.load() == 0);
        assert(countOpenFds() == fdsBefore);
    }

    // 14. A1 + B2: Deterministic clock tests for PSAI repeat, PSAK 32-bit wraparound, and repeated PSAK with PCM.
    {
        gFakeClockUs.store(1000000ULL, std::memory_order_release);
        AudioFrameServer srv;
        srv.setClockUs(&fakeClockNowUs);
        assert(srv.start(0));
        const uint16_t port = srv.boundPort();
        const int cfd = socket(AF_INET, SOCK_STREAM, 0);
        assert(cfd >= 0);
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(cfd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

        // (a) Repeated PSAI counter must NOT renew lease past 80ms.
        const uint32_t psai1[2] { kAudioAckIdleMagic, 1u };
        assert(send(cfd, psai1, sizeof(psai1), 0) == static_cast<ssize_t>(sizeof(psai1)));
        for (int i = 0; i < 40 && !srv.hasClient(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        assert(srv.hasClient());
        gFakeClockUs.fetch_add(50000ULL, std::memory_order_acq_rel);
        assert(send(cfd, psai1, sizeof(psai1), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(psai1)));
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        gFakeClockUs.fetch_add(35000ULL, std::memory_order_acq_rel); // total 85ms > 80ms
        for (int i = 0; i < 40 && srv.hasClient(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        assert(!srv.hasClient());
        close(cfd);

        // (b) PSAK 32-bit wraparound 0xFFFFFFFE -> 0 MUST extend lease past original 75ms deadline.
        const int cfd2 = socket(AF_INET, SOCK_STREAM, 0);
        assert(cfd2 >= 0);
        assert(connect(cfd2, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        gFakeClockUs.store(2000000ULL, std::memory_order_release);
        const uint32_t initWrap[2] { kAudioAckMagic, 0xFFFFFFFEu };
        assert(send(cfd2, initWrap, sizeof(initWrap), 0) == static_cast<ssize_t>(sizeof(initWrap)));
        for (int i = 0; i < 40 && !srv.hasClient(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        assert(srv.hasClient());
        gFakeClockUs.store(2060000ULL, std::memory_order_release);
        const uint32_t wrapZero[2] { kAudioAckMagic, 0u };
        assert(send(cfd2, wrapZero, sizeof(wrapZero), 0) == static_cast<ssize_t>(sizeof(wrapZero)));
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        gFakeClockUs.store(2100000ULL, std::memory_order_release); // 100ms past init, 40ms past wrapZero
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        assert(srv.hasClient());

        // (c) Repeated PSAK=0 with queued PCM expires at +80ms from wrapZero (2140000us).
        std::vector<int16_t> pcm(256u * 2u, 2222);
        srv.publishStereoGrain(pcm.data(), 256u);
        assert(send(cfd2, wrapZero, sizeof(wrapZero), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(wrapZero)));
        gFakeClockUs.store(2142000ULL, std::memory_order_release);
        for (int i = 0; i < 40 && srv.hasClient(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        assert(!srv.hasClient());
        close(cfd2);
        srv.stop();
    }

    // 15. A11: Malformed chunked terminator "0Z\r\n\r\n" must report Error (not Eof).
    {
        const int lsock = socket(AF_INET, SOCK_STREAM, 0);
        assert(lsock >= 0);
        int opt = 1;
        setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in laddr {};
        laddr.sin_family = AF_INET;
        laddr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &laddr.sin_addr);
        assert(bind(lsock, reinterpret_cast<sockaddr*>(&laddr), sizeof(laddr)) == 0);
        assert(listen(lsock, 1) == 0);
        socklen_t alen = sizeof(laddr);
        assert(getsockname(lsock, reinterpret_cast<sockaddr*>(&laddr), &alen) == 0);
        const uint16_t httpPort = ntohs(laddr.sin_port);

        std::thread badChunkSrv([lsock]() {
            const int c = accept(lsock, nullptr, nullptr);
            if (c >= 0) {
                char req[512];
                (void)recv(c, req, sizeof(req), 0);
                std::vector<uint8_t> body;
                auto pushNal = [&](std::initializer_list<uint8_t> bytes) {
                    static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
                    body.insert(body.end(), kSc, kSc + 4);
                    body.insert(body.end(), bytes.begin(), bytes.end());
                };
                pushNal({0x67, 0x42, 0x00, 0x1F});
                pushNal({0x68, 0xCE, 0x3C, 0x80});
                pushNal({0x65, 0x88, 0x84, 0x00});
                for (int k = 0; k < 7; ++k) {
                    pushNal({0x41, 0x9A, static_cast<uint8_t>(k), 0x00});
                }
                char lenHex[32];
                std::snprintf(lenHex, sizeof(lenHex), "%lx\r\n", static_cast<unsigned long>(body.size()));
                const std::string hdr =
                    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: video/h264\r\n\r\n";
                (void)send(c, hdr.data(), hdr.size(), 0);
                (void)send(c, lenHex, std::strlen(lenHex), 0);
                (void)send(c, body.data(), body.size(), 0);
                (void)send(c, "\r\n0Z\r\n\r\n", 8, 0);
                close(c);
            }
            close(lsock);
        });

        Ps4VideoCapture cap;
        std::atomic<bool> sawEof{false};
        std::atomic<bool> sawErr{false};
        assert(cap.start(
            1280, 720, 60, 4000,
            [](const uint8_t*, size_t, bool, uint64_t) {},
            nullptr,
            "http://127.0.0.1:" + std::to_string(httpPort) + "/bad.h264",
            nullptr,
            [&](CaptureEndReason reason, const std::string&) {
                if (reason == CaptureEndReason::Eof) sawEof.store(true);
                if (reason == CaptureEndReason::Error) sawErr.store(true);
            }));
        for (int i = 0; i < 200 && cap.isRunning(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        badChunkSrv.join();
        cap.stop();
        assert(!sawEof.load());
        assert(sawErr.load());
    }

    // 16. M5: Single MPEG-TS PES (PTS=126000) containing 8 AUs must emit 126000..136500.
    {
        const int lsock = socket(AF_INET, SOCK_STREAM, 0);
        assert(lsock >= 0);
        int opt = 1;
        setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        sockaddr_in laddr {};
        laddr.sin_family = AF_INET;
        laddr.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &laddr.sin_addr);
        assert(bind(lsock, reinterpret_cast<sockaddr*>(&laddr), sizeof(laddr)) == 0);
        assert(listen(lsock, 1) == 0);
        socklen_t alen = sizeof(laddr);
        assert(getsockname(lsock, reinterpret_cast<sockaddr*>(&laddr), &alen) == 0);
        const uint16_t tsPort = ntohs(laddr.sin_port);

        std::thread tsSrv([lsock]() {
            const int c = accept(lsock, nullptr, nullptr);
            if (c >= 0) {
                std::vector<uint8_t> es;
                auto pushNal = [&](std::initializer_list<uint8_t> bytes) {
                    static constexpr uint8_t kSc[4] { 0x00, 0x00, 0x00, 0x01 };
                    es.insert(es.end(), kSc, kSc + 4);
                    es.insert(es.end(), bytes.begin(), bytes.end());
                };
                pushNal({0x67, 0x42, 0x00, 0x1F}); // SPS
                pushNal({0x68, 0xCE, 0x3C, 0x80}); // PPS
                pushNal({0x65, 0x88, 0x84, 0x00}); // IDR
                for (int k = 0; k < 7; ++k) {
                    pushNal({0x41, 0x9A, static_cast<uint8_t>(k), 0x00});
                }
                const auto tsData = buildSinglePesMpegTs(126000ULL, es);
                (void)send(c, tsData.data(), tsData.size(), 0);
                close(c);
            }
            close(lsock);
        });

        Ps4VideoCapture cap;
        std::vector<uint64_t> ptsList;
        std::atomic<bool> sawEof{false};
        assert(cap.start(
            1280, 720, 60, 4000,
            [&](const uint8_t*, size_t, bool, uint64_t pts90k) { ptsList.push_back(pts90k); },
            nullptr,
            "mpegts://127.0.0.1:" + std::to_string(tsPort),
            nullptr,
            [&](CaptureEndReason reason, const std::string&) {
                if (reason == CaptureEndReason::Eof) sawEof.store(true);
            }));
        for (int i = 0; i < 200 && cap.isRunning(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        tsSrv.join();
        cap.stop();
        assert(sawEof.load());
        assert(ptsList.size() == 8);
        for (size_t i = 0; i < 8; ++i) {
            assert(ptsList[i] == 126000ULL + i * 1500ULL);
        }
    }

    // 17. A10 + A8 + A12 + M6: VoiceEngine & StreamEngine state machine checks.
    {
        AppConfig cfg;
        Ps4Audio dummyAudio;
        VideoFrameServer dummyVideo;
        assert(sodium_init() >= 0);

        VoiceEngine ve(cfg, dummyAudio);
        VoiceEngineTestAccess::setSessionReady(ve, 4242u);
        VoiceEngineTestAccess::injectText(
            ve, R"({"op":2,"d":{"ssrc":9999,"ip":"1.2.3.4","port":"1234","modes":["aead_aes256_gcm_rtpsize"]}})");
        VoiceEngineTestAccess::injectText(
            ve, R"({"op":2,"d":{"ssrc":9999,"ip":"1.2.3.4","port":1234,"modes":["aead_aes256_gcm_rtpsize"]}})");
        assert(VoiceEngineTestAccess::selfSsrc(ve) == 4242u);

        StreamEngine se(cfg, dummyAudio, dummyVideo);
        StreamEngineTestAccess::setSessionReady(se, 5151u);
        StreamEngineTestAccess::injectText(
            se, R"({"op":2,"d":{"ssrc":8888,"ip":"1.2.3.4","port":"1234","modes":["aead_aes256_gcm_rtpsize"]}})");
        StreamEngineTestAccess::injectText(
            se, R"({"op":2,"d":{"ssrc":8888,"ip":"1.2.3.4","port":1234,"modes":["aead_aes256_gcm_rtpsize"]}})");
        assert(StreamEngineTestAccess::selfSsrc(se) == 5151u);

        // A8: Dropped timestamp memory bounded to 16 entries.
        for (uint32_t ts = 5000; ts < 5017; ++ts) {
            StreamEngineTestAccess::markDropped(se, ts);
        }
        assert(!StreamEngineTestAccess::isDropped(se, 5000));
        assert(StreamEngineTestAccess::isDropped(se, 5016));

        // A12: Missing seq 103 drops marker seq 104 on purge; FU-A S&E & malformed STAP-A rejected.
        StreamEngineTestAccess::testPurgeMissingFront(se);
        assert(StreamEngineTestAccess::validateFuAAndStapA(se));

        // M6: Two distinct FIR senders with identical firSeq=1 both trigger keyframe handling.
        uint8_t key[32] {};
        for (size_t i = 0; i < 32; ++i) key[i] = static_cast<uint8_t>(i + 1);
        StreamEngineTestAccess::setBroadcasting(se, 1001u, key);
        StreamEngineTestAccess::injectEncryptedFir(se, 111u, 1001u, 1u, 1000);
        assert(StreamEngineTestAccess::lastRxPliHandledMs(se) == 1000);
        StreamEngineTestAccess::injectEncryptedFir(se, 222u, 1001u, 1u, 1300);
        assert(StreamEngineTestAccess::lastRxPliHandledMs(se) == 1300);
        assert(StreamEngineTestAccess::firPairCount(se) == 2);
    }

    // 18. Chat attachments: model round-trip, SSRF URL allowlist, proxy resize, PNG decode & anti-bomb.
    {
        const nlohmann::json msgJson = nlohmann::json::parse(R"({
            "id": "555",
            "attachments": [
                {
                    "id": "att1",
                    "filename": "photo.png",
                    "url": "https://cdn.discordapp.com/attachments/1/2/photo.png?ex=abc&is=def&hm=999",
                    "proxy_url": "https://media.discordapp.net/attachments/1/2/photo.png?ex=abc&is=def&hm=999",
                    "content_type": "image/png",
                    "width": 1920,
                    "height": 1080
                },
                {
                    "id": "att2",
                    "filename": "notes.pdf",
                    "url": "https://cdn.discordapp.com/attachments/1/2/notes.pdf?ex=abc",
                    "content_type": "application/pdf"
                },
                {
                    "id": "att3",
                    "filename": "vector.svg",
                    "url": "https://cdn.discordapp.com/attachments/1/2/vector.svg",
                    "content_type": "image/svg+xml"
                },
                {
                    "id": "att4",
                    "filename": "pic2.jpg",
                    "url": "https://cdn.discordapp.com/attachments/1/2/pic2.jpg",
                    "width": 800,
                    "height": 600
                },
                {
                    "id": "att5",
                    "filename": "overflow.png",
                    "url": "https://cdn.discordapp.com/attachments/1/2/overflow.png",
                    "content_type": "image/png"
                }
            ],
            "embeds": [
                {
                    "image": {
                        "url": "https://cdn.discordapp.com/attachments/1/2/embed.png",
                        "proxy_url": "https://images-ext-1.discordapp.net/external/xyz/embed.png",
                        "width": 640,
                        "height": 360
                    }
                }
            ]
        })");

        const auto extracted = extractDiscordAttachments(msgJson, "555");
        assert(extracted.size() == kMaxAttachmentsPerMessage);
        assert(extracted[0].isImage == true);
        assert(extracted[1].isImage == false);
        assert(extracted[2].isImage == false); // SVG rejected as image
        assert(extracted[3].isImage == true);
        assert(fallbackAttachmentSummary(extracted).empty());

        std::vector<MessageAttachment> fileOnly = { extracted[1] };
        assert(fallbackAttachmentSummary(fileOnly) == "[Adjunto: notes.pdf]");

        // Message JSON round-trip preserves attachments
        Message m{"555", "10", "20", "user", "", "2026-12-27T12:00:00Z", "av", "1", extracted};
        const auto mRound = messageFromJson(toJson(m));
        assert(mRound.attachments.size() == kMaxAttachmentsPerMessage);
        assert(mRound.attachments[0].width == 1920 && mRound.attachments[0].height == 1080);

        // SSRF allowlist & signed Discord proxy URL rewrite
        const std::string safeProxy = buildSafeDiscordImageUrl(extracted[0], 480, 320);
        assert(safeProxy.find("ex=abc&is=def&hm=999") != std::string::npos);
        assert(safeProxy.find("&format=png&width=480&height=270") != std::string::npos);

        assert(isAllowedDiscordImageUrl("https://cdn.discordapp.com/attachments/1/2/a.png?ex=1"));
        assert(isAllowedDiscordImageUrl("https://images-ext-2.discordapp.net/external/x/a.jpg"));
        assert(!isAllowedDiscordImageUrl("http://media.discordapp.net/attachments/1/2/a.png"));
        assert(!isAllowedDiscordImageUrl("https://evil.com/a.png"));
        assert(!isAllowedDiscordImageUrl("https://127.0.0.1/a.png"));
        assert(!isAllowedDiscordImageUrl("https://media.discordapp.net@evil.com/a.png"));
        assert(!isAllowedDiscordImageUrl("https://media.discordapp.net:8443/a.png"));
        assert(!isAllowedDiscordImageUrl("file:///etc/passwd"));
        assert(!isAllowedDiscordImageUrl("https://cdn.discordapp.com/a.png\r\nX-Test: 1"));

        // Cache key ignores volatile query signatures
        MessageAttachment aA = extracted[0];
        MessageAttachment aB = extracted[0];
        aB.proxyUrl = "https://media.discordapp.net/attachments/1/2/photo.png?ex=zzz&is=yyy&hm=000";
        assert(chatImageCacheKey(aA) == chatImageCacheKey(aB));

        // PNG decode (2x2), downsample (4x4 -> 2x2), truncation rejection, and anti-bomb (10000x10000)
        int outW = 0, outH = 0;
        std::vector<uint8_t> rgba;
        const auto png2x2 = encodeTestRgbaPng(2, 2);
        assert(decodePngChatImage(png2x2, 480, 320, outW, outH, rgba));
        assert(outW == 2 && outH == 2 && rgba.size() == 16u);

        const auto png4x4 = encodeTestRgbaPng(4, 4);
        assert(decodePngChatImage(png4x4, 2, 2, outW, outH, rgba));
        assert(outW == 2 && outH == 2 && rgba.size() == 16u);

        std::vector<uint8_t> truncated(png2x2.begin(), png2x2.begin() + static_cast<ptrdiff_t>(png2x2.size() / 2));
        assert(!decodePngChatImage(truncated, 480, 320, outW, outH, rgba));

        const auto bombPng = buildSyntheticPngBomb(10000u, 10000u);
        assert(!decodePngChatImage(bombPng, 480, 320, outW, outH, rgba));
    }

    // 19. IMG-1..IMG-10, TLS-1 & GRID-01 regression tests (SDL2 software renderer + FFmpeg + libcurl).
    {
        // IMG-1: Valid tiny 1x1 GIF89a decoded via FFmpeg fallback; oversized GIF/JPEG probed & rejected.
        static constexpr uint8_t kTinyGif1x1[] = {
            'G','I','F','8','9','a', 0x01,0x00, 0x01,0x00, 0x80,0x00,0x00,
            0xFF,0x00,0x00, 0x00,0x00,0x00,
            0x2C, 0x00,0x00,0x00,0x00, 0x01,0x00,0x01,0x00, 0x00,
            0x02, 0x02, 0x44, 0x01, 0x00, 0x3B
        };
        const std::vector<uint8_t> gif1x1(kTinyGif1x1, kTinyGif1x1 + sizeof(kTinyGif1x1));
        int outW = 0, outH = 0;
        std::vector<uint8_t> rgba;
        assert(probeImageDimensions(gif1x1, outW, outH) && outW == 1 && outH == 1);
        assert(ChatImageCacheTestAccess::decodeImageBytes(gif1x1, 480, 320, outW, outH, rgba));
        assert(outW == 1 && outH == 1 && rgba.size() == 4u);

        // Oversized GIF89a (5000x5000) rejected before decode allocation.
        std::vector<uint8_t> bigGif = gif1x1;
        bigGif[6] = 0x88; bigGif[7] = 0x13; // 5000 LE
        bigGif[8] = 0x88; bigGif[9] = 0x13; // 5000 LE
        assert(probeImageDimensions(bigGif, outW, outH) && outW == 5000 && outH == 5000);
        assert(!ChatImageCacheTestAccess::decodeImageBytes(bigGif, 480, 320, outW, outH, rgba));

        // Oversized JPEG SOF0 header (4096x4096) rejected before decode allocation.
        static constexpr uint8_t kOversizedJpegHeader[] = {
            0xFF, 0xD8, 0xFF, 0xC0, 0x00, 0x0B, 0x08,
            0x10, 0x00, // height 4096 BE
            0x10, 0x00, // width  4096 BE
            0x01, 0x01, 0x11, 0x00
        };
        const std::vector<uint8_t> bigJpg(kOversizedJpegHeader, kOversizedJpegHeader + sizeof(kOversizedJpegHeader));
        assert(probeImageDimensions(bigJpg, outW, outH) && outW == 4096 && outH == 4096);
        assert(!ChatImageCacheTestAccess::decodeImageBytes(bigJpg, 480, 320, outW, outH, rgba));

        // IMG-7: Complete 64x64 PNG passes; missing trailing 12-byte IEND fails; 4097x1 and 2049x2048 fail.
        const auto png64 = encodeTestRgbaPng(64, 64);
        assert(decodePngChatImage(png64, 480, 320, outW, outH, rgba));
        assert(outW == 64 && outH == 64 && rgba.size() == 64u * 64u * 4u);
        assert(png64.size() > 12u);
        std::vector<uint8_t> pngNoIend(png64.begin(), png64.end() - 12);
        assert(!decodePngChatImage(pngNoIend, 480, 320, outW, outH, rgba));

        const auto pngWide = encodeTestRgbaPng(4097, 1);
        assert(!decodePngChatImage(pngWide, 480, 320, outW, outH, rgba));
        const auto pngOverDim = buildSyntheticPngBomb(2049u, 2048u);
        assert(!decodePngChatImage(pngOverDim, 480, 320, outW, outH, rgba));

        // IMG-8 & IMG-9: Reject >1024 B URL individually, bust edited embed keys, preserve fragment/exact query, keep content clean.
        const std::string overUrl = "https://cdn.discordapp.com/attachments/1/2/" + std::string(1050, 'a') + ".png";
        const nlohmann::json img8Json = nlohmann::json::parse(
            std::string(R"({"id":"800","attachments":[)") +
            R"({"id":"801","filename":"too_long.png","url":")" + overUrl + R"(","content_type":"image/png"},)" +
            R"({"id":"802","filename":"good.png","url":"https://cdn.discordapp.com/attachments/1/2/good.png","content_type":"image/png"})" +
            R"(]})");
        const auto img8Atts = extractDiscordAttachments(img8Json, "800");
        assert(img8Atts.size() == 1 && img8Atts[0].id == "802");

        const nlohmann::json partialOverJson = {
            {"id", "803"},
            {"filename", "alt.png"},
            {"url", overUrl},
            {"proxy_url", "https://media.discordapp.net/attachments/1/2/alt.png?ex=1"},
            {"content_type", "image/png"}
        };
        const auto partialAtt = messageAttachmentFromJson(partialOverJson);
        assert(partialAtt.url.empty() && !partialAtt.proxyUrl.empty());

        MessageAttachment embA{"emb:900:0", "embed.png", "https://cdn.discordapp.com/a/1.png", "", "image/png", 100, 100, true};
        MessageAttachment embB{"emb:900:0", "embed.png", "https://cdn.discordapp.com/a/2.png", "", "image/png", 100, 100, true};
        assert(chatImageCacheKey(embA) != chatImageCacheKey(embB));

        MessageAttachment fragAtt{"901", "p.png", "", "https://media.discordapp.net/attachments/1/2/p.png?xformat=1&ex=a#top", "image/png", 640, 360, true};
        const std::string fragRewritten = buildSafeDiscordImageUrl(fragAtt, 480, 320);
        const size_t fmtPos = fragRewritten.find("&format=png&width=480&height=270");
        const size_t hashPos = fragRewritten.find("#top");
        assert(fmtPos != std::string::npos && hashPos != std::string::npos && fmtPos < hashPos);

        // IMG-2 & IMG-4: Pending queue/in-flight cap (32), retry on renewed signed URL, true LRU with SDL2 software renderer.
        ChatImageCache cache;
        ChatImageCacheTestAccess::setRunningFlag(cache, true);
        for (int i = 1; i <= 33; ++i) {
            MessageAttachment a;
            a.id = std::to_string(900000 + i);
            a.filename = "x.png";
            a.proxyUrl = "https://media.discordapp.net/attachments/1/2/x" + std::to_string(i) + ".png?ex=1";
            a.isImage = true;
            cache.request(a);
        }
        assert(ChatImageCacheTestAccess::pendingCount(cache) == ChatImageCache::kMaxPendingJobs);
        assert(ChatImageCacheTestAccess::inFlightCount(cache) == ChatImageCache::kMaxPendingJobs);
        assert(!ChatImageCacheTestAccess::isInFlight(cache, "900033"));
        ChatImageCacheTestAccess::popOnePending(cache);
        MessageAttachment att33{"900033", "x.png", "", "https://media.discordapp.net/attachments/1/2/x33.png?ex=1", "image/png", 0, 0, true};
        cache.request(att33);
        assert(ChatImageCacheTestAccess::pendingCount(cache) == ChatImageCache::kMaxPendingJobs);
        assert(ChatImageCacheTestAccess::isInFlight(cache, "900033"));

        // Transient failure suppressed for identical URL, retried immediately on renewed URL.
        ChatImageCacheTestAccess::markFailed(cache, "900100", "https://media.discordapp.net/attachments/1/2/r.png?format=png&width=480&height=320&ex=1");
        ChatImageCacheTestAccess::popOnePending(cache);
        const size_t beforeRetry = ChatImageCacheTestAccess::pendingCount(cache);
        MessageAttachment retrySame{"900100", "r.png", "", "https://media.discordapp.net/attachments/1/2/r.png?format=png&width=480&height=320&ex=1", "image/png", 0, 0, true};
        cache.request(retrySame);
        assert(ChatImageCacheTestAccess::pendingCount(cache) == beforeRetry);
        MessageAttachment retryNew{"900100", "r.png", "", "https://media.discordapp.net/attachments/1/2/r.png?format=png&width=480&height=320&ex=2", "image/png", 0, 0, true};
        cache.request(retryNew);
        assert(ChatImageCacheTestAccess::pendingCount(cache) == beforeRetry + 1);

        // SDL2 software renderer true LRU & eviction-before-alloc test (28 x 480x320 > 16 MiB cap).
        SDL_Surface* canvas = SDL_CreateRGBSurface(0, 64, 64, 32, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u);
        assert(canvas != nullptr);
        SDL_Renderer* swRenderer = SDL_CreateSoftwareRenderer(canvas);
        assert(swRenderer != nullptr);

        const size_t tileBytes = 480u * 320u * 4u;
        for (int i = 1; i <= 28; ++i) {
            if (i >= 2) {
                (void)cache.get("lru_1");
            }
            std::vector<uint8_t> pixels(tileBytes, 0x40u);
            ChatImageCacheTestAccess::enqueueReady(cache, "lru_" + std::to_string(i), "https://media.discordapp.net/lru/" + std::to_string(i), 480, 320, std::move(pixels));
            cache.pumpUploads(swRenderer);
            assert(ChatImageCacheTestAccess::totalTextureBytes(cache) <= ChatImageCache::kMaxCachedTextureBytes);
        }
        assert(cache.get("lru_1").texture != nullptr);
        assert(cache.get("lru_2").texture == nullptr);

        // Invalid upload clears in-flight key instead of stranding it.
        ChatImageCacheTestAccess::enqueueReady(cache, "bad_upload", "https://media.discordapp.net/bad", 16, 16, std::vector<uint8_t>(4, 0));
        assert(ChatImageCacheTestAccess::isInFlight(cache, "bad_upload"));
        cache.pumpUploads(swRenderer);
        assert(!ChatImageCacheTestAccess::isInFlight(cache, "bad_upload"));

        ChatImageCacheTestAccess::setRunningFlag(cache, false);
        cache.shutdown();
        SDL_DestroyRenderer(swRenderer);
        SDL_FreeSurface(canvas);

        // TLS-1: Fail-closed libcurl policy rejects missing or empty CA bundle before perform().
        CURL* curl = curl_easy_init();
        assert(curl != nullptr);
        std::string tlsErr;
        assert(!configureCurlTls(curl, true, "/nonexistent/pscordia_missing_ca_bundle.pem", tlsErr, true));
        assert(!tlsErr.empty());

        const std::string tmpCaEmpty = "pscordia_test_empty_ca.pem";
        {
            std::ofstream f(tmpCaEmpty, std::ios::binary | std::ios::trunc);
        }
        tlsErr.clear();
        assert(!configureCurlTls(curl, true, tmpCaEmpty, tlsErr, true));
        assert(!tlsErr.empty());
        std::remove(tmpCaEmpty.c_str());

        const std::string tmpCaValid = "pscordia_test_dummy_ca.pem";
        {
            std::ofstream f(tmpCaValid, std::ios::binary | std::ios::trunc);
            f << "-----BEGIN CERTIFICATE-----\nTEST\n-----END CERTIFICATE-----\n";
        }
        tlsErr.clear();
        assert(configureCurlTls(curl, true, tmpCaValid, tlsErr, true));
        std::remove(tmpCaValid.c_str());
        curl_easy_cleanup(curl);

        // GRID-01: Empty display_name stays empty (never falls back to user_id); numeric display_name preserved.
        const nlohmann::json spkEmptyJson = {
            {"user_id", "123456789012345678"},
            {"display_name", ""},
            {"avatar", ""}
        };
        const auto spkEmpty = voiceSpeakerFromJson(spkEmptyJson);
        assert(spkEmpty.userId == "123456789012345678" && spkEmpty.displayName.empty());
        const nlohmann::json spkNumJson = {
            {"user_id", "123456789012345678"},
            {"display_name", "12345"},
            {"avatar", ""}
        };
        const auto spkNum = voiceSpeakerFromJson(spkNumJson);
        assert(spkNum.displayName == "12345");
    }

    // 20. GoldHEN plugins.ini merge & AudioFrameServer PRX wire handshake (PSAI -> PSAU -> PSAK -> disconnect).
    {
        const std::string p = kInstalledAudioPluginPath;

        // Empty plugins.ini
        assert(mergeGoldHenPluginsIni("", p) == "[default]\n" + p + "\n");

        // Existing [default] with another plugin + other section preserved
        const std::string iniWithOther =
            "[default]\n/data/GoldHEN/plugins/fps.prx\n\n[CUSA28863]\n/data/GoldHEN/plugins/elden.prx\n";
        const std::string merged1 = mergeGoldHenPluginsIni(iniWithOther, p);
        assert(merged1.find("[default]\n/data/GoldHEN/plugins/fps.prx\n" + p + "\n") != std::string::npos);
        assert(merged1.find("[CUSA28863]\n/data/GoldHEN/plugins/elden.prx\n") != std::string::npos);

        // Idempotent re-run does not duplicate
        assert(mergeGoldHenPluginsIni(merged1, p) == merged1);

        // Commented entry is preserved and active line is added
        const std::string iniCommented = "[DEFAULT]\n#" + p + "\n";
        const std::string mergedCommented = mergeGoldHenPluginsIni(iniCommented, p);
        assert(mergedCommented == "[DEFAULT]\n#" + p + "\n" + p + "\n");

        // Other section without [default] creates [default] cleanly
        const std::string iniNoDefault = "[CUSA28863]\n/data/GoldHEN/plugins/patch.prx\n";
        const std::string mergedNoDefault = mergeGoldHenPluginsIni(iniNoDefault, p);
        assert(mergedNoDefault.find("[CUSA28863]\n/data/GoldHEN/plugins/patch.prx\n\n[default]\n" + p + "\n") == 0);

        // CRLF line endings preserved (FTP-3)
        const std::string iniCrlf = "[default]\r\n/data/GoldHEN/plugins/a.prx\r\n";
        const std::string mergedCrlf = mergeGoldHenPluginsIni(iniCrlf, p);
        assert(mergedCrlf == "[default]\r\n/data/GoldHEN/plugins/a.prx\r\n" + p + "\r\n");

        // Loopback AudioFrameServer handshake matching plugin/pscordia_audio.c wire sequence
        AudioFrameServer srv;
        assert(srv.start(0));
        const uint16_t srvPort = srv.boundPort();
        assert(srvPort > 0);

        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(srvPort);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        assert(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

        const uint32_t psai[2] { kAudioAckIdleMagic, 1u };
        assert(send(fd, psai, sizeof(psai), 0) == static_cast<ssize_t>(sizeof(psai)));

        bool clientReady = false;
        for (int i = 0; i < 40; ++i) {
            if (srv.hasClient()) {
                clientReady = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(clientReady);

        // Publish one 256-frame non-zero stereo grain and verify exact PSAU framing
        std::vector<int16_t> grain(256u * 2u, 1234);
        assert(srv.publishStereoGrain(grain.data(), 256u));

        uint8_t rx[8 + 256u * 4u] {};
        size_t got = 0;
        const auto rxDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (got < sizeof(rx) && std::chrono::steady_clock::now() < rxDeadline) {
            const ssize_t n = recv(fd, rx + got, sizeof(rx) - got, 0);
            assert(n > 0);
            got += static_cast<size_t>(n);
        }
        assert(got == sizeof(rx));
        uint32_t rxHdr[2] {};
        std::memcpy(rxHdr, rx, sizeof(rxHdr));
        assert(rxHdr[0] == kAudioPacketMagic && rxHdr[1] == 256u);

        // Send PSAK after playing grain; verify server keeps lease alive
        const uint32_t psak[2] { kAudioAckMagic, 1u };
        assert(send(fd, psak, sizeof(psak), 0) == static_cast<ssize_t>(sizeof(psak)));
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        assert(srv.hasClient());

        // Closing socket revokes lease cleanly
        close(fd);
        bool dropped = false;
        for (int i = 0; i < 40; ++i) {
            if (!srv.hasClient()) {
                dropped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(dropped);
        srv.stop();
    }

    // 21. PRX C11 worker host tests (PRX-1..4, AUD-2): failed create, reload, byte-by-byte 512f -> 2x PSAF, AudioOut reopen, notifications.
    {
        struct MockState {
            std::mutex mu;
            std::atomic<bool> failNextThreadCreate{true};
            std::atomic<bool> failNextAudioWrite{false};
            std::atomic<int> audOpenCount{0};
            std::atomic<int> audCloseCount{0};
            std::atomic<int> audWriteCount{0};
            std::atomic<int> audRealNonZeroWrites{0};
            std::atomic<int> openFds{0};
            std::atomic<uint16_t> bridgePort{0};
            std::vector<std::string> notifs;
            std::atomic<int> nextAudHandle{10};
        };
        static MockState ms;
        ms.failNextThreadCreate.store(true);
        ms.failNextAudioWrite.store(false);
        ms.audOpenCount.store(0);
        ms.audCloseCount.store(0);
        ms.audWriteCount.store(0);
        ms.audRealNonZeroWrites.store(0);
        ms.openFds.store(0);
        ms.notifs.clear();

        PscPrxHostOps ops {};
        ops.getpid = []() -> int32_t { return 42; };
        ops.get_app_info = [](int32_t, PscAppInfo* info) -> int32_t {
            std::memset(info, 0, sizeof(*info));
            std::memcpy(info->title_id, "CUSA28863", 9);
            return 0;
        };
        ops.send_notification = [](int32_t, PscNotifReq* req, size_t sz, int32_t) -> int32_t {
            assert(sz == 3120u);
            std::lock_guard<std::mutex> lk(ms.mu);
            ms.notifs.emplace_back(req->message);
            return 0;
        };
        ops.usleep = [](uint32_t us) -> int32_t {
            std::this_thread::sleep_for(std::chrono::microseconds(std::min<uint32_t>(us, 10000u)));
            return 0;
        };
        ops.now_ms = []() -> uint64_t {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        };
        ops.pthread_create = [](PscPthread* t, const void*, void* (*entry)(void*), void* arg, const char*) -> int32_t {
            if (ms.failNextThreadCreate.exchange(false)) {
                return -1;
            }
            pthread_t pt {};
            const int rc = pthread_create(&pt, nullptr, entry, arg);
            if (rc == 0) {
                *t = reinterpret_cast<void*>(pt);
            }
            return rc;
        };
        ops.pthread_join = [](PscPthread t, void** v) -> int32_t {
            return pthread_join(reinterpret_cast<pthread_t>(t), v);
        };
        ops.sysmod_load_internal = [](uint32_t) -> int32_t { return 0; };
        ops.user_service_init = [](void*) -> int32_t { return 0; };
        ops.user_service_get_login_list = [](int32_t* ids) -> int32_t {
            ids[0] = 0x10000001;
            return 0;
        };
        ops.audio_out_init = []() -> int32_t { return 0; };
        ops.audio_out_open = [](int32_t, int32_t, int32_t, uint32_t len, uint32_t freq, uint32_t) -> int32_t {
            assert(len == 256u && freq == 48000u);
            ms.audOpenCount.fetch_add(1);
            return ms.nextAudHandle.fetch_add(1);
        };
        ops.audio_out_set_volume = [](int32_t, int32_t, int32_t*) -> int32_t { return 0; };
        ops.audio_out_get_port_state = [](int32_t, void* st) -> int32_t {
            uint16_t routed = 1u;
            std::memcpy(st, &routed, sizeof(routed));
            return 0;
        };
        ops.audio_out_output = [](int32_t, const void* ptr) -> int32_t {
            const int idx = ms.audWriteCount.fetch_add(1);
            if (idx > 0 && ms.failNextAudioWrite.exchange(false)) {
                return -1;
            }
            const auto* s = static_cast<const int16_t*>(ptr);
            for (int i = 0; i < 512; ++i) {
                if (s[i] != 0) {
                    ms.audRealNonZeroWrites.fetch_add(1);
                    break;
                }
            }
            return 0;
        };
        ops.audio_out_close = [](int32_t) -> int32_t {
            ms.audCloseCount.fetch_add(1);
            return 0;
        };
        ops.sock_open = [](int32_t d, int32_t t, int32_t p) -> int32_t {
            const int fd = socket(d, t, p);
            if (fd >= 0) ms.openFds.fetch_add(1);
            return fd;
        };
        ops.sock_connect = [](int32_t fd, const struct psc_sockaddr* a, uint32_t) -> int32_t {
            const auto* in = reinterpret_cast<const struct psc_sockaddr_in*>(a);
            sockaddr_in dst {};
            dst.sin_family = AF_INET;
            dst.sin_port = in->sin_port;
            dst.sin_addr.s_addr = in->sin_addr.s_addr;
            return connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
        };
        ops.sock_fcntl = [](int32_t fd, int32_t cmd, int32_t arg) -> int32_t {
            return fcntl(fd, cmd, arg);
        };
        ops.sock_send = [](int32_t fd, const void* b, size_t l, int32_t f) -> int64_t {
            return static_cast<int64_t>(send(fd, b, l, f));
        };
        ops.sock_recv = [](int32_t fd, void* b, size_t l, int32_t f) -> int64_t {
            return static_cast<int64_t>(recv(fd, b, l, f));
        };
        ops.sock_setsockopt = [](int32_t fd, int32_t lv, int32_t op, const void* v, uint32_t ol) -> int32_t {
            return setsockopt(fd, lv, op, v, ol);
        };
        ops.sock_getsockopt = [](int32_t fd, int32_t lv, int32_t op, void* v, uint32_t* ol) -> int32_t {
            socklen_t sl = *ol;
            const int rc = getsockopt(fd, lv, op, v, &sl);
            *ol = sl;
            return rc;
        };
        ops.sock_poll = [](struct psc_pollfd* fds, uint32_t n, int32_t msTimeout) -> int32_t {
            pollfd hostFds[2] {};
            for (uint32_t i = 0; i < n; ++i) {
                hostFds[i].fd = fds[i].fd;
                hostFds[i].events = fds[i].events;
                hostFds[i].revents = 0;
            }
            const int rc = poll(hostFds, n, msTimeout);
            for (uint32_t i = 0; i < n; ++i) {
                fds[i].revents = hostFds[i].revents;
            }
            return rc;
        };
        ops.sock_shutdown = [](int32_t fd, int32_t how) -> int32_t { return shutdown(fd, how); };
        ops.sock_close = [](int32_t fd) -> int32_t {
            ms.openFds.fetch_sub(1);
            return close(fd);
        };
        ops.get_errno = []() -> int32_t { return errno; };
        ops.err_eintr = EINTR;
        ops.err_eagain = EAGAIN;
        ops.err_ewouldblock = EWOULDBLOCK;
        ops.err_einprogress = EINPROGRESS;
        ops.f_getfl = F_GETFL;
        ops.f_setfl = F_SETFL;
        ops.o_nonblock = O_NONBLOCK;
        ops.af_inet = AF_INET;
        ops.sock_stream = SOCK_STREAM;
        ops.ipproto_tcp = IPPROTO_TCP;
        ops.tcp_nodelay = TCP_NODELAY;
        ops.sol_socket = SOL_SOCKET;
        ops.so_error = SO_ERROR;
        ops.msg_nosignal = MSG_NOSIGNAL;
        ops.poll_in = POLLIN;
        ops.poll_out = POLLOUT;
        ops.poll_err = POLLERR;
        ops.poll_hup = POLLHUP;
        ops.poll_nval = POLLNVAL;

        // Start minimal mock bridge server to send fragmented 512-frame PSAU byte-by-byte and read PSAF.
        const int lsock = socket(AF_INET, SOCK_STREAM, 0);
        assert(lsock >= 0);
        int reuse = 1;
        setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in la {};
        la.sin_family = AF_INET;
        la.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &la.sin_addr);
        assert(bind(lsock, reinterpret_cast<sockaddr*>(&la), sizeof(la)) == 0);
        socklen_t ll = sizeof(la);
        assert(getsockname(lsock, reinterpret_cast<sockaddr*>(&la), &ll) == 0);
        assert(listen(lsock, 2) == 0);
        ops.bridge_port = ntohs(la.sin_port);
        psc_prx_set_host_ops(&ops);

        std::atomic<int> psafSeen{0};
        std::atomic<uint32_t> lastPsafFrames{0};
        std::thread mockSrv([&]() {
            const int c1 = accept(lsock, nullptr, nullptr);
            assert(c1 >= 0);
            uint32_t ack[2] {};
            assert(recv(c1, ack, sizeof(ack), MSG_WAITALL) == sizeof(ack));
            assert(ack[0] == kAudioAckIdleMagic);

            // Send 512-frame non-zero PSAU fragmented byte-by-byte.
            std::vector<uint8_t> pkt(8u + 512u * 4u, 0);
            const uint32_t hdr[2] { kAudioPacketMagic, 512u };
            std::memcpy(pkt.data(), hdr, 8u);
            for (size_t i = 8; i < pkt.size(); i += 2) {
                pkt[i] = 0x34;
                pkt[i + 1] = 0x12;
            }
            for (size_t i = 0; i < pkt.size(); ++i) {
                assert(send(c1, &pkt[i], 1, MSG_NOSIGNAL) == 1);
            }
            // Expect two cumulative PSAF ACKs: 256 then 512.
            for (int k = 0; k < 2; ++k) {
                if (recv(c1, ack, sizeof(ack), MSG_WAITALL) == sizeof(ack) && ack[0] == kAudioAckFramesMagic) {
                    psafSeen.fetch_add(1);
                    lastPsafFrames.store(ack[1]);
                }
            }
            // Trigger AudioOut error on next full packet to test close + reopen!
            ms.failNextAudioWrite.store(true);
            (void)send(c1, pkt.data(), pkt.size(), MSG_NOSIGNAL);
            close(c1);

            // Accept second connection after PRX reopens AudioOut.
            pollfd pf { lsock, POLLIN, 0 };
            if (poll(&pf, 1, 2000) > 0) {
                const int c2 = accept(lsock, nullptr, nullptr);
                if (c2 >= 0) {
                    (void)recv(c2, ack, sizeof(ack), MSG_WAITALL);
                    close(c2);
                }
            }
            close(lsock);
        });

        // PRX-1: failed create returns error and leaves state STOPPED so retry works!
        assert(psc_prx_plugin_load(0, nullptr) != 0);
        assert(psc_prx_get_state() == 0);
        assert(psc_prx_plugin_load(0, nullptr) == 0);
        assert(psc_prx_get_state() == 2);
        // Double load is a safe no-op.
        assert(psc_prx_plugin_load(0, nullptr) == 0);

        for (int i = 0; i < 150 && psafSeen.load() < 2; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        assert(psafSeen.load() == 2);
        assert(lastPsafFrames.load() == 512u);
        assert(ms.audRealNonZeroWrites.load() >= 2);

        // PRX-4: "cargado" comes before "activo", and "activo" fires only after real playback.
        {
            std::lock_guard<std::mutex> lk(ms.mu);
            assert(ms.notifs.size() >= 2);
            assert(ms.notifs[0].find("cargado") != std::string::npos);
            assert(ms.notifs[1].find("activo") != std::string::npos);
        }

        // Wait briefly for AudioOut error -> reopen, then double unload + clean reload.
        mockSrv.join();
        assert(psc_prx_plugin_unload(0, nullptr) == 0);
        assert(psc_prx_module_stop(0, nullptr) == 0);
        assert(psc_prx_get_state() == 0);
        assert(ms.audOpenCount.load() == ms.audCloseCount.load());
        assert(ms.openFds.load() == 0);
    }

    // 22. AudioFrameServer candidate arbitration (AUD-1), PSAF unacked-PCM lease expiry (AUD-5) & diag ring (AUD-3).
    {
        AudioFrameServer srv;
        assert(srv.start(0));
        const uint16_t port = srv.boundPort();
        auto dial = [&]() -> int {
            const int s = socket(AF_INET, SOCK_STREAM, 0);
            assert(s >= 0);
            sockaddr_in a {};
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            assert(connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
            return s;
        };

        const int c1 = dial();
        const uint32_t psai1[2] { kAudioAckIdleMagic, 1u };
        assert(send(c1, psai1, sizeof(psai1), 0) == sizeof(psai1));
        for (int i = 0; i < 40 && !srv.hasClient(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(srv.hasClient());
        const uint64_t gen1 = srv.activeGeneration();
        assert(gen1 == 1u);

        // Unverified candidate c2 must NOT evict valid owner c1 (AUD-1).
        const int c2 = dial();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        assert(srv.hasClient());
        assert(srv.activeGeneration() == gen1);

        // REL-3: stray PSAI candidate must NOT evict healthy active owner c1 (gen1).
        assert(send(c2, psai1, sizeof(psai1), 0) == sizeof(psai1));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        assert(srv.hasClient());
        assert(srv.activeGeneration() == gen1);
        close(c2);

        // Once c1 disconnects, a new candidate c3 promotes cleanly to gen2.
        close(c1);
        for (int i = 0; i < 40 && srv.hasClient(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(!srv.hasClient());
        const int c3 = dial();
        assert(send(c3, psai1, sizeof(psai1), 0) == sizeof(psai1));
        for (int i = 0; i < 40 && srv.activeGeneration() != 2u; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(srv.activeGeneration() == 2u);

        // AUD-5: 2 non-zero PSAU (512 frames), 1 partial PSAF(256), then 5 increasing PSAI -> expires at 80ms.
        std::vector<int16_t> nz(256u * 2u, 500);
        assert(srv.publishStereoGrain(nz.data(), 256u));
        assert(srv.publishStereoGrain(nz.data(), 256u));
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        const uint32_t partialAck[2] { kAudioAckFramesMagic, 256u };
        assert(send(c3, partialAck, sizeof(partialAck), 0) == sizeof(partialAck));
        for (uint32_t seq = 2; seq <= 7; ++seq) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            const uint32_t idle[2] { kAudioAckIdleMagic, seq };
            (void)send(c3, idle, sizeof(idle), MSG_NOSIGNAL);
        }
        assert(!srv.hasClient());
        close(c3);
        const auto ring = srv.snapshotDiagRing();
        assert(!ring.empty());
        srv.stop();
    }

    // 23. Strict loopback FTP fault-injection (FTP-1..3) + BOM/CRLF/commented plugins.ini.
    {
        const std::string p = kInstalledAudioPluginPath;
        const std::string bomCrlf = "\xEF\xBB\xBF[default] ; user section\r\n/data/GoldHEN/plugins/x.prx\r\n";
        const std::string bomMerged = mergeGoldHenPluginsIni(bomCrlf, p);
        assert(bomMerged.rfind("\xEF\xBB\xBF[default] ; user section\r\n", 0) == 0);
        assert(bomMerged.find(p + "\r\n") != std::string::npos);
        assert(mergeGoldHenPluginsIni(bomMerged, p) == bomMerged);

        // 65536-byte plugins.ini grows past kMaxPluginsIniBytes (installer rejects safely).
        const std::string hugeIni = "[default]\n" + std::string(kMaxPluginsIniBytes - 10u, 'a') + "\n";
        assert(mergeGoldHenPluginsIni(hugeIni, p).size() > kMaxPluginsIniBytes);

        auto runMockFtpCase = [&](const std::string& sizeReply,
                                  const std::string& retrReply,
                                  bool sendDataThenRst,
                                  bool multilineSize) -> FtpDownloadResult {
            const int ctrlL = socket(AF_INET, SOCK_STREAM, 0);
            assert(ctrlL >= 0);
            sockaddr_in ca {};
            ca.sin_family = AF_INET;
            ca.sin_port = 0;
            inet_pton(AF_INET, "127.0.0.1", &ca.sin_addr);
            assert(bind(ctrlL, reinterpret_cast<sockaddr*>(&ca), sizeof(ca)) == 0);
            socklen_t cl = sizeof(ca);
            assert(getsockname(ctrlL, reinterpret_cast<sockaddr*>(&ca), &cl) == 0);
            assert(listen(ctrlL, 1) == 0);
            const uint16_t ctrlPort = ntohs(ca.sin_port);

            std::thread srv([&]() {
                const int c = accept(ctrlL, nullptr, nullptr);
                assert(c >= 0);
                auto say = [&](const std::string& s) { (void)send(c, s.data(), s.size(), MSG_NOSIGNAL); };
                auto getLine = [&]() -> std::string {
                    std::string ln;
                    char ch = 0;
                    while (recv(c, &ch, 1, 0) == 1) {
                        if (ch == '\n') break;
                        if (ch != '\r') ln.push_back(ch);
                    }
                    return ln;
                };
                say("220 MockFTP\r\n");
                int dataL = -1;
                while (true) {
                    const std::string cmd = getLine();
                    if (cmd.empty()) break;
                    if (cmd.rfind("USER", 0) == 0) say("331 pwd\r\n");
                    else if (cmd.rfind("PASS", 0) == 0) say("230 ok\r\n");
                    else if (cmd.rfind("TYPE", 0) == 0) say("200 ok\r\n");
                    else if (cmd.rfind("SIZE", 0) == 0) {
                        if (multilineSize) {
                            say("213-info\r\n226 fake terminator\r\n213 5\r\n");
                        } else {
                            say(sizeReply + "\r\n");
                        }
                    } else if (cmd.rfind("PASV", 0) == 0) {
                        dataL = socket(AF_INET, SOCK_STREAM, 0);
                        sockaddr_in da {};
                        da.sin_family = AF_INET;
                        da.sin_port = 0;
                        inet_pton(AF_INET, "127.0.0.1", &da.sin_addr);
                        assert(bind(dataL, reinterpret_cast<sockaddr*>(&da), sizeof(da)) == 0);
                        socklen_t dl = sizeof(da);
                        assert(getsockname(dataL, reinterpret_cast<sockaddr*>(&da), &dl) == 0);
                        assert(listen(dataL, 1) == 0);
                        const uint16_t dp = ntohs(da.sin_port);
                        char pbuf[64];
                        std::snprintf(pbuf, sizeof(pbuf), "227 (127,0,0,1,%u,%u)\r\n", dp >> 8, dp & 0xFF);
                        say(pbuf);
                    } else if (cmd.rfind("RETR", 0) == 0) {
                        say(retrReply + "\r\n");
                        if (retrReply.rfind("150", 0) == 0 && dataL >= 0) {
                            const int df = accept(dataL, nullptr, nullptr);
                            if (df >= 0) {
                                if (sendDataThenRst) {
                                    (void)send(df, "1234567", 7, MSG_NOSIGNAL);
                                    linger lg { 1, 0 };
                                    setsockopt(df, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
                                    close(df);
                                } else {
                                    (void)send(df, "hello", 5, MSG_NOSIGNAL);
                                    shutdown(df, SHUT_WR);
                                    close(df);
                                }
                            }
                            close(dataL);
                            dataL = -1;
                            say("226 Transfer complete\r\n");
                        }
                    } else if (cmd.rfind("QUIT", 0) == 0) {
                        say("221 bye\r\n");
                        break;
                    }
                }
                if (dataL >= 0) close(dataL);
                close(c);
                close(ctrlL);
            });

            FtpDownloadResult r = ftpDownloadFromLoopback(ctrlPort, "/data/GoldHEN/plugins.ini", kMaxPluginsIniBytes, 5);
            srv.join();
            return r;
        };

        assert(runMockFtpCase("213 100", "550 Permission denied", false, false).status == FtpDownloadStatus::Error);
        assert(runMockFtpCase("550 Permission denied", "550 Permission denied", false, false).status == FtpDownloadStatus::Error);
        assert(runMockFtpCase("550 File not found", "550 File not found", false, false).status == FtpDownloadStatus::MissingConfirmed);
        assert(runMockFtpCase("213 7", "150 Opening", true, false).status == FtpDownloadStatus::Error);
        const auto multiRes = runMockFtpCase("", "150 Opening", false, true);
        assert(multiRes.status == FtpDownloadStatus::Complete && multiRes.data == "hello");
    }

    // 24. IMG-8 non-duplicate width/height query parameters.
    {
        MessageAttachment partialParams{
            "905", "p.png", "", "https://media.discordapp.net/attachments/1/2/p.png?width=999&ex=a#top",
            "image/png", 640, 360, true
        };
        const std::string out = buildSafeDiscordImageUrl(partialParams, 480, 320);
        assert(out.find("width=999") != std::string::npos);
        assert(out.find("width=480") == std::string::npos);
        assert(out.find("&format=png&height=270#top") != std::string::npos);
    }

    // 25. Session-relative PSAF stability (no 25ms churn/drift) & legacy PSAK fallback.
    {
        // 25a: Pre-warmed Ps4Audio (playbackFramesPlayed() > 0) + silent/active/silent burst stays on gen 1.
        AudioConfig acfg;
        Ps4Audio fgAudio;
        assert(fgAudio.init(1, acfg, false, false));
        std::vector<int16_t> nzGrain(256u * 2u, 1200);
        std::vector<int16_t> zeroGrain(256u * 2u, 0);
        for (int i = 0; i < 3; ++i) {
            assert(fgAudio.writeRawStereoSamples(nzGrain.data(), nzGrain.size()));
        }
        for (int i = 0; i < 100 && fgAudio.playbackFramesPlayed() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(fgAudio.playbackFramesPlayed() > 0);
        assert(fgAudio.isPlaybackHealthy());

        AudioFrameServer srv;
        assert(srv.start(0));
        AudioFrameClient client;
        client.setActive(true, &fgAudio, srv.boundPort());
        for (int i = 0; i < 200 && !srv.hasClient(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(srv.hasClient());
        const uint64_t gen0 = srv.activeGeneration();
        assert(gen0 == 1u);

        for (int i = 0; i < 10; ++i) {
            assert(srv.publishStereoGrain(zeroGrain.data(), 256u));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            assert(srv.hasClient());
            assert(srv.activeGeneration() == gen0);
        }
        for (int i = 0; i < 48; ++i) {
            assert(srv.publishStereoGrain(nzGrain.data(), 256u));
            std::this_thread::sleep_for(std::chrono::milliseconds(6));
            assert(srv.hasClient());
            assert(srv.activeGeneration() == gen0);
        }
        for (int i = 0; i < 10; ++i) {
            assert(srv.publishStereoGrain(zeroGrain.data(), 256u));
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            assert(srv.hasClient());
            assert(srv.activeGeneration() == gen0);
        }
        for (int i = 0; i < 12; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            assert(srv.hasClient());
            assert(srv.activeGeneration() == gen0);
        }
        client.setActive(false, nullptr);
        srv.stop();
        fgAudio.shutdown();

        // 25b: Legacy daemon (rejects PSAF on conn 1) -> AudioFrameClient falls back to PSAK on conn 2.
        const int mockL = socket(AF_INET, SOCK_STREAM, 0);
        assert(mockL >= 0);
        int one = 1;
        setsockopt(mockL, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in ma {};
        ma.sin_family = AF_INET;
        ma.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &ma.sin_addr);
        assert(bind(mockL, reinterpret_cast<sockaddr*>(&ma), sizeof(ma)) == 0);
        socklen_t ml = sizeof(ma);
        assert(getsockname(mockL, reinterpret_cast<sockaddr*>(&ma), &ml) == 0);
        assert(listen(mockL, 4) == 0);
        const uint16_t mockPort = ntohs(ma.sin_port);

        std::atomic<bool> sawPsafOnConn1{false};
        std::atomic<bool> sawPsakOnConn2{false};
        std::atomic<bool> conn2StayedOpen{false};
        std::atomic<bool> stopMock{false};

        auto recvExact8 = [&](int fd, uint32_t out[2], int timeoutMs) -> bool {
            uint8_t buf[8] {};
            size_t got = 0;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
            while (got < sizeof(buf) && !stopMock.load(std::memory_order_relaxed)) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) return false;
                pollfd pfd {};
                pfd.fd = fd;
                pfd.events = POLLIN;
                const int prc = poll(&pfd, 1, 10);
                if (prc > 0 && (pfd.revents & POLLIN) != 0) {
                    const ssize_t n = recv(fd, buf + got, sizeof(buf) - got, 0);
                    if (n <= 0) return false;
                    got += static_cast<size_t>(n);
                } else if (prc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                    return false;
                }
            }
            if (got != sizeof(buf)) return false;
            std::memcpy(out, buf, sizeof(buf));
            return true;
        };

        auto sendPsau = [&](int fd) -> bool {
            const uint32_t hdr[2] { kAudioPacketMagic, 256u };
            if (send(fd, hdr, sizeof(hdr), MSG_NOSIGNAL) != sizeof(hdr)) return false;
            const size_t bytes = nzGrain.size() * sizeof(int16_t);
            return send(fd, nzGrain.data(), bytes, MSG_NOSIGNAL) == static_cast<ssize_t>(bytes);
        };

        std::thread mockSrv([&]() {
            int connIdx = 0;
            while (connIdx < 2 && !stopMock.load(std::memory_order_relaxed)) {
                pollfd lpfd {};
                lpfd.fd = mockL;
                lpfd.events = POLLIN;
                if (poll(&lpfd, 1, 20) <= 0) continue;
                const int c = accept(mockL, nullptr, nullptr);
                if (c < 0) continue;
                ++connIdx;
                uint32_t ack[2] {};
                if (!recvExact8(c, ack, 1000) || ack[0] != kAudioAckIdleMagic) {
                    close(c);
                    continue;
                }
                if (!sendPsau(c)) {
                    close(c);
                    continue;
                }
                if (connIdx == 1) {
                    while (!stopMock.load(std::memory_order_relaxed)) {
                        if (!recvExact8(c, ack, 1000)) break;
                        if (ack[0] == kAudioAckIdleMagic) continue;
                        if (ack[0] == kAudioAckFramesMagic) {
                            sawPsafOnConn1.store(true, std::memory_order_release);
                        }
                        break;
                    }
                    close(c);
                } else {
                    while (!stopMock.load(std::memory_order_relaxed)) {
                        if (!recvExact8(c, ack, 1000)) break;
                        if (ack[0] == kAudioAckIdleMagic) continue;
                        if (ack[0] == kAudioAckMagic) {
                            sawPsakOnConn2.store(true, std::memory_order_release);
                            if (sendPsau(c)) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                                uint32_t nextAck[2] {};
                                if (recvExact8(c, nextAck, 200) &&
                                    (nextAck[0] == kAudioAckMagic || nextAck[0] == kAudioAckIdleMagic)) {
                                    conn2StayedOpen.store(true, std::memory_order_release);
                                }
                            }
                        }
                        break;
                    }
                    close(c);
                }
            }
            close(mockL);
        });

        Ps4Audio fgAudio2;
        assert(fgAudio2.init(1, acfg, false, false));
        for (int i = 0; i < 100 && !fgAudio2.isPlaybackHealthy(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(fgAudio2.isPlaybackHealthy());

        AudioFrameClient client2;
        client2.setActive(true, &fgAudio2, mockPort);
        for (int i = 0; i < 200 && !(sawPsafOnConn1.load(std::memory_order_acquire) &&
                                     sawPsakOnConn2.load(std::memory_order_acquire) &&
                                     conn2StayedOpen.load(std::memory_order_acquire)); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        stopMock.store(true, std::memory_order_release);
        client2.setActive(false, nullptr);
        mockSrv.join();
        fgAudio2.shutdown();

        assert(sawPsafOnConn1.load());
        assert(sawPsakOnConn2.load());
        assert(conn2StayedOpen.load());
    }

    // 26. SemVer compareDaemonVersion (UPD-1), safe JSON parse (IPC-1) & isVisibleGuildChannel (CH-1).
    {
        using ipc::compareDaemonVersion;
        assert(compareDaemonVersion("") == DaemonVersionRelation::Legacy);
        assert(compareDaemonVersion("1.6.1", "1.6.2") == DaemonVersionRelation::Older);
        assert(compareDaemonVersion("1.6.2", "1.6.2") == DaemonVersionRelation::Same);
        assert(compareDaemonVersion("1.7.0", "1.6.2") == DaemonVersionRelation::Newer);
        assert(compareDaemonVersion("1.6", "1.6.2") == DaemonVersionRelation::Unknown);
        assert(compareDaemonVersion("1.6.2-beta", "1.6.2") == DaemonVersionRelation::Unknown);
        assert(compareDaemonVersion("abc", "1.6.2") == DaemonVersionRelation::Unknown);

        DaemonStateSnapshot s;
        s.daveEnabled = true;
        s.isEmbedded = true;
        s.daemonVersion = kDaemonBuildVersion;
        const auto j = ipc::makeEventStateSnapshot(s);
        DaemonStateSnapshot parsed;
        assert(ipc::parseStateSnapshotSafe(j, parsed));
        assert(parsed.daemonVersion == kDaemonBuildVersion);
        assert(parsed.daveEnabled == true);
        assert(parsed.isEmbedded == true);

        nlohmann::json legacy = j;
        legacy.erase("daemon_version");
        DaemonStateSnapshot parsedLegacy;
        assert(ipc::parseStateSnapshotSafe(legacy, parsedLegacy));
        assert(parsedLegacy.daemonVersion.empty());

        // Malformed types (null / integer) must NEVER throw nlohmann::json::type_error.302 (IPC-1).
        nlohmann::json badNull = j;
        badNull["daemon_version"] = nullptr;
        DaemonStateSnapshot parsedNull;
        assert(ipc::parseStateSnapshotSafe(badNull, parsedNull));
        assert(parsedNull.daemonVersion.empty());

        nlohmann::json badInt = j;
        badInt["daemon_version"] = 123;
        DaemonStateSnapshot parsedInt;
        assert(ipc::parseStateSnapshotSafe(badInt, parsedInt));
        assert(parsedInt.daemonVersion.empty());

        // CH-1 unified channel visibility predicate.
        Channel vis{"1", "g", "general", ChannelType::GuildText, 0};
        Channel hid{"2", "g", "__hidden__", ChannelType::GuildText, 1};
        Channel vc{"3", "g", "Voice", ChannelType::GuildVoice, 2};
        assert(isVisibleGuildChannel(vis));
        assert(!isVisibleGuildChannel(hid));
        assert(isVisibleGuildChannel(vc));
    }

    // 27. FTP-1 transactional install/rollback fault injection & UPD-2 receipt truthfulness.
    {
        const std::string tmpDir = "/tmp/psc_ftp_test_" + std::to_string(static_cast<long long>(getpid()));
        mkdir(tmpDir.c_str(), 0777);
        const std::string locBin = tmpDir + "/eboot.bin";
        const std::string locSfo = tmpDir + "/param.sfo";
        const std::string locPrx = tmpDir + "/audio.prx";
        const std::string markerPath = tmpDir + "/daemon_installed.txt";
        auto writeFile = [](const std::string& p, const std::string& data) {
            std::ofstream f(p, std::ios::binary | std::ios::trunc);
            assert(f.is_open());
            f.write(data.data(), static_cast<std::streamsize>(data.size()));
        };
        const std::string newBinData(2048, 'N');
        const std::string newSfoData(128, 'S');
        const std::string newPrxData(512, 'P');
        writeFile(locBin, newBinData);
        writeFile(locSfo, newSfoData);
        writeFile(locPrx, newPrxData);

        struct MockFtpCfg {
            bool sizeDeniedOnBin = false;
            bool size451OnBin = false;
            bool sizeFailedToOpenOnBin = false;
            bool dropAfterBakRnto = false;
            bool dropBeforeBakRnto = false;
            bool rejectSfoPromote = false;
            bool rejectDeleOnNewTarget = false;
            bool targetBinInitiallyAbsent = false;
            bool sameSizeOriginalBin = false;
            bool loseBinBakOnPromote = false;
            bool failRetrIniBak = false;
            bool goldHenV22MissingReply = false;
            size_t selfDecryptSizeDelta = 0;
            int pauseDrainOnceMs = 0;
            int totalTimeoutSec = 5;
            std::string customLocalBinPath;
            std::string initialIniBak;
            std::string concurrentCreateIniOnTmpStor;
            std::string instanceId;
        };

        auto runTxCase = [&](const MockFtpCfg& cfg,
                             bool withPrx,
                             bool preCancel,
                             bool& outOk,
                             std::string& outMsg,
                             std::map<std::string, std::string>& outFs,
                             bool& outSawDeleOnBin) {
            std::mutex fsMu;
            std::map<std::string, std::string> fs;
            if (!cfg.targetBinInitiallyAbsent) {
                fs["/sys/eboot.bin"] = cfg.sameSizeOriginalBin
                    ? std::string(newBinData.size(), 'O')
                    : std::string(1024, 'O');
            }
            fs["/sys/sce_sys/param.sfo"] = std::string(96, 'Q');
            if (!cfg.initialIniBak.empty()) {
                fs["/data/GoldHEN/plugins.ini.psc_bak"] = cfg.initialIniBak;
            }
            outSawDeleOnBin = false;

            const int ls = socket(AF_INET, SOCK_STREAM, 0);
            assert(ls >= 0);
            int one = 1;
            setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            sockaddr_in la {};
            la.sin_family = AF_INET;
            la.sin_port = 0;
            inet_pton(AF_INET, "127.0.0.1", &la.sin_addr);
            assert(bind(ls, reinterpret_cast<sockaddr*>(&la), sizeof(la)) == 0);
            socklen_t ll = sizeof(la);
            assert(getsockname(ls, reinterpret_cast<sockaddr*>(&la), &ll) == 0);
            assert(listen(ls, 4) == 0);
            const uint16_t port = ntohs(la.sin_port);

            std::atomic<bool> stopSrv{false};
            std::atomic<bool> droppedOnce{false};
            std::thread srv([&]() {
                while (!stopSrv.load(std::memory_order_relaxed)) {
                    pollfd pf { ls, POLLIN, 0 };
                    if (poll(&pf, 1, 20) <= 0) continue;
                    const int c = accept(ls, nullptr, nullptr);
                    if (c < 0) continue;
                    auto sendLine = [&](const std::string& l) {
                        const std::string w = l + "\r\n";
                        (void)send(c, w.data(), w.size(), MSG_NOSIGNAL);
                    };
                    auto readLine = [&](std::string& out) -> bool {
                        out.clear();
                        char ch = 0;
                        while (true) {
                            pollfd rpf { c, POLLIN, 0 };
                            if (poll(&rpf, 1, 100) <= 0) {
                                if (stopSrv.load(std::memory_order_relaxed)) return false;
                                continue;
                            }
                            const ssize_t n = recv(c, &ch, 1, 0);
                            if (n <= 0) return false;
                            if (ch == '\n') break;
                            if (ch != '\r') out.push_back(ch);
                        }
                        return true;
                    };
                    sendLine("220 mock-ftp");
                    int dataLs = -1;
                    std::string rnfrPath;
                    std::string line;
                    while (readLine(line)) {
                        if (line.rfind("USER ", 0) == 0) {
                            sendLine("230 ok");
                        } else if (line == "TYPE I") {
                            sendLine("200 ok");
                        } else if (line == "MTRW" || line.rfind("MKD ", 0) == 0 || line.rfind("SITE ", 0) == 0) {
                            sendLine("250 ok");
                        } else if (line == "QUIT") {
                            sendLine("221 bye");
                            break;
                        } else if (line == "PASV") {
                            if (dataLs >= 0) close(dataLs);
                            dataLs = socket(AF_INET, SOCK_STREAM, 0);
                            sockaddr_in da {};
                            da.sin_family = AF_INET;
                            da.sin_port = 0;
                            inet_pton(AF_INET, "127.0.0.1", &da.sin_addr);
                            assert(bind(dataLs, reinterpret_cast<sockaddr*>(&da), sizeof(da)) == 0);
                            socklen_t dl = sizeof(da);
                            assert(getsockname(dataLs, reinterpret_cast<sockaddr*>(&da), &dl) == 0);
                            assert(listen(dataLs, 1) == 0);
                            const uint16_t dp = ntohs(da.sin_port);
                            sendLine("227 Entering Passive Mode (127,0,0,1," +
                                     std::to_string(dp >> 8) + "," + std::to_string(dp & 0xFF) + ")");
                        } else if (line.rfind("STOR ", 0) == 0) {
                            const std::string p = line.substr(5);
                            const int dc = accept(dataLs, nullptr, nullptr);
                            if (cfg.pauseDrainOnceMs > 0) {
                                int rcvBuf = 65536;
                                setsockopt(dc, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
                            }
                            sendLine("150 open");
                            std::string body;
                            char buf[4096];
                            ssize_t n = 0;
                            bool paused = false;
                            while ((n = recv(dc, buf, sizeof(buf), 0)) > 0) {
                                body.append(buf, static_cast<size_t>(n));
                                if (!paused && cfg.pauseDrainOnceMs > 0 && body.size() >= 16384u) {
                                    paused = true;
                                    std::this_thread::sleep_for(std::chrono::milliseconds(cfg.pauseDrainOnceMs));
                                }
                            }
                            close(dc);
                            close(dataLs);
                            dataLs = -1;
                            {
                                std::lock_guard<std::mutex> lk(fsMu);
                                fs[p] = body;
                                if (!cfg.concurrentCreateIniOnTmpStor.empty() &&
                                    p.rfind("/data/GoldHEN/plugins.ini.psc_tmp_", 0) == 0) {
                                    fs["/data/GoldHEN/plugins.ini"] = cfg.concurrentCreateIniOnTmpStor;
                                }
                            }
                            sendLine("226 done");
                        } else if (line.rfind("RETR ", 0) == 0) {
                            const std::string p = line.substr(5);
                            if (p == "/data/GoldHEN/plugins.ini.psc_bak" && cfg.failRetrIniBak) {
                                if (dataLs >= 0) { close(dataLs); dataLs = -1; }
                                sendLine("451 Read error");
                                continue;
                            }
                            std::string body;
                            bool exists = false;
                            {
                                std::lock_guard<std::mutex> lk(fsMu);
                                auto it = fs.find(p);
                                if (it != fs.end()) {
                                    exists = true;
                                    body = it->second;
                                }
                            }
                            if (!exists) {
                                if (dataLs >= 0) { close(dataLs); dataLs = -1; }
                                sendLine(cfg.goldHenV22MissingReply
                                             ? "550 Requested action not taken. File unavailable."
                                             : "550 File not found");
                            } else {
                                const int dc = accept(dataLs, nullptr, nullptr);
                                sendLine("150 open");
                                if (!body.empty()) (void)send(dc, body.data(), body.size(), MSG_NOSIGNAL);
                                close(dc);
                                close(dataLs);
                                dataLs = -1;
                                sendLine("226 done");
                            }
                        } else if (line.rfind("SIZE ", 0) == 0) {
                            const std::string p = line.substr(5);
                            if (p == "/sys/eboot.bin" && cfg.sizeDeniedOnBin) {
                                sendLine("550 Permission denied");
                            } else if (p == "/sys/eboot.bin" && cfg.size451OnBin) {
                                sendLine("451 Local error");
                            } else if (p == "/sys/eboot.bin" && cfg.sizeFailedToOpenOnBin) {
                                sendLine("550 Failed to open");
                            } else {
                                std::lock_guard<std::mutex> lk(fsMu);
                                auto it = fs.find(p);
                                if (it != fs.end()) {
                                    size_t reportedSz = it->second.size();
                                    if (cfg.selfDecryptSizeDelta > 0 &&
                                        it->second.size() >= 4u &&
                                        static_cast<unsigned char>(it->second[0]) == 0x4Fu &&
                                        static_cast<unsigned char>(it->second[1]) == 0x15u &&
                                        static_cast<unsigned char>(it->second[2]) == 0x3Du &&
                                        static_cast<unsigned char>(it->second[3]) == 0x1Du) {
                                        reportedSz += cfg.selfDecryptSizeDelta;
                                    }
                                    sendLine("213 " + std::to_string(reportedSz));
                                } else {
                                    sendLine(cfg.goldHenV22MissingReply
                                                 ? "550 Requested action not taken. File unavailable."
                                                 : "550 File not found");
                                }
                            }
                        } else if (line.rfind("RNFR ", 0) == 0) {
                            rnfrPath = line.substr(5);
                            std::lock_guard<std::mutex> lk(fsMu);
                            if (fs.find(rnfrPath) != fs.end()) sendLine("350 ready");
                            else sendLine("550 File not found");
                        } else if (line.rfind("RNTO ", 0) == 0) {
                            const std::string dst = line.substr(5);
                            if (dst == "/sys/eboot.bin.psc_bak" && cfg.dropBeforeBakRnto && !droppedOnce.exchange(true)) {
                                break;  // Drop BEFORE moving target to backup.
                            }
                            if (dst == "/sys/sce_sys/param.sfo" && cfg.rejectSfoPromote &&
                                rnfrPath.find(".psc_tmp_") != std::string::npos) {
                                sendLine("550 Rename rejected");
                                continue;
                            }
                            {
                                std::lock_guard<std::mutex> lk(fsMu);
                                fs[dst] = fs[rnfrPath];
                                fs.erase(rnfrPath);
                                if (dst == "/sys/eboot.bin" && cfg.loseBinBakOnPromote) {
                                    fs.erase("/sys/eboot.bin.psc_bak");
                                }
                            }
                            if (dst == "/sys/eboot.bin.psc_bak" && cfg.dropAfterBakRnto && !droppedOnce.exchange(true)) {
                                break;  // Drop AFTER moving target to backup.
                            }
                            sendLine("250 renamed");
                        } else if (line.rfind("DELE ", 0) == 0) {
                            const std::string p = line.substr(5);
                            if (p == "/sys/eboot.bin") {
                                outSawDeleOnBin = true;
                                if (cfg.rejectDeleOnNewTarget) {
                                    sendLine("550 Delete rejected");
                                    continue;
                                }
                            }
                            std::lock_guard<std::mutex> lk(fsMu);
                            if (fs.erase(p) > 0) sendLine("250 deleted");
                            else sendLine("550 File not found");
                        } else {
                            sendLine("502 unsupported");
                        }
                    }
                    if (dataLs >= 0) close(dataLs);
                    close(c);
                }
                close(ls);
            });

            DaemonInstallSpec spec;
            spec.ftpPort = port;
            spec.localDaemonBin = cfg.customLocalBinPath.empty() ? locBin : cfg.customLocalBinPath;
            spec.localDaemonSfo = locSfo;
            if (withPrx) spec.localPluginBin = locPrx;
            spec.remoteDaemonDir = "/sys";
            spec.remoteDaemonBin = "/sys/eboot.bin";
            spec.remoteDaemonSfo = "/sys/sce_sys/param.sfo";
            spec.remotePluginDir = "/data/GoldHEN/plugins";
            spec.remotePluginBin = "/data/GoldHEN/plugins/pscordia_audio.prx";
            spec.remotePluginsIni = "/data/GoldHEN/plugins.ini";
            spec.markerPath = markerPath;
            spec.versionTag = "1.6.2";
            spec.instanceId = cfg.instanceId;
            spec.sendMtrw = false;
            spec.sendChmod = false;
            spec.totalTimeoutSec = cfg.totalTimeoutSec;
            spec.rollbackTimeoutSec = 5;

            std::atomic<bool> cancelFlag{preCancel};
            outOk = installDaemonViaFtpCustom(spec, outMsg, false, &cancelFlag);
            stopSrv.store(true, std::memory_order_release);
            srv.join();
            std::lock_guard<std::mutex> lk(fsMu);
            outFs = fs;
        };

        // 27a: SIZE 550 Permission denied aborts BEFORE mutating & never deletes original.
        {
            MockFtpCfg cfg; cfg.sizeDeniedOnBin = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, false, ok, msg, fs, sawDele);
            assert(!ok && !sawDele && fs["/sys/eboot.bin"] == std::string(1024, 'O'));
        }
        // 27b: SIZE 451 Local error preserves originals.
        {
            MockFtpCfg cfg; cfg.size451OnBin = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, false, ok, msg, fs, sawDele);
            assert(!ok && !sawDele && fs["/sys/eboot.bin"] == std::string(1024, 'O'));
        }
        // 27c: Disconnect BEFORE RNTO fails closed while preserving original;
        // disconnect AFTER RNTO reconnects, restores backup, and verifies rollback.
        {
            MockFtpCfg cfg; cfg.dropBeforeBakRnto = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, false, ok, msg, fs, sawDele);
            assert(!ok && !sawDele);
            assert(fs["/sys/eboot.bin"] == std::string(1024, 'O'));
        }
        {
            MockFtpCfg cfg; cfg.dropAfterBakRnto = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, false, ok, msg, fs, sawDele);
            assert(!ok && msg.find("rollback verified") != std::string::npos);
            assert(fs["/sys/eboot.bin"] == std::string(1024, 'O'));
        }
        // 27d: Newly created target with DELE rejected -> MUST NOT claim rollback verified.
        {
            MockFtpCfg cfg; cfg.targetBinInitiallyAbsent = true; cfg.rejectSfoPromote = true; cfg.rejectDeleOnNewTarget = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, false, ok, msg, fs, sawDele);
            assert(!ok && sawDele && msg.find("rollback verified") == std::string::npos);
        }
        // 27e: Failure promoting SFO after eboot.bin promoted -> eboot.bin restored & verified.
        {
            MockFtpCfg cfg; cfg.rejectSfoPromote = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, false, ok, msg, fs, sawDele);
            assert(!ok && msg.find("rollback verified") != std::string::npos);
            assert(fs["/sys/eboot.bin"] == std::string(1024, 'O'));
            assert(fs["/sys/sce_sys/param.sfo"] == std::string(96, 'Q'));
        }
        // 27f: Pre-promote cancel aborts without mutating targets.
        {
            MockFtpCfg cfg;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, true, ok, msg, fs, sawDele);
            assert(!ok && fs["/sys/eboot.bin"] == std::string(1024, 'O'));
        }
        // 27g: Happy path WITHOUT PRX and WITH PRX -> truthful message & VERSION/INSTANCE receipt.
        {
            MockFtpCfg cfg;
            cfg.instanceId = "inst-27g-1";
            bool ok = false, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, false, ok, msg, fs, sawDele);
            assert(ok && msg.find("Plugin") == std::string::npos);
            const DaemonInstallReceipt rec = readInstalledDaemonReceipt(markerPath.c_str());
            assert(rec.version == "1.6.2");
            assert(rec.instanceId == "inst-27g-1");
            assert(fs["/sys/eboot.bin"] == newBinData);
        }
        {
            MockFtpCfg cfg;
            bool ok = false, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, true, false, ok, msg, fs, sawDele);
            assert(ok && msg.find("Plugin") != std::string::npos);
            assert(readInstalledDaemonReceiptVersion(markerPath.c_str()) == "1.6.2");
            assert(fs["/data/GoldHEN/plugins/pscordia_audio.prx"] == newPrxData);
        }
        // 27h: Only plugins.ini.psc_bak exists (with foreign plugins + comments + CUSA28863) -> preserved & merged!
        {
            const std::string bakIni =
                "# user header\n"
                "[default]\n"
                "/data/GoldHEN/plugins/other.prx\n"
                "\n"
                "[CUSA28863]\n"
                "/data/GoldHEN/plugins/elden_mod.prx\n";
            MockFtpCfg cfg; cfg.initialIniBak = bakIni;
            bool ok = false, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, true, false, ok, msg, fs, sawDele);
            assert(ok);
            const std::string& finalIni = fs["/data/GoldHEN/plugins.ini"];
            assert(finalIni.find("# user header") != std::string::npos);
            assert(finalIni.find("/data/GoldHEN/plugins/other.prx") != std::string::npos);
            assert(finalIni.find("[CUSA28863]") != std::string::npos);
            assert(finalIni.find("/data/GoldHEN/plugins/elden_mod.prx") != std::string::npos);
            const size_t first = finalIni.find("/data/GoldHEN/plugins/pscordia_audio.prx");
            assert(first != std::string::npos);
            assert(finalIni.find("/data/GoldHEN/plugins/pscordia_audio.prx", first + 1u) == std::string::npos);
            assert(fs.find("/data/GoldHEN/plugins.ini.psc_bak") == fs.end());
        }
        // 27i: Only plugins.ini.psc_bak exists and ALREADY contains pscordia_audio.prx -> restored without duplication!
        {
            const std::string bakIni =
                "[default]\n"
                "/data/GoldHEN/plugins/other.prx\n"
                "/data/GoldHEN/plugins/pscordia_audio.prx\n";
            MockFtpCfg cfg; cfg.initialIniBak = bakIni;
            bool ok = false, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, true, false, ok, msg, fs, sawDele);
            assert(ok);
            const std::string& finalIni = fs["/data/GoldHEN/plugins.ini"];
            assert(finalIni.find("/data/GoldHEN/plugins/other.prx") != std::string::npos);
            const size_t first = finalIni.find("/data/GoldHEN/plugins/pscordia_audio.prx");
            assert(first != std::string::npos);
            assert(finalIni.find("/data/GoldHEN/plugins/pscordia_audio.prx", first + 1u) == std::string::npos);
            assert(fs.find("/data/GoldHEN/plugins.ini.psc_bak") == fs.end());
        }
        // 27j: Neither plugins.ini nor plugins.ini.psc_bak exists -> clean [default] created!
        {
            MockFtpCfg cfg;
            bool ok = false, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, true, false, ok, msg, fs, sawDele);
            assert(ok);
            const std::string& finalIni = fs["/data/GoldHEN/plugins.ini"];
            assert(finalIni.find("[default]") != std::string::npos);
            assert(finalIni.find("/data/GoldHEN/plugins/pscordia_audio.prx") != std::string::npos);
        }
        // 27k: Only plugins.ini.psc_bak exists and reading it fails -> aborts cleanly leaving backup byte-for-byte!
        {
            const std::string bakIni = "[default]\n/data/GoldHEN/plugins/other.prx\n";
            MockFtpCfg cfg; cfg.initialIniBak = bakIni; cfg.failRetrIniBak = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, true, false, ok, msg, fs, sawDele);
            assert(!ok);
            assert(fs["/data/GoldHEN/plugins.ini.psc_bak"] == bakIni);
            assert(fs.find("/data/GoldHEN/plugins.ini") == fs.end());
        }
        // 27l: Same-size original & new eboot.bin; backup lost after promote + SFO fail -> MUST NOT claim rollback verified!
        {
            MockFtpCfg cfg; cfg.sameSizeOriginalBin = true; cfg.loseBinBakOnPromote = true; cfg.rejectSfoPromote = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, false, ok, msg, fs, sawDele);
            assert(!ok && msg.find("rollback verified") == std::string::npos);
        }
        // 27m: Generic "550 Failed to open" is Indeterminate (NOT MissingConfirmed), aborts before mutating!
        {
            MockFtpCfg cfg; cfg.sizeFailedToOpenOnBin = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, false, false, ok, msg, fs, sawDele);
            assert(!ok && !sawDele && fs["/sys/eboot.bin"] == std::string(1024, 'O'));
        }
        // 27n: Concurrent creation of plugins.ini after initial missing probe -> aborts without overwriting!
        {
            const std::string foreignIni = "[default]\n/data/GoldHEN/plugins/concurrent_other.prx\n";
            MockFtpCfg cfg; cfg.concurrentCreateIniOnTmpStor = foreignIni;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, true, false, ok, msg, fs, sawDele);
            assert(!ok);
            assert(fs["/data/GoldHEN/plugins.ini"] == foreignIni);
            assert(fs["/sys/eboot.bin"] == std::string(1024, 'O'));
        }
        // 27o: GoldHEN FTP v2.2 real quirks: "550 ... File unavailable.", SELF auto-decrypted SIZE,
        // and large upload (>256 KiB) with backpressure pause -> must succeed cleanly!
        {
            const std::string locSelfBin = tmpDir + "/eboot_self.bin";
            std::string selfData(512u * 1024u, 'E');
            selfData[0] = static_cast<char>(0x4F);
            selfData[1] = static_cast<char>(0x15);
            selfData[2] = static_cast<char>(0x3D);
            selfData[3] = static_cast<char>(0x1D);
            writeFile(locSelfBin, selfData);

            MockFtpCfg cfg;
            cfg.goldHenV22MissingReply = true;
            cfg.selfDecryptSizeDelta = 131072u;
            cfg.pauseDrainOnceMs = 25;
            cfg.totalTimeoutSec = 15;
            cfg.customLocalBinPath = locSelfBin;
            bool ok = false, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, true, false, ok, msg, fs, sawDele);
            if (!ok) {
                std::fflush(stdout);
                std::cerr << "[27o FAIL] msg=" << msg << std::endl;
            }
            assert(ok);
            assert(fs["/sys/eboot.bin"] == selfData);
            assert(fs.find("/sys/eboot.bin.psc_bak") == fs.end());
            assert(fs["/data/GoldHEN/plugins.ini"].find("/data/GoldHEN/plugins/pscordia_audio.prx") != std::string::npos);
            unlink(locSelfBin.c_str());
        }
        // 27p: Even with GoldHEN FTP v2.2 missing reply enabled, "550 Failed to open" and
        // "550 Permission denied" remain Indeterminate and abort without mutating originals.
        {
            MockFtpCfg cfg;
            cfg.goldHenV22MissingReply = true;
            cfg.sizeFailedToOpenOnBin = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, true, false, ok, msg, fs, sawDele);
            assert(!ok && !sawDele && fs["/sys/eboot.bin"] == std::string(1024, 'O'));
        }
        {
            MockFtpCfg cfg;
            cfg.goldHenV22MissingReply = true;
            cfg.sizeDeniedOnBin = true;
            bool ok = true, sawDele = false; std::string msg; std::map<std::string, std::string> fs;
            runTxCase(cfg, true, false, ok, msg, fs, sawDele);
            assert(!ok && !sawDele && fs["/sys/eboot.bin"] == std::string(1024, 'O'));
        }
        unlink(locBin.c_str()); unlink(locSfo.c_str()); unlink(locPrx.c_str());
        unlink(markerPath.c_str()); rmdir(tmpDir.c_str());
    }

    // 28. AUD-3/AUD-4 dynamic stOut routing, silence probe on reopen, non-blocking recovery & TX diag.
    {
        struct MockAudState {
            std::atomic<uint16_t> stOut{1};
            std::atomic<bool> failAllOpen{false};
            std::atomic<bool> failOutput{false};
            std::atomic<int> inCalls{0};
            std::atomic<int> nextH{10};
        };
        static MockAudState mas;
        mas.stOut.store(1); mas.failAllOpen.store(false); mas.failOutput.store(false);
        mas.inCalls.store(0); mas.nextH.store(10);

        Ps4Audio::HostAudioMockOps ops {};
        ops.outInit = []() -> int32_t { return 0; };
        ops.outOpen = [](int32_t, int32_t portType, int32_t, uint32_t, uint32_t, uint32_t) -> int32_t {
            if (mas.failAllOpen.load()) {
                return (portType == 1) ? static_cast<int32_t>(0x80260005u) : -1;
            }
            return mas.nextH.fetch_add(1);
        };
        ops.outSetVolume = [](int32_t, int32_t, int32_t*) -> int32_t { return 0; };
        ops.outGetPortState = [](int32_t, void* st) -> int32_t {
            uint16_t o = mas.stOut.load();
            std::memcpy(st, &o, sizeof(o));
            return 0;
        };
        ops.outOutput = [](int32_t, const void*) -> int32_t {
            return mas.failOutput.load() ? -1 : 0;
        };
        ops.outClose = [](int32_t) -> int32_t { return 0; };
        ops.inInit = []() -> int32_t { return 0; };
        ops.inOpen = [](int32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) -> int32_t { return 5; };
        ops.inInput = [](int32_t, void* ptr) -> int32_t {
            const int idx = mas.inCalls.fetch_add(1);
            if (idx < 3) {
                auto* s = static_cast<int16_t*>(ptr);
                for (int i = 0; i < Ps4Audio::kHwGrainSamples; ++i) s[i] = 10000;
                return 0;
            }
            return -1;
        };
        ops.inClose = [](int32_t) -> int32_t { return 0; };

        Ps4Audio::setHostAudioMockOps(&ops);
        AudioConfig acfg;

        // 28a: VOICE stOut 1 -> 0 -> 1 in silence updates isRelayEligible() dynamically.
        {
            Ps4Audio aud;
            assert(aud.init(1, acfg, false, false));
            assert(aud.waitForOutputReady(500));
            assert(aud.isRelayEligible());
            mas.stOut.store(0);
            for (int i = 0; i < 60 && aud.isRelayEligible(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(15));
            assert(!aud.isRelayEligible());
            mas.stOut.store(1);
            for (int i = 0; i < 60 && !aud.isRelayEligible(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(15));
            assert(aud.isRelayEligible());
            aud.shutdown();
        }
        // 28b: Reopen in silence probes handle -> Pending->Healthy without incoming PCM.
        {
            mas.failOutput.store(true);
            mas.failAllOpen.store(true);
            Ps4Audio aud;
            assert(aud.init(1, acfg, false, false));
            assert(!aud.isPlaybackHealthy());
            mas.failAllOpen.store(false);
            mas.failOutput.store(false);
            for (int i = 0; i < 120 && !aud.isRelayEligible(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            assert(aud.isPlaybackHealthy());
            assert(aud.isRelayEligible());
            aud.shutdown();
        }
        // 28c: All ports unavailable & BGM PORT_FULL while externalSink_ active -> no 370ms stall.
        {
            mas.failAllOpen.store(true);
            Ps4Audio aud;
            assert(aud.init(1, acfg, false, true));
            std::atomic<uint64_t> lastSinkUs{0};
            std::atomic<uint64_t> maxGapUs{0};
            std::atomic<int> sinkHits{0};
            aud.setExternalPlaybackSink([&](const int16_t*, uint32_t) -> bool {
                const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
                const uint64_t prev = lastSinkUs.exchange(now);
                if (prev > 0 && now > prev) {
                    const uint64_t gap = now - prev;
                    uint64_t curMax = maxGapUs.load();
                    while (gap > curMax && !maxGapUs.compare_exchange_weak(curMax, gap)) {}
                }
                sinkHits.fetch_add(1);
                return true;
            });
            std::vector<int16_t> nz(256u * 2u, 800);
            for (int i = 0; i < 80; ++i) {
                (void)aud.writeRawStereoSamples(nz.data(), nz.size());
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            aud.setExternalPlaybackSink(nullptr);
            aud.shutdown();
            assert(sinkHits.load() >= 20);
            assert(maxGapUs.load() < 120000ULL);  // Nowhere near 370 ms!
        }
        // 28d: Capture loop 3 valid reads then persistent rc=-1 -> RMS cleared, failStreak>0, stale=true.
        {
            mas.failAllOpen.store(false);
            mas.failOutput.store(false);
            mas.inCalls.store(0);
            Ps4Audio aud;
            assert(aud.init(1, acfg, true, false));
            for (int i = 0; i < 40 && aud.captureDiag().failStreak == 0; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            const auto cd = aud.captureDiag();
            assert(cd.successes >= 3u);
            assert(cd.failStreak > 0u);
            assert(cd.lastRc == -1);
            assert(cd.stale);
            assert(aud.currentMicRms() == 0.0f);
            aud.shutdown();
        }
        Ps4Audio::setHostAudioMockOps(nullptr);
    }

    // 29. REL-1 unified 64-bit PSAF, REL-2 strict expiry before ACK, REL-3 veto & PRX async notify.
    {
        // 29a: Wrap-around across 0xFFFFFFFF -> 0 + duplicate + over-credit rejected.
        {
            uint64_t played = 0xFFFFFF00ULL;
            const uint64_t sent = 0x100000200ULL;
            assert(AudioFrameServer::advancePsafAck(0x00000000u, sent, played));
            assert(played == 0x100000000ULL);
            assert(!AudioFrameServer::advancePsafAck(0x00000000u, sent, played));  // duplicate
            assert(!AudioFrameServer::advancePsafAck(0x00000300u, sent, played));  // > outstanding
            assert(AudioFrameServer::advancePsafAck(0x00000200u, sent, played));
            assert(played == sent);
        }
        // 29b: All 3 REL-1 scenarios expire at 80ms with sentF=512, ackF=256.
        for (int scenario = 0; scenario < 3; ++scenario) {
            gFakeClockUs.store(1000000ULL, std::memory_order_release);
            AudioFrameServer srv;
            srv.setClockUs(&fakeClockNowUs);
            assert(srv.start(0));
            const uint16_t port = srv.boundPort();
            const int c = socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in a {}; a.sin_family = AF_INET; a.sin_port = htons(port);
            inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
            assert(connect(c, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
            const uint32_t hi[2] { kAudioAckIdleMagic, 1u };
            assert(send(c, hi, sizeof(hi), 0) == sizeof(hi));
            for (int i = 0; i < 40 && !srv.hasClient(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            assert(srv.hasClient());

            // REL-3: candidate sending PSAK or PSAF must NOT evict healthy owner.
            {
                const int cBad = socket(AF_INET, SOCK_STREAM, 0);
                assert(connect(cBad, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
                const uint32_t badHandshake[2] { (scenario == 0) ? kAudioAckMagic : kAudioAckFramesMagic, 0u };
                assert(send(cBad, badHandshake, sizeof(badHandshake), 0) == sizeof(badHandshake));
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                assert(srv.hasClient() && srv.activeGeneration() == 1u);
                close(cBad);
            }

            std::vector<int16_t> nz(256u * 2u, 600);
            std::vector<int16_t> zr(256u * 2u, 0);
            assert(srv.publishStereoGrain((scenario == 1) ? zr.data() : nz.data(), 256u));
            assert(srv.publishStereoGrain(nz.data(), 256u));
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            const uint32_t a1[2] { kAudioAckFramesMagic, 256u };
            assert(send(c, a1, sizeof(a1), 0) == sizeof(a1));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));

            if (scenario == 2) {
                const uint32_t over[2] { kAudioAckFramesMagic, 1006u };
                (void)send(c, over, sizeof(over), MSG_NOSIGNAL);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            } else {
                for (uint32_t s = 2; s <= 5; ++s) {
                    const uint32_t idle[2] { kAudioAckIdleMagic, s };
                    (void)send(c, idle, sizeof(idle), MSG_NOSIGNAL);
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
            // Advance clock past 80ms -> must expire (REL-1 & REL-2).
            gFakeClockUs.fetch_add(85000ULL, std::memory_order_release);
            const uint32_t late[2] { kAudioAckFramesMagic, 512u };
            (void)send(c, late, sizeof(late), MSG_NOSIGNAL);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            assert(!srv.hasClient());
            const auto evs = srv.snapshotDiagRing();
            bool sawExpired = false;
            for (const auto& ev : evs) {
                if (ev.kind == AudioFrameServer::DiagEventKind::LeaseExpired) {
                    sawExpired = true;
                    assert(ev.sentFrames == 512u);
                    assert(ev.ackedFrames == 256u);
                }
            }
            assert(sawExpired);
            close(c);
            srv.stop();
        }
        // 29c: PRX delayed activation notification (105ms) must NOT expire PSAF lease!
        {
            static std::atomic<bool> delayActiveNotif{true};
            delayActiveNotif.store(true);
            PscPrxHostOps ops {};
            ops.getpid = []() -> int32_t { return 99; };
            ops.get_app_info = [](int32_t, PscAppInfo* info) -> int32_t {
                std::memset(info, 0, sizeof(*info));
                std::memcpy(info->title_id, "CUSA28863", 9);
                return 0;
            };
            ops.send_notification = [](int32_t, PscNotifReq* req, size_t, int32_t) -> int32_t {
                if (delayActiveNotif.load() && std::strstr(req->message, "activo") != nullptr) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(105));
                }
                return 0;
            };
            ops.usleep = [](uint32_t us) -> int32_t {
                std::this_thread::sleep_for(std::chrono::microseconds(std::min<uint32_t>(us, 10000u)));
                return 0;
            };
            ops.now_ms = []() -> uint64_t {
                return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            };
            ops.pthread_create = [](PscPthread* t, const void*, void* (*entry)(void*), void* arg, const char*) -> int32_t {
                pthread_t pt {};
                const int rc = pthread_create(&pt, nullptr, entry, arg);
                if (rc == 0) *t = reinterpret_cast<void*>(pt);
                return rc;
            };
            ops.pthread_join = [](PscPthread t, void** v) -> int32_t {
                return pthread_join(reinterpret_cast<pthread_t>(t), v);
            };
            ops.sysmod_load_internal = [](uint32_t) -> int32_t { return 0; };
            ops.user_service_init = [](void*) -> int32_t { return 0; };
            ops.user_service_get_login_list = [](int32_t* ids) -> int32_t { ids[0] = 0x10000001; return 0; };
            ops.audio_out_init = []() -> int32_t { return 0; };
            ops.audio_out_open = [](int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t) -> int32_t { return 7; };
            ops.audio_out_set_volume = [](int32_t, int32_t, int32_t*) -> int32_t { return 0; };
            ops.audio_out_get_port_state = [](int32_t, void* st) -> int32_t {
                uint16_t routed = 1u; std::memcpy(st, &routed, sizeof(routed)); return 0;
            };
            ops.audio_out_output = [](int32_t, const void*) -> int32_t { return 0; };
            ops.audio_out_close = [](int32_t) -> int32_t { return 0; };
            ops.sock_open = [](int32_t d, int32_t t, int32_t p) -> int32_t { return socket(d, t, p); };
            ops.sock_connect = [](int32_t fd, const struct psc_sockaddr* a, uint32_t) -> int32_t {
                const auto* in = reinterpret_cast<const struct psc_sockaddr_in*>(a);
                sockaddr_in dst {}; dst.sin_family = AF_INET; dst.sin_port = in->sin_port; dst.sin_addr.s_addr = in->sin_addr.s_addr;
                return connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
            };
            ops.sock_fcntl = [](int32_t fd, int32_t cmd, int32_t arg) -> int32_t { return fcntl(fd, cmd, arg); };
            ops.sock_send = [](int32_t fd, const void* b, size_t l, int32_t f) -> int64_t { return send(fd, b, l, f); };
            ops.sock_recv = [](int32_t fd, void* b, size_t l, int32_t f) -> int64_t { return recv(fd, b, l, f); };
            ops.sock_setsockopt = [](int32_t fd, int32_t lv, int32_t op, const void* v, uint32_t ol) -> int32_t { return setsockopt(fd, lv, op, v, ol); };
            ops.sock_getsockopt = [](int32_t fd, int32_t lv, int32_t op, void* v, uint32_t* ol) -> int32_t {
                socklen_t sl = *ol; const int rc = getsockopt(fd, lv, op, v, &sl); *ol = sl; return rc;
            };
            ops.sock_poll = [](struct psc_pollfd* fds, uint32_t n, int32_t msT) -> int32_t {
                pollfd h[2] {}; for (uint32_t i = 0; i < n; ++i) { h[i].fd = fds[i].fd; h[i].events = fds[i].events; }
                const int rc = poll(h, n, msT);
                for (uint32_t i = 0; i < n; ++i) fds[i].revents = h[i].revents;
                return rc;
            };
            ops.sock_shutdown = [](int32_t fd, int32_t how) -> int32_t { return shutdown(fd, how); };
            ops.sock_close = [](int32_t fd) -> int32_t { return close(fd); };
            ops.get_errno = []() -> int32_t { return errno; };
            ops.err_eintr = EINTR; ops.err_eagain = EAGAIN; ops.err_ewouldblock = EWOULDBLOCK; ops.err_einprogress = EINPROGRESS;
            ops.f_getfl = F_GETFL; ops.f_setfl = F_SETFL; ops.o_nonblock = O_NONBLOCK;
            ops.af_inet = AF_INET; ops.sock_stream = SOCK_STREAM; ops.ipproto_tcp = IPPROTO_TCP;
            ops.tcp_nodelay = TCP_NODELAY; ops.sol_socket = SOL_SOCKET; ops.so_error = SO_ERROR; ops.msg_nosignal = MSG_NOSIGNAL;
            ops.poll_in = POLLIN; ops.poll_out = POLLOUT; ops.poll_err = POLLERR; ops.poll_hup = POLLHUP; ops.poll_nval = POLLNVAL;

            AudioFrameServer srv;
            assert(srv.start(0));
            ops.bridge_port = srv.boundPort();
            psc_prx_set_host_ops(&ops);

            assert(psc_prx_plugin_load(0, nullptr) == 0);
            for (int i = 0; i < 300 && !srv.hasClient(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            assert(srv.hasClient());
            const uint64_t g0 = srv.activeGeneration();
            std::vector<int16_t> nz(256u * 2u, 900);
            assert(srv.publishStereoGrain(nz.data(), 256u));
            std::this_thread::sleep_for(std::chrono::milliseconds(140));
            assert(srv.hasClient());
            assert(srv.activeGeneration() == g0);
            assert(psc_prx_plugin_unload(0, nullptr) == 0);
            srv.stop();
        }
        // 29c-bis: PS4 game sandbox fcntl() -> EACCES (0xD) fallback connects & plays non-zero PCM.
        {
            static std::atomic<int> nonZeroPlayed{0};
            nonZeroPlayed.store(0);
            PscPrxHostOps ops {};
            ops.getpid = []() -> int32_t { return 99; };
            ops.get_app_info = [](int32_t, PscAppInfo* info) -> int32_t {
                std::memset(info, 0, sizeof(*info));
                std::memcpy(info->title_id, "CUSA28863", 9);
                return 0;
            };
            ops.send_notification = [](int32_t, PscNotifReq*, size_t, int32_t) -> int32_t { return 0; };
            ops.usleep = [](uint32_t us) -> int32_t {
                std::this_thread::sleep_for(std::chrono::microseconds(std::min<uint32_t>(us, 10000u)));
                return 0;
            };
            ops.now_ms = []() -> uint64_t {
                return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            };
            ops.pthread_create = [](PscPthread* t, const void*, void* (*entry)(void*), void* arg, const char*) -> int32_t {
                pthread_t pt {};
                const int rc = pthread_create(&pt, nullptr, entry, arg);
                if (rc == 0) *t = reinterpret_cast<void*>(pt);
                return rc;
            };
            ops.pthread_join = [](PscPthread t, void** v) -> int32_t {
                return pthread_join(reinterpret_cast<pthread_t>(t), v);
            };
            ops.sysmod_load_internal = [](uint32_t) -> int32_t { return 0; };
            ops.user_service_init = [](void*) -> int32_t { return 0; };
            ops.user_service_get_login_list = [](int32_t* ids) -> int32_t { ids[0] = 0x10000001; return 0; };
            ops.audio_out_init = []() -> int32_t { return 0; };
            ops.audio_out_open = [](int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t) -> int32_t { return 7; };
            ops.audio_out_set_volume = [](int32_t, int32_t, int32_t*) -> int32_t { return 0; };
            ops.audio_out_get_port_state = [](int32_t, void* st) -> int32_t {
                uint16_t routed = 1u; std::memcpy(st, &routed, sizeof(routed)); return 0;
            };
            ops.audio_out_output = [](int32_t, const void* ptr) -> int32_t {
                const auto* s = static_cast<const int16_t*>(ptr);
                for (int i = 0; i < 512; ++i) {
                    if (s[i] != 0) {
                        nonZeroPlayed.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                return 0;
            };
            ops.audio_out_close = [](int32_t) -> int32_t { return 0; };
            ops.sock_open = [](int32_t d, int32_t t, int32_t p) -> int32_t { return socket(d, t, p); };
            ops.sock_connect = [](int32_t fd, const struct psc_sockaddr* a, uint32_t) -> int32_t {
                const auto* in = reinterpret_cast<const struct psc_sockaddr_in*>(a);
                sockaddr_in dst {}; dst.sin_family = AF_INET; dst.sin_port = in->sin_port; dst.sin_addr.s_addr = in->sin_addr.s_addr;
                return connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
            };
            ops.sock_fcntl = [](int32_t, int32_t, int32_t) -> int32_t { errno = EACCES; return -1; };
            ops.sock_send = [](int32_t fd, const void* b, size_t l, int32_t f) -> int64_t { return send(fd, b, l, f); };
            ops.sock_recv = [](int32_t fd, void* b, size_t l, int32_t f) -> int64_t { return recv(fd, b, l, f); };
            ops.sock_setsockopt = [](int32_t fd, int32_t lv, int32_t op, const void* v, uint32_t ol) -> int32_t { return setsockopt(fd, lv, op, v, ol); };
            ops.sock_getsockopt = [](int32_t fd, int32_t lv, int32_t op, void* v, uint32_t* ol) -> int32_t {
                socklen_t sl = *ol; const int rc = getsockopt(fd, lv, op, v, &sl); *ol = sl; return rc;
            };
            ops.sock_poll = [](struct psc_pollfd* fds, uint32_t n, int32_t msT) -> int32_t {
                pollfd h[2] {}; for (uint32_t i = 0; i < n; ++i) { h[i].fd = fds[i].fd; h[i].events = fds[i].events; }
                const int rc = poll(h, n, msT);
                for (uint32_t i = 0; i < n; ++i) fds[i].revents = h[i].revents;
                return rc;
            };
            ops.sock_shutdown = [](int32_t fd, int32_t how) -> int32_t { return shutdown(fd, how); };
            ops.sock_close = [](int32_t fd) -> int32_t { return close(fd); };
            ops.get_errno = []() -> int32_t { return errno; };
            ops.err_eintr = EINTR; ops.err_eagain = EAGAIN; ops.err_ewouldblock = EWOULDBLOCK; ops.err_einprogress = EINPROGRESS;
            ops.f_getfl = F_GETFL; ops.f_setfl = F_SETFL; ops.o_nonblock = O_NONBLOCK;
            ops.af_inet = AF_INET; ops.sock_stream = SOCK_STREAM; ops.ipproto_tcp = IPPROTO_TCP;
            ops.tcp_nodelay = TCP_NODELAY; ops.sol_socket = SOL_SOCKET; ops.so_error = SO_ERROR; ops.msg_nosignal = MSG_NOSIGNAL;
            ops.poll_in = POLLIN; ops.poll_out = POLLOUT; ops.poll_err = POLLERR; ops.poll_hup = POLLHUP; ops.poll_nval = POLLNVAL;

            AudioFrameServer srv;
            assert(srv.start(0));
            ops.bridge_port = srv.boundPort();
            psc_prx_set_host_ops(&ops);

            assert(psc_prx_plugin_load(0, nullptr) == 0);
            for (int i = 0; i < 300 && !srv.hasClient(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            assert(srv.hasClient());
            const uint64_t g0 = srv.activeGeneration();
            std::vector<int16_t> nz(256u * 2u, 900);
            assert(srv.publishStereoGrain(nz.data(), 256u));
            for (int i = 0; i < 50 && nonZeroPlayed.load(std::memory_order_relaxed) < 1; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            assert(nonZeroPlayed.load(std::memory_order_relaxed) >= 1);
            assert(srv.hasClient());
            assert(srv.activeGeneration() == g0);
            assert(psc_prx_plugin_unload(0, nullptr) == 0);
            srv.stop();
        }
        // 29d: Cross-connection write-barrier test (REL-1): completing an in-flight write from
        // connection A MUST NEVER credit connection B's PSAF counter!
        {
            struct BarrierState {
                std::mutex mu;
                std::condition_variable cv;
                int nonZeroEntered = 0;
                bool releaseA = false;
                bool releaseB = false;
                bool aExited = false;
                bool bExited = false;
            };
            static BarrierState bs;
            {
                std::lock_guard<std::mutex> lk(bs.mu);
                bs.nonZeroEntered = 0;
                bs.releaseA = false;
                bs.releaseB = false;
                bs.aExited = false;
                bs.bExited = false;
            }
            Ps4Audio::HostAudioMockOps bops {};
            bops.outInit = []() -> int32_t { return 0; };
            bops.outOpen = [](int32_t, int32_t, int32_t, uint32_t len, uint32_t, uint32_t) -> int32_t {
                return (len == 512u) ? 12 : -1;
            };
            bops.outSetVolume = [](int32_t, int32_t, int32_t*) -> int32_t { return 0; };
            bops.outGetPortState = [](int32_t, void* st) -> int32_t {
                uint16_t routed = 1u; std::memcpy(st, &routed, sizeof(routed)); return 0;
            };
            bops.outOutput = [](int32_t, const void* ptr) -> int32_t {
                const auto* s = static_cast<const int16_t*>(ptr);
                bool nz = false;
                for (int i = 0; i < 1024; ++i) {
                    if (s[i] != 0) { nz = true; break; }
                }
                if (nz) {
                    std::unique_lock<std::mutex> lk(bs.mu);
                    const int id = ++bs.nonZeroEntered;
                    if (id == 1) {
                        bs.cv.notify_all();
                        bs.cv.wait(lk, [&]() { return bs.releaseA; });
                        bs.aExited = true;
                        bs.cv.notify_all();
                    } else if (id == 2) {
                        bs.cv.notify_all();
                        bs.cv.wait(lk, [&]() { return bs.releaseB; });
                        bs.bExited = true;
                        bs.cv.notify_all();
                    }
                }
                return 0;
            };
            bops.outClose = [](int32_t) -> int32_t { return 0; };

            Ps4Audio::setHostAudioMockOps(&bops);
            AudioConfig acfg;
            Ps4Audio fg;
            assert(fg.init(1, acfg, false, false));
            assert(fg.waitForOutputReady(500));
            assert(fg.isRelayEligible());

            const int ls = socket(AF_INET, SOCK_STREAM, 0);
            assert(ls >= 0);
            int one = 1; setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            sockaddr_in la {}; la.sin_family = AF_INET; la.sin_port = 0;
            inet_pton(AF_INET, "127.0.0.1", &la.sin_addr);
            assert(bind(ls, reinterpret_cast<sockaddr*>(&la), sizeof(la)) == 0);
            socklen_t ll = sizeof(la); assert(getsockname(ls, reinterpret_cast<sockaddr*>(&la), &ll) == 0);
            assert(listen(ls, 2) == 0);
            const uint16_t bport = ntohs(la.sin_port);

            auto sendPsau512 = [](int fd, int16_t sample) {
                std::vector<uint8_t> pkt(8u + 512u * 4u, 0);
                const uint32_t hdr[2] { kAudioPacketMagic, 512u };
                std::memcpy(pkt.data(), hdr, 8u);
                int16_t* pcm = reinterpret_cast<int16_t*>(pkt.data() + 8u);
                for (int i = 0; i < 1024; ++i) pcm[i] = sample;
                assert(send(fd, pkt.data(), pkt.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(pkt.size()));
            };
            auto recvExact8 = [](int fd, uint32_t out[2], int timeoutMs) -> bool {
                uint8_t buf[8] {}; size_t got = 0;
                const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
                while (got < 8u && std::chrono::steady_clock::now() < dl) {
                    pollfd pf { fd, POLLIN, 0 };
                    if (poll(&pf, 1, 10) > 0 && (pf.revents & POLLIN) != 0) {
                        const ssize_t n = recv(fd, buf + got, 8u - got, 0);
                        if (n <= 0) return false;
                        got += static_cast<size_t>(n);
                    }
                }
                if (got != 8u) return false;
                std::memcpy(out, buf, 8u);
                return true;
            };

            std::atomic<bool> sawPrematurePsafOnB{false};
            std::atomic<bool> sawExact512OnB{false};
            std::thread bSrv([&]() {
                // Connection A: receive PSAI, send 512-frame active PCM, wait until blocked inside outOutput #1.
                const int cA = accept(ls, nullptr, nullptr);
                assert(cA >= 0);
                uint32_t ack[2] {};
                assert(recvExact8(cA, ack, 1000) && ack[0] == kAudioAckIdleMagic);
                sendPsau512(cA, 1500);
                {
                    std::unique_lock<std::mutex> lk(bs.mu);
                    assert(bs.cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return bs.nonZeroEntered >= 1; }));
                }
                close(cA);

                // Connection B: accept reconnect, receive PSAI, send 512-frame active PCM.
                pollfd lp { ls, POLLIN, 0 };
                assert(poll(&lp, 1, 2000) > 0);
                const int cB = accept(ls, nullptr, nullptr);
                assert(cB >= 0);
                assert(recvExact8(cB, ack, 1000) && ack[0] == kAudioAckIdleMagic);
                sendPsau512(cB, 2500);

                // Release ONLY A's blocked write while keeping B's write blocked!
                {
                    std::lock_guard<std::mutex> lk(bs.mu);
                    bs.releaseA = true;
                    bs.cv.notify_all();
                }
                {
                    std::unique_lock<std::mutex> lk(bs.mu);
                    assert(bs.cv.wait_for(lk, std::chrono::milliseconds(2000), [&]() { return bs.aExited; }));
                }

                // Wait 40ms: NO positive PSAF may arrive on B before B's write is released!
                const auto waitEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(40);
                while (std::chrono::steady_clock::now() < waitEnd) {
                    uint32_t bAck[2] {};
                    if (recvExact8(cB, bAck, 15)) {
                        if (bAck[0] == kAudioAckFramesMagic && bAck[1] > 0u) {
                            sawPrematurePsafOnB.store(true);
                        }
                    }
                }

                // Release B's blocked write -> MUST receive exact PSAF 512!
                {
                    std::lock_guard<std::mutex> lk(bs.mu);
                    bs.releaseB = true;
                    bs.cv.notify_all();
                }
                const auto exactDl = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
                while (std::chrono::steady_clock::now() < exactDl && !sawExact512OnB.load()) {
                    uint32_t bAck[2] {};
                    if (recvExact8(cB, bAck, 50) && bAck[0] == kAudioAckFramesMagic && bAck[1] == 512u) {
                        sawExact512OnB.store(true);
                    }
                }
                close(cB);
                close(ls);
            });

            AudioFrameClient cli;
            cli.setActive(true, &fg, bport);
            bSrv.join();
            // Unblock any stragglers before shutdown.
            {
                std::lock_guard<std::mutex> lk(bs.mu);
                bs.releaseA = true;
                bs.releaseB = true;
                bs.cv.notify_all();
            }
            cli.setActive(false, nullptr);
            fg.shutdown();
            Ps4Audio::setHostAudioMockOps(nullptr);
            assert(!sawPrematurePsafOnB.load());
            assert(sawExact512OnB.load());
        }
        // 29e: Concurrent generation churn, backlog discard tracking & clean shutdown.
        {
            AudioConfig acfg;
            Ps4Audio aud;
            assert(aud.init(1, acfg, false, false));
            const uint64_t g1 = aud.beginRelaySession();
            std::vector<int16_t> big(960u * 2u, 300);
            for (int i = 0; i < 6; ++i) {
                (void)aud.writeRelayStereoSamples(g1, big.data(), big.size());
            }
            assert(aud.relaySessionDroppedFrames(g1) > 0u);
            aud.endRelaySession(g1);
            assert(!aud.writeRelayStereoSamples(g1, big.data(), big.size()));
            assert(aud.relaySessionFramesPlayed(g1) == 0u);
            const uint64_t g2 = aud.beginRelaySession();
            assert(g2 > g1);
            assert(aud.relaySessionDroppedFrames(g2) == 0u);
            aud.shutdown();
        }
    }

    // 30. IPC-1 DaemonRuntime retry after IPC bind failure (unconditional via ephemeral port).
    {
        const int blocker = socket(AF_INET, SOCK_STREAM, 0);
        assert(blocker >= 0);
        int one = 1;
        setsockopt(blocker, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in ba {};
        ba.sin_family = AF_INET;
        ba.sin_port = 0;
        ba.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        assert(bind(blocker, reinterpret_cast<sockaddr*>(&ba), sizeof(ba)) == 0);
        socklen_t bl = sizeof(ba);
        assert(getsockname(blocker, reinterpret_cast<sockaddr*>(&ba), &bl) == 0);
        assert(listen(blocker, 1) == 0);
        const uint16_t testPort = ntohs(ba.sin_port);

        DaemonRuntime rt;
        assert(rt.start(1, false, true, testPort));
        for (int i = 0; i < 100 && rt.isRunning(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        assert(!rt.isRunning());
        rt.stop();  // Must join cleanly even after worker cleared running_.
        close(blocker);

        assert(rt.start(1, false, true, testPort));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        assert(rt.isRunning());
        rt.stop();
        assert(!rt.isRunning());
    }

    // 31. UPD-1 strict SemVer leading-zero rejection & field-state distinction.
    {
        using ipc::compareDaemonVersion;
        assert(compareDaemonVersion("01.6.1", "1.6.2") == DaemonVersionRelation::Unknown);
        assert(compareDaemonVersion("1.06.1", "1.6.2") == DaemonVersionRelation::Unknown);
        assert(compareDaemonVersion("0.1.0", "1.6.2") == DaemonVersionRelation::Older);

        DaemonStateSnapshot s;
        s.daemonVersion = "1.6.2";
        s.daemonInstanceId = "boot-42-1";
        const auto j = ipc::makeEventStateSnapshot(s);
        DaemonStateSnapshot pFull; assert(ipc::parseStateSnapshotSafe(j, pFull));
        assert(pFull.daemonInstanceId == "boot-42-1");

        nlohmann::json missing = j; missing.erase("daemon_version");
        DaemonStateSnapshot pMissing; assert(ipc::parseStateSnapshotSafe(missing, pMissing));
        assert(compareDaemonVersion(pMissing, "1.6.2") == DaemonVersionRelation::Legacy);

        nlohmann::json nullVer = j; nullVer["daemon_version"] = nullptr;
        DaemonStateSnapshot pNull; assert(ipc::parseStateSnapshotSafe(nullVer, pNull));
        assert(compareDaemonVersion(pNull, "1.6.2") == DaemonVersionRelation::Unknown);

        nlohmann::json intVer = j; intVer["daemon_version"] = 123;
        DaemonStateSnapshot pInt; assert(ipc::parseStateSnapshotSafe(intVer, pInt));
        assert(compareDaemonVersion(pInt, "1.6.2") == DaemonVersionRelation::Unknown);

        nlohmann::json emptyVer = j; emptyVer["daemon_version"] = "";
        DaemonStateSnapshot pEmpty; assert(ipc::parseStateSnapshotSafe(emptyVer, pEmpty));
        assert(compareDaemonVersion(pEmpty, "1.6.2") == DaemonVersionRelation::Unknown);
    }

    // 32. VideoFrameServer::stop() with stalled receiver must return promptly (<400ms).
    {
        VideoFrameServer vs;
        assert(vs.start(0));
        const uint16_t vport = vs.boundPort();
        assert(vport > 0);

        const int stalledCli = socket(AF_INET, SOCK_STREAM, 0);
        assert(stalledCli >= 0);
        int smallRcv = 4096;
        setsockopt(stalledCli, SOL_SOCKET, SO_RCVBUF, &smallRcv, sizeof(smallRcv));
        sockaddr_in va {};
        va.sin_family = AF_INET;
        va.sin_port = htons(vport);
        inet_pton(AF_INET, "127.0.0.1", &va.sin_addr);
        assert(connect(stalledCli, reinterpret_cast<sockaddr*>(&va), sizeof(va)) == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));

        // Saturate the stalled client's socket send buffer with 64 KiB packets.
        std::vector<uint8_t> bigFrame(64u * 1024u, 0x42);
        for (int i = 0; i < 40; ++i) {
            vs.publishCompressedFrame(101u, bigFrame.data(), bigFrame.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        const auto t0 = std::chrono::steady_clock::now();
        vs.stop();
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        close(stalledCli);
        assert(elapsedMs < 400);
    }

    // 33. IpcServer::broadcast() with stalled non-reading client must drop it promptly (<1500ms), never busy-spin.
    {
        IpcServer srv;
        assert(srv.start(0, [](int, const nlohmann::json&) {}));
        const uint16_t iport = srv.port();
        assert(iport > 0);

        const int stalled = socket(AF_INET, SOCK_STREAM, 0);
        assert(stalled >= 0);
        int smallRcv = 4096;
        setsockopt(stalled, SOL_SOCKET, SO_RCVBUF, &smallRcv, sizeof(smallRcv));
        sockaddr_in ia {};
        ia.sin_family = AF_INET;
        ia.sin_port = htons(iport);
        inet_pton(AF_INET, "127.0.0.1", &ia.sin_addr);
        assert(connect(stalled, reinterpret_cast<sockaddr*>(&ia), sizeof(ia)) == 0);
        for (int i = 0; i < 40 && srv.clientCount() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        assert(srv.clientCount() == 1);

        nlohmann::json bigEv = {
            {"event", "test_stall"},
            {"pad", std::string(128u * 1024u, 'X')}
        };
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 32 && srv.clientCount() > 0; ++i) {
            srv.broadcast(bigEv);
        }
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        assert(srv.clientCount() == 0);
        assert(elapsedMs < 1500);
        close(stalled);
        srv.stop();
    }

    std::cout << "PSCordia core, IPC, TLS, audio relay, DAVE, capture, voice, stream, chat-image, PRX & FTP regression tests passed!" << std::endl;
    return 0;
}
