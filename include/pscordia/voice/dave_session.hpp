#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pscordia {

/**
 * Wrapper RAII sobre discord/libdave (dave.h) para Voice E2EE (MLS).
 * Cuando PSCORDIA_ENABLE_DAVE == 0 compila como stub seguro para builds base rápidos.
 */
class DaveSession {
public:
    DaveSession() = default;
    ~DaveSession();

    DaveSession(const DaveSession&) = delete;
    DaveSession& operator=(const DaveSession&) = delete;

    static bool isCompiledWithDave();
    static uint16_t maxProtocolVersion();

    bool init(uint16_t protocolVersion, uint64_t channelId, const std::string& selfUserId, uint32_t selfSsrc);
    void reset();
    void setPassthrough(bool enabled);
    void shutdown();

    bool isActive() const { return active_.load(std::memory_order_relaxed); }
    uint16_t protocolVersion() const { return protocolVersion_.load(std::memory_order_relaxed); }

    void setExternalSender(const uint8_t* data, size_t len);
    void addRecognizedUser(const std::string& userId);
    void removeRecognizedUser(const std::string& userId);

    std::vector<uint8_t> getMarshalledKeyPackage();
    std::vector<uint8_t> processProposals(const uint8_t* data, size_t len);
    bool processCommit(const uint8_t* data, size_t len);
    bool processWelcome(const uint8_t* data, size_t len);

    bool encryptOpusFrame(uint32_t ssrc,
                          const uint8_t* opusIn,
                          size_t opusLen,
                          std::vector<uint8_t>& outFrame);

    bool decryptOpusFrame(const std::string& senderUserId,
                          const uint8_t* daveIn,
                          size_t daveLen,
                          std::vector<uint8_t>& outOpus);

    void assignVideoSsrc(uint32_t videoSsrc, int codecId /* 2=VP8, 4=H264 */);
    bool encryptVideoFrame(uint32_t ssrc,
                           const uint8_t* videoIn,
                           size_t videoLen,
                           std::vector<uint8_t>& outFrame);
    bool decryptVideoFrame(const std::string& senderUserId,
                           const uint8_t* daveIn,
                           size_t daveLen,
                           std::vector<uint8_t>& outVideo);

private:
    void shutdownLocked();
    void refreshKeyRatchetsLocked();
    bool encryptMediaFrame(int mediaType,
                           uint32_t ssrc,
                           const uint8_t* inData,
                           size_t inLen,
                           std::vector<uint8_t>& outFrame);
    bool decryptMediaFrame(int mediaType,
                           const std::string& senderUserId,
                           const uint8_t* daveIn,
                           size_t daveLen,
                           std::vector<uint8_t>& outPlain);

    mutable std::mutex mutex_;
    std::atomic<bool> active_{false};
    std::atomic<uint16_t> protocolVersion_{0};
    uint64_t channelId_ = 0;
    uint32_t selfSsrc_ = 0;
    uint32_t selfVideoSsrc_ = 0;
    int selfVideoCodec_ = 4;
    uint32_t encryptFailLogCount_ = 0;
    std::string selfUserId_;
    std::vector<std::string> recognizedUsers_;

#if PSCORDIA_ENABLE_DAVE
    void* session_ = nullptr;
    void* encryptor_ = nullptr;
    std::unordered_map<std::string, void*> decryptors_;
#endif
};

}  // namespace pscordia
